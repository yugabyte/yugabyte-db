# Vector deletion log

Status: in development, #37982. The feature lands in parts; each section below names the part that brings it, and whether that part is done.

| Part | Content | Status |
|---|---|---|
| M0 | `VectorLSMDeletionMap`, the in-memory map | Done |
| M | The deletions in the indexes of the in-memory chunks, `VectorLSM::DeletionsLookup` | Done |
| A1 | The deletion blocks of the YbHnsw file | Done |
| S | A chunk save writes its deletions, a compaction keeps the deletions of its inputs | Done |
| B2 | A compaction drops the deleted vectors, and the deletions it no longer needs | Done |
| D | The write time of a vector in its payload | Done |
| E | Hybrid time filter of the chunks, for snapshots and restores to a time | Done |
| C | DocDB produces the deletions, after the fix of #36288 | Done |
| F | Search decides candidates by their write and deletion times | Done |

## Motivation

A table created with `vector_index_store_payload` writes no vector reverse mapping: each vector carries the ybctid of its row in its payload, so search resolves rows without the mapping. Compaction of a vector index of a table with the reverse mapping drops a vector once its mapping entry is gone. Without the mapping, compaction has nothing to check a vector against, so the index grows with the number of vector updates and deletes rather than rows. Search has nothing to check a candidate against either, so once the tablet has a vector deletion it reads the row of every candidate, to reject the deleted and replaced vectors.

The deletion log gives such an index the deletions of its vectors, so compaction can drop the deleted ones, and search decides a candidate by its deletion and the time it was written at, without reading its row. An index of a table with the reverse mapping keeps no log; everything below applies to the indexes of tables without it.

## Producing deletions

Part C, done.

`PgsqlWriteOperation::FillRemovedVectorId` reads the old vector id of a row a DELETE or UPDATE removes or replaces, and sends it in `delete_vector_ids` for every table. For a table with the reverse mapping the ids become mapping tombstones, as before. For a table without it they become deletions in every vector index of the tablet without the reverse mapping (`VectorIndexesUpdater::DeleteVectors`): the list does not say which table or column the ids are from.

For the same reason the apply decides about the mapping tombstones for the whole tablet (`RaftGroupMetadata::MayHaveVectorReverseMapping`). It writes none once the tablet has tables with vectors and none of them has the reverse mapping. A table counts as one with vectors also when only its old schema packings have a vector column, since a replayed delete can be older than the drop of the column. A colocated tablet with both kinds of tables writes them for the vectors of both, and regular compactions drop the ones with no mapping behind them. The decision uses the tables of the applying tablet, so an xCluster target follows its own tables and not those of the source.

A deletion is the pair (vector id, hybrid time): the vector is not visible at that time and later. The time is the one the row removal is stored at:

- the commit time, when the intents of a transaction are applied;
- the batch hybrid time, for a non-transactional write;
- the local batch hybrid time on an xCluster target, for both of its paths. The source time could be below the cutoff of a past compaction of the target, see below. The rows keep the source times there, so the vectors inserted on a target give their chunk no `min_vector_hybrid_time`, which keeps their deletions.

A DELETE or UPDATE rolled back to a savepoint produces no deletion (#36288): the delete list carries its subtransaction, and the apply skips the lists of aborted ones. Compaction would otherwise drop the vector of a live row. Delete lists written before `vector_index_delete_list_with_subtransaction` have no subtransaction and are applied anyway; tables without the reverse mapping are not supported on such releases.

## Storage

The deletions are kept with the chunks of `VectorLSM`, so they share the flushed frontier, WAL replay, checkpoints, remote bootstrap and the hard links of a split with the vectors.

### In memory

Parts M0 and M, done.

`VectorLSM::Insert` takes deletions next to vectors (`VectorLSMInsertContext::deletions`). The index of the mutable chunk keeps them, as it keeps payloads: while it is mutable, the index wrapper holds them in a `VectorLSMDeletionMap`, which it creates with the first deletion. So every chunk answers lookups of its deletions (`VectorDeletionsReaderIf`) the same way, whether it is mutable, being saved or saved, and a chunk which received only deletions hands its index over to be saved too. A deletion is inserted without `VectorLSM::mutex_`, holding a task of the chunk, so the chunk is saved only after the insert.

The map is split into 256 shards by a multiplicative hash of the vector id, each a flat hash map behind an `rw_spinlock`, since a search looks up every candidate while more deletions are inserted. A vector is deleted only once, so the map ignores a repeated deletion, and a lookup stops at the first chunk with the deletion.

Deletions count toward the capacity of the chunk, weighted by the average memory of a deletion in the map against the memory of a vector in the index. So a chunk which receives only deletions rolls too, and a chunk with many deletions takes fewer vectors. A chunk with deletions has new data: it is flushed, and the flushed frontier does not pass it.

The `deletions` MemTracker under the tracker of the index tracks the maps.

`VectorLSM::DeletionsLookup` finds a deletion in the chunks that have deletions.

### On disk

Parts A1 for the format and S for the save, done.

A chunk save writes the deletions of the chunk into its YbHnsw file, after the blocks of the graph. A chunk which received only deletions gets a YbHnsw file without vectors. Footer flag `0x08` marks a file with deletions. Vector ids are random UUIDs (`VectorId::GenerateRandom`), so their first bits address the blocks, and no index of the blocks is kept:

- Data blocks: the first `deletion_bits` bits of the vector id give the block, `2^deletion_bits` blocks in all. The writer picks the number of bits from the number of deletions, so a block takes about `yb_hnsw_max_block_size`: about 2.7K deletions at 64 KB, 12 bits for 10M deletions. A block holds its deletions sorted by vector id, each the vector id without the bytes the block implies, followed by the 8-byte hybrid time, and is binary searched. Its size, which the footer has for every block, gives the number of entries.
- Filter blocks: the fixed-size bloom filters of the regular DB (`rocksdb::NewFixedSizeFilterPolicy`: 64 KB, 1% false positives, about 55K deletions each), addressed the same way by the first `deletion_filter_bits` bits, since nearly every lookup misses.
- A lookup reads the filter block of the vector id, and only when the filter may match, its data block.
- The blocks are read through the YbHnsw block cache, which bounds and tracks their memory. Vector ids that are not random only make blocks larger, or leave some empty.

A search creates a lookup per chunk (`VectorDeletionsReaderIf::CreateDeletionsLookup`), which takes a block on its first use and releases the blocks when the search ends, so they stay evictable between searches.

### Manifest

Part B2, done.

`VectorLSMChunkPB` records two hybrid times used by compaction: `min_vector_hybrid_time`, the smallest time a vector of the chunk was written at, from the write times DocDB inserts the vectors with (`VectorLSMInsertContext::min_vector_hybrid_time`); and `deletions_applied_hybrid_time`, the time at or below which no deleted vector is left in the chunk: the higher of the cutoff of the compaction that wrote it and the lowest such time of its inputs with vectors. 0 means unknown, which counts as a chunk that could hold any vector; a chunk without vectors, also a compaction output that keeps only deletions, has the invalid hybrid time, above any deletion.

## Compaction

Parts S and B2, done.

A compaction collects the deletions of its inputs that it keeps, see below, into one list sorted by vector id. Its first output index takes them in that form (`SetSortedDeletions`), without the hash map of the inserted deletions, before the merge, so its `deletions` MemTracker tracks them meanwhile. That chunk gets a file without vectors when it has none.

### The cutoff

A compaction removes the vectors deleted at or below its cutoff, `VectorLSMOptions::deletions_cutoff`, which comes from `IndexContext::DeletionsCutoff`: the history cutoff of the tablet, kept at or below `Tablet::SafeTimeBelowRunningTransactions`, the safe time below the start of every transaction not applied yet. So every deletion at or below the cutoff, and every vector write at or below it, is already in the index. It is `kMin`, which removes nothing:

- until the transactions of the tablet are loaded;
- while the index is being backfilled, since a backfill inserts the vectors of the rows it read later than their deletions.

Only the deletions saved with their chunks count. The deletions not saved yet could still be lost from the WAL, see `wait_frontier_durable`, so the cutoff stays below the earliest of them.

### Removing vectors

A vector of an input chunk is dropped when the saved deletions of any chunk have its deletion at or below the cutoff.

### Keeping deletions

A deletion (V, T) of an input chunk is written to the output chunks while it can still matter:

- T is above the cutoff, so the vector stays and the deletion is needed later;
- or another chunk could still hold V: a chunk which has a vector written at or below T (`min_vector_hybrid_time <= T`) and from which no compaction removed the deletions at T (`deletions_applied_hybrid_time < T`). The mutable chunk counts as such a chunk while it has vectors.

Otherwise the deletion is dropped with its vector, or after it.

### Reads below the cutoff

A search at a time below the cutoff of a past compaction would miss the vectors the compaction removed, while their rows are visible at that time. The retention policy refuses to register such reads, but it keeps the cutoff only in memory, and the regular DB frontier does not have the cutoffs of vector index compactions. So, as a regular DB compaction does, a vector index compaction merges its cutoff into the largest frontier of its output chunks (`VectorLSMOptions::compaction_frontier`), and the flushed frontier of the index keeps the highest. `Tablet::Open` seeds the retention policy once, with the highest cutoff of the regular DB and the vector indexes it opened. An index instantiated later is still to be backfilled, so it has no past compaction to seed: a new index, or one `TabletVectorIndexes::CreateSkippedIndexes` instantiates, the index a PITR restore resurrects before the schema with its column (#33276), whose cutoff stayed `kMin` while it was backfilled.

## Search

Part D for the write time and F for the search, done.

The payload of every vector of such an index stores, next to the ybctid, its write time W: the hybrid time at or after which its row is visible. It is the commit time or the batch hybrid time of the write, and the backfill time for a backfilled vector.

`PgsqlVectorFilter` takes the deletions of the index (`DocVectorIndex::DeletionsLookup`) after reading the intents and before the search: an applied deletion is in the index before its intents are removed, and a compaction drops a deletion only together with its vector. Rows with intents are still decided by the intent row path. Any other candidate is visible at the read time R when W <= R and it has no deletion at or below R (`PgsqlVectorFilter::PayloadOnlyChecker`). A time is compared with the read limits as a row read would:

- in (R, local limit]: the read restarts;
- in (local limit, global limit]: the row is read. A row read restarts there for a transaction which wrote its intents at or below the local limit, and the payload has only the commit time;
- above the global limit: the write or deletion is not visible.

The row is also read when the request has a filter of its own, and while `vector_index_no_deletions_skip_filter_check` is false for every candidate, except those an in-place truncate deleted. A filter that uses only primary key columns needs no row: it is checked against the ybctid first, and a mismatch rejects the candidate in either case (`PgsqlVectorFilter::KeyFilter`, turned off by `vector_index_check_filter_by_key`). The vector deletion mark of the tablet does not make such a search set up row reads, but a tablet without the mark still searches with no filter at all, unless the table has a table tombstone visible at the read time. `vector_index_filter_read_rows` counts the rows the filter reads.

## In-place truncate

An in-place truncate of a colocated table, with `yb_enable_alter_table_rewrite` off, writes only a table tombstone: no vector deletions and no reverse mapping tombstones. This affects every vector index of the table, with or without payloads. So the table tombstone, at time T, is what tells the vectors written at or below T dead.

A search at R takes the time of the table tombstone visible at R as the row reads do, from the tombstone cache of the table or by one point read (`YQLStorageIf::GetTableTombstoneTime`), and rejects the vectors written at or below its time, by the write time in the payload, or by the time of the reverse mapping entry, which is written at the time of its vector. The times are compared with their write ids, as a row read does: the rows an `AFTER TRUNCATE` trigger inserts have the hybrid time T and higher write ids. The check comes before any row read, since the row of a truncated vector can be inserted again with another vector. The truncate is compared with write times, not with the apply order: a transaction committed before the truncate can be applied after it, and one committed after it can be applied before it.

A vector compaction reads the tombstone at the deletions cutoff and drops the vectors written at or below it (`VectorMergeFilter`). It first waits until the WAL entries of everything applied so far are durable, since a power loss could otherwise drop the truncate and bring its rows back without their vectors. The output chunks then have `min_vector` above T, from `VectorLSMMergeFilter::MinKeptVectorHybridTime`, unless a kept vector is at T. Their largest frontier records T as a history cutoff (`VectorLSMMergeFilter::HistoryCutoff`), since a read below T would miss the dropped vectors, see Reads below the cutoff.

Regular compaction keeps a table tombstone at T, which it would drop below the history cutoff, while a vector index of the table could hold a vector written at or below T: one of its chunks, mutable ones included, has `min_vector` at or below T, or a transaction which is not applied yet started at or below T (`TabletVectorIndexes::ShouldKeepTableTombstone`). A chunk with an unknown `min_vector`, e.g. written by an older release, keeps the tombstone until a compaction of the chunk runs with the tombstone at or below its deletions cutoff and knows the write time of every vector it keeps, from the payload or the reverse mapping entry. A restore needs nothing of its own: it brings back the tombstones and the rows of its time.

## Snapshots and restores

Part E, done.

The vector index storage of a transactional snapshot, and the storage a restore to a time uses, are from a later point than the regular DB, which is cut at the snapshot or restore time. `VectorLSMSetHybridTimeFilter` brings the storage to that time, at snapshot creation and at restore, without touching the chunk files, which can be hard links: it sets `hybrid_time_filter` of every chunk with a file, in a new manifest file, as the regular DB gets a hybrid time filter for its files. A chunk keeps the lowest filter it was given. At restore it runs offline with the op id stamp, before the regular DB gets the restore op id, so a crash replays both.

- Lookups ignore the deletions of the chunk above that time: the rows of the vectors they deleted are back, and a later deletion of such a vector is in another chunk. A compaction drops them from its output.
- The vectors of the chunk written after it are dead, since their rows are rolled back. Search skips them and compaction removes them, by the write time DocDB decodes from the payload (`VectorLSMOptions::write_time_extractor`). This assumes that the write time of a vector is not above the hybrid time of its row, which backfilled vectors break, see Known gaps.

The output chunks of a compaction have no hybrid time filter.

`TabletSnapshots::AllowedHistoryCutoff` keeps the history cutoff at or below the times of the scheduled snapshots, as it does for the regular DB, so no compaction removed a vector deleted after such a time.

## Rejected alternatives

- **Deletions kept by `VectorLSM` next to the index of a chunk**, a map on the mutable chunk handed to the immutable chunk until its save, and passed to `SaveToFile`. Lookups and compaction would then tell apart three places a deletion can be in. Kept in the index, as its payloads are, every chunk answers the same way, and `SaveToFile` keeps its signature.
- **A deletions file of its own per chunk**, sorted with one bloom filter over it, loaded and kept whole. 10M deletions take about 252 MB of memory that no memory tracker sees, and about 1 GB while their chunk is saved. The blocks of the YbHnsw file are read through its block cache instead, and share its checksums, versioning and file lifecycle.
- **A set of deletion files independent of the chunks**, merged on a schedule of its own. Lookups would probe fewer files, and deletions could be dropped without waiting for a compaction of the chunk that holds them. But dropping a deletion still needs the hybrid times of every chunk, and a second kind of compaction would update the manifest concurrently with the vector compactions, with its own frontier, checkpoint, split and remote bootstrap handling.
- **Dropping the storage of a vector index at the apply of an in-place truncate**, as a non-colocated truncate replaces it. Applies are not in commit order, so this keeps the vectors of a transaction committed before the truncate and applied after it, and loses those of a transaction committed after it and applied before it.
- **Truncate times kept by `VectorLSM` in its manifest**, recorded by the apply of the tombstone. It duplicates what the tombstone holds, needs bootstrap to replay a truncate until a manifest update carries it, and a restore to drop the truncates above its time.
- **Reverse mapping tombstones in the regular DB.** Regular compaction drops a tombstone with nothing behind it: right away in a post-split compaction, below the history cutoff otherwise. Keeping them would make regular compaction depend on the watermarks of every vector index of the table, and the check would be a regular DB point read per vector.

## Known gaps

Of the design as a whole, once all parts land. Setting `vector_index_no_deletions_skip_filter_check` to false makes the search read the row of every candidate again, except those rejected by their key or deleted by an in-place truncate, which works around the gaps of the search, but brings back no vector that a compaction or a hybrid time filter removed.

- The delete list does not tell tables or columns apart, so an index without the reverse mapping also gets the deletions of the other vector columns of its table and, on a colocated tablet, of the other tables. They match none of its vectors, but take capacity of its mutable chunk, memory and space in its chunk files. The list needs scoping by table and column, through the intents and xCluster, before `vector_index_store_payload` is enabled by default.
- The design does not cover xCluster targets yet. On a target the deletions are at local hybrid times, while the rows and the write times keep the source hybrid times, so a search, and a restore to a time, compare times of different clocks.
- An automatic mode xCluster target applies the rows of a colocated table before its CREATE TABLE replays (#41266). If the tablet already has only tables without the reverse mapping, but the new table has it, its deletions get no mapping tombstones, and the reverse mapping repair then restores the mappings of deleted vectors.
- The backfill insert of an online schema change overwrites a row without reading it, so it deletes no vector. An upsert does too, but upsert mode is refused on a table with an index, except for #37994.
- `yb-data-patcher` does not shift the write times and the deletion times.
- A table tombstone of an in-place truncate stays until a vector compaction drops the vectors at or below it, and a regular compaction runs after that. The truncate schedules no vector compaction, so a large old chunk can keep the tombstone for a long time. Until then every search of the table checks each candidate, which for an index without payloads is a reverse mapping read per candidate. The vectors an `AFTER TRUNCATE` trigger inserted keep the tombstone while they exist (#41689).
- The reverse mapping entries of the truncated rows stay in the regular DB until the table is dropped, since `VectorMetadataFilter` drops an entry only with its table or column. No search returns their vectors, so the cost is disk space.
- On an xCluster target a regular compaction also keeps the table tombstone while the tablet has external intents, which is most of the time while replication runs, since a transaction still to be applied can have rows below it (`TabletVectorIndexes::MinRunningHybridTime`). It also keeps it while any chunk has replicated vectors no vector compaction processed after the truncate, since their inserts leave `min_vector` unknown (`InsertOptions::source_write_times`). The searches have the same cost there.
- A table tombstone which a regular compaction dropped before the upgrade, or on a replica on an older release during a rolling upgrade, is gone, so a search still returns the vectors of the truncated rows. Such indexes have to be recreated.
- Backfilled vectors carry the hybrid time of the index, which is above their rows, so a snapshot below it, of a tablet that added the index before the snapshot, filters them out. They are lost after a restore from it, and the index has to be rebuilt.
- The vector index check does not apply the visibility rules of the search.
- Vectors written before the write time was added have none, so a search reads their rows once the tablet has vector deletions or the table a table tombstone. During a rolling upgrade a replica on an older release records no deletions. Such indexes have to be recreated.
- Older releases fail to open a YbHnsw file with deletions, footer flag `0x08`, ignore `hybrid_time_filter`, and fail to decode a payload with a write time beyond its ybctid. `vector_index_store_payload` is experimental and off by default, so no AutoFlag gates the formats; one is needed before the flag is enabled by default.
