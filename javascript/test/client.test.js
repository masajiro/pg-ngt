import assert from 'node:assert/strict';
import test from 'node:test';
import { readFile } from 'node:fs/promises';
import { toSql as vectorToSql } from 'pgvector';
import api, {
  ServerExtensionNotInstalled, cacheStats, clearCache, createExtensions,
  createIndex, dropSnapshot, gcSnapshots, publishSnapshot, registerTypes, toSql,
  version,
} from 'pg-ngt';

function client(results = []) {
  return {
    calls: [],
    parsers: [],
    async query(text, values) {
      this.calls.push({ text, values });
      const result = results.shift();
      if (result instanceof Error) throw result;
      return { rows: result ?? [] };
    },
    setTypeParser(...args) { this.parsers.push(args); },
    connect() { assert.fail('helper must not connect'); },
    end() { assert.fail('helper must not close a connection'); },
    release() { assert.fail('helper must not release a checked-out client'); },
  };
}

test('default/named exports and version agree with package metadata', async () => {
  const metadata = JSON.parse(await readFile(new URL('../package.json', import.meta.url)));
  assert.equal(version, metadata.version);
  assert.equal(api.createIndex, createIndex);
  assert.equal(api.toSql, toSql);
  assert.equal(api.ServerExtensionNotInstalled, ServerExtensionNotInstalled);
});

test('toSql is the public pgvector function, not a local reimplementation', () => {
  assert.equal(toSql, vectorToSql);
  assert.equal(toSql([1, 2, 3]), '[1,2,3]');
});

test('registration delegates public pgvector adapters', async () => {
  const conn = client([[{ typname: 'vector', oid: 1234 }]]);
  await registerTypes(conn);
  assert.equal(conn.calls.length, 1);
  assert.deepEqual(conn.parsers[0].slice(0, 2), [1234, 'text']);
  assert.deepEqual(conn.parsers[0][2]('[1,2,3]'), [1, 2, 3]);
});

test('bootstrap checks version/files and only executes CREATE EXTENSION', async () => {
  const conn = client([[{ server_version_num: '180006' }], [{ name: 'vector' }, { name: 'pg_ngt' }]]);
  await createExtensions(conn);
  assert.equal(conn.calls.length, 4);
  assert.deepEqual(conn.calls[1].values, [['vector', 'pg_ngt']]);
  assert.deepEqual(conn.calls.slice(2).map(c => c.text), [
    'CREATE EXTENSION IF NOT EXISTS vector', 'CREATE EXTENSION IF NOT EXISTS pg_ngt',
  ]);
});

test('bootstrap rejects unsupported/invalid server versions before DDL', async () => {
  for (const value of ['170000', '190000', 'invalid', undefined]) {
    const conn = client([[{ server_version_num: value }]]);
    await assert.rejects(createExtensions(conn), /requires PostgreSQL 18/);
    assert.equal(conn.calls.length, 1);
  }
});

test('bootstrap explains absent server files and does not issue partial DDL', async () => {
  const conn = client([[{ server_version_num: '180006' }], [{ name: 'vector' }]]);
  await assert.rejects(createExtensions(conn), error => {
    assert.ok(error instanceof ServerExtensionNotInstalled);
    assert.match(error.message, /pg_ngt.*npm installs the JavaScript client only/);
    return true;
  });
  assert.equal(conn.calls.length, 2);
});

test('createIndex quotes identifiers and qualified names', async () => {
  const conn = client();
  await createIndex(conn, {
    table: ['odd" schema', 'items.with.dot'], column: 'v"; --',
    name: 'ix"; DROP TABLE items; --', edges: 12, ifNotExists: true,
  });
  assert.equal(conn.calls[0].text,
    'CREATE INDEX IF NOT EXISTS "ix""; DROP TABLE items; --" ' +
    'ON "odd"" schema"."items.with.dot" USING ngt ("v""; --" "vector_l2_ops") ' +
    'WITH (edge_size_for_creation = 12)');
});

test('createIndex has defaults and treats a dot in a string literally', async () => {
  const conn = client();
  await createIndex(conn, { table: 'a.b', column: 'v', name: 'ix' });
  assert.equal(conn.calls[0].text,
    'CREATE INDEX "ix" ON "a.b" USING ngt ("v" "vector_l2_ops") WITH (edge_size_for_creation = 10)');
});

test('createIndex accepts only the supported operator classes', async () => {
  for (const opClass of ['vector_cosine_ops', 'vector_l1_ops']) {
    const conn = client();
    await createIndex(conn, { table: 't', column: 'v', name: 'ix', opClass });
    assert.equal(conn.calls[0].text,
      `CREATE INDEX "ix" ON "t" USING ngt ("v" "${opClass}") WITH (edge_size_for_creation = 10)`);
  }
  for (const opClass of ['vector_ip_ops', 'vector_ops', 'l2_ops', '', 12, null, ['vector_l2_ops']]) {
    const conn = client();
    await assert.rejects(createIndex(conn, { table: 't', column: 'v', name: 'ix', opClass }), /opClass/);
    assert.equal(conn.calls.length, 0);
  }
});

test('createIndex rejects invalid edge values without querying', async () => {
  for (const edges of [true, false, 1, 201, 12.5, '12', null, NaN, Infinity, {}]) {
    const conn = client();
    await assert.rejects(createIndex(conn, { table: 't', column: 'v', name: 'ix', edges }), /edges/);
    assert.equal(conn.calls.length, 0);
  }
});

test('createIndex rejects malformed identifiers, pairs and options', async () => {
  const conn = client();
  for (const table of ['', 'a\0b', [], ['a'], ['a', 'b', 'c'], ['a', ''], new Array(2), {}, null]) {
    await assert.rejects(createIndex(conn, { table, column: 'v', name: 'ix' }), TypeError);
  }
  for (const options of [undefined, null, [], {}, { table: 't', column: 'v', name: 'ix', ifNotExists: 'yes' }]) {
    await assert.rejects(createIndex(conn, options), TypeError);
  }
  assert.equal(conn.calls.length, 0);
});

test('snapshot functions resolve extension namespace and bind regclass', async () => {
  const value = { generation: 3 };
  const conn = client([[{ nspname: 'helper" schema' }], [{ value }]]);
  assert.equal(await publishSnapshot(conn, ['odd"schema', 'index.name']), value);
  assert.equal(conn.calls[1].text, 'SELECT "helper"" schema"."ngt_publish_snapshot"($1::pg_catalog.regclass) AS value');
  assert.deepEqual(conn.calls[1].values, ['"odd""schema"."index.name"']);
});

test('missing snapshot relation is rejected rather than calling a no-arg function', async () => {
  const conn = client();
  await assert.rejects(publishSnapshot(conn), TypeError);
  await assert.rejects(dropSnapshot(conn, null), TypeError);
  assert.equal(conn.calls.length, 0);
});

test('snapshot drop returns SQL count', async () => {
  const conn = client([[{ nspname: 'public' }], [{ value: 2 }]]);
  assert.equal(await dropSnapshot(conn, 'ix'), 2);
  assert.deepEqual(conn.calls[1].values, ['"ix"']);
});

test('no-argument helpers return values; clearCache returns undefined', async () => {
  for (const [fn, name, value, expected] of [
    [cacheStats, 'ngt_cache_stats', { builds: 1 }, { builds: 1 }],
    [gcSnapshots, 'ngt_gc_snapshots', { errors: 0 }, { errors: 0 }],
    [clearCache, 'ngt_clear_cache', '', undefined],
  ]) {
    const conn = client([[{ nspname: 'public' }], [{ value }]]);
    assert.deepEqual(await fn(conn), expected);
    assert.equal(conn.calls[1].text, `SELECT "public"."${name}"() AS value`);
    assert.equal(conn.calls[1].values, undefined);
  }
});

test('missing enabled extension is diagnosed before invoking a function', async () => {
  const conn = client([[]]);
  await assert.rejects(cacheStats(conn), ServerExtensionNotInstalled);
  assert.equal(conn.calls.length, 1);
});

test('database errors propagate unchanged, without retry or transaction commands', async () => {
  const failure = new Error('server rejected SQL');
  const conn = client([failure]);
  await assert.rejects(createIndex(conn, { table: 't', column: 'v', name: 'ix' }), error => error === failure);
  assert.equal(conn.calls.length, 1);
});

test('a Pool or missing connection is rejected before running queries', async () => {
  const pool = { query() { assert.fail('must not use pool.query'); } };
  for (const conn of [null, undefined, pool]) {
    await assert.rejects(createExtensions(conn), /connected pg.Client/);
    await assert.rejects(registerTypes(conn), /connected pg.Client/);
    await assert.rejects(cacheStats(conn), /connected pg.Client/);
  }
});
