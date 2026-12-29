// Copyright (c) YugabyteDB, Inc.

package binlayout

import (
	"context"
	"errors"
	"node-agent/util"
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
)

func newTestLayout(t *testing.T) (*Layout, string) {
	t.Helper()
	userDetail, err := util.UserInfo("")
	if err != nil {
		t.Fatal(err)
	}
	root := t.TempDir()
	return New(root, userDetail.User.Username, util.NewBuffer(1024)), root
}

// stage creates the release dir of version.
func stage(t *testing.T, l *Layout, version string) string {
	t.Helper()
	dir, err := l.ReleaseDir(version)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "bin"), []byte(version), 0o755); err != nil {
		t.Fatal(err)
	}
	return dir
}

func readLink(t *testing.T, l *Layout, name string) string {
	t.Helper()
	target, err := os.Readlink(filepath.Join(l.root, name))
	if err != nil {
		t.Fatal(err)
	}
	return target
}

// skipWithoutGnuMv skips on hosts like macOS, whose mv has no -T. Nodes run GNU coreutils.
func skipWithoutGnuMv(t *testing.T) {
	t.Helper()
	dir := t.TempDir()
	src := filepath.Join(dir, "a")
	if err := os.WriteFile(src, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := exec.Command("mv", "-fT", src, filepath.Join(dir, "b")).Run(); err != nil {
		t.Skip("mv -T is not supported on this host")
	}
}

func TestReleaseDir(t *testing.T) {
	l, root := newTestLayout(t)
	for _, v := range []string{"0.129.0", "0.165.1-1", "2.20.0.0-b1", "v1+meta"} {
		dir, err := l.ReleaseDir(v)
		if err != nil {
			t.Errorf("version %q: unexpected error %v", v, err)
		}
		if want := filepath.Join(root, "releases", v); dir != want {
			t.Errorf("version %q: got %s, want %s", v, dir, want)
		}
	}
	for _, v := range []string{"", ".", "..", ".staging", "a/b", "../x", "1 2", "-1"} {
		if _, err := l.ReleaseDir(v); err == nil {
			t.Errorf("version %q: expected an error", v)
		}
	}
}

func TestActiveVersion(t *testing.T) {
	l, root := newTestLayout(t)
	v, err := l.ActiveVersion()
	if err != nil || v != "" {
		t.Fatalf("no pkg: got %q, %v", v, err)
	}
	tests := []struct {
		target  string
		want    string
		wantErr bool
	}{
		{target: "releases/1.0.0", want: "1.0.0"},
		{target: filepath.Join(root, "releases", "2.0.0"), want: "2.0.0"},
		{target: "releases/../1.0.0", wantErr: true},
		{target: "other/1.0.0", wantErr: true},
		{target: "/opt/releases/1.0.0", wantErr: true},
		{target: "releases/.staging", wantErr: true},
	}
	for _, tt := range tests {
		os.Remove(l.PkgPath())
		if err := os.Symlink(tt.target, l.PkgPath()); err != nil {
			t.Fatal(err)
		}
		v, err := l.ActiveVersion()
		if (err != nil) != tt.wantErr || v != tt.want {
			t.Errorf("target %s: got %q, %v; want %q, error %v", tt.target, v, err, tt.want,
				tt.wantErr)
		}
	}
	os.Remove(l.PkgPath())
	if err := os.Mkdir(l.PkgPath(), 0o755); err != nil {
		t.Fatal(err)
	}
	if _, err := l.ActiveVersion(); !errors.Is(err, ErrPkgNotSymlink) {
		t.Errorf("pkg dir: got %v, want ErrPkgNotSymlink", err)
	}
}

func TestActivateSwapsLinks(t *testing.T) {
	skipWithoutGnuMv(t)
	ctx := context.Background()
	l, root := newTestLayout(t)
	stage(t, l, "1.0.0")
	stage(t, l, "2.0.0")

	if err := l.Activate(ctx, "1.0.0"); err != nil {
		t.Fatal(err)
	}
	if got := readLink(t, l, pkgLinkName); got != "releases/1.0.0" {
		t.Fatalf("got pkg -> %s", got)
	}
	if prev, err := l.PreviousVersion(); err != nil || prev != "" {
		t.Fatalf("first activation: got prev %q, %v", prev, err)
	}
	if err := l.Activate(ctx, "2.0.0"); err != nil {
		t.Fatal(err)
	}
	if got := readLink(t, l, pkgLinkName); got != "releases/2.0.0" {
		t.Fatalf("got pkg -> %s", got)
	}
	if got := readLink(t, l, prevLinkName); got != "releases/1.0.0" {
		t.Fatalf("got prev -> %s", got)
	}
	content, err := os.ReadFile(filepath.Join(l.PkgPath(), "bin"))
	if err != nil || string(content) != "2.0.0" {
		t.Fatalf("read through pkg: got %q, %v", content, err)
	}
	// The old target must not gain a link: a non-atomic mv would move the new link into it.
	entries, err := os.ReadDir(filepath.Join(root, "releases", "1.0.0"))
	if err != nil {
		t.Fatal(err)
	}
	for _, e := range entries {
		if e.Name() != "bin" {
			t.Errorf("unexpected entry %s in 1.0.0", e.Name())
		}
	}
	for _, name := range []string{".pkg.tmp", ".prev.tmp"} {
		if _, err := os.Lstat(filepath.Join(root, name)); !os.IsNotExist(err) {
			t.Errorf("temporary link %s left behind: %v", name, err)
		}
	}
}

func TestActivateReusesStaleTmpLink(t *testing.T) {
	skipWithoutGnuMv(t)
	l, root := newTestLayout(t)
	stage(t, l, "1.0.0")
	stage(t, l, "2.0.0")
	// A crash between ln and mv leaves the temp link, here pointing at a dir.
	if err := os.Symlink("releases/1.0.0", filepath.Join(root, ".pkg.tmp")); err != nil {
		t.Fatal(err)
	}
	if err := l.Activate(context.Background(), "2.0.0"); err != nil {
		t.Fatal(err)
	}
	if got := readLink(t, l, pkgLinkName); got != "releases/2.0.0" {
		t.Fatalf("got pkg -> %s", got)
	}
}

func TestActivateRefusals(t *testing.T) {
	ctx := context.Background()
	l, root := newTestLayout(t)
	if err := l.Activate(ctx, "1.0.0"); err == nil {
		t.Error("unstaged version: expected an error")
	}
	if err := os.MkdirAll(filepath.Join(root, "releases"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(t.TempDir(), filepath.Join(root, "releases", "3.0.0")); err != nil {
		t.Fatal(err)
	}
	if err := l.Activate(ctx, "3.0.0"); err == nil {
		t.Error("symlinked release dir: expected an error")
	}
	stage(t, l, "1.0.0")
	if err := os.Mkdir(l.PkgPath(), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := l.Activate(ctx, "1.0.0"); !errors.Is(err, ErrPkgNotSymlink) {
		t.Errorf("flat pkg dir: got %v, want ErrPkgNotSymlink", err)
	}
	if info, err := os.Lstat(l.PkgPath()); err != nil || !info.IsDir() {
		t.Errorf("flat pkg dir was changed: %v", err)
	}
}

func TestActivateErrorHasStderr(t *testing.T) {
	skipWithoutGnuMv(t)
	l, root := newTestLayout(t)
	stage(t, l, "1.0.0")
	// A dir at the temp link path makes the swap fail.
	if err := os.MkdirAll(filepath.Join(root, ".pkg.tmp", "1.0.0"), 0o755); err != nil {
		t.Fatal(err)
	}
	err := l.Activate(context.Background(), "1.0.0")
	if err == nil || !strings.Contains(err.Error(), "ln: ") {
		t.Errorf("got %v, want an error with the command stderr", err)
	}
}

func TestPrune(t *testing.T) {
	tests := []struct {
		name        string
		active      string
		prev        string
		wantRemoved []string
	}{
		{
			name:        "keeps pkg and prev",
			active:      "2.0.0",
			prev:        "releases/1.0.0",
			wantRemoved: []string{"3.0.0", "4.0.0"},
		},
		{
			name:        "keeps pkg without prev",
			active:      "2.0.0",
			wantRemoved: []string{"1.0.0", "3.0.0", "4.0.0"},
		},
		{
			name:        "prev outside the releases dir is ignored",
			active:      "2.0.0",
			prev:        "other/1.0.0",
			wantRemoved: []string{"1.0.0", "3.0.0", "4.0.0"},
		},
		{
			name:        "prev to a removed version is ignored",
			active:      "2.0.0",
			prev:        "releases/9.9.9",
			wantRemoved: []string{"1.0.0", "3.0.0", "4.0.0"},
		},
	}
	skipWithoutGnuMv(t)
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			l, root := newTestLayout(t)
			for _, v := range []string{"1.0.0", "2.0.0", "3.0.0", "4.0.0"} {
				stage(t, l, v)
			}
			// Not release dirs; prune must leave them.
			others := []string{".staging-6.0.0", "notes.txt", "linked"}
			if err := os.Mkdir(filepath.Join(root, "releases", others[0]), 0o755); err != nil {
				t.Fatal(err)
			}
			err := os.WriteFile(filepath.Join(root, "releases", others[1]), nil, 0o644)
			if err != nil {
				t.Fatal(err)
			}
			err = os.Symlink(t.TempDir(), filepath.Join(root, "releases", others[2]))
			if err != nil {
				t.Fatal(err)
			}
			err = os.Symlink(filepath.Join("releases", tt.active), l.PkgPath())
			if err != nil {
				t.Fatal(err)
			}
			if tt.prev != "" {
				if err := os.Symlink(tt.prev, filepath.Join(root, prevLinkName)); err != nil {
					t.Fatal(err)
				}
			}
			removed, err := l.Prune(context.Background())
			if err != nil {
				t.Fatal(err)
			}
			if !reflect.DeepEqual(removed, tt.wantRemoved) {
				t.Errorf("removed %v, want %v", removed, tt.wantRemoved)
			}
			for _, v := range removed {
				if _, err := os.Lstat(filepath.Join(root, "releases", v)); !os.IsNotExist(err) {
					t.Errorf("%s still exists: %v", v, err)
				}
			}
			for _, name := range others {
				if _, err := os.Lstat(filepath.Join(root, "releases", name)); err != nil {
					t.Errorf("%s was removed: %v", name, err)
				}
			}
		})
	}
}

func TestPruneAfterActivateKeepsPrev(t *testing.T) {
	skipWithoutGnuMv(t)
	ctx := context.Background()
	l, root := newTestLayout(t)
	for _, v := range []string{"1.0.0", "2.0.0", "3.0.0"} {
		stage(t, l, v)
	}
	for _, v := range []string{"1.0.0", "2.0.0"} {
		if err := l.Activate(ctx, v); err != nil {
			t.Fatal(err)
		}
	}
	removed, err := l.Prune(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(removed, []string{"3.0.0"}) {
		t.Errorf("removed %v, want [3.0.0]", removed)
	}
	for _, v := range []string{"1.0.0", "2.0.0"} {
		if _, err := os.Stat(filepath.Join(root, "releases", v)); err != nil {
			t.Errorf("%s was removed: %v", v, err)
		}
	}
}

func exists(path string) bool {
	_, err := os.Lstat(path)
	return err == nil
}

// A failed delete must not leave a partial dir under a version name, where Activate accepts it.
func TestPruneFailureHidesPartialDir(t *testing.T) {
	skipWithoutGnuMv(t)
	ctx := context.Background()
	l, root := newTestLayout(t)
	for _, v := range []string{"1.0.0", "2.0.0", "3.0.0"} {
		stage(t, l, v)
	}
	if err := os.Symlink("releases/3.0.0", l.PkgPath()); err != nil {
		t.Fatal(err)
	}
	orig := removeTree
	t.Cleanup(func() { removeTree = orig })
	removeTree = func(context.Context, *Layout, string, string) error {
		return errors.New("rm failed")
	}
	if _, err := l.Prune(ctx); err == nil {
		t.Fatal("expected an error")
	}
	if exists(filepath.Join(root, "releases", "1.0.0")) {
		t.Error("partly deleted 1.0.0 still has its version name")
	}
	if err := l.Activate(ctx, "1.0.0"); err == nil {
		t.Error("activated a partly deleted version")
	}
}

// A package can have read-only dirs, which GNU rm -rf alone cannot delete as the owner.
func TestPruneRemovesLeftovers(t *testing.T) {
	l, root := newTestLayout(t)
	stage(t, l, "1.0.0")
	if err := os.Symlink("releases/1.0.0", l.PkgPath()); err != nil {
		t.Fatal(err)
	}
	leftover := filepath.Join(root, "releases", removingPrefix+"2.0.0")
	locked := filepath.Join(leftover, "locked")
	if err := os.MkdirAll(filepath.Join(locked, "sub"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(locked, 0o555); err != nil {
		t.Fatal(err)
	}
	defer os.Chmod(locked, 0o755)
	if _, err := l.Prune(context.Background()); err != nil {
		t.Fatal(err)
	}
	if exists(leftover) {
		t.Error("leftover of an interrupted prune is still there")
	}
}

// A leftover that cannot be deleted only warns, so later Prunes still remove releases.
func TestPruneLeftoverFailureDoesNotBlock(t *testing.T) {
	skipWithoutGnuMv(t)
	l, root := newTestLayout(t)
	// 0.9.0 was staged again after an interrupted prune left its trash dir.
	for _, v := range []string{"0.9.0", "1.0.0", "2.0.0"} {
		stage(t, l, v)
	}
	if err := os.Symlink("releases/2.0.0", l.PkgPath()); err != nil {
		t.Fatal(err)
	}
	leftover := filepath.Join(root, "releases", removingPrefix+"0.9.0")
	if err := os.MkdirAll(filepath.Join(leftover, "sub"), 0o755); err != nil {
		t.Fatal(err)
	}
	orig := removeTree
	t.Cleanup(func() { removeTree = orig })
	removeTree = func(ctx context.Context, l *Layout, desc, dir string) error {
		if dir == leftover {
			return errors.New("rm failed")
		}
		return orig(ctx, l, desc, dir)
	}
	removed, err := l.Prune(context.Background())
	if err != nil || !reflect.DeepEqual(removed, []string{"1.0.0"}) {
		t.Fatalf("got %v, %v; want [1.0.0]", removed, err)
	}
}

// A failed Activate must leave prev at the rollback target, not at the still active version.
func TestActivateFailureRestoresPrev(t *testing.T) {
	skipWithoutGnuMv(t)
	ctx := context.Background()
	tests := []struct {
		name     string
		activate []string
		wantPrev string
	}{
		{name: "prev existed", activate: []string{"1.0.0", "2.0.0"}, wantPrev: "releases/1.0.0"},
		{name: "no prev", activate: []string{"2.0.0"}},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			l, root := newTestLayout(t)
			for _, v := range []string{"1.0.0", "2.0.0", "3.0.0"} {
				stage(t, l, v)
			}
			for _, v := range tt.activate {
				if err := l.Activate(ctx, v); err != nil {
					t.Fatal(err)
				}
			}
			// A dir at the temp link path makes the pkg swap fail.
			err := os.MkdirAll(filepath.Join(root, ".pkg.tmp", "3.0.0"), 0o755)
			if err != nil {
				t.Fatal(err)
			}
			if err := l.Activate(ctx, "3.0.0"); err == nil {
				t.Fatal("expected an error")
			}
			if got := readLink(t, l, pkgLinkName); got != "releases/2.0.0" {
				t.Errorf("got pkg -> %s", got)
			}
			got, err := os.Readlink(filepath.Join(root, prevLinkName))
			if tt.wantPrev == "" && !os.IsNotExist(err) {
				t.Errorf("got prev -> %s, %v; want no prev", got, err)
			}
			if tt.wantPrev != "" && got != tt.wantPrev {
				t.Errorf("got prev -> %s, %v; want %s", got, err, tt.wantPrev)
			}
		})
	}
}

// A pkg swap that ran but then reported an error, as after a cancelled ctx, must keep the
// new prev.
func TestActivateSwapDoneDespiteErrorKeepsPrev(t *testing.T) {
	skipWithoutGnuMv(t)
	ctx := context.Background()
	l, _ := newTestLayout(t)
	for _, v := range []string{"1.0.0", "2.0.0", "3.0.0"} {
		stage(t, l, v)
	}
	for _, v := range []string{"1.0.0", "2.0.0"} {
		if err := l.Activate(ctx, v); err != nil {
			t.Fatal(err)
		}
	}
	orig := swapLinkFn
	t.Cleanup(func() { swapLinkFn = orig })
	swapLinkFn = func(ctx context.Context, l *Layout, name, version string) error {
		if err := orig(ctx, l, name, version); err != nil {
			t.Fatal(err)
		}
		if name == pkgLinkName {
			return context.Canceled
		}
		return nil
	}
	if err := l.Activate(ctx, "3.0.0"); err != nil {
		t.Fatalf("got %v, want nil", err)
	}
	if got := readLink(t, l, pkgLinkName); got != "releases/3.0.0" {
		t.Errorf("got pkg -> %s", got)
	}
	if got := readLink(t, l, prevLinkName); got != "releases/2.0.0" {
		t.Errorf("got prev -> %s", got)
	}
}

// A swap that fails under a cancelled ctx must still put prev back, also when the prev swap
// itself was done before the error.
func TestActivateCancelledRestoresPrev(t *testing.T) {
	skipWithoutGnuMv(t)
	for _, failed := range []string{prevLinkName, pkgLinkName} {
		t.Run(failed, func(t *testing.T) {
			l, _ := newTestLayout(t)
			for _, v := range []string{"1.0.0", "2.0.0", "3.0.0"} {
				stage(t, l, v)
			}
			for _, v := range []string{"1.0.0", "2.0.0"} {
				if err := l.Activate(context.Background(), v); err != nil {
					t.Fatal(err)
				}
			}
			ctx, cancel := context.WithCancel(context.Background())
			defer cancel()
			orig := swapLinkFn
			t.Cleanup(func() { swapLinkFn = orig })
			swapLinkFn = func(ctx context.Context, l *Layout, name, version string) error {
				if name != failed {
					return orig(ctx, l, name, version)
				}
				// The prev swap is done before the error; the pkg swap is not.
				if name == prevLinkName {
					if err := orig(ctx, l, name, version); err != nil {
						t.Fatal(err)
					}
				}
				cancel()
				return context.Canceled
			}
			if err := l.Activate(ctx, "3.0.0"); err == nil {
				t.Fatal("expected an error")
			}
			if got := readLink(t, l, pkgLinkName); got != "releases/2.0.0" {
				t.Errorf("got pkg -> %s", got)
			}
			if got := readLink(t, l, prevLinkName); got != "releases/1.0.0" {
				t.Errorf("got prev -> %s, want releases/1.0.0", got)
			}
		})
	}
}

func TestActivateReportsLostRollbackTarget(t *testing.T) {
	skipWithoutGnuMv(t)
	if os.Geteuid() == 0 {
		t.Skip("root ignores the read-only dir that makes the restore fail")
	}
	l, root := newTestLayout(t)
	for _, v := range []string{"1.0.0", "2.0.0", "3.0.0"} {
		stage(t, l, v)
	}
	for _, v := range []string{"1.0.0", "2.0.0"} {
		if err := l.Activate(context.Background(), v); err != nil {
			t.Fatal(err)
		}
	}
	orig := swapLinkFn
	t.Cleanup(func() { swapLinkFn = orig; os.Chmod(root, 0o755) })
	swapLinkFn = func(ctx context.Context, l *Layout, name, version string) error {
		if name == prevLinkName {
			return orig(ctx, l, name, version)
		}
		// A read-only root fails the pkg swap and then the prev restore.
		if err := os.Chmod(root, 0o555); err != nil {
			t.Fatal(err)
		}
		return errors.New("pkg swap failed")
	}
	err := l.Activate(context.Background(), "3.0.0")
	if err == nil || !strings.Contains(err.Error(), "rollback target lost") {
		t.Fatalf("got %v, want the lost rollback target reported", err)
	}
}

func TestPruneRefusals(t *testing.T) {
	ctx := context.Background()
	l, root := newTestLayout(t)
	stage(t, l, "1.0.0")
	stage(t, l, "2.0.0")
	stage(t, l, "3.0.0")
	if _, err := l.Prune(ctx); !errors.Is(err, errNoActiveVersion) {
		t.Errorf("no pkg: got %v, want errNoActiveVersion", err)
	}
	if err := os.Mkdir(l.PkgPath(), 0o755); err != nil {
		t.Fatal(err)
	}
	if _, err := l.Prune(ctx); !errors.Is(err, ErrPkgNotSymlink) {
		t.Errorf("flat pkg dir: got %v, want ErrPkgNotSymlink", err)
	}
	entries, err := os.ReadDir(filepath.Join(root, "releases"))
	if err != nil || len(entries) != 3 {
		t.Errorf("prune removed dirs without a pkg link: %v, %v", entries, err)
	}
}
