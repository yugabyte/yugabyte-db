// Copyright (c) YugabyteDB, Inc.

package task

import (
	"context"
	"errors"
	"fmt"
	"node-agent/app/task/module"
	pb "node-agent/generated/service"
	"node-agent/util"
	"path/filepath"
)

// RefreshLogPurge rewrites zip_purge_yb_logs.sh and its log_cleanup_env. It is not part of the
// collector install because the script runs on every node, with or without a collector.
type RefreshLogPurge struct {
	param    *pb.RefreshLogPurgeInput
	username string
	logOut   util.Buffer
}

// Relative to the node-agent template dir. Tests set an absolute path.
var logPurgeScriptTemplate = filepath.Join(module.ServerTemplateSubpath, "zip_purge_yb_logs.sh.j2")

func NewRefreshLogPurgeHandler(
	param *pb.RefreshLogPurgeInput,
	username string,
) *RefreshLogPurge {
	return newRefreshLogPurge(param, username, util.NewBuffer(module.MaxBufferCapacity))
}

func newRefreshLogPurge(
	param *pb.RefreshLogPurgeInput,
	username string,
	logOut util.Buffer,
) *RefreshLogPurge {
	return &RefreshLogPurge{param: param, username: username, logOut: logOut}
}

// CurrentTaskStatus implements the AsyncTask method.
func (h *RefreshLogPurge) CurrentTaskStatus() *TaskStatus {
	return &TaskStatus{
		Info:       h.logOut,
		ExitStatus: &ExitStatus{},
	}
}

func (h *RefreshLogPurge) String() string {
	return "Refresh Log Purge Task"
}

func (h *RefreshLogPurge) Handle(ctx context.Context) (*pb.DescribeTaskResponse, error) {
	if err := h.refresh(ctx); err != nil {
		util.FileLogger().Error(ctx, err.Error())
		return nil, err
	}
	return &pb.DescribeTaskResponse{
		Data: &pb.DescribeTaskResponse_RefreshLogPurgeOutput{
			RefreshLogPurgeOutput: &pb.RefreshLogPurgeOutput{},
		},
	}, nil
}

func (h *RefreshLogPurge) refresh(ctx context.Context) error {
	ybHome := h.param.GetYbHomeDir()
	if ybHome == "" {
		return errors.New("ybHomeDir is required")
	}
	if err := h.writeLogCleanupEnv(ctx, ybHome); err != nil {
		return err
	}
	return h.refreshLogPurgeScript(ctx, ybHome)
}

// writeLogCleanupEnv (re)generates <yb_home>/otel-collector/log_cleanup_env. The node may never
// have had a collector, so it creates the directory first.
func (h *RefreshLogPurge) writeLogCleanupEnv(ctx context.Context, ybHome string) error {
	envPath := filepath.Join(ybHome, "otel-collector", "log_cleanup_env")
	steps := []struct {
		Desc string
		Cmd  string
	}{
		ensureOtelCollectorDirStep(ybHome),
	}
	steps = append(steps, logCleanupEnvSteps(envPath,
		h.param.GetYcqlAuditLogLevel(),
		h.param.GetYsqlAuditLogRetentionDays(),
		h.param.GetYcqlAuditLogRetentionDays(),
		h.param.GetYsqlAuditLineStartRegex())...)
	return module.RunShellSteps(ctx, h.username, steps, h.logOut)
}

// refreshLogPurgeScript renders the script into <yb_home>/bin, so fixes in a newer node-agent
// reach the node.
func (h *RefreshLogPurge) refreshLogPurgeScript(ctx context.Context, ybHome string) error {
	script := filepath.Join(ybHome, "bin", "zip_purge_yb_logs.sh")
	return module.InstallFile(ctx, map[string]any{
		"yb_home_dir": ybHome,
		"user_name":   h.username,
	}, logPurgeScriptTemplate, script, 0755, h.username)
}

// logCleanupEnvSteps returns the shell steps that (re)generate the log_cleanup_env file consumed
// by zip_purge_yb_logs.sh.
func logCleanupEnvSteps(
	envPath, ycqlAuditLogLevel string,
	ysqlAuditLogRetentionDays, ycqlAuditLogRetentionDays uint32,
	ysqlAuditLineStartRegex string,
) []struct {
	Desc string
	Cmd  string
} {
	quotedEnvPath := shellSingleQuote(envPath)
	writeEnv := fmt.Sprintf(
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
	)
	// An empty regex would replace the script's default, and awk would then match every line.
	if ysqlAuditLineStartRegex != "" {
		// Quoted in the file so the sourcing shell reads the regex literally, and quoted again so
		// the writer shell emits the line verbatim.
		writeEnv += fmt.Sprintf(" && printf '%%s\\n' %s >> %s",
			shellSingleQuote("ysql_audit_line_start_regex="+
				shellSingleQuote(ysqlAuditLineStartRegex)),
			quotedEnvPath)
	}
	return []struct {
		Desc string
		Cmd  string
	}{
		{
			"clean-up-otel-log-cleanup-env",
			fmt.Sprintf("rm -rf %s", quotedEnvPath),
		},
		{"write-otel-log-cleanup-env", writeEnv},
		{
			"set-permission-otel-log-cleanup-env",
			fmt.Sprintf(`chmod 0440 %s`, quotedEnvPath),
		},
	}
}
