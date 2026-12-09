# AGENTS.md

> This file is for AI agents integrating or using pg-ngt as a product.
> Humans: start with README.md.

pg-ngt is a PostgreSQL access method (`ngt`) that serves NGT approximate
nearest-neighbor search over pgvector `vector` columns. The NGT engine runs
inside the PostgreSQL server process; the Python, Node.js, and Go packages
are thin clients and never embed NGT. Everything is distributed as GitHub
Release assets: there is no PyPI package and no npm registry package.
This file is the detailed technical reference — engine behavior,
constraints, diagnostics, verification scope, and error signatures.
README.md stays the user-facing introduction; docs/architecture.md holds
the design rationale.

## Install order (server side)

1. PostgreSQL 18 (bundles are built against the PG 18 server ABI).
2. pgvector. The extension indexes the `vector` type and its `<->`,
   `<=>`, and `<+>` operators; L1 (`<+>`) exists since pgvector 0.5.0,
   which is therefore the minimum for the L1 operator class. Verified
   with pgvector v0.8.7; other pgvector versions are untested.
3. The bundle `pg-ngt-<VERSION>-pg18-<os>-<arch>.tar.gz` contains `lib/`
   and `share/` under one top-level directory. Merge them into the
   PostgreSQL installation prefix (write access required), e.g.:

       tar -xzf pg-ngt-<VERSION>-pg18-linux-x86_64.tar.gz \
           --strip-components=1 -C /usr/lib/postgresql/18

4. In the target database: `CREATE EXTENSION vector; CREATE EXTENSION pg_ngt;`

Bundles published so far: linux-x86_64 and linux-aarch64. No macOS,
Windows, or PostgreSQL 19 bundles exist; other platforms build from
source (README.md).

A minimal end-to-end check after installation:

    CREATE TABLE items (embedding vector(3));
    INSERT INTO items VALUES ('[1,2,3]');
    CREATE INDEX items_ngt ON items USING ngt (embedding vector_l2_ops);
    SET enable_seqscan = off;
    SELECT embedding FROM items ORDER BY embedding <-> '[1,2,3]' LIMIT 1;

For a full worked example — `EXPLAIN (ANALYZE, BUFFERS)` plans, cosine
and L1 operator classes, `ngt_cache_stats()`, and snapshots — see the
"SQL usage example" section of README.md.

## Integrity

Every release ships `sha256sums.txt` covering all assets. The git tag,
the extension version (`pg_ngt.control` `default_version`), and every
asset file name carry the same version.

## SQL surface

- Index:

      CREATE INDEX ... USING ngt (<column> vector_l2_ops);

- Operator classes for `vector`: `vector_l2_ops` (default, `<->`),
  `vector_cosine_ops` (`<=>`), `vector_l1_ops` (`<+>`). The distance
  operators come from pgvector.
- Functions:
  - `ngt_cache_stats() RETURNS jsonb` — per-backend counters (e.g.
    `cached_vectors`, `builds`, `native_build_calls`,
    `pending_registrations`, `incremental_refreshes`; the full field
    dictionary is under Diagnostics below); execute is revoked from
    PUBLIC.
  - `ngt_clear_cache() RETURNS void`
  - `ngt_publish_snapshot(regclass) RETURNS jsonb`,
    `ngt_drop_snapshot(regclass) RETURNS integer`,
    `ngt_gc_snapshots() RETURNS jsonb` — derived disk snapshots;
    execute is revoked from PUBLIC.
- Settings (`SHOW` / `SET`, all session-settable):
  - `ngt.search_candidates` (integer)
  - `ngt.max_scan_vectors` (integer; `0` = no cap, the default)
  - `ngt.epsilon` (real, 0.0-10.0, default 0.1)
  - `ngt.cache_entries` (integer, 0-32, default 2; idle graphs per backend)
  - `ngt.max_candidates` (integer, 1-1000000, default 10000)
  - `ngt.iterative_scan` (boolean, default on)
  - `ngt.distance_mode` (enum: `sql` default, or `native` — NGT's own
    result distances, which may differ by floating-point rounding)
  - `ngt.use_snapshots` (boolean)
  - `ngt.snapshot_gc_interval` (integer seconds; `0` disables timed sweeps)

Update path: `ALTER EXTENSION pg_ngt UPDATE TO '<version>';` applies the
shipped update script. Update scripts published so far are no-ops (the
SQL surface is unchanged since 0.0.0), so existing indexes and published
snapshots remain valid.

## Hard constraints

- `vector(n)` columns support 1–2,000 dimensions.
- Persistent heap tables only. UNLOGGED / TEMP tables, parallel
  build, parallel scan, `CREATE INDEX CONCURRENTLY`, and NGT index
  scans on standbys are unsupported.
- Only the three `vector` operator classes listed above; no
  `halfvec` / `sparsevec` / `bit`, no custom operator classes.
- Inner product is deliberately not exposed: an index with
  `vector_ip_ops` (`<#>`) is rejected at index-build time because
  NGT's float inner product falls back to L2 and would not behave as
  MIPS maximization.
- Zero-norm (all-zero) vectors with `vector_cosine_ops`: cosine is
  undefined for the zero vector; NGT graph construction can silently
  drop zero-norm rows (nondeterministically), and a zero-norm query
  vector returns 0 rows. Use `vector_l2_ops` / `vector_l1_ops` for
  such data (they handle zero-norm vectors exactly).

## Engine behavior

- Vectors and TIDs are stored in PostgreSQL index pages, and page updates
  use Generic WAL. Index maintenance covers INSERT and UPDATE; NULL values
  are not indexed, and VACUUM invalidates stale references.
- The NGT graph and the ID → TID mapping are cached per backend
  (connection) and reused for searches against the same index. Caches are
  managed using the update generation, VACUUM generation, append position,
  and snapshot-area identity tags recorded in WAL. C++ exceptions are
  caught inside the NGT bridge layer; reference counting and
  memory-context teardown release caches safely.
- Registration is incremental: a build runs before a search whenever even
  one unapplied registration exists, over the list of unbuilt IDs (builds
  are not skipped when the live count and maximum ID are unchanged, e.g.
  same-count additions or low-ID reuse). Calls outside NGT graph
  construction are bounded to at most 64, with cancellation checked
  between calls; the base batch is 512 objects, widening with larger
  additions. A failed graph is discarded.
- Deletion handling reads only the unprocessed deletion position log:
  deletion flags, the log, and the update generation are published in the
  same Generic WAL record and processed with per-connection read positions
  and a position-to-ID reverse map. The whole maximum-ID range is never
  re-scanned. On an unused graph, VACUUM removes obsolete objects with
  NGT's `remove()`, and freed IDs are reused with `insert()`.
- Graphs in use are never mutated or freed; a new generation is built
  separately when needed. REINDEX, configuration changes, and
  snapshot-area replacement rebuild.
- Searches never take a table-wide ShareLock. Saved records are rechecked
  right before a candidate is returned, and the page pin is held until row
  delivery; VACUUM waits for the pin with a cleanup lock. Row visibility,
  HOT chain handling, and WHERE conditions remain PostgreSQL's
  responsibility.
- Deduplication never allocates an array sized to the maximum ID: up to
  16 entries use a fixed area, and only beyond that a hash set of seen
  candidate IDs is created. No full-vector copy for distance recomputation
  is kept; the cache holds only the NGT graph, row references, and
  position information.
- When results run short, the candidate count is doubled and the search
  retried with deduplication; late-arriving candidates closer than an
  already-returned distance are dropped to preserve ascending order.
  Distance handling is selected with `ngt.distance_mode`: the default
  `sql` computes SQL distances with a single-candidate reuse buffer;
  `native` uses NGT's result distances directly in candidate order.
- An administrator can persist the graph to disk ahead of time
  (`ngt_publish_snapshot()`). After a different connection or a restart,
  the saved graph and ID mapping are loaded and only the deltas from the
  deletion log and new registrations are applied. Missing, corrupt, or
  incompatible save files fall back to building from the PostgreSQL
  records. If a newer generation is already published, an older publish
  request does not overwrite it.
- Stale save files are collected automatically. On DDL completion and on
  extension use, old physical generations, configurations, dropped
  objects, and leftovers from interrupted creation are examined; targets
  whose load, publish, or DDL operations conflict are skipped without
  waiting and retried next time.

## Operational limitations

- Graph memory is not shared between connections: saved graphs reuse
  build results but are not mmap-shared. Each connection needs memory for
  file loading/validation and for its private graph; if nothing is
  published or the published files do not match, a full build runs.
  Automatic background building and saving are not implemented.
- Deletion handling performs a position binary search and record checks
  for K unprocessed events (typically O(K log R), where R is the
  reverse-map entry count). Repairing NGT after mass deletions and
  occasional reverse-map compaction can be expensive; VACUUM's scan of
  saved pages is still required.
- The reverse map keeps 12 bytes per entry (position/ID) as extra
  metadata; it is compacted when, for example, deleted entries exceed
  half. The deletion log is retained for old readers, and recycling of
  the log pages themselves is not implemented — REINDEX is currently the
  collection path.
- ID reuse dampens high-water growth but does not immediately shrink the
  mapping or NGT's allocated space; after a large shrink, disable
  saved-graph use temporarily, clear the cache, and rebuild/republish.
- VACUUM waits for page pins held by returned candidates: long-lived
  cursors can delay VACUUM of their pages, though they do not occupy the
  metapage while waiting. VACUUM only invalidates; it does not reclaim
  page capacity — use REINDEX to reclaim space.
- Candidates are capped by `ngt.max_candidates`. WHERE conditions,
  invisible rows, and search misses can return fewer rows than LIMIT;
  because late-arriving closer candidates are dropped, this is not exact
  nearest-neighbor search.
- There are no fixed object-count limits: with `ngt.max_scan_vectors=0`
  (default) no additional count guard is applied — NGT's ID
  representation, PostgreSQL's allocation limits, and actual memory/disk
  capacity remain as constraints. When a count guard is configured
  explicitly, it applies to the number of non-invalidated index records,
  not to visible rows; updates and rollbacks that accumulate dead records
  require VACUUM. The `ngt.cache_entries` cap applies to unused graphs
  and never frees graphs in use.
- No hard byte limit on NGT memory is implemented; `work_mem` does not
  constrain it. Watch connection count, dimensionality, and cached graph
  count.
- While a build batch or a single native search is running, cancellation
  checks may be delayed until it returns. The first search after a bulk
  `INSERT` applies pending registrations within that search statement and
  can exceed a session-configured `statement_timeout` — raise it when
  bulk loading (see Error signatures).
- Even with WAL, no comprehensive crash, replication, or backup
  compatibility guarantee is made yet. Installing the extension requires
  server administration privileges. The on-disk format may still change;
  future updates may require index rebuilds.

## Diagnostics

`ngt_cache_stats()` reports per-connection counters; execute is revoked
from PUBLIC, and diagnostic counts are not restricted to RLS-permitted
rows, so by default only the extension owner and superusers can call it —
grant EXECUTE only to roles that need it. `ngt_clear_cache()` touches
only the current connection's cache.

- Cache state: `cached_graphs` / `cached_vectors` / `active_graphs` show
  the currently held state; `cached_pg_bytes` / `cached_mapping_bytes` /
  `cached_reverse_bytes` / `cached_reverse_entries` are the
  PostgreSQL-side cache, mapping, and reverse-map sizes in bytes
  (reverse entries may include deleted positions before compaction);
  `cached_vectors` is the live NGT object count, `cached_max_id` the
  maximum ID in the held graph, and `cached_id_slots` the sum of
  per-graph ID high-water marks (with sparse IDs the object count and
  the maximum ID do not match); `pending_registrations` is the number of
  unbuilt registrations (0 for a cleanly published cache).
- Activity: `builds` counts full builds, `hits` reuses,
  `incremental_refreshes` updates that applied deletions/additions,
  `searches` / `expansions` are searches and iterative scans,
  `native_build_calls` counts successful NGT build calls,
  `vector_fetches` counts candidates fetched from NGT for SQL distances,
  and `native_removals` / `id_reuses` count successful removals and ID
  reuses (completed calls count even if the whole cache update later
  fails or is discarded). `max_candidates` controls candidates per
  search; it is not a limit on the objects registered in the graph.
- Deletion log: `delete_log_events` / `delete_log_pages` are the
  processed deletion events and log pages; `delete_record_checks` counts
  target-record checks during deletion handling.
- Dedup: `seen_last_ids` / `seen_last_bytes` are the dedup set size and
  requested size of the most recent search, `seen_last_max_id` that
  graph's maximum ID, `seen_peak_bytes` the largest observed request,
  and `seen_hash_promotions` the number of switches to the hash set.
  Sizes cover the fixed area plus the hash body/buckets; memory-context
  allocation rounding, transient growth peaks, and NGT memory are not
  included. Nested searches report the last observed set, not totals
  across all scans.
- Snapshots: `snapshot_loads` is the number of adopted saved graphs,
  `snapshot_failures` the loads that failed validation/restore, and
  `snapshot_publications` the successful publish requests. Completed
  loads count even when a later delta update fails; a missing file or an
  unreadable CURRENT is treated as unpublished, so not every rejection
  lands in `failures`. With the same generation, `snapshot_loads` grows
  while `builds` and `native_build_calls` do not; old saved graphs may
  need build calls for additions.
- Collection: `snapshot_gc_runs`, `snapshot_gc_keys_removed`,
  `snapshot_gc_versions_removed`, `snapshot_gc_temporary_files_removed`,
  `snapshot_gc_databases_removed`, `snapshot_gc_skipped`, and
  `snapshot_gc_errors` are per-connection totals of completed collection
  runs. `skipped` includes lock conflicts as well as unknown content and
  unclassifiable areas, and is not a count of distinct targets; deletion
  failures are logged, counted in `errors`, and retried on the next run.

All statistics are for the current connection only; NGT's native memory
and shared_buffers are not included.

## Clients

- Python: pure wheel `pg_ngt-<VERSION>-py3-none-any.whl`.

      pip install "pg-ngt[psycopg] @ https://github.com/masajiro/pg-ngt/releases/download/v<VERSION>/pg_ngt-<VERSION>-py3-none-any.whl"

  Exports: `create_extensions`, `create_index`, `cache_stats`,
  `clear_cache`, `publish_snapshot`, `drop_snapshot`, `gc_snapshots`,
  `ServerExtensionNotInstalled`. Python >= 3.10; depends on pgvector
  from PyPI; the `[psycopg]` extra adds psycopg[binary].
- Node.js: tarball `pg-ngt-<VERSION>.tgz`
  (`npm install <tarball URL>`); helpers over `pg` with pgvector types,
  TypeScript declarations included. Exports: `registerTypes`,
  `createExtensions`, `createIndex`, `publishSnapshot`, `dropSnapshot`,
  `gcSnapshots`, `cacheStats`, `clearCache`, `toSql`,
  `ServerExtensionNotInstalled`.
- Go: module `github.com/masajiro/pg-ngt/go`, archived as
  `pg-ngt-go-<VERSION>.tar.gz`; version pins use `go/v<VERSION>` tags
  (published from version 0.1.0 onward). Exports: `RegisterTypes`,
  `CreateExtensions`, `CreateIndex`, `PublishSnapshot`, `DropSnapshot`,
  `GCSnapshots`, `CacheStats`, `ClearCache` (with `IndexOptions`,
  `SnapshotInfo`, `GCStats`, `Stats` types).

## Troubleshooting

Symptom-first map for search integration problems. The mechanisms are in
Engine behavior and Operational limitations; exact error texts are in
Error signatures below.

| Symptom | Likely cause | What to do |
| --- | --- | --- |
| The planner does not use the NGT index | The operator does not match the index's operator class (e.g. `<=>` against a `vector_l2_ops` index), or the planner prefers a sequential scan (e.g. a tiny table) | Check with `EXPLAIN (ANALYZE, BUFFERS)` and `SET LOCAL enable_seqscan = off` (the README "SQL usage example" shows both) and align the operator with the operator class |
| A search returns fewer rows than LIMIT | Candidate counts are bounded (`ngt.search_candidates`, capped by `ngt.max_candidates`); WHERE conditions, invisible rows, and search misses shrink the result further, and late-arriving closer candidates are dropped | Raise `ngt.search_candidates` / `ngt.max_candidates`, over-fetch and filter client-side, or keep `ngt.iterative_scan` on; this is approximate search, not exact NN (Operational limitations) |
| Zero rows, or rows silently missing, with `vector_cosine_ops` | Zero-norm (all-zero) vectors: cosine is undefined for them, NGT graph construction can silently drop them, and a zero-norm query vector returns 0 rows | Use `vector_l2_ops` / `vector_l1_ops` for such data (Hard constraints) |
| `canceling statement due to statement timeout` on the first search after a bulk `INSERT` | Pending registrations are built inside that search statement | Raise `statement_timeout` for the session (Error signatures) |

## Error signatures

- `ServerExtensionNotInstalled` (Python client): the server does not
  have the extension loaded. Install the bundle and run
  `CREATE EXTENSION vector; CREATE EXTENSION pg_ngt;`.
- `ERROR:  canceling statement due to statement timeout` during the
  first search after a bulk `INSERT`: pending vectors are refreshed
  inside that search statement. Large batches (tens of thousands of
  rows) or slow machines can exceed a session-configured
  `statement_timeout` (e.g. 10 s; PostgreSQL's default is 0, i.e. no
  limit); raise it for the session, e.g. `SET statement_timeout='120s';`.
- Building from source against an LLVM-enabled server (Debian/PGDG
  packages) with no clang installed fails in PGXS bitcode steps: pass
  `with_llvm=no` to `make` (README.md).
- `pip install pg-ngt` fails: the package is not on PyPI. Install from
  the GitHub Release URL shown above.

## Verification scope

Verified on ARM64 with NGT v2.9.2 / PostgreSQL 18.6 / pgvector v0.8.7
(verification toolchain: Go 1.27.4): the native unit test and SQL
regression tests; cache / incremental-update / concurrent-update /
VACUUM / HOT / cancellation / post-crash WAL recovery tests;
HNSW/NGT coexistence on the same column, cache invalidation on DROP,
and RLS combined with iterative search; identical PostgreSQL-side cache
capacity at 3 and 2,000 dimensions; `native` skipping candidate
fetch/recompute; cosine/L1 opclass build, search, and plans, distances
and ordering in both SQL/native modes, reloading distance-recording
snapshots, and build-time rejection of inner-product opclasses via
`amvalidate`.

Scale and storage: building 18,000 objects with no fixed count limit
and incrementally updating to 40,000 and 80,000 (additions of
1 / 512 / 513 objects resulted in 1 / 1 / 2 build calls; larger
additions widen the bound up to 64 calls); low-ID reuse, builds where
count and max ID are unchanged, sparse IDs, additions after deleting
everything, stale snapshots, in-use graph protection, and failures mid
delete/add; deletion logs (1 record check out of 6,000 objects,
multi-connection read positions, multi-page logs, log/data
interleaving, reverse-map compaction, deletion-log WAL recovery);
dedup at maximum ID 64 and 20,000 (64 bytes for one result), hash
switching, rescans, mid-search errors, cursors, and sparse-ID release;
snapshot operations (cross-connection loads with zero full builds,
deletion/addition deltas and ID reuse, sparse/empty graphs from older
snapshots, CRC-corruption and missing-file fallback, reference release
on publish failure, permissions, concurrent publish/load/drop,
post-crash WAL recovery); automatic collection (triggers from normal
searches and DDL, uncommitted CREATE, rolled-back DROP, skipping on
load/publish locks, leftovers from killing a publishing backend, server
restart, DROP INDEX/TABLE/DATABASE, protection of unknown content and
symlinks, permissions).

Clients: Python verified with local wheel installation via pip, unit
tests, and a real server (type registration, NGT paths, identifier
quoting, transactions, snapshot reuse, CREATE EXTENSION on a fresh
database); Node.js with 18 unit tests, TypeScript (ESM/CommonJS) type
checks, tarball installation into a separate directory, and a real
server; Go with 19 unit tests, go vet, a consumer build via local
replace, a real server, and context cancellation. A fresh install of
the current version, a fresh install pinned to 0.0.0, and the
0.0.0 → 0.1.0 `ALTER EXTENSION UPDATE` path (all three operator
classes, searches, cache statistics, and the collection event trigger)
and repairing a format-3 test metapage via REINDEX without misusing it
as format 5 are verified.

Not verified: building and operating 10 million real records; old
binaries' on-disk formats (the 0.0.0 → 0.1.0 SQL update script is a
verified no-op, but this is not a full old-binary compatibility test).
This is not a comprehensive guarantee for production operation,
performance, or replication.

## Non-facts (do not assume)

- No PyPI or npm registry package; no macOS, Windows, or PostgreSQL 19
  bundles; no Go `go/v0.0.0` tag.
- The clients never link NGT; all ANN computation happens in the
  PostgreSQL server.
