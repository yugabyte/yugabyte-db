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
`pg_logical_slot_get_binary_changes`. The subscriber calls only functions a
PostgreSQL client could, but it needs the publisher change P4 below, without
which a call can return nothing on a slot that has changes.

Not changed: each subscriber still has its own slot, which on YugabyteDB is a
CDC stream with state on every tablet, decodes the same changes separately,
and holds back retention while it is offline. Sharing one slot across
subscribers is a separate design.

## How it is wired

Everything is a second transport behind the walreceiver interface, in
`libpqwalreceiver.c` (`yb_pull_*`). `LogicalRepApplyLoop`, batching, error
handling, `disable_on_error` and `SKIP` see the messages a walsender would
send: each row of a poll as a `w` message, the poll's bound H as a `k`
keepalive, and a standby status update becomes a confirmation.

- Connect: no `replication` parameter. The session sets
  `yb_disable_catalog_version_check` (the publisher refuses the SQL functions
  otherwise) and a `statement_timeout` of `wal_receiver_timeout`. The worker
  exits with an error naming the setting if the publisher doesn't report P4
  (see [What the subscriber checks](#what-the-subscriber-checks)).
- Start: prepares the poll and the confirmation once, then enters libpq
  pipeline mode. The transport's resend filter starts at the start position,
  the origin's progress R.
- Receive never blocks. A poll is sent as soon as the previous one arrives
  when that one had anything new, otherwise after
  `yb_subscription_pull_interval_ms`. At most
  `yb_subscription_pull_max_changes` changes per poll; transactions are whole.
- Confirm: `get_binary_changes(slot, upto_lsn => flush)`, queued behind
  whatever is in flight, one at a time.

The slot is a `HYBRID_TIME` slot like any other subscription slot, so every
row's LSN is its transaction's commit hybrid time. Only the apply worker
pulls. Table sync workers stream from their own slots as before; they are
short-lived.

### Why peek, and confirming with get

`get` confirms what it returns when the call ends, before the subscriber has
committed it, so a crash would lose that poll. `peek` leaves the slot alone.
`pg_replication_slot_advance` has no YugabyteDB path, and a YugabyteDB slot
acknowledges only transactions its own decoding session has read
(`CalculateRestartLSN` walks the session's unacked list), so a confirmation is
a `get` that decodes up to the confirmed position again.

### Resent transactions

A peek starts at the slot's confirmed position, which trails the origin's
progress R (confirmation lags the local commit), and the poll sent while the
previous one is applied returns that one's rows again. The transport keeps the
end position of the last transaction it handed to apply, starting at R, and
drops every row whose LSN is below it. On a `HYBRID_TIME` slot that LSN is the
commit hybrid time, the same in every decoding session, so the filter needs
nothing from the virtual WAL beyond Invariant 3.3 of the main design. This is
the one place the subscriber compares positions with R itself; a walsender
does it in `START_REPLICATION`.

A poll's row limit is raised by the rows taken but not yet confirmed, or it
could hold nothing new. The cost is publisher work: during a backlog a
transaction is decoded by its poll, by the next one, and by its confirmation.

### The poll's bound

The poll statement reads the publisher's hybrid time H
(`yb_get_current_hybrid_time_lsn()`) before the peek starts and returns it as a
last row with a null `xid`; the transport hands it out as a keepalive at
position H. With P4 a peek ends only once every transaction committing before
the call began has been read, and H is read earlier on the same node, so every
transaction ending at or before H is either in the result or at or below the
slot's confirmed position. That is the keepalive contract, so upstream's
`last_received`, SYNCDONE to READY and feedback use H as they use P1's
position from a walsender. A poll cut short by its row limit reports no H.

The transport returns "nothing available" once before handing out the
keepalive, because the apply worker takes a keepalive only between batches and
closes a batch when nothing more is available.

With nothing pending, feedback reports the keepalive position as flushed, so
an idle worker confirms up to H. A confirmation whose only advance is an H is
sent at most once per `wal_receiver_status_interval`, since each one is a
`cdc_state` write (P4b).

### Errors

A poll is almost always in flight, and the publisher session runs it to the
end after the apply worker exits, holding the slot's lock (the SQL functions
take it without waiting). A worker started meanwhile, as after a failed batch,
gets "could not acquire replication slot" (55006). That, and a poll cancelled
by `statement_timeout`, is retried, the poll after the interval and a
confirmation after the next poll, not raised: an error in the apply loop counts
as an apply error, and `disable_on_error` would disable the subscription over
it.

## Publisher change P4: a call returns what was committed before it

Each poll is a new virtual WAL session that starts from the slot's restart
time. Such a session returns empty responses before its first poll round over
all tablets and while its safe time catches up. The get/peek loop in
`logicalfuncs.c` stops after three consecutive empty responses, so a call can
return nothing past the restart point, every call, while the slot has changes.
And an idle slot's restart time doesn't move, so the catch-up grows and the
slot holds retention.

**P4a. Stop when complete.** `GetConsistentChangesResponsePB` gains
`safe_time`, the virtual WAL's safe time after the response
(`virtual_wal_safe_time_`), and pggate exposes it with the batch, as it does
P1's `restart_time`. The get/peek loop reads the hybrid time when the call
starts and stops at an empty response only once `safe_time` has reached it;
`statement_timeout` bounds the wait. That is what PostgreSQL's functions give:
everything up to the end of WAL at the call.

The safe time is a correct bound here though P1 rejected it for keepalives:
- A walsender would report it while the rows it covers are still in pggate's
  batch. The loop checks it only at an empty response, when the batch has been
  read.
- Before the first poll round completes, no record is shipped and the safe time
  stays at the restart time. If that is already past the call's start, every
  transaction before the call is at or below the restart time, so stopping is
  correct; no separate poll-round signal is needed.
- Transactions with the same commit time ship as one (`GetRecordLSN`), so a
  safe time equal to a commit time leaves none of that time behind.

A slot with a catalog barrier (`implicit_conversion_stop_time_`, an upgrade
state) holds back everything after the barrier, so a call that starts after it
waits until `statement_timeout`. The subscriber retries such a poll; the
barrier is lifted by `yb-admin`, as for a walsender.

**P4b. An idle confirmation moves the restart time.** A `get` whose
confirmation covers everything its session shipped, and whose last response
was complete under P4a, persists the restart time as the safe time, as
`UpdateRestartTimeIfRequired` does for a walsender with nothing to stream, but
without the 60 s interval, which a session lasting one call never reaches. The
slot then releases retention while idle, and the next poll's catch-up starts
from there. A transaction with no output, such as a DDL, is covered too
**[inferred]**: the `get` reads it, and the confirmation reaches past it once
an H does.

**P4c. Advertised.** The change is behind a gflag that is visible as a
publisher GUC, so the subscriber can check it over SQL (an AutoFlag, so a
mixed-version cluster keeps the old loop until finalize).

### What the subscriber checks

The poll's H is a promise that only P4a makes true: without it the result can
miss a transaction committed before H, and an H keepalive would let feedback
confirm it unread and a table pass it. So the worker reads the P4c GUC at
connect, and refuses pull mode without it.

### Alternatives considered

- **P1's restart time as the bound.** It moves at most once per
  `cdcsdk_update_restart_time_interval_secs` and only after everything sent is
  acknowledged, which a peek never does.
- **A stop time in the request**, with a "reached" flag in the response. Exact,
  but a second protocol path through pggate for what P4a gets from a field the
  virtual WAL already keeps.
- **A YugabyteDB SQL function returning the bound** with the changes. It drops
  P4c, but the subscriber stops using only the standard API, and the bound
  still needs P4a.
- **More empty responses before stopping.** No count is enough: the catch-up
  from an old restart time has no bound.

## Costs per poll

A virtual WAL session setup and teardown, a full catalog cache invalidation in
the publisher backend (`InvalidateSystemCaches` in the get/peek functions), and
the catch-up from the restart time, which P4b keeps short while idle; during a
backlog, the repeated decoding above. These set the shortest useful interval;
the default is 1 s.

The poll session is one idle backend per subscriber between polls. A connection
manager could pool it; that is not done here.

## Tests

Java, `TestPgSubscriptionPullMode`:
- no walsender for the apply worker;
- a table reaches READY on an idle publisher from H alone;
- inserts, updates and deletes are applied and confirmed;
- a backlog larger than `yb_subscription_pull_max_changes` is applied in full
  and in order;
- with feedback withheld, a restarted worker applies resent transactions once;
- an apply error is reported with upstream's context and retried;
- a DDL with no output is confirmed by an idle confirmation;
- with batching, polls smaller and larger than a batch apply a backlog once;
- the worker refuses pull mode against a publisher without P4.

P4, in C++ `cdcsdk_consumption_consistent_changes-test` and
`TestPgReplicationSlot`:
- a peek on a slot whose restart time is far behind returns a transaction
  committed just before the call;
- an idle `get` moves the restart time and nothing below it is shipped again.

The TAP files `240_yb_pull_mode.pl` and `241_yb_pull_batch.pl` from the old
stack, renumbered, cover the same ground under the TAP harness.
