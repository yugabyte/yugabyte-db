# Builds yba-mcp with the yba CLI from this tree, and packages both for the downloads page.
# Same version as the bundled CLI: get_version.sh reads version.txt in the current directory.
VERSION := $(strip $(shell cd ../yba-cli && ../../build-support/get_version.sh))

GOOS ?= $(shell uname -s | tr A-Z a-z)
GOARCH ?= $(shell test "$$(uname -m)" = "x86_64" && echo amd64 || echo arm64)
HOST_OS_ARCH := $(shell go env GOHOSTOS)-$(shell go env GOHOSTARCH)
OS_ARCH := ${GOOS}-${GOARCH}

# Same FIPS module as the CLI (yba-cli/GNUmakefile). main.go defaults the binary to
# GODEBUG=fips140=off, like the CLI; GODEBUG=fips140=on turns it on in yba-mcp and the CLI.
GOFIPS140 ?= v1.0.0

CLI_DIR := ../yba-cli
HOST_CLI := ${CLI_DIR}/bin/${HOST_OS_ARCH}/yba
TARGET_CLI := ${CLI_DIR}/bin/${OS_ARCH}/yba
MANIFEST_DIR := internal/manifest/data

BIN := bin/${OS_ARCH}/yba-mcp
PACKAGE_DIR := yba_mcp-${VERSION}-${OS_ARCH}
PACKAGE_NAME := ${PACKAGE_DIR}.tar.gz

all: package

release: package
	@cp ${PACKAGE_NAME} $(DESTINATION)

# Steps that run on the build host use the host GOOS and GOARCH, also in a cross build.
HOST_GO := GOOS=$(shell go env GOHOSTOS) GOARCH=$(shell go env GOHOSTARCH) go

# The manifest is scanned from the CLI built from the same tree. -B rebuilds both CLIs every
# time: make would keep an old binary with an old version, and serve refuses a version that
# differs from the manifest.
cli:
	$(MAKE) -B -C ${CLI_DIR} yba GOOS=$(shell go env GOHOSTOS) GOARCH=$(shell go env GOHOSTARCH)
ifneq (${OS_ARCH},${HOST_OS_ARCH})
	$(MAKE) -B -C ${CLI_DIR} yba GOOS=${GOOS} GOARCH=${GOARCH}
endif

manifest: cli
	${HOST_GO} run . scan --cli-path ${HOST_CLI} --out ${MANIFEST_DIR}

test: manifest
	${HOST_GO} vet ./...
	YBA_MCP_REQUIRE_MANIFEST=1 ${HOST_GO} test ./...

yba-mcp: test
	@mkdir -p $(dir ${BIN})
	CGO_ENABLED=0 GOOS=${GOOS} GOARCH=${GOARCH} GOFIPS140=${GOFIPS140} go build -o ${BIN} \
		-ldflags="-X 'main.Version=${VERSION}'" .
	@# Fail the build if a binary misses the FIPS module or the fips140=off default.
	@for b in ${BIN} ${TARGET_CLI}; do \
		go version -m $$b | grep -q 'GOFIPS140=${GOFIPS140}' && \
		go version -m $$b | grep -Eq 'DefaultGODEBUG=(.*,)?fips140=off(,|$$)' || \
		{ echo "FIPS build settings missing in $$b"; exit 1; }; \
	done

package: yba-mcp
	@mkdir -p ${PACKAGE_DIR}
	cp ${BIN} ${TARGET_CLI} README.md ${PACKAGE_DIR}/
	tar -czf ${PACKAGE_NAME} ${PACKAGE_DIR}
	@echo "Package ${PACKAGE_NAME}"
	@# build.sbt reads the lines after "Folder path for" and adds that folder to the YBA bundle.
	@echo "Folder path for ${PACKAGE_DIR}:"
	@realpath ${PACKAGE_DIR}

.PHONY: all release cli manifest test yba-mcp package clean
clean:
	rm -rf bin yba_mcp-*
	rm -f ${MANIFEST_DIR}/*.json
