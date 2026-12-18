// Copyright (c) YugabyteDB, Inc.

package server

import (
	"context"
	"fmt"
	"node-agent/app/executor"
	"node-agent/app/session"
	"node-agent/util"
	"os"
	"os/signal"
	"syscall"
	"time"
)

const serverStartRetryIntervalSec = 10 //in sec
var (
	ctx        context.Context
	cancelFunc context.CancelFunc
	sigs       chan os.Signal
)

func init() {
	ctx = context.WithValue(context.Background(), util.CorrelationId, util.NewUUID().String())
	ctx, cancelFunc = context.WithCancel(ctx)
}

func Context() context.Context {
	return ctx
}

func CancelFunc() context.CancelFunc {
	return cancelFunc
}

// Entry method for service.
func Start() {
	defer cancelFunc()
	sigs = make(chan os.Signal, 1)
	signal.Notify(sigs, syscall.SIGINT, syscall.SIGTERM)
	// A second server (e.g. a leftover system-level unit) can hold a config loaded before an
	// upgrade and write it back over the new certs (PLAT-24106). Exit and let the unit retry.
	lock, err := util.LockServer()
	if err != nil {
		util.FileLogger().Fatalf(Context(),
			"Another node agent server may be running - %s", err.Error())
	}
	defer lock.Close()
	config := util.CurrentConfig()
	// The config was loaded before the lock was taken.
	if err := config.Reload(); err != nil {
		util.FileLogger().Fatalf(Context(), "Error reloading config - %s", err.Error())
	}
	nodeAgentId := config.String(util.NodeAgentIdKey)
	if nodeAgentId == "" {
		util.FileLogger().Fatalf(Context(), "Node Agent ID must be set")
	}
	dump, _ := config.Dump(Context())
	util.FileLogger().Infof(Context(), "Dumping config %s", dump)
	executor.Init(Context())
	session.Init(Context())
	disableMetricsTLS := config.Bool(util.NodeAgentDisableMetricsTLSKey)
	host := config.String(util.NodeBindIpKey)
	port := config.String(util.NodePortKey)

	// Change the state of node-agent from UPGRADED to LIVE before starting the service.
	ticker := time.NewTicker(serverStartRetryIntervalSec * time.Second)
loop:
	for {
		select {
		case <-ticker.C:
			err := HandleRestart(Context(), config)
			if err == nil {
				ticker.Stop()
				break loop
			}
			util.FileLogger().Errorf(Context(), "Error handling restart - %s", err.Error())
		case <-sigs:
			return
		}
	}
	addr := fmt.Sprintf("%s:%s", host, port)
	serverConfig := &RPCServerConfig{
		Address:           addr,
		EnableTLS:         true,
		EnableMetrics:     true,
		DisableMetricsTLS: disableMetricsTLS,
	}
	server, err := NewRPCServer(Context(), serverConfig)
	if err != nil {
		util.FileLogger().Fatalf(Context(), "Error in starting RPC server - %s", err.Error())
	}
	util.FileLogger().Infof(Context(), "Started RPC service on %s", addr)
	select {
	case <-sigs:
	case <-server.Done():
	case <-Context().Done():
	}
	server.Stop()
}
