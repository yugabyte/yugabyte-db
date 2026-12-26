BIN_DIR := $(CURDIR)/build
BIN_NAME ?= drain-guard
MAIN_PKG := ./cmd

GOOS ?= $(shell go env GOOS)
GOARCH ?= $(shell go env GOARCH)
# GOOS/GOARCH pairs for build-all, each written to $(BIN_NAME)-<os>-<arch>.
PLATFORMS ?= linux/amd64 linux/arm64 darwin/amd64 darwin/arm64

# The FIPS 140-3 validated build of the Go Cryptographic Module: v1.0.0 is CMVP certificate
# #5247. Building with it links that module and defaults the binary to GODEBUG=fips140=on, which
# "go version -m <binary>" records. Overridable so a build can be pointed at a newer module once
# one is certified, but the default is the certified one - not the newest.
GOFIPS140 ?= v1.0.0

.DELETE_ON_ERROR:

.PHONY: all
all: fmt vet test build

.PHONY: build
build:
	CGO_ENABLED=0 GOOS=$(GOOS) GOARCH=$(GOARCH) GOFIPS140=$(GOFIPS140) \
	  go build -trimpath -ldflags="-s -w" -o $(BIN_DIR)/$(BIN_NAME) $(MAIN_PKG)

# For DrainGuardLocalTest: adds the test-only pod source (--test-pods-file, -tags testpods).
# Built for this machine, with symbols, since it only runs next to a local test universe.
TEST_BIN_NAME ?= drain-guard-test

.PHONY: test-build
test-build:
	go build -tags testpods -o $(BIN_DIR)/$(TEST_BIN_NAME) $(MAIN_PKG)

.PHONY: build-linux
build-linux:
	$(MAKE) build GOOS=linux BIN_NAME=$(BIN_NAME)-linux-$(GOARCH)

.PHONY: build-all
build-all:
	$(foreach p,$(PLATFORMS),\
	  $(MAKE) build GOOS=$(word 1,$(subst /, ,$(p))) GOARCH=$(word 2,$(subst /, ,$(p))) \
	    BIN_NAME=$(BIN_NAME)-$(subst /,-,$(p)) &&) true

.PHONY: test
test:
	go test -count=1 ./...
	go test -count=1 -tags testpods ./...

.PHONY: vet
vet:
	go vet ./...
	go vet -tags testpods ./...

# Same formatter and settings as node-agent's build.sh fmt: gofmt, and lines wrapped at 100.
GOLINES ?= github.com/segmentio/golines@v0.12.2

.PHONY: fmt
fmt:
	go run $(GOLINES) -m 100 -t 4 -w .

.PHONY: clean
clean:
	rm -rf $(BIN_DIR)
