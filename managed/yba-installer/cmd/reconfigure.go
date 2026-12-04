package cmd

import (
	"fmt"
	"os"
	"path/filepath"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/common"
	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/config"
	log "github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/logging"
	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/systemd"
	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/ybactlstate"
)

var reconfigureCmd = &cobra.Command{
	Use: "reconfigure",
	Short: "The reconfigure command is used to apply changes made to yba-ctl.yml to running " +
		"YugabyteDB Anywhere services.",
	Args: cobra.NoArgs,
	Long: `
    The reconfigure command is used to apply changes made to yba-ctl.yml to running
	YugabyteDB Anywhere services. The process involves restarting all associated services.`,
	PreRun: func(cmd *cobra.Command, args []string) {
		if !common.RunFromInstalled() {
			path := filepath.Join(common.YbactlInstallDir(), "yba-ctl")
			log.Fatal("reconfigure must be run from " + path +
				". It may be in the systems $PATH for easy of use.")
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		state, err := ybactlstate.Initialize()
		if err != nil {
			log.Fatal("unable to load yba installer state: " + err.Error())
		}

		if err := state.ValidateReconfig(); err != nil {
			log.Fatal("invalid reconfigure: " + err.Error())
		}

		// Set any necessary config values due to changes
		if err := common.FixConfigValues(); err != nil {
			log.Fatal(fmt.Sprintf("Error changing default config values: %s", err.Error()))
		}

		// Handle PerfAdvisor service installation/uninstallation if enabled flag changed
		perfAdvisorWasEnabled := state.Services.PerfAdvisor
		perfAdvisorNowEnabled := viper.GetBool("perfAdvisor.enabled")

		if perfAdvisorWasEnabled != perfAdvisorNowEnabled {
			perfAdvisorService := serviceManager.ServiceByName("yb-perf-advisor")
			if perfAdvisorService == nil {
				log.Warn("PerfAdvisor service not found in service manager")
			} else if perfAdvisorNowEnabled {
				// Changed from disabled to enabled - install
				log.Info("PerfAdvisor enabled changed from false to true. Installing PerfAdvisor service.")
				if err := perfAdvisorService.Install(); err != nil {
					log.Fatal("Failed to install perf advisor: " + err.Error())
				}
				if err := perfAdvisorService.Initialize(); err != nil {
					log.Fatal("Failed to initialize perf advisor: " + err.Error())
				}
			} else {
				// Changed from enabled to disabled - uninstall
				log.Info("PerfAdvisor enabled changed from true to false. Uninstalling PerfAdvisor service.")
				if err := perfAdvisorService.Uninstall(false); err != nil {
					log.Fatal("Failed to uninstall perf advisor: " + err.Error())
				}
			}
		}

		// Handle node-exporter service installation/uninstallation if enabled flag changed
		nodeExporterWasEnabled := state.Services.NodeExporter
		nodeExporterNowEnabled := viper.GetBool("nodeExporter.enabled")

		if nodeExporterWasEnabled != nodeExporterNowEnabled {
			nodeExporterService := serviceManager.ServiceByName("node-exporter")
			if nodeExporterService == nil {
				log.Warn("node-exporter service not found in service manager")
			} else if nodeExporterNowEnabled {
				log.Info("nodeExporter enabled changed from false to true. Installing node-exporter service.")
				if err := nodeExporterService.Install(); err != nil {
					log.Fatal("Failed to install node-exporter: " + err.Error())
				}
				if err := nodeExporterService.Initialize(); err != nil {
					log.Fatal("Failed to initialize node-exporter: " + err.Error())
				}
			} else {
				log.Info("nodeExporter enabled changed from true to false. Uninstalling node-exporter service.")
				if err := nodeExporterService.Uninstall(false); err != nil {
					log.Fatal("Failed to uninstall node-exporter: " + err.Error())
				}
			}
		}

		if err := handleCertReconfig(state); err != nil {
			log.Fatal("failed to handle cert reconfig: " + err.Error())
		}

		// Reconfigure restarts postgres, which recovers a postgres whose shared memory logind
		// already removed.
		if common.HasSudoAccess() {
			if err := systemd.EnableLingerIfRemoveIPC(); err != nil {
				log.Fatal(err.Error())
			}
		}

		// Always regenerate the server.pem file
		if err := createPemFormatKeyAndCert(); err != nil {
			log.Fatal("failed to create server.pem: " + err.Error())
		}

		for service := range serviceManager.Services() {
			log.Info("Stopping service " + service.Name())
			service.Stop()
		}

		// Change into the dir we are in so that we can specify paths relative to ourselves
		// TODO(minor): probably not a good idea in the long run
		os.Chdir(common.GetBinaryDir())

		for service := range serviceManager.Services() {
			if err := service.Reconfigure(); err != nil {
				log.Fatal("Failed to reconfigure service " + service.Name() + ": " + err.Error())
			}
			// Set permissions to be safe
			if err := common.SetAllPermissions(); err != nil {
				log.Fatal("error updating permissions for data and software directories: " + err.Error())
			}
			log.Info("Starting service " + service.Name())
			service.Start()
		}

		if err := common.WaitForYBAReady(ybaCtl.Version()); err != nil {
			log.Fatal(err.Error())
		}

		getAndPrintStatus(state)

		// Update state to reflect current service configuration
		state.Services.PerfAdvisor = viper.GetBool("perfAdvisor.enabled")
		state.Services.NodeExporter = viper.GetBool("nodeExporter.enabled")
		if err := ybactlstate.StoreState(state); err != nil {
			log.Fatal("failed to write state: " + err.Error())
		}
	},
}

func handleCertReconfig(state *ybactlstate.State) error {
	hasStateChange := false
	if isMoveToSelfSignedCert(state) {
		log.Info("Generating new self-signed server certificates")
		hasStateChange = true
		state.Config.SelfSignedCert = true
		if err := common.GenerateSelfSignedCerts(); err != nil {
			return fmt.Errorf("failed to generate self signed certs during reconfigure: %w", err)
		}
	}
	if isMoveToCustomCert(state) {
		hasStateChange = true
		state.Config.SelfSignedCert = false
	}
	if isSelfSignedHostnameChange(state) {
		log.Info("Regenerating self signed certs for hostname change")
		hasStateChange = true
		state.Config.Hostname = viper.GetString("host")
		if err := common.RegenerateSelfSignedCerts(); err != nil {
			return fmt.Errorf("failed to regenerate self signed certs during reconfigure: %w", err)
		}
	}

	// Update the state file if any changes were made
	if hasStateChange {
		if err := ybactlstate.StoreState(state); err != nil {
			return fmt.Errorf("failed to write state: %w", err)
		}
	}
	return nil
}

func isMoveToSelfSignedCert(state *ybactlstate.State) bool {
	// Check if the server_cert_path and server_key_path are empty and state shows self signed is true
	if len(viper.GetString("server_cert_path")) == 0 &&
		len(viper.GetString("server_key_path")) == 0 &&
		!state.Config.SelfSignedCert {
		log.Info("Moving to self signed certs")
		return true
	}
	return false
}

func isSelfSignedHostnameChange(state *ybactlstate.State) bool {
	// Check if the hostname has changed and state shows self signed is true
	if state.Config.Hostname != viper.GetString("host") && state.Config.SelfSignedCert {
		log.Info("Hostname has changed")
		return true
	}
	return false
}

func isMoveToCustomCert(state *ybactlstate.State) bool {
	// Check if the server_cert_path and server_key_path are not empty and state shows self signed is false
	if len(viper.GetString("server_cert_path")) != 0 &&
		len(viper.GetString("server_key_path")) != 0 &&
		state.Config.SelfSignedCert {
		log.Info("Moving to custom certs")
		return true
	}
	return false
}

var configGenCmd = &cobra.Command{
	Use:     "generate-config",
	Short:   "Create the default config file. (alias: gen-config, create-config)",
	Aliases: []string{"gen-config", "create-config"},
	Run: func(cmd *cobra.Command, args []string) {
		if _, err := os.Stat(common.InputFile()); err == nil {
			prompt := fmt.Sprintf("Config file '%s' already exists, do you want to overwrite with a "+
				"default config?", common.InputFile())
			if !common.UserConfirm(prompt, common.DefaultNo) {
				log.Info("skipping generate-config")
				return
			}
		}
		config.WriteDefaultConfig()
	},
}

func init() {
	rootCmd.AddCommand(reconfigureCmd, configGenCmd)
}
