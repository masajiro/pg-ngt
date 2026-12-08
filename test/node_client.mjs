// Installed npm tarball test. Only use test-local.sh's disposable database.
import assert from 'node:assert/strict';
import { createRequire } from 'node:module';
import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

if (!process.env.PGNGT_NODE_PACKAGE) throw new Error('Set PGNGT_NODE_PACKAGE to the installed consumer directory');
const require = createRequire(resolve(process.env.PGNGT_NODE_PACKAGE, 'package.json'));
const { Client, Pool, escapeIdentifier: quote } = require('pg');
const commonjs = require('pg-ngt');
const api = await import(pathToFileURL(require.resolve('pg-ngt')));
assert.equal(commonjs.createIndex, api.createIndex);

const {
  cacheStats, clearCache, createExtensions, createIndex, dropSnapshot,
  gcSnapshots, publishSnapshot, registerTypes, toSql,
} = api;

async function main() {
  // Client-side validation rejects bad options before any SQL is sent; the
  // fake client would fail the test if a query were attempted.
  const fakeClient = { query: () => { throw new Error('must not query'); }, setTypeParser() {} };
  const badOptions = [
    { opClass: 'vector_ip_ops' }, { opClass: 'vector_l2_ops ' }, { opClass: 'vector_l2_ops"' },
    { edges: 1 }, { edges: 201 }, { edges: 1.5 },
    { name: '' }, { name: 'x\0y' }, { column: '' }, { column: 'x\0y' },
    { table: '' }, { table: ['a'] }, { table: ['a', 'b', 'c'] }, { table: ['a', 'b\0c'] },
    { ifNotExists: 'yes' },
  ];
  for (const bad of badOptions) {
    await assert.rejects(
      createIndex(fakeClient, { table: ['t'], column: 'v', name: 'ix', ...bad }),
      error => error instanceof RangeError || error instanceof TypeError,
      `createIndex accepted ${JSON.stringify(bad)}`,
    );
  }

  const schema = 'node "client"; schema';
  const table = 'items.with.dot';
  const column = 'embedding"value';
  const index = 'nearest"; index';
  const relation = `${quote(schema)}.${quote(table)}`;
  const vector = quote(column);
  const statement = `SELECT id, ${vector} <-> $1::vector AS distance FROM ${relation} ORDER BY ${vector} <-> $1::vector LIMIT $2`;
  const client = new Client();
  await client.connect();
  try {
    await createExtensions(client);
    await registerTypes(client);
    await client.query('BEGIN');
    await client.query(`CREATE SCHEMA ${quote(schema)}`);
    await client.query(`CREATE TABLE ${relation} (id integer, ${vector} vector(3))`);
    await client.query(`INSERT INTO ${relation} SELECT i, ARRAY[i,0,0]::vector FROM generate_series(1,300) i`);
    await createIndex(client, { table: [schema, table], column, name: index, edges: 12 });
    const observer = new Client();
    await observer.connect();
    try {
      assert.equal((await observer.query('SELECT count(*) FROM pg_namespace WHERE nspname=$1', [schema])).rows[0].count, '0');
    } finally {
      await observer.end();
    }
    await client.query('COMMIT');

    await client.query('BEGIN');
    await createIndex(client, { table: [schema, table], column, name: 'rolled_back' });
    await client.query('ROLLBACK');
    assert.equal((await client.query("SELECT count(*) FROM pg_class WHERE relname='rolled_back'")).rows[0].count, '0');

    // Errors must leave the caller's transaction aborted, not hide/retry/reset it.
    await client.query('BEGIN');
    await assert.rejects(createIndex(client, { table: [schema, table], column, name: index }), error => error.code === '42P07');
    await assert.rejects(client.query('SELECT 1'), error => error.code === '25P02');
    await client.query('ROLLBACK');

    await client.query('SET enable_seqscan=off');
    const query = toSql([0, 0, 0]);
    assert.deepEqual((await client.query(statement, [query, 3])).rows, [
      { id: 1, distance: 1 }, { id: 2, distance: 2 }, { id: 3, distance: 3 },
    ]);
    const plan = (await client.query(`EXPLAIN (FORMAT JSON) ${statement}`, [query, 3])).rows[0]['QUERY PLAN'];
    assert.equal(plan[0].Plan.Plans[0]['Index Name'], index);
    assert.deepEqual((await client.query('SELECT $1::vector AS value', [toSql([1, 2, 3])])).rows[0].value, [1, 2, 3]);

    // The opClass option selects the metric; cosine ranks [2.5,1.5,0] between
    // the axis-aligned vectors by angle.
    const metricRelation = `${quote(schema)}.${quote('directions')}`;
    const cosineIndex = 'cosine directions';
    await client.query(`CREATE TABLE ${metricRelation} (id integer, ${vector} vector(3))`);
    await client.query(`INSERT INTO ${metricRelation} VALUES ` +
      "(1, '[100,0,0]'), (2, '[0,1,0]'), (3, '[-4,0,0]'), (4, '[2.5,1.5,0]')");
    await createIndex(client, { table: [schema, 'directions'], column, name: cosineIndex, opClass: 'vector_cosine_ops' });
    const cosine = `SELECT id, ${vector} <=> $1::vector AS distance FROM ${metricRelation} ORDER BY ${vector} <=> $1::vector LIMIT $2`;
    const direction = toSql([1, 0, 0]);
    const metricRows = (await client.query(cosine, [direction, 4])).rows;
    assert.deepEqual(metricRows.map(row => row.id), [1, 4, 2, 3]);
    assert.equal(metricRows[0].distance, 0);
    assert.ok(Math.abs(metricRows[1].distance - (1 - 2.5 / Math.sqrt(8.5))) < 1e-6);
    assert.ok(Math.abs(metricRows[2].distance - 1) < 1e-9);
    assert.ok(Math.abs(metricRows[3].distance - 2) < 1e-9);
    const metricPlan = (await client.query(`EXPLAIN (FORMAT JSON) ${cosine}`, [direction, 4])).rows[0]['QUERY PLAN'];
    assert.equal(metricPlan[0].Plan.Plans[0]['Index Name'], cosineIndex);
    await client.query(`DROP TABLE ${metricRelation}`);

    await client.query(`CREATE FUNCTION ${quote(schema)}.ngt_cache_stats() RETURNS jsonb LANGUAGE SQL AS $$ SELECT '{"shadow":true}'::jsonb $$`);
    await client.query(`SET search_path TO ${quote(schema)}, public`);
    assert.equal((await publishSnapshot(client, [schema, index])).live_objects, 300);
    const before = await cacheStats(client);
    assert.equal(before.cached_vectors, 300);
    assert.equal(before.shadow, undefined);
    await clearCache(client);
    assert.deepEqual((await client.query(statement, [query, 1])).rows, [{ id: 1, distance: 1 }]);
    const after = await cacheStats(client);
    assert.equal(after.snapshot_loads, before.snapshot_loads + 1);
    assert.equal(after.builds, before.builds);
    assert.ok(await dropSnapshot(client, [schema, index]) >= 1);
    assert.equal((await gcSnapshots(client)).errors, 0);

    await client.query('CREATE ROLE node_client_reader');
    await client.query('SET ROLE node_client_reader');
    try {
      await assert.rejects(cacheStats(client), error => error.code === '42501');
      await assert.rejects(gcSnapshots(client), error => error.code === '42501');
    } finally {
      await client.query('RESET ROLE');
      await client.query('DROP ROLE node_client_reader');
    }

    const pool = new Pool({ max: 1 });
    try {
      await assert.rejects(cacheStats(pool), /connected pg.Client/);
      const checkedOut = await pool.connect();
      try {
        await registerTypes(checkedOut);
        await cacheStats(checkedOut);
        assert.deepEqual((await checkedOut.query('SELECT $1::vector AS value', [toSql([1, 2, 3])])).rows[0].value, [1, 2, 3]);
        assert.equal(pool.idleCount, 0); // Helpers did not release our connection.
      } finally {
        checkedOut.release();
      }
    } finally {
      await pool.end();
    }
    await client.query(`DROP SCHEMA ${quote(schema)} CASCADE`);

    await client.query('CREATE DATABASE node_client_bootstrap');
    try {
      const fresh = new Client({ database: 'node_client_bootstrap' });
      await fresh.connect();
      try {
        await createExtensions(fresh);
        await registerTypes(fresh);
        assert.deepEqual((await fresh.query('SELECT $1::vector AS value', [toSql([1, 2, 3])])).rows[0].value, [1, 2, 3]);
        assert.equal((await gcSnapshots(fresh)).errors, 0);
      } finally {
        await fresh.end();
      }
    } finally {
      await client.query('DROP DATABASE node_client_bootstrap');
    }
  } finally {
    await client.end();
  }
  console.log('Node.js client tests passed (installed tarball, ESM/CommonJS, adapters, quoted NGT index/plan, transactions/errors, snapshot reuse, search_path, permissions, pool clients, fresh-DB bootstrap).');
}

await main();
