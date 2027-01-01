# Functional Spec: <Feature name>

<Date> · Authors: <names>

<!--
Guidance lines are in HTML comments like this one. Delete them as you fill each section.
A section that has nothing to say for this feature is dropped, not left with "N/A".
-->

**Contents**

1. Motivation and background
2. Proposal
3. Syntax and examples
4. Choosing a good value / Using it well
5. Flags
6. Upgrades and rollback
7. Interactions with other features
8. Restrictions in this phase
9. Points to confirm
10. References

## Motivation and background

<!--
Open with two sentences: what the system decides or does today, and what this feature changes.
Then three or four bolded run-in paragraphs:
-->

**What <mechanism> does.** <!-- The underlying mechanism, explained for someone who has never
read the code: what it is, what it costs, what it saves. One short paragraph. -->

**What happens today.** <!-- The current behavior, exactly. A table when it depends on a case
(key shape, object type, isolation level). -->

| Case | Behavior today |
| --- | --- |
| | |

**Where this falls short.** <!-- One concrete workload, with a generic schema and the query that
suffers, as a SQL block. Then why it suffers, then a measured number if there is one ("about
20,000 checks per second, zero useful"). Last, one sentence on other cases the same limit hits. -->

**Why not <the obvious alternative>.** <!-- The alternative a reader will ask about first
(do it automatically, change the default, a session GUC), and why it was not chosen. -->

## Proposal

<!-- One sentence that names the new knob, statement or behavior and what it controls. -->

<!-- Then the rules, one bullet each. Cover:
- how it is expressed, and whether it adds new SQL syntax or reuses an existing mechanism
- where it is set (which object or clause), and its unit or semantics
- what the special values mean (0, off, empty)
- what leaving it out does (existing objects must be unaffected, or say how they change)
- inheritance: what does and does not inherit it
- whether it can change query results or only performance -->

<!-- Then one paragraph per design choice a reviewer may question: what was rejected and why
(e.g. "not accepted in the table's own WITH clause, because ..."). Then what is out of scope as
a later extension, and how the first release ships (preview behind a flag, which release). -->

## Syntax and examples

<!-- One subsection per situation a user hits. Each opens with one sentence of rule, then a
SQL block, then any exceptions. Keep only the ones that apply; add others. -->

### <Primary object, e.g. Tables>

```sql
```

### Allowed values

| Case | Allowed values | Default when not set |
| --- | --- | --- |
| | | |

<!-- Explain any gap in the allowed range in one sentence of why. -->

### Existing objects

<!-- How an existing object gets the setting (ALTER ..., recreate), and whether that rewrites it. -->

### Secondary indexes

### Partitioned tables

<!-- Does a value on the parent reach partitions created later? Partitions attached with
ATTACH PARTITION? -->

### Copying a definition

<!-- CREATE TABLE ... (LIKE ... INCLUDING ...), and CREATE TABLE ... AS if relevant. -->

### Seeing the setting

<!-- Every place a user can see it: \d, \d+, pg_indexes / pg_get_*def(), ysql_dump (each dump
mode), system views. Show \d+ output. Say how an object without the setting prints. -->

## Choosing a good value

<!-- Rename to "Using <feature> well" when there is no value to choose.
Open with the rule in one sentence ("Set N to ..."), then the reason behind the rule.
Then numbered steps a user can follow on their own workload. -->

1.
2.

**Worked example**, for <generic schema>:

| Query pattern | <What determines fit> | Works with <value>? |
| --- | --- | --- |
| | | |

<!-- One or two sentences reading the table: which value, and when another would be better. -->

**Trade-offs of <a larger value / turning it on>.**

-

**Checking the result.** <!-- Metrics, EXPLAIN (ANALYZE, DIST) fields, or logs that show
whether it helps, and what reading means "change it". -->

## Flags

<!-- Name the new flag(s): process (tserver/master), default, runtime or restart, and the name
the user sees in error messages if different. Say who sets it (operator, per cluster) and what
cannot set it (session, database). -->

| Flag state | Behavior |
| --- | --- |
| Off (default) | |
| On | |
| Turned off after being on | |

<!-- What to know before turning it off, and per-node consistency. Upgrade behavior goes under
Upgrades and rollback. -->

**Moving a schema between clusters.** <!-- What happens when the destination has the flag off
or an older release. -->

| Operation, with the flag off at the destination | Result |
| --- | --- |
| Backup restore, database clone | |
| Replay of a ysql_dump file with ysqlsh -f | |
| xCluster automatic DDL replication | |
| Restore into a release without the feature | |

<!-- Then: with the flag on at both ends, does the setting travel through ysql_dump, backup and
restore, PITR, clone, xCluster (each mode)? -->

**Existing flags that interact.**

| Flag | Default | Effect |
| --- | --- | --- |
| | | |

## Upgrades and rollback

<!--
Keep this section whenever the feature writes data or catalog entries an older release can't
read, adds syntax, or is gated by an AutoFlag. Drop it only when an older release sees nothing
different, and then say so in one sentence under Proposal.
Open with the rule in one sentence: from which point in an upgrade the feature can be used, and
whether a cluster that has used it can still roll back. Then the reason: the AutoFlag and its
class, or the new on-disk, catalog or wire format.
-->

| Upgrade phase | Can it be used? | What the user sees |
| --- | --- | --- |
| Rolling upgrade under way (mixed versions) | | |
| All nodes upgraded, not finalized (rollback still possible) | | |
| Finalized | | |
| YSQL major upgrade in progress | | |

**Before finalizing.** <!-- If it can't be used yet, what a user who tries gets: an error (quote
it), a statement accepted with no effect, or behavior that starts later without a word. Name the
AutoFlag and its class (kLocalVolatile, kLocalPersisted, kExternal). For kLocalVolatile, say
whether turning it on early in the monitoring phase is supported. For kExternal, say whether both
xCluster universes must be finalized first. If it can be used, say why that is safe. -->

**Rolling back after using it.** <!-- What the older release does with objects or data that used
the feature: ignores the setting, rejects the object, misreads the data, or fails to start. If a
rollback is unsafe once the feature is used, say what stops a user from getting there (the
feature refuses until finalize) rather than leaving it to a runbook. -->

**After finalizing.** <!-- Only a restore or an export and import gets back to the old release.
Say whether a backup or ysql_dump taken after using the feature loads there, by pointing to
Moving a schema between clusters rather than repeating it. -->

**Objects and data from before the upgrade.** <!-- Whether they pick up the new behavior, keep
the old one, or need a rewrite (ALTER, recreate). Whether old files differ from newly flushed and
compacted ones until a full compaction, and what that means for the user. -->

## Interactions with other features

<!--
Open with one sentence naming the interactions that matter most. Then one row for each feature
whose behavior, results or limits change when both are in use, or that a reader will ask about.
Drop rows that don't apply and add others. Where Flags or Restrictions already covers a feature,
point there instead of repeating it.
-->

| Feature | Behavior with <feature> |
| --- | --- |
| xCluster (each mode, including automatic DDL replication) | |
| CDC and logical replication | |
| Backup and restore, PITR, clone | |
| Tablet splitting (automatic and manual) | |
| Tablespaces, geo-partitioning, read replicas | |
| Table rewrites (ALTER TABLE, TRUNCATE, REINDEX) | |
| Concurrent DDL, online index backfill | |
| Isolation levels and follower reads | |
| YSQL Connection Manager | |

<!-- Then a run-in paragraph for each interaction that needs more than a table cell: which
setting wins when two features disagree, and whether turning the other feature on later changes
this one. -->

## Restrictions in this phase

| Area | Phase 1 behavior |
| --- | --- |
| Changing the value in place | |
| Colocated tables and tablegroups | |
| Other relation kinds (temp tables, materialized views, ybgin/vector indexes) | |
| YCQL | |

<!-- Then run-in paragraphs for lifecycle rules: what drops or replaces the setting silently,
and which schema changes (ALTER TYPE, TRUNCATE, REINDEX, rewrites) keep it. -->

**Planned for later phases:** <!-- one sentence listing them. -->

## Points to confirm

<!-- Every behavior still open in review, or that the sources do not state. One bullet each,
bolded topic first, then the question. Never fill a gap with a guess elsewhere in the spec. -->

- **<Topic>.**

## References

- <Intent doc>
- <Engineering spec>
- <Design / review threads>
- <GitHub issue tracking the project>
- <Issues or docs behind today's behavior>
