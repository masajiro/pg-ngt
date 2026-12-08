"""Deduplication work is independent of max_id; promotion and cleanup are safe."""
from cache_concurrency import Session
from integration import sql


def contexts(session):
    return int(session.query("""
        SELECT count(*) FROM pg_backend_memory_contexts
        WHERE name='pg_ngt candidate ID set';
    """)[0])


def main():
    sql("""
        CREATE TABLE search_small (id integer, embedding vector(3));
        INSERT INTO search_small SELECT i, ('[' || i || ',0,0]')::vector FROM generate_series(1,64) i;
        CREATE INDEX ON search_small USING ngt (embedding vector_l2_ops);
        CREATE TABLE search_large (id integer, embedding vector(3));
        INSERT INTO search_large SELECT i, ('[' || i || ',0,0]')::vector FROM generate_series(1,20000) i;
        CREATE INDEX ON search_large USING ngt (embedding vector_l2_ops);
    """)
    with Session() as session:
        session.query("SET ngt.distance_mode=native;")
        assert session.nearest(64, table="search_small") == ["64"]
        small = session.stats()
        assert small["seen_last_ids"] == 1 and small["seen_last_max_id"] == 64
        assert small["seen_last_bytes"] == 64
        assert session.nearest(20000, table="search_large") == ["20000"]
        large = session.stats()
        assert large["seen_last_ids"] == 1 and large["seen_last_max_id"] == 20000
        assert large["seen_last_bytes"] == small["seen_last_bytes"]
        assert large["seen_hash_promotions"] == small["seen_hash_promotions"]

        session.query("SET ngt.search_candidates=2; SET ngt.max_candidates=10000;")
        filtered = session.query("""
            SELECT id FROM search_large WHERE id % 997=0
            ORDER BY embedding <-> '[0,0,0]' LIMIT 5;
        """)
        assert filtered == ["997", "1994", "2991", "3988", "4985"], filtered
        grown = session.stats()
        assert grown["seen_hash_promotions"] > large["seen_hash_promotions"]
        assert grown["seen_last_ids"] > 16 and grown["seen_last_bytes"] > 64
        assert contexts(session) == 0

        # A promoted set must be reset for parameterized index rescans.
        assert session.query("""
            SET enable_material=off;
            SELECT string_agg(n.id::text, ',' ORDER BY q.id) FROM
                (VALUES (1,'[0,0,0]'::vector),(2,'[20000,0,0]'::vector)) q(id,v)
                CROSS JOIN LATERAL (SELECT id FROM search_large WHERE id % 997=0
                    ORDER BY embedding <-> q.v LIMIT 1) n;
        """) == ["997,19940"]
        assert contexts(session) == 0

        # An executor error after >16 rows frees the promoted set and releases
        # graph references even when caught in a PL/pgSQL subtransaction.
        session.query("""
            DO $$ BEGIN
                PERFORM id FROM search_large WHERE id<=100 OR 1/(id-id)>0
                    ORDER BY embedding <-> '[0,0,0]' LIMIT 200;
                RAISE EXCEPTION 'expected division by zero';
            EXCEPTION WHEN division_by_zero THEN NULL; END $$;
        """)
        assert contexts(session) == 0
        assert session.stats()["active_graphs"] == 0
        assert session.nearest(20000, table="search_large") == ["20000"]
        assert session.stats()["seen_last_bytes"] == 64

        session.query("""
            BEGIN;
            DECLARE s NO SCROLL CURSOR FOR SELECT id FROM search_large
                ORDER BY embedding <-> '[0,0,0]' LIMIT 1000;
            FETCH 200 FROM s;
        """)
        assert contexts(session) == 1
        session.query("SELECT ngt_clear_cache();")
        assert session.query("FETCH 1 FROM s;") == ["201"]
        session.query("CLOSE s; COMMIT;")
        assert contexts(session) == 0

        # Retain a high-water ID after removing other objects. Neither a sparse
        # namespace nor an empty graph needs a max_id-sized seen allocation.
        session.nearest(20000, table="search_large")
        sql("DELETE FROM search_large WHERE id<20000;")
        sql("VACUUM search_large;")
        session.query("SET statement_timeout='60s';")
        assert session.nearest(20000, table="search_large") == ["20000"]
        sparse = session.stats()
        assert sparse["cached_vectors"] == 1 and sparse["cached_max_id"] == 20000
        assert sparse["seen_last_ids"] == 1 and sparse["seen_last_bytes"] == 64
        sql("DELETE FROM search_large;")
        sql("VACUUM search_large;")
        assert session.nearest(table="search_large") == []
        empty = session.stats()
        # An empty SQL result can still attempt an invisible candidate, or
        # choose a non-NGT plan. The metric is the last observed ID set.
        assert empty["seen_last_ids"] <= 1 and empty["seen_last_bytes"] == 64, empty
        assert contexts(session) == 0
    sql("DROP TABLE search_small, search_large;")
    print("Search-memory tests passed (64 bytes for max_id 64/20000, lazy hash growth, rescans, executor-error cleanup, cursors, sparse IDs).")


if __name__ == "__main__":
    main()
