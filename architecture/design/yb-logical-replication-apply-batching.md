# Batching in the logical replication apply worker

Status: phase 1 implemented; phases 2 and 3 planned. The [Results](#results) were measured
on earlier builds of this stack; the targets in [Measurement](#measurement) stay
provisional.

## Goal

Make a YugabyteDB subscriber apply changes faster by cutting the synchronous round trips the
apply worker makes per replicated change, without changing what a subscription guarantees:
transactions are applied in publisher commit order, exactly once, and an apply error names the
transaction that caused it.

Design center, agreed with the feature owner: local sessions may write to the replicated
tables, but almost never to the rows apply is writing. Out of scope: parallel apply workers,
the initial table copy, DDL replication.

## Where the time goes without it

Without buffering, `PgSession::buffering_enabled_` is false and every write op is its own
`Perform` RPC that the worker waits for (`PgSession::RunHelper::Apply`). A write waits for the
Raft replication of its provisional records, so each of these is a full round trip.

| Remote transaction | Sequential round trips |
|---|---|
| W INSERTs | W row writes + 1 origin progress write + 1 commit |
| one UPDATE, primary key only | 1 row read + 1 row write, then origin progress + commit |
| one UPDATE, table with n secondary indexes | 1 row read + 1 row write + 2n index writes, then origin progress + commit |
| one DELETE, table with n secondary indexes | 1 row read + 1 row write + n index writes, then origin progress + commit |

Turning buffering on is not enough by itself. `begin_replication_step()` runs
`GetTransactionSnapshot()` for every change. With READ COMMITTED enabled (the release default)
that takes a new snapshot each time, and `YbResetTransactionReadPoint()` flushes the buffer and
waits before it does.

## Design

Three phases, each landing and measured on its own:

1. Buffer the writes of one remote transaction.
2. Apply several remote transactions in one local transaction.
3. Read the local rows of a window of changes in one batch.

### Phase 1: buffer writes inside one remote transaction

The worker turns operation buffering on for its local transaction and runs that transaction at
REPEATABLE READ, so there is one read point per transaction and `begin_replication_step()` no
longer flushes. Row writes, index writes and the origin progress write leave in one `Perform`
(split every `ysql_session_max_batch_size` ops and pipelined, as COPY does), followed by the
commit: 2 round trips instead of W + 2.

Why REPEATABLE READ and not a new read point per change or per transaction: a new read point
requires the earlier writes to have completed, which is the wait being removed. It is also what
the worker already gets on any cluster without `yb_enable_read_committed_isolation`. The cost is
that a local commit to a row the transaction later writes is a serialization failure instead of
a silent overwrite, and that a lookup misses a row a local session committed after the
transaction's read point; see the
[semantics write-up](yb-logical-replication-apply-batching-semantics.md).

The isolation is set through `transaction_isolation` (as `SET TRANSACTION ISOLATION LEVEL`
would) right after the local transaction starts, before `maybe_reread_subscription()` reads the
catalog, so the GUC's check that no snapshot has been taken yet still applies.

A TRUNCATE is DDL: the worker sends what is buffered before it and applies the rest of that
transaction unbuffered.

**Errors.** A buffered write reports its error at the next flush, which is the one at COMMIT
unless the buffer filled first. The error context is still the remote transaction's: it names
the transaction and its finish LSN, so `ALTER SUBSCRIPTION ... SKIP`, `disable_on_error` and
`apply_error_count` work as upstream. It names message type COMMIT and no relation, so it does
not say which change failed. Upstream's TAP test `029_on_error.pl` matches on the relation,
which a buffered transaction's error does not carry.

Nothing else changes in this phase: one local transaction per remote transaction, same origin
progress, same feedback.

### Where a read forces a flush

pggate flushes buffered writes before any read, and waits for them.

| Read | When | Verdict |
|---|---|---|
| Local row for UPDATE/DELETE | Always: apply reads the row first, as upstream | One round trip per change in phases 1 and 2 (the buffered writes ride along); batched by phase 3 for tables looked up by primary key. |
| Anything a trigger function runs | `ENABLE REPLICA` / `ALWAYS` triggers | Stays. Foreign keys are not checked by apply. |
| Catalog cache miss | New catalog snapshot | Rare after warm-up. |
| Same row written twice in one flush group | Buffer key conflict | Stays; needed for correctness. |

INSERT never reads: DocDB checks the primary key and unique indexes when it applies the write.
With these reads in place, phase 1 takes an UPDATE from 2 + 2n round trips to 1.

### Interactions

- **Large transactions.** Buffering bounds memory: sends every `ysql_session_max_batch_size`
  ops, at most `ysql_max_in_flight_ops` in flight.

## Controls

`PGC_SIGHUP` GUCs:

| GUC | Default | Meaning |
|---|---|---|
| `yb_subscription_apply_buffer_writes` | on | Phase 1. Off restores the unbuffered path and turns batching off. |

## Measurement

Release build, RF3, PostgreSQL and YugabyteDB publishers. Build a backlog with the subscription
disabled, enable it, and time the drain. Record transactions/s and rows/s, and from the
subscriber tserver metrics the `Perform` and `FinishTransaction` counts per applied
transaction. The RPC counts are the stable result on a shared machine; throughput gain grows
with the latency between nodes.

| Workload | Shape | Target (provisional) |
|---|---|---|
| Small OLTP | 1 to 5 changes per transaction, primary key only | waited round trips per transaction from W + 2 to under 0.1; at least 5x transactions/s |
| Large transactions | 50k-row INSERT and UPDATE transactions | W + 2 round trips to about W / 3072 + 2; rows/s within 2x of one local session's COPY |
| Indexed tables | the OLTP shape with two secondary indexes, one unique; UPDATE of indexed and non-indexed columns, DELETE | 1 round trip per change in phases 1 and 2; phase 3 target set from these numbers |

### Results

Measured on earlier builds of this stack. One machine, RF3
subscriber, sub-millisecond latency between nodes, shared with other work: the per-transaction
counts repeat to within 2% across runs and publishers, the rates do not. `Perform` includes the
shared memory exchange; tablet writes and reads are `TabletServerService` RPCs.

Phase 1, `yb_subscription_apply_buffer_writes` off and on, back to back:

| Workload | Before, per transaction | Phase 1, per transaction | Rate before | Rate, phase 1 |
|---|---|---|---|---|
| Small OLTP (3 changes) | 5.2 `Perform`, 4.0 tablet writes, 1 commit | 1.7 to 2.1 `Perform`, 2.0 tablet writes, 1 commit | 53 to 56 txns/s (about 200 on a quiet machine) | 80 to 84 txns/s (180 on a quiet machine) |
| Indexed (3 changes) | 16.5 `Perform`, 13.2 tablet writes, 2.0 reads, 1 commit | 5.4 `Perform`, 7.0 tablet writes, 2.0 reads, 1 commit | 24 txns/s | 48 txns/s |
| 50,000-row INSERT | 1 `Perform` and 1 tablet write per row | 23 tablet writes | 380 to 580 rows/s | 14,000 to 38,000 rows/s |
| 50,000-row UPDATE | same | 23 tablet writes | 530 to 600 rows/s | 20,000 to 26,000 rows/s |
| 50,000-row DELETE | same | 22 tablet writes | 870 rows/s | 47,000 rows/s |

For scale, one local session on the same cluster loads 29,000 to 60,000 rows/s with COPY.

## Rejected alternatives

- **Keep READ COMMITTED with a read point per change or per remote transaction.** Each new read
  point waits for the earlier writes: per change it removes the gain entirely, per transaction
  it costs one waited round trip per transaction. Only needed if both sides write the same
  rows, which is not the design center.
- **A subscription option instead of GUCs.** Needs a `pg_subscription` column and a migration;
  can be added later.

## Tests

Java, under `java/yb-pgsql/src/test/java/org/yb/pgsql`:

- `TestPgSubscriptionApplyBuffered`: a conflict in a buffered transaction fails it at its
  commit, with `disable_on_error` and one apply error; a transaction of mixed changes over two
  tables applies as a whole. `TestPgSubscriptionSkipTransaction` skips a buffered transaction
  by the finish LSN in its error context.

TAP, under `src/postgres/src/test/subscription/t`, run by `TestPgSubscriptionTapBatchChange`,
`...BatchDefault` and `...BatchFull` (the `yb.orig` files with "apply" in their names):

- `yb.orig.231_buffered_apply.pl`: a transaction's rows leave in far fewer write RPCs than rows;
  repeated writes to a row apply in order; a conflict is reported at COMMIT with the finish LSN
  that SKIP takes, counted, and acted on by `disable_on_error`.
