// Copyright (c) YugabyteDB, Inc.

package db

import (
	"context"
	"errors"
	"fmt"
	"path"
	"regexp"
	"strconv"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
)

// CmdRunner runs a command in a tserver pod with stdin, returning its stdout and stderr. A
// non-zero exit of the command is an error that ExitCode reports.
type CmdRunner interface {
	Run(ctx context.Context, cmd []string, stdin []byte) (stdout, stderr []byte, err error)
}

// ExitCoder is implemented by CmdRunner errors for a command that ran and exited non-zero.
type ExitCoder interface {
	ExitStatus() int
}

// ysqlshPath is ysqlsh in the yugabyte image.
const ysqlshPath = "/home/yugabyte/bin/ysqlsh"

// Field and record separators for ysqlsh output. Values such as reason can hold newlines.
const (
	fieldSep  = "\x1f"
	recordSep = "\x1e"
)

// ysqlshScript reads the password from the first line of stdin, so it is not in the exec
// request, which the API server audit log records. The rest of stdin is the SQL. $0 is the
// socket file, a glob since the socket directory is named after the pod's own address.
const ysqlshScript = `IFS= read -r PGPASSWORD
export PGPASSWORD PGTZ=UTC PGDATESTYLE=ISO
for sock in $0; do [ -S "$sock" ] && break; done
if [ ! -S "$sock" ]; then echo "no YSQL socket matches $0" >&2; exit 3; fi
ysqlsh=$1; port=$2; shift 2
exec "$ysqlsh" -h "${sock%/*}" -p "$port" "$@"`

// execDB runs each statement with ysqlsh on the tserver's Unix socket.
type execDB struct {
	runner   CmdRunner
	socket   string
	name     string
	user     string
	password string
}

func (d *execDB) QueryRow(ctx context.Context, sql string, args []any, dest ...any) error {
	// -q drops the command tag, so stdout holds only the returned rows.
	out, err := d.runSQL(ctx, sql, args, "-q")
	if err != nil {
		return err
	}
	records := strings.Split(strings.TrimSuffix(string(out), "\n"), recordSep)
	if len(records) == 0 || records[0] == "" {
		return pgx.ErrNoRows
	}
	fields := strings.Split(records[0], fieldSep)
	if len(fields) != len(dest) {
		return fmt.Errorf("ysqlsh returned %d columns, want %d", len(fields), len(dest))
	}
	for i, f := range fields {
		if err := scanText(f, dest[i]); err != nil {
			return fmt.Errorf("column %d: %w", i+1, err)
		}
	}
	return nil
}

// commandTagRE matches the tag ysqlsh prints for UPDATE and DELETE.
var commandTagRE = regexp.MustCompile(`(?m)^(?:UPDATE|DELETE) ([0-9]+)$`)

func (d *execDB) Exec(ctx context.Context, sql string, args ...any) (int64, error) {
	out, err := d.runSQL(ctx, sql, args)
	if err != nil {
		return 0, err
	}
	m := commandTagRE.FindSubmatch(out)
	if m == nil {
		return 0, fmt.Errorf("no command tag in ysqlsh output %q", out)
	}
	return strconv.ParseInt(string(m[1]), 10, 64)
}

func (d *execDB) Close() {}

func (d *execDB) runSQL(
	ctx context.Context,
	sql string,
	args []any,
	extra ...string,
) ([]byte, error) {
	stmt, err := bindLiterals(sql, args)
	if err != nil {
		return nil, err
	}
	port := strings.TrimPrefix(path.Base(d.socket), ".s.PGSQL.")
	cmd := []string{"sh", "-c", ysqlshScript, d.socket, ysqlshPath, port,
		"-U", d.user, "-d", d.name, "-X", "-A", "-t",
		"-F", fieldSep, "-R", recordSep,
		"-v", "ON_ERROR_STOP=1", "-v", "VERBOSITY=verbose", "-f", "-"}
	cmd = append(cmd, extra...)
	stdin := d.password + "\n" + stmt + ";\n"
	stdout, stderr, err := d.runner.Run(ctx, cmd, []byte(stdin))
	if err != nil {
		var exit ExitCoder
		if errors.As(err, &exit) {
			if pgErr := parsePgError(stderr); pgErr != nil {
				return nil, pgErr
			}
		}
		return nil, fmt.Errorf("running ysqlsh: %w: %s", err, strings.TrimSpace(string(stderr)))
	}
	return stdout, nil
}

// pgErrorRE matches the first error ysqlsh prints with VERBOSITY=verbose, e.g.
// "ysqlsh:<stdin>:1: ERROR:  40001: Restart read required".
var pgErrorRE = regexp.MustCompile(`(ERROR|FATAL):  ([0-9A-Z]{5}): (.*)`)

func parsePgError(stderr []byte) *pgconn.PgError {
	m := pgErrorRE.FindSubmatch(stderr)
	if m == nil {
		return nil
	}
	return &pgconn.PgError{Severity: string(m[1]), Code: string(m[2]), Message: string(m[3])}
}

var bindRE = regexp.MustCompile(`\$([0-9]+)`)

// bindLiterals replaces $n with args[n-1] as a SQL literal, since ysqlsh takes no bind
// parameters. The lock queries hold no other $.
func bindLiterals(sql string, args []any) (string, error) {
	var err error
	out := bindRE.ReplaceAllStringFunc(sql, func(p string) string {
		n, _ := strconv.Atoi(p[1:])
		if n < 1 || n > len(args) {
			err = fmt.Errorf("no argument for %s", p)
			return p
		}
		lit, e := literal(args[n-1])
		if e != nil {
			err = e
		}
		return lit
	})
	return out, err
}

func literal(v any) (string, error) {
	switch v := v.(type) {
	case string:
		return "'" + strings.ReplaceAll(v, "'", "''") + "'", nil
	case float64:
		return strconv.FormatFloat(v, 'f', -1, 64), nil
	case int:
		return strconv.Itoa(v), nil
	case int64:
		return strconv.FormatInt(v, 10), nil
	case time.Time:
		return "'" + v.UTC().Format("2006-01-02 15:04:05.999999") + "+00'::timestamptz", nil
	}
	return "", fmt.Errorf("unsupported argument type %T", v)
}

// ysqlshTimeLayout is a timestamptz printed with DateStyle ISO and TimeZone UTC.
const ysqlshTimeLayout = "2006-01-02 15:04:05.999999-07"

func scanText(s string, dest any) error {
	var err error
	switch d := dest.(type) {
	case *string:
		*d = s
	case *float64:
		*d, err = strconv.ParseFloat(s, 64)
	case *int64:
		*d, err = strconv.ParseInt(s, 10, 64)
	case *bool:
		*d = s == "t"
	case *time.Time:
		*d, err = time.Parse(ysqlshTimeLayout, s)
	default:
		err = fmt.Errorf("unsupported destination %T", dest)
	}
	return err
}
