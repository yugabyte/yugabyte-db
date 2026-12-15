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
	"sync"
	"testing"
	"time"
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

// stage creates the release dir of version with the given mtime.
func stage(t *testing.T, l *Layout, version string, modTime time.Time) string {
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
	if err := os.Chtimes(dir, modTime, modTime); err != nil {
		t.Fatal(err)
	}
	return dir
}

// markActivated sets the activation time of a staged version.
func markActivated(t *testing.T, l *Layout, version string, at time.Time) {
	t.Helper()
	dir, err := l.ReleaseDir(version)
	if err != nil {
		t.Fatal(err)
	}
	marker := filepath.Join(dir, activatedMarkerName)
	if err := os.WriteFile(marker, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.Chtimes(marker, at, at); err != nil {
		t.Fatal(err)
	}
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
	stage(t, l, "1.0.0", time.Now())
	stage(t, l, "2.0.0", time.Now())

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
		if e.Name() != "bin" && e.Name() != activatedMarkerName {
			t.Errorf("unexpected entry %s in 1.0.0", e.Name())
		}
	}
	for _, name := range []string{".pkg.tmp", ".prev.tmp"} {
		if _, err := os.Lstat(filepath.Join(root, name)); !os.IsNotExist(err) {
			t.Errorf("temporary link %s left behind: %v", name, err)
		}
	}
	if _, err := os.Stat(filepath.Join(root, "releases", "2.0.0", activatedMarkerName)); err != nil {
		t.Errorf("activate did not mark 2.0.0: %v", err)
	}
}

func TestActivateReusesStaleTmpLink(t *testing.T) {
	skipWithoutGnuMv(t)
	l, root := newTestLayout(t)
	stage(t, l, "1.0.0", time.Now())
	stage(t, l, "2.0.0", time.Now())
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
	stage(t, l, "1.0.0", time.Now())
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
	stage(t, l, "1.0.0", time.Now())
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
	now := time.Now()
	tests := []struct {
		name        string
		active      string
		prev        string
		maxRetained int
		keep        []string
		wantRemoved []string
	}{
		{
			name:        "keeps the active version and the most recently activated other",
			active:      "2.0.0",
			maxRetained: 2,
			wantRemoved: []string{"3.0.0", "1.0.0", "5.0.0"},
		},
		{
			name:        "keeps prev over a more recently activated version",
			active:      "2.0.0",
			prev:        "releases/1.0.0",
			maxRetained: 2,
			wantRemoved: []string{"4.0.0", "3.0.0", "5.0.0"},
		},
		{
			name:        "keep protects a staged version",
			active:      "2.0.0",
			maxRetained: 2,
			keep:        []string{"5.0.0"},
			wantRemoved: []string{"4.0.0", "3.0.0", "1.0.0"},
		},
		{
			name:        "keep makes room for a version that is still in its staging dir",
			active:      "2.0.0",
			maxRetained: 2,
			keep:        []string{"6.0.0", "6.0.0"},
			wantRemoved: []string{"4.0.0", "3.0.0", "1.0.0", "5.0.0"},
		},
		{
			name:        "protected versions over the cap stay",
			active:      "2.0.0",
			prev:        "releases/1.0.0",
			maxRetained: 2,
			keep:        []string{"5.0.0"},
			wantRemoved: []string{"4.0.0", "3.0.0"},
		},
		{
			name:        "no active version",
			maxRetained: 3,
			wantRemoved: []string{"1.0.0", "5.0.0"},
		},
		{
			name:        "under the cap",
			active:      "4.0.0",
			maxRetained: 5,
			wantRemoved: []string{},
		},
		{
			name:        "prev outside the releases dir is ignored",
			active:      "2.0.0",
			prev:        "other/1.0.0",
			maxRetained: 2,
			wantRemoved: []string{"3.0.0", "1.0.0", "5.0.0"},
		},
		{
			name:        "prev to a removed version is ignored",
			active:      "2.0.0",
			prev:        "releases/9.9.9",
			maxRetained: 2,
			wantRemoved: []string{"3.0.0", "1.0.0", "5.0.0"},
		},
	}
	skipWithoutGnuMv(t)
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			l, root := newTestLayout(t)
			// Activated most recently first: 4.0.0, 3.0.0, 2.0.0, 1.0.0.
			for i, v := range []string{"1.0.0", "2.0.0", "3.0.0", "4.0.0"} {
				stage(t, l, v, now.Add(-time.Hour))
				markActivated(t, l, v, now.Add(time.Duration(i-10)*time.Minute))
			}
			// Staged last but never activated, so its dir is the newest.
			stage(t, l, "5.0.0", now)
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
			if tt.active != "" {
				err := os.Symlink(filepath.Join("releases", tt.active), l.PkgPath())
				if err != nil {
					t.Fatal(err)
				}
			}
			if tt.prev != "" {
				if err := os.Symlink(tt.prev, filepath.Join(root, prevLinkName)); err != nil {
					t.Fatal(err)
				}
			}
			removed, err := l.Prune(context.Background(), tt.maxRetained, tt.keep...)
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

// A version staged after the last activation must not push out the rollback target.
func TestPruneAfterActivateKeepsPrev(t *testing.T) {
	skipWithoutGnuMv(t)
	ctx := context.Background()
	l, root := newTestLayout(t)
	stage(t, l, "1.0.0", time.Now())
	stage(t, l, "2.0.0", time.Now())
	for _, v := range []string{"1.0.0", "2.0.0"} {
		if err := l.Activate(ctx, v); err != nil {
			t.Fatal(err)
		}
	}
	stage(t, l, "3.0.0", time.Now().Add(time.Hour))
	removed, err := l.Prune(ctx, 2)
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

func TestConcurrentActivateAndPrune(t *testing.T) {
	skipWithoutGnuMv(t)
	ctx := context.Background()
	l, _ := newTestLayout(t)
	versions := []string{"1.0.0", "2.0.0", "3.0.0", "4.0.0"}
	for i := 0; i < 30; i++ {
		for _, v := range versions {
			if dir, _ := l.ReleaseDir(v); !exists(dir) {
				stage(t, l, v, time.Now())
			}
		}
		var wg sync.WaitGroup
		wg.Add(2)
		go func() {
			defer wg.Done()
			// Fails when Prune removed the version first; that is fine.
			_ = l.Activate(ctx, versions[i%len(versions)])
		}()
		go func() {
			defer wg.Done()
			if _, err := l.Prune(ctx, 2); err != nil {
				t.Error(err)
			}
		}()
		wg.Wait()
		if _, err := os.Lstat(l.PkgPath()); err == nil {
			if _, err := os.Stat(l.PkgPath()); err != nil {
				t.Fatalf("iteration %d: pkg is dangling: %v", i, err)
			}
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
	if os.Geteuid() == 0 {
		t.Skip("root can delete from a read-only dir")
	}
	ctx := context.Background()
	l, root := newTestLayout(t)
	for _, v := range []string{"1.0.0", "2.0.0", "3.0.0"} {
		stage(t, l, v, time.Now())
	}
	if err := os.Symlink("releases/3.0.0", l.PkgPath()); err != nil {
		t.Fatal(err)
	}
	locked := filepath.Join(root, "releases", "1.0.0", "locked")
	if err := os.MkdirAll(filepath.Join(locked, "sub"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(locked, 0o555); err != nil {
		t.Fatal(err)
	}
	defer os.Chmod(filepath.Join(root, "releases", removingPrefix+"1.0.0", "locked"), 0o755)
	if _, err := l.Prune(ctx, 2); err == nil {
		t.Fatal("expected an error")
	}
	if exists(filepath.Join(root, "releases", "1.0.0")) {
		t.Error("partly deleted 1.0.0 still has its version name")
	}
	if err := l.Activate(ctx, "1.0.0"); err == nil {
		t.Error("activated a partly deleted version")
	}
}

func TestPruneRemovesLeftovers(t *testing.T) {
	l, root := newTestLayout(t)
	stage(t, l, "1.0.0", time.Now())
	leftover := filepath.Join(root, "releases", removingPrefix+"2.0.0")
	if err := os.MkdirAll(filepath.Join(leftover, "sub"), 0o755); err != nil {
		t.Fatal(err)
	}
	if _, err := l.Prune(context.Background(), 2); err != nil {
		t.Fatal(err)
	}
	if exists(leftover) {
		t.Error("leftover of an interrupted prune is still there")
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
				stage(t, l, v, time.Now())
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

// Two Layouts for one root through other paths must share the lock.
func TestNewCanonicalLockKey(t *testing.T) {
	l, root := newTestLayout(t)
	link := filepath.Join(t.TempDir(), "link")
	if err := os.Symlink(root, link); err != nil {
		t.Fatal(err)
	}
	t.Chdir(filepath.Dir(root))
	for _, path := range []string{link, filepath.Base(root), root + "/"} {
		if other := New(path, l.username, l.logOut); other.lockKey != l.lockKey {
			t.Errorf("%s: lock key %s, want %s", path, other.lockKey, l.lockKey)
		}
	}
}

func TestPruneRefusals(t *testing.T) {
	ctx := context.Background()
	l, root := newTestLayout(t)
	for _, max := range []int{0, 1} {
		if _, err := l.Prune(ctx, max); err == nil {
			t.Errorf("max retained %d: expected an error", max)
		}
	}
	stage(t, l, "1.0.0", time.Now())
	stage(t, l, "2.0.0", time.Now())
	stage(t, l, "3.0.0", time.Now())
	if err := os.Mkdir(l.PkgPath(), 0o755); err != nil {
		t.Fatal(err)
	}
	if _, err := l.Prune(ctx, 2); !errors.Is(err, ErrPkgNotSymlink) {
		t.Errorf("flat pkg dir: got %v, want ErrPkgNotSymlink", err)
	}
	entries, err := os.ReadDir(filepath.Join(root, "releases"))
	if err != nil || len(entries) != 3 {
		t.Errorf("prune removed dirs with a flat pkg: %v, %v", entries, err)
	}
}
