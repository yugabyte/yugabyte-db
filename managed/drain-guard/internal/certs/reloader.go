// Copyright (c) YugabyteDB, Inc.

// Package certs serves the webhook certificate from files that YBA rewrites when the
// universe's certificates rotate, without restarting the webhook.
package certs

import (
	"crypto/tls"
	"fmt"
	"os"
	"sync"
	"time"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/log"
)

const checkInterval = 30 * time.Second

// Reloader loads a key pair and reloads it when either file changes.
type Reloader struct {
	certFile, keyFile string

	mu        sync.Mutex
	cert      *tls.Certificate
	certMod   time.Time
	keyMod    time.Time
	lastCheck time.Time
}

// NewReloader loads the key pair once, failing if it cannot be read.
func NewReloader(certFile, keyFile string) (*Reloader, error) {
	r := &Reloader{certFile: certFile, keyFile: keyFile}
	if err := r.reload(); err != nil {
		return nil, err
	}
	return r, nil
}

// GetCertificate implements tls.Config.GetCertificate. If a reload fails, the previous
// certificate keeps being served.
func (r *Reloader) GetCertificate(*tls.ClientHelloInfo) (*tls.Certificate, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if time.Since(r.lastCheck) >= checkInterval {
		r.lastCheck = time.Now()
		changed, err := r.changed()
		if err != nil {
			log.Logger().Warn("Checking the webhook key pair files; serving the previous one",
				"cert", r.certFile, "key", r.keyFile, "error", err)
		} else if changed {
			if err := r.reloadLocked(); err != nil {
				log.Logger().Error("Reloading the webhook key pair; serving the previous one",
					"cert", r.certFile, "key", r.keyFile, "error", err)
			} else {
				log.Logger().Info("Reloaded the webhook key pair", "cert", r.certFile)
			}
		}
	}
	return r.cert, nil
}

func (r *Reloader) reload() error {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.lastCheck = time.Now()
	return r.reloadLocked()
}

func (r *Reloader) reloadLocked() error {
	certMod, keyMod, err := r.modTimes()
	if err != nil {
		return err
	}
	cert, err := tls.LoadX509KeyPair(r.certFile, r.keyFile)
	if err != nil {
		return fmt.Errorf("loading webhook key pair: %w", err)
	}
	r.cert, r.certMod, r.keyMod = &cert, certMod, keyMod
	return nil
}

func (r *Reloader) changed() (bool, error) {
	certMod, keyMod, err := r.modTimes()
	if err != nil {
		return false, err
	}
	return !certMod.Equal(r.certMod) || !keyMod.Equal(r.keyMod), nil
}

func (r *Reloader) modTimes() (time.Time, time.Time, error) {
	ci, err := os.Stat(r.certFile)
	if err != nil {
		return time.Time{}, time.Time{}, err
	}
	ki, err := os.Stat(r.keyFile)
	if err != nil {
		return time.Time{}, time.Time{}, err
	}
	return ci.ModTime(), ki.ModTime(), nil
}
