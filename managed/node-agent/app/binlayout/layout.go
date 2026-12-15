// Copyright (c) YugabyteDB, Inc.

// Package binlayout manages the versioned on-node layout of a managed binary:
//
//	<root>/releases/<version>/   one dir per staged version
//	<root>/pkg -> releases/<version>    the active version
//	<root>/prev -> releases/<version>   the version before it, the rollback target
//
// After the flat-to-versioned migration (PLAT-23541), the systemd unit is expected to run the
// binary through pkg, so an upgrade or a rollback is one atomic symlink swap.
package binlayout

import (
	"context"
	"errors"
	"fmt"
	"io/fs"
	"node-agent/app/task/module"
	"node-agent/util"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"sync"
)

const (
	releasesDirName = "releases"
	pkgLinkName     = "pkg"
	prevLinkName    = "prev"
	// Prune renames a release dir to .removing-<version> and then deletes it, so a partly
	// deleted dir never looks like a release.
	removingPrefix = ".removing-"
	// Activate touches this file in a release dir. Its mtime ranks versions for Prune; the dir
	// mtime cannot, because staging changes it too.
	activatedMarkerName = ".activated"
	// MinRetainedVersions is the active version plus the prior one, which the running process
	// may still use until the restart succeeds.
	MinRetainedVersions = 2
)

// A version is one path component, so it cannot point outside the releases dir. Names that
// start with a dot are free for a caller's staging dirs.
var versionRegex = regexp.MustCompile(`^[0-9A-Za-z][0-9A-Za-z._+-]{0,127}$`)

// ErrPkgNotSymlink means pkg exists but is not a symlink, for example a flat install.
var ErrPkgNotSymlink = errors.New("pkg is not a symlink")

// rootLocks keeps pkg and prev consistent within this process. It does not serialize a
// whole upgrade (stage, Activate, restart, Prune); PLAT-23543 adds that lock.
var rootLocks sync.Map

// Layout is the versioned layout under one root dir, such as <yb_home>/otel-collector.
// Activate and Prune are safe to call from several goroutines. Callers in other processes
// must not run them at the same time on the same root.
type Layout struct {
	root     string
	username string
	logOut   util.Buffer
	// lockKey is the canonical root, so a relative or symlinked path to it shares the lock.
	lockKey string
}

// New returns the layout under root. Changes run as username, which owns root, so a root
// node-agent does not write through paths that user can replace.
func New(root, username string, logOut util.Buffer) *Layout {
	root = filepath.Clean(root)
	return &Layout{root: root, username: username, logOut: logOut, lockKey: canonicalPath(root)}
}

// canonicalPath returns path made absolute, with symlinks resolved if path exists.
func canonicalPath(path string) string {
	if abs, err := filepath.Abs(path); err == nil {
		path = abs
	}
	if resolved, err := filepath.EvalSymlinks(path); err == nil {
		path = resolved
	}
	return path
}

func (l *Layout) lock() func() {
	mu, _ := rootLocks.LoadOrStore(l.lockKey, &sync.Mutex{})
	mu.(*sync.Mutex).Lock()
	return mu.(*sync.Mutex).Unlock
}

// PkgPath is the path of the pkg symlink, which the systemd unit is expected to run through.
func (l *Layout) PkgPath() string {
	return filepath.Join(l.root, pkgLinkName)
}

// ReleaseDir is the dir that holds version. Stage into a dot-named dir in the releases dir
// and rename it here, so a partly staged version never looks complete.
func (l *Layout) ReleaseDir(version string) (string, error) {
	if !versionRegex.MatchString(version) {
		return "", fmt.Errorf("invalid version %q", version)
	}
	return filepath.Join(l.root, releasesDirName, version), nil
}

// ActiveVersion returns the version that pkg points at, or "" if there is no pkg.
func (l *Layout) ActiveVersion() (string, error) {
	version, err := l.linkVersion(pkgLinkName)
	if errors.Is(err, errNotSymlink) {
		return "", fmt.Errorf("%s: %w", l.PkgPath(), ErrPkgNotSymlink)
	}
	return version, err
}

// PreviousVersion returns the version that was active before the current one, or "" if
// there is none.
func (l *Layout) PreviousVersion() (string, error) {
	return l.linkVersion(prevLinkName)
}

var (
	errNotSymlink    = errors.New("not a symlink")
	errNotReleaseDir = errors.New("not a release dir")
)

// linkVersion returns the version that <root>/<name> points at, or "" if it does not exist.
func (l *Layout) linkVersion(name string) (string, error) {
	link := filepath.Join(l.root, name)
	info, err := os.Lstat(link)
	if errors.Is(err, fs.ErrNotExist) {
		return "", nil
	}
	if err != nil {
		return "", err
	}
	if info.Mode()&fs.ModeSymlink == 0 {
		return "", errNotSymlink
	}
	target, err := os.Readlink(link)
	if err != nil {
		return "", err
	}
	version := filepath.Base(target)
	want, err := l.ReleaseDir(version)
	if err != nil {
		return "", fmt.Errorf("%s points at %s: %w: %w", link, target, errNotReleaseDir, err)
	}
	if !filepath.IsAbs(target) {
		target = filepath.Join(l.root, target)
	}
	if filepath.Clean(target) != want {
		return "", fmt.Errorf("%s points at %s: %w", link, target, errNotReleaseDir)
	}
	return version, nil
}

// Activate points pkg at the staged version with one rename, so a reader of pkg sees either
// the old or the new version. It first points prev at the old version, and puts prev back if
// a later step fails. It does not restart the service.
func (l *Layout) Activate(ctx context.Context, version string) (err error) {
	defer l.lock()()
	dir, err := l.ReleaseDir(version)
	if err != nil {
		return err
	}
	info, err := os.Lstat(dir)
	if err != nil {
		return fmt.Errorf("version %s is not staged: %w", version, err)
	}
	if !info.IsDir() {
		return fmt.Errorf("version %s is not staged: %s is not a dir", version, dir)
	}
	// ActiveVersion fails on a flat install or a link outside the releases dir.
	active, err := l.ActiveVersion()
	if err != nil {
		return err
	}
	if active == version {
		return nil
	}
	if active != "" {
		// An unreadable prev protects nothing, so there is nothing to put back.
		oldPrev, prevErr := l.PreviousVersion()
		if err := l.swapLink(ctx, prevLinkName, active); err != nil {
			return err
		}
		defer func() {
			if err != nil && prevErr == nil {
				l.restorePrev(ctx, oldPrev)
			}
		}()
	}
	marker := filepath.Join(dir, activatedMarkerName)
	desc := fmt.Sprintf("mark-%s-%s-activated", filepath.Base(l.root), version)
	err = l.run(ctx, desc, `touch "$YB_MARKER"`, []string{"YB_MARKER=" + marker})
	if err != nil {
		return err
	}
	return l.swapLink(ctx, pkgLinkName, version)
}

// restorePrev points prev back at version, or removes it if version is "", after a failed
// Activate. Otherwise prev names the still active version and the rollback target is lost.
func (l *Layout) restorePrev(ctx context.Context, version string) {
	// Restore even if ctx was cancelled, which is a common cause of the failure.
	ctx = context.WithoutCancel(ctx)
	var err error
	if version == "" {
		desc := fmt.Sprintf("remove-%s-%s", filepath.Base(l.root), prevLinkName)
		env := []string{"YB_LINK=" + filepath.Join(l.root, prevLinkName)}
		err = l.run(ctx, desc, `rm -f -- "$YB_LINK"`, env)
	} else {
		err = l.swapLink(ctx, prevLinkName, version)
	}
	if err != nil {
		util.FileLogger().Errorf(ctx, "Failed to restore prev link in %s: %s", l.root, err)
	}
}

// swapLink points <root>/<name> at version with one rename.
func (l *Layout) swapLink(ctx context.Context, name, version string) error {
	// mv -T renames onto the link itself; without it mv moves the new link into the old target.
	// The temp link has a fixed name, so the next swap reuses one that a crash left behind.
	cmd := `ln -sfn "$YB_LINK_TARGET" "$YB_TMP_LINK" && mv -fT "$YB_TMP_LINK" "$YB_LINK"`
	env := []string{
		"YB_LINK_TARGET=" + filepath.Join(releasesDirName, version),
		"YB_TMP_LINK=" + filepath.Join(l.root, "."+name+".tmp"),
		"YB_LINK=" + filepath.Join(l.root, name),
	}
	desc := fmt.Sprintf("point-%s-%s-at-%s", filepath.Base(l.root), name, version)
	return l.run(ctx, desc, cmd, env)
}

// Prune removes release dirs so that at most maxRetained remain, and returns the versions it
// removed. It never removes the active version, the previous version or a version in keep,
// even if they alone exceed maxRetained. A version in keep takes a slot even before it is
// renamed in from its staging dir. Other versions are kept most recently activated first. Run
// it after the restart on a new version succeeds.
func (l *Layout) Prune(ctx context.Context, maxRetained int, keep ...string) ([]string, error) {
	if maxRetained < MinRetainedVersions {
		return nil, fmt.Errorf(
			"max retained versions must be at least %d, got %d", MinRetainedVersions, maxRetained)
	}
	keepSet := map[string]bool{}
	for _, v := range keep {
		if _, err := l.ReleaseDir(v); err != nil {
			return nil, err
		}
		keepSet[v] = true
	}
	defer l.lock()()
	protected, err := l.protectedVersions(ctx, keep)
	if err != nil {
		return nil, err
	}
	if err := l.removeLeftovers(ctx); err != nil {
		return nil, err
	}
	releases, err := l.releases()
	if err != nil {
		return nil, err
	}
	slots := maxRetained - len(keepSet)
	for _, r := range releases {
		if protected[r.version] && !keepSet[r.version] {
			slots--
		}
	}
	removed := []string{}
	for _, r := range releases {
		if protected[r.version] {
			continue
		}
		if slots > 0 {
			slots--
			continue
		}
		// Best-effort re-read: limits the damage if another process breaks the rule above.
		if protected, err = l.protectedVersions(ctx, keep); err != nil {
			return removed, err
		}
		if protected[r.version] {
			continue
		}
		// Runs as the user; rm -r removes a symlink inside the dir, not what it points at.
		desc := fmt.Sprintf("prune-%s-%s", filepath.Base(l.root), r.version)
		trash := filepath.Join(filepath.Dir(r.dir), removingPrefix+r.version)
		// removeLeftovers already removed any old dir at the trash path, which mv -T needs.
		cmd := `mv -fT -- "$YB_RELEASE_DIR" "$YB_TRASH" && rm -rf -- "$YB_TRASH"`
		env := []string{"YB_RELEASE_DIR=" + r.dir, "YB_TRASH=" + trash}
		if err := l.run(ctx, desc, cmd, env); err != nil {
			return removed, err
		}
		removed = append(removed, r.version)
	}
	return removed, nil
}

// removeLeftovers removes the dirs that an interrupted Prune renamed but did not delete.
func (l *Layout) removeLeftovers(ctx context.Context) error {
	releasesDir := filepath.Join(l.root, releasesDirName)
	entries, err := os.ReadDir(releasesDir)
	if errors.Is(err, fs.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	for _, e := range entries {
		if !strings.HasPrefix(e.Name(), removingPrefix) {
			continue
		}
		desc := fmt.Sprintf("remove-%s-%s", filepath.Base(l.root), e.Name())
		env := []string{"YB_TRASH=" + filepath.Join(releasesDir, e.Name())}
		if err := l.run(ctx, desc, `rm -rf -- "$YB_TRASH"`, env); err != nil {
			return err
		}
	}
	return nil
}

// protectedVersions returns the active version, the previous version and keep. A prev that is
// not a symlink or points outside the releases dir protects nothing, so it does not block
// pruning. Any other error on prev fails, so Prune never deletes a rollback target it could
// not read.
func (l *Layout) protectedVersions(
	ctx context.Context,
	keep []string,
) (map[string]bool, error) {
	active, err := l.ActiveVersion()
	if err != nil {
		return nil, err
	}
	protected := map[string]bool{}
	if active != "" {
		protected[active] = true
	}
	prev, err := l.PreviousVersion()
	if errors.Is(err, errNotSymlink) || errors.Is(err, errNotReleaseDir) {
		util.FileLogger().Warnf(ctx, "Ignoring prev link in %s: %s", l.root, err)
	} else if err != nil {
		return nil, err
	} else if prev != "" {
		protected[prev] = true
	}
	for _, v := range keep {
		protected[v] = true
	}
	return protected, nil
}

// run runs cmd as the layout user and adds the command's stderr to the error.
func (l *Layout) run(ctx context.Context, desc, cmd string, env []string) error {
	cmdInfo, err := module.RunShellCmdWithEnv(ctx, l.username, desc, cmd, env, l.logOut)
	if err != nil {
		return fmt.Errorf("%s: %w: %s", desc, err, strings.TrimSpace(cmdInfo.StdErr.String()))
	}
	return nil
}

type release struct {
	version string
	dir     string
	// Last activation time in UnixNano, or 0 if the version was never activated.
	activated int64
}

// releases lists the release dirs, most recently activated first. It skips symlinks, files
// and names that are not versions, such as staging dirs.
func (l *Layout) releases() ([]release, error) {
	releasesDir := filepath.Join(l.root, releasesDirName)
	entries, err := os.ReadDir(releasesDir)
	if errors.Is(err, fs.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	releases := []release{}
	for _, e := range entries {
		if !e.IsDir() || !versionRegex.MatchString(e.Name()) {
			continue
		}
		r := release{version: e.Name(), dir: filepath.Join(releasesDir, e.Name())}
		info, err := os.Stat(filepath.Join(r.dir, activatedMarkerName))
		if err == nil {
			r.activated = info.ModTime().UnixNano()
		} else if !errors.Is(err, fs.ErrNotExist) {
			return nil, err
		}
		releases = append(releases, r)
	}
	sort.SliceStable(releases, func(i, j int) bool {
		if releases[i].activated != releases[j].activated {
			return releases[i].activated > releases[j].activated
		}
		return releases[i].version > releases[j].version
	})
	return releases, nil
}
