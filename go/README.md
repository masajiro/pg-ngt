# pgngt for Go

Client-only SQL helpers for the **pg_ngt PostgreSQL extension**, using pgx v5
and pgvector-go's existing public type registration and `Vector` implementation.
No ANN/storage or vector codec implementation is copied.

## Consuming the module

Requires **Go 1.25+**, PostgreSQL 18, and server-side pgvector/pg_ngt. The module
path is **`github.com/masajiro/pg-ngt/go`**, resolved by the Go module proxy from
this repository. Version-pinned module versions use `go/`-prefixed repository
tags such as `go/v0.1.0`; the extension's own release tags (`v0.1.0`) are not
module versions for this subdirectory.

In your application's own Go module, once such a tag exists:

```sh
go get github.com/masajiro/pg-ngt/go@go/v0.1.0
```

To consume the local sources or an extracted distribution archive instead of
the proxy, use a local replacement (the required version is overridden by the
`replace` directive):

```sh
go mod edit -require=github.com/masajiro/pg-ngt/go@v0.1.0
go mod edit -replace=github.com/masajiro/pg-ngt/go=/absolute/path/to/pg-ngt/go
```

Add the imports/code below, then resolve dependencies:

```sh
GOPROXY=https://proxy.golang.org go mod tidy
```

Alternatively unpack the locally generated `dist/pg-ngt-go-0.1.0.tar.gz` and
point `replace` at its extracted `pg-ngt-go-0.1.0/` directory. This is a source
archive, **not** an offline dependency bundle.
pgx/pgvector-go dependencies still need a proxy or a prepopulated module cache.
Nothing in this module installs/starts PostgreSQL, compiles NGT, installs server
extension files or connects at import time. Managed databases must separately
support the server extension.

## Example

```go
package main

import (
    "context"
    "log"
    "time"

    "github.com/masajiro/pg-ngt/go"
    "github.com/jackc/pgx/v5"
    pgvector "github.com/pgvector/pgvector-go"
)

func run() error {
    ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
    defer cancel()
    conn, err := pgx.Connect(ctx, "postgresql://localhost/mydb")
    if err != nil { return err }
    defer conn.Close(context.Background())

    // Administrative, one-time step. Runs CREATE EXTENSION only: server files
    // must already have been installed. Does not upgrade existing extensions.
    if err := pgngt.CreateExtensions(ctx, conn); err != nil { return err }
    if err := pgngt.RegisterTypes(ctx, conn); err != nil { return err }
    if _, err := conn.Exec(ctx, "CREATE TABLE items (id integer PRIMARY KEY, embedding vector(3))"); err != nil {
        return err
    }
    if _, err := conn.Exec(ctx, "INSERT INTO items VALUES ($1, $2)", 1, pgvector.NewVector([]float32{1, 2, 3})); err != nil {
        return err
    }
    if err := pgngt.CreateIndex(ctx, conn, pgngt.IndexOptions{
        Table: pgx.Identifier{"items"}, Column: "embedding", Name: "items_ngt_idx", Edges: 12,
        // OpClass: "vector_cosine_ops" or "vector_l1_ops" selects the metric;
        // the default (empty) matches the <-> operator used below.
    }); err != nil { return err }

    var id int
    var distance float64
    query := pgvector.NewVector([]float32{1, 2, 3})
    err = conn.QueryRow(ctx, `SELECT id, embedding <-> $1 AS distance
        FROM items ORDER BY embedding <-> $1 LIMIT $2`, query, 1).Scan(&id, &distance)
    if err != nil { return err }
    log.Println(id, distance)
    return nil
}

func main() {
    if err := run(); err != nil { log.Fatal(err) }
}
```

Regular application connections only need `RegisterTypes` and ordinary query
SQL, not repeated extension/index creation. The planner can choose a sequential
scan for small tables; inspect `EXPLAIN` to verify the NGT path. NGT search is
approximate and currently supports float `vector(n)`/L2 with 1–2000 dimensions.
Broader types supported by pgvector-go do not imply broader pg_ngt index support.
Projected SQL distances still use pgvector's `<->` expression.

## Connections, transactions and pools

Helpers require a connected **`*pgx.Conn`**. This deliberately prevents passing
`*pgxpool.Pool`, where successive statements could use different connections.
For a checked-out pool connection, pass `acquired.Conn()`. Register each physical
connection once, for example with `poolConfig.AfterConnect = pgngt.RegisterTypes`
after the extensions have been enabled. Preserve/chain any existing hook yourself.

For a caller-managed transaction, pass the same physical connection while it is
active (`tx.Conn()` is also available), then call `tx.Commit`/`tx.Rollback` yourself.
Do not continue using a released pool connection or assume a closed transaction
is still active just because its physical connection is accessible.

pgngt never connects, closes, releases, starts, commits or rolls back connections
or transactions. Multi-statement helpers are **not implicitly atomic**. SQL errors
are returned unchanged, without retry or transaction reset. All I/O uses your
`context.Context`; cancellation/timeout behavior follows pgx and may require the
caller to replace a connection. A `pgx.Conn` is not safe for concurrent goroutines;
acquire separate connections from a pool for concurrent operations.

## API

- `CreateExtensions(ctx, conn) error`: checks PG18/server files and runs CREATE
  EXTENSION for vector/pg_ngt if absent, never upgrades or installs server files.
  Missing files or a not-enabled extension can be checked with `errors.Is(err,
  pgngt.ErrServerExtensionNotInstalled)`; PostgreSQL permission errors propagate.
- `RegisterTypes(ctx, conn) error`: delegates to pgvector-go's public pgx adapter.
- `CreateIndex(ctx, conn, IndexOptions) error`: float/vector index. `Edges == 0`
  means 10 (Go's zero-value default); otherwise 2–200 is required. `OpClass` empty
  means `vector_l2_ops`; `vector_cosine_ops` (`<=>`) and `vector_l1_ops` (`<+>`)
  are also accepted, and the index only serves its own operator.
  `IfNotExists` follows PostgreSQL behavior, not definition validation.
- `PublishSnapshot(ctx, conn, index) (SnapshotInfo, error)`.
- `DropSnapshot(ctx, conn, index) (int32, error)`: removed directory count.
- `GCSnapshots(ctx, conn) (GCStats, error)`: requires the server's snapshot GC function, superuser only.
- `CacheStats(ctx, conn) (Stats, error)`: that connection's diagnostic counters.
- `ClearCache(ctx, conn) error`: idle backend graphs only, not saved files.

Table/index references use `pgx.Identifier{"name"}` or
`pgx.Identifier{"schema", "name"}`. Dots in one element are literal. Names are
validated then quoted with pgx's public identifier utility. Column/CREATE INDEX
names are unqualified strings; PostgreSQL places the index in the table schema.
No raw SQL expressions/predicates are accepted by the helpers. Use safe SQL
directly for other cases; concurrent NGT index creation is unsupported server-side.

Management functions resolve the extension schema explicitly rather than trusting
`search_path`; index references are bound as regclass parameters. Server ownership
and EXECUTE permissions are not bypassed. Snapshot publish/drop/cache diagnostics
are not granted to PUBLIC by default; ordinary search needs no such privileges.
File effects of snapshot publication/drop/GC **are not undone by SQL ROLLBACK**.

Snapshot/GC fields are `uint64`. `Stats` uses `json.Number` rather than `float64`,
preserving large counters exactly, including values above JavaScript's safe range:

```go
stats, err := pgngt.CacheStats(ctx, conn)
if err != nil { return err }
number := stats["builds"].(json.Number)
builds, err := strconv.ParseUint(number.String(), 10, 64)
```

## Local checks and packaging

From `go/`:

```sh
GOPROXY=https://proxy.golang.org go test ./...
GOPROXY=https://proxy.golang.org go vet ./...
```

Normal tests do not connect to a database. Integration tests require both the
`integration` build tag and `PGNGT_GO_INTEGRATION=1`, and must only be run using
the repository's disposable cluster. From the repository root:

```sh
PGNGT_TEST_GO=/path/to/go bash scripts/test-local.sh
python3 scripts/package-go.py
```

The first command requires the native development dependencies and tests only
its isolated cluster, not your normal database. The second packages local source
files into `dist/`, without network requests or publication. Import/use never
requires running GitHub Actions or a Go install hook.
