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

Everything below this section is reference material: how the engine behaves, its limitations, the client APIs, the server build instructions, and the full SQL surface including snapshots. The detailed behavioral and diagnostic reference for machines is [AGENTS.md](AGENTS.md); design notes are in [docs/](docs/).

## How it works

pg-ngt targets PostgreSQL 18 on Linux/GCC (initial verification on ARM64).

### Indexing and search

`CREATE INDEX ... USING ngt` builds an NGT graph over the column's vectors; the operator class (L2, cosine, or L1 — see "Distance types and operator classes" below) selects both the SQL distance and the NGT metric. A search runs `ORDER BY <column> <operator> <query> LIMIT k` through the index and returns candidates in ascending distance order. PostgreSQL stays in charge of row visibility (MVCC), HOT chains, and WHERE conditions; the index proposes candidates and rechecks each one right before delivery, so searches never take a table-wide lock.

### Caching and snapshots

Each connection caches the graph it works with and reuses it across searches, applying deletions and new registrations incrementally instead of rebuilding. An administrator can publish the graph to disk with `ngt_publish_snapshot()`; later connections load the saved graph and replay only the deltas, and missing, corrupt, or incompatible files fall back to building from the table. Old generations are collected automatically on DDL and during extension use.

### Approximate semantics

When a query needs more candidates than the first search returned, the candidate count is doubled (up to `ngt.max_candidates`) and the search is retried with deduplication. Candidate caps, WHERE filters, and invisible rows can return fewer rows than LIMIT — this is approximate nearest-neighbor search, not an exact one.

The complete behavioral specification — cache generations, deletion handling, ID reuse, locking, build batching, and the diagnostics counters — is in [AGENTS.md](AGENTS.md); the design rationale is in [docs/architecture.md](docs/architecture.md).

## Limitations

The full list, with the operational details behind each item, is in [AGENTS.md](AGENTS.md) ("Hard constraints" and "Operational limitations"). The ones most likely to matter in practice:

- **Support boundaries**: persistent heap tables only — UNLOGGED / TEMP tables, parallel build and scan, `CREATE INDEX CONCURRENTLY`, and standby scans are unsupported. `vector(n)` with 1–2,000 dimensions; only the three operator classes (no `halfvec` / `sparsevec` / `bit`, no custom opclasses, no inner product).
- **Memory**: graphs are per connection and never shared; there is no hard byte limit on NGT memory (`work_mem` does not constrain it). Watch connection count, dimensionality, and `ngt.cache_entries`.
- **Maintenance**: VACUUM invalidates stale references but does not reclaim index space — use REINDEX. The first search after a bulk `INSERT` applies pending registrations within that statement; raise `statement_timeout` when bulk loading.
- **Maturity**: no comprehensive crash, replication, or backup guarantee yet; the on-disk format may still change and require index rebuilds; installing the extension requires administrator privileges.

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

### Distance types and operator classes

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

`ngt_cache_stats()` reports per-connection counters only (cache state, activity, deletion log, dedup, snapshot, and collection totals). The complete field dictionary, including the exact meaning of every counter, is in [AGENTS.md](AGENTS.md) under "Diagnostics". Diagnostic counts are not restricted to RLS-permitted rows, so `ngt_cache_stats()` is by default executable only by the extension owner and superusers; grant EXECUTE only to roles that need it. `ngt_clear_cache()` touches only the current connection's cache.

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

The snapshot counters (`snapshot_loads` / `snapshot_failures` / `snapshot_publications`) are per-connection totals; their exact semantics are in [AGENTS.md](AGENTS.md) under "Diagnostics".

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

The collection counters (`snapshot_gc_runs`, `snapshot_gc_keys_removed`, `snapshot_gc_versions_removed`, `snapshot_gc_temporary_files_removed`, `snapshot_gc_databases_removed`, `snapshot_gc_skipped`, `snapshot_gc_errors`) are per-connection totals; their exact semantics are in [AGENTS.md](AGENTS.md) under "Diagnostics".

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

What these tests cover — and what they do not (building and operating 10 million real records, standby scans, and update paths are not yet verified; this is not a comprehensive production, performance, or old-binary-compatibility guarantee) — is listed in [AGENTS.md](AGENTS.md) under "Verification scope". Measurement results from this round are in [docs/benchmark.md](docs/benchmark.md).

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
