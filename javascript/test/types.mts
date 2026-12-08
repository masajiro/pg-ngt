import { Client, Pool } from 'pg';
import api, {
  cacheStats, clearCache, createExtensions, createIndex, dropSnapshot,
  gcSnapshots, publishSnapshot, registerTypes, toSql,
} from 'pg-ngt';

async function check(client: Client, pool: Pool) {
  await createExtensions(client);
  await registerTypes(client);
  await createIndex(client, { table: ['schema', 'table'] as const, column: 'v', name: 'ix', edges: 12 });
  const text: string | null = toSql([1, 2, 3]);
  const info = await publishSnapshot(client, ['schema', 'ix']);
  const directory: string = info.directory;
  const removed: number = await dropSnapshot(client, 'ix');
  const errors: number = (await gcSnapshots(client)).errors;
  await cacheStats(client);
  await clearCache(client);
  const checkedOut = await pool.connect();
  await api.registerTypes(checkedOut);
  checkedOut.release();
  // @ts-expect-error Pool is not one checked-out connection
  await cacheStats(pool);
  // @ts-expect-error qualified relation names have exactly two elements
  await publishSnapshot(client, ['a', 'b', 'c']);
  // @ts-expect-error edge size must be numeric
  await createIndex(client, { table: 't', column: 'v', name: 'ix', edges: '12' });
  return { text, directory, removed, errors };
}

void check;
