#!/usr/bin/env bash
# Copyright (c) YugabyteDB, Inc.

set -euo pipefail

print_help() {
  cat <<-EOT
Builds the drain-guard binary and its image for one architecture, and optionally pushes the image.
Usage: ${0##*/} <options>
Options:
  -h, --help
    Show usage.
  -r, --repository <name>
    Image repository, e.g. quay.io/yugabyte/drain-guard-itest for a release build. Required:
    releases are pushed to the -itest repository and reach the public one only by promotion.
  -t, --tag <tag>
    Image tag: the YugabyteDB Anywhere version, e.g. 2026.2.2.0-b1. Required.
  -a, --arch <x86_64|aarch64>
    Architecture to build for (default: this machine's).
  -p, --push
    Push the image after building it.
The image is tagged <repository>:<tag>-<arch>, and for x86_64 also <repository>:<tag>, as the
yugabyte image is. Promotion combines the two architectures.
EOT
}

docker_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
drain_guard_dir="$(dirname "${docker_dir}")"
# Same RF-curated FIPS base as the other YugabyteDB Anywhere images.
base_image="quay.io/yugabyte/rfcurated-python:ubi9-fips-rfcurated"

repository=""
tag=""
arch="$(uname -m)"
push="false"

while [[ $# -gt 0 ]]; do
  case "$1" in
    -h|--help)
      print_help
      exit 0
      ;;
    -r|--repository)
      repository="$2"
      shift
      ;;
    -t|--tag)
      tag="$2"
      shift
      ;;
    -a|--arch)
      arch="$2"
      shift
      ;;
    -p|--push)
      push="true"
      ;;
    *)
      echo "Unknown option $1" >&2
      print_help >&2
      exit 1
      ;;
  esac
  shift
done

if [[ -z "${repository}" || -z "${tag}" ]]; then
  echo "--repository and --tag are required" >&2
  print_help >&2
  exit 1
fi

case "${arch}" in
  x86_64)
    goarch="amd64"
    ;;
  aarch64|arm64)
    arch="aarch64"
    goarch="arm64"
    ;;
  *)
    echo "Unsupported architecture '${arch}'" >&2
    exit 1
    ;;
esac

images=("${repository}:${tag}-${arch}")
if [[ "${arch}" == "x86_64" ]]; then
  images+=("${repository}:${tag}")
fi
tag_args=()
for image in "${images[@]}"; do
  tag_args+=(--tag "${image}")
done

make -C "${drain_guard_dir}" build-linux GOARCH="${goarch}"

# The build context holds only the binary, so nothing else from the checkout leaks into it.
context="$(mktemp -d)"
trap 'rm -rf "${context}"' EXIT
install -m 0755 "${drain_guard_dir}/build/drain-guard-linux-${goarch}" "${context}/drain-guard"

# The base tag is rebuilt in place as CVEs are fixed. Build from the digest it has now, and record
# it, so that an image can be traced to its base.
docker pull --platform "linux/${goarch}" "${base_image}"
base_ref="$(docker image inspect --format '{{index .RepoDigests 0}}' "${base_image}")"
source_commit="$(git -C "${docker_dir}" rev-parse HEAD)"

echo "Building ${images[0]} from ${base_ref}"
docker build --platform "linux/${goarch}" \
  --build-arg "BASE_IMAGE=${base_ref}" \
  --label "com.yugabyte.base.digest=${base_ref}" \
  --label "com.yugabyte.source.commit=${source_commit}" \
  --file "${docker_dir}/Dockerfile" \
  "${tag_args[@]}" \
  "${context}"

if [[ "${push}" == "true" ]]; then
  for image in "${images[@]}"; do
    echo "Pushing ${image}"
    docker push "${image}"
  done
fi
