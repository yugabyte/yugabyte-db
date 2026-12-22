# Copyright (c) YugabyteDB, Inc.
#
# Carries the drain-guard binary for the yb-drain-guard chart, whose init container runs this image's
# cp to copy /opt/drain-guard/bin/drain-guard into the drain-guard pod. Use docker/build-image.sh.

ARG BASE_IMAGE
FROM ${BASE_IMAGE} AS base
COPY drain-guard /opt/drain-guard/bin/drain-guard
# The curated base's package repo definitions must not ship in a public image. No -f, so that a
# base that renames them fails the build.
RUN rm /etc/yum.repos.d/rf-*

# One layer, so the deleted repo files are not left in a lower layer.
FROM scratch
COPY --from=base / /
ENV PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
USER 10001
