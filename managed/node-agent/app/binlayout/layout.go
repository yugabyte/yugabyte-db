// Copyright (c) YugabyteDB, Inc.

// Package binlayout keeps versions of a managed binary so that an upgrade or a rollback is one
// atomic symlink swap. The systemd unit is expected to run the binary through pkg:
//
//	<root>/releases/<version>/          staged versions
//	<root>/pkg -> releases/<version>    active version
//	<root>/prev -> releases/<version>   rollback target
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
	"strings"
)

const (
	releasesDirName = "releases"
	pkgLinkName     = "pkg"
	prevLinkName    = "prev"
	// Prune renames a release dir to .removing-<version> and then deletes it, so a partly
	// deleted dir never looks like a release.
	removingPrefix = ".removing-"
)

// A version is one path component, so it cannot point outside the releases dir. Names that
// start with a dot are free for a caller's staging dirs.
var versionRegex = regexp.MustCompile(`^[0-9A-Za-z][0-9A-Za-z._+-]{0,127}$`)

// ErrPkgNotSymlink means pkg exists but is not a symlink.
var ErrPkgNotSymlink = errors.New("pkg is not a symlink")

// errNoActiveVersion means there is no pkg. A flat install has none, so Prune refuses to run.
var errNoActiveVersion = errors.New("no active version")

// Layout is the versioned layout under one root, such as <yb_home>/otel-collector. It has no
// lock: callers must serialize all operations per binary (PLAT-23543).
type Layout struct {
	root     string
	username string
	logOut   util.Buffer
}

// New returns the layout under root. Changes run as username, which owns root, so a root
// node-agent does not write through paths that user can replace.
func New(root, username string, logOut util.Buffer) *Layout {
	root = filepath.Clean(root)
	return &Layout{root: root, username: username, logOut: logOut}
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

// badLink reports a link that is not a symlink into releases. Such a prev protects nothing.
func badLink(err error) bool {
	return errors.Is(err, errNotSymlink) || errors.Is(err, errNotReleaseDir)
}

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

// Activate points prev at the old version, then pkg at version with one atomic rename. It puts
// prev back on failure and does not restart the service.
func (l *Layout) Activate(ctx context.Context, version string) (err error) {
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
	// ActiveVersion fails on a pkg that is not a symlink or points outside the releases dir. A
	// flat install has no pkg, so the caller must migrate it before the first Activate.
	active, err := l.ActiveVersion()
	if err != nil {
		return err
	}
	if active == version {
		return nil
	}
	if active != "" {
		// Any read error other than a bad link may hide the rollback target, so keep it.
		oldPrev, prevErr := l.PreviousVersion()
		if prevErr != nil && !badLink(prevErr) {
			return prevErr
		}
		// Set before the swap: a cancelled ctx can fail it after mv already moved prev.
		defer func() {
			if err != nil && prevErr == nil {
				if restoreErr := l.restorePrev(ctx, oldPrev); restoreErr != nil {
					err = errors.Join(err, restoreErr)
				}
			}
		}()
		if err := swapLinkFn(ctx, l, prevLinkName, active); err != nil {
			return err
		}
	}
	if err := swapLinkFn(ctx, l, pkgLinkName, version); err != nil {
		// A cancelled ctx can kill the shell after mv renamed pkg. Then the swap is done, and
		// prev must keep the old version.
		if now, readErr := l.ActiveVersion(); readErr == nil && now == version {
			util.FileLogger().Warnf(ctx, "pkg in %s points at %s despite error: %s", l.root,
				version, err)
			return nil
		}
		return err
	}
	return nil
}

// swapLinkFn is a var so that a test can fail a swap after it is done, as a cancelled ctx can.
var swapLinkFn = func(ctx context.Context, l *Layout, name, version string) error {
	return l.swapLink(ctx, name, version)
}

// restorePrev points prev back at version, or removes it if version is "", after a failed
// Activate. If it fails, prev names the still active version and the rollback target is lost.
func (l *Layout) restorePrev(ctx context.Context, version string) error {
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
		return fmt.Errorf("rollback target lost, failed to restore prev link in %s: %w", l.root,
			err)
	}
	return nil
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

// Prune removes every release that pkg and prev do not point at, as rollback uses only those.
// It skips, with a warning, a version whose trash path an earlier Prune left behind. Call it
// after the new version restarts.
func (l *Layout) Prune(ctx context.Context) ([]string, error) {
	protected, err := l.protectedVersions(ctx)
	if err != nil {
		return nil, err
	}
	l.removeLeftovers(ctx)
	versions, err := l.releases()
	if err != nil {
		return nil, err
	}
	releasesDir := filepath.Join(l.root, releasesDirName)
	removed := []string{}
	for _, v := range versions {
		if protected[v] {
			continue
		}
		desc := fmt.Sprintf("prune-%s-%s", filepath.Base(l.root), v)
		trash := filepath.Join(releasesDir, removingPrefix+v)
		// mv -T needs a free trash path. A leftover there that removeLeftovers could not delete
		// skips only this version.
		if _, err := os.Lstat(trash); err == nil {
			util.FileLogger().Warnf(ctx, "Not pruning %s: %s still exists", v, trash)
			continue
		}
		env := []string{"YB_RELEASE_DIR=" + filepath.Join(releasesDir, v), "YB_TRASH=" + trash}
		if err := l.run(ctx, desc, `mv -fT -- "$YB_RELEASE_DIR" "$YB_TRASH"`, env); err != nil {
			return removed, err
		}
		if err := removeTree(ctx, l, desc, trash); err != nil {
			return removed, err
		}
		removed = append(removed, v)
	}
	return removed, nil
}

// removeLeftovers removes the dirs that an interrupted Prune renamed but did not delete. One
// that fails only warns, so it does not stop every later Prune.
func (l *Layout) removeLeftovers(ctx context.Context) {
	releasesDir := filepath.Join(l.root, releasesDirName)
	entries, err := os.ReadDir(releasesDir)
	if err != nil {
		if !errors.Is(err, fs.ErrNotExist) {
			util.FileLogger().Warnf(ctx, "Failed to list %s: %s", releasesDir, err)
		}
		return
	}
	for _, e := range entries {
		if !strings.HasPrefix(e.Name(), removingPrefix) {
			continue
		}
		desc := fmt.Sprintf("remove-%s-%s", filepath.Base(l.root), e.Name())
		if err := removeTree(ctx, l, desc, filepath.Join(releasesDir, e.Name())); err != nil {
			util.FileLogger().Warnf(ctx, "Failed to remove %s: %s", e.Name(), err)
		}
	}
}

// removeTree deletes dir as the layout user. GNU rm -rf does not chmod, and a package can have
// read-only dirs. It is a var so that a test can fail it.
var removeTree = func(ctx context.Context, l *Layout, desc, dir string) error {
	// rm -r removes a symlink inside the dir, not what it points at. chmod fails on entries of
	// other owners that rm can still unlink, so only rm decides the result.
	cmd := `chmod -R u+w -- "$YB_TRASH" 2>/dev/null; rm -rf -- "$YB_TRASH"`
	return l.run(ctx, desc, cmd, []string{"YB_TRASH=" + dir})
}

// protectedVersions returns active and prev, and fails with no pkg. A bad prev link protects
// nothing; any other prev error fails, so Prune never deletes a rollback target it could not
// read.
func (l *Layout) protectedVersions(ctx context.Context) (map[string]bool, error) {
	active, err := l.ActiveVersion()
	if err != nil {
		return nil, err
	}
	if active == "" {
		return nil, fmt.Errorf("%s: %w", l.PkgPath(), errNoActiveVersion)
	}
	protected := map[string]bool{active: true}
	prev, err := l.PreviousVersion()
	if badLink(err) {
		util.FileLogger().Warnf(ctx, "Ignoring prev link in %s: %s", l.root, err)
	} else if err != nil {
		return nil, err
	} else if prev != "" {
		protected[prev] = true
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

// releases lists the release versions. It skips symlinks, files and names that are not
// versions, such as staging dirs.
func (l *Layout) releases() ([]string, error) {
	entries, err := os.ReadDir(filepath.Join(l.root, releasesDirName))
	if errors.Is(err, fs.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	versions := []string{}
	for _, e := range entries {
		if e.IsDir() && versionRegex.MatchString(e.Name()) {
			versions = append(versions, e.Name())
		}
	}
	return versions, nil
}
