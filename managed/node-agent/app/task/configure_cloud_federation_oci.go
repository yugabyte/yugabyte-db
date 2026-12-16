// Copyright (c) YugabyteDB, Inc.

package task

import (
	"context"
	"errors"
	"fmt"
	"io/fs"
	"node-agent/app/federation/ocitoken"
	"node-agent/app/task/module"
	pb "node-agent/generated/service"
	"node-agent/util"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"time"
)

// An OCI node reaches GCS with an identity-domain JWT, minted from its instance principal. The
// token is short-lived, so a systemd timer keeps a file fresh for the GCP credential to read.
const (
	ociTokenFileName        = "oci-identity-token.jwt"
	ociTokenServiceName     = "yb-federation-oci-token.service"
	ociTokenTimerName       = "yb-federation-oci-token.timer"
	gcpFedCredsOciTemplate  = "gcp-fed-creds-oci.json.j2"
	ociTokenServiceTemplate = ociTokenServiceName + ".j2"
	ociTokenTimerTemplate   = ociTokenTimerName + ".j2"
)

const (
	// Setup refuses a token that won't outlive the 20-minute refresh interval.
	ociTokenMinLifetime = 30 * time.Minute
	// Less than this left means the refresher is not keeping up.
	ociTokenMinRemaining = 5 * time.Minute
)

// ociTokenFresh reports whether the token file holds a token with time left, by its own expiry.
func ociTokenFresh(tokenFile string) bool {
	token, err := ocitoken.ReadTokenFile(tokenFile)
	return err == nil && ocitoken.RequireLifetime(token, ociTokenMinRemaining, time.Now()) == nil
}

// validateOciSourceInputs rejects a missing or malformed identity domain before it is used.
func validateOciSourceInputs(cfg *pb.OciSourceConfig) error {
	if cfg == nil {
		return errors.New("ociSource config is required when the source cloud is OCI")
	}
	if err := ocitoken.ValidateIdentityDomainURL(cfg.GetIdentityDomainUrl()); err != nil {
		return fmt.Errorf("invalid identity domain for OCI federation: %w", err)
	}
	return nil
}

// unitPathRegex is what a path written into a systemd unit may contain: no quote, newline, % or $,
// which systemd would parse as syntax.
var unitPathRegex = regexp.MustCompile(`^/[A-Za-z0-9._/@+-]+$`)

func validateUnitPath(what, path string) error {
	if !unitPathRegex.MatchString(path) {
		return fmt.Errorf(
			"%s %q cannot be used in a systemd unit: it must be an absolute path made of letters, "+
				"digits and . _ / @ + - only", what, path)
	}
	return nil
}

// ociFipsEnabled is passed to oci-token, which runs as the DB user and must not read a config.
func ociFipsEnabled() bool {
	return util.CurrentConfig().Bool(util.PlatformFipsEnabledKey)
}

func (h *ConfigureCloudFederation) isOciSource() bool {
	return h.param.GetSourceCloud() == pb.ConfigureCloudFederationInput_OCI
}

// ociRefresherUnits reports which of the refresher's timer and service units are installed.
func (h *ConfigureCloudFederation) ociRefresherUnits() (timer, service bool) {
	unitDir, _, err := h.systemdUnitDir()
	if err != nil {
		return false, false
	}
	return federationPathExists(filepath.Join(unitDir, ociTokenTimerName)),
		federationPathExists(filepath.Join(unitDir, ociTokenServiceName))
}

func (h *ConfigureCloudFederation) ociRefresherPresent() bool {
	timer, service := h.ociRefresherUnits()
	return timer || service
}

func (h *ConfigureCloudFederation) ociRefresherComplete() bool {
	timer, service := h.ociRefresherUnits()
	return timer && service
}

// setupOciToken fetches an OCI node's first identity token and installs the refresher that keeps
// it fresh, and returns the token file. The first token comes before anything is installed, so a
// bad identity domain fails the task.
func (h *ConfigureCloudFederation) setupOciToken(
	ctx context.Context,
	fedDir string,
) (string, error) {
	cfg := h.param.GetOciSource()
	if err := validateOciSourceInputs(cfg); err != nil {
		return "", err
	}
	tokenFile := filepath.Join(fedDir, ociTokenFileName)
	identityDomainURL := cfg.GetIdentityDomainUrl()
	fipsEnabled := ociFipsEnabled()
	if err := validateUnitPath("node-agent binary path", util.NodeAgentBinaryPath()); err != nil {
		return "", err
	}
	if err := validateUnitPath("token file path", tokenFile); err != nil {
		return "", err
	}

	if err := module.RunShellSteps(ctx, h.username, []struct {
		Desc string
		Cmd  string
	}{
		{
			"fetch-initial-oci-identity-token",
			fmt.Sprintf(
				"%s federation oci-token --identity-domain-url %s --output %s --min-lifetime %s"+
					" --fips_enabled=%t",
				shellSingleQuote(util.NodeAgentBinaryPath()),
				shellSingleQuote(identityDomainURL),
				shellSingleQuote(tokenFile),
				ociTokenMinLifetime,
				fipsEnabled,
			),
		},
	}, h.logOut); err != nil {
		return "", fmt.Errorf("could not obtain an OCI identity token for federation: %w", err)
	}
	if err := h.installOciRefresher(ctx, identityDomainURL, tokenFile, fipsEnabled); err != nil {
		return "", err
	}
	return tokenFile, nil
}

// setupOciSource sets up an OCI node's identity for GCP and returns the credential file path.
func (h *ConfigureCloudFederation) setupOciSource(
	ctx context.Context,
	fedDir string,
	audience string,
) (string, error) {
	tokenFile, err := h.setupOciToken(ctx, fedDir)
	if err != nil {
		return "", err
	}
	credsFile := filepath.Join(fedDir, gcpFedCredsFileName)
	if err := module.InstallFile(
		ctx,
		map[string]any{"audience": audience, "token_file": tokenFile},
		filepath.Join(module.ServerTemplateSubpath, gcpFedCredsOciTemplate),
		credsFile,
		fs.FileMode(0600),
		h.username,
	); err != nil {
		return "", err
	}
	return credsFile, nil
}

// installOciRefresher installs the refresh service and timer in YBC's systemd mode and restarts
// the timer.
func (h *ConfigureCloudFederation) installOciRefresher(
	ctx context.Context,
	identityDomainURL, tokenFile string,
	fipsEnabled bool,
) error {
	unitDir, isUser, err := h.systemdUnitDir()
	if err != nil {
		return err
	}
	values := map[string]any{
		"use_system_level_systemd": !isUser,
		"user_name":                h.username,
		"node_agent_bin":           util.NodeAgentBinaryPath(),
		"identity_domain_url":      identityDomainURL,
		"token_file":               tokenFile,
		"fips_enabled":             strconv.FormatBool(fipsEnabled),
	}
	for _, u := range []struct{ template, name string }{
		{ociTokenServiceTemplate, ociTokenServiceName},
		{ociTokenTimerTemplate, ociTokenTimerName},
	} {
		if err := h.installSystemdFile(
			ctx, values, u.template, unitDir, u.name, isUser, u.name); err != nil {
			return err
		}
	}
	// restart, not start, so a changed unit takes effect on an active timer.
	return module.ControlSystemdService(ctx, h.username, ociTokenTimerName, "restart", h.logOut)
}

// dropStaleOciRefresher runs remove unless the source is OCI, the only source that uses a
// refresher.
func (h *ConfigureCloudFederation) dropStaleOciRefresher(
	ctx context.Context, remove func(context.Context) error) error {
	if h.isOciSource() {
		return nil
	}
	return remove(ctx)
}

// removeOciToken deletes the identity token the refresher kept fresh. As a DB-user step, like the
// unit removal, so a root node-agent never unlinks through the user's directories.
func (h *ConfigureCloudFederation) removeOciToken(ctx context.Context, fedDir string) error {
	return module.RunShellSteps(ctx, h.username, []struct {
		Desc string
		Cmd  string
	}{
		{
			"oci-token-remove-token-file",
			"rm -f " + shellSingleQuote(filepath.Join(fedDir, ociTokenFileName)),
		},
	}, h.logOut)
}

// removeOciRefresher stops and removes the refresher, if installed. Here the units are deleted by
// the DB user (with sudo at system level), so a root node-agent never unlinks through the user's
// directories. DestroyServer removes them like every other unit it registers.
func (h *ConfigureCloudFederation) removeOciRefresher(ctx context.Context) error {
	if !h.ociRefresherPresent() {
		return nil
	}
	unitDir, isUser, err := h.systemdUnitDir()
	if err != nil {
		return err
	}
	var paths []string
	// The timer first, so it cannot restart the service.
	for _, name := range []string{ociTokenTimerName, ociTokenServiceName} {
		path := filepath.Join(unitDir, name)
		if !federationPathExists(path) {
			continue
		}
		paths = append(paths, shellSingleQuote(path))
		if err := module.DisableSystemdService(ctx, h.username, name, "", h.logOut); err != nil {
			return err
		}
	}
	sudo, systemctl := "sudo ", "sudo systemctl"
	if isUser {
		sudo, systemctl = "", "systemctl --user"
	}
	_, err = module.RunShellStepsWithRetry(ctx, module.SystemdBackOff, h.username, []struct {
		Desc string
		Cmd  string
	}{
		{"oci-token-remove-units", sudo + "rm -f " + strings.Join(paths, " ")},
		{"oci-token-daemon-reload", systemctl + " daemon-reload"},
	}, h.logOut)
	return err
}
