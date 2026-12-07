import argparse
from importlib.metadata import PackageNotFoundError, distribution

from packaging.requirements import Requirement
from packaging.utils import canonicalize_name


class VersionConflict(Exception):
    pass


def require(requirement, seen):
    """Check that the requirement and everything it depends on is installed in a version that
    satisfies it, as pkg_resources.require did before setuptools 82 removed pkg_resources.
    """
    dist = distribution(requirement.name)
    if not requirement.specifier.contains(dist.version, prereleases=True):
        raise VersionConflict()
    extras = sorted(requirement.extras) or [""]
    key = (canonicalize_name(requirement.name), tuple(extras))
    if key in seen:
        return
    seen.add(key)
    for dependency in dist.requires or []:
        dependency = Requirement(dependency)
        if dependency.marker is None or any(
                dependency.marker.evaluate({"extra": extra}) for extra in extras):
            require(dependency, seen)


parser = argparse.ArgumentParser()
parser.add_argument("-r", "--requirements", help="Source Python file", required=True)
args = parser.parse_args()

modules = open(args.requirements, 'r').readlines()
seen = set()

for module in modules:
    module = module.strip()
    if not module or module.startswith("#"):
        continue
    try:
        require(Requirement(module), seen)
        print(module + " imported succesfully!")
    except PackageNotFoundError:
        print("Distribution Not Found! " + "\"" + module + "\"" + " unable to be executed.")
        break
    except VersionConflict:
        print("Version Conflict! " + "\"" + module + "\"" + " unable to be executed.")
        break
