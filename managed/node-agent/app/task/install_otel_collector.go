// Copyright (c) YugabyteDB, Inc.

package task

import (
	"context"
	"errors"
	"fmt"
	"io/fs"
	"node-agent/app/task/module"
	pb "node-agent/generated/service"
	"node-agent/util"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"time"
)

const OtelCollectorService = "otel-collector.service"

// No .service suffix: the YNP sudoers rules allow "systemctl stop otel-collector", and sudo
// matches the command text.
const otelCollectorRootUnitName = "otel-collector"

// A crash-looping collector can live well under 1 s in each RestartSec cycle, so poll often.
const otelCollectorRunningPollInterval = 200 * time.Millisecond

const (
	// Name of the executable inside the published archive. The YugabyteDB unified collector is a
	// custom ocb distribution rather than the upstream contrib one, so it does not ship under the
	// contrib name.
	otelCollectorPackagedBinary = "otelcol-unified"
	// Name the executable is installed under on the node. This becomes the running process name,
	// which the systemd unit, the health check's `ps -C` lookup and the `process` label on the
	// per-process metrics all key off, so it must stay stable across collector version changes.
	otelCollectorInstalledBinary = "otelcol-contrib"
	// Holds the exporter credentials that config.yml references as ${env:NAME}.
	otelCollectorSecretEnvFile = "secrets.env"
	otelColFileContentEnv      = "YB_OTEL_FILE_CONTENT"
)

type InstallOtelCollector struct {
	shellTask *ShellTask
	param     *pb.InstallOtelCollectorInput
	username  string
	logOut    util.Buffer
	// Where a root-level unit lives, on nodes provisioned with root systemd.
	rootUnitPath string
	// These are tryStopRootOtelCollector, refreshLogPurgeScript, the user unit disable,
	// placeOtelCollectorUnit, startOtelCollectorUnit, rootOtelCollectorActiveOrEnabled and
	// rootOtelCollectorState; tests replace them.
	stopRootUnit        func(context.Context) rootOtelCollectorStop
	refreshPurge        func(context.Context, string) error
	disableUserUnit     func(context.Context) error
	placeUnit           func(context.Context, map[string]any) error
	startUnit           func(context.Context) error
	rootActiveOrEnabled func(context.Context) (bool, error)
	rootUnitState       func(context.Context, string) (string, error)
}

func NewInstallOtelCollectorHandler(
	param *pb.InstallOtelCollectorInput,
	username string,
) *InstallOtelCollector {
	h := &InstallOtelCollector{
		param:        param,
		username:     username,
		logOut:       util.NewBuffer(module.MaxBufferCapacity),
		rootUnitPath: filepath.Join(systemSystemdUnitDir, OtelCollectorService),
	}
	h.stopRootUnit = h.tryStopRootOtelCollector
	h.refreshPurge = h.refreshLogPurgeScript
	h.rootActiveOrEnabled = h.rootOtelCollectorActiveOrEnabled
	h.rootUnitState = h.rootOtelCollectorState
	h.placeUnit = h.placeOtelCollectorUnit
	h.startUnit = h.startOtelCollectorUnit
	h.disableUserUnit = func(ctx context.Context) error {
		// Keep the unit file so that a later enable can start the service again.
		return module.DisableSystemdService(ctx, h.username, OtelCollectorService, "", h.logOut)
	}
	return h
}

// CurrentTaskStatus implements the AsyncTask method.
func (h *InstallOtelCollector) CurrentTaskStatus() *TaskStatus {
	return &TaskStatus{
		Info:       h.logOut,
		ExitStatus: &ExitStatus{},
	}
}

func (h *InstallOtelCollector) String() string {
	return "Install otel collector Task"
}

func (h *InstallOtelCollector) Handle(ctx context.Context) (*pb.DescribeTaskResponse, error) {
	util.FileLogger().Infof(ctx, "Starting otel collector installation")

	// 1) figure out home dir
	if h.param.GetYbHomeDir() == "" {
		err := errors.New("ybHomeDir is required")
		util.FileLogger().Error(ctx, err.Error())
		return nil, err
	}

	// Fast path: caller only wants to refresh the on-node log-purge script and
	// its audit-log cleanup env. This is invoked on every audit-log settings
	// change (even for universes that don't have otel-collector installed) so
	// that fixes shipped in newer node-agent builds reach the on-node script.
	if h.param.GetRefreshScriptOnly() {
		util.FileLogger().Infof(
			ctx, "Refresh-only mode: skipping otel-collector install steps")
		if err := h.writeLogCleanupEnv(ctx, h.param.GetYbHomeDir()); err != nil {
			util.FileLogger().Error(ctx, err.Error())
			return nil, err
		}
		if err := h.refreshPurge(ctx, h.param.GetYbHomeDir()); err != nil {
			util.FileLogger().Error(ctx, err.Error())
			return nil, err
		}
		return nil, nil
	}

	if h.param.GetDisableCollector() {
		err := h.disableOtelCollector(ctx, h.param.GetYbHomeDir())
		if err == nil {
			err = h.refreshPurge(ctx, h.param.GetYbHomeDir())
		}
		if err != nil {
			util.FileLogger().Error(ctx, err.Error())
			return nil, err
		}
		return nil, nil
	}

	// Checked first, so a bad credential leaves the running collector untouched.
	if err := h.checkCredentials(); err != nil {
		util.FileLogger().Error(ctx, err.Error())
		return nil, err
	}
	// 2) Put & setup the otel collector.
	err := h.execOtelCollectorSetupSteps(ctx, h.param.GetYbHomeDir())
	if err != nil {
		util.FileLogger().Error(ctx, err.Error())
		return nil, err
	}

	// Runs ahead of the stop in 4) and the config swap in 5) so a rejected config leaves the
	// running collector and its existing config.yml untouched.
	if h.param.GetOtelColConfigFile() != "" {
		if err = h.validateOtelCollectorConfig(ctx, h.param.GetYbHomeDir()); err != nil {
			util.FileLogger().Error(ctx, err.Error())
			return nil, err
		}
	}

	// 3) Place the otel-collector.service at desired location.
	otelColMaxMemory := h.param.GetOtelColMaxMemory()
	if otelColMaxMemory == 0 {
		otelColMaxMemory = 2048 // Default to 2048MB if not specified
	}
	otelCollectorServiceContext := map[string]any{
		"user_name":           h.username,
		"yb_home_dir":         h.param.GetYbHomeDir(),
		"otel_col_max_memory": otelColMaxMemory,
		// Must mirror the conditions the setup steps use to write these credentials.
		"otel_col_aws_creds_present": h.param.GetOtelColAwsAccessKey() != "" &&
			h.param.GetOtelColAwsSecretKey() != "",
		"otel_col_gcp_creds_present":  h.param.GetOtelColGcpCredsFile() != "",
		"otel_col_secret_env_present": len(h.param.GetOtelColSecretEnv()) > 0,
	}

	if err = h.placeUnit(ctx, otelCollectorServiceContext); err != nil {
		return nil, err
	}

	// 4) Stop and disable the user unit.
	if err = h.stopUserOtelCollectorForInstall(ctx); err != nil {
		return nil, err
	}
	// 5) Configure the otel-collector service.
	if err = h.configureOtelCollector(ctx, h.param.GetYbHomeDir(), true); err != nil {
		util.FileLogger().Error(ctx, err.Error())
		return nil, err
	}
	// 5b) Refresh the log-purge script on disk so that any updates to
	// zip_purge_yb_logs.sh.j2 shipped with newer node-agent builds (e.g. new
	// log_cleanup_env variables consumed by the script) are picked up on every
	// audit-config change without requiring a separate ConfigureServer run.
	if err = h.refreshPurge(ctx, h.param.GetYbHomeDir()); err != nil {
		util.FileLogger().Error(ctx, err.Error())
		return nil, err
	}
	// 5c) Stop the root collector, if any, as late as possible: it keeps exporting if a step
	// above fails, and it holds the port and queue the user collector needs in 6).
	h.stopRootOtelCollector(ctx)

	// 6) Start and enable the service only if config file exists
	if h.param.GetOtelColConfigFile() != "" {
		if err = h.startOtelCollector(ctx); err != nil {
			return nil, err
		}
	}
	return nil, nil
}

// placeOtelCollectorUnit writes the user unit file.
func (h *InstallOtelCollector) placeOtelCollectorUnit(
	ctx context.Context,
	values map[string]any,
) error {
	userInfo, err := util.UserInfo(h.username)
	if err != nil {
		return err
	}
	_, err = module.CopyFile(
		ctx,
		values,
		filepath.Join(module.ServerTemplateSubpath, OtelCollectorService),
		filepath.Join(userInfo.User.HomeDir, module.UserSystemdUnitPath, OtelCollectorService),
		fs.FileMode(0755),
		h.username,
	)
	return err
}

// startOtelCollector disables a collector that fails to start when YBA asks, so it does not
// crash-loop. No undo after a cancel: a resubmitted enable may own the collector.
func (h *InstallOtelCollector) startOtelCollector(ctx context.Context) error {
	err := h.startUnit(ctx)
	if err == nil || !h.param.GetUndoOnStartFailure() || ctx.Err() != nil {
		return err
	}
	util.FileLogger().Errorf(ctx, "otel-collector failed to start - %s", err)
	h.logOut.WriteLine("Start failed with no export config saved: disabling otel-collector")
	if undoErr := h.disableOtelCollector(ctx, h.param.GetYbHomeDir()); undoErr != nil {
		return fmt.Errorf("%w; disabling the collector after the failure also failed: %v",
			err, undoErr)
	}
	return err
}

func (h *InstallOtelCollector) startOtelCollectorUnit(ctx context.Context) error {
	err := module.StartSystemdService(ctx, h.username, OtelCollectorService, h.logOut)
	if err != nil {
		return err
	}
	err = module.EnableSystemdService(ctx, h.username, OtelCollectorService, h.logOut)
	if err != nil {
		return err
	}
	// start/enable both return 0 over a collector that died parsing its config.
	return module.VerifySystemdServiceStarted(ctx, h.username, OtelCollectorService, h.logOut)
}

// Covers config unmarshalling and Validate() only - components are not constructed until the
// service runs, so an exporter that fails to build still has to be caught after start.
func (h *InstallOtelCollector) validateOtelCollectorConfig(
	ctx context.Context,
	ybHome string,
) error {
	cmd := fmt.Sprintf(
		"%s validate --config=file:%s",
		filepath.Join(ybHome, "otel-collector", otelCollectorInstalledBinary),
		h.param.GetOtelColConfigFile(),
	)
	// The new config may reference credentials that are not in the env file yet.
	if _, err := module.RunShellCmdWithEnv(
		ctx, h.username, "ValidateOtelCollectorConfig", cmd, h.secretEnvList(), h.logOut,
	); err != nil {
		return fmt.Errorf("otel-collector config was rejected: %w", err)
	}
	return nil
}

// GetOtelCollectorSetupSteps returns the sequence of steps needed for configuring the otel collector.
func (h *InstallOtelCollector) execOtelCollectorSetupSteps(
	ctx context.Context,
	ybHome string,
) error {
	pkgName := filepath.Base(h.param.GetOtelColPackagePath())
	otelCollectorPackagePath := filepath.Join(h.param.GetRemoteTmp(), pkgName)
	otelCollectorDirectory := filepath.Join(ybHome, "otel-collector")
	mountPoint := ""
	if len(h.param.GetMountPoints()) > 0 {
		mountPoint = h.param.GetMountPoints()[0]
	}

	steps := []struct {
		Desc string
		Cmd  string
	}{
		ensureOtelCollectorDirStep(ybHome),
		{
			"untar-otel-collector",
			fmt.Sprintf(
				"tar --no-same-owner -xzvf %s -C %s",
				otelCollectorPackagePath,
				otelCollectorDirectory,
			),
		},
		{
			// mv rather than cp: rename(2) succeeds even when the previous binary is still mapped
			// by a running collector, which overwriting in place would not (ETXTBSY).
			"rename-otel-collector-binary",
			fmt.Sprintf(
				"mv -f %s %s",
				filepath.Join(otelCollectorDirectory, otelCollectorPackagedBinary),
				filepath.Join(otelCollectorDirectory, otelCollectorInstalledBinary),
			),
		},
		{
			fmt.Sprintf("ensure 755 permission for %s", otelCollectorInstalledBinary),
			fmt.Sprintf(
				"chmod -R 755 %s",
				filepath.Join(otelCollectorDirectory, otelCollectorInstalledBinary),
			),
		},
		{
			"create OpenTelemetry collector logs directory",
			fmt.Sprintf(
				"mkdir -p %s && chmod 0755 %s",
				filepath.Join(mountPoint, "otel-collector/logs"),
				filepath.Join(mountPoint, "otel-collector/logs"),
			),
		},
		{
			"symlink OpenTelemetry collector logs directory",
			fmt.Sprintf(
				"rm -rf %s && ln -sf %s %s && chmod 0755 %s",
				filepath.Join(ybHome, "otel-collector/logs"),
				filepath.Join(mountPoint, "otel-collector/logs"),
				filepath.Join(ybHome, "otel-collector/logs"),
				filepath.Join(ybHome, "otel-collector/logs"),
			),
		},
		{
			"create OpenTelemetry collector persistent queues directory",
			fmt.Sprintf(
				"mkdir -p %s && chmod 0755 %s",
				filepath.Join(mountPoint, "otel-collector/queue"),
				filepath.Join(mountPoint, "otel-collector/queue"),
			),
		},
		{
			"symlink OpenTelemetry collector persistent queues directory",
			fmt.Sprintf(
				"rm -rf %s && ln -sf %s %s && chmod 0755 %s",
				filepath.Join(ybHome, "otel-collector/queue"),
				filepath.Join(mountPoint, "otel-collector/queue"),
				filepath.Join(ybHome, "otel-collector/queue"),
				filepath.Join(ybHome, "otel-collector/queue"),
			),
		},
		{
			"delete-otel-collector-package",
			fmt.Sprintf("rm -rf %s", otelCollectorPackagePath),
		},
	}

	if err := module.RunShellSteps(ctx, h.username, steps, h.logOut); err != nil {
		return err
	}
	return nil
}

// configureOtelCollector removes the collector config and credentials, writes log_cleanup_env,
// and with placeNew puts the new config and credentials from the input in place.
func (h *InstallOtelCollector) configureOtelCollector(
	ctx context.Context,
	ybHome string,
	placeNew bool,
) error {
	otelCollectorConfigFile := filepath.Join(ybHome, "otel-collector", "config.yml")
	otelColLogCleanupEnv := filepath.Join(ybHome, "otel-collector", "log_cleanup_env")
	awsCredsFile := filepath.Join(ybHome, ".aws", "credentials")
	gcpCredsFile := filepath.Join(ybHome, "otel-collector", "gcp_creds")
	secretEnvFile := filepath.Join(ybHome, "otel-collector", otelCollectorSecretEnvFile)

	steps := []struct {
		Desc string
		Cmd  string
	}{
		{
			"remove-otel-collector-config-file-if-exists",
			fmt.Sprintf("rm -rf %s", shellSingleQuote(otelCollectorConfigFile)),
		},
		{
			"create-aws-creds-dir",
			fmt.Sprintf("mkdir -p %s", shellSingleQuote(filepath.Join(ybHome, ".aws"))),
		},
		{
			"remove-otel-collector-aws-block-if-exists",
			removeManagedBlockCmd(awsCredsFile, otelAwsBlockBegin, otelAwsBlockEnd),
		},
		{
			"remove-gcp-credentials",
			fmt.Sprintf("rm -rf %s", shellSingleQuote(gcpCredsFile)),
		},
		{
			"remove-otel-collector-secret-env",
			fmt.Sprintf("rm -f %s", shellSingleQuote(secretEnvFile)),
		},
	}
	// log_cleanup_env carries the audit-log retention settings that the
	// zip_purge_yb_logs.sh script sources on every run. Regenerating it here
	// keeps the full install flow in sync with the refresh-only flow.
	steps = append(steps, logCleanupEnvSteps(otelColLogCleanupEnv,
		h.param.GetYcqlAuditLogLevel(),
		h.param.GetYsqlAuditLogRetentionDays(),
		h.param.GetYcqlAuditLogRetentionDays(),
		h.param.GetYsqlAuditLineStartRegex())...)

	if placeNew && h.param.GetOtelColConfigFile() != "" {
		steps = append(steps, struct {
			Desc string
			Cmd  string
		}{
			"place-new-otel-collector-config-file",
			fmt.Sprintf(
				"mv %s %s",
				shellSingleQuote(h.param.GetOtelColConfigFile()),
				shellSingleQuote(otelCollectorConfigFile),
			),
		})
	}

	if placeNew && h.param.GetOtelColGcpCredsFile() != "" {
		steps = append(steps, struct {
			Desc string
			Cmd  string
		}{
			"place-new-gcp-creds-file",
			fmt.Sprintf(
				"mv %s %s",
				shellSingleQuote(h.param.GetOtelColGcpCredsFile()),
				shellSingleQuote(gcpCredsFile),
			),
		})
	}

	if err := module.RunShellSteps(ctx, h.username, steps, h.logOut); err != nil {
		return err
	}
	if !placeNew {
		return nil
	}
	if h.param.GetOtelColAwsAccessKey() != "" && h.param.GetOtelColAwsSecretKey() != "" {
		if err := h.appendAwsCredsBlock(ctx, awsCredsFile); err != nil {
			return err
		}
	}
	if len(h.param.GetOtelColSecretEnv()) > 0 {
		return h.writeSecretEnvFile(ctx, secretEnvFile)
	}
	return nil
}

// disableUserOtelCollector stops and disables the user unit, if there is one. Earlier installs
// wrote the unit also on root-systemd nodes, where systemctl --user can fail.
func (h *InstallOtelCollector) disableUserOtelCollector(ctx context.Context) error {
	hasUserUnit, _, err := module.IsUserSystemd(h.username, OtelCollectorService)
	if err != nil || !hasUserUnit {
		return err
	}
	managerRuns, err := module.IsUserSystemdEnabled(ctx, h.username, h.logOut)
	if err != nil {
		return err
	}
	if !managerRuns {
		return h.disableUserOtelCollectorWithoutManager(ctx)
	}
	util.FileLogger().Infof(ctx, "Disable mode: stopping otel-collector")
	return h.disableUserUnit(ctx)
}

// disableUserOtelCollectorWithoutManager runs when the manager probe reports none. The probe
// can be wrong, so it tries one stop first, then disables the unit by removing its link.
func (h *InstallOtelCollector) disableUserOtelCollectorWithoutManager(ctx context.Context) error {
	steps := []struct {
		Desc string
		Cmd  string
	}{
		{"StopOtelCollector", "systemctl --user stop " + OtelCollectorService},
		{"DisableOtelCollector", "systemctl --user disable " + OtelCollectorService},
	}
	// No task output: this attempt is expected to fail, and the fallback decides the result.
	err := module.RunShellSteps(ctx, h.username, steps, nil)
	if err == nil {
		return nil
	}
	util.FileLogger().Infof(ctx, "systemctl --user stop or disable failed, removing the link - %s",
		err)
	info, err := util.UserInfo(h.username)
	if err != nil {
		return err
	}
	if err := h.removeOtelCollectorWantsLink(ctx, info.User.HomeDir); err != nil {
		return err
	}
	binary := otelCollectorUnitBinary(h.param.GetYbHomeDir())
	// The unit restarts every RestartSec, so one check can miss a crash-looping collector.
	running, err := otelCollectorRunsWithin(
		ctx,
		module.SystemdSettleInterval,
		otelCollectorRunningPollInterval,
		func() (bool, error) {
			// No task output: the poll runs about 75 times and would crowd it out.
			cmdInfo, err := module.RunShellCmd(
				ctx,
				h.username,
				"CheckOtelCollectorProcess",
				otelCollectorProcessCheckCmd(binary, "/proc"),
				nil,
			)
			if err != nil {
				return false, fmt.Errorf("check for a running %s: %w", binary, err)
			}
			return strings.TrimSpace(cmdInfo.StdOut.String()) != "", nil
		},
	)
	if err != nil {
		return err
	}
	if running {
		return otelCollectorStillRunningError(binary)
	}
	msg := "No user systemd manager: otel-collector unit disabled by removing its link"
	util.FileLogger().Warnf(ctx, "%s", msg)
	h.logOut.WriteLine("%s", msg)
	return nil
}

// removeOtelCollectorWantsLink does what systemctl --user disable does for this unit, whose only
// install target is default.target. The unit file stays for a later enable.
func (h *InstallOtelCollector) removeOtelCollectorWantsLink(
	ctx context.Context,
	homeDir string,
) error {
	link := filepath.Join(
		homeDir,
		".config/systemd/user/default.target.wants",
		OtelCollectorService,
	)
	_, err := module.RunShellCmd(
		ctx,
		h.username,
		"RemoveOtelCollectorWantsLink",
		"rm -f "+shellSingleQuote(link),
		h.logOut,
	)
	return err
}

// otelCollectorUnitBinary returns the binary path as the unit's ExecStart writes it.
// filepath.Join would clean it, so pgrep would miss a yb_home_dir that ends in "/".
func otelCollectorUnitBinary(ybHome string) string {
	return ybHome + "/otel-collector/" + otelCollectorInstalledBinary
}

// otelCollectorRootCgroup is the cgroup of a process that the root unit runs.
const otelCollectorRootCgroup = "/system.slice/" + OtelCollectorService

// otelCollectorProcessCheckCmd prints the PIDs of collectors that run binary. It skips the root
// unit's, which the root stop handles if YBA did not turn it off, and those that exited after
// pgrep (grep exits 2). pgrep exits 1 when nothing matches; a higher exit is a pgrep error and
// must fail.
func otelCollectorProcessCheckCmd(binary, procDir string) string {
	pattern := shellSingleQuote("^" + regexp.QuoteMeta(binary) + "( |$)")
	proc := shellSingleQuote(procDir) + `/"$p"`
	return fmt.Sprintf(
		`pids=$(pgrep -f %s); rc=$?; [ "$rc" -le 1 ] || exit "$rc"; `+
			`for p in $pids; do grep -qsF %s %s/cgroup; [ $? -ne 1 ] || echo "$p"; done; exit 0`,
		pattern,
		shellSingleQuote(otelCollectorRootCgroup),
		proc,
	)
}

// otelCollectorRunsWithin calls isRunning until it reports true or the window ends.
func otelCollectorRunsWithin(
	ctx context.Context,
	window, interval time.Duration,
	isRunning func() (bool, error),
) (bool, error) {
	deadline := time.Now().Add(window)
	for {
		running, err := isRunning()
		if err != nil || running {
			return running, err
		}
		if time.Now().Add(interval).After(deadline) {
			return false, nil
		}
		select {
		case <-ctx.Done():
			return false, ctx.Err()
		case <-time.After(interval):
		}
	}
}

// rootOtelCollectorStop is the outcome of the root unit stop.
type rootOtelCollectorStop int

const (
	rootOtelCollectorNotRunning rootOtelCollectorStop = iota // Stopped, or not running.
	rootOtelCollectorStateUnknown
	rootOtelCollectorStopFailed // The root unit still runs or starts at boot.
)

// otelCollectorStillRunningError reports a user collector that runs on with no manager to stop it.
// The check skips the root unit's collector, which the root stop handles if it is not turned off.
func otelCollectorStillRunningError(binary string) error {
	return fmt.Errorf(
		"%s is still running and cannot be stopped: the user systemd manager does not respond",
		binary,
	)
}

// hasYbaRootOtelCollectorUnit reports whether the root unit exists and runs the YBA collector.
// A customer can have their own unit with this name, and node agent must leave it alone.
func (h *InstallOtelCollector) hasYbaRootOtelCollectorUnit(ctx context.Context) (bool, error) {
	if _, err := os.Stat(h.rootUnitPath); err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return false, nil
		}
		return false, err
	}
	// systemd applies the drop-ins, so this is the command that the unit runs. No --value: it
	// needs systemd 230, and AL2 has 219. Id always prints, so a unit with no command is not empty.
	execStart, err := h.rootUnitState(ctx, "show -p ExecStart -p Id")
	if err != nil {
		return false, err
	}
	binary := otelCollectorUnitBinary(h.param.GetYbHomeDir())
	if !execStartRuns(execStart, binary) {
		util.FileLogger().Infof(ctx, "The root-level %s does not run %s, so it is left alone",
			otelCollectorRootUnitName, binary)
		return false, nil
	}
	return true, nil
}

// execStartRuns reports whether the last command in systemctl show ExecStart output, such as
// "ExecStart={ path=/x ; argv[]=/x -c y ; ... }", runs binary.
func execStartRuns(execStart, binary string) bool {
	i := strings.LastIndex(execStart, "{ path=")
	if i < 0 {
		return false
	}
	path, _, _ := strings.Cut(execStart[i+len("{ path="):], " ;")
	return filepath.Clean(strings.TrimSpace(path)) == filepath.Clean(binary)
}

// stopUserOtelCollectorForInstall stops and disables the user unit. If that fails while the root
// collector is in use, the error says that the root collector can keep exporting.
func (h *InstallOtelCollector) stopUserOtelCollectorForInstall(ctx context.Context) error {
	if err := h.disableUserUnit(ctx); err != nil {
		util.FileLogger().Error(ctx, err.Error())
		if h.skipRootStop(ctx) {
			return err
		}
		inUse, checkErr := h.rootActiveOrEnabled(ctx)
		switch {
		case checkErr != nil:
			return fmt.Errorf("%w; the state of the root-level %s could not be read, and if it"+
				" runs, it can keep running and exporting", err, otelCollectorRootUnitName)
		case inUse:
			return fmt.Errorf("%w; the root-level %s is not stopped or disabled, so it can keep"+
				" running and exporting, or start at boot", err, otelCollectorRootUnitName)
		}
		return err
	}
	return nil
}

// stopRootOtelCollector stops a root-level collector unit. Earlier installs wrote the user unit
// also on root-systemd nodes, so a node can have both, and node agent only runs the user unit.
// A failure only warns. On the install path, a root collector that still runs can then make the
// user collector start fail. YBA turns the stop off with stopRootCollector false.
func (h *InstallOtelCollector) stopRootOtelCollector(ctx context.Context) {
	if h.skipRootStop(ctx) {
		return
	}
	msg := ""
	switch h.stopRootUnit(ctx) {
	case rootOtelCollectorStopFailed:
		msg = fmt.Sprintf("The root-level %s could not be stopped or disabled, so it can keep"+
			" running and exporting, or start at boot. Check its sudoers rules and the node-agent"+
			" log.", otelCollectorRootUnitName)
	case rootOtelCollectorStateUnknown:
		msg = fmt.Sprintf("The state of the root-level %s could not be read. If it runs, it can"+
			" keep running and exporting.", otelCollectorRootUnitName)
	}
	if msg != "" {
		util.FileLogger().Warnf(ctx, "%s", msg)
		h.logOut.WriteLine("%s", msg)
	}
}

// skipRootStop reports whether YBA turned the root stop off, with one log line if it did.
func (h *InstallOtelCollector) skipRootStop(ctx context.Context) bool {
	skip := !h.param.GetStopRootCollector()
	if skip {
		util.FileLogger().Infof(ctx, "The root-level %s stop is turned off",
			otelCollectorRootUnitName)
	}
	return skip
}

// tryStopRootOtelCollector stops and disables the root unit when it is active or enabled. That
// needs the YNP rootsystemd sudoers rules.
func (h *InstallOtelCollector) tryStopRootOtelCollector(
	ctx context.Context,
) rootOtelCollectorStop {
	inUse, err := h.rootActiveOrEnabled(ctx)
	if err != nil {
		util.FileLogger().Warnf(ctx, "Failed to check the root-level otel-collector - %s", err)
		return rootOtelCollectorStateUnknown
	}
	if !inUse {
		return rootOtelCollectorNotRunning
	}
	util.FileLogger().Infof(ctx, "Stopping the root-level otel-collector")
	// One attempt each: a missing sudoers rule does not go away with retries. The disable runs
	// even if the stop fails, so the unit does not start at boot. Details go to the file log
	// only; stopRootOtelCollector writes the one task-output warning.
	var stopErr error
	for _, step := range rootOtelCollectorStopSteps() {
		steps := []struct {
			Desc string
			Cmd  string
		}{step}
		stopErr = errors.Join(stopErr, module.RunShellSteps(ctx, "", steps, nil))
	}
	if stopErr == nil {
		return rootOtelCollectorNotRunning
	}
	util.FileLogger().Warnf(
		ctx, "Failed to stop or disable the root-level otel-collector - %s", stopErr)
	// Either step can fail, so the state after it decides. A running unit needs no is-enabled.
	active, err := h.rootUnitState(ctx, "is-active")
	enabled := ""
	if err == nil && !rootOtelCollectorRunning(active) {
		enabled, err = h.rootUnitState(ctx, "is-enabled")
	}
	if err != nil {
		util.FileLogger().Warnf(ctx, "Failed to check the root-level otel-collector - %s", err)
	}
	return rootOtelCollectorStopOutcome(active, enabled, err)
}

// rootOtelCollectorStopSteps stop and disable the root unit. sudo -n fails at once without a
// sudoers rule, and the YNP rootsystemd rules name the unit without the .service suffix.
func rootOtelCollectorStopSteps() []struct {
	Desc string
	Cmd  string
} {
	return []struct {
		Desc string
		Cmd  string
	}{
		{"StopRootOtelCollector", "sudo -n systemctl stop " + otelCollectorRootUnitName},
		{"DisableRootOtelCollector", "sudo -n systemctl disable " + otelCollectorRootUnitName},
	}
}

// rootOtelCollectorStopOutcome sorts a failed root stop by the state after it. A running unit
// counts as failed even if the is-enabled read then failed.
func rootOtelCollectorStopOutcome(active, enabled string, checkErr error) rootOtelCollectorStop {
	if rootOtelCollectorRunning(active) {
		return rootOtelCollectorStopFailed
	}
	if checkErr != nil {
		return rootOtelCollectorStateUnknown
	}
	if rootOtelCollectorInUse(active, enabled) {
		return rootOtelCollectorStopFailed
	}
	return rootOtelCollectorNotRunning
}

// rootOtelCollectorActiveOrEnabled reports whether the YBA root unit is active or enabled. The
// check needs no sudo, so a root unit that is stopped and disabled needs no sudoers rules.
func (h *InstallOtelCollector) rootOtelCollectorActiveOrEnabled(
	ctx context.Context,
) (bool, error) {
	hasRoot, err := h.hasYbaRootOtelCollectorUnit(ctx)
	if err != nil || !hasRoot {
		return false, err
	}
	active, err := h.rootUnitState(ctx, "is-active")
	if err != nil {
		return false, err
	}
	// A running unit needs the stop even if is-enabled cannot be read.
	if rootOtelCollectorRunning(active) {
		return true, nil
	}
	enabled, err := h.rootUnitState(ctx, "is-enabled")
	if err != nil {
		return false, err
	}
	return rootOtelCollectorInUse(active, enabled), nil
}

// rootOtelCollectorState returns the output of a systemctl query for the root unit. is-active
// and is-enabled exit non-zero for a stopped or disabled unit, so only empty output is an error.
func (h *InstallOtelCollector) rootOtelCollectorState(
	ctx context.Context,
	check string,
) (string, error) {
	cmd := fmt.Sprintf("systemctl --no-pager %s %s || true", check, otelCollectorRootUnitName)
	// No task output: stopRootOtelCollector writes the one warning.
	cmdInfo, err := module.RunShellCmd(ctx, h.username, "CheckRootOtelCollector", cmd, nil)
	if err != nil {
		return "", err
	}
	state := strings.TrimSpace(cmdInfo.StdOut.String())
	if state == "" {
		return "", fmt.Errorf(
			"systemctl %s %s returned no state: %s",
			check,
			otelCollectorRootUnitName,
			strings.TrimSpace(cmdInfo.StdErr.String()),
		)
	}
	return state, nil
}

// rootOtelCollectorRunning reports whether systemctl is-active shows a running unit.
func rootOtelCollectorRunning(active string) bool {
	switch active {
	case "active", "activating", "reloading", "deactivating", "refreshing":
		return true
	}
	return false
}

// rootOtelCollectorInUse reports whether the root unit runs now or starts at boot.
func rootOtelCollectorInUse(active, enabled string) bool {
	switch enabled {
	case "enabled", "enabled-runtime", "linked", "linked-runtime", "alias", "indirect":
		return true
	}
	switch active {
	case "inactive", "failed", "unknown":
		return false
	}
	return true
}

// ensureOtelCollectorDirStep creates <yb_home>/otel-collector. The package setup, the disable
// path and the log_cleanup_env write all use it, so they create the directory the same way.
func ensureOtelCollectorDirStep(ybHome string) struct {
	Desc string
	Cmd  string
} {
	dir := shellSingleQuote(filepath.Join(ybHome, "otel-collector"))
	return struct {
		Desc string
		Cmd  string
	}{
		"ensure-otel-collector-dir",
		fmt.Sprintf("mkdir -p %s && chmod 0755 %s", dir, dir),
	}
}

// disableOtelCollector stops the collector and removes its config without the package setup, so
// that a broken package cannot block turning export off.
func (h *InstallOtelCollector) disableOtelCollector(ctx context.Context, ybHome string) error {
	// The root stop goes first, so that it runs even if the user stop then fails. The install
	// path stops it last instead, to keep one collector exporting until the user start.
	h.stopRootOtelCollector(ctx)
	if err := h.disableUserOtelCollector(ctx); err != nil {
		return err
	}
	// configureOtelCollector writes into this directory, and this path skips the package setup.
	steps := []struct {
		Desc string
		Cmd  string
	}{
		ensureOtelCollectorDirStep(ybHome),
	}
	if err := module.RunShellSteps(ctx, h.username, steps, h.logOut); err != nil {
		return err
	}
	// Also runs for the undo of a failed start, whose input carries the config and credentials.
	return h.configureOtelCollector(ctx, ybHome, false)
}

func (h *InstallOtelCollector) sortedSecretEnvKeys() []string {
	keys := make([]string, 0, len(h.param.GetOtelColSecretEnv()))
	for key := range h.param.GetOtelColSecretEnv() {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	return keys
}

func (h *InstallOtelCollector) secretEnvList() []string {
	env := []string{}
	for _, key := range h.sortedSecretEnvKeys() {
		env = append(env, key+"="+h.param.GetOtelColSecretEnv()[key])
	}
	return env
}

// writeSecretEnvFile writes the credentials readable only by the collector user.
func (h *InstallOtelCollector) writeSecretEnvFile(ctx context.Context, path string) error {
	var content strings.Builder
	for _, key := range h.sortedSecretEnvKeys() {
		value := h.param.GetOtelColSecretEnv()[key]
		content.WriteString(key + "=" + systemdEnvQuote(value) + "\n")
	}
	cmd := fmt.Sprintf("umask 077 && printf '%%s' \"$%s\" > %s && chmod 600 %s",
		otelColFileContentEnv, shellSingleQuote(path), shellSingleQuote(path))
	return h.writeAsUser(ctx, "write-otel-collector-secret-env", cmd, content.String())
}

// checkCredentials rejects line breaks, which would split lines in the credential files.
func (h *InstallOtelCollector) checkCredentials() error {
	values := map[string]string{
		"AWS access key": h.param.GetOtelColAwsAccessKey(),
		"AWS secret key": h.param.GetOtelColAwsSecretKey(),
	}
	for key, value := range h.param.GetOtelColSecretEnv() {
		values[key] = value
	}
	for name, value := range values {
		if strings.ContainsAny(value, "\r\n") {
			return fmt.Errorf("credential %s contains a line break", name)
		}
	}
	return nil
}

func (h *InstallOtelCollector) appendAwsCredsBlock(ctx context.Context, path string) error {
	block := otelAwsBlockBegin + "\n" +
		"[otel-collector]\n" +
		"aws_access_key_id = " + h.param.GetOtelColAwsAccessKey() + "\n" +
		"aws_secret_access_key = " + h.param.GetOtelColAwsSecretKey() + "\n" +
		otelAwsBlockEnd + "\n"
	cmd := fmt.Sprintf("umask 077 && printf '%%s' \"$%s\" >> %s && chmod 440 %s",
		otelColFileContentEnv, shellSingleQuote(path), shellSingleQuote(path))
	return h.writeAsUser(ctx, "append-otel-collector-creds", cmd, block)
}

// writeAsUser writes as the task user, so a root node-agent cannot follow a planted symlink.
func (h *InstallOtelCollector) writeAsUser(ctx context.Context, desc, cmd, content string) error {
	env := []string{otelColFileContentEnv + "=" + content}
	_, err := module.RunShellCmdWithEnv(ctx, h.username, desc, cmd, env, h.logOut)
	return err
}

// systemdEnvQuote double-quotes a value for a systemd EnvironmentFile.
func systemdEnvQuote(value string) string {
	var quoted strings.Builder
	quoted.WriteByte('"')
	for _, r := range value {
		if strings.ContainsRune("\\\"`$", r) {
			quoted.WriteByte('\\')
		}
		quoted.WriteRune(r)
	}
	quoted.WriteByte('"')
	return quoted.String()
}

// refreshLogPurgeScript renders the bundled zip_purge_yb_logs.sh.j2 template
// and copies it into <yb_home>/bin/zip_purge_yb_logs.sh so that nodes always
// run the script version shipped with the current node-agent build. This is a
// no-op-equivalent on unchanged versions and lets script changes roll out via
// the existing ManageOtelCollector flow without requiring a separate
// ConfigureServer / software-upgrade trigger.
func (h *InstallOtelCollector) refreshLogPurgeScript(
	ctx context.Context,
	ybHome string,
) error {
	scriptContext := map[string]any{
		"yb_home_dir": ybHome,
		"user_name":   h.username,
	}
	_, err := module.CopyFile(
		ctx,
		scriptContext,
		filepath.Join(module.ServerTemplateSubpath, "zip_purge_yb_logs.sh.j2"),
		filepath.Join(ybHome, "bin", "zip_purge_yb_logs.sh"),
		fs.FileMode(0755),
		h.username,
	)
	return err
}

// logCleanupEnvSteps returns the shell steps that (re)generate the
// otel-collector/log_cleanup_env file consumed by zip_purge_yb_logs.sh. Kept
// separate so the refresh-only path can reuse it without pulling in the rest
// of the otel-collector configureOtelCollector cleanup steps.
func logCleanupEnvSteps(
	envPath, ycqlAuditLogLevel string,
	ysqlAuditLogRetentionDays, ycqlAuditLogRetentionDays uint32,
	ysqlAuditLineStartRegex string,
) []struct {
	Desc string
	Cmd  string
} {
	quotedEnvPath := shellSingleQuote(envPath)
	return []struct {
		Desc string
		Cmd  string
	}{
		{
			"clean-up-otel-log-cleanup-env",
			fmt.Sprintf("rm -rf %s", quotedEnvPath),
		},
		{
			"write-otel-log-cleanup-env",
			fmt.Sprintf(
				`echo "preserve_audit_logs=true" > %s `+
					`&& echo "ycql_audit_log_level=%s" >> %s `+
					`&& echo "ysql_audit_log_retention_days=%d" >> %s `+
					`&& echo "ycql_audit_log_retention_days=%d" >> %s`,
				quotedEnvPath,
				ycqlAuditLogLevel,
				quotedEnvPath,
				ysqlAuditLogRetentionDays,
				quotedEnvPath,
				ycqlAuditLogRetentionDays,
				quotedEnvPath,
			),
		},
		{
			"write-otel-log-cleanup-line-start-regex",
			// Single-quoted in the file so the sourcing shell treats the regex
			// literally; the whole line is shell-quoted again so the writer shell
			// emits it verbatim.
			fmt.Sprintf(
				"printf '%%s\\n' %s >> %s",
				shellSingleQuote("ysql_audit_line_start_regex="+
					shellSingleQuote(ysqlAuditLineStartRegex)),
				quotedEnvPath,
			),
		},
		{
			"set-permission-otel-log-cleanup-env",
			fmt.Sprintf(`chmod 0440 %s`, quotedEnvPath),
		},
	}
}

const (
	otelAwsBlockBegin = "# BEGIN YB MANAGED BLOCK - OTEL COLLECTOR CREDENTIALS"
	otelAwsBlockEnd   = "# END YB MANAGED BLOCK - OTEL COLLECTOR CREDENTIALS"
)

// removeManagedBlockCmd creates the tmp file new under umask 077, as mv keeps its mode.
func removeManagedBlockCmd(path, begin, end string) string {
	tmp := shellSingleQuote(path + ".tmp")
	return fmt.Sprintf(
		`umask 077 && if [ -f %s ]; then rm -f %s && `+
			`awk '/%s/ {inblock=1} /%s/ {inblock=0; next} !inblock' %s > %s && mv %s %s; fi`,
		shellSingleQuote(path), tmp, begin, end, shellSingleQuote(path), tmp, tmp,
		shellSingleQuote(path))
}

// shellSingleQuote wraps s in single quotes, escaping embedded single quotes,
// so it survives one layer of shell word-splitting/expansion verbatim.
func shellSingleQuote(s string) string {
	return "'" + strings.ReplaceAll(s, "'", `'\''`) + "'"
}

// writeLogCleanupEnv (re)generates <yb_home>/otel-collector/log_cleanup_env
// under a pre-existing otel-collector directory (created lazily here if
// missing). Used by the refresh-only path to propagate audit-log retention
// changes even when otel-collector isn't being (re)installed.
func (h *InstallOtelCollector) writeLogCleanupEnv(ctx context.Context, ybHome string) error {
	envPath := filepath.Join(ybHome, "otel-collector", "log_cleanup_env")
	steps := []struct {
		Desc string
		Cmd  string
	}{
		// Refresh-only mode can run on universes that never had otel-collector
		// installed, so ensure the directory exists before writing the env file.
		ensureOtelCollectorDirStep(ybHome),
	}
	steps = append(steps, logCleanupEnvSteps(envPath,
		h.param.GetYcqlAuditLogLevel(),
		h.param.GetYsqlAuditLogRetentionDays(),
		h.param.GetYcqlAuditLogRetentionDays(),
		h.param.GetYsqlAuditLineStartRegex())...)
	return module.RunShellSteps(ctx, h.username, steps, h.logOut)
}
