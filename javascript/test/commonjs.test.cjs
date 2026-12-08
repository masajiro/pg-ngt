const assert = require('node:assert/strict');
const test = require('node:test');
const api = require('pg-ngt');

test('CommonJS require supports named/default exports on Node >=22.12', () => {
  assert.equal(typeof api.createIndex, 'function');
  assert.equal(api.default.createIndex, api.createIndex);
  assert.equal(api.toSql([1, 2, 3]), '[1,2,3]');
});
