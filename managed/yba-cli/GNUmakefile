TOP_BUILDDIR ?= .
DEVOPS_HOME=$(CURDIR)/../devops
GOLINES := ./bin/golines

VERSION := $(strip $(shell ../../build-support/get_version.sh))

# go compile options
GOOS ?= $(shell uname -s | tr A-Z a-z)
GOARCH := $(shell test "$$(uname -m)" = "x86_64" && echo amd64 || echo arm64)

# The FIPS 140-3 validated build of the Go Cryptographic Module: v1.0.0 is CMVP certificate
# #5247. Building with it links that module; main.go defaults the binary to GODEBUG=fips140=off,
# which "go version -m <binary>" records. Overridable so a build can be pointed at a newer module once
# one is certified, but the default is the certified one - not the newest.
GOFIPS140 ?= v1.0.0

# Build Tags
BUILD_TYPE ?= $(shell cat $(CURDIR)/version_metadata.json | jq '.build_type')
BUILD_ID ?= $(shell cat $(CURDIR)/version_metadata.json | jq '.build_id')

BUILD_TAGS = ${BUILD_TYPE}

# build requirements
BIN_NAME ?= yba

BIN_DIR := ${TOP_BUILDDIR}/bin
PACKAGE_DIR := ${TOP_BUILDDIR}/yba_cli-${VERSION}-${GOOS}-${GOARCH}
PACKAGE_NAME ?= ${PACKAGE_DIR}.tar.gz
OS_ARCH := ${GOOS}-${GOARCH}

GO_SOURCE_FILES := $(shell find . -name \*.go -type f -print)

all: yba package

release: yba package
	@cp $(PACKAGE_NAME) $(DESTINATION)

echo:
	@echo $(CURDIR)
	@echo $(VERSION)

yba: test ${BIN_DIR}/${OS_ARCH}/${BIN_NAME}
${BIN_DIR}/${OS_ARCH}/${BIN_NAME}: ${GO_SOURCE_FILES}
	@mkdir -p ${BIN_DIR}/${OS_ARCH}
	CGO_ENABLED=0 GOOS=${GOOS} GOARCH=${GOARCH} GOFIPS140=${GOFIPS140} go build -a -o $@ \
	-tags "${BUILD_TAGS}" -ldflags=" \
	-X 'github.com/yugabyte/yugabyte-db/managed/yba-cli/pkg/components/yba.Version=${VERSION}' \
	-X 'github.com/yugabyte/yugabyte-db/managed/yba-cli/pkg/components/yba.BuildID=${BUILD_ID}' \
	-X 'main.Version=${VERSION}'"

.PHONY: doc
doc:
	YBA_FF_TOOLS=true YBA_FF_PREVIEW=true go run main.go tools gen-doc --format markdown
	sed -i 's/\x1B\[32m//g' docs/*
	sed -i 's/\x1B\[0m//g' docs/*

package: ${PACKAGE_NAME}
${PACKAGE_NAME}: yba
	@mkdir -p $(PACKAGE_DIR)
ifneq ("$(shell cmp -s ${BIN_DIR}/${OS_ARCH}/${BIN_NAME} ${PACKAGE_DIR}/${BIN_NAME}; echo $$?)", "0")
	@echo "Packaging ${BIN_NAME} into ${PACKAGE_DIR}"
	cp -RL ${BIN_DIR}/${OS_ARCH}/${BIN_NAME} ${PACKAGE_DIR}
	tar -czvf ${PACKAGE_NAME} ${PACKAGE_DIR}
else
	@echo "Nothing to do for package"
endif
	@echo "Folder path for ${PACKAGE_DIR}:"
	@realpath "${PACKAGE_DIR}"

# PR lint runs vet; the release build does not.
.PHONY: vet
vet:
	go vet ./...

.PHONY: test
test:

.PHONY: clean clean-bin clean-package
clean: clean-bin clean-package
clean-bin:
	rm -rf bin/*

clean-package:
	rm -rf ${PACKAGE_DIR}
	rm -rf ${PACKAGE_NAME}

# Not part of `clean`: wiping the module cache forces every dependency to be
# re-downloaded from the proxy (~650MB) on the next build.
.PHONY: clean-modcache
clean-modcache:
	go clean -modcache


.PHONY: updateclient
updateclient: updatev1client updatev2client

.PHONY: updatev1client
updatev1client:
	go get github.com/yugabyte/platform-go-client

.PHONY: updatev2client
updatev2client:
	go get github.com/yugabyte/platform-go-client/v2

.PHONY: build
build:
	GOFIPS140=${GOFIPS140} go build -ldflags="-X 'main.Version=v${VERSION}'" -o ${BIN_NAME}

.PHONY: license
license:
	./licenses/generate-license-file.sh

.PHONY: fmt
fmt:
	GOBIN=$(PWD)/bin go install github.com/segmentio/golines@latest
	$(GOLINES) --max-len=100 -w .
