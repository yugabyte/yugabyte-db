package systemd

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/common/shell"
	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/logging"
)

// lingerDir holds one file per user with linger enabled.
const lingerDir = "/var/lib/systemd/linger"

// EnableLingerIfRemoveIPC enables linger for the service user when logind has RemoveIPC on.
// Otherwise logind deletes the user's shared memory when any of its sessions ends, and Postgres
// 15+ fails new connections. It returns an error if linger is needed but can't be enabled.
func EnableLingerIfRemoveIPC() error {
	user := viper.GetString("service_username")
	if user == "" || user == "root" || !viper.GetBool("postgres.install.enabled") {
		return nil
	}
	lingerFile := filepath.Join(lingerDir, user)
	if _, err := os.Stat(lingerFile); err == nil {
		logging.Debug("Linger is already enabled for " + user)
		return nil
	}
	if !removeIPCEnabled() {
		logging.Debug("logind does not remove IPC on logout, so linger is not needed for " + user)
		return nil
	}
	if err := LingerEnable(); err != nil {
		return lingerError(user, fmt.Sprintf("could not enable linger for %s: %v", user, err))
	}
	if _, err := os.Stat(lingerFile); err != nil {
		return lingerError(user, fmt.Sprintf("loginctl enable-linger %s succeeded, but %s: %v",
			user, lingerFile, err))
	}
	logging.Info("Linger is enabled for " + user)
	return nil
}

func lingerError(user, cause string) error {
	return fmt.Errorf("%s. logind has RemoveIPC=yes, so postgres would fail new connections "+
		"after any %s session ends. Run 'loginctl enable-linger %s', or set RemoveIPC=no in a "+
		"/etc/systemd/logind.conf.d drop-in and restart systemd-logind, then retry",
		cause, user, user)
}

// removeIPCEnabled reports whether the running logind removes a user's IPC when that user logs
// out. It reads the property without --value, which systemd before 230 lacks. Without logind, or
// with a systemd too old to have RemoveIPC, nothing is printed and it returns false.
func removeIPCEnabled() bool {
	out := shell.Run("loginctl", "show-session", "-p", "RemoveIPC")
	if !out.Succeeded() {
		return false
	}
	return strings.TrimSpace(out.StdoutString()) == "RemoveIPC=yes"
}

func LingerEnable() error {
	return runLoginctlCmd("enable-linger", viper.GetString("service_username"))
}

func LingerDisable() error {
	return runLoginctlCmd("disable-linger", viper.GetString("service_username"))
}

func runLoginctlCmd(cmd string, args ...string) error {
	cmdArgs := append([]string{cmd}, args...)
	out := shell.Run("loginctl", cmdArgs...)
	if !out.SucceededOrLog() {
		return fmt.Errorf("loginctl %s failed: %w", cmd, out.Error)
	}
	return nil

}
