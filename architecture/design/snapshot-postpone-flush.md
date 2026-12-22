# Postponing snapshot apply until its flush is done

Issue: #33506.

## Problem

`TabletSnapshots::Create` runs a sync `Flush(kAllDbs)` inside the apply of an operation that
creates a checkpoint, while `ReplicaState`'s update lock is held. The flush includes vector
indexes (#34759), and a vector index chunk is saved only after all its async insert tasks finish.
So the lock can be held for minutes.

While it is held, nothing else on the tablet that needs the lock proceeds: writes, lease updates,
`UpdateConsensus`, and tserver heartbeat building (`GetLeaderLeaseStatusIfLeader`,
`ConsensusState`, `GetPendingConfigOpId`). When heartbeats stop for
`xcluster_guarded_lease_duration_ms` (120s), the tserver loses its xCluster-guarded lease and steps
down every leader it has. `PgVectorIndexUtilTest.RestoreToTimeCompactsFilteredFiles` hit this under
TSAN (#41229): a scheduled snapshot landed during the test's own flush of 5,100 vectors, and the
snapshot flush took 137s.

## Before this change

- `ConsensusContext::PostponeApply` (#37369): a follower stops its apply loop before an operation
  that creates a checkpoint, without holding the lock, while the transaction loader runs or a
  transaction committed at or before the snapshot hybrid time is still being applied.
  The state is kept in `PostponedApplyPtr` and passed back on the next call.
  The apply resumes on the next update from the leader, which `PeerMessageQueue` sends in
  heartbeats.
- `ReplicaState::last_committed_op_id_` is the applied index. An apply loop that stops early
  records its progress. Any later trigger re-checks the operation at the head of
  `pending_operations_`, so it cannot apply past a postponed operation.
- Leaders never stopped: `UpdateMajorityReplicatedUnlocked` applied everything.
- `snapshot_create_flush_before_submit` (#33509): an optional leader preflight that flushes every
  replica before submitting `CREATE_ON_TABLET`. It is off by default because it needs every replica.
  Prepare-time flushing was rejected there: the apply can overtake it, and waiting for it in
  prepare blocks consensus.

## Design

### TabletPeer::PostponeApply

`ConsensusContext::PostponeApply` is called once per operation and returns a `std::future<void>`.
`ReplicaState` keeps the future of the postponed operation and does not apply it until the future is
ready. This replaces the `PostponedApplyPtr` state of #37369, which consensus passed back on each
call.

For an operation that creates a checkpoint (as in #37369), `TabletPeer` submits one task to the
snapshot flush pool and returns the future of its promise. The task does without the lock what
`Create` would do under it:

1. `TransactionParticipant::WaitForPendingApplies`: waits for the transaction load and the applies
   of transactions committed at or before the snapshot hybrid time. Tablets without a transaction
   participant (non-transactional tables) skip it.
2. `Tablet::Flush(kSync, kAllDbs, kSnapshotCreation)`. The operation is at the head of
   `pending_operations_`, so every earlier operation is applied, and the vector inserts they queued
   are registered in the chunk.

The future is the same for every role, so a leader change does not restart the task. A task that
shutdown drops breaks its promise, which also makes the future ready.

`Create` still waits and flushes at apply time, which now finds nothing to wait for and covers only
writes made outside Raft while the operation was postponed. So a failed task stops postponing: the
operation applies and `Create` waits and flushes again.

Postponing runs only when `snapshot_wait_for_pending_applies` is on. That AutoFlag also covers the
resend fix of #37369: before it, a leader resent at once to a follower whose committed index lagged
its own, so a postponing follower would get a tight loop of requests for the whole flush.
The flush and the leader postponing also need the runtime flag `snapshot_postpone_apply_for_flush`,
on by default. Turned off, the leader behaves as before this change: it does not postpone
(`ConsensusContext::PostponeApplyOnLeader`), and its apply waits and flushes under the lock.
Followers still postpone, but their task only waits for pending applies, as #37369 did.
A leader that postponed an operation as a follower then applies it without waiting for its task.

`TransactionParticipant::PostponeForPendingApplies` of #37369, which collected the applying
transactions into the postponed state, is replaced by the blocking wait in the task.

### Resume

- `ReplicaState::apply_target_op_id_` is the op id the replica applies up to as soon as nothing
  blocks it: the highest op id passed to `AdvanceCommittedOpIdUnlocked` with `ApplyStop::kPostpone`.
  That is the majority-replicated op id on the leader, and the request's commit index capped at the
  last op the request confirmed on a follower (`MarkOperationsAsCommittedUnlocked`,
  `EarlyCommitUnlocked`). The pending-election apply does not raise it: its op id comes from the
  election request and may not be received yet.
  Invariant: `apply_target_op_id_ <= last received`.
  Committed ops are never truncated, so it needs no reset on a term change.
- The field is private to `ReplicaState` and used only to resume. The committed and applied getters
  keep returning the applied index, so code outside does not mix the two again.
- The call that postpones does its normal part for the ops it applied.
  `ApplyPendingOperationsUnlocked` sets `last_committed_op_id_` to the last applied op and calls
  `applied_ops_tracker_`. On the leader `UpdateMajorityReplicated` then sends that commit index to
  the queue, calls `context()->MajorityReplicated()` and signals the followers. MVCC safe time stays
  below the postponed op, which is still pending there.
- `PostponeApply` gets a `ResumeApplyFunc`, which holds a weak reference to `RaftConsensus`. The
  task calls it when it is done. It only enqueues `RaftConsensus::ResumeApplyTask` on
  `raft_pool_concurrent_token_`, because:
  - The task runs on the snapshot flush pool. Applying there ties a worker up, and an apply that
    waits for a write stall would wait for flushes.
  - `PostponeApply` runs under the `ReplicaState` lock, so a callback run inline would deadlock.
- The task resumes by role:
  - Leader: `PeerMessageQueue::NotifyObserversOfMajorityReplicated` sends the current majority data
    through `UpdateMajorityReplicated` on the notifications strand, which keeps MVCC safe time
    updates in that single ordered chain. It does nothing in other modes.
  - Follower: `ReplicaState::ResumeApplyOnFollower` applies up to `apply_target_op_id_`. It
    returns false on a leader, which tells the task to take the leader path.
- Updates from the leader and peer responses still re-check the postponed operation.
- The leader rarely has pending applies to wait for: `TabletSnapshotOp` calls
  `ResolveIntents(..., WaitForApply::kTrue)` before it submits the operation. They remain after a
  leader change or for operations that skip that call, such as clone.
- Quiescent mode needs no change. `TabletPeer::EnterQuiescentMode` checks that followers have the
  ops durably, not that they applied them, and a follower needs no heartbeat to resume: its own
  pool task resumes the apply.

### Leader

- `UpdateMajorityReplicatedUnlocked` applies with `ApplyStop::kPostpone` only, when
  `PostponeApplyOnLeader` allows it: the leader postpones, but does not stop on a write stall.
- The pending-election apply (empty `ApplyStops`) applies a postponed operation at once, flushing
  under the lock, as before.
- Followers already apply ahead of the leader: `PeerMessageQueue` sends the majority-replicated op
  id as the request's commit index when it is in the current term (Fig. 8 of the Raft paper) and
  ahead of the queue's `committed_op_id`. So a postponing leader does not hold its followers back.
  The queue's `committed_op_id` must stay the leader's applied index:
  `ReadReplicatedMessagesForCDC` reads only up to it, because CDC needs the ops applied.
- While postponed, lease extension, heartbeats and new appends proceed. Writes after the snapshot
  operation, a config change or split after it, and a new leader's NoOp wait for the flush.
- Follow-up: stopping the leader on a write stall (`Tablet::ShouldApplyWrite`) as followers do.
  Today the leader's apply waits inside the RocksDB write under the lock, which stalls heartbeats
  the same way. It needs a resume trigger from RocksDB flush and compaction completion, and a
  runtime flag to turn it off. Writes admitted meanwhile are bounded by the SST file count rejection
  in `service_util.cc`.

### Executor

`TabletPeer` gets a `ThreadPool*` for the task. `TSTabletManager` owns one sized by
`snapshot_flush_pool_size` (16), and the master's `SysCatalogTable` one with a single thread.
A null pool turns postponing off, as in tools and unit tests.

A worker waits for the applies and the flush, so the pool bounds the tablets doing this at once.
A flush that calls back instead of holding a worker needs completion callbacks that RocksDB and
VectorLSM lack, so it is left to #41290.

- The flush is mandatory, so it does not go through `TabletFlusher`: it is not counted against
  `tablet_flush_max_outstanding` and runs even when another flush of the tablet does. Concurrent
  flushes of a tablet are safe, the memory manager flushes at any time.
- The pool shuts down after the tablet peers start their shutdown, which makes a waiting task fail
  in `CheckClosing`, and before they complete it. A queued task is dropped. The peer stays
  postponed, which shutdown allows.

### No assertion in Create

The plan was a DFATAL in `Create` if the regular DB still had an unflushed entry from before the
snapshot. Memtable frontiers record the Raft op id and hybrid time of the write, not the commit
time. A large transaction whose APPLY operation precedes the snapshot operation, but which
committed after the snapshot hybrid time, is not waited for by the task, and its `ApplyIntentsTask`
keeps writing entries tagged with that earlier op. So the check would fire on a correct state.

## Tests

- `SnapshotTest.LongFlushDoesNotBlockLeader`: the leader's flush is held. The leader keeps its
  lease, admin flushes of the tablet complete, followers apply later writes, and the leader does not
  apply past the snapshot operation until the flush is done.
- `SnapshotTest.PostponeApplyForFlushOff`: with the flag off, the leader does not postpone, and the
  flush holds the Raft lock.
- `BackupTxnTest.WritesDuringPostponedSnapshotFlush`: writes after the operation wait for the flush,
  and the restored snapshot does not have them.
- `BackupTxnTest.FailedFlushBeforeSnapshotApply`: the apply flushes again and the snapshot succeeds.
- `BackupTxnTest.StepDownWhilePostponingSnapshot`: the new leader serves writes, the old one applies
  as a follower after its flush.
- `BackupTxnTest.RestartFollowerPostponingSnapshotFlush`: shutdown waits for the flush, and
  bootstrap applies the operation after the restart.
- `BackupTxnTest.ResumeAfterFlushWithoutPeers` (RF1): the flush completion resumes the apply with no
  peers.
