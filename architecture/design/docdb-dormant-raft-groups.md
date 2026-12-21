# Dormant Raft groups

Status: prototype behind `raft_enable_dormant_tablets` (default off).

## Motivation

The steady-state load of a tserver grows with the number of tablets it hosts, even when they are idle. Every tablet leader sends UpdateConsensus to each follower every `raft_heartbeat_interval_ms` (500 ms), and each follower replies. With RF3 and 1000 leaders per tserver, that is 4000 heartbeats per second sent and 4000 received by every tserver. Each one costs a timer, an RPC, and on both sides the per-tablet consensus work: `PeerMessageQueue::RequestForPeer`, `TabletPeer::PreparePeerRequest`, `RaftConsensus::Update` under the replica state lock, `ResponseFromPeer`, and the lease and safe time recomputation.

Measured on master with `idle_raft_load-itest` (release, RF3, 1000 replicas per tserver, 56 vCPU): 35% of a core per tserver, 1334 UpdateConsensus/s and 31.7k voluntary context switches/s. Per-RPC and thread-hop costs dominate: reactors 36%, the `-high-pri` pool 21% (Raft logic itself 6-10%), `LongOperationTracker` wakeups 13%, per-Peer heartbeat timers 13%. `MultiRaftHeartbeatBatcher` cuts it to 0.12 cores.

## What a heartbeat does

A heartbeat is not only a liveness signal. Any replacement has to keep doing all of this for an idle tablet.

| Duty | Today |
| --- | --- |
| Leader liveness | The follower snoozes its failure detector and sets `withhold_votes_until_` (`RaftConsensus::UpdateReplica`) |
| Leader lease | The request carries `leader_lease_duration_ms`. The follower records it as the old leader lease. The leader takes the majority of the follower acks (`PeerMessageQueue::LeaderLeaseExpirationWatermark`) |
| Hybrid time lease | Same, with `ht_lease_expiration` (`HybridTimeLeaseExpirationWatermark`). Without it the leader cannot serve reads past the lease, and a read waits for the next round trip |
| Follower safe time | The request carries `propagated_safe_time` from `TabletPeer::PreparePeerRequest`, and the follower calls `SetPropagatedSafeTime`. Follower reads and xCluster safe time depend on it |
| Hybrid clock | `propagated_hybrid_time` in both directions |
| History cutoff | With `enable_history_cutoff_propagation` (default off), `PreparePeerRequest` submits a `HistoryCutoffOperation` every `history_cutoff_propagation_interval_ms` (3 min) until the last write is older than the retention interval |
| All-durable op id | `all_durable_op_id`, the last op that the leader and every peer fsynced, from the `last_durable` each peer reports. A replica writes the quiescent marker only once it covers its last op (`TabletPeer` via `RaftConsensus::GetAllDurableOpId`) |
| Follower availability | A response sets the peer's `last_successful_communication_time`. The leader evicts a follower whose time is older than `follower_unavailable_considered_failed_sec` (`PeerMessageQueue::RequestForPeer`) |
| Follower state | The response carries `last_received`, `last_applied`, `num_sst_files` and `pending_post_split_compaction`. Write throttling uses the majority `num_sst_files`, and a rejected write never reaches Raft to wake the tablet |

## Rejected alternatives

- **A longer heartbeat interval.** The lease durations and the election timeout are multiples of it, so it trades idle load for slower failover. Users can already make that trade with flags.
- **Heartbeat batching (`MultiRaftHeartbeatBatcher`, #10479).** This is in the code behind `enable_multi_raft_heartbeat_batcher`, off since #13116. It shares only the RPC framing: each tablet still builds its own request, runs `Update` and processes its own response. The receiver runs `Update` for each tablet of a batch in turn on one thread (`ConsensusServiceImpl::MultiRaftUpdateConsensus`), so one slow tablet delays the lease extensions of all the others. The RPC layer already sends concurrent calls on a connection with one `writev` (`TcpStream`, up to 16 frames).
- **Batching UpdateConsensus with ops across tablets (TiKV-style Multi-Raft).** Under load the calls are already concurrent and coalesced by the transport. Batching adds latency to the write path and couples unrelated tablets. It also does not address idle load.

## Why it is safe

Take tablet T1 with leader A and followers B and C. Three cases decide whether dormancy can make a lease or a safe time wrong.

- **T1 goes dormant.** Only A decides, after `raft_dormant_idle_ms` without appends. B agrees only if it has every op A committed and applied, so A has nothing left to send it. From then on, the node heartbeat A sends B stands in for T1's UpdateConsensus. B's failure detector for T1 keeps running: when it fires, it checks the last node heartbeat from A and snoozes again if that is recent.
- **A write wakes T1.** Under the leader side mutex, A takes T1 out of its dormant set toward B before the op gets a hybrid time, then sends the op at once, with no extra round trip. A node heartbeat sent before that carries a safe time below the op's hybrid time, so B never reads past the op. A node heartbeat sent after it removes T1 from B's set, so B stops taking node heartbeats as a sign that A is alive for T1. If the op never reaches B, B's failure detector fires one election timeout after the last grant it got for T1, as it fires today after the last UpdateConsensus.
- **B votes for C in a newer term.** The vote request moves B's T1 to the newer term, which puts T1 on B's wake list before B answers. The vote carries every lease B granted A for T1, so C waits them out. B's next node heartbeat response lists T1, and A takes leases only for the tablets a response does not list, so A never counts a lease from B for T1 that the vote did not report.

## Design

A Raft group whose followers have everything committed and applied, and that has nothing pending, becomes dormant. Its leader stops the per-tablet heartbeats. Instead, the leader's tserver sends one `NodeHeartbeat` to each tserver that hosts followers of its dormant tablets. CockroachDB (quiesced ranges) and TiKV (hibernate regions) do the same.

Dormancy is per (tablet, follower) pair. A down or lagging follower keeps the usual per-tablet heartbeats, and the tablet's other followers can still be dormant. Otherwise, while one tserver is down, almost no tablet in a three-node cluster could become dormant.

An UpdateConsensus updates its tablet's state as it arrives, under the tablet's replica state lock. A node heartbeat covers every dormant tablet, so doing the same would let one tablet that holds that lock for long hold up the heartbeat for all the others. So a node heartbeat applies to each tablet directly (pushes) only what takes no consensus lock. The rest it only records where the tablet can find it, and the tablet reads it (pulls) the next time it needs it, such as to check its lease or when its failure detector fires. On the leader, an ack records the leases it grants in every dormant tablet's queue: a spinlock per tablet, instead of an RPC, two thread hops and two timers. On the follower, a heartbeat publishes the leases and the leader's liveness in one grant shared by the leader server's dormant tablets.

```mermaid
stateDiagram-v2
    Awake --> Entering: idle, follower caught up
    Entering --> Awake: follower declined, reply lost or slow, back-off
    Entering --> Dormant: follower replied dormant
    Dormant --> Awake: op, step-down, peer closed, no lease, node heartbeats failing, follower asked
```

`DormantRaftManager` (one per tserver) holds both sides, as `DormantLeaderSide` and `DormantFollowerSide`. They share no state and have separate mutexes. Lock order on the leader side: replica state lock, the `Peer`'s dormant mutex (not its spinlock), leader side mutex. On the follower side: replica state lock, follower side mutex, the grants mutex of a leader server, MVCC.

### NodeHeartbeat

A `ConsensusService` RPC from tserver A to tserver B while A leads a tablet that is dormant toward B or has unacked changes toward B. Its timing derives from the horizon H, the shortest of the leader lease, the hybrid time lease and three quarters of `MinimumElectionTimeout()`: once node heartbeats fail, the per-tablet heartbeats must take over before the leases lapse, and before B's election timers fire and its vote window ends (see Leases and liveness). With `ht_lease_duration_ms` 0 (hybrid time leases off), the hybrid time lease does not count. One timer sends to every such B once a period P = min(`raft_heartbeat_interval_ms`, H/4). It has no jitter: being one per tserver, it has nothing to spread out, and jitter would lengthen every bound below. One call is in flight per pair, with a timeout T = P/2. A failure after a success is retried at once rather than at the next tick. A second failure in a row waits for the timer, so a B that rejects every call does not make A spin. So after the heartbeat B last acked, the next one goes within P, its lost response is known a timeout later, and the retry is in flight 1.5 P after the acked heartbeat and done by 2 P. The wake time, H/2 after the acked heartbeat (see Waking), leaves it H/2 - 1.5 P, at least P/2. Without the retry, the next tick would come at 2 P, which is the wake time when P is H/4. A tablet that just entered cannot wait for the timer, since its lease already runs (see Entering): the heartbeat that carries it goes half a period after the previous one, or when the call in flight ends if that is later. The UpdateConsensus that enters comes back within P/4 (see Entering), so unless the add waits for the thread pool, the tablet is carried within 0.75 P of its lease, its lost response is known by 1.25 P, and the retry has at least 0.75 P before the wake time. Every heartbeat walks the whole set on both sides, so tablets that enter together share one, and A sends at most two a period on top of the timer's ticks. The cap on P matters where the interval is a large fraction of H, as in TSAN builds (1000 ms against a 2000 ms lease). With the defaults, H is 2000 ms and P 500 ms.

Request:
- B's uuid, which B checks as it does for UpdateConsensus. A's uuid and instance seqno, a session and a sequence number. B ignores a sequence number at or below the last one it processed from that instance. Sequence numbers keep growing across sessions.
- `leader_lease_duration_ms`, `ht_lease_expiration` and `propagated_hybrid_time`, computed as `RequestForPeer` computes them.
- `acked_seq_no`: the last heartbeat whose response A processed.
- The changes of A's dormant set toward B since `acked_seq_no`, in order: (tablet, term, added or removed).
- `propagated_safe_time` = `min(now, majority ht lease of each tablet in the heartbeat)`.

Response: B's instance seqno, `propagated_hybrid_time`, and the tablets A must wake.

B lists a tablet whose replica stopped being a dormant follower of A: it shut down, moved to a newer term (a vote request, or its own election once A's grants stop), or became leader. It also lists a tablet A adds that it does not hold with that term, and every tablet while dormancy is off on B. A cannot see these events, and its ack of a heartbeat grants leases for every tablet the response does not list, so without the list A would count a lease from a replica that is gone or in a newer term.

A lost response must not lose state, because B may have processed the request. So A resends its changes, and B resends each wake report, until `acked_seq_no` covers the heartbeat that carried them. Applying a change twice is harmless: an add only confirms an unconfirmed entry of the same term, and a remove only erases a confirmed entry of the same term. A records leases only from a response it received, and never in a tablet listed in it.

### Entering

The leader's `Peer` marks a heartbeat `dormant` when `PeerMessageQueue::CanPeerBeDormant` holds: the peer is a VOTER, it has every op, all ops are committed, the leader and the peer fsynced the last op, the request carries an all-durable op id, the peer reported fewer SST files than `sst_files_soft_limit` and no pending post-split compaction (checked again on the response that enters dormancy), and nothing was appended for `raft_dormant_idle_ms`. The response that enters must also come back within half the node heartbeat timeout (125 ms by default): node heartbeats to a slower follower would time out, and the tablets would cycle through the back-off. A node heartbeat carries neither the follower's SST count, nor its last durable op, nor the all-durable op id. An SST count frozen above the limit would throttle every write, and no write would get through to wake the tablet. A last durable op frozen below the last op would hold back the all-durable op id, and no replica of the tablet would become quiescent. So a follower reports `last_durable` while `raft_enable_dormant_tablets` is on even with `enable_quiescent_tablets` off, and both sides ask their log to sync the last op when it is not yet durable (`Log::WalState`): an idle log is synced only on request, and entries replayed at bootstrap are never synced otherwise. The quiescent marker needs an all-durable op id that covers the replica's last op, but while another follower is down that op id stops advancing, and requiring it would keep every follower of a tablet that appended awake. So a follower may enter dormancy with a stale one: the leader records that, and once its all-durable op id covers the last op (`UpdateMajorityReplicated`, on a response from a peer that is not dormant), it wakes the dormant peers so they get it, and they re-enter. If it already covers the last op when the peer would enter, the peer waits for the next heartbeat instead. Both checks run under the replica state lock, so a peer cannot enter with a stale op id after the wake. The leader sends the all-durable op id while `raft_enable_dormant_tablets` is on even with `enable_quiescent_tablets` off: quiescent tablets may be turned on while a tablet is dormant. Pre-voters and pre-observers stay awake because `Peer` promotes them from regular exchanges. Observers stay awake too.

B accepts if it has nothing pending and its committed op id matches the leader's. It records the leader's term and registers the tablet as unconfirmed, then replies `dormant`. A then takes the replica state lock and checks that nothing was appended since and that no config change or step-down is pending. It adds the tablet to its set (a change to send), and stops the peer's heartbeat timer. The tablet's leases from B run from the last UpdateConsensus B acked, at least the one that entered, which the queue recorded. So the node heartbeat that carries the tablet goes half a period after the previous one instead of waiting for the timer (see NodeHeartbeat). A refuses the tablet during a back-off toward B (see Waking).

The next node heartbeat carries the addition. B confirms the tablet if it is still unconfirmed with the same term. A replayed add of a confirmed entry of the same term changes nothing. With no entry, or one of another term, B asks A to wake it. Confirming cancels a pending wake report for the tablet: it belongs to an earlier entry, which A removed before it added this one. With one call in flight, a response that lists the earlier entry and reaches A after the re-add only wakes the new entry, and A sends its removal, so the sets still match. B drops unconfirmed tablets after ten heartbeat intervals.

Both sets change incrementally, so B reports the number of tablets it confirmed and a stable hash of their ids and terms, combined in id order (both sides keep their sets in ordered maps), in the same critical section as the wake list, unless it applied a newer heartbeat since. B computes them from its map on every response rather than keeping them per change, so they also check that bookkeeping. A compares them with the tablets of the heartbeat that B did not list. A mismatch is a bug: it is a DFATAL, and in release A wakes every tablet toward B and starts a new session, which empties both sets, and a back-off (see Waking).

### Leases and liveness

On B, a heartbeat publishes a grant shared by the tablets dormant toward A: its seq no, when it arrived, and A's leases. A tablet reads it when it needs it. When the failure detector fires, it snoozes until the last grant's arrival plus `RandomizedElectionTimeout()`, drawn per tablet on each firing, instead of starting an election. So a tablet detects a dead leader within the maximum election timeout after its last heartbeat, as it does today, and the tablets of one leader do not fire together. That snooze can be shorter than the detector's period, so it uses `PeriodicTimer::Reschedule`. A vote is refused while the grant is younger than `MinimumElectionTimeout()`, as after an UpdateConsensus. That window outlasts the next grant, and the per-tablet heartbeats after a wake, which reach B by 11H/16 after the reference and a round trip (see Waking). As without dormancy, the follower that heard from A last may still refuse votes when the other one's timer fires, and that candidate backs off an election timeout. If the former stepped down in favor of A shortly before, it does not start an election either, and the failover takes an extra election timeout (#41362). Leaving dormancy applies the last grant as `UpdateReplica` would have: it records the old leader leases, sets `withhold_votes_until_` and snoozes the failure detector. The failure detector keeps running, so when A's heartbeats stop, each tablet starts an election as it does today.

A tablet uses only grants of heartbeats that A sent while it had the tablet dormant. It ignores grants published before the heartbeat that confirmed it. B deactivates a tablet that A removed, or that B wakes because dormancy is off on B, before it publishes the grant of that heartbeat, and a deactivated tablet keeps the last grant it could use. A tablet that leaves on its own deactivates under the follower side mutex, so its last grant is either from a heartbeat applied before it left or none. In the first case A counts the ack, in the second B lists the tablet in the response.

The heartbeat pushes into each confirmed tablet only what takes no consensus lock: the safe time, the follower lag metric and the WAL sync check. It pushes under the grants mutex and only into a tablet that is still active, so a tablet that left, which it does before it shuts down, gets nothing. Setting the safe time wakes the tablet's MVCC waiters that it reached on the heartbeat thread, so a tablet with many waiters delays the heartbeat for the others. Moving that wakeup off the heartbeat thread is a follow-up.

On A, for each tablet in the heartbeat that B did not list, the ack raises B's lease watermarks in the queue and sets B's `last_successful_communication_time`, so a dormant follower is not evicted, and notifies nothing. An idle leader needs no fresh lease, only to know whether its lease covers a time T. So `ReplicaState` keeps the majority leases it stored as a cache, and a reader that finds they do not cover T (the leader lease check, the hybrid time lease check, `MajorityReplicatedHtLeaseExpiration`) pulls the queue's watermarks and stores them if they are higher. A waiter for the hybrid time lease pulls again every heartbeat interval, since dormant acks notify nobody.

The leader's propagated safe time in MVCC, which Raft advances for each response, is pulled too: no response advances it while the peers are dormant, so it is computed from the queue when read. On a leader, `SafeTimeForFollower` reads it for follower-consistency reads served there, `ApplierSafeTime`, `AllowedHistoryCutoff` and the transaction participant's cleanup. When it is below `min_allowed` or older than a heartbeat interval, `SafeTimeForFollower` gets the hybrid time lease from the queue through a provider that takes no lock its callers may hold, and advances it as `UpdatePropagatedSafeTimeOnLeader` does. A waiter pulls again every interval. `DoGetSafeTime` never returns less than it returned before with a lease, so a pull on any thread does not move the safe time back. A pull that lands after a step-down only raises it to a value the old lease bounds, which the new leader waited out.

Storing on every ack was rejected. On the heartbeat thread, it would take each tablet's replica state lock, so one tablet holding it delays the acks of all others. On the notifications strand, it costs a task and a thread wakeup per tablet per ack: measured at about a third of the dormant tserver's CPU.

A leader that steps down reports its majority leases in vote responses, and a new leader waits them out. So no lease it reads after it stored them may be higher. The stored ones may be older than the queue's, so a leader pulls before it answers a vote request without stepping down, and as it steps down: first its peers leave the dormant sets for good, then it pulls the queue's watermarks and freezes them in one critical section of the queue. Acks that arrive later still reach the queue, but every later pull gets nothing: the MVCC provider, the node heartbeats and the replica state's own pull keep using the frozen leases. A node heartbeat prepared before the tablet left used an acked lease that the tablet's queue had already recorded, so the frozen value covers it.

### Safe time

On the leader, a tablet leaves every dormant set before an op gets an op id and a hybrid time (`AppendNewRoundsToQueueUnlocked`). The heartbeat reads `now` under the leader side mutex while it snapshots the set, so every later op of a tablet in that snapshot gets a hybrid time above `now`.

The heartbeat's safe time is also at most the majority hybrid time lease of every tablet in it, as `PreparePeerRequest` bounds it. A's lease counts B's acks of node heartbeats as it counts UpdateConsensus responses, and a new leader of such a tablet waits out that lease, so it cannot write below the safe time. A tablet with a majority of two, A and B, has at least the hybrid time lease of B's last ack, so the heartbeat bounds its safe time by that one value and reads no tablet. A takes B's ack into account only once every tablet's queue recorded it, and only for tablets that were in the acked heartbeat, so a step-down reports a lease that covers the safe time. A tablet with a larger majority, or one added since B's last ack, is read from its queue, without the replica state lock. A tablet whose queue lease does not cover `now`, such as one whose other followers are down, would hold back the safe time of every heartbeat to B. So the heartbeat that finds one wakes it after the call is sent, and a tablet enters dormancy only while its queue lease covers `now` plus half the hybrid time lease duration: at most one heartbeat is held back, and a tablet whose lease barely covers `now` does not enter only to be woken. A tablet that has no lease, such as one stepping down, withholds the safe time from that heartbeat. B applies it to every tablet it confirmed, only if it is above the last safe time it applied. With `propagate_safe_time` off, A sends no safe time, as `PreparePeerRequest` does. With hybrid time leases off, the heartbeat's safe time is `now`, no tablet is woken for a missing lease, and the entry check on the lease passes.

### Waking

On the leader, the peer leaves the set and its heartbeat timer restarts when:
- An op is appended. This includes a write, a no-op, a config change and a `HistoryCutoffOperation`.
- The peer is closed: step-down, losing leadership, removal from the config, shutdown.
- B lists the tablet in a response.
- A node heartbeat finds that its queue lease does not cover `now` (see Safe time).
- Node heartbeats to B are failing at the wake time, or B's instance seqno changes. Then every tablet toward B wakes. The wake time is H/2 after the reference: when A prepared the last acked heartbeat that carried every tablet in the set, or, for a tablet added since, when A prepared the last UpdateConsensus B acked for it. Both leases of a request run from no earlier than its preparation. A failure that arrives before the wake time schedules a check at it, since failures arrive only once a period. If a call is in flight then, its result decides, so a single lost response wakes nothing (see NodeHeartbeat), and after two the wake comes at most T after the wake time. Every woken tablet sends its first per-tablet heartbeat within P/4, at a random time so that the tablets woken together spread out. So the per-tablet heartbeats renew the leases and reach B's election timers, which fire no earlier than H after the reference, at most H/2 + T + P/4 and a round trip after it: at least H/2 - 3P/4 early, 625 ms less a round trip with the defaults. If only node heartbeats fail, the per-tablet path keeps the tablets led. If B is unreachable, it detects and evicts B.
- After a wake caused by failed heartbeats or by a mismatch of confirmed tablets, A refuses tablets toward B for a back-off, starting at 5 s and doubling up to 60 s while such wakes recur. It resets once an ack arrives a back-off period after the back-off ended. Without it, a B that keeps failing node heartbeats while serving UpdateConsensus would cycle every tablet between waking and entering.
- Dormancy is turned off on A (`raft_enable_dormant_tablets` off or `enable_history_cutoff_propagation` on): every dormant tablet wakes. Turned off on B, B lists every tablet in its responses and refuses new dormant requests.

Removals are sent to B in the next heartbeat. When every tablet toward B wakes, A queues no removals, which only a B that comes back could ack: it drops its changes toward B and starts a new session. It sends nothing more to B until a tablet enters again, and B drops the tablets it confirmed when a heartbeat brings a new session, before it applies the heartbeat. A builds the proxy to B from the tablet config each time a tablet enters, so a B back under the same uuid at another address gets the next heartbeat. On B, any accepted UpdateConsensus without `dormant` ends dormancy, and so does a term change or an election. Ending it removes the tablet from B's set, and B reports a confirmed tablet in its next response. So a leader that never sends another heartbeat, such as one that restarted and leads nothing, leaves no dormant tablets on B, only their wake reports until its next heartbeat. B learns that the leader restarted from a new instance seqno, and forgets the tablets it confirmed for the old instance.

### Periodic leader work

With `enable_history_cutoff_propagation` on, `PreparePeerRequest` also proposes history cutoff ops, which a dormant leader never runs. For now the two features are mutually exclusive: while that flag is on, the tserver's dormant manager is disabled, the same as with `raft_enable_dormant_tablets` off, so its tablets wake, neither enter dormancy nor accept it. Masters use an unsupported manager, which never enables dormancy. Supporting both is a follow-up. Dormancy is disabled the same way while `enable_multi_raft_heartbeat_batcher` is on: batched heartbeat responses never enter dormancy, and the batcher is removed anyway.

## Compatibility

Nothing is persisted. For now the `dormant` flag in `ConsensusRequestPB` and the `NodeHeartbeat` RPC are controlled by the runtime gflag `raft_enable_dormant_tablets` (default off). An older follower ignores the unknown field and never replies `dormant`, so a leader that sends the flag too early only loses the optimization. The plan replaces the gflag with an AutoFlag of class `kLocalVolatile`, then removes `MultiRaftHeartbeatBatcher`, `MultiRaftUpdateConsensus` and their flags.

## Test plan

`dormant_raft-test`, on RF3 MiniClusters except where noted: in-process tservers let a test read the dormant managers, tablet peers and MVCC directly and cut connectivity between servers.

- Idle tablets enter: every (tablet, follower) pair becomes dormant, stays dormant, and keeps its leader and term past several lease durations. The leader keeps the leader lease and serves strong reads.
- A write wakes the tablet, is readable, and the tablet re-enters.
- Follower safe time keeps advancing with wall time on a dormant follower.
- Leadership transfer of every dormant tablet. Writes work and the tablets re-enter.
- Leader tserver shutdown, after every leader moved to it: new leaders are elected within twice the maximum election timeout and a second, writes work, and everything re-enters after a restart. The servers that moved their leaders withhold elections for those tablets, so the other follower needs their votes, and one of them may refuse it once (#41362).
- Leader tserver restarted at once, faster than the election timeout: it leads nothing, so it sends no node heartbeat, and the followers elect new leaders within the same bound.
- Leader tserver partitioned: the other two elect new leaders and accept writes. After healing, the old leader steps down and everything re-enters.
- Follower tserver restart: the leaders see a new instance seqno and wake their tablets toward it. Tablets led by the other tservers keep their leaders and terms, and re-enter.
- Follower tserver partitioned for longer than the election timeout: the leaders wake their tablets toward it and stop heartbeating it, while the tablets stay dormant toward the other follower. After healing, they re-enter, still with the same leaders.
- Minority partition on RF5: the old leaders and one follower are cut off and the majority elects new leaders, which write. The cut-off follower's safe time stays below the new leaders' writes.
- A tablet without a lease on RF5: its replicas on three followers are shut down. The node heartbeats to the fourth follower keep advancing the other tablets' safe time, and the tablet is woken and does not re-enter.
- A step-down delayed after it stored its leases: the lease the leader reads does not grow while dormant acks keep arriving.
- WAL sync: with a long `interval_durable_wal_write_ms`, the WAL of a dormant follower is synced within the interval, without waking the tablet.
- Quiescent tablets turned on at runtime while tablets are dormant: every replica becomes quiescent.
- A follower that entered while the other one was partitioned: once the partitioned one catches up, every replica becomes quiescent.
- The node heartbeat failure tests below run with 6 s leases in sanitizer builds, whose RPCs are slower, and TSAN doubles the heartbeat interval: H is 4500 ms and P 1000 ms in TSAN, 2250 ms and 500 ms in ASAN.
- Lost NodeHeartbeat responses (test flag, never two in a row), without writes: every pair stays dormant.
- Lost NodeHeartbeat responses with writes (never two in a row): no tablet changes leader, writes and reads work, and everything is dormant again once responses get through.
- NodeHeartbeat requests rejected, or delayed past the timeout, on every tserver while UpdateConsensus works (test flags): every leader keeps at least a quarter of its lease, no tablet changes leader, no tablet re-enters toward a follower during the back-off that started when its leader woke the tablets toward it, and everything is dormant again once node heartbeats work.
- The same with rejected requests across a re-entry after the back-off, where the leader adds each tablet 700 ms after its entering UpdateConsensus came back, with a 1 s Raft heartbeat interval so that no other UpdateConsensus renews the lease meanwhile: the leases still keep a quarter.
- Dormant longer than a lowered `follower_unavailable_considered_failed_sec`, then a write: no follower is evicted.
- Writes racing with entering: concurrent writers with a short `raft_dormant_idle_ms`, while follower safe time is polled and must not go back. Leaders stay, every write is readable, and the MVCC checks in debug builds catch a safe time that passes an op.
- A flapping link: the link between the leaders' tserver and one follower is cut and healed every 1 to 2 s for a minute under writes. Each cut is shorter than the election timeout, so no tablet changes leader, every write is readable, and follower safe time never goes back.
- Tablets that enter together share node heartbeats: with 48 tablets led by one tserver, turning dormancy off and on three times, the leader sends each follower at most the timer's ticks and two heartbeats a period while the tablets re-enter.
- Config change on a dormant tablet: removing a follower clears its dormant entry and writes work.
- Turning `raft_enable_dormant_tablets` off, or `enable_history_cutoff_propagation` on, at runtime wakes every dormant tablet without leader changes, and restoring the flag lets them re-enter.
- With `enable_history_cutoff_propagation`, no tablet becomes dormant.


## Plan

1. Benchmark (`idle_raft_load-itest`), done. It also gives the A/B.
2. Prototype of this design behind `raft_enable_dormant_tablets`. Same benchmark: 2.6% of a core per tserver instead of 35%, 2.2k voluntary context switches/s instead of 31.7k, no UpdateConsensus, no leader changes.
3. The tests in [Test plan](#test-plan), done. `idle_raft_load-itest` also measures the time to drain one tserver's leaders with the leader blacklist, as a rolling restart does, since dormant tablets have to wake before they hand over leadership. On a 16 vCPU host (release, 1000 replicas per tserver), the 333 leaders of one tserver moved off in 4.0 s with dormancy on and off alike. The flapping link test cut the link 20 times in a minute with no leader changes.
4. An AutoFlag of class `kLocalVolatile` instead of the gflag. Then remove `MultiRaftHeartbeatBatcher`.
5. Follow-up: support `enable_history_cutoff_propagation`.
6. Follow-up: wake a follower tablet's safe time waiters off the node heartbeat thread.

## Possible further improvements

These are larger changes, worth making only if the current design turns out not to be enough.

- One timer per leader tserver. Each dormant follower tablet's failure detector fires once per election timeout, about 240 times a second per tserver in the benchmark. One timer per leader tserver could replace those firings, starting the tablets' detectors only when that leader's node heartbeats stop.
- Safe time and lease pulling. Each node heartbeat still does a few cheap operations per tablet: it copies the follower's set and raises every tablet's lease watermarks on the leader, and stores every tablet's safe time on the follower. Instead, a node heartbeat would store the follower safe time once in the leader's grant, and each tablet would read it from there, with its waiters woken off the heartbeat thread. On the leader, a tablet would read its lease from a per-follower ack record instead of each ack raising its watermarks. Together they make node heartbeats without tablet lists possible: a per-leader record holds the lease and the tablets that decline it, each tablet reads its lease from there, and a heartbeat costs the same for any number of tablets.

## Open questions

- Name. "Quiescent tablets" (`docdb-quiescent-tablets.md`) already means the WAL marker mode. That mode starts after 24 hours idle, while this one starts after seconds.
- `raft_dormant_idle_ms`: entering costs one UpdateConsensus round, plus a share of the node heartbeats sent for entries, at most two a period per follower, each walking the whole set. So a short idle period is cheap. But a tablet with one write every few seconds would switch modes all the time.
- Observability: the number of dormant tablets as leader and as follower, the NodeHeartbeat rate, and the dormant state per peer on the consensus status page.
