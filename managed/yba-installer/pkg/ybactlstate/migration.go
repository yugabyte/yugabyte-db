package ybactlstate

import (
	"bytes"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"

	"github.com/spf13/viper"

	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/common"
	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/config"
	log "github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/logging"
)

const defaultMigratorValue = -1
const promConfigMV = 2
const postgresUserMV = 3
const ymlTypeFixMV = 4
const promOomConfgMV = 5
const promTLSCipherSuites = 6
const asRoot = 7
const ybaWait = 8
const initialized = 9
const asRootRetry = 10
const improvedCertHandling = 11
const stateServices = 12
const asRootState = 13
const nodeExporterConfig = 14
const perfAdvisorConfig = 15
const fipsConfig = 16
const fipsState = 17
const pgInitialMajorVersion = 18
const otelCollectorConfig = 19

// Please do not use this in ybactlstate package, only use getSchemaVersion()
var schemaVersionCache = -1

func handleMigration(state *State) error {
	if err := updateSchemaTracking(state); err != nil {
		return err
	}
	nextSchema := 0
	endSchema := getSchemaVersion()
	updateMade := false
	for nextSchema < endSchema {
		nextSchema++
		migrate, defined := migrations[nextSchema]
		if slices.Contains(state._internalFields.RunSchemas, nextSchema) {
			if !defined || !state.lostStateField(migrate.stateField) {
				continue
			}
			log.Warn(fmt.Sprintf("state file is missing %s, re-running migration %d",
				strings.Join(migrate.stateField, "."), nextSchema))
			state._internalFields.RunSchemas = slices.DeleteFunc(state._internalFields.RunSchemas,
				func(s int) bool { return s == nextSchema })
		}
		if !defined {
			log.Debug("skipping migration " + strconv.Itoa(nextSchema) + " as it is not defined")
			continue
		}
		updateMade = true
		log.Debug(fmt.Sprintf("running migration %d", nextSchema))
		if err := migrate.run(state); err != nil {
			return fmt.Errorf("failed to run migration %d: %w", nextSchema, err)
		}
		log.Debug(fmt.Sprintf("migration %d complete", nextSchema))
		state._internalFields.RunSchemas = append(state._internalFields.RunSchemas, nextSchema)
	}
	if !updateMade {
		log.DebugLF("no migrations run")
		return nil
	}
	// StoreState in order to persist migration SchemaVersion
	return StoreState(state)
}

// lostStateField reports whether a field written by a migration is absent from the state file
// this state was loaded from.
func (s *State) lostStateField(path []string) bool {
	return len(path) > 0 && s._loadedFields != nil && !hasJsonPath(s._loadedFields, path)
}

// Update how we track the schema version. Previously, we tracked the max version with the schema
// Version variable. Now, we want to explicitly track only the executed schemas. We will assume if
// this transfer needs to be run, all migrations below the tracked schema version have been run, and
// mark them as run.
func updateSchemaTracking(state *State) error {
	if state._internalFields.RunSchemas != nil {
		log.DebugLF("schema tracking already updated")
		return nil
	}
	// allSchemaSlice returns the list for the current max schema, but we need specifically those
	// that have already been run - tracked previously by the state SchemaVersion
	state._internalFields.RunSchemas = make([]int, 0)
	for _, schemaVersion := range allSchemaSlice() {
		if schemaVersion > state._internalFields.SchemaVersion {
			log.DebugLF(fmt.Sprintf("skipping schema %d as it is not yet run", schemaVersion))
			continue
		}
		state._internalFields.RunSchemas = append(state._internalFields.RunSchemas, schemaVersion)
	}
	log.DebugLF(fmt.Sprintf("updating schema tracking with run schemas of %v",
		state._internalFields.RunSchemas))
	return nil
}

type migrator func(state *State) error

// migration pairs the function that runs a schema change with, for migrations that write into
// the state file, the json path of the field they populate. A yba-ctl older than that field
// drops it when it rewrites the state file (e.g. reconfigure with the installed binary after a
// failed upgrade attempt) while the migration stays marked as run, so handleMigration uses the
// path to notice the loss and run the migration again.
type migration struct {
	run        migrator
	stateField []string
}

// Migrate on default is a no-op, mainly assuming that the default values given to struct fields
// are sufficient.
func defaultMigrate(state *State) error {
	return nil
}

func migratePrometheus(state *State) error {

	promSettings := [3]string{
		"prometheus.timeout", "prometheus.scrapeInterval", "prometheus.scrapeTimeout"}
	for _, set := range promSettings {
		val := viper.GetInt(set)
		if val != 0 {
			err := common.SetYamlValue(common.InputFile(), set, fmt.Sprintf("%ds", val))
			if err != nil {
				return err
			}
		}
	}

	if !viper.IsSet("prometheus.retentionTime") {
		viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
		err := common.SetYamlValue(common.InputFile(), "prometheus.retentionTime",
			viper.GetString("prometheus.retentionTime"))
		if err != nil {
			return fmt.Errorf("Error migrating prometheus retention time: %s", err.Error())
		}
	}

	common.InitViper()
	return nil
}

func migratePostgresUser(state *State) error {
	if !viper.IsSet("postgres.install.username") {
		viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
		if err := common.SetYamlValue(common.InputFile(), "postgres.install.username",
			viper.GetString("postgres.install.username")); err != nil {
			return fmt.Errorf("Error migrating postgres user: %s", err.Error())
		}
	}
	common.InitViper()
	return nil
}

func migrateYmlTypes(state *State) error {
	log.Info("Entering migrateYmlTypes")
	typeMap := map[string]string{
		"platform.port":                        "int",
		"platform.hsts_enabled":                "bool",
		"platform.useOauth":                    "bool",
		"platform.restartSeconds":              "int",
		"platform.proxy.enable":                "bool",
		"platform.proxy.java_http_proxy_port":  "int",
		"platform.proxy.java_https_proxy_port": "int",
		"postgres.install.enabled":             "bool",
		"postgres.install.port":                "int",
		"postgres.install.ldap_enabled":        "bool",
		"postgres.install.ldap_port":           "int",
		"postgres.install.secure_ldap":         "bool",
		"postgres.useExisting.enabled":         "bool",
		"postgres.useExisting.port":            "int",
		"prometheus.port":                      "int",
		"prometheus.restartSeconds":            "int",
		"prometheus.maxConcurrency":            "int",
		"prometheus.maxSamples":                "int",
		"prometheus.enableHttps":               "bool",
		"prometheus.enableAuth":                "bool",
	}

	for key, typeStr := range typeMap {
		value := viper.GetString(key)
		if len(value) == 0 || value == "" {
			log.Warn("Could not find value for key " + key)
			continue
		}
		switch typeStr {
		case "int":
			i, err := strconv.Atoi(value)
			if err != nil {
				log.Warn(fmt.Sprintf("Could not convert %s: %s int.", key, value))
				return err
			}
			err = common.SetYamlValue(common.InputFile(), key, i)
			if err != nil {
				log.Warn("error setting yaml value " + key + value)
				return err
			}
		case "bool":
			b, err := strconv.ParseBool(value)
			if err != nil {
				log.Warn(fmt.Sprintf("Could not convert %s: %s to bool.", key, value))
				return err
			}
			err = common.SetYamlValue(common.InputFile(), key, b)
			if err != nil {
				log.Warn("Error setting yaml value " + key + value)
				return err
			}
		}
	}
	common.InitViper()
	return nil
}

func migratePrometheusOOMConfig(state *State) error {

	if !viper.IsSet("prometheus.oomScoreAdjust") {
		viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
		err := common.SetYamlValue(common.InputFile(), "prometheus.oomScoreAdjust",
			viper.GetString("prometheus.oomScoreAdjust"))
		if err != nil {
			return fmt.Errorf("Error migrating prometheus OOM config: %s", err.Error())
		}
	}

	common.InitViper()
	return nil
}

func migratePrometheusTLSCipherSuites(state *State) error {
	log.Info("Entering migrating tls cipher suites")
	if !viper.IsSet("prometheus.allowedTLSCiphers") {
		viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
		err := common.SetYamlValue(common.InputFile(), "prometheus.allowedTLSCiphers",
			viper.GetStringSlice("prometheus.allowedTLSCiphers"))
		if err != nil {
			return fmt.Errorf("Error migrating prometheus tls cipher suite config: %s", err.Error())
		}
	}

	common.InitViper()
	return nil
}

func migrateAsRootConfig(state *State) error {
	if !viper.IsSet("as_root") {
		viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
		err := common.SetYamlValue(common.InputFile(), "as_root", common.HasSudoAccess())
		if err != nil {
			return fmt.Errorf("Error migrating as_root config: %s", err.Error())
		}
	}

	common.InitViper()
	return nil
}

func migrateYbaWait(state *State) error {
	if !viper.IsSet("wait_for_yba_ready_secs") {
		log.Info("wait for ready not set")
		viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
		log.Info(fmt.Sprintf("setting to %d", viper.GetInt("wait_for_yba_ready_secs")))
		err := common.SetYamlValue(common.InputFile(), "wait_for_yba_ready_secs",
			viper.GetInt("wait_for_yba_ready_secs"))
		if err != nil {
			return fmt.Errorf("Error migrating yb_wait config: %s", err.Error())
		}
	} else {
		log.Info("wait for ready set")
	}

	common.InitViper()
	return nil
}

func migrateCertHandler(state *State) error {
	cert, err := common.GetFirstCertInServerPem()
	if err != nil || cert == nil {
		return fmt.Errorf("failed to get self-signed CA cert: %w", err)
	}
	// If the cert doesn't exist OR the only org is not yugabyte, its a custom cert. Update the state
	// to show self signed as false.
	if len(cert.Issuer.Organization) == 1 &&
		cert.Issuer.Organization[0] == "Yugabyte Self-Signed CA" {
		log.DebugLF("Found self-signed cert, removing entries from config")
		state.Config.SelfSignedCert = true
		common.SetYamlValue(common.InputFile(), "server_cert_path", "")
		common.SetYamlValue(common.InputFile(), "server_key_path", "")
		common.InitViper()
	} else {
		log.DebugLF("Found custom Cert")
		state.Config.SelfSignedCert = false
	}
	return nil
}

func migrateStateServices(state *State) error {
	state.Services = Services{
		PerfAdvisor: false, // Upgrade case will not have perf advisor enabled
		Platform:    true,  // Platform is always enabled
	}
	return nil
}

func migrateAsRootState(state *State) error {
	state.Config.AsRoot = viper.GetBool("as_root")
	return nil
}

// migratePerfAdvisorConfig backfills the perfAdvisor.* section in yba-ctl.yml
// on upgrades from a version that pre-dates Performance Advisor. Default
// values are sourced from viper after overlaying the reference yba-ctl.yml,
// so the migration stays in sync with the canonical defaults without
// duplicating them.
//
// Note: viper.IsSet on the global viper returns true for any key that has a
// registered default (see Viper.find which consults v.defaults), so it can't
// be used here to determine whether the user's file already has a key. We
// load the user's file into a fresh viper (no defaults) to make that check.
func migratePerfAdvisorConfig(state *State) error {
	keys := []string{
		"perfAdvisor.enabled",
		"perfAdvisor.port",
		"perfAdvisor.restartSeconds",
		"perfAdvisor.paSecret",
		"perfAdvisor.tls.enabled",
		"perfAdvisor.tls.sslProtocols",
		"perfAdvisor.tls.hsts",
		"perfAdvisor.tls.keystorePassword",
		"perfAdvisor.callhome.enabled",
		"perfAdvisor.callhome.environment",
	}
	userCfg := viper.New()
	userCfg.SetConfigFile(common.InputFile())
	if err := userCfg.ReadInConfig(); err != nil {
		return fmt.Errorf("error reading %s: %w", common.InputFile(), err)
	}
	viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
	for _, key := range keys {
		if userCfg.IsSet(key) {
			continue
		}
		if err := common.SetYamlValue(common.InputFile(), key, viper.Get(key)); err != nil {
			return fmt.Errorf("error migrating %s: %w", key, err)
		}
	}
	common.InitViper()
	return nil
}

// migrateFipsConfig adds the fips block to yba-ctl.yml. Existing files are never regenerated, so
// without this an upgraded install has no fips key to set - the templates still render because
// viper supplies the default, but an operator cannot turn FIPS on without hand-editing the yml.
func migrateFipsConfig(state *State) error {
	const key = "fips.enabled"

	// The global viper cannot answer this: viper.IsSet consults registered defaults, so it is true
	// for any key with a SetDefault whether or not the user's file has it. A fresh viper reading
	// only that file is the discriminator. The six older migrations above get away with the global
	// one because none of their keys has a default registered.
	userCfg := viper.New()
	userCfg.SetConfigFile(common.InputFile())
	if err := userCfg.ReadInConfig(); err != nil {
		return fmt.Errorf("error reading %s: %w", common.InputFile(), err)
	}
	if userCfg.IsSet(key) {
		return nil
	}

	// Overlaying the reference config mutates the global viper, so it happens only on the path
	// that needs the default, and InitViper below puts it back.
	viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
	if err := common.SetYamlValue(common.InputFile(), key, viper.Get(key)); err != nil {
		return fmt.Errorf("error migrating %s: %w", key, err)
	}
	common.InitViper()
	return nil
}

// migrateOtelCollectorConfig adds the otelCollector keys to yba-ctl.yml on upgrades from a version
// that pre-dates the otel-collector service, so an operator can see and change them. As in
// migrateFipsConfig, the keys have registered defaults, so only a fresh viper reading the user's
// file can tell whether they are already there.
func migrateOtelCollectorConfig(state *State) error {
	userCfg := viper.New()
	userCfg.SetConfigFile(common.InputFile())
	if err := userCfg.ReadInConfig(); err != nil {
		return fmt.Errorf("error reading %s: %w", common.InputFile(), err)
	}
	viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
	for _, key := range []string{"otelCollector.enabled", "otelCollector.metricsPort"} {
		if userCfg.IsSet(key) {
			continue
		}
		if err := common.SetYamlValue(common.InputFile(), key, viper.Get(key)); err != nil {
			return fmt.Errorf("error migrating %s: %w", key, err)
		}
	}
	common.InitViper()
	return nil
}

// migrateInitialized migrates the initialized flag - all previous installs
// have been initialized so set to true
func migrateInitialized(state *State) error {
	state.Initialized = true
	return nil
}

// migrateNodeExporterConfig backfills the nodeExporter.* section in yba-ctl.yml
// on upgrades from a version that pre-dates the co-located node-exporter.
// Default values are sourced from viper after overlaying the reference
// yba-ctl.yml, so the migration stays in sync with the canonical defaults
// without duplicating them.
//
// Note: viper.IsSet on the global viper returns true for any key that has a
// registered default (see Viper.find which consults v.defaults), so it can't
// be used here to determine whether the user's file already has a key. We
// load the user's file into a fresh viper (no defaults) to make that check.
func migrateNodeExporterConfig(state *State) error {
	keys := []string{
		"nodeExporter.enabled",
		"nodeExporter.port",
		"nodeExporter.scheme",
		"nodeExporter.enableAuth",
		"nodeExporter.authUsername",
		"nodeExporter.authPassword",
	}
	userCfg := viper.New()
	userCfg.SetConfigFile(common.InputFile())
	if err := userCfg.ReadInConfig(); err != nil {
		return fmt.Errorf("error reading %s: %w", common.InputFile(), err)
	}
	viper.ReadConfig(bytes.NewBufferString(config.ReferenceYbaCtlConfig))
	for _, key := range keys {
		if userCfg.IsSet(key) {
			continue
		}
		if err := common.SetYamlValue(common.InputFile(), key, viper.Get(key)); err != nil {
			return fmt.Errorf("error migrating %s: %w", key, err)
		}
	}
	common.InitViper()
	return nil
}

// migrateFipsState records the FIPS mode an existing install is running in. It is read from the
// installed platform unit, which only carries the approved-only flag in FIPS mode, rather than from
// yba-ctl.yml, which may already hold the change the state is meant to refuse.
func migrateFipsState(state *State) error {
	unit, err := os.ReadFile(filepath.Join(common.SystemdDir, "yb-platform.service"))
	if err != nil {
		if os.IsNotExist(err) {
			state.Config.FipsEnabled = viper.GetBool("fips.enabled")
			return nil
		}
		return fmt.Errorf("reading the platform service to determine FIPS mode: %w", err)
	}
	state.Config.FipsEnabled = strings.Contains(string(unit),
		"-Dorg.bouncycastle.fips.approved_only=true")
	return nil
}

// migratePgInitialMajorVersion records the major version of the running postgres cluster. Installs
// that predate this field may have been pg_upgraded since their first cluster, but every release
// before it bundled a postgres older than 18, so the running version is on the same side of 18.
func migratePgInitialMajorVersion(state *State) error {
	dataDir, err := common.InstalledPostgresDataDir()
	if errors.Is(err, os.ErrNotExist) {
		// No cluster yet (dataless install) or none managed by yba-ctl: one created later starts at
		// the bundled version.
		state.Postgres.InitialMajorVersion = common.PostgresMajorVersion(common.PostgresVersion)
		return nil
	} else if err != nil {
		return err
	}
	major, err := common.PostgresClusterMajorVersion(dataDir)
	if err != nil {
		return err
	}
	state.Postgres.InitialMajorVersion = major
	return nil
}

var migrations = map[int]migration{
	defaultMigratorValue: {run: defaultMigrate},
	promConfigMV:         {run: migratePrometheus},
	postgresUserMV:       {run: migratePostgresUser},
	ymlTypeFixMV:         {run: migrateYmlTypes},
	promOomConfgMV:       {run: migratePrometheusOOMConfig},
	promTLSCipherSuites:  {run: migratePrometheusTLSCipherSuites},
	asRoot:               {run: migrateAsRootConfig},
	ybaWait:              {run: migrateYbaWait},
	initialized:          {run: migrateInitialized, stateField: []string{"initialized"}},
	asRootRetry:          {run: migrateAsRootConfig},
	improvedCertHandling: {run: migrateCertHandler, stateField: []string{"config", "self_signed_cert"}},
	stateServices:        {run: migrateStateServices, stateField: []string{"services"}},
	asRootState:          {run: migrateAsRootState, stateField: []string{"config", "as_root"}},
	nodeExporterConfig:   {run: migrateNodeExporterConfig},
	perfAdvisorConfig:    {run: migratePerfAdvisorConfig},
	fipsConfig:           {run: migrateFipsConfig},
	fipsState:            {run: migrateFipsState, stateField: []string{"config", "fips_enabled"}},
	pgInitialMajorVersion: {run: migratePgInitialMajorVersion,
		stateField: []string{"postgres", "initial_major_version"}},
	otelCollectorConfig: {run: migrateOtelCollectorConfig},
}

func getSchemaVersion() int {
	if schemaVersionCache == -1 {
		for k := range migrations {
			if k > schemaVersionCache {
				schemaVersionCache = k
			}
		}
	}
	return schemaVersionCache
}

func getMigrations() map[int]migration {
	return migrations
}
