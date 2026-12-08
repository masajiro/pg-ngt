# pg_ngt 0.0.0 architecture

This is independently authored PostgreSQL integration code, not a port of
pgvector's ANN/storage implementation. The installed pgvector public type header
and SQL distance functions are dependencies. NGT is used as the native engine.

## Distances and operator classes

The operator class selects the metric: `vector_l2_ops` (default, `<->`),
`vector_cosine_ops` (`<=>`) and `vector_l1_ops` (`<+>`). The metric is derived
from the opclass's support function on every cache acquire
(`pgngt_supported_family` maps the pgvector function name to an engine code)
and is not duplicated into the metapage, because an opclass is immutable per
relfilenode; an update that keeps the storage format needs no REINDEX. The engine accepts only
codes with well-defined pgvector counterparts; NGT's float InnerProduct/DotProduct
modes internally fall back to L2 graph semantics and are therefore rejected at
build time, as are all non-float or non-monotone-compatible metrics
(Hamming, Jaccard, binary/sparse inputs, Poincare/Lorentz, Angle and the
object-normalizing variants). Snapshot map headers record the metric
(snapshot format 2) and reject loads whose code differs from the opclass
derivation; directory-name grammar is unchanged so the collector still removes
older-format leftovers.

## Persistent storage

Block 0 is a versioned metapage containing the dimension, published append
block/offset, mutation generation, VACUUM generation and a random 128-bit
storage-incarnation tag, deletion-log head/tail/offset and deletion sequence
(storage format 5). Subsequent pages have a typed special area identifying data
or deletion-log pages. Data records contain a heap TID, flags and a detoasted
pgvector datum. Records are packed into pages. Log pages form an append-only
linked list of immutable data block/offset deletion events.

Generic WAL logs initialization, appends, and atomically publishes a data page's
invalidation flags, deletion events, log linkage and metapage generations. At
most four buffers participate (meta, data, current/previous log tail, new tail).

Appenders serialize their metapage/data-page updates on the metapage lock. Heap MVCC is
authoritative: an aborted insert may leave an index record, which is not visible
as a live heap row and can be invalidated by a later VACUUM. This is not a custom
transaction rollback of the NGT graph.

VACUUM marks dead references before PostgreSQL can reuse their heap positions.
Dead index storage is not compacted in this prototype. REINDEX rebuilds it.

## Backend native graph cache

Each backend caches native NGT graphs and ID mappings, keyed by index OID,
physical storage locator/incarnation, dimension, graph options and generations.
Relcache invalidations request validation, not automatic graph destruction.
Catalog checks retire dropped/replaced indexes; ordinary VACUUM statistics
updates alone do not retire a graph. The incarnation is always checked before
borrowing, including in-place TRUNCATE paths. A map stores each
object's TID, index block and line-pointer offset. It holds no vector pointer or
second full vector dataset. For this platform the entry is 12 bytes, reduced
from the former 24-byte entry with a vector pointer.
An additional sorted reverse array stores record block/offset -> native ID,
12 bytes per item. It contains no vector payload. Removed items are marked id=0;
when the array is sufficiently large and more than half obsolete, it is compacted
and its allocation can shrink. High-water forward/native allocations remain.

Unchanged generations reuse the graph. If the graph has no active users, the
integration reconciles removals after VACUUM, reads the published suffix and asks
NGT to construct its new objects. The existing graph is not reconstructed.
The native library may still inspect its repository to identify unindexed IDs.

Storage replacement or option changes require a different cache. A compatible
published snapshot may supply it; otherwise a full build is required.
Active graphs are immutable: if a newer query needs a changed generation while
an older cursor references the old one, it gets a separate graph. Scan-context
callbacks release references on completion, rescans and errors. Idle graphs are
LRU-bounded by `ngt.cache_entries`; active graphs cannot be evicted. Failed native
construction or incremental refresh destroys the incomplete graph.

Cold builds read a captured append block/offset, not all records that happen to
arrive during the scan. An in-flight VACUUM may invalidate copied records;
candidate revalidation below handles them safely even before its generation
update becomes visible. Graphs are not shared across backends. Explicitly
published disk snapshots can be reused, as described below.

## Optional derived disk snapshots

`ngt_publish_snapshot(regclass)` explicitly acquires/builds a current backend
graph, keeps it referenced and immutable, flushes preceding source WAL, and saves
the native graph/tree/object repository using upstream NGT serializers. The
bridge owns the output streams and enables write/flush/close exceptions: upstream
saveIndex does not enable them, and checksums alone cannot detect an output that
was already truncated by a failed save. Payload formats remain entirely upstream;
the bridge only orchestrates the existing serializers with checked streams. It also
writes the forward and sorted reverse maps, live count/high water, generation,
VACUUM generation, data cursor and deletion-log cursor/sequence. No process
pointers are serialized. PostgreSQL page storage remains format 5 and is the
only WAL-authoritative index data. SQL ROLLBACK does not undo cache-file changes.

Files live below `DataDir/pg_ngt_snapshots/<database_oid>/`. The key includes
index OID, physical tablespace/relation number, random storage incarnation,
dimension, edges and WAL timeline. The map header also validates the full
locator, cluster system identifier, timeline, PostgreSQL major, byte order,
entry sizes and a native-adapter build stamp. This is a private local cache
format, not a portable interchange format or backup artifact. Rebuilding the
native adapter/archive invalidates old snapshots. WAL is flushed before save
so a crash cannot leave a durable graph ahead of its captured source updates;
timeline isolation avoids adopting divergent history after PITR/promotion.
Broad PITR/backup/promotion testing remains future work.

Each publication writes a unique staging directory, CRC32C manifest and temporary
CURRENT record. The manifest covers every generated native/map file; required
native files must be present. Files/directories are synced before an atomic
CURRENT rename and directory sync. A newer published generation is never
overwritten by an older request. Publication immediately removes the replaced
current directory. Interrupted staging, obsolete physical incarnations/options,
dropped indexes/databases and corrupt previous CURRENT records are also handled
by the activity-triggered collector (below).
Explicit `ngt_drop_snapshot` still removes that index OID's saved directories.

Two reserved advisory-key namespaces coordinate lifetimes, scoped by database
and index OID. Publishers share a staging-lifetime lock; drop takes it exclusively.
Loaders share the pointer/file-lifetime lock until all validation and native open
are complete. Publication takes that second lock exclusively only for CURRENT
switch and removal of the previous directory. Drop takes staging then pointer,
in that order. Publishers do not upgrade a shared pointer lock, avoiding a
multi-publisher upgrade deadlock. No PostgreSQL buffer content lock is held while
acquiring these file locks. Serialization/checksumming does not block readers of
the previous snapshot; explicit drop waits for all publishers and readers.

On a cold acquire, `ngt.use_snapshots=on` (default) attempts CURRENT, validates
checksums before handing native files to NGT, and checks maps/counts/dimensions,
edges, metric and other float properties and constructed-node count. A successful load assumes
ownership of the native object before any further PostgreSQL allocation. A missing,
incompatible or checksum-invalid snapshot falls back to a source build; partially
allocated maps are deleted. Cancellation/allocation failures remain normal errors,
not silently swallowed. The directory is private to the server user. CRC detects
accidental corruption, not malicious input with forged checksums; native parsing
is not an untrusted-file sandbox.

Older compatible generations are accepted. Their retained deletion-log cursor
drives authorized removals, then the data suffix supplies new registrations and
pending-ID construction. Existing candidate revalidation and MVCC still protect
rows even if concurrent VACUUM advanced beyond the captured generation. Native
exceptions discard the incomplete cache. Valid snapshot adoption increments
`snapshot_loads`, not full `builds`; `native_build_calls` records only additional
construction, if any. `snapshot_failures` counts failed validation/open attempts,
not missing CURRENT. Successful administrative requests increment
`snapshot_publications`, even if superseded by a newer published generation.

This reuses construction, not memory. Each backend still reads/checksums files,
allocates a private native graph/object repository and restores mapping arrays.
Checksum and deserialization passes impose size-proportional startup I/O; no
constant-time or mmap-shared loading is claimed. Native object files contain
original float vectors, so snapshots add disk usage beyond PostgreSQL pages.
Publication can temporarily require old plus new disk files. No second full
vector dataset is retained in PostgreSQL-side reranking memory.

Publish/drop functions revoke PUBLIC execution and check index ownership even
after explicit grants. Ordinary readers need no new SQL privilege to benefit
from an existing snapshot. Drop does not destroy graphs already held in memory.
Clearing a cache alone can reload the same high-water snapshot; disable snapshot
loading and clear/rebuild/re-publish to compact it after large removals.

## Activity-triggered snapshot garbage collection

Installation/upgrade registers a C `ddl_command_end` event trigger, so supported
DDL commands trigger collection even in a backend that never previously loaded
the AM. Index/table drops, REINDEX, option changes and schema cascades can leave
no-longer-usable keys, which the sweep detects from actual catalog/storage state,
not assumptions about the DDL parse tree. TRUNCATE and DROP DATABASE do not emit
this event. Graph acquisition (including warm cache reuse) and cache diagnostics
also trigger sweeps, throttled per backend by `ngt.snapshot_gc_interval` (default
60 seconds, SUSET). Zero disables timed sweeps, not DDL-triggered sweeps. The
first eligible call in a backend sweeps immediately. Explicit superuser-only
`ngt_gc_snapshots()` forces a sweep and returns per-run counters. No shared
preload setting/worker is required, but no collection happens while the cluster
is idle. Timed GC is backend-local, not a cluster-wide scheduling mechanism.

GC scans canonical keys in the current database's private snapshot directory.
It conditionally takes AccessShareLock on each relation OID before opening the
relation and checking AM, locator, metapage incarnation, dimension and options.
The lock remains held until file decisions/deletions finish. A conflicting
uncommitted CREATE/DROP/REINDEX is skipped; a missing catalog tuple alone is not
enough evidence before acquiring that lock. An unready index or unknown metapage
identity is retained conservatively. Any live source key matching the generated
path retains its valid CURRENT target regardless of an older mutation generation,
since delta replay is supported. Other versions and temporary CURRENT files are
garbage. A missing/invalid CURRENT leaves no published target to retain. A stale
physical/options/timeline key, dropped relation or no-longer-NGT OID can be
reclaimed completely. GC is not a full CRC integrity scrub of the retained version.

After the relation decision, GC conditionally takes both staging-lifetime and
pointer/file-lifetime locks exclusively, in that order. On any conflict it releases
locks and skips the key instead of waiting, preventing cross-index DDL lock-order
cycles. These are the same locks held by real publishers/loaders, so a publisher
stalled at pointer publication still protects all its files through its staging
lock. Once an abnormal backend exit releases locks, its leftover staging can be
collected immediately without an age heuristic. Native graphs already restored
into private memory are not affected by file deletion. No PostgreSQL buffer lock
is held while trying file-lifetime locks.

For other database directories missing from the catalog, GC conditionally takes
AccessExclusiveLock on that shared database object and rechecks `pg_database`
after accepting invalidations. This serializes collectors across databases and
blocks a recreated/reused database OID from admitting publishers during removal.
Only a
missing database may be collected; it never consults this database's pg_class to
classify another live database's relation OIDs. A dropped database cannot have
an active publisher while this object lock protects the missing-state decision.
Only dropped database parents are removed. A live database's empty parent is
retained, avoiding a race with a publisher about to mkdir its own key.

Automatic deletion does not recursively remove arbitrary trees. Key names must
round-trip to the adapter's canonical numeric/UUID grammar. Version names must
be generated nonces, and an entire obsolete version is preflighted for only known
regular native/map/manifest files owned by the server user. Unknown/nested files,
symlinks, unfamiliar names and non-private directories are retained. Individual
unlink/rmdir failures are counted/logged and retried on later sweeps. Cancellation
and PostgreSQL errors are not swallowed; per-sweep memory and file locks are
released on error. No deletion is rolled back with SQL: rolling back DDL can
restore an index without its disposable snapshot, which then falls back to source
construction. Extension removal also removes the event trigger, so its live DB's
remaining files require pre-uninstall removal, reinstallation or offline cleanup.

Per-run `keys_removed`, `versions_removed`, `temporary_files_removed`,
`databases_removed`, `skipped`, `errors` are returned by the administrative
function. Cache statistics expose backend totals under `snapshot_gc_*`, including
`snapshot_gc_runs`. Skips include unknown contents/identities and lock conflicts,
not unique busy objects. Sweeps inspect directory entries and source metadata,
not full native data, but synchronous deletion/metadata scanning can still be
expensive with many keys or files. Bounded/background maintenance remains future
work. This does not reclaim PostgreSQL data or deletion-log pages.

## Reusable IDs and construction state

`live_count`, `max_id` (repository high water) and `pending_ids` are distinct.
The retained mapping covers max_id, while candidate limits and the optional
count guard use live_count. Per-query seen state is sparse and does not allocate
max_id slots. Empty mapping entries denote unused IDs.

Before refreshing an idle graph, the integration reads only deletion-log events
after that cache's captured cursor/sequence. Reverse lookup identifies a mapped
native ID and only that data record is rechecked. Only PGNGT_DEAD records are removed through
NGT's remove API. SQL DELETE alone is not eligibility: an idle cache can belong
to a transaction whose old snapshot still needs the old heap version.

NGT insert chooses a free repository slot when available. The integration uses
the returned ID directly, rejects overwriting a still-valid map entry, and
records that ID as pending. Pending IDs are sorted and createIndex is called
through each pending batch's highest ID. A low reused ID is built even if both
live_count and max_id are unchanged. Each completed batch checks that its pending
IDs now have graph nodes. The temporary pending-ID context is then destroyed.

Removal-only refreshes do not call createIndex. If removal/insertion/construction
fails, the whole mutable cache is discarded. None of these private native changes
alter PostgreSQL's authoritative WAL records. Active graphs are not pruned or
reused; a changed generation gets a separate graph instead.

For K new events, lookup/record-check work is normally O(K log R), R being the
reverse-array length. It no longer scans max_id. Native graph repair costs and
occasional O(R) reverse compaction are additional. Cold caches initialize their
log cursor at the captured tail, as already-dead records were never loaded.
Events for records skipped due to a newer concurrent VACUUM are safely ignored.
ID reuse bounds
growth under steady replacement but does not shrink high-water allocations;
explicit cache clearing/rebuilding can compact them. PostgreSQL index-page space
reclamation remains a separate, unimplemented feature.

## Native search and iteration

No scan allocates a max_id-sized zeroed seen array. A fixed
16-ID array handles small result sets with no hash/context allocation. On the
17th unique processed ID it promotes to a PostgreSQL simplehash keyed by uint32
ID, allocated in a child of that scan's context. The hash contains only returned,
invisible/filtered attempted, or late-discarded candidates, not all index IDs.

Seen lookup/insertion memory is O(V), V being processed unique candidate IDs.
The inline case is bounded by 16 comparisons. Hash growth is amortized, and may
temporarily retain old/new buckets during reallocation. Candidate/result storage,
graph traversal and native graph memory are separate; not all query costs become
constant. Rescan deletes the promoted child's context before resetting the
parent. Completion and error cleanup delete it with the scan. Active cursors
retain their own deduplication state independently of later scans.

NGT initially searches for up to `ngt.search_candidates` candidates. The bridge
preserves both object IDs and NGT result distances, widening the current float
distance to double without pretending to increase its precision.

In default `sql` mode, only selected candidates are copied from NGT into one
reusable pgvector datum per scan and evaluated with the installed SQL distance
function. Cache construction passes the stored page's vector to insert(), which
copies it into NGT before releasing the page. No per-object PostgreSQL vector
allocation is retained. In `native` mode the integration uses NGT's distances
directly, with no candidate vector copy or distance recomputation.

The integration sorts that candidate set. PostgreSQL fetches heap tuples,
checks MVCC, applies filters and LIMIT. The candidate set is approximate; sorting
it does not make the search globally exact. When the executor needs more tuples,
the AM doubles the requested candidate count up to `ngt.max_candidates` or the
graph size. Seen object IDs are excluded. Late candidates closer than an already
returned distance are discarded, preserving ascending order in the selected
distance mode at a potential recall cost. Native ordering can differ slightly
from the SQL operator's ordering due to floating-point rounding. Default SQL
mode preserves the operator's semantics. A projected SQL distance expression
still evaluates the SQL operator; it is not replaced by the native result value.
Parameters and the graph reference are fixed for that scan.

The current storage format is 5 (typed pages and the deletion log); the
derived-snapshot format is 2 (metric in the map header) with the directory-name
grammar unchanged. Earlier development formats required a REINDEX to reach
format 5. Native graph memory, PostgreSQL's
buffer cache and persistent vector records remain distinct storage concerns.

Future QG/QBG adapters will request native exact distance output when needed and
forward those result distances, rather than retaining a PostgreSQL full-vector
copy for reranking. See `docs/distance-design.md` for scope and numerical caveats.

## TID safety without a heap ShareLock

Immediately before returning a TID, the scan reads its stored index record under
a shared buffer content lock and checks the invalidation flag and TID. It drops
the content lock but retains the buffer pin until the next tuple/rescan/end.
VACUUM first identifies removable offsets under a shared content lock and
acquires `LockBufferForCleanup` only on pages that need invalidation, so it cannot
enable heap TID reuse while PostgreSQL is fetching a referenced row. This follows
PostgreSQL's documented index locking protocol, not a pgvector implementation.

VACUUM obtains meta -> data cleanup only if ConditionalLockBufferForCleanup
succeeds immediately. On failure it releases the metapage, waits for cleanup
without it, unlocks and retries in order. No metapage lock is held while waiting
for another scan's pin. Once acquired, meta/data/log locks are held for one atomic
WAL publication. Thus no flags/log/generation publication gap is left.

Log readers copy a bounded page of events, release its lock/pin, then look up
and check data records. Holding log -> data would invert VACUUM's data -> log
order and deadlock. Native remove calls also hold no PostgreSQL buffer locks.
Ordinary inserts, updates and deletes do not require a heap-wide scan lock.
Pages without removable references, including statistics-only cleanup, do not
wait for other backends' pins.

The native wrapper never calls PostgreSQL while C++ stack objects are active.
It catches exceptions and returns an error string. PostgreSQL raises errors only
after the wrapper returns. A memory-context reset callback releases native NGT
resources when their cache entry is evicted and destroys incomplete state on
errors. Cache release callbacks do not perform catalog I/O during error cleanup.
Native construction uses an adaptive batch of at least 512 pending IDs
and large enough to bound outer calls to 64 for each full build or refresh.
This avoids quadratic ID rescanning from a fixed-size outer batch; NGT still
restarts its repository traversal each call. Interrupt checks run between calls.
The final batch is processed even with a single pending ID; 512 is not a
minimum accumulation threshold. Tests cover 1/512/513 pending IDs taking 1/1/2
calls and a 40,000-ID suffix taking 64 adaptive calls.
A large build can have longer cancellation latency. A native search itself still
cannot be interrupted until it returns. Native allocations are not limited by
`work_mem` or a hard byte budget.

`ngt.max_scan_vectors` is now an optional caller-selected count guard: default
zero disables it, and positive settings can exceed the former one-million range.
This is not unlimited hardware capacity. Native ID traversal must not wrap,
PostgreSQL allocation sizes and available memory still constrain the backend.
`ngt.max_candidates` independently controls per-query candidate retrieval, not
the number of indexed objects.

## Deliberately deferred

- Native graph memory sharing, automatic/background builds and worker-based GC.
- Reclaiming old deletion-log pages without losing slow backends' cursors.
- Hard native-memory limits and interruption within a native call.
- Reclaiming dead index storage without breaking cached block/offset identities.
- Broad recovery, backup, replication and supported-platform validation.
- Calibrated planner costs, additional vector representations (binary/sparse
  inputs would also need NGT object types other than float).

Standby scans remain explicitly unsupported: generic page WAL does not by itself
solve recovery conflict handling or the interaction between replay and cached
TIDs. Basic primary crash recovery tests are not a replication guarantee.

Tests now cover cache reuse, suffix refresh, failed refresh cleanup, active
cursors, concurrent DML/VACUUM, HOT chains, selective filters and cancellation.
They also cover reused low IDs, sparse mappings, removal-only refresh, empty
graphs, stable high water over repeated replacement, old repeatable-read
snapshots, mutable-refresh failures and a format-3 metapage/REINDEX fixture.
Deletion-log tests cover one target check out of 6000 objects, independent cache
cursors, log rollover, data/log interleaving, reverse compaction and multi-page
WAL recovery. Maintenance WAL need not be flushed by VACUUM itself; the durability
test uses a subsequent synchronous commit to flush WAL without checkpointing
data pages, then immediately stops the server.
Search-memory tests compare max_id 64/20000 with one returned ID, promote through
selective filters, verify rescan and executor-error context release, keep a
promoted cursor active across cache clearing, and retain a high-water ID after
other objects are removed. Seen state remains independent of that high water.
Snapshot tests cover native sparse/reused/empty save-open roundtrips,
write/flush failure via `/dev/full` for each native component, and SQL
adoption across backends with zero full construction, stale deletion/registration
deltas, CRC corruption and missing-file fallback, failed-publication reference
cleanup, rollback/MVCC, options/TRUNCATE/REINDEX invalidation, permissions,
concurrent publish/load/drop and WAL recovery after immediate shutdown without
checkpointing the asynchronously committed registrations saved by publication.
GC tests cover first-query and DDL automatic collection, unknown/symlink
preservation, shared loader locks and real publishers waiting for pointer locks,
publisher termination with on-disk staging left behind, uncommitted CREATE,
rolled-back DROP, options/REINDEX/TRUNCATE, index/table/database drops, explicit
GC permissions and post-restart automatic collection while preserving the live
snapshot with zero construction calls.
The implementation remains experimental, not production-certified.
