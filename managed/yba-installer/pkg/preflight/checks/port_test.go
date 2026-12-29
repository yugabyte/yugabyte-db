/*
 * Copyright (c) YugabyteDB, Inc.
 */

package checks

import (
	"net"
	"testing"
)

func TestNewServicePortsFailsOnABusyPort(t *testing.T) {
	listener, err := net.Listen("tcp", ":0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer listener.Close()
	busy := listener.Addr().(*net.TCPAddr).Port

	SetNewServicePorts([]int{busy})
	defer SetNewServicePorts(nil)
	res := NewServicePorts.Execute()

	if res.Status != StatusCritical || res.Error == nil {
		t.Fatalf("expected a critical result for busy port %d, got %v (%v)", busy, res.Status, res.Error)
	}
}

func TestNewServicePortsPassesWithoutNewServices(t *testing.T) {
	SetNewServicePorts(nil)
	if res := NewServicePorts.Execute(); res.Status != StatusPassed {
		t.Fatalf("expected a pass with no new services, got %v (%v)", res.Status, res.Error)
	}
}
