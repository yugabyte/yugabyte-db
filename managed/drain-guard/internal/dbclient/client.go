// Copyright (c) YugabyteDB, Inc.

package dbclient

import (
	"context"
	"time"
)

// Client implements guard.DBClient: servers are listed from the master web servers, and
// the safety check runs with yb-admin.
type Client struct {
	*MasterAPI
	Admin *YBAdmin
}

// AreNodesSafeToTakeDown runs the check with Admin.
func (c *Client) AreNodesSafeToTakeDown(
	ctx context.Context, uuids []string, followerLagBound time.Duration,
) (bool, string, error) {
	return c.Admin.AreNodesSafeToTakeDown(ctx, uuids, int(followerLagBound.Milliseconds()))
}
