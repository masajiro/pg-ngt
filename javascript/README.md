# pg-ngt for Node.js

Small JavaScript/TypeScript SQL helpers for the **pg_ngt PostgreSQL extension**.
Uses node-postgres (`pg`) and pgvector-node's public type registration and `toSql`
functions; no ANN/vector adapter implementation is copied.

## Install

The package has **not been published to npm**. Install the locally packed file:

```sh
npm install pg ./dist/pg-ngt-0.8.0.tgz
```

After a future publication, the name-based command would be `npm install pg pg-ngt`.
No publication has been performed. The package includes TypeScript declarations
and their `@types/pg` dependency. Requires **Node.js 22.12+**; tested on Node 24.
ES modules and CommonJS `require()` are supported through modern Node's ESM interop.
Node 22.12 can emit its experimental ESM-require warning for CommonJS; Node 24
does not. The package has no top-level await.

As with pgvector-node and the Python client, this installs the **client only**.
PostgreSQL 18, server-side pgvector and pg_ngt must be installed separately on the
**database server host**. This tarball contains no PostgreSQL/NGT binary or server
extension files, performs no native build/post-install action, and never starts
a server or connects on import. Installing npm packages cannot install an
extension on a remote server or make a managed service support it.

## Example (ES modules / TypeScript)

```javascript
import pg from 'pg';
import {
  createExtensions, registerTypes, toSql, createIndex,
} from 'pg-ngt';

const client = new pg.Client({
  connectionString: 'postgresql://localhost/mydb',
});
await client.connect();
try {
  // Administrative, one-time step: CREATE EXTENSION only. Files must already
  // have been installed on the server. Existing extensions are not upgraded.
  await createExtensions(client);
  await registerTypes(client);

  await client.query('CREATE TABLE items (id integer PRIMARY KEY, embedding vector(3))');
  await client.query('INSERT INTO items VALUES ($1, $2::vector)', [1, toSql([1, 2, 3])]);
  await createIndex(client, {
    table: 'items', column: 'embedding', name: 'items_ngt_idx', edges: 12,
    // opClass: 'vector_cosine_ops' or 'vector_l1_ops' selects the metric;
    // the default 'vector_l2_ops' matches the <-> operator used below.
  });
  const result = await client.query(`
    SELECT id, embedding <-> $1::vector AS distance
    FROM items ORDER BY embedding <-> $1::vector LIMIT $2
  `, [toSql([1, 2, 3]), 10]);
  console.log(result.rows);
} finally {
  await client.end();
}
```

Regular application connections only need type registration and query SQL, not
extension/index creation each time. The server planner chooses the scan; small
tables can use sequential scans. Inspect `EXPLAIN` to check the NGT path. NGT is
approximate and currently supports float `vector(n)`/L2 with 1–2000 dimensions.
The SQL distance expression is still pgvector's `<->`. Broader types supported
by pgvector-node's adapters do **not** imply broader pg_ngt index support.

CommonJS on Node.js 22.12+:

```javascript
const { Client } = require('pg');
const { registerTypes, toSql, createIndex } = require('pg-ngt');
```

## Pools and transactions

Pass **one connected `pg.Client` or a checked-out `PoolClient`**, not a `Pool`:

```javascript
const client = await pool.connect();
try {
  await registerTypes(client);
  // Use this same client for all statements in your transaction.
} finally {
  client.release();
}
```

The helpers never connect/end/release your client and never issue implicit BEGIN,
COMMIT or ROLLBACK. node-postgres autocommits statements unless you explicitly
start a transaction; use BEGIN/COMMIT/ROLLBACK on the same client when required.
Multi-statement helpers are not implicitly atomic. Database errors propagate
unchanged and are not automatically retried. PostgreSQL privileges still apply.

## API

- `createExtensions(client)`: checks PG18/server files, creates vector and pg_ngt
  if absent, never installs files or upgrades an existing version.
- `registerTypes(client)`: delegates to pgvector-node's public registration.
- `toSql(vector)`: re-export of pgvector-node's public serialization function.
- `createIndex(client, {table, column, name, edges = 10, opClass = 'vector_l2_ops', ifNotExists = false})`:
  creates an NGT index; edges must be an integer from 2 to 200. `opClass` must be
  `vector_l2_ops`, `vector_cosine_ops` (`<=>`) or `vector_l1_ops` (`<+>`); the
  index only serves its own operator.
- `publishSnapshot(client, index)`: returns generation/live_objects/max_id/directory.
- `dropSnapshot(client, index)`: returns removed server snapshot directory count.
- `gcSnapshots(client)`: returns per-run GC counters (server 0.7.0+, superuser only).
- `cacheStats(client)`: returns the supplied connection's cache counters.
- `clearCache(client)`: clears that connection's idle native graphs, not files.

For table/index references, a string is **one identifier**, including literal
dots. Use `['schema', 'name']` for qualification. Column and CREATE INDEX names
are single identifiers, not SQL fragments. Index names are unqualified because
PostgreSQL places them in the table schema. `ifNotExists` follows PostgreSQL's
behavior and does not verify an existing index's definition. No expression,
partial-index or raw-predicate interpolation is provided; use parameterized SQL
and safe identifier quoting directly where appropriate. Concurrent NGT creation
is currently unsupported by the server.

```javascript
import { publishSnapshot, cacheStats, gcSnapshots } from 'pg-ngt';

const saved = await publishSnapshot(client, ['public', 'items_ngt_idx']);
const stats = await cacheStats(client);
const collected = await gcSnapshots(client);
```

Publish/drop require ownership and SQL EXECUTE permission. Cache diagnostics also
require their SQL EXECUTE permission. Administrative functions are not granted
to PUBLIC by default; ordinary searches do not require them. Management helpers
resolve function names using the extension namespace, not the caller's search_path.

Snapshot publication/drop/GC changes server files, so file effects **are not
undone by SQL ROLLBACK**. JSONB uses node-postgres's configured JSON parser;
with its default parser, integers above `Number.MAX_SAFE_INTEGER` lose precision.
This applies to large generations/counters, not just this client. Configure an
appropriate JSONB parser if exact 64-bit counters are required.

## Local development (no publish / GitHub Actions required)

From `javascript/`:

```sh
npm ci --ignore-scripts
npm test
npm run check
npm pack --ignore-scripts --pack-destination ../dist
```

Tests use Node's built-in runner and TypeScript. `npm pack` creates a local tarball;
it does not publish. No install/prepare/publish lifecycle scripts are defined.
Use the installed tarball in a separate consumer directory for integration:

```sh
npm install --ignore-scripts --prefix /path/to/consumer pg /absolute/path/dist/pg-ngt-0.8.0.tgz
PGNGT_TEST_NODE=/path/to/node PGNGT_NODE_PACKAGE=/path/to/consumer bash scripts/test-local.sh
```

The last command runs from the repository root, requires the native development
dependencies, and uses a disposable PostgreSQL cluster. It does not connect to
your normal database. `test/node_client.mjs` must only run in that environment.
