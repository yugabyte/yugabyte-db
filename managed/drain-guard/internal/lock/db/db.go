// Copyright (c) YugabyteDB, Inc.

// Package db runs the lock queries against YSQL, over a pgx pool or with ysqlsh in a
// tserver pod.
package db

import (
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"os"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/certs"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/config"
)

const (
	ConnectTimeoutSecs = 5
	MaxConnections     = 4
)

// DB runs the lock queries. QueryRow returns pgx.ErrNoRows for an empty result; Exec
// returns the number of rows affected. SQL errors are *pgconn.PgError.
type DB interface {
	QueryRow(ctx context.Context, sql string, args []any, dest ...any) error
	Exec(ctx context.Context, sql string, args ...any) (int64, error)
	Close()
}

// NewPgx connects to the lock database over the network.
func NewPgx(ctx context.Context, cfg config.DBConfig) (DB, error) {
	poolCfg, err := pgxpool.ParseConfig(connString(cfg))
	if err != nil {
		return nil, fmt.Errorf("parsing database config: %w", err)
	}
	if cfg.AuthMethod == config.DBAuthCert {
		r, err := certs.NewReloader(cfg.SSLCert, cfg.SSLKey)
		if err != nil {
			return nil, fmt.Errorf("loading the database client certificate: %w", err)
		}
		if err := useClientCert(poolCfg.ConnConfig, r.GetClientCertificate); err != nil {
			return nil, err
		}
	} else {
		password, err := readPassword(cfg)
		if err != nil {
			return nil, err
		}
		poolCfg.ConnConfig.Password = password
	}
	poolCfg.ConnConfig.ConnectTimeout = ConnectTimeoutSecs * time.Second
	poolCfg.MaxConns = MaxConnections
	pool, err := pgxpool.NewWithConfig(ctx, poolCfg)
	if err != nil {
		return nil, fmt.Errorf("connecting to the lock database: %w", err)
	}
	return pgxDB{pool}, nil
}

// NewExec runs the lock queries with ysqlsh in a tserver pod, through runner, on the Unix
// socket cfg.LocalSocket (config.DBAuthLocal). It needs no network path to YSQL.
func NewExec(cfg config.DBConfig, runner CmdRunner) (DB, error) {
	password, err := readPassword(cfg)
	if err != nil {
		return nil, err
	}
	return &execDB{
		runner:   runner,
		socket:   cfg.LocalSocket,
		name:     cfg.Name,
		user:     cfg.User,
		password: password,
	}, nil
}

func readPassword(cfg config.DBConfig) (string, error) {
	password, err := os.ReadFile(cfg.PasswordFile)
	if err != nil {
		return "", fmt.Errorf("reading database password: %w", err)
	}
	return strings.TrimSpace(string(password)), nil
}

// useClientCert makes every connection present the certificate from get. It is set on each
// host's TLS config rather than passed as sslcert/sslkey, which pgx reads only once, so a
// rotated certificate is used by the next new connection.
func useClientCert(
	cc *pgx.ConnConfig,
	get func(*tls.CertificateRequestInfo) (*tls.Certificate, error),
) error {
	if cc.TLSConfig == nil {
		return errors.New("client certificate authentication needs TLS to the database")
	}
	cc.TLSConfig.GetClientCertificate = get
	// pgx keeps one fallback per additional host, each with its own TLS config.
	for _, fb := range cc.Fallbacks {
		if fb.TLSConfig != nil {
			fb.TLSConfig.GetClientCertificate = get
		}
	}
	return nil
}

// connString builds a libpq keyword/value string. Multiple hosts are tried in order.
func connString(cfg config.DBConfig) string {
	var hosts, ports []string
	for _, hp := range cfg.Hosts {
		host, port := hp, "5433"
		if i := strings.LastIndex(hp, ":"); i > 0 && !strings.HasSuffix(hp, "]") {
			host, port = hp[:i], hp[i+1:]
		}
		hosts = append(hosts, strings.Trim(host, "[]"))
		ports = append(ports, port)
	}
	kv := []string{
		"host=" + quote(strings.Join(hosts, ",")),
		"port=" + quote(strings.Join(ports, ",")),
		"dbname=" + quote(cfg.Name),
		"user=" + quote(cfg.User),
		"sslmode=" + quote(cfg.SSLMode),
		"application_name=drain-guard",
	}
	if cfg.SSLRootCert != "" && cfg.SSLMode != "disable" {
		kv = append(kv, "sslrootcert="+quote(cfg.SSLRootCert))
	}
	return strings.Join(kv, " ")
}

func quote(v string) string {
	v = strings.ReplaceAll(v, `\`, `\\`)
	v = strings.ReplaceAll(v, `'`, `\'`)
	return "'" + v + "'"
}
