# pg_ngt — NGT indexes for PostgreSQL

A prototype PostgreSQL extension that adds NGT approximate nearest-neighbor search to pgvector's `vector` type.
It neither copies nor ports pgvector's build, search, or storage code; it only uses the public header, the `vector` type, operators, and distance functions.
NGT's existing C++ implementation is statically linked, while the integration with PostgreSQL and the storage handling are original code.

**Experimental. Not a finished product for production use or for performance evaluation.**

Using pg-ngt from an AI coding agent? Start with [AGENTS.md](AGENTS.md): the machine-oriented integration facts (install order, exact API names, error signatures).

## Quick start

The shortest working path, from the release assets on the [Releases](https://github.com/masajiro/pg-ngt/releases) page. PostgreSQL 18 and pgvector must already be installed; the 0.0.0 bundles cover Linux x86_64 and aarch64 (other platforms build from source — see "Building the server extension" below).

1. Merge the server bundle into the PostgreSQL installation prefix (write access required):

   ```sh
   tar -xzf pg-ngt-0.0.0-pg18-linux-x86_64.tar.gz \
       --strip-components=1 -C /usr/lib/postgresql/18
   ```

2. Enable both extensions in the target database:

   ```sql
   CREATE EXTENSION vector;
   CREATE EXTENSION pg_ngt;
   ```

3. Build an index and search it:

   ```sql
   CREATE TABLE items (id bigint PRIMARY KEY, embedding vector(3));
   INSERT INTO items VALUES (1, '[1,2,3]'), (2, '[4,5,6]'), (3, '[1,2,4]');

   CREATE INDEX items_ngt_idx ON items
   USING ngt (embedding vector_l2_ops);

   SELECT id, embedding <-> '[1,2,3]' AS distance
   FROM items ORDER BY embedding <-> '[1,2,3]' LIMIT 2;
   ```

4. (Optional) Use the same server from your application through a client library:

   ```sh
   pip install "pg-ngt[psycopg] @ https://github.com/masajiro/pg-ngt/releases/download/v0.0.0/pg_ngt-0.0.0-py3-none-any.whl"
   ```

   The Python, Node.js, and Go sections below cover the full client APIs.

Everything below this section is reference material: implementation status and limitations, the client APIs, the server build instructions, and the full SQL surface including snapshots. Design notes are in [docs/](docs/).

## Current implementation (0.0.0)

- Targets PostgreSQL 18 on Linux/GCC. The initial verification environment is ARM64.
- `vector(n)` with 1–2,000 dimensions. Three distance types: L2, cosine, and L1 (see "Distance types and operator classes" below).
- `CREATE INDEX ... USING ngt` and `ORDER BY embedding <-> query LIMIT k` (cosine `<=>` and L1 `<+>` work the same way).
- Index maintenance for INSERT / UPDATE, exclusion of NULLs, and invalidation of stale references by VACUUM.
- Vectors and TIDs are stored in PostgreSQL index pages; page updates use Generic WAL.
- The NGT graph/tree and the ID → TID mapping are cached per backend (connection) and reused for searches against the same index.
- **An administrator can persist the graph to disk ahead of time.** After a different connection or a restart, the saved graph and ID mapping are loaded and only the deltas from the deletion log and new registrations are applied. Missing, corrupt, or incompatible save files fall back to building from the PostgreSQL records.
- **Stale save files are collected automatically.** On DDL completion and on extension use, old physical generations, configurations, dropped objects, and leftovers from interrupted creation are examined. Targets whose load, publish, or DDL operations conflict are skipped without waiting and retried next time.
- Caches are managed using the update generation, VACUUM generation, append position, and snapshot-area identity tags recorded in WAL.
- **Live object count, maximum ID, and unbuilt IDs are tracked separately.** On an unused graph, VACUUM removes objects it considers obsolete with NGT's `remove()`, and freed IDs are reused with `insert()`.
- **Deletion handling reads only the unprocessed deletion position log.** Deletion flags, the log, and the update generation are published in the same Generic WAL record and processed with per-connection read positions and a position-to-ID reverse map. The whole maximum-ID range is never re-scanned.
- `createIndex()` runs over the list of unbuilt IDs. Builds are not skipped even when the live count and maximum ID are unchanged, such as for same-count additions or low-ID reuse.
- Graphs in use are never mutated or freed; a new generation is built separately when needed. REINDEX, configuration changes, and snapshot-area replacement rebuild.
- **Searches never take a table-wide ShareLock.** Saved records are rechecked right before a candidate is returned, and the page pin is held until row delivery; VACUUM waits for the pin with a cleanup lock.
- Row visibility, HOT chain handling, and WHERE conditions remain PostgreSQL's responsibility.
- When results run short, the candidate count is doubled and the search retried with deduplication; late-arriving candidates closer than an already-returned distance are dropped to preserve ascending order.
- **Deduplication never allocates an array sized to the maximum ID.** Up to 16 entries use a fixed area; only beyond that is a hash set of seen candidate IDs created. Per-search zero initialization and working memory do not scale with the registered object count.
- **No full-vector copy for distance recomputation is kept.** The cache holds only the NGT graph, row references, and position information.
- Distance handling is selected with `ngt.distance_mode`. The default `sql` computes SQL distances with a single-candidate reuse buffer; `native` uses NGT's result distances directly in candidate order.
- C++ exceptions are caught inside the NGT bridge layer; reference counting and memory-context teardown release caches safely.
- Calls outside NGT graph construction are bounded to at most 64, with cancellation checked between calls. The base batch is 512 objects, widening with larger additions. Rather than accumulating 512 objects, a build runs before a search whenever even one unapplied registration exists. A failed graph is discarded.
- `ngt_cache_stats()` and `ngt_clear_cache()` inspect and clear the current connection's cache.

### Important limitations

- **Graph memory is not shared between connections.** Saved graphs reuse build results; they are not mmap-shared. Each connection needs memory for file loading/validation and for its private graph. If nothing is published or the published files do not match, a full build runs. Automatic background building and saving are not implemented.
- Deletion handling performs a position binary search and record checks for K unprocessed events (typically O(K log R), where R is the reverse-map entry count). Repairing NGT after mass deletions and occasional reverse-map compaction can be expensive. VACUUM's scan of saved pages is still required.
- A reverse map of 12 bytes per entry (position/ID) is kept as extra metadata. This increases allocated capacity but adds no full vector copy. The reverse map is compacted when, for example, deleted entries exceed half.
- The deletion log is retained for old readers. Recycling of the log pages themselves is not implemented; REINDEX is currently the collection path. A connection's initial build must skip stale log pages.
- ID reuse dampens high-water growth but does not immediately shrink the mapping or NGT's allocated space. After a large shrink, disable saved-graph use temporarily, clear the cache, and rebuild/republish (see below).
- VACUUM waits for page pins held by returned candidates. Long-lived cursors can delay VACUUM of their pages, though they do not occupy the metapage while waiting.
- Candidates are capped by `ngt.max_candidates`. WHERE conditions, invisible rows, and search misses can return fewer rows than LIMIT. Because late-arriving closer candidates are dropped, this is not exact nearest-neighbor search.
- **The fixed 10,000 / 1,000,000 object limits are gone.** With `ngt.max_scan_vectors=0` (default) no additional count guard is applied. NGT's ID representation, PostgreSQL's allocation limits, and actual memory/disk capacity remain as constraints.
- When a count guard is configured explicitly, it applies to the number of non-invalidated index records, not to visible rows. Updates and rollbacks that accumulate dead records require VACUUM. The cache-entry cap applies to unused graphs and never frees graphs in use.
- **No hard byte limit on NGT memory is implemented.** `work_mem` does not constrain it. Watch connection count, dimensionality, and cached graph count.
- While a build batch or a single native search is running, cancellation checks may be delayed until it returns.
- The first search after a bulk `INSERT` applies the pending registrations within that search statement. Tens of thousands of rows, or a slow machine, can exceed a `statement_timeout` configured for the session (the PostgreSQL default is 0, i.e. no limit); when bulk loading, raise it for the session, e.g. `SET statement_timeout = '120s'`.
- Persistent heap tables only. UNLOGGED / TEMP tables, parallel build, parallel scan, and CREATE INDEX CONCURRENTLY are unsupported.
- NGT index scans on standbys are unsupported. Cache invalidation and row-reference reuse during WAL replay, and recovery conflicts, need separate work.
- VACUUM only invalidates; it does not reclaim page capacity. Use REINDEX to reclaim space.
- Other distances, halfvec / sparsevec / bit, and custom operator classes are unsupported.
- Even with WAL, no comprehensive crash, replication, or backup compatibility guarantee is made yet.
- Installing the extension requires server administration privileges.
- The prototype's on-disk format may still change; future updates may require index rebuilds.

## Using from Python (pip)

Using the same isolation model as pgvector-python, you can **install the Python client with pip**.
The server-side pgvector / pg_ngt extensions are required separately. pip neither connects to your server nor modifies extension installation directories.
The Python distribution is named `pg-ngt` and the import name is **`pgngt`**, avoiding a name clash with the server-side `pg_ngt.so`.

To install from a locally built wheel, including the driver:

```sh
pip install './dist/pg_ngt-0.0.0-py3-none-any.whl[psycopg]'
```

Nothing has been uploaded to PyPI. If it is published in the future, the name will be `pip install 'pg-ngt[psycopg]'`.
Build the Python distribution locally with `python -m build` (requires the development `build` package).
The wheel / Python sdist are client-only; they neither bundle nor compile PostgreSQL itself or the native extension.
The server build instructions below apply when using the server sources in this repository.

```python
import psycopg
from pgvector import Vector
from pgngt import create_extensions, create_index
from pgngt.psycopg import register_vector

with psycopg.connect("postgresql://localhost/mydb") as conn:
    # Run once by an administrator; verifies the server files are installed, then CREATE EXTENSION
    create_extensions(conn)
    register_vector(conn)
    conn.execute("CREATE TABLE items (id integer, embedding vector(3))")
    conn.execute("INSERT INTO items VALUES (%s, %s)", (1, Vector([1, 2, 3])))
    create_index(conn, table="items", column="embedding", name="items_ngt_idx")
    query = Vector([1, 2, 3])
    rows = conn.execute(
        "SELECT id FROM items ORDER BY embedding <-> %s LIMIT %s", (query, 10)
    ).fetchall()
```

Regular application connections only need type registration and search SQL. Helpers for snapshot operations and diagnostics are also provided.
Helpers never commit / roll back / close your connection, and never bypass server privileges.
See [python/README.md](python/README.md) for details and the API.

## Using from Node.js / TypeScript (npm)

A client for Node.js built on `pg` and the existing pgvector-node is also provided.
It targets **Node.js 22.12 or later** and supports ES modules / CommonJS as well as TypeScript type definitions.
The server extension is required separately, as with Python. Nothing has been published to the npm registry.

```sh
npm install pg ./dist/pg-ngt-0.0.0.tgz
```

```javascript
import pg from 'pg';
import { createExtensions, registerTypes, toSql, createIndex } from 'pg-ngt';

const client = new pg.Client({ connectionString: 'postgresql://localhost/mydb' });
await client.connect();
try {
  await createExtensions(client); // Run once by an administrator; server files must be installed beforehand
  await registerTypes(client);
  await client.query('CREATE TABLE items (id integer PRIMARY KEY, embedding vector(3))');
  await client.query('INSERT INTO items VALUES ($1, $2::vector)', [1, toSql([1, 2, 3])]);
  await createIndex(client, { table: 'items', column: 'embedding', name: 'items_ngt_idx' });
  const result = await client.query(
    'SELECT id FROM items ORDER BY embedding <-> $1::vector LIMIT $2',
    [toSql([1, 2, 3]), 10],
  );
  console.log(result.rows);
} finally {
  await client.end();
}
```

Under CommonJS the same functions are available via `require('pg-ngt')`.
Pass a connected `Client` or an acquired `PoolClient` to the helpers; a `Pool` itself is not accepted.
They never connect, end, release, BEGIN/COMMIT/ROLLBACK, or retry implicitly, and never bypass server privileges.
Besides creation and search, `publishSnapshot` / `dropSnapshot` / `gcSnapshots` / `cacheStats` / `clearCache` are available.
See [javascript/README.md](javascript/README.md) for the API, pools, JSON integer precision, and local build steps.

## Using from Go (pgx v5)

For Go 1.25+, a client built on `pgx v5` and the existing pgvector-go is provided.
The module path is **`github.com/masajiro/pg-ngt/go`**, resolved by the Go module proxy from this repository;
version-pinned use requires a `go/`-prefixed tag such as `go/v0.1.0` (added from the first release on).
For the local sources or an extracted distribution archive, point `replace` at them instead.

```sh
go mod edit -require=github.com/masajiro/pg-ngt/go@v0.0.0
go mod edit -replace=github.com/masajiro/pg-ngt/go=/absolute/path/to/pg-ngt/go
```

Add the import to your code and run `go mod tidy` to resolve the dependency.
Example against a connected `*pgx.Conn`:

```go
import (
    "context"
    "github.com/masajiro/pg-ngt/go"
    "github.com/jackc/pgx/v5"
)

func setupIndex(ctx context.Context, conn *pgx.Conn) error {
    if err := pgngt.RegisterTypes(ctx, conn); err != nil { return err }
    return pgngt.CreateIndex(ctx, conn, pgngt.IndexOptions{
        Table: pgx.Identifier{"items"}, Column: "embedding", Name: "items_ngt_idx",
    })
}
```

Bind vectors to ordinary SQL with `pgvector.NewVector([]float32{...})`.
The server extension is required separately, and the administrator-facing `CreateExtensions` only runs CREATE EXTENSION.
`PublishSnapshot` / `DropSnapshot` / `GCSnapshots` / `CacheStats` / `ClearCache` are also available.
Connections, transactions, and pools are managed by the caller; when using a pool, pass `acquired.Conn()`.
JSON counters are received losslessly as `uint64` or `json.Number`.

The source archive can be generated with `python3 scripts/package-go.py` as `dist/pg-ngt-go-0.0.0.tar.gz`.
It is not a Go module proxy artifact nor an offline dependency bundle.
See [go/README.md](go/README.md) for usage, context, pools, and local development steps.

## Building the server extension

Requires PostgreSQL 18 with its development files, an installed pgvector, GCC/G++, CMake, Git, and Make.
NGT is fetched pinned to the v2.9.2 commit. QG / QBG are out of the initial scope, and the machine-specific `-march=native` is disabled.
The static library is built with PIC and with LTO disabled for distribution and link stability. Upstream sources are not modified.

```sh
bash scripts/build-ngt.sh
make PG_CONFIG=/path/to/postgresql18/bin/pg_config
make PG_CONFIG=/path/to/postgresql18/bin/pg_config install
```

Write access to the installation directories is required. For a system-wide install, ask your administrator.
If the pgvector public headers live elsewhere, pass `PGVECTOR_INCLUDE=/path/to/headers`.
Servers built with LLVM/JIT enabled (the Debian and PGDG packages) make PGXS
emit clang bitcode during `make`/`make install`; when clang is not installed,
pass `with_llvm=no` to `make`. The extension ships no bitcode, so nothing else
changes.

### Development environment without sudo (Ubuntu/Linux)

```sh
bash scripts/bootstrap-dev.sh
make PG_CONFIG="$PWD/.deps/pgsql/bin/pg_config"
make PG_CONFIG="$PWD/.deps/pgsql/bin/pg_config" install
```

This builds and installs PostgreSQL and pgvector under `.deps/` without touching the system PostgreSQL.
It downloads and unpacks the bison / flex Ubuntu packages as needed but does not install them into the system.
The first run requires network access and build time.

## SQL usage example

```sql
CREATE EXTENSION vector;
CREATE EXTENSION pg_ngt;

CREATE TABLE items (
    id bigint PRIMARY KEY,
    title text,
    embedding vector(3)
);

INSERT INTO items VALUES
    (1, 'Product A', '[1,2,3]'),
    (2, 'Product B', '[4,5,6]'),
    (3, 'Product C', '[1,2,4]');

CREATE INDEX items_ngt_idx ON items
USING ngt (embedding vector_l2_ops)
WITH (edge_size_for_creation = 10);

SELECT id, title, embedding <-> '[1,2,3]' AS distance
FROM items ORDER BY embedding <-> '[1,2,3]' LIMIT 2;
```

The planner's cost model is a rough estimate tuned for warm caches; it does not yet account accurately for the initial build cost.
To inspect the NGT scan path on a small table, temporarily apply the following.

### Distance types and operator classes (0.0.0)

The opclass chooses the distance function, and the NGT metric matching that function is used for graph build and search.
The distance kind is not stored in the metapage; it is derived from the opclass every time, so an update that keeps the storage format needs no REINDEX.

| opclass | Operator | SQL distance function | NGT metric |
| --- | --- | --- | --- |
| `vector_l2_ops` (default) | `<->` | `l2_distance` | L2 (Euclidean) |
| `vector_cosine_ops` | `<=>` | `cosine_distance` | Cosine (`\|1−cos\|`, same value as pgvector) |
| `vector_l1_ops` | `<+>` | `l1_distance` | L1 (Manhattan) |

```sql
CREATE INDEX items_cosine_idx ON items
USING ngt (embedding vector_cosine_ops);

SELECT id FROM items ORDER BY embedding <=> '[1,2,3]' LIMIT 2;
```

- One index only serves the operators of its own opclass. Searching with `<=>` requires a `vector_cosine_ops` index.
- Multiple indexes with different distances can be created on the same column. Each index has an independent NGT graph and snapshot area.
- Saved graphs (snapshots) also record the distance kind; a load whose opclass does not match is rejected and rebuilt.
- **Note on zero-norm (all-zero) vectors with cosine**: cosine distance is mathematically undefined for the zero vector, and pgvector's SQL function also returns NaN. NGT's graph construction can silently drop zero-norm rows, which can drop nearby rows from results as well (which rows survive is nondeterministic per build). A zero-norm query vector returns 0 rows. This behavior is kept by default so that ann-benchmarks and similar benchmark runs are not interrupted. For data containing zero-norm vectors, use L2 / L1 or exclude them beforehand. L2 and L1 handle zero-norm vectors exactly.

**Deliberately excluded distances** (the support functions exist, but they are not allowed because they would misbehave):

- **Inner product (`vector_ip_ops`, `<#>`)**: NGT v2.9.2's InnerProduct/DotProduct for float objects falls back to L2 as the actual graph search, so it does not behave as inner-product maximization. Exposing it as MIPS would return wrong results.
- **Hamming / Jaccard / SparseJaccard**: these take binary or sparse representations, not the float `vector` type.
- **Poincare / Lorentz**: pgvector has no corresponding SQL distance functions or operators.
- **Angle / NormalizedAngle / NormalizedCosine / NormalizedL2**: monotonic transforms of cosine/L2 with identical ordering, hence redundant. The normalized variants normalize the stored objects and lose the original vectors. Angle's return scale (radians) differs from pgvector.

```sql
BEGIN;
SET LOCAL enable_seqscan = off;
EXPLAIN (ANALYZE, BUFFERS)
SELECT * FROM items ORDER BY embedding <-> '[1,2,3]' LIMIT 2;
COMMIT;
```

If HNSW / IVFFlat indexes exist on the same column, the planner may prefer them.
For comparison tests, use separate tables or create one index at a time.

Search settings:

```sql
SET ngt.search_candidates = 100; -- candidate count, separate from the SQL LIMIT
SET ngt.epsilon = 0.1;           -- trade-off between search range and recall
SET ngt.iterative_scan = on;     -- keep searching when candidates run out (default on)
SET ngt.max_candidates = 10000;  -- candidate cap for iterative scans
SET ngt.max_scan_vectors = 0;    -- default. no additional vector-count guard
-- SET ngt.max_scan_vectors = 10000000; -- optional cap, only where needed
SET ngt.cache_entries = 2;       -- unused graphs kept per connection
SET ngt.use_snapshots = on;      -- use published snapshots for cold caches (default on)
-- SET ngt.snapshot_gc_interval = '60s'; -- admin setting. per-connection auto-collection interval (default 60s)
SET ngt.distance_mode = 'sql';   -- default. numerically consistent with SQL distance and ordering
-- SET ngt.distance_mode = 'native'; -- adopt NGT distances; skips candidate refetch/recompute

SELECT ngt_cache_stats();
SELECT ngt_clear_cache();
```

In `ngt_cache_stats()`, `builds` counts full builds, `hits` reuses, and `incremental_refreshes` updates that applied deletions/additions.
`searches` / `expansions` are searches and iterative scans; `cached_graphs` / `cached_vectors` / `active_graphs` show the currently held state. All statistics are for the current connection only.
`vector_fetches` counts candidates fetched from NGT for SQL distances; `cached_pg_bytes` / `cached_mapping_bytes` are the sizes of the PostgreSQL-side cache and mapping in bytes. NGT's native memory and shared_buffers are not included.
`native_build_calls` counts successful NGT build calls. `max_candidates` controls candidates per search; it is not a limit on the objects registered in the graph.
`native_removals` / `id_reuses` count successful removals and ID reuses. Completed calls are counted even if the whole cache update later fails or is discarded.
`delete_log_events` / `delete_log_pages` are the processed deletion events and log pages; `delete_record_checks` counts target-record checks during deletion handling.
`cached_reverse_bytes` / `cached_reverse_entries` are the reverse map's allocated size and entry count; entries may include deleted positions before compaction.
`cached_vectors` is the live NGT object count, `cached_max_id` the maximum ID in the held graph, and `cached_id_slots` the sum of per-graph ID high-water marks. With sparse IDs, the object count and the maximum ID do not match. `pending_registrations` is the number of unbuilt registrations and is 0 for a cleanly published cache.
`seen_last_ids` / `seen_last_bytes` are the dedup set size and requested size of the most recent search, `seen_last_max_id` that graph's maximum ID, `seen_peak_bytes` the largest observed request, and `seen_hash_promotions` the number of switches to the hash set. Sizes cover the fixed area plus the hash body/buckets; memory-context allocation rounding, transient growth peaks, and NGT memory are not included. Nested searches report the last observed set, not totals across all scans.
Diagnostic counts are not restricted to RLS-permitted rows, so `ngt_cache_stats()` is by default executable only by the extension owner and superusers. Grant EXECUTE only to roles that need it. `ngt_clear_cache()` only touches the current connection's cache.

### Persisting graphs to disk and reusing them

After creating an index, the extension owner or an administrator runs:

```sql
SELECT ngt_publish_snapshot('items_ngt_idx'::regclass);
-- returns generation / live_objects / max_id / directory as JSON
```

This call builds the graph if needed. Later connections then load the published files automatically.
It works with ordinary search privileges; no admin loader function needs to be called. Existing warm caches are reused as-is.
After sustained updates, an administrator should republish before delta processing balloons. Publication is not designed to run on every INSERT or search.

`ngt_publish_snapshot(regclass)` and `ngt_drop_snapshot(regclass)` revoke PUBLIC execution by default.
Even when execution is granted, the caller must own the target index (superusers are exempt).
User-specified save paths are not accepted. The destination is a server-private directory under `$PGDATA/pg_ngt_snapshots/<database_oid>/`.

What is saved: NGT's graph/tree/object files (including the original vectors) plus forward/reverse ID mappings and generation/delta read positions.
**Snapshot files therefore consume disk space in addition to the PostgreSQL index pages.** During republish, the old and new versions coexist.
It does not add a full-vector copy in PostgreSQL memory for re-ranking, but each connection's NGT graph and vector memory remains.
Loading performs a whole-file CRC32C check plus NGT restoration; the I/O and initialization scale with object count, dimensions, and graph size.

Snapshot files are an arbitrary derived cache, not the WAL-protected source of truth. The underlying data's WAL is flushed before publication,
the files are synced, and CURRENT is switched atomically. Missing files, CRC mismatches, and format/ABI incompatibilities are ignored and fall back to a full build.
The cluster identifier, timeline, index physical identity, snapshot-area tag, and build settings are validated, so REINDEX / TRUNCATE / configuration changes never adopt a different graph.
The file lifetimes of loads and drops are coordinated with locks. A SQL ROLLBACK does not restore published or dropped files.
Even if uncommitted/aborted registrations are included, row visibility is decided by PostgreSQL and excluded by later VACUUM and the deletion log.

```sql
SELECT ngt_drop_snapshot('items_ngt_idx'::regclass);
-- deletes the snapshot directories for this index OID and returns the count
-- graphs already loaded in each connection are not freed
```

Directories of stale generations from REINDEX and the like can also be removed with the function above.
Stale files are collected automatically, so manual removal before DROP is not required (see below).
Snapshots need not be part of backup truth; omit or delete them on restore. They are not a distribution format for other binaries or clusters.
A changed native adapter build stamp also requires republishing. The CRC detects accidental corruption; it is not tamper authentication.

Example: shrink the ID high-water mark after mass deletions and republish:

```sql
VACUUM items;
SET ngt.use_snapshots = off;
SELECT ngt_clear_cache();
SELECT ngt_publish_snapshot('items_ngt_idx'::regclass);
RESET ngt.use_snapshots;
```

`snapshot_loads` is the number of adopted saved graphs, `snapshot_failures` the loads that failed validation/restore, and
`snapshot_publications` the successful publish requests. All are per-connection totals; completed loads count even when a later delta update fails.
A missing file or an unreadable CURRENT is treated as unpublished, so not every rejection lands in `failures`.
With the same generation, `snapshot_loads` grows while `builds` and `native_build_calls` do not.
Old saved graphs may need build calls for additions. If a newer generation is already published, an older request does not overwrite it.

### Automatic collection of snapshot files

The extension registers the `pg_ngt_snapshot_gc` event trigger on `ddl_command_end`.
When a matching DDL such as DROP INDEX / DROP TABLE / REINDEX / ALTER INDEX completes, the snapshot destination of the current database is checked.
This also works for DDL run on other connections, and does not require a prior NGT search or `LOAD`.
Any normal DDL that fires event triggers runs collection, including by ordinary users.

Additionally, on graph acquisition (including warm caches) and on `ngt_cache_stats()` calls, collection runs per connection at a default 60-second interval.
**No dedicated worker or shared_preload_libraries is needed, but this is not a fixed-time mechanism that runs during idle periods.**
A new connection checks on its first eligible call. TRUNCATE and DROP DATABASE are outside this DDL event,
so their cleanup waits for the next eligible DDL or extension use. DROP DATABASE leftovers can be collected from another database that uses the extension.
Indexes inside other existing databases are never misjudged as "nonexistent" and deleted.

```sql
-- admin example of changing the interval (per connection)
SET ngt.snapshot_gc_interval = '120s';
-- 0 disables only the usage-based periodic checks; DDL-completion collection continues
SET ngt.snapshot_gc_interval = 0;

-- to try collection right now. superuser only
SELECT ngt_gc_snapshots();
-- returns keys_removed / versions_removed / temporary_files_removed /
-- databases_removed / skipped / errors as JSON
```

Only snapshot directories matching this extension's naming scheme and known generated files are eligible for collection.
Under the current snapshot key, the one version CURRENT points to is kept, and the other versions plus temporary CURRENT files are collected.
Keys whose physical generation, snapshot-area tag, build settings, or timeline differ from the current ones — and dropped targets — have all generated files collected.
A published version that is merely older in update generation is kept because deltas can still be applied to it. Collection is not a consistency check that re-hashes every file.

Catalog decisions are protected by locks on the target relations, and creation-lifetime and file-lifetime locks are also taken exclusively.
If any of them conflicts, the run is skipped without waiting, so loads, publishes, and uncommitted CREATE / DROP / REINDEX are never blocked.
Creation-leftover files whose locks were only released by a crash can be collected without relying on elapsed time.
Graphs already loaded into memory are not discarded by this collection.

Unknown files, nested directories, symlinks, snapshot destinations with wrong permissions, and old/invalid snapshot areas that cannot be classified are left in place on the safe side.
Skips are counted in `skipped`. File deletion failures are logged and counted in `errors`, and retried on the next run.
Collection is synchronous directory inspection and file deletion, so the burden of many snapshot keys or files remains.
It is a per-connection interval control, not a cluster-wide once-per-interval aggregation.

Collection also modifies derived files, so **a DDL ROLLBACK does not restore deleted files.**
For example, rolling back a DROP INDEX restores the SQL index, but the saved graph is rebuilt from the base data as needed.
Dropping the extension also removes the collection event trigger; delete the files remaining in the same database before uninstalling,
or use collection after reinstalling, or have an administrator remove them while the server is stopped.

`snapshot_gc_runs` and `snapshot_gc_keys_removed` / `snapshot_gc_versions_removed` /
`snapshot_gc_temporary_files_removed` / `snapshot_gc_databases_removed` / `snapshot_gc_skipped` / `snapshot_gc_errors` in
`ngt_cache_stats()` are per-connection totals of completed collection runs. `skipped` includes lock conflicts as well as unknown content and unclassifiable areas, and is not a count of distinct targets.

### Distance handling

For non-quantized NGT, candidate distances are computed from the original vectors, so no recomputation is needed to correct ANN misses.
However, `native` orders by NGT's rounding, and bit-for-bit agreement with pgvector's distance functions and their ordering is not guaranteed.
`SELECT embedding <operator> query AS distance` values are still computed by the SQL operator. If strict SQL distance ordering is required, use `sql` or re-sort the fetched results outside the query.
The QG/QBG future support plan and the distance output policy are recorded in [docs/distance-design.md](docs/distance-design.md). QG/QBG were not enabled this time.

## Testing

```sh
make PG_CONFIG="$PWD/.deps/pgsql/bin/pg_config" test-engine
bash scripts/test-local.sh
# To also verify an installed Python client against the same isolated cluster
PGNGT_TEST_PYTHON=/path/to/venv/bin/python bash scripts/test-local.sh
# To also verify the installed npm package (specify the consumer directory where it is installed)
PGNGT_TEST_NODE=/path/to/node PGNGT_NODE_PACKAGE=/path/to/consumer bash scripts/test-local.sh
# To also run the Go tests against the same isolated cluster
PGNGT_TEST_GO=/path/to/go bash scripts/test-local.sh
# To measure cold/warm caches with a small synthetic dataset
PGNGT_BENCHMARK=1 bash scripts/test-local.sh
```

Extension installation, regression tests, and additional operational tests run in an isolated temporary cluster using a locally built PostgreSQL.
It never connects to existing databases. The runtime and cluster are left under `TMPDIR` (or `/tmp` when unset), and the server stops on exit.
Because PostgreSQL running on this workspace's shared directory crashed even before the extension loaded, `.deps/pgsql` is copied to a local temporary directory by default.
The native unit test also runs a local copy of the binary, after similar crashes were observed on shared paths.
Use `PGNGT_TEST_PREFIX` to point at an existing local installation, and `PGNGT_TEST_ROOT` for the test root.

On an ARM64 environment with NGT v2.9.2 / PostgreSQL 18.6 / pgvector v0.8.7, the native unit test, SQL regression tests, and the cache / incremental-update / concurrent-update / VACUUM / HOT / cancellation / post-crash WAL recovery tests are verified.
HNSW/NGT coexistence on the same column, cache invalidation on DROP, and the combination of RLS with iterative search are also verified.
The PostgreSQL-side cache capacity being identical at 3 and 2,000 dimensions, and `native` skipping candidate fetch/recompute, are tested as well.
Cosine/L1 opclass build, search, and plans, distances and ordering in both SQL/native modes, reloading distance-recording snapshots, and the build-time rejection of inner-product opclasses via `amvalidate` are verified.
Building 18,000 objects with no fixed count limit and incrementally updating to 40,000 and 80,000 are verified: additions of 1 / 512 / 513 objects resulted in 1 / 1 / 2 build calls, and larger additions widen the bound up to 64 calls. Building and operating 10 million real records has not been verified.
Low-ID reuse, builds where count and max ID are unchanged, sparse IDs, additions after deleting everything, stale snapshots, in-use graph protection, and failures mid delete/add are tested.
After deleting 1 of 6,000 objects, the record check count being 1; multi-connection read positions; multi-page logs; log/data interleaving; reverse-map compaction; and deletion-log WAL recovery are verified.
With a maximum ID of 64 or 20,000, the dedup area for one result is 64 bytes. Switching to the hash, rescans, mid-search errors, cursors, and sparse-ID release are verified.
Snapshot loading on other connections with zero full-build calls; deletion/addition deltas, ID reuse, and sparse/empty graphs from older snapshots; recovery to full builds on CRC corruption or missing files; reference release on publish failure; permissions; concurrent publish/load/drop; and post-crash WAL recovery and reuse are verified.
For automatic collection: triggering from normal searches/DDL, uncommitted CREATE and rolled-back DROP, skipping on load/publish locks, collecting leftovers after killing a publishing backend, collection after server restart, DROP INDEX/TABLE/DATABASE, protection of unknown content and symlinks, and permissions are verified.
The Python client is verified with local wheel installation via pip, unit tests, and on a real server: type registration, NGT paths, identifier quoting, transactions, snapshot reuse, and CREATE EXTENSION on a fresh database. See `python/README.md` for Python distribution details.
The Node.js client is verified with 18 unit tests, TypeScript (ESM/CommonJS) type checks, installing the npm tarball into a separate directory, and on a real server: NGT paths, snapshot reuse, errors/transactions, permissions, and pool connections.
The Go client is verified with 19 unit tests, go vet, a consumer build using the distribution archive via local replace, and on a real server: NGT paths, snapshot reuse, errors/transactions, permissions, pool connections, and context cancellation (verification toolchain: Go 1.27.4).
A fresh install of version 0.0.0 (all three operator classes, searches, cache statistics, and the collection event trigger) and repairing a format-3 test metapage via REINDEX without misusing it as format 5 are verified. Update paths will be verified here as update scripts are added with future releases. This is not a full old-binary compatibility test.
This is not a comprehensive guarantee for production operation, performance, or replication.

## Next steps

1. Consider inter-connection memory sharing of graphs and automatic background building.
   Explicit ahead-of-time saving and activity-driven collection are implemented, but collection by a resident worker, and measured efficiency of large load/collection, remain.
2. Improve hard caps on native memory, snapshot space reclamation, and interruption of long-running work.
   Rebuild calls are capped at 64, but the existing-ID check itself and long cancellation delays within a single build remain. Ahead-of-time and background building are to be developed.
3. Advance testing and handling for standbys, backups, and diverse contention conditions.
4. Tune planner costs and compare against NGT alone and other methods at equal target recall.

Small-scale measurement results from this round are in [docs/benchmark.md](docs/benchmark.md).

For design background, see [docs/distance-design.md](docs/distance-design.md) and [docs/architecture.md](docs/architecture.md); for dependency information, see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
Newly written code is MIT licensed; the bundled NGT is Apache License 2.0. Both sets of terms are preserved.
