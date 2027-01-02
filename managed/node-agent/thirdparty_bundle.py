# Copyright (c) YugabyteDB, Inc.

"""Picks the /opt/third-party files that go into a node-agent bundle."""

import logging
import os

import yaml

# Not used on DB nodes.
EXCLUDED_NAMES = ("alertmanager", "prometheus")


def find_target_arch(filename):
    if "x86_64" in filename or "amd64" in filename:
        return "amd64"
    if "aarch64" in filename or "arm64" in filename:
        return "arm64"
    return None


def manifest_packages(manifest_path, platform):
    """Returns the packages the manifest lists for platform (os-arch), and the name prefix of
    every managed binary's packages, to find versions the manifest does not list."""
    with open(manifest_path) as f:
        manifest = yaml.safe_load(f)
    required = set()
    prefixes = set()
    for name, binary in manifest["binaries"].items():
        version = binary["version"]
        for pkg_platform, pkg in binary["packages"].items():
            # app/managedbinary/manifest.go is the full check. This one only needs a prefix
            # before the version, which then skips old versions; it must not match other files.
            prefix = pkg.split(version)[0]
            if prefix == pkg or len(prefix) < 2 or prefix[-1] not in "_-":
                raise ValueError("{} package {} must have a name prefix and _ or - before "
                                 "version {}".format(name, pkg, version))
            prefixes.add(prefix)
            if pkg_platform == platform:
                required.add(pkg)
    return required, prefixes


def select_files(thirdparty_dir, manifest_path, platform):
    """Returns the sorted file names in thirdparty_dir to bundle for platform (os-arch).
    Raises ValueError if a package that the manifest lists is missing."""
    required, prefixes = manifest_packages(manifest_path, platform)
    files = sorted(f for f in os.listdir(thirdparty_dir)
                   if os.path.isfile(os.path.join(thirdparty_dir, f)))
    missing = sorted(required - set(files))
    if missing:
        raise ValueError("{} has no {} packages from {}: {}. Run `sbt cleanThirdParty "
                         "downloadThirdPartyDeps` to download them again."
                         .format(thirdparty_dir, platform, manifest_path, ", ".join(missing)))
    arch = platform.split("-")[-1]
    selected = []
    for f in files:
        if f in required:
            selected.append(f)
        elif any(f.startswith(p) for p in prefixes):
            # wget -N keeps old downloads, so an old version of a managed binary can be here.
            logging.info("Skipping {}: the manifest does not list it for {}".format(f, platform))
        elif any(n in f for n in EXCLUDED_NAMES):
            logging.info("Skipping {}: not used on DB nodes".format(f))
        elif find_target_arch(f) not in (None, arch):
            logging.info("Skipping {}: not for {}".format(f, platform))
        else:
            # Not in the manifest yet, but YNP modules or earlyoom-installer.sh can read it.
            selected.append(f)
    return selected
