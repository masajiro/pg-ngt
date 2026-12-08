-- Edge cases beyond the main ngt.sql suite: parameter boundaries, operator
-- class resolution when pgvector defines same-named opclasses for other
-- access methods, and zero-norm vectors per metric. Catalog queries use
-- unaligned output so the expected file does not depend on column widths.
\pset format unaligned
\pset tuples_only on

-- In-range GUC extremes are accepted. Out-of-range SETs only warn and keep
-- the previous value, so they cannot be pinned here.
SET ngt.epsilon = 0;
SET ngt.epsilon = 10;
SET ngt.search_candidates = 1;
SET ngt.search_candidates = 100000;
SET ngt.cache_entries = 0;
SET ngt.cache_entries = 32;
SET ngt.max_scan_vectors = 0;
RESET ngt.epsilon;
RESET ngt.search_candidates;
RESET ngt.cache_entries;
RESET ngt.max_scan_vectors;

-- The reloption accepts its documented bounds and rejects anything outside.
CREATE TABLE ngt_edge_opts (v vector(3));
INSERT INTO ngt_edge_opts VALUES ('[1,0,0]');
CREATE INDEX ngt_edge_min ON ngt_edge_opts USING ngt (v) WITH (edge_size_for_creation = 2);
CREATE INDEX ngt_edge_max ON ngt_edge_opts USING ngt (v) WITH (edge_size_for_creation = 200);
CREATE INDEX ngt_edge_low ON ngt_edge_opts USING ngt (v) WITH (edge_size_for_creation = 1);
CREATE INDEX ngt_edge_high ON ngt_edge_opts USING ngt (v) WITH (edge_size_for_creation = 201);

-- pgvector defines opclasses of the same name for ivfflat/hnsw. CREATE INDEX
-- resolves by access method: the ngt index must bind pg_ngt's opclass while
-- hnsw keeps pgvector's, and both coexist on one table.
CREATE TABLE ngt_edge_resolve (v vector(3));
CREATE INDEX ngt_edge_ngt ON ngt_edge_resolve USING ngt (v vector_cosine_ops);
CREATE INDEX ngt_edge_hnsw ON ngt_edge_resolve USING hnsw (v vector_cosine_ops);
SELECT am.amname, opc.opcname
    FROM pg_index i
    JOIN pg_class c ON c.oid = i.indexrelid
    JOIN pg_opclass opc ON opc.oid = i.indclass[0]
    JOIN pg_am am ON am.oid = opc.opcmethod
    WHERE c.relname IN ('ngt_edge_ngt', 'ngt_edge_hnsw')
    ORDER BY 1;
DROP TABLE ngt_edge_resolve;

-- Zero-norm vectors under L2 and L1 are served exactly. Cosine is lossy
-- today: NGT's cosine graph build can silently drop zero-norm rows, and
-- which rows survive varies between builds, so those cases cannot be pinned
-- in a diff test -- test/zero_norm.py asserts their stable properties.
-- See NOTES.md.
CREATE TABLE ngt_edge_zero_l2 (id int, v vector(3));
INSERT INTO ngt_edge_zero_l2 VALUES (1, '[0,0,0]'), (2, '[1,0,0]'), (3, '[0,2,0]');
CREATE INDEX ON ngt_edge_zero_l2 USING ngt (v vector_l2_ops);
SELECT id FROM ngt_edge_zero_l2 ORDER BY v <-> '[0,0,0]';
DROP TABLE ngt_edge_zero_l2;

CREATE TABLE ngt_edge_zero_l1 (id int, v vector(3));
INSERT INTO ngt_edge_zero_l1 VALUES (1, '[0,0,0]'), (2, '[1,0,0]'), (3, '[0,2,0]');
CREATE INDEX ON ngt_edge_zero_l1 USING ngt (v vector_l1_ops);
SELECT id FROM ngt_edge_zero_l1 ORDER BY v <+> '[0,0,0]';
DROP TABLE ngt_edge_zero_l1;

-- An all-zero table works under L2. Distances tie, so order by id as well.
CREATE TABLE ngt_edge_zero_all (id int, v vector(3));
INSERT INTO ngt_edge_zero_all SELECT i, '[0,0,0]' FROM generate_series(1, 5) i;
CREATE INDEX ON ngt_edge_zero_all USING ngt (v vector_l2_ops);
SELECT id FROM ngt_edge_zero_all ORDER BY v <-> '[1,0,0]', id LIMIT 3;
DROP TABLE ngt_edge_zero_all;

-- Identical non-zero vectors tie under cosine and are all returned.
CREATE TABLE ngt_edge_tie (id int, v vector(3));
INSERT INTO ngt_edge_tie VALUES (1, '[1,1,1]'), (2, '[2,2,2]'), (3, '[3,3,3]');
CREATE INDEX ON ngt_edge_tie USING ngt (v vector_cosine_ops);
SELECT id FROM ngt_edge_tie ORDER BY v <=> '[1,0,0]', id;
DROP TABLE ngt_edge_tie;

DROP TABLE ngt_edge_opts;
