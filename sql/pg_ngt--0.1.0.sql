\echo Use "CREATE EXTENSION pg_ngt" to load this file. \quit

CREATE FUNCTION ngt_handler(internal) RETURNS index_am_handler
AS 'MODULE_PATHNAME', 'pgngt_handler'
LANGUAGE C STRICT;

CREATE ACCESS METHOD ngt TYPE INDEX HANDLER ngt_handler;
COMMENT ON ACCESS METHOD ngt IS
    'NGT ANN search with reusable IDs, incremental deletion logs and derived disk snapshots';

CREATE OPERATOR CLASS vector_l2_ops
DEFAULT FOR TYPE vector USING ngt AS
    OPERATOR 1 <-> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 l2_distance(vector, vector);

CREATE OPERATOR CLASS vector_cosine_ops
FOR TYPE vector USING ngt AS
    OPERATOR 1 <=> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 cosine_distance(vector, vector);

CREATE OPERATOR CLASS vector_l1_ops
FOR TYPE vector USING ngt AS
    OPERATOR 1 <+> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 l1_distance(vector, vector);

CREATE FUNCTION ngt_cache_stats() RETURNS jsonb
AS 'MODULE_PATHNAME', 'pgngt_cache_stats'
LANGUAGE C VOLATILE PARALLEL UNSAFE;
REVOKE EXECUTE ON FUNCTION ngt_cache_stats() FROM PUBLIC;

CREATE FUNCTION ngt_clear_cache() RETURNS void
AS 'MODULE_PATHNAME', 'pgngt_clear_cache'
LANGUAGE C VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION ngt_publish_snapshot(regclass) RETURNS jsonb
AS 'MODULE_PATHNAME', 'pgngt_publish_snapshot'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;
CREATE FUNCTION ngt_drop_snapshot(regclass) RETURNS integer
AS 'MODULE_PATHNAME', 'pgngt_drop_snapshot'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;
REVOKE EXECUTE ON FUNCTION ngt_publish_snapshot(regclass) FROM PUBLIC;
REVOKE EXECUTE ON FUNCTION ngt_drop_snapshot(regclass) FROM PUBLIC;

CREATE FUNCTION ngt_gc_snapshots() RETURNS jsonb
AS 'MODULE_PATHNAME', 'pgngt_gc_snapshots'
LANGUAGE C VOLATILE PARALLEL UNSAFE;
REVOKE EXECUTE ON FUNCTION ngt_gc_snapshots() FROM PUBLIC;

CREATE FUNCTION ngt_snapshot_gc_trigger() RETURNS event_trigger
AS 'MODULE_PATHNAME', 'pgngt_snapshot_gc_trigger'
LANGUAGE C VOLATILE PARALLEL UNSAFE;
REVOKE EXECUTE ON FUNCTION ngt_snapshot_gc_trigger() FROM PUBLIC;

CREATE EVENT TRIGGER pg_ngt_snapshot_gc ON ddl_command_end
EXECUTE FUNCTION ngt_snapshot_gc_trigger();
