// Copyright (c) YugabyteDB, Inc.

package config

import (
	"context"
	"node-agent/model"
	"node-agent/util"
	"node-agent/ynp/yba"
	"strings"
)

// nodeAgentTLSCipherSuitesRuntimeKey is the YBA runtime config with the node agent TLS cipher suites.
const nodeAgentTLSCipherSuitesRuntimeKey = "yb.node_agent.server.tls_cipher_suites"

// ResolverDataProvider is an interface to fetch necessary data for the resolvers to generate the config.
type ResolverDataProvider interface {
	// Load any necessary data into the resolver data provider before resolution.
	Load(ctx context.Context) error
	// Define methods to fetch necessary data for the resolvers.
	GetSessionInfo(ctx context.Context) (*model.SessionInfo, error)
	GetNodeInstance(ctx context.Context) (*model.NodeInstance, error)
	GetProvider(ctx context.Context) (*model.Provider, error)
	GetInstanceType(ctx context.Context) (*model.NodeInstanceType, error)
	GetTmpDirectory(ctx context.Context) (string, error)
	GetNodeAgentPort(ctx context.Context) (string, error)
	GetNodeAgentTLSCipherSuites(ctx context.Context) (string, error)
	GetCertificateName(ctx context.Context) (string, error)
	GetYBAInfo(ctx context.Context) (*model.YBAInfo, error)
}

// DefaultResolverDataProvider is the default implementation of ResolverDataProvider that fetches data from YBA APIs.
type DefaultResolverDataProvider struct {
	args            *Args
	sessionInfo     *model.SessionInfo
	nodeInstance    *model.NodeInstance
	provider        *model.Provider
	instanceType    *model.NodeInstanceType
	tmpDirectory    string
	nodeAgentPort   string
	certificateName string
	tlsCipherSuites []string
	ybaInfo         *model.YBAInfo
}

// NewDefaultResolverDataProvider creates a new instance of DefaultResolverDataProvider with the provided arguments.
func NewDefaultResolverDataProvider(args *Args) *DefaultResolverDataProvider {
	return &DefaultResolverDataProvider{
		args: args,
	}
}

// Load fetches the necessary data from YBA APIs and populates the resolver data provider fields.
func (dp *DefaultResolverDataProvider) Load(ctx context.Context) error {
	var err error
	ybaUrl, err := dp.args.YnpConfigPathValue("yba.url")
	if err != nil {
		return err
	}
	ybaApiKey, err := dp.args.YnpConfigPathValue("yba.api_key")
	if err != nil {
		return err
	}
	skipTlsVerify, err := dp.args.YnpConfigPathValue("yba.skip_tls_verify")
	if err != nil {
		return err
	}
	nodeExternalFqdn, err := dp.args.YnpConfigPathValue("yba.node_external_fqdn")
	if err != nil {
		return err
	}
	util.ConsoleLogger().Infof(ctx, "Fetching data from YBA")
	dp.sessionInfo, err = yba.GetSessionInfo(ctx,
		ybaUrl.(string),
		ybaApiKey.(string),
		skipTlsVerify.(bool),
	)
	if err != nil {
		util.ConsoleLogger().Errorf(ctx, "Could not fetch session info - %s", err.Error())
		return err
	}
	// Manual provisioning runs before any universe exists, so there is no universe fipsEnabled to
	// read. YBA's own FIPS status is the right stand-in: UniverseCRUDHandler marks every universe
	// created on a FIPS enabled YBA as FIPS enabled, so a node being provisioned for that YBA has
	// to be provisioned for FIPS.
	dp.ybaInfo, err = yba.GetYBAInfo(ctx,
		ybaUrl.(string),
		ybaApiKey.(string),
		skipTlsVerify.(bool),
	)
	if err != nil {
		util.ConsoleLogger().Errorf(ctx, "Could not fetch YBA info - %s", err.Error())
		return err
	}
	dp.nodeInstance, err = yba.GetNodeInstanceByIp(ctx,
		ybaUrl.(string),
		ybaApiKey.(string),
		skipTlsVerify.(bool),
		dp.sessionInfo.CustomerId,
		nodeExternalFqdn.(string),
	)
	if err != nil {
		util.ConsoleLogger().
			Errorf(ctx, "Could not fetch node instance by IP/ FQDN %s - %s", nodeExternalFqdn.(string), err.Error())
		return err
	}
	dp.provider, err = yba.GetProviderByZone(ctx,
		ybaUrl.(string),
		ybaApiKey.(string),
		skipTlsVerify.(bool),
		dp.sessionInfo.CustomerId,
		dp.nodeInstance.ZoneUuid,
	)
	if err != nil {
		util.ConsoleLogger().
			Errorf(ctx, "Could not fetch provider by zone %s - %s", dp.nodeInstance.ZoneUuid, err.Error())
		return err
	}
	dp.instanceType, err = yba.GetInstanceType(ctx,
		ybaUrl.(string),
		ybaApiKey.(string),
		skipTlsVerify.(bool),
		dp.sessionInfo.CustomerId,
		dp.provider.Uuid,
		dp.nodeInstance.Details.InstanceType,
	)
	if err != nil {
		util.ConsoleLogger().
			Errorf(ctx, "Could not fetch instance type %s - %s", dp.nodeInstance.Details.InstanceType, err.Error())
		return err
	}
	dp.tmpDirectory, err = yba.GetRuntimeConfig(ctx,
		ybaUrl.(string),
		ybaApiKey.(string),
		skipTlsVerify.(bool),
		dp.sessionInfo.CustomerId,
		dp.provider.Uuid,
		"yb.filepaths.remoteTmpDirectory",
	)
	if err != nil {
		util.ConsoleLogger().
			Errorf(ctx, "Could not fetch runtime config for tmp directory - %s", err.Error())
		return err
	}
	dp.nodeAgentPort, err = yba.GetRuntimeConfig(ctx,
		ybaUrl.(string),
		ybaApiKey.(string),
		skipTlsVerify.(bool),
		dp.sessionInfo.CustomerId,
		util.GlobalRuntimeConfigScopeUuid,
		"yb.node_agent.server.port",
	)
	if err != nil {
		util.ConsoleLogger().
			Errorf(ctx, "Could not fetch runtime config for node agent port - %s", err.Error())
		return err
	}
	cipherSuites, err := fetchNodeAgentTLSCipherSuites(ctx,
		ybaUrl.(string),
		ybaApiKey.(string),
		skipTlsVerify.(bool),
		dp.sessionInfo.CustomerId,
	)
	if err != nil {
		util.ConsoleLogger().
			Errorf(ctx, "Could not fetch runtime config for TLS cipher suites - %s", err.Error())
		return err
	}
	dp.tlsCipherSuites = cipherSuites
	// Node agent may not exist yet for greenfield installs.
	nodeAgent, err := yba.GetNodeAgentByIp(ctx,
		ybaUrl.(string),
		ybaApiKey.(string),
		skipTlsVerify.(bool),
		dp.sessionInfo.CustomerId,
		nodeExternalFqdn.(string),
	)
	if err == util.ErrNotExist {
		util.ConsoleLogger().
			Infof(ctx, "Node agent not found for IP/FQDN %s", nodeExternalFqdn.(string))
	} else if err != nil {
		util.ConsoleLogger().
			Errorf(ctx, "Could not fetch node agent by IP/FQDN %s - %s", nodeExternalFqdn.(string), err.Error())
		return err
	} else if nodeAgent != nil && nodeAgent.CertificateUuid != "" {
		dp.certificateName, err = yba.GetCertificateLabelByUuid(ctx,
			ybaUrl.(string),
			ybaApiKey.(string),
			skipTlsVerify.(bool),
			dp.sessionInfo.CustomerId,
			nodeAgent.CertificateUuid,
		)
		if err != nil {
			util.ConsoleLogger().
				Errorf(ctx, "Could not resolve certificate name for %s - %s",
					nodeAgent.CertificateUuid, err.Error())
			return err
		}
	}
	return nil
}

func (dp *DefaultResolverDataProvider) GetSessionInfo(
	ctx context.Context,
) (*model.SessionInfo, error) {
	return dp.sessionInfo, nil
}

func (dp *DefaultResolverDataProvider) GetNodeInstance(
	ctx context.Context) (*model.NodeInstance, error) {
	return dp.nodeInstance, nil
}

func (dp *DefaultResolverDataProvider) GetProvider(
	ctx context.Context) (*model.Provider, error) {
	return dp.provider, nil
}

func (dp *DefaultResolverDataProvider) GetInstanceType(
	ctx context.Context) (*model.NodeInstanceType, error) {
	return dp.instanceType, nil
}

func (dp *DefaultResolverDataProvider) GetTmpDirectory(
	ctx context.Context) (string, error) {
	return dp.tmpDirectory, nil
}

func (dp *DefaultResolverDataProvider) GetNodeAgentPort(ctx context.Context) (string, error) {
	return dp.nodeAgentPort, nil
}

func (dp *DefaultResolverDataProvider) GetNodeAgentTLSCipherSuites(
	ctx context.Context) (string, error) {
	return strings.Join(dp.tlsCipherSuites, ","), nil
}

// fetchNodeAgentTLSCipherSuites returns yb.node_agent.server.tls_cipher_suites from YBA as the
// node agent installer's comma-separated --tls_cipher_suites value. It validates and returns the
// list of the parsed cipher names.
func fetchNodeAgentTLSCipherSuites(
	ctx context.Context,
	ybaUrl, apiKey string,
	skipTlsVerify bool,
	customerUuid string,
) ([]string, error) {
	raw, err := yba.GetRuntimeConfig(ctx, ybaUrl, apiKey, skipTlsVerify,
		customerUuid, util.GlobalRuntimeConfigScopeUuid, nodeAgentTLSCipherSuitesRuntimeKey)
	if err != nil {
		util.ConsoleLogger().Warnf(ctx,
			"Could not fetch runtime config %s - %s",
			nodeAgentTLSCipherSuitesRuntimeKey, err.Error())
		return nil, err
	}
	cipherNames := util.ParseHOCONStringList(raw)
	_, parseNames, err := util.ParseTLSCipherSuites(cipherNames)
	if err != nil {
		util.ConsoleLogger().Warnf(ctx,
			"Invalid runtime config %s %q - %s",
			nodeAgentTLSCipherSuitesRuntimeKey, raw, err.Error())
		return nil, err
	}
	return parseNames, nil
}

func (dp *DefaultResolverDataProvider) GetYBAInfo(
	ctx context.Context) (*model.YBAInfo, error) {
	return dp.ybaInfo, nil
}

func (dp *DefaultResolverDataProvider) GetCertificateName(ctx context.Context) (string, error) {
	return dp.certificateName, nil
}
