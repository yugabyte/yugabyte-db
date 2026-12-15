# Pull mode for the logical replication apply worker

## Why

A subscription's apply worker holds one walsender on the publisher for its
whole life. On YugabyteDB that walsender is a full backend that cannot be
pooled, and while idle it polls the CDC service every
`yb_walsender_poll_sleep_duration_empty_ms` (10 ms). With thousands of
subscribers that each see few changes, the publisher pays for thousands of
processes and their polling while almost nothing is replicated.

In pull mode (`yb_subscription_pull_mode`, subscriber side) the apply worker
holds an ordinary SQL connection instead and polls its slot with the standard
`pg_logical_slot_peek_binary_changes`; it confirms with
`pg_logical_slot_get_binary_changes`. Nothing is added to the publisher's SQL
API, so the subscriber uses only what a PostgreSQL client could.

Not changed: each subscriber still has its own slot, which on YugabyteDB is a
CDC stream with state on every tablet, decodes the same changes separately,
and holds back retention while it is offline. Sharing one slot across
subscribers is a separate design.

## How it is wired

Everything is a second transport behind the walreceiver interface, in
`libpqwalreceiver.c` (`yb_pull_*`). `LogicalRepApplyLoop`, batching, error
handling, `disable_on_error` and `SKIP` see the messages a walsender would
send: each row of a poll as a `w` message, the safe time as a `k` keepalive,
and a standby status update becomes a confirmation.

- Connect: no `replication` parameter. The session sets
  `yb_disable_catalog_version_check` (the publisher refuses the SQL functions
  otherwise) and a `statement_timeout` of `wal_receiver_timeout`.
- Start: prepares the poll and the confirmation once, then enters libpq
  pipeline mode.
- Receive never blocks. A poll is sent as soon as the previous one arrives
  when that one had anything new, otherwise after
  `yb_subscription_pull_interval_ms`. At most
  `yb_subscription_pull_max_changes` changes per poll; transactions are whole.
- Confirm: `get_binary_changes(slot, upto_lsn => flush)`, queued behind
  whatever is in flight, one at a time.

Only the apply worker pulls. Table sync workers stream from their temporary
slots as before; they are short-lived. Pull mode needs a YugabyteDB publisher
with `ysql_yb_enable_replication_slot_query_api`.

### Why peek, and confirming with get

`get` confirms what it returns when the call ends, before the subscriber has
committed it, so a crash would lose that poll. `peek` leaves the slot alone.
`pg_replication_slot_advance` has no YugabyteDB path, and a YugabyteDB slot
acknowledges only transactions its own decoding session has read
(`CalculateRestartLSN` walks the session's unacked list), so a confirmation is
a `get` that decodes up to the confirmed position again.

Acknowledgement comes only from the subscriber, as with PostgreSQL. A
transaction that produces no output, such as DDL, is covered by the next
confirmation of a later row; until then the slot holds retention for it. The
virtual WAL keeps shipping meanwhile: an unacknowledged DDL only stops it from
advancing the tablets' explicit checkpoint (`ShouldPopulateExplicitCheckpoint`).

### Pipelining

A peek starts at the slot's confirmed position, so the poll sent while the
previous one is being applied returns that one's rows again. The transport
drops every row at or below the last LSN it has taken: the virtual WAL assigns
LSNs in the order it ships transactions, and numbers them the same way from the
same restart point, so a repeated row has the same LSN. A poll's row limit is
raised by the rows taken but not yet confirmed, or it could hold nothing new.
The cost is publisher work: during a backlog a transaction is decoded by its
poll, by the next one, and by its confirmation.

A poll is almost always in flight, and the publisher session runs it to the end
after the apply worker exits, holding the slot's lock (the SQL functions take
it without waiting). A worker started meanwhile, as after a failed batch, gets
"could not acquire replication slot" (55006). That is retried, the poll after
the interval and a confirmation after the next poll, not raised: an error in
the apply loop counts as an apply error, and `disable_on_error` would disable
the subscription over it.

### Safe time

A walsender's keepalive carries the virtual WAL safe time, which moves
`yb_last_commit_ht` while nothing is replicated; SYNCDONE to READY and the
harness's `wait_for_catchup` depend on it. The poll reads the publisher's
hybrid time (`yb_get_current_hybrid_time_lsn`) in the same statement, before
the peek starts (the peek's row limit depends on it), and returns it as a last
row with a null `xid`. A peek returns every commit made before it started (see
below), so every commit at or before that hybrid time is in the result. A poll
cut short by its row limit reports none.

This is a hybrid time, compared only with commit hybrid times. It never stands
in for an LSN: a SEQUENCE slot's LSNs are counters.

The transport returns "nothing available" once before handing out that
keepalive, because the apply worker takes a keepalive's time only between
batches and closes a batch when nothing more is available.

## Publisher fix: a call returns what was committed before it

Each poll is a new virtual WAL session that starts from the slot's restart
time, which an idle slot leaves behind (the virtual WAL moves it only from
within a long session, `cdcsdk_update_restart_time_interval_secs`). Such a
session returns empty responses before its first poll round over all tablets
and while its safe time catches up. The get/peek loop used to stop after three
empty responses, so a call could return nothing past the restart point, every
call. It now stops at an empty response only once the poll round is complete
and the safe time has passed the hybrid time at which the call began. That is
what PostgreSQL's functions give: everything up to the end of WAL at the call.

## Costs per poll

A virtual WAL session setup and teardown, a full catalog cache invalidation in
the publisher backend (`InvalidateSystemCaches` in the get/peek functions), and
the catch-up from the restart time; during a backlog, the repeated decoding
above. These set the shortest useful interval; the default is 1 s.

The poll session is one idle backend per subscriber between polls. A connection
manager could pool it; that is not done here.

## Tests

`240_yb_pull_mode.pl`: the initial copy reaching READY with no further changes,
no walsender, idle catch-up, slot confirmation, the change limit, resent
transactions under withheld feedback, conflict reporting, a publisher DDL, and
a peek returning what was committed just before it. `241_yb_pull_batch.pl`: a
backlog drained with polls larger than a batch, smaller than one, and batches
smaller than a poll. `start_yb_clusters.sh` with `PULL=1` runs the suite in
pull mode, and `EXTRA_PG_CONF` under other settings, such as larger batches.
