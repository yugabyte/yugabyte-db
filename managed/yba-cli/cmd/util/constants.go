/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
	"regexp"
	"strings"
)

// Environment variable fields
const (
	// GCPCredentialsEnv env variable name for gcp provider/storage config/releases
	GCPCredentialsEnv = "GOOGLE_APPLICATION_CREDENTIALS"
	// GCSCredentialsJSON field name to denote in Json request
	GCSCredentialsJSON = "GCS_CREDENTIALS_JSON"
	// UseGCPIAM field name to denote in Json request
	UseGCPIAM = "USE_GCP_IAM"
	// GCPConfigField field name to denote in Json request
	GCPConfigField = "GCP_CONFIG"
	// GCPLocationIDField field name to denote in Json request
	GCPLocationIDField = "LOCATION_ID"
	// GCPProtectionLevelField field name to denote in Json request
	GCPProtectionLevelField = "PROTECTION_LEVEL"
	// GCPKmsEndpointField field name to denote in Json request
	GCPKmsEndpointField = "GCP_KMS_ENDPOINT"
	// GCPKeyRingIDField field name to denote in Json request
	GCPKeyRingIDField = "KEY_RING_ID"
	// GCPCryptoKeyIDField field name to denote in Json request
	GCPCryptoKeyIDField = "CRYPTO_KEY_ID"

	// AWSAccessKeyEnv env variable name for aws provider/storage config/releases
	AWSAccessKeyEnv = "AWS_ACCESS_KEY_ID"
	// AWSSecretAccessKeyEnv env variable name for aws provider/storage config/releases
	AWSSecretAccessKeyEnv = "AWS_SECRET_ACCESS_KEY"
	// IAMInstanceProfile field name to denote in Json request
	IAMInstanceProfile = "IAM_INSTANCE_PROFILE"
	// AWSRegionEnv env variable name for aws kmsc config
	AWSRegionEnv = "AWS_REGION"
	// AWSCMKIDField field name to denote in Json request
	AWSCMKIDField = "cmk_id"
	// AWSCMKPolicyField field name to denote in Json request
	AWSCMKPolicyField = "cmk_policy"
	// AWSEndpointEnv field name to denote in Json request
	AWSEndpointEnv = "AWS_KMS_ENDPOINT"

	// OCIStorageRegionField field name to denote in storage config Json request
	OCIStorageRegionField = "OCI_REGION"
	// OCINamespaceField field name to denote in Json request
	OCINamespaceField = "OCI_NAMESPACE"
	// UseOCIIAM field name to denote in Json request
	UseOCIIAM = "USE_OCI_IAM"
	// OCIS3AccessKeyIDField field name to denote in Json request
	OCIS3AccessKeyIDField = "OCI_S3_ACCESS_KEY_ID"
	// OCIS3SecretAccessKeyField field name to denote in Json request
	OCIS3SecretAccessKeyField = "OCI_S3_SECRET_ACCESS_KEY"
	// OCIS3HostBaseField field name to denote in Json request
	OCIS3HostBaseField = "OCI_S3_HOST_BASE"

	// AzureSubscriptionIDEnv env variable name for azure provider
	AzureSubscriptionIDEnv = "AZURE_SUBSCRIPTION_ID"
	// AzureRGEnv env variable name for azure provider
	AzureRGEnv = "AZURE_RG"
	// AzureTenantIDEnv env variable name for azure provider
	AzureTenantIDEnv = "AZURE_TENANT_ID"
	// AzureClientIDEnv env variable name for azure provider
	AzureClientIDEnv = "AZURE_CLIENT_ID"
	// AzureClientSecretEnv env variable name for azure provider
	AzureClientSecretEnv = "AZURE_CLIENT_SECRET"

	// AzureStorageSasTokenEnv env variable name azure storage config
	AzureStorageSasTokenEnv = "AZURE_STORAGE_SAS_TOKEN"
	// UseAzureIAM field name to denote in Json request
	UseAzureIAM = "USE_AZURE_IAM"

	// AzureClientIDField field name to denote in Json request
	AzureClientIDField = "CLIENT_ID"
	// AzureClientSecretField field name to denote in Json request
	AzureClientSecretField = "CLIENT_SECRET"
	// AzureTenantIDField field name to denote in Json request
	AzureTenantIDField = "TENANT_ID"
	// AzureVaultURLField field name to denote in Json request
	AzureVaultURLField = "AZU_VAULT_URL"
	// AzureKeyNameField field name to denote in Json request
	AzureKeyNameField = "AZU_KEY_NAME"
	// AzureKeyAlgorithmField field name to denote in Json request
	AzureKeyAlgorithmField = "AZU_KEY_ALGORITHM"
	// AzureKeySizeField field name to denote in Json request
	AzureKeySizeField = "AZU_KEY_SIZE"

	// CipherTrust fields for KMS config request
	// CipherTrustManagerURLField field name to denote in Json request
	CipherTrustManagerURLField = "CIPHERTRUST_MANAGER_URL"
	// CipherTrustAuthTypeField field name to denote in Json request
	CipherTrustAuthTypeField = "AUTH_TYPE"
	// CipherTrustUsernameField field name to denote in Json request
	CipherTrustUsernameField = "USERNAME"
	// CipherTrustPasswordField field name to denote in Json request
	CipherTrustPasswordField = "PASSWORD"
	// CipherTrustRefreshTokenField field name to denote in Json request
	CipherTrustRefreshTokenField = "REFRESH_TOKEN"
	// CipherTrustKeyNameField field name to denote in Json request
	CipherTrustKeyNameField = "KEY_NAME"
	// CipherTrustKeyAlgorithmField field name to denote in Json request
	CipherTrustKeyAlgorithmField = "KEY_ALGORITHM"
	// CipherTrustKeySizeField field name to denote in Json request
	CipherTrustKeySizeField = "KEY_SIZE"

	// OCI KMS config field names. These match OciKmsAuthConfigField on the server.
	// OCITenancyIDField field name to denote in Json request
	OCITenancyIDField = "ociTenancyId"
	// OCIUserIDField field name to denote in Json request
	OCIUserIDField = "ociUserId"
	// OCIFingerprintField field name to denote in Json request
	OCIFingerprintField = "ociFingerprint"
	// OCIPrivateKeyContentField field name to denote in Json request
	OCIPrivateKeyContentField = "ociPrivateKeyContent"
	// OCIAuthTypeField field name to denote in Json request
	OCIAuthTypeField = "ociAuthType"
	// OCICompartmentIDField field name to denote in Json request
	OCICompartmentIDField = "ociCompartmentId"
	// OCIVaultIDField field name to denote in Json request
	OCIVaultIDField = "ociVaultId"
	// OCIKmsRegionField field name to denote in KMS config Json request
	OCIKmsRegionField = "ociRegion"
	// OCIKeyNameField field name to denote in Json request
	OCIKeyNameField = "ociKeyName"
	// OCIKeyOCIDField field name to denote in Json request
	OCIKeyOCIDField = "ociKeyOcid"

	// OCIAuthTypeAPIKey is API signing key authentication
	OCIAuthTypeAPIKey = "API_KEY"
	// OCIAuthTypeInstancePrincipal is OCI instance principal authentication
	OCIAuthTypeInstancePrincipal = "INSTANCE_PRINCIPAL"

	// OCITenancyIDEnv env variable name for oci kms config and provider
	OCITenancyIDEnv = "OCI_TENANCY"
	// OCIUserIDEnv env variable name for oci kms config and provider
	OCIUserIDEnv = "OCI_USER"
	// OCIFingerprintEnv env variable name for oci kms config and provider
	OCIFingerprintEnv = "OCI_FINGERPRINT"
	// OCIPrivateKeyFileEnv env variable name for oci kms config and provider
	OCIPrivateKeyFileEnv = "OCI_PRIVATE_KEY_FILE"
	// OCIRegionEnv env variable name for oci kms config and provider
	OCIRegionEnv = "OCI_REGION"
	// OCIAuthTypeEnv env variable name for oci provider
	OCIAuthTypeEnv = "OCI_AUTH_TYPE"
	// OCICompartmentIDEnv env variable name for oci provider
	OCICompartmentIDEnv = "OCI_COMPARTMENT_ID"
	// OCIHostedZoneIDEnv env variable name for oci provider
	OCIHostedZoneIDEnv = "OCI_HOSTED_ZONE_ID"

	// HashicorpVaultTokenEnv env variable name for hashicorp vault
	HashicorpVaultTokenEnv = "VAULT_TOKEN"
	// HashicorpVaultAddressEnv env variable name for hashicorp vault
	HashicorpVaultAddressEnv = "VAULT_ADDR"
	// HashicorpVaulNamespaceEnv env variable name for hashicorp vault
	HashicorpVaultNamespaceEnv = "VAULT_NAMESPACE"

	// HashicorpVaultAddressField variable name for hashicorp vault
	HashicorpVaultAddressField = "HC_VAULT_ADDRESS"
	// HashicorpVaultTokenField variable name for hashicorp vault
	HashicorpVaultTokenField = "HC_VAULT_TOKEN"
	// HashicorpVaultNamespaceField variable name for hashicorp vault
	HashicorpVaultNamespaceField = "HC_VAULT_NAMESPACE"
	// HashicorpVaultEngineField variable name for hashicorp vault
	HashicorpVaultEngineField = "HC_VAULT_ENGINE"
	// HashicorpVaultMountPathField variable name for hashicorp vault
	HashicorpVaultMountPathField = "HC_VAULT_MOUNT_PATH"
	// HashicorpVaultKeyNameField variable name for hashicorp vault
	HashicorpVaultKeyNameField = "HC_VAULT_KEY_NAME"
	// HashicorpVaultRoleIDField variable name for hashicorp vault
	HashicorpVaultRoleIDField = "HC_VAULT_ROLE_ID"
	// HashicorpVaultSecretIDField variable name for hashicorp vault
	HashicorpVaultSecretIDField = "HC_VAULT_SECRET_ID"
	// HashicorpVaultAuthNamespaceField variable name for hashicorp vault
	HashicorpVaultAuthNamespaceField = "HC_VAULT_AUTH_NAMESPACE"
)

// URL scheme
const (
	// HTTPURLScheme http scheme
	HTTPURLScheme = "http"
	// HTTPSURLScheme https scheme
	HTTPSURLScheme = "https"
)

// Minimum YugabyteDB Anywhere versions to support operation
const (

	// YBAAllowUniverseMinVersion specifies minimum version
	// required to use Universe resource via YBA CLI
	YBAAllowUniverseMinVersion = "2.17.1.0-b371"

	// YBAAllowBackupMinVersion specifies minimum version
	// required to use Scheduled Backup resource via YBA CLI
	YBAAllowBackupMinVersion = "2.18.1.0-b20"

	// YBAAllowEditProviderMinVersion specifies minimum version
	// required to Edit a Provider (onprem or cloud) resource
	// via YBA CLI
	YBAAllowNewProviderMinVersion = "2.18.0.0-b65"

	// YBAAllowFailureSubTaskListMinVersion specifies minimum version
	// required to fetch failed subtask message from YugabyteDB Anywhere
	YBAAllowFailureSubTaskListMinVersion = "2.19.0.0-b68"

	// YBAAllowNewReleaseMinStableVersion specifies minimum version
	// required to use New Release via YBA CLI
	YBAAllowNewReleaseMinStableVersion = "2024.2.0.0-b1"

	// YBAAllowNewReleaseMinPreviewVersion specifies minimum version
	// required to use New Release via YBA CLI
	YBAAllowNewReleaseMinPreviewVersion = "2.23.1.0-b27"

	// YBAAllowNewAttachDetachMinStableVersion and
	// YBAAllowNewAttachDetachMinPreviewVersion specify the minimum
	// stable and preview versions for attach/detach feature on YBA CLI
	YBAAllowNewAttachDetachMinStableVersion  = "2025.2.0.0-b1"
	YBAAllowNewAttachDetachMinPreviewVersion = "2.27.0.0-b151"

	// YBAAllowPagedTaskListMinStableVersion and YBAAllowPagedTaskListMinPreviewVersion
	// specify the minimum versions for the v2 paged task list API with working time filters
	// (PLAT-22318)
	YBAAllowPagedTaskListMinStableVersion  = "2026.2.0.0-b0"
	YBAAllowPagedTaskListMinPreviewVersion = "2.31.0.7521-b0"

	// YBAAllowPagedListMinStableVersion and YBAAllowPagedListMinPreviewVersion specify the
	// minimum versions for the v2 paged PITR config, incremental backup and KMS config list
	// APIs. They landed before the task list fix, so its minimums cover them.
	YBAAllowPagedListMinStableVersion  = YBAAllowPagedTaskListMinStableVersion
	YBAAllowPagedListMinPreviewVersion = YBAAllowPagedTaskListMinPreviewVersion

	MinCLIStableVersion  = "2024.1.0.0-b4"
	MinCLIPreviewVersion = "2.21.0.0-b545"

	// YBAAllowTelemetryProviderMinPreviewVersion specifies minimum version
	// required to use Telemetry Provider resource via YBA CLI
	YBAAllowTelemetryProviderMinPreviewVersion = "2.23.1.0-b27"

	// YBAAllowTelemetryProviderTypesMinPreviewVersion specifies minimum version
	// required to use the telemetry provider types API (preview line)
	YBAAllowTelemetryProviderTypesMinPreviewVersion = "2.29.0.0-b0"
	// YBAAllowTelemetryProviderTypesMinStableVersion specifies minimum version
	// required to use the telemetry provider types API (stable line)
	YBAAllowTelemetryProviderTypesMinStableVersion = "2025.2.0.0-b1"

	// YBAAllowExportTelemetryConfigMinPreviewVersion specifies minimum version required to
	// use the unified export telemetry config API. This is when the endpoint first shipped,
	// not when it was promoted from internal to preview (2026.1.2.0 / 2.31.0.0).
	YBAAllowExportTelemetryConfigMinPreviewVersion = "2.29.0.0-b0"
	// YBAAllowExportTelemetryConfigMinStableVersion specifies minimum version required to
	// use the unified export telemetry config API
	YBAAllowExportTelemetryConfigMinStableVersion = "2026.1.0.0-b1"

	// YBAAllowServerLogsExportMinPreviewVersion specifies minimum version required for the
	// six server log sections. The API shipped earlier with only audit_logs, query_logs
	// and metrics.
	YBAAllowServerLogsExportMinPreviewVersion = "2.31.0.0-b0"
	// YBAAllowServerLogsExportMinStableVersion specifies minimum version required for the
	// six server log sections of the unified export telemetry config API
	YBAAllowServerLogsExportMinStableVersion = "2026.1.2.0-b1"

	// YBAAllowTelemetryProviderMinStableVersion specifies minimum version
	// required to use Telemetry Provider resource via YBA CLI
	YBAAllowTelemetryProviderMinStableVersion = "2024.1.2.0-b78"
)

// UniverseStates
const (
	// ReadyUniverseState state
	ReadyUniverseState = "Ready"
	// PausedUniverseState state
	PausedUniverseState = "Paused"
	// PendingUniverseState state
	PendingUniverseState = "Pending"
	// WarningUniverseState state
	WarningUniverseState = "Warning"
	// BadUniverseState state
	BadUniverseState = "Error"
	// UnknownUniverseState state
	UnknownUniverseState = "Loading"
)

// ProviderStates
const (
	// ReadyProviderState state
	ReadyProviderState = "READY"
	// UpdatingProviderState state
	UpdatingProviderState = "UPDATING"
	// ErrorroviderState state
	ErrorProviderState = "ERROR"
	// DeletingProviderState state
	DeletingProviderState = "DELETING"
)

// BackupStates
const (
	// InProgressBackupState state
	InProgressBackupState = "InProgress"
	// CompletedBackupState state
	CompletedBackupState = "Completed"
	// FailedBackupState state
	FailedBackupState = "Failed"
	// SkippedBackupState state
	SkippedBackupState = "Skipped"
	// FailedToDeleteBackupState state
	FailedToDeleteBackupState = "FailedToDelete"
	// StoppingBackupState state
	StoppingBackupState = "Stopping"
	// StoppedBackupState state
	StoppedBackupState = "Stopped"
	// QueuedForDeletionBackupState state
	QueuedForDeletionBackupState = "QueuedForDeletion"
	// QueuedForForcedDeletionBackupState state
	QueuedForForcedDeletionBackupState = "QueuedForForcedDeletion"
	// DeleteInProgressBackupState state
	DeleteInProgressBackupState = "DeleteInProgress"
)

// Scopes of runtime configuration
const (
	// UniverseScope scope
	UniverseScope = "UNIVERSE"
	// ProviderScope scope
	ProviderScope = "PROVIDER"
	// CustomerScope scope
	CustomerScope = "CUSTOMER"
	// GlobalScope scope
	GlobalScope = "GLOBAL"
)

// ScheduleBackupStates
const (
	// DeletingScheduleBackupState state
	DeletingScheduleBackupState = "Deleting"
	// ErrorScheduleBackupState state
	ErrorScheduleBackupState = "Error"
	// ActiveScheduleBackupState state
	ActiveScheduleBackupState = "Active"
	// CreatingScheduleBackupState state
	CreatingScheduleBackupState = "Creating"
	// PausedScheduleBackupState state
	PausedScheduleBackupState = "Paused"
	// StoppedScheduleBackupState state
	StoppedScheduleBackupState = "Stopped"
	// EditingScheduleBackupState state
	EditingScheduleBackupState = "Editing"
)

// ReleaseResponseStates
const (
	// WaitingReleaseResponseState state
	WaitingReleaseResponseState = "waiting"
	// RunningReleaseResponseState state
	RunningReleaseResponseState = "running"
	// SuccessReleaseResponseState state
	SuccessReleaseResponseState = "success"
	// FailureReleaseResponseState state
	FailureReleaseResponseState = "failure"
)

// RestoreStates
const (
	// InProgressRestoreState state
	InProgressRestoreState = "InProgress"
	// CompletedRestoreState state
	CompletedRestoreState = "Completed"
	// FailedRestoreState state
	FailedRestoreState = "Failed"
	// AbortedRestoreState state
	AbortedRestoreState = "Aborted"
	// CreatedRestoreState state
	CreatedRestoreState = "Created"
)

// Allowed states for YugabyteDB Anywhere Tasks
const (
	// CreateTaskStatus task status
	CreatedTaskStatus = "Created"
	// InitializingTaskStatus task status
	InitializingTaskStatus = "Initializing"
	// RunningTaskStatus task status
	RunningTaskStatus = "Running"
	// SuccessTaskStatus task status
	SuccessTaskStatus = "Success"
	// FailureTaskStatus task status
	FailureTaskStatus = "Failure"
	// UnknownTaskStatus task status
	UnknownTaskStatus = "Unknown"
	// AbortTaskStatus task status
	AbortTaskStatus = "Abort"
	// AbortedTaskStatus task status
	AbortedTaskStatus = "Aborted"
	// PausedTaskStatus task status
	PausedTaskStatus = "Paused"
)

// Allowed states for support bundle
const (
	// RunningSupportBundleState state
	RunningSupportBundleState = "Running"
	// AbortedSupportBundleState state
	AbortedSupportBundleState = "Aborted"
	// SuccessSupportBundleState state
	SuccessSupportBundleState = "Success"
	// FailedSupportBundleState state
	FailedSupportBundleState = "Failed"
)

// Allowed states for XCluster Universe Lifecycle
const (
	// InitializedXClusterState indicates the XCluster universe is initialized
	InitializedXClusterState = "Initialized"
	// RunningXClusterState indicates the XCluster universe is running
	RunningXClusterState = "Running"
	// UpdatingXClusterState indicates the XCluster universe is updating
	UpdatingXClusterState = "Updating"
	// DeletedXClusterUniverseState indicates the XCluster universe has been deleted
	DeletedXClusterUniverseState = "DeletedUniverse"
	// DeletionFailedXClusterState indicates the XCluster universe deletion failed
	DeletionFailedXClusterState = "DeletionFailed"
	// FailedXClusterState indicates the XCluster universe encountered a failure
	FailedXClusterState = "Failed"
)

// Allowed states for XCluster tables
const (
	// UnableToFetchXClusterTableState indicates the XCluster table state is unknown
	UnableToFetchXClusterTableState = "UnableToFetch"
	// UpdatingXClusterTableState indicates the XCluster table is updating
	UpdatingXClusterTableState = "Updating"
	// BootstrappingXClusterTableState indicates the XCluster table is bootstrapping
	BootstrappingXClusterTableState = "Bootstrapping"
	// ValidatingXClusterTableState indicates the XCluster table is validating
	ValidatedXClusterTableState = "Validated"
	// RunningXClusterTableState indicates the XCluster table is running
	RunningXClusterTableState = "Running"
	// FailedXClusterTableState indicates the XCluster table has failed
	FailedXClusterTableState = "Failed"
	// ErrorXClusterTableState indicates the XCluster table has encountered an error
	ErrorXClusterTableState = "Error"
	// WarningXClusterTableState indicates the XCluster table has a warning
	WarningXClusterTableState = "Warning"
	// DroppedFromSourceXClusterTableState indicates the XCluster table has been dropped from source
	DroppedFromSourceXClusterTableState = "DroppedFromSource"
	// DroppedFromTargetXClusterTableState indicates the XCluster table has been dropped from target
	DroppedFromTargetXClusterTableState = "DroppedFromTarget"
	// ExtraTableOnSourceXClusterTableState indicates the XCluster table is extra on source
	ExtraTableOnSourceXClusterTableState = "ExtraTableOnSource"
	// ExtraTableOnTargetXClusterTableState indicates the XCluster table is extra on target
	ExtraTableOnTargetXClusterTableState = "ExtraTableOnTarget"
)

// Node operations allowed on universe
const (
	// AddNode operation
	AddNode = "ADD"
	// StartNode operation
	StartNode = "START"
	// RebootNode operation
	RebootNode = "REBOOT"
	// StopNode operation
	StopNode = "STOP"
	// RemoveNode operation
	RemoveNode = "REMOVE"
	// DeleteNode operation
	DeleteNode = "DELETE"
	// ReplaceNode operation
	ReplaceNode = "REPLACE"
	// DecommissionNode operation
	DecommissionNode = "DECOMMISSION"
	// HardRebootNode operation
	HardRebootNode = "HARD_REBOOT"
	// StartMasterNode operation
	StartMasterNode = "START_MASTER"
	// ReprovisionNode operation
	ReprovisionNode = "REPROVISION"
	// ReleaseNode operation
	ReleaseNode = "RELEASE"
)

const (
	// StorageCustomerConfigType field name to denote in request bodies
	StorageCustomerConfigType = "STORAGE"
)

// Cluster Type
const (
	// PrimaryCluster of universe
	PrimaryCluster = "PRIMARY"
	// ReadReplicaCluster of universe
	ReadReplicaCluster = "ASYNC"
)

// Server Type values
const (
	// MasterServerType for master processes
	MasterServerType = "MASTER"
	// TserverServerType for tserver processes
	TserverServerType = "TSERVER"
	// ControllerServerType for YBC processes
	ControllerServerType = "CONTROLLER"
)

// Operation Type
const (
	// UpgradeOperation type
	UpgradeOperation = "Upgrade"
	// EditOperation type
	EditOperation = "Edit"
	// SecurityOperation type
	SecurityOperation = "Security"
	// PITROperation type
	PITROperation = "PITR"
	// SupportBundleOperation type
	SupportBundleOperation = "SupportBundle"
	// FileCollectionOperation type
	FileCollectionOperation = "FileCollection"
	// RunScriptOperation type
	RunScriptOperation = "RunScript"
)

// Different resource types that are supported in CLI
const (
	// UniverseType resource
	UniverseType = "universe"
	// ProviderType resource
	ProviderType = "provider"
	// StorageConfigurationType resource
	StorageConfigurationType = "storage configuration"
)

// Different cloud provider types
const (
	// util.AWSProviderType type
	AWSProviderType = "aws"
	// AzureProviderType type
	AzureProviderType = "azu"
	// GCPProviderType type
	GCPProviderType = "gcp"
	// OCIProviderType type
	OCIProviderType = "oci"
	// K8sProviderType type
	K8sProviderType = "kubernetes"
	// OnpremProviderType type
	OnpremProviderType = "onprem"
)

// Different telemetry provider types
const (
	// DataDogTelemetryProviderType type
	DataDogTelemetryProviderType = "DATA_DOG"
	// SplunkTelemetryProviderType type
	SplunkTelemetryProviderType = "SPLUNK"
	// AWSCloudWatchTelemetryProviderType type
	AWSCloudWatchTelemetryProviderType = "AWS_CLOUDWATCH"
	// GCPCloudMonitoringTelemetryProviderType type
	GCPCloudMonitoringTelemetryProviderType = "GCP_CLOUD_MONITORING"
	// LokiTelemetryProviderType type
	LokiTelemetryProviderType = "LOKI"
	// DynatraceTelemetryProviderType type
	DynatraceTelemetryProviderType = "DYNATRACE"
	// S3TelemetryProviderType type
	S3TelemetryProviderType = "S3"
	// OTLPTelemetryProviderType type
	OTLPTelemetryProviderType = "OTLP"
)

// LokiAuthTypes for loki
const (
	// BasicLokiAuthType type
	BasicLokiAuthType = "BasicAuth"
	// NoAuthLokiAuthType type
	NoLokiAuthType = "NoAuth"
)

// Telemetry provider auth types, shared by OTLP and Loki. These are the
// serialized names of AuthCredentials.AuthType, not display strings.
const (
	// NoAuthTelemetryAuthType type
	NoAuthTelemetryAuthType = "NoAuth"
	// BasicAuthTelemetryAuthType type
	BasicAuthTelemetryAuthType = "BasicAuth"
	// BearerTokenTelemetryAuthType type
	BearerTokenTelemetryAuthType = "BearerToken"
)

// OTLP exporter protocols. The value selects the collector exporter type
// (gRPC -> otlp, HTTP -> otlphttp), so it is not a free-form string.
const (
	// GRPCOTLPProtocol type
	GRPCOTLPProtocol = "gRPC"
	// HTTPOTLPProtocol type
	HTTPOTLPProtocol = "HTTP"
)

// Compression types accepted by the OTLP exporter. Substituted directly into
// the collector config, so the lowercase spelling is significant.
const (
	// GzipCompressionType type
	GzipCompressionType = "gzip"
	// NoneCompressionType type
	NoneCompressionType = "none"
	// SnappyCompressionType type
	SnappyCompressionType = "snappy"
	// ZstdCompressionType type
	ZstdCompressionType = "zstd"
)

// Marshalers accepted by the S3 exporter. SUMO_IC is logs-only.
const (
	// OTLPJSONMarshaler type
	OTLPJSONMarshaler = "OTLP_JSON"
	// SumoICMarshaler type
	SumoICMarshaler = "SUMO_IC"
)

// S3 partition granularities.
const (
	// HourS3Partition type
	HourS3Partition = "hour"
	// MinuteS3Partition type
	MinuteS3Partition = "minute"
)

// Different kms types
const (
	// util.AWSEARType type
	AWSEARType = "AWS"
	// AzureEARType type
	AzureEARType = "AZU"
	// GCPEARType type
	GCPEARType = "GCP"
	// HashicorpVaultEARType type
	HashicorpVaultEARType = "HASHICORP"
	// CipherTrustEARType type
	CipherTrustEARType = "CIPHERTRUST"
	// OCIEARType type
	OCIEARType = "OCI"
)

// Different storage configuration types
const (
	// S3StorageConfigType type
	S3StorageConfigType = "S3"
	// AzureStorageConfigType type
	AzureStorageConfigType = "AZ"
	// GCSStorageConfigType type
	GCSStorageConfigType = "GCS"
	// NFSStorageConfigType type
	NFSStorageConfigType = "NFS"
	// OCIStorageConfigType type
	OCIStorageConfigType = "OCI"
)

// ClusterTypes for universe
const (
	// PrimaryClusterType for primary cluster
	PrimaryClusterType = "PRIMARY"
	// ReadReplicaClusterType for rrs
	ReadReplicaClusterType = "ASYNC"
)

const (
	// PgSqlTableType table type
	PgSqlTableType = "PGSQL_TABLE_TYPE"

	// YqlTableType table type
	YqlTableType = "YQL_TABLE_TYPE"

	// RedisTableType table type
	RedisTableType = "REDIS_TABLE_TYPE"
)

const (
	// X86_64 architecture
	X86_64 = "x86_64"

	// AARCH64 architecture
	AARCH64 = "aarch64"
)

// Certificate Types
const (
	// SelfSignedCertificateType type
	SelfSignedCertificateType = "SelfSigned"
	// HashicorpVaultCertificateType type
	HashicorpVaultCertificateType = "HashicorpVault"
	// K8sCertManagerCertificateType type
	K8sCertManagerCertificateType = "K8SCertManager"
	// CustomCertHostPathCertificateType type
	CustomCertHostPathCertificateType = "CustomCertHostPath"
	// CustomServerCertCertificateType type
	CustomServerCertCertificateType = "CustomServerCert"
)

// KMSOpType
const (
	// RotateKMSConfigKMSOpType type
	RotateKMSConfigKMSOpType = "ROTATE-KMS-CONFIG"
	// RotateUniverseKeyKMSOpType type
	RotateUniverseKeyKMSOpType = "ROTATE-UNIVERSE-KEY"
)

// OpType
const (
	// EnableOpType type
	EnableOpType = "ENABLE"
	// DisableOpType type
	DisableOpType = "DISABLE"
)

// ResourceType
const (
	// UniverseResourceType type
	UniverseResourceType = "UNIVERSE"
	// RoleResourceType type
	RoleResourceType = "ROLE"
	// UserResourceType type
	UserResourceType = "USER"
	// OtherResourceType type
	OtherResourceType = "OTHER"
)

// RoleType
const (
	// SystemRoleType type
	SystemRoleType = "System"
	// CustomRoleType type
	CustomRoleType = "Custom"
)

// WorkloadType
const (
	// YSQLWorkloadType type
	YSQLWorkloadType = "YSQL"
	// YCQLWorkloadType type
	YCQLWorkloadType = "YCQL"
)

// ExposingServiceState
const (
	// ExposedServiceState type
	ExposedServiceState = "EXPOSED"
	// UnexposedServiceState type
	UnexposedServiceState = "UNEXPOSED"
	// NoneServiceState type
	NoneServiceState = "NONE"
)

// AlertState type
const (
	// ActiveAlertState type
	ActiveAlertState = "ACTIVE"
	// AcknowledgedAlertState type
	AcknowledgedAlertState = "ACKNOWLEDGED"
	// SuspendedAlertState type
	SuspendedAlertState = "SUSPENDED"
	// ResolvedAlertState type
	ResolvedAlertState = "RESOLVED"
)

// AlertSeverity type
const (
	// SevereAlertSeverity type
	SevereAlertSeverity = "SEVERE"
	// WarningAlertSeverity type
	WarningAlertSeverity = "WARNING"
)

// AlertConfigurationTargetType
const (
	// UniverseAlertConfigurationTargetType type
	UniverseAlertConfigurationTargetType = "UNIVERSE"
	// PlatformAlertConfigurationTargetType type
	PlatformAlertConfigurationTargetType = "PLATFORM"
)

// AlertConfigurationDestinationType
const (
	// NoDestinationAlertConfigurationDestinationType type
	NoDestinationAlertConfigurationDestinationType = "NO_DESTINATION"
	// DefaultDestinationAlertConfigurationDestinationType type
	DefaultDestinationAlertConfigurationDestinationType = "DEFAULT_DESTINATION"
	// SelectedDestinationAlertConfigurationDestinationType type
	SelectedDestinationAlertConfigurationDestinationType = "SELECTED_DESTINATION"
)

// XClusterConfigType
const (
	// BasicXClusterConfigType type
	BasicXClusterConfigType = "Basic"
	// TxnXClusterConfigType type
	TxnXClusterConfigType = "Txn"
	// DBXClusterConfigType type
	DBXClusterConfigType = "Db"
)

// HttpAuthType
const (
	// NoAuthHttpAuthType type
	NoAuthHttpAuthType = "NONE"
	// BasicHttpAuthType type
	BasicHttpAuthType = "BASIC"
	// TokenHttpAuthType type
	TokenHttpAuthType = "TOKEN"
)

// AlertChannelTypes
const (
	// EmailAlertChannelType type
	EmailAlertChannelType = "Email"
	// PagerDutyAlertChannelType type
	PagerDutyAlertChannelType = "PagerDuty"
	// SlackAlertChannelType type
	SlackAlertChannelType = "Slack"
	// WebhookAlertChannelType type
	WebhookAlertChannelType = "WebHook"
)

// SortDirection
const (
	// DescSortDirection
	DescSortDirection = "DESC"
	// AscSortDirection
	AscSortDirection = "ASC"
)

// Group MappingTypes
const (
	// OIDCGroupMappingType type
	OIDCGroupMappingType = "OIDC"
	// LDAPGroupMappingType type
	LDAPGroupMappingType = "LDAP"
)

// GlobalScopeUUID is the UUID for global scope
const GlobalScopeUUID = "00000000-0000-0000-0000-000000000000"

// LDAP SSL Types
const (
	// LdapSSLType - LDAPS
	LDAPWithSSL = "ldaps"
	// LdapSSLType - StartTLS
	LDAPWithStartTLS = "starttls"
	// LdapSSLType - None
	LDAPWithoutSSL = "none"
)

// LDAP TLS Versions
const (
	LdapTLSVersion1   = "TLSv1"
	LdapTLSVersion1_1 = "TLSv1_1"
	LdapTLSVersion1_2 = "TLSv1_2"
)

// LDAP Group Search Scopes
const (
	LdapGroupSearchScopeObject   = "OBJECT"
	LdapGroupSearchScopeOneLevel = "ONELEVEL"
	LdapGroupSearchScopeSubtree  = "SUBTREE"
)

// CompletedTaskStates returns set of states that mark the task as completed
func CompletedTaskStates() []string {
	return []string{SuccessTaskStatus, FailureTaskStatus, AbortedTaskStatus}
}

// ErrorTaskStates return set of states that mark state as failure
func ErrorTaskStates() []string {
	return []string{FailureTaskStatus, AbortedTaskStatus}
}

// IncompleteTaskStates return set of states for ongoing tasks
func IncompleteTaskStates() []string {
	return []string{CreatedTaskStatus, InitializingTaskStatus, RunningTaskStatus, AbortTaskStatus}
}

// CompletedReleaseReponseStates returns set of states that mark the response as completed
func CompletedReleaseReponseStates() []string {
	return []string{FailureReleaseResponseState, SuccessReleaseResponseState}
}

// ErrorReleaseResponseStates return set of states that mark state as failure
func ErrorReleaseResponseStates() []string {
	return []string{FailureReleaseResponseState}
}

// IncompleteReleaseResponseStates return set of states for ongoing tasks
func IncompleteReleaseResponseStates() []string {
	return []string{RunningReleaseResponseState, WaitingReleaseResponseState}
}

// TableStatesInXClusterConfig returns set of states that are valid for tables in xcluster config
func TableStatesInXClusterConfig() []string {
	return []string{
		RunningXClusterTableState,
		BootstrappingXClusterTableState,
		ValidatedXClusterTableState,
		UpdatingXClusterTableState,
		ErrorXClusterTableState,
		WarningXClusterTableState,
		FailedXClusterTableState,
		UnableToFetchXClusterTableState,
		DroppedFromSourceXClusterTableState,
		DroppedFromTargetXClusterTableState,
	}
}

// YugabyteDB Anywhere versions >= the minimum listed versions for operations
// that need to be restricted

// YBARestrictBackupVersions are certain YugabyteDB Anywhere versions >= min
// version for backups that would not support the operation
func YBARestrictBackupVersions() []string {
	return []string{"2.19.0.0"}
}

// YBARestrictFailedSubtasksVersions are certain YugabyteDB Anywhere versions >= min
// version for of fetching failed subtask lists that would not support the operation
func YBARestrictFailedSubtasksVersions() []string {
	return []string{"2.19.0.0"}
}

var awsInstanceWithEphemeralStorageOnly = []string{"g5.", "g6.", "g6e.", "gr6.",
	"i3.", "i3en.", "i4g.", "i4i.", "im4gn.", "is4gen.", "p5.",
	"p5e.", "trn1.", "trn1n.", "x1.", "x1e."}

// AwsInstanceTypesWithEphemeralStorageOnly returns true if the instance
// type has only ephemeral storage
func AwsInstanceTypesWithEphemeralStorageOnly(instanceType string) bool {
	for _, prefix := range awsInstanceWithEphemeralStorageOnly {
		if strings.HasPrefix(instanceType, prefix) {
			return true
		}
	}

	match := false
	// instance types with a 'd' in the first part of their name
	match, _ = regexp.MatchString("[^.]*d[^.]*\\..*", instanceType)
	return match
}

// ValidExposingServiceStates returns set of valid exposing service states
func ValidExposingServiceStates() []string {
	return []string{ExposedServiceState, UnexposedServiceState, NoneServiceState}
}

// IsCloudBasedProvider returns true if the provider is AWS, Azure, GCP or OCI
func IsCloudBasedProvider(providerType string) bool {
	return providerType == AWSProviderType ||
		providerType == AzureProviderType || providerType == GCPProviderType ||
		providerType == OCIProviderType
}

// ProviderCodes returns the supported provider codes. OCI is listed only
// when the preview feature flag is enabled
func ProviderCodes() []string {
	codes := []string{AWSProviderType, GCPProviderType, AzureProviderType}
	if IsFeatureFlagEnabled(PREVIEW) {
		codes = append(codes, OCIProviderType)
	}
	return append(codes, OnpremProviderType, K8sProviderType)
}

// ProviderCodesString returns the supported provider codes as a comma separated string
func ProviderCodesString() string {
	return strings.Join(ProviderCodes(), ", ")
}

const (
	// Separator variable for strings that are in key value format
	Separator = "::"

	// KeyValueSeparator variable for strings that are in key value format
	KeyValueSeparator = "="
)
