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
	"strings"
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
// reach the node. It replaces a planted symlink, not its target. A directory there fails the
// task before the temp file is written; mv would move the script into it.
func (h *RefreshLogPurge) refreshLogPurgeScript(ctx context.Context, ybHome string) error {
	templatePath := logPurgeScriptTemplate
	if !filepath.IsAbs(templatePath) {
		templatePath = filepath.Join(util.TemplateDir(), templatePath)
	}
	content, err := module.ResolveTemplate(ctx, map[string]any{
		"yb_home_dir": ybHome,
		"user_name":   h.username,
	}, templatePath)
	if err != nil {
		return err
	}
	script := filepath.Join(ybHome, "bin", "zip_purge_yb_logs.sh")
	tmp := shellSingleQuote(script + ".tmp")
	dst := shellSingleQuote(script)
	cmd := fmt.Sprintf(
		"rm -f %s && { [ ! -L %s ] || rm -f %s; } && [ ! -d %s ]"+
			" && printf '%%s' \"$%s\" > %s && chmod 0755 %s && mv -f %s %s",
		tmp, dst, dst, dst, fileContentEnv, tmp, tmp, tmp, dst)
	return writeAsUser(ctx, h.username, h.logOut, "refresh-log-purge-script", cmd,
		strings.TrimSpace(content))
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
			// Quoted in the file so the sourcing shell reads the regex literally, and quoted
			// again so the writer shell emits the line verbatim.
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
