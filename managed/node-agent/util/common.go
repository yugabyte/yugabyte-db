// Copyright (c) YugabyteDB, Inc.

package util

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net/url"
	"os"
	"os/user"
	"path"
	"path/filepath"
	"reflect"
	"strconv"
	"strings"
	"sync"

	"github.com/google/uuid"
	"google.golang.org/grpc/metadata"
	"google.golang.org/protobuf/encoding/protojson"
	"google.golang.org/protobuf/proto"
)

const (
	// Node agent common constants.
	DefaultConfig            = "config"
	preflightCheckScript     = "/pkg/scripts/preflight_check.sh"
	earlyoomInstallScript    = "/pkg/scripts/earlyoom-installer.sh"
	nodeAgentDir             = "/node-agent"
	configDir                = "/config"
	certsDir                 = "/cert"
	pexEnvDir                = "/pkg/devops/pex/pexEnv"
	releaseDir               = "/release"
	logsDir                  = "/logs"
	nodeAgentProvisionScript = "/pkg/scripts/node-agent-provision.sh"
	nodeAgentProvisionYaml   = "/pkg/scripts/node-agent-provision.yaml"
	scriptsDir               = "/pkg/scripts"
	templatesDir             = "/pkg/templates"
	upgradeScript            = "/pkg/bin/node-agent-installer.sh"
	versionMetadataFile      = "/pkg/version_metadata.json"
	DefaultShell             = "/bin/bash"
	PlatformApiTokenHeader   = "X-AUTH-YW-API-TOKEN"
	PlatformJwtTokenHeader   = "X-AUTH-YW-API-JWT"
	// Marks a YBA API call as made by YNP so that YBA can tell YNP driven changes to a
	// YNP managed provider apart from user driven ones.
	PlatformYnpRequestHeader = "X-YBA-YNP-REQUEST"
	JwtUserIdClaim           = "userId"
	JwtClientIdClaim         = "clientId"
	JwtClientTypeClaim       = "clientType"
	JwtIssuer                = "https://www.yugabyte.com"
	JwtSubject               = "NODE_AGENT"
	JwtExpirationSecs        = 600 //in seconds
	NodeAgentDefaultLog      = "node_agent.log"
	NodeAgentGrpcDefaultLog  = "grpc.log"
	NodeHomeDirectory        = "/home/yugabyte"
	NodeAgentRegistryPath    = ".yugabyte/node-agent-registry"
	GetCustomersApiEndpoint  = "/api/customers"
	GetVersionEndpoint       = "/api/app_version"
	RequestIdHeader          = "x-request-id"
	CorrelationIdHeader      = "x-correlation-id"
	RequestLogLevelHeader    = "x-request-log-level"

	// Cert names.
	NodeAgentCertFile    = "node_agent.crt"
	NodeAgentKeyFile     = "node_agent.key"
	SignerPublicKeyFile  = "signer.pub"
	SignerPrivateKeyFile = "signer.key"

	NodePort = "9070"

	// Platform config keys.
	PlatformUrlKey            = "platform.url"
	CustomerIdKey             = "platform.cuuid"
	UserIdKey                 = "platform.userId"
	ProviderIdKey             = "platform.puuid"
	PlatformCertsKey          = "platform.certs"
	PlatformCertsUpgradeKey   = "platform.upgrade_certs"
	PlatformVersionKey        = "platform.version"
	PlatformVersionUpdateKey  = "platform.update_version"
	PlatformSkipVerifyCertKey = "platform.skip_verify_cert"
	PlatformCaCertPathKey     = "platform.ca_cert_path"
	PlatformFipsEnabledKey    = "platform.fips_enabled"

	// Node config keys.
	NodeIpKey                     = "node.ip"
	NodeBindIpKey                 = "node.bind_ip"
	NodePortKey                   = "node.port"
	RequestTimeoutKey             = "node.request_timeout_sec"
	NodeNameKey                   = "node.name"
	NodeAgentIdKey                = "node.agent.uuid"
	NodeIdKey                     = "node.uuid"
	NodeInstanceTypeKey           = "node.instance_type"
	NodeAzIdKey                   = "node.azid"
	NodeRegionKey                 = "node.region"
	NodeZoneKey                   = "node.zone"
	NodeAgentLoggerKey            = "node.log"
	NodeAgentGrpcLoggerKey        = "node.grpc.log"
	NodeAgentGrpcLogVerbosityKey  = "node.grpc.log_verbosity"
	NodeAgentGrpcLogMaxMbKey      = "node.grpc.log_max_mb"
	NodeAgentGrpcLogMaxBackupsKey = "node.grpc.log_max_backups"
	NodeAgentGrpcLogMaxDaysKey    = "node.grpc.log_max_days"
	NodeAgentRestartKey           = "node.restart"
	NodeAgentLogLevelKey          = "node.log_level"
	NodeAgentLogMaxMbKey          = "node.log_max_mb"
	NodeAgentLogMaxBackupsKey     = "node.log_max_backups"
	NodeAgentLogMaxDaysKey        = "node.log_max_days"
	NodeAgentDisableMetricsTLSKey = "node.disable_metrics_tls"
	NodeAgentTaskExpirySecsKey    = "node.task_expiry_secs"
	// List of the IANA names of the TLS 1.2 cipher suites the server accepts. Empty means all of
	// Go's secure suites. YBA sets it from yb.node_agent.server.tls_cipher_suites.
	NodeAgentTLSCipherSuitesKey = "node.tls_cipher_suites"
	// Node agent registry keys.
	NodeAgentRegistryHomeKey = "node_agent_home"

	// JWT claims.
	JwtClaimsExpiryKey = "exp"

	// GlobalRuntimeScopeUuid is the UUID for global scope for runtime configs.
	GlobalRuntimeConfigScopeUuid = "00000000-0000-0000-0000-000000000000"
)

const (
	// CorrelationId is to correlate calls with YBA logs.
	CorrelationId ContextKey = "correlation-id"
	// RequestId is to track for a request on this server.
	RequestId ContextKey = "request-id"
	// RequestLogLevel is the log level for the request.
	RequestLogLevel ContextKey = "request-log-level"
)

var (
	nodeAgentHome         string
	onceLoadNodeAgentHome = &sync.Once{}
	ErrNotExist           = errors.New("Entity does not exist")
)

// ContextKey is the key type go context values.
type ContextKey string

// Handler is a generic handler func.
type Handler func(context.Context) (any, error)

// UserDetail is a placeholder for OS user.
type UserDetail struct {
	User           *user.User
	UserID         uint32
	GroupID        uint32
	CurrentUserID  uint32
	CurrentGroupID uint32
	IsCurrent      bool
}

func NewUUID() uuid.UUID {
	return uuid.New()
}

func ExtractBaseURL(value string) (string, error) {
	parsedUrl, err := url.Parse(value)
	if err != nil {
		return "", errors.New("Malformed platform URL")
	}
	var baseUrl string
	if parsedUrl.Port() == "" {
		baseUrl = fmt.Sprintf("%s://%s", parsedUrl.Scheme, parsedUrl.Hostname())
	} else {
		baseUrl = fmt.Sprintf(
			"%s://%s:%s",
			parsedUrl.Scheme,
			parsedUrl.Hostname(),
			parsedUrl.Port(),
		)
	}
	return baseUrl, nil
}

// Returns the platform endpoint for fetching runtime config for a given key in the scope.
func RuntimeConfigEndpoint(cuuid string, scopeUuid string, key string) string {
	return fmt.Sprintf("/api/customers/%s/runtime_config/%s/key/%s", cuuid, scopeUuid, key)
}

// Returns the platform endpoint for fetching providers.
func PlatformGetProvidersEndpoint(cuuid string) string {
	return fmt.Sprintf("/api/customers/%s/providers", cuuid)
}

// Returns the platform endpoint for fetching the provider.
func PlatformGetProviderEndpoint(cuuid, puuid string) string {
	return fmt.Sprintf("/api/customers/%s/providers/%s", cuuid, puuid)
}

// Returns the platform endpoint for fetching the provider by name.
func PlatformGetProviderByNameEndpoint(cuuid, name string) string {
	return fmt.Sprintf("/api/customers/%s/providers?name=%s", cuuid, name)
}

// Returns the platform endpoint for fetching Users.
func PlatformGetUsersEndpoint(cuuid string) string {
	return fmt.Sprintf("/api/customers/%s/users", cuuid)
}

// Returns the platform endpoint for getting the user.
func PlatformGetUserEndpoint(cuuid, uuid string) string {
	return fmt.Sprintf("/api/customers/%s/users/%s", cuuid, uuid)
}

// Returns the platform endpoint for fetching SessionInfo.
func PlatformGetSessionInfoEndpoint() string {
	return "/api/session_info"
}

// Returns the platform endpoint for fetching YBA instance info.
func PlatformGetYBAInfoEndpoint() string {
	return "/api/v2/yba-info"
}

// Returns the platform endpoint for fetching instance types.
func PlatformGetInstanceTypesEndpoint(cuuid string, puuid string) string {
	return fmt.Sprintf("/api/customers/%s/providers/%s/instance_types", cuuid, puuid)
}

// Returns the platform endpoint for registering a node agent.
func PlatformRegisterAgentEndpoint(cuuid string) string {
	return fmt.Sprintf("/api/v1/customers/%s/node_agents", cuuid)
}

// Returns the platform endpoint for getting a node agent by IP.
func PlatformGetNodeAgentEndpoint(cuuid string, ip string) string {
	return fmt.Sprintf("/api/v1/customers/%s/node_agents?nodeIp=%s", cuuid, ip)
}

// Returns the platform endpoint for looking up a certificate UUID by label/name.
func PlatformGetCertificateEndpoint(cuuid string, certificateName string) string {
	return fmt.Sprintf(
		"/api/customers/%s/certificates/%s",
		cuuid,
		url.PathEscape(certificateName),
	)
}

// Returns the platform endpoint for listing certificates for a customer.
func PlatformGetCertificatesEndpoint(cuuid string) string {
	return fmt.Sprintf("/api/customers/%s/certificates", cuuid)
}

// Returns the platform endpoint for unregistering a node agent.
func PlatformUnregisterAgentEndpoint(cuuid string, nuuid string) string {
	return fmt.Sprintf("/api/v1/customers/%s/node_agents/%s", cuuid, nuuid)
}

// Returns the platform endpoint for getting the node agent state.
func PlatformGetAgentStateEndpoint(cuuid string, nuuid string) string {
	return fmt.Sprintf("/api/customers/%s/node_agents/%s/state", cuuid, nuuid)
}

// Returns the platform endpoint for updating the node agent state.
func PlatformPutAgentStateEndpoint(cuuid string, nuuid string) string {
	return fmt.Sprintf("/api/customers/%s/node_agents/%s/state", cuuid, nuuid)
}

// Returns the platform endpoint for updating the node agent state.
func PlatformPutAgentEndpoint(cuuid string, nuuid string) string {
	return fmt.Sprintf("/api/customers/%s/node_agents/%s", cuuid, nuuid)
}

// Returns the platform endpoint for fetching instanceType details.
func PlatformGetInstanceTypeEndpoint(cuuid string, puuid string, instanceType string) string {
	return fmt.Sprintf(
		"/api/customers/%s/providers/%s/instance_types/%s",
		cuuid,
		puuid,
		instanceType,
	)
}

// Returns the platform endpoint for posting the node instances.
// and adding node instance to the platform.
func PlatformPostNodeInstancesEndpoint(cuuid string, azid string) string {
	return fmt.Sprintf("/api/customers/%s/zones/%s/nodes", cuuid, azid)
}

// Returns the platform endpoint for fetching node instances.
func PlatformGetNodeInstancesEndpoint(cuuid string, puuid string) string {
	return fmt.Sprintf("/api/customers/%s/providers/%s/nodes/list", cuuid, puuid)
}

// Returns the platform endpoint for fetching provider by node IP.
func PlatformGetNodeInstanceByIpEndpoint(cuuid string, nodeIp string) string {
	return fmt.Sprintf("/api/customers/%s/nodes?nodeIp=%s", cuuid, nodeIp)
}

// Returns the platform endpoint for validating the node configs.
func PlatformValidateNodeInstanceEndpoint(cuuid string, azid string) string {
	return fmt.Sprintf("/api/customers/%s/zones/%s/nodes/validate", cuuid, azid)
}

// Returns the platform endpoint for deleting a node instance.
func PlatformDeleteNodeInstanceEndpoint(cuuid string, puuid string, ip string) string {
	return fmt.Sprintf("/api/customers/%s/providers/%s/instances/%s", cuuid, puuid, ip)
}

// Returns the home directory.
func MustGetHomeDirectory() string {
	onceLoadNodeAgentHome.Do(func() {
		userHome, err := os.UserHomeDir()
		if err != nil {
			panic(fmt.Sprintf("Unable to fetch the Home Directory - %s", err.Error()))
		}
		// Check the registry first.
		registryPath := path.Join(userHome, NodeAgentRegistryPath)
		if config, err := ConfigWithName(registryPath); err == nil {
			nodeAgentHome = config.String(NodeAgentRegistryHomeKey)
		}
		if nodeAgentHome == "" {
			nodeAgentHome = userHome + nodeAgentDir
		}
	})
	return nodeAgentHome
}

// InstallDir returns the installation directory.
func InstallDir() string {
	return path.Dir(path.Clean(MustGetHomeDirectory()))
}

// Returns the Path to Preflight Checks script
// which should be present in  ~/scripts folder.
func PreflightCheckPath() string {
	return MustGetHomeDirectory() + preflightCheckScript
}

// Returns the Path to Install Earlyoom script
// which should be present in  ~/scripts folder.
func EarlyoomScriptPath() string {
	return MustGetHomeDirectory() + earlyoomInstallScript
}

// Returns the config directory path.
// All the config files should
// be present in this directory.
func ConfigDir() string {
	return MustGetHomeDirectory() + configDir
}

// Returns path to the Certs directory.
func CertsDir() string {
	return MustGetHomeDirectory() + certsDir
}

// PexEnvDir returns the pexEnv path
func PexEnvDir() string {
	return MustGetHomeDirectory() + pexEnvDir
}

const nodeAgentBinary = "/pkg/bin/node-agent"

// NodeAgentBinaryPath returns the node-agent binary through the pkg symlink, which survives
// upgrades, unlike os.Executable's versioned path. Use it in systemd units.
func NodeAgentBinaryPath() string {
	return MustGetHomeDirectory() + nodeAgentBinary
}

// ReleaseDir returns the release dir path.
func ReleaseDir() string {
	return MustGetHomeDirectory() + releaseDir
}

// Returns path to the Logs directory.
func LogsDir() string {
	return MustGetHomeDirectory() + logsDir
}

// Returns path to the installer/upgrade script.
func UpgradeScriptPath() string {
	return MustGetHomeDirectory() + upgradeScript
}

func VersionFile() string {
	return MustGetHomeDirectory() + versionMetadataFile
}

func TemplateDir() string {
	return MustGetHomeDirectory() + templatesDir
}

func ScriptsDir() string {
	return MustGetHomeDirectory() + scriptsDir
}

func NodeAgentProvisioner() string {
	return MustGetHomeDirectory() + nodeAgentProvisionScript
}

func NodeAgentProvisionYaml() string {
	return MustGetHomeDirectory() + nodeAgentProvisionYaml
}

func IsDigits(str string) bool {
	if str == "" {
		return false
	}
	runes := []rune(str)
	for _, r := range runes {
		if r < '0' || r > '9' {
			return false
		}
	}
	return true
}

// UserInfo returns the user, user ID and group ID for the user name.
func UserInfo(username string) (*UserDetail, error) {
	userAcc, err := user.Current()
	if err != nil {
		return nil, err
	}
	currUserID, err := strconv.Atoi(userAcc.Uid)
	if err != nil {
		return nil, err
	}
	currGroupID, err := strconv.Atoi(userAcc.Gid)
	if err != nil {
		return nil, err
	}
	detail := &UserDetail{
		UserID:         uint32(currUserID),
		GroupID:        uint32(currGroupID),
		CurrentUserID:  uint32(currUserID),
		CurrentGroupID: uint32(currGroupID),
		User:           userAcc,
		IsCurrent:      true,
	}
	if username != "" && userAcc.Username != username {
		userAcc, err = user.Lookup(username)
		if err != nil {
			return nil, err
		}
		uid, err := strconv.Atoi(userAcc.Uid)
		if err != nil {
			return nil, err
		}
		gid, err := strconv.Atoi(userAcc.Gid)
		if err != nil {
			return nil, err
		}
		detail.UserID = uint32(uid)
		detail.GroupID = uint32(gid)
		detail.User = userAcc
		detail.IsCurrent = false
	}
	return detail, nil
}

// InheritContextKeys inherits the context related info from a context.
func InheritContextKeys(fromCtx context.Context, toCtx context.Context) context.Context {
	resultCtx := toCtx
	if md, ok := metadata.FromIncomingContext(fromCtx); ok {
		resultCtx = metadata.NewOutgoingContext(resultCtx, md)
	}
	for _, val := range ContextKeys {
		if v := fromCtx.Value(val); v != nil {
			resultCtx = context.WithValue(resultCtx, val, v.(string))
		}
	}
	return resultCtx
}

// ConvertType converts a type from one to another.
func ConvertType(from any, to any) error {
	kind := reflect.TypeOf(to).Kind()
	if kind != reflect.Pointer {
		return fmt.Errorf("Target type (%v) is not a pointer", kind)
	}
	var b []byte
	var err error
	if msg, ok := from.(proto.Message); ok {
		b, err = protojson.Marshal(msg)
	} else {
		b, err = json.Marshal(from)
	}
	if err != nil {
		return err
	}
	return json.Unmarshal(b, to)
}

// ScanDir scans a directory and invokes the callback for every file/dir.
func ScanDir(dir string, callback func(os.FileInfo) (bool, error)) error {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return err
	}
	for _, entry := range entries {
		fInfo, err := entry.Info()
		if err != nil {
			return err
		}
		isContinue, err := callback(fInfo)
		if err != nil {
			return err
		}
		if !isContinue {
			break
		}
	}
	return nil
}

// RemoveSubfolders deletes all immediate subdirectories under dir.
// Non-directory entries in dir are left untouched.
func RemoveSubfolders(dir string) error {
	return ScanDir(dir, func(fInfo os.FileInfo) (bool, error) {
		if !fInfo.IsDir() {
			return true, nil
		}
		return true, os.RemoveAll(path.Join(dir, fInfo.Name()))
	})
}

// Indexable refers to indexable type.
type Indexable interface {
	Index() int
	SetIndex(int)
}

// PriorityQueue implements containers/heap.Interface.
type PriorityQueue[T interface{ Indexable }] struct {
	entries    []T
	comparator func(T, T) bool
}

// NewPriorityQueue returns an instance of PriorityQueue.
func NewPriorityQueue[T interface{ Indexable }](comparator func(T, T) bool) *PriorityQueue[T] {
	return &PriorityQueue[T]{
		entries:    []T{},
		comparator: comparator,
	}
}

// Len implements the method in container/heap.
func (queue *PriorityQueue[T]) Len() int { return len(queue.entries) }

// Less implements the method in container/heap.
func (queue *PriorityQueue[T]) Less(i, j int) bool {
	return queue.comparator(queue.entries[i], queue.entries[j])
}

// Swap implements the method in container/heap.
func (queue *PriorityQueue[T]) Swap(i, j int) {
	queue.entries[i], queue.entries[j] = queue.entries[j], queue.entries[i]
	queue.entries[i].SetIndex(i)
	queue.entries[j].SetIndex(j)
}

// Push implements the method in container/heap.
func (queue *PriorityQueue[T]) Push(item any) {
	entry := item.(T)
	queue.entries = append(queue.entries, entry)
	entry.SetIndex(len(queue.entries) - 1)
}

// Pop implements the method in container/heap.
func (queue *PriorityQueue[T]) Pop() any {
	var zero T
	n := len(queue.entries)
	entry := queue.entries[n-1]
	queue.entries[n-1] = zero
	queue.entries = queue.entries[0 : n-1]
	return entry
}

// Peek returns the least/top entry without removing it.
func (queue *PriorityQueue[T]) Peek() T {
	var zero T
	if len(queue.entries) > 0 {
		return queue.entries[0]
	}
	return zero
}

// StatusError represents an error with a status code.
type StatusError struct {
	code int
	err  error
}

// NewStatusError creates a new StatusError with the given code and error.
func NewStatusError(code int, err error) *StatusError {
	return &StatusError{
		code: code,
		err:  err,
	}
}

// Error implements the error interface.
func (e *StatusError) Error() string {
	return e.err.Error()
}

// Cause returns cause of the error.
func (e *StatusError) Cause() error {
	return e.err
}

// Code returns the status code of the error.
func (e *StatusError) Code() int {
	return e.code
}

// WriteFileIfChanged replaces path atomically with content, owned by username, and leaves it alone if
// it already has that content. Readers never see a partially written file.
func WriteFileIfChanged(path, content string, mode os.FileMode, username string) error {
	if existing, err := os.ReadFile(path); err == nil && string(existing) == content {
		return nil
	}
	userDetail, err := UserInfo(username)
	if err != nil {
		return err
	}
	tmp, err := os.CreateTemp(filepath.Dir(path), "."+filepath.Base(path)+".")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	if _, err := tmp.WriteString(content); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Chmod(mode); err != nil {
		tmp.Close()
		return err
	}
	if !userDetail.IsCurrent {
		if err := tmp.Chown(int(userDetail.UserID), int(userDetail.GroupID)); err != nil {
			tmp.Close()
			return err
		}
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return os.Rename(tmp.Name(), path)
}

// ParseHOCONStringList parses a list as YBA returns a runtime config value: HOCON such as
// ["A","B"], [A, B] or [], with items separated by commas or new lines.
func ParseHOCONStringList(raw string) []string {
	raw = strings.TrimSpace(raw)
	raw = strings.TrimPrefix(raw, "[")
	raw = strings.TrimSuffix(raw, "]")
	items := []string{}
	for _, item := range strings.FieldsFunc(raw, func(r rune) bool {
		return r == ',' || r == '\n' || r == '\r'
	}) {
		item = strings.Trim(strings.TrimSpace(item), "\"")
		if item != "" {
			items = append(items, item)
		}
	}
	return items
}
