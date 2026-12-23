/*
 * Copyright (c) YugabyteDB, Inc.
 */

package cmd

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"

	"github.com/spf13/viper"

	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/common"
	log "github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/logging"
	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/systemd"
	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/template"
)

type otelCollectorDirectories struct {
	SystemdFileLocation string
	templateFileName    string
	// WrapperPath is run_otel_collector.sh from the platform package's devops directory.
	WrapperPath string
	// PackageDir holds the otelcol-unified archives; YBA gets it as thirdparty.packagePath.
	PackageDir string
	// ConfigDir is written by YBA (yb.yba_otel_collector.config_dir); the collector only reads it.
	ConfigDir string
	// WorkDir is where the wrapper unpacks the collector binary.
	WorkDir string
	LogDir  string
}

func newOtelCollectorDirectories() otelCollectorDirectories {
	return otelCollectorDirectories{
		SystemdFileLocation: common.SystemdDir + "/otel-collector.service",
		templateFileName:    "yba-installer-otel-collector.yml",
		WrapperPath: filepath.Join(common.GetSoftwareRoot(), "yb-platform", "devops", "bin",
			"run_otel_collector.sh"),
		PackageDir: filepath.Join(common.GetInstallerSoftwareDir(), "third-party"),
		ConfigDir:  filepath.Join(common.GetBaseInstall(), "data", "otel-collector"),
		WorkDir:    filepath.Join(common.GetSoftwareRoot(), "otel-collector"),
		LogDir:     filepath.Join(common.GetBaseInstall(), "data", "logs"),
	}
}

// OtelCollector is the OpenTelemetry collector that runs next to YBA. YBA writes all of its
// configuration into ConfigDir; this service only runs run_otel_collector.sh, which unpacks the
// otelcol-unified build shipped with YBA and runs it. It runs as the YBA service user because it
// reads files YBA writes with mode 600.
type OtelCollector struct {
	name    string
	version string
	otelCollectorDirectories
}

// NewOtelCollector creates the otel-collector service. The collector ships with YBA, so its
// version is the YBA version.
func NewOtelCollector(version string) OtelCollector {
	return OtelCollector{
		name:                     OtelCollectorServiceName,
		version:                  version,
		otelCollectorDirectories: newOtelCollectorDirectories(),
	}
}

func (OtelCollector) IsReplicated() bool { return false }

func (oc OtelCollector) SystemdFile() string {
	return oc.SystemdFileLocation
}

func (oc OtelCollector) TemplateFile() string {
	return oc.templateFileName
}

func (oc OtelCollector) Name() string {
	return oc.name
}

func (oc OtelCollector) Version() string {
	return oc.version
}

func (oc OtelCollector) serviceName() string {
	return filepath.Base(oc.SystemdFileLocation)
}

func (oc OtelCollector) Install() error {
	log.Info("Starting otel-collector install")
	if err := template.GenerateTemplate(oc); err != nil {
		return fmt.Errorf("failed to generate otel-collector template: %w", err)
	}
	if err := common.CreateDirs([]string{oc.WorkDir}); err != nil {
		return err
	}
	log.Info("Finishing otel-collector install")
	return nil
}

func (oc OtelCollector) Initialize() error {
	log.Info("Starting otel-collector initialize")
	if err := oc.createConfigDir(); err != nil {
		return err
	}
	if err := oc.Start(); err != nil {
		return err
	}
	log.Info("Finishing otel-collector initialize")
	return nil
}

// createConfigDir creates the directory YBA writes the collector configuration to. It holds
// secrets, so only the service user can read it.
func (oc OtelCollector) createConfigDir() error {
	if err := common.MkdirAll(oc.ConfigDir, 0700); err != nil {
		return fmt.Errorf("failed to create %s: %w", oc.ConfigDir, err)
	}
	if common.HasSudoAccess() {
		userName := viper.GetString("service_username")
		if err := common.Chown(oc.ConfigDir, userName, userName, false); err != nil {
			return fmt.Errorf("failed to change ownership of %s: %w", oc.ConfigDir, err)
		}
	}
	return nil
}

func (oc OtelCollector) Start() error {
	if err := systemd.DaemonReload(); err != nil {
		return fmt.Errorf("failed to start otel-collector: %w", err)
	}
	if err := systemd.Enable(false, oc.serviceName()); err != nil {
		return fmt.Errorf("failed to start otel-collector: %w", err)
	}
	if err := systemd.Start(oc.serviceName()); err != nil {
		return fmt.Errorf("failed to start otel-collector: %w", err)
	}
	log.Debug("started otel-collector")
	return nil
}

func (oc OtelCollector) Stop() error {
	status, err := oc.Status()
	if err != nil {
		return err
	}
	// Stop an errored unit too, so systemd stops restarting it.
	if status.Status == common.StatusStopped || status.Status == common.StatusNotInstalled {
		log.Debug(oc.name + " is already stopped")
		return nil
	}
	if err := systemd.Stop(oc.serviceName()); err != nil {
		return fmt.Errorf("failed to stop otel-collector: %w", err)
	}
	log.Info("stopped otel-collector")
	return nil
}

func (oc OtelCollector) Restart() error {
	log.Info("Restarting otel-collector..")
	if err := systemd.DaemonReload(); err != nil {
		return fmt.Errorf("failed to restart otel-collector: %w", err)
	}
	if err := systemd.Restart(oc.serviceName()); err != nil {
		return fmt.Errorf("failed to restart otel-collector: %w", err)
	}
	return nil
}

// Uninstall removes the unit and the unpacked binary. The configuration in ConfigDir belongs to
// YBA and is left alone; a clean that removes data removes it with the rest of the data dir.
func (oc OtelCollector) Uninstall(removeData bool) error {
	log.Info("Uninstalling otel-collector")
	if err := oc.Stop(); err != nil {
		log.Warn("failed to stop otel-collector, continuing with uninstall: " + err.Error())
	}
	if err := os.Remove(oc.SystemdFileLocation); err != nil && !errors.Is(err, fs.ErrNotExist) {
		log.Info(fmt.Sprintf("Error %s removing systemd service %s.",
			err.Error(), oc.SystemdFileLocation))
		return err
	}
	if err := systemd.DaemonReload(); err != nil {
		return fmt.Errorf("failed to uninstall otel-collector: %w", err)
	}
	if err := common.RemoveAll(oc.WorkDir); err != nil {
		log.Info(fmt.Sprintf("Error %s removing otel-collector work dir %s.",
			err.Error(), oc.WorkDir))
	}
	return nil
}

func (oc OtelCollector) Status() (common.Status, error) {
	status := common.Status{
		Service:        oc.Name(),
		Version:        oc.version,
		ConfigLoc:      filepath.Join(oc.ConfigDir, "config.yml"),
		LogFileLoc:     filepath.Join(oc.LogDir, "otel-collector.log"),
		BinaryLoc:      oc.WorkDir,
		ServiceFileLoc: oc.SystemdFileLocation,
	}

	props, err := systemd.Show(oc.serviceName(), "LoadState", "SubState",
		"ActiveState", "ActiveEnterTimestamp", "ActiveExitTimestamp")
	if err != nil {
		log.Error("Failed to get otel-collector status: " + err.Error())
		return status, err
	}
	if props["LoadState"] == "not-found" {
		status.Status = common.StatusNotInstalled
	} else if props["SubState"] == "running" {
		status.Status = common.StatusRunning
		status.Since = common.StatusSince(props["ActiveEnterTimestamp"])
	} else if props["ActiveState"] == "inactive" {
		status.Status = common.StatusStopped
		status.Since = common.StatusSince(props["ActiveExitTimestamp"])
	} else {
		status.Status = common.StatusErrored
		status.Since = common.StatusSince(props["ActiveExitTimestamp"])
	}
	return status, nil
}

// Upgrade points the unit at the new version's wrapper and third-party dir. It is also the first
// install when otelCollector.enabled was turned on, or the previous version had no collector. The
// restart that follows every upgrade makes the wrapper unpack the new collector build.
func (oc OtelCollector) Upgrade() error {
	oc.otelCollectorDirectories = newOtelCollectorDirectories()
	if err := template.GenerateTemplate(oc); err != nil {
		return fmt.Errorf("failed to generate otel-collector template: %w", err)
	}
	if err := common.CreateDirs([]string{oc.WorkDir}); err != nil {
		return err
	}
	if err := oc.createConfigDir(); err != nil {
		return err
	}
	return oc.Start()
}

func (oc OtelCollector) Reconfigure() error {
	log.Info("Reconfiguring otel-collector")
	if err := template.GenerateTemplate(oc); err != nil {
		return fmt.Errorf("failed to generate otel-collector template: %w", err)
	}
	log.Info("otel-collector reconfigured")
	return nil
}

func (oc OtelCollector) PreUpgrade() error { return nil }
