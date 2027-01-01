// Copyright (c) YugabyteDB, Inc.

package server

import (
	"context"
	"crypto/tls"
	"errors"
	"net/http"
	"os"
	"os/signal"
	"strings"
	"syscall"
	"time"

	"github.com/spf13/cobra"
	corev1 "k8s.io/api/core/v1"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/rest"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/certs"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/config"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/dbclient"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/guard"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/kubeexec"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/lock"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/lock/db"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/log"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/webhook"
)

const (
	KubeClientTimeoutSecs     = 10
	HttpReadHeaderTimeoutSecs = 10
)

var (
	startCmd = &cobra.Command{
		Use:   "start",
		Short: "Start the drain-guard admission webhook server.",
		Args:  cobra.NoArgs,
		RunE:  startServerHandler,
	}
	serverFlags *config.Flags
)

// SetupCommand adds the start command and its flags to parentCmd. Call it once,
// before parentCmd executes.
func SetupCommand(parentCmd *cobra.Command) {
	// Bind the flags.
	serverFlags = config.BindFlags(startCmd.Flags(), os.Getenv)
	// Add to the parent.
	parentCmd.AddCommand(startCmd)
}

func startServerHandler(cmd *cobra.Command, args []string) error {
	cfg, err := serverFlags.Config()
	if err != nil {
		return err
	}
	log.UpdateLogger("universe", cfg.UniverseID, "server", cfg.Server)
	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer stop()

	var (
		kube    kubernetes.Interface
		restCfg *rest.Config
		pods    podSource
		podHost func(*corev1.Pod) string
	)
	if pods, podHost = testPods(cfg); pods == nil {
		if kube, restCfg, err = kubeClient(); err != nil {
			return err
		}
		pods = webhook.KubePods{Client: kube}
	}

	// Lock store.
	var lockDB db.DB
	if cfg.DB.AuthMethod == config.DBAuthLocal {
		// Use kubectl exec to run SQL.
		lockDB, err = db.NewExec(cfg.DB, &kubeexec.Runner{
			Client:    kube,
			Config:    restCfg,
			Namespace: cfg.DB.ExecNamespace,
			Container: "yb-tserver",
			PodFilter: func(name string) bool {
				return cfg.GuardedPodNameRegex.MatchString(name) &&
					strings.Contains(name, "yb-tserver")
			},
		})
	} else {
		// Use PG client to run SQL.
		lockDB, err = db.NewPgx(ctx, cfg.DB)
	}
	if err != nil {
		return err
	}
	// Create the lock store on the unberlying DB provider.
	store := lock.NewStore(lockDB, cfg.LockTTL, cfg.EvictionSettleTimeout)
	defer store.Close()
	// Instantiate cert reloader.
	reloader, err := certs.NewReloader(cfg.TLSCertFile, cfg.TLSKeyFile)
	if err != nil {
		return err
	}

	masters, err := dbclient.NewMasterAPI(cfg.MasterHTTPAddresses)
	if err != nil {
		return err
	}
	checker := &guard.DBClusterChecker{
		DB: &dbclient.Client{
			MasterAPI: masters,
			Admin: &dbclient.YBAdmin{
				Path:            cfg.YBAdminPath,
				MasterAddresses: cfg.MasterRPCAddresses,
				CertsDir:        cfg.YBAdminCertsDir,
			},
		},
		FollowerLagBound:    cfg.FollowerLagBound,
		TServerMinAvailable: cfg.TServerMinAvailable,
		MasterMinAvailable:  cfg.MasterMinAvailable,
		UptimeReportLag:     cfg.UptimeReportLag,
		HeartbeatTimeout:    cfg.HeartbeatTimeout,
		Pods:                pods,
		GuardedPodNameRegex: cfg.GuardedPodNameRegex,
	}
	// Evaluator for the invocation.
	g := guard.New(guard.Options{
		UniverseID:     cfg.UniverseID,
		Cluster:        cfg.Cluster,
		ValidationWait: cfg.ValidationWait,
		CheckTimeout:   cfg.CheckTimeout,
	}, store, checker)

	webhookHandler := webhook.NewHandler(webhook.ServerOpts{
		GuardedPodNameRegex: cfg.GuardedPodNameRegex,
		PodAddressTemplate:  cfg.PodAddressTemplate,
		ClusterDomain:       cfg.ClusterDomain,
		PodHost:             podHost,
		RequestDeadline:     cfg.RequestDeadline,
	}, g, pods)

	mux := http.NewServeMux()
	mux.Handle("/validate", webhookHandler)
	// Readiness does not depend on the database: an unready webhook makes the API server
	// fail the call with a non-retryable error, while a reachable one denies with 429.
	ok := func(w http.ResponseWriter, _ *http.Request) { _, _ = w.Write([]byte("ok")) }
	mux.HandleFunc("/healthz", ok)
	mux.HandleFunc("/readyz", ok)

	srv := &http.Server{
		Addr:              cfg.ListenAddr,
		Handler:           mux,
		ReadHeaderTimeout: HttpReadHeaderTimeoutSecs * time.Second,
		WriteTimeout:      cfg.RequestDeadline + 5*time.Second,
		TLSConfig: &tls.Config{
			MinVersion:     tls.VersionTLS12,
			GetCertificate: reloader.GetCertificate,
		},
	}

	errCh := make(chan error, 1)
	go func() {
		log.Logger().Info("Serving", "addr", cfg.ListenAddr)
		errCh <- srv.ListenAndServeTLS("", "")
	}()

	select {
	case err := <-errCh:
		if !errors.Is(err, http.ErrServerClosed) {
			return err
		}
	case <-ctx.Done():
		log.Logger().Info("Shutting down")
	}

	// Both budgets start now. A running check ends within CheckTimeout of its start and then
	// has up to guard.RecordTimeout to record its result, so waiting that long from here
	// covers every check that has started. A check cut off leaves its row "validating", which
	// blocks other evictions until --lock-ttl.
	shutdownCtx, cancel := context.WithTimeout(context.Background(), cfg.RequestDeadline)
	defer cancel()
	waitCtx, cancelWait := context.WithTimeout(context.Background(),
		cfg.CheckTimeout+guard.RecordTimeout)
	defer cancelWait()
	if err := srv.Shutdown(shutdownCtx); err != nil {
		log.Logger().Warn("Server shutdown", "error", err)
	}
	// Give running checks a chance to record their results; otherwise the rows expire.
	g.Wait(waitCtx)
	return nil
}

// podSource reads and lists the universe's pods.
type podSource interface {
	webhook.PodResolver
	guard.PodLister
}

func kubeClient() (kubernetes.Interface, *rest.Config, error) {
	restCfg, err := rest.InClusterConfig()
	if err != nil {
		return nil, nil, err
	}
	restCfg.Timeout = KubeClientTimeoutSecs * time.Second
	client, err := kubernetes.NewForConfig(restCfg)
	return client, restCfg, err
}
