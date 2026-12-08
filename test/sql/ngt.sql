CREATE TABLE ngt_items (id integer PRIMARY KEY, embedding vector(3));
INSERT INTO ngt_items VALUES
    (1, '[0,0,0]'), (2, '[1,0,0]'), (3, '[3,0,0]'),
    (4, '[6,0,0]'), (5, NULL);
CREATE INDEX ngt_items_idx ON ngt_items USING ngt (embedding vector_l2_ops);
SET enable_seqscan = off;
SET ngt.search_candidates = 100;

EXPLAIN (COSTS OFF)
SELECT id FROM ngt_items ORDER BY embedding <-> '[0.25,0,0]' LIMIT 3;
SELECT array_agg(id) FROM
    (SELECT id FROM ngt_items ORDER BY embedding <-> '[0.25,0,0]' LIMIT 3) AS nearest;
SELECT id, embedding <-> '[0.25,0,0]' AS distance
FROM ngt_items ORDER BY embedding <-> '[0.25,0,0]' LIMIT 3;

BEGIN;
INSERT INTO ngt_items VALUES (6, '[0.1,0,0]');
SELECT id FROM ngt_items ORDER BY embedding <-> '[0.1,0,0]' LIMIT 1;
ROLLBACK;
SELECT id FROM ngt_items ORDER BY embedding <-> '[0.1,0,0]' LIMIT 1;

UPDATE ngt_items SET embedding = '[10,0,0]' WHERE id = 2;
DELETE FROM ngt_items WHERE id = 1;
VACUUM ngt_items;
SELECT array_agg(id) FROM
    (SELECT id FROM ngt_items ORDER BY embedding <-> '[0.25,0,0]' LIMIT 3) AS nearest;
INSERT INTO ngt_items VALUES (1, '[0.2,0,0]');
SELECT id FROM ngt_items ORDER BY embedding <-> '[0.2,0,0]' LIMIT 1;
REINDEX INDEX ngt_items_idx;
SELECT id FROM ngt_items ORDER BY embedding <-> '[0.2,0,0]' LIMIT 1;

ALTER INDEX ngt_items_idx SET (edge_size_for_creation = 20);
SELECT id FROM ngt_items ORDER BY embedding <-> '[0.2,0,0]' LIMIT 1;
SELECT id FROM ngt_items ORDER BY embedding <-> '[1,2]' LIMIT 1;
SET ngt.max_scan_vectors = 1;
SELECT id FROM ngt_items ORDER BY embedding <-> '[0,0,0]' LIMIT 1;
RESET ngt.max_scan_vectors;
SELECT id FROM ngt_items ORDER BY embedding <-> '[0.2,0,0]' LIMIT 1;

CREATE TABLE ngt_empty (embedding vector(3));
CREATE INDEX ON ngt_empty USING ngt (embedding vector_l2_ops);
SELECT count(*) FROM
    (SELECT * FROM ngt_empty ORDER BY embedding <-> '[0,0,0]' LIMIT 1) AS nearest;
CREATE TABLE ngt_untyped (embedding vector);
CREATE INDEX ON ngt_untyped USING ngt (embedding vector_l2_ops);
CREATE UNLOGGED TABLE ngt_unlogged (embedding vector(3));
CREATE INDEX ON ngt_unlogged USING ngt (embedding vector_l2_ops);
CREATE INDEX CONCURRENTLY ngt_concurrent_idx ON ngt_items USING ngt (embedding vector_l2_ops);
DROP INDEX ngt_concurrent_idx;

-- pgvector's inner-product ordering cannot be served: NGT's float
-- InnerProduct mode degenerates to L2 graph semantics internally, so the
-- rejection must happen when a build actually selects that metric.
CREATE OPERATOR CLASS ngt_ip_rejected FOR TYPE vector USING ngt AS
    OPERATOR 1 <#> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 inner_product(vector, vector);
CREATE INDEX ON ngt_items USING ngt (embedding ngt_ip_rejected);
SELECT NOT amvalidate(oid) AS invalid FROM pg_opclass WHERE opcname = 'ngt_ip_rejected';
DROP OPERATOR CLASS ngt_ip_rejected USING ngt;

-- Cosine and L1 opclasses order by their own pgvector distance function,
-- and the metric is derived from the opclass, not stored elsewhere.
CREATE TABLE ngt_cos (id integer, embedding vector(3));
INSERT INTO ngt_cos VALUES (1, '[2,0,0]'), (2, '[0,3,0]'), (3, '[-4,0,0]');
CREATE INDEX ngt_cos_idx ON ngt_cos USING ngt (embedding vector_cosine_ops);
CREATE INDEX ngt_l1_idx ON ngt_cos USING ngt (embedding vector_l1_ops);
EXPLAIN (COSTS OFF)
SELECT id FROM ngt_cos ORDER BY embedding <=> '[1,0,0]' LIMIT 3;
SELECT id, embedding <=> '[1,0,0]' AS distance
FROM ngt_cos ORDER BY embedding <=> '[1,0,0]' LIMIT 3;
SELECT id, embedding <+> '[1,0,0]' AS distance
FROM ngt_cos ORDER BY embedding <+> '[1,0,0]' LIMIT 3;
-- Neither index serves an operator outside its own opclass.
EXPLAIN (COSTS OFF)
SELECT id FROM ngt_cos ORDER BY embedding <-> '[1,0,0]' LIMIT 3;
DROP TABLE ngt_cos;

RESET enable_seqscan;
RESET ngt.search_candidates;
DROP TABLE ngt_items, ngt_empty, ngt_untyped, ngt_unlogged;
