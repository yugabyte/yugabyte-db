// Copyright (c) YugabyteDB, Inc.

package db

import (
	"context"

	"github.com/jackc/pgx/v5/pgxpool"
)

// pgxDB runs the lock queries over a pgx connection pool.
// It implements DB.
type pgxDB struct {
	pool *pgxpool.Pool
}

func (d pgxDB) QueryRow(ctx context.Context, sql string, args []any, dest ...any) error {
	return d.pool.QueryRow(ctx, sql, args...).Scan(dest...)
}

func (d pgxDB) Exec(ctx context.Context, sql string, args ...any) (int64, error) {
	tag, err := d.pool.Exec(ctx, sql, args...)
	return tag.RowsAffected(), err
}

func (d pgxDB) Close() {
	d.pool.Close()
}
