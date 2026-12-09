// Client-only SQL helpers. Importing does not connect or install server files.
import { registerTypes as registerVectorTypes } from 'pgvector/pg';
import { toSql } from 'pgvector';

export { toSql };
export const version = '0.1.0';

export class ServerExtensionNotInstalled extends Error {
  constructor(message) {
    super(message);
    this.name = 'ServerExtensionNotInstalled';
  }
}

function connection(client) {
  // setTypeParser is a public ClientBase method, but not a Pool method.
  // A single checked-out connection is essential for transactions/cache stats.
  if (!client || typeof client.query !== 'function' || typeof client.setTypeParser !== 'function') {
    throw new TypeError('Pass a connected pg.Client or checked-out PoolClient, not a Pool');
  }
  return client;
}

function identifier(value) {
  if (typeof value !== 'string' || value.length === 0 || value.includes('\0')) {
    throw new TypeError('An SQL identifier must be a nonempty string without NUL');
  }
  return `"${value.replaceAll('"', '""')}"`;
}

function relation(value) {
  if (typeof value === 'string') return identifier(value);
  if (Array.isArray(value) && value.length === 2) {
    return [identifier(value[0]), identifier(value[1])].join('.');
  }
  throw new TypeError('Use a relation name or a [schema, name] pair');
}

export async function registerTypes(client) {
  await registerVectorTypes(connection(client));
}

export async function createExtensions(client) {
  connection(client);
  const result = await client.query('SHOW server_version_num');
  const major = Number(result.rows[0].server_version_num);
  if (!Number.isInteger(major) || major < 180000 || major >= 190000) {
    throw new Error('pg_ngt currently requires PostgreSQL 18');
  }
  const available = await client.query(
    'SELECT name FROM pg_catalog.pg_available_extensions WHERE name = ANY($1::text[])',
    [['vector', 'pg_ngt']],
  );
  const names = new Set(available.rows.map(row => row.name));
  const missing = ['vector', 'pg_ngt'].filter(name => !names.has(name)).sort();
  if (missing.length) {
    throw new ServerExtensionNotInstalled(
      `Missing PostgreSQL server extension files: ${missing.join(', ')}. ` +
      'npm installs the JavaScript client only, like pgvector-node. ' +
      'Ask the server administrator to install these extensions on the database host.',
    );
  }
  await client.query('CREATE EXTENSION IF NOT EXISTS vector');
  await client.query('CREATE EXTENSION IF NOT EXISTS pg_ngt');
}

export async function createIndex(client, options) {
  connection(client);
  if (!options || typeof options !== 'object' || Array.isArray(options)) {
    throw new TypeError('Index options must be an object');
  }
  const { table, column, name, edges = 10, opClass = 'vector_l2_ops', ifNotExists = false } = options;
  if (!Number.isInteger(edges) || edges < 2 || edges > 200) {
    throw new RangeError('edges must be an integer between 2 and 200');
  }
  const supportedOpClasses = ['vector_l2_ops', 'vector_cosine_ops', 'vector_l1_ops'];
  if (!supportedOpClasses.includes(opClass)) {
    throw new RangeError("opClass must be vector_l2_ops, vector_cosine_ops or vector_l1_ops");
  }
  if (typeof ifNotExists !== 'boolean') throw new TypeError('ifNotExists must be a boolean');
  // Only a validated integer and quoted identifiers enter this DDL string.
  // The unqualified index name belongs to the table schema, per PostgreSQL.
  await client.query(
    `CREATE INDEX ${ifNotExists ? 'IF NOT EXISTS ' : ''}${identifier(name)} ` +
    `ON ${relation(table)} USING ngt (${identifier(column)} ${identifier(opClass)}) ` +
    `WITH (edge_size_for_creation = ${edges})`,
  );
}

async function call(client, name, args) {
  connection(client);
  // Resolve by extension schema on every call; never trust/cache search_path.
  const schema = await client.query(
    "SELECT n.nspname FROM pg_catalog.pg_extension e " +
    "JOIN pg_catalog.pg_namespace n ON n.oid=e.extnamespace WHERE e.extname='pg_ngt'",
  );
  if (!schema.rows.length) {
    throw new ServerExtensionNotInstalled(
      'pg_ngt is not enabled in this database. Run createExtensions(client) ' +
      'with administrator privileges after installing the server extension files.',
    );
  }
  const fn = `${identifier(schema.rows[0].nspname)}.${identifier(name)}`;
  const result = args.length
    ? await client.query(`SELECT ${fn}($1::pg_catalog.regclass) AS value`, args)
    : await client.query(`SELECT ${fn}() AS value`);
  return result.rows[0].value;
}

export async function publishSnapshot(client, index) {
  return call(client, 'ngt_publish_snapshot', [relation(index)]);
}

export async function dropSnapshot(client, index) {
  return call(client, 'ngt_drop_snapshot', [relation(index)]);
}

export async function gcSnapshots(client) {
  return call(client, 'ngt_gc_snapshots', []);
}

export async function cacheStats(client) {
  return call(client, 'ngt_cache_stats', []);
}

export async function clearCache(client) {
  await call(client, 'ngt_clear_cache', []);
}

export default Object.freeze({
  version, ServerExtensionNotInstalled, registerTypes, toSql, createExtensions,
  createIndex, publishSnapshot, dropSnapshot, gcSnapshots, cacheStats, clearCache,
});
