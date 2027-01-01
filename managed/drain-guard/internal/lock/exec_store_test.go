// Copyright (c) YugabyteDB, Inc.

package lock

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/config"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/lock/db"
)

// fakeRunner returns fixed output and records the last command.
type fakeRunner struct {
	stdout, stderr string
	err            error
	cmd            []string
	stdin          string
}

func (r *fakeRunner) Run(_ context.Context, cmd []string, stdin []byte) ([]byte, []byte, error) {
	r.cmd, r.stdin = cmd, string(stdin)
	return []byte(r.stdout), []byte(r.stderr), r.err
}

type exitErr int

func (e exitErr) Error() string   { return "command terminated with non-zero exit code" }
func (e exitErr) ExitStatus() int { return int(e) }

// newExecStore returns a Store over ysqlsh run by r, with password "secret".
func newExecStore(t *testing.T, r db.CmdRunner) *Store {
	t.Helper()
	pw := filepath.Join(t.TempDir(), "password")
	if err := os.WriteFile(pw, []byte("secret\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	d, err := db.NewExec(config.DBConfig{LocalSocket: "/tmp/.yb.*:5433/.s.PGSQL.5433",
		Name: "yb_drain_guard", User: "drain_guard", PasswordFile: pw}, r)
	if err != nil {
		t.Fatal(err)
	}
	return NewStore(d, 40*time.Second, 0)
}

func TestExecTryLock(t *testing.T) {
	r := &fakeRunner{stdout: "2026-11-10 23:07:04.255077+00\n"}
	tok, ok, err := newExecStore(t, r).TryLock(context.Background(), Request{
		UniverseID: "u1", Cluster: "aws-london", Pod: "yb/o'brien-0", PodUID: "uid-1", OwnerType: "tserver",
	})
	if err != nil || !ok {
		t.Fatalf("ok=%v err=%v", ok, err)
	}
	if want := time.Date(2026, 11, 10, 23, 7, 4, 255077000, time.UTC); !tok.CreatedAt.Equal(want) {
		t.Errorf("CreatedAt = %v", tok.CreatedAt)
	}
	if !strings.HasPrefix(r.stdin, "secret\n") {
		t.Errorf("password is not the first stdin line: %q", r.stdin)
	}
	for _, want := range []string{"'u1', 'aws-london', 'yb/o''brien-0', 'uid-1', 'tserver'", "secs => 40)"} {
		if !strings.Contains(r.stdin, want) {
			t.Errorf("SQL lacks %q:\n%s", want, r.stdin)
		}
	}
	if strings.Contains(strings.Join(r.cmd, " "), "secret") {
		t.Errorf("password in the command: %v", r.cmd)
	}

	r.stdout = ""
	if _, ok, err := newExecStore(t, r).TryLock(context.Background(), Request{UniverseID: "u1"}); ok ||
		err != nil {
		t.Errorf("held lock: ok=%v err=%v", ok, err)
	}
}

func TestExecGet(t *testing.T) {
	fields := []string{"aws-london", "yb/yb-tserver-0", "uid-1", "tserver", "validation_failed",
		"Eviction unsafe:\ntablet abc", "", "", "1794852938830157", "0", "2026-11-10 23:07:04+00", "2026-11-10 23:07:44+00", "t"}
	r := &fakeRunner{stdout: strings.Join(fields, "\x1f") + "\n"}
	e, err := newExecStore(t, r).Get(context.Background(), "u1")
	if err != nil {
		t.Fatal(err)
	}
	if e.Pod != "yb/yb-tserver-0" || e.Phase != PhaseValidationFailed ||
		e.Reason != "Eviction unsafe:\ntablet abc" ||
		e.ServerSeqno != 1794852938830157 ||
		!e.Live ||
		e.ExpiresAt.Sub(e.CreatedAt) != 40*time.Second {
		t.Errorf("entry = %+v", e)
	}

	r.stdout = ""
	if e, err := newExecStore(t, r).Get(context.Background(), "u1"); e != nil || err != nil {
		t.Errorf("no row: entry=%v err=%v", e, err)
	}
}

func TestExecRelease(t *testing.T) {
	r := &fakeRunner{stdout: "UPDATE 1\n"}
	tok := Token{
		UniverseID: "u1",
		OwnerUID:   "uid-1",
		CreatedAt:  time.Date(2026, 11, 10, 23, 7, 4, 255077000, time.UTC),
	}
	ok, err := newExecStore(t, r).Release(context.Background(), tok)
	if err != nil || !ok {
		t.Fatalf("ok=%v err=%v", ok, err)
	}
	if !strings.Contains(r.stdin, "created_at = '2026-11-10 23:07:04.255077+00'::timestamptz") {
		t.Errorf("token time not bound exactly:\n%s", r.stdin)
	}
	r.stdout = "UPDATE 0\n"
	if ok, err := newExecStore(t, r).Release(context.Background(), tok); ok || err != nil {
		t.Errorf("taken over: ok=%v err=%v", ok, err)
	}
}

// A master's instance_seqno, a microsecond timestamp, is above the int4 range. The SQL must
// type it as bigint, or YSQL infers int4 from nullif's 0 and pgx refuses to bind it.
func TestExecUpdateMasterPass(t *testing.T) {
	r := &fakeRunner{stdout: "UPDATE 1\n"}
	tok := Token{
		UniverseID: "u1",
		OwnerUID:   "uid-1",
		CreatedAt:  time.Date(2026, 11, 10, 23, 7, 4, 255077000, time.UTC),
	}
	ok, err := newExecStore(t, r).Update(context.Background(), tok, Result{
		Phase:       PhaseValidationPassed,
		Reason:      "Eviction safe",
		ServerUUID:  "ab8a36a8e1634195acf0d102d295f252",
		ServerHost:  "yb-master-0.yb-masters.yb.svc.cluster.local",
		ServerSeqno: 1794852938830157,
	})
	if err != nil || !ok {
		t.Fatalf("ok=%v err=%v", ok, err)
	}
	for _, want := range []string{
		"server_seqno = nullif(1794852938830157::bigint, 0)",
		"phase = 'validation_passed'",
		"server_uuid = 'ab8a36a8e1634195acf0d102d295f252'",
		"created_at = '2026-11-10 23:07:04.255077+00'::timestamptz AND phase = 'validating'",
	} {
		if !strings.Contains(r.stdin, want) {
			t.Errorf("SQL lacks %q:\n%s", want, r.stdin)
		}
	}
	if !strings.Contains(updateSQL, "nullif($9::bigint, 0)") {
		t.Errorf("updateSQL does not type the seqno as bigint:\n%s", updateSQL)
	}

	r.stdout = "UPDATE 0\n"
	if ok, err := newExecStore(t, r).Update(context.Background(), tok, Result{
		Phase: PhaseValidationFailed,
	}); ok || err != nil {
		t.Errorf("taken over: ok=%v err=%v", ok, err)
	}
}

func TestExecErrors(t *testing.T) {
	r := &fakeRunner{
		err:    exitErr(3),
		stderr: "ysqlsh:<stdin>:1: ERROR:  40001: Restart read required\n",
	}
	if _, err := newExecStore(t, r).Get(context.Background(), "u1"); !isRetryable(err) {
		t.Errorf("serialization failure not retryable: %v", err)
	}
	r = &fakeRunner{err: errors.New("no ready yb-tserver pod in yb")}
	if _, err := newExecStore(t, r).Get(context.Background(), "u1"); err == nil ||
		isRetryable(err) {
		t.Errorf("exec failure: %v", err)
	}
}
