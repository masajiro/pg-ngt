# AGENTS.md

> This file is for AI agents integrating or using pg-ngt as a product.
> Humans: start with README.md.

pg-ngt is a PostgreSQL access method (`ngt`) that serves NGT approximate
nearest-neighbor search over pgvector `vector` columns. The NGT engine runs
inside the PostgreSQL server process; the Python, Node.js, and Go packages
are thin clients and never embed NGT. Everything is distributed as GitHub
Release assets: there is no PyPI package and no npm registry package.

## Install order (server side)

1. PostgreSQL 18 (bundles are built against the PG 18 server ABI).
2. pgvector (the extension indexes the `vector` type).
3. The bundle `pg-ngt-<VERSION>-pg18-<os>-<arch>.tar.gz` contains `lib/`
   and `share/` under one top-level directory. Merge them into the
   PostgreSQL installation prefix (write access required), e.g.:

       tar -xzf pg-ngt-<VERSION>-pg18-linux-x86_64.tar.gz \
           --strip-components=1 -C /usr/lib/postgresql/18

4. In the target database: `CREATE EXTENSION vector; CREATE EXTENSION pg_ngt;`

Bundles published so far: linux-x86_64 and linux-aarch64. No macOS,
Windows, or PostgreSQL 19 bundles exist; other platforms build from
source (README.md).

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
    `pending_registrations`, `incremental_refreshes`; many more exist —
    the full field dictionary is in README.md); execute is revoked
    from PUBLIC.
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

## Clients

- Python: pure wheel `pg_ngt-<VERSION>-py3-none-any.whl`.

      pip install "pg-ngt[psycopg] @ https://github.com/masajiro/pg-ngt/releases/download/v<VERSION>/pg_ngt-<VERSION>-py3-none-any.whl"

  Exports: `create_extensions`, `create_index`, `cache_stats`,
  `clear_cache`, `publish_snapshot`, `drop_snapshot`, `gc_snapshots`,
  `ServerExtensionNotInstalled`. Python >= 3.10; depends on pgvector
  from PyPI; the `[psycopg]` extra adds psycopg[binary].
- Node.js: tarball `pg-ngt-<VERSION>.tgz`
  (`npm install <tarball URL>`); helpers over `pg` with pgvector types,
  TypeScript declarations included.
- Go: module `github.com/masajiro/pg-ngt/go`, archived as
  `pg-ngt-go-<VERSION>.tar.gz`; version pins use `go/v<VERSION>` tags
  (published from version 0.1.0 onward).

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

## Non-facts (do not assume)

- No PyPI or npm registry package; no macOS, Windows, or PostgreSQL 19
  bundles; no Go `go/v0.0.0` tag.
- The clients never link NGT; all ANN computation happens in the
  PostgreSQL server.
