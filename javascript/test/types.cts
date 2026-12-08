import api = require('pg-ngt');
import pg = require('pg');

async function check(client: pg.Client) {
  await api.registerTypes(client);
  await api.createIndex(client, { table: 'items', column: 'embedding', name: 'ix' });
  return api.toSql([1, 2, 3]);
}

void check;
