"""ID reuse, sparse mappings, snapshot eligibility and failed mutable refreshes."""
from cache_concurrency import Session
from integration import sql


def main():
    sql("""
        CREATE TABLE reuse_items (id integer PRIMARY KEY, embedding vector(3));
        INSERT INTO reuse_items SELECT i, ('[' || i || ',0,0]')::vector FROM generate_series(1,600) i;
        CREATE INDEX ON reuse_items USING ngt (embedding vector_l2_ops);
    """)
    with Session() as session:
        session.query("SET ngt.distance_mode=native;")
        assert session.nearest(600, table="reuse_items") == ["600"]
        initial = session.stats()
        assert initial["cached_vectors"] == initial["cached_max_id"] == 600
        sql("DELETE FROM reuse_items WHERE id=1;")
        sql("VACUUM reuse_items;")
        sql("INSERT INTO reuse_items VALUES (10001,'[-1,0,0]');")
        assert session.nearest(-1, table="reuse_items") == ["10001"]
        reused = session.stats()
        assert reused["cached_vectors"] == reused["cached_max_id"] == 600
        assert reused["builds"] == initial["builds"]
        assert reused["id_reuses"] == initial["id_reuses"] + 1
        assert reused["native_removals"] == initial["native_removals"] + 1
        assert reused["native_build_calls"] == initial["native_build_calls"] + 1
        assert reused["pending_registrations"] == 0

        for cycle in range(10):
            sql("DELETE FROM reuse_items WHERE id=10001;")
            sql("VACUUM reuse_items;")
            value = -cycle - 2
            sql(f"INSERT INTO reuse_items VALUES (10001,'[{value},0,0]');")
            assert session.nearest(value, table="reuse_items") == ["10001"]
            stats = session.stats()
            assert stats["builds"] == initial["builds"]
            assert stats["cached_vectors"] == stats["cached_max_id"] == 600
            assert stats["pending_registrations"] == 0

        # Delete-only refresh performs native removal but no graph construction.
        sql("DELETE FROM reuse_items WHERE id=600;")
        sql("VACUUM reuse_items;")
        before = session.stats()
        assert session.nearest(599, table="reuse_items") == ["599"]
        sparse = session.stats()
        assert sparse["cached_vectors"] == 599 and sparse["cached_max_id"] == 600
        assert sparse["native_build_calls"] == before["native_build_calls"]
        sql("INSERT INTO reuse_items VALUES (20000,'[1000,0,0]');")
        assert session.nearest(1000, table="reuse_items") == ["20000"]

        # A valid ID can exceed the live count. Results and seen arrays must be
        # bounded by max_id, not by live_count.
        sql("DELETE FROM reuse_items WHERE id BETWEEN 2 AND 100;")
        sql("VACUUM reuse_items;")
        assert session.nearest(1000, table="reuse_items") == ["20000"]
        sparse = session.stats()
        assert sparse["cached_vectors"] == 501 and sparse["cached_max_id"] == 600
        sql("""
            INSERT INTO reuse_items SELECT i, ('[' || (i-28000) || ',0,0]')::vector
            FROM generate_series(30000,30049) i;
        """)
        before = session.stats()
        assert session.nearest(2000, table="reuse_items") == ["30000"]
        batch = session.stats()
        assert batch["cached_vectors"] == 551 and batch["cached_max_id"] == 600
        assert batch["id_reuses"] == before["id_reuses"] + 50
        assert batch["native_build_calls"] == before["native_build_calls"] + 1

        sql("DELETE FROM reuse_items;")
        sql("VACUUM reuse_items;")
        before = session.stats()
        assert session.nearest(table="reuse_items") == []
        empty = session.stats()
        assert empty["cached_vectors"] == 0 and empty["cached_max_id"] == 600
        assert empty["native_build_calls"] == before["native_build_calls"]
        sql("INSERT INTO reuse_items VALUES (90000,'[7,0,0]');")
        assert session.nearest(7, table="reuse_items") == ["90000"]
        assert session.stats()["cached_vectors"] == 1
        assert session.stats()["cached_max_id"] == 600

        # Removal + reused registration can fail before construction. Discard
        # all derived state; do not publish a half-updated ID-to-TID map.
        sql("DELETE FROM reuse_items;")
        sql("VACUUM reuse_items;")
        sql("INSERT INTO reuse_items VALUES (90001,'[8,0,0]'),(90002,'[9,0,0]');")
        session.query("SET ngt.max_scan_vectors=1;")
        session.query("""
            DO $$ BEGIN
                PERFORM id FROM reuse_items ORDER BY embedding <-> '[0,0,0]' LIMIT 1;
            EXCEPTION WHEN program_limit_exceeded THEN NULL; END $$;
        """)
        failed = session.stats()
        assert failed["cached_graphs"] == failed["active_graphs"] == failed["pending_registrations"] == 0
        session.query("RESET ngt.max_scan_vectors;")
        assert session.nearest(8, table="reuse_items") == ["90001"]
        assert session.stats()["cached_max_id"] == 2  # Fresh compact namespace.
    sql("DROP TABLE reuse_items;")

    # An idle cache is not permission to delete versions needed by a repeatable
    # read snapshot. PostgreSQL VACUUM determines actual eligibility.
    sql("""
        CREATE TABLE reuse_snapshot (id integer, embedding vector(3));
        INSERT INTO reuse_snapshot VALUES (1,'[1,0,0]'),(2,'[2,0,0]'),(3,'[3,0,0]');
        CREATE INDEX ON reuse_snapshot USING ngt (embedding vector_l2_ops);
    """)
    with Session() as old:
        old.query("BEGIN ISOLATION LEVEL REPEATABLE READ; SET ngt.search_candidates=1;")
        assert old.nearest(1, table="reuse_snapshot") == ["1"]
        before = old.stats()
        sql("DELETE FROM reuse_snapshot WHERE id=1;")
        sql("VACUUM reuse_snapshot;")
        sql("INSERT INTO reuse_snapshot VALUES (10,'[0,0,0]');")
        assert old.nearest(0, table="reuse_snapshot") == ["1"]
        assert old.stats()["native_removals"] == before["native_removals"]
        old.query("COMMIT;")
        sql("VACUUM reuse_snapshot;")
        assert old.nearest(0, table="reuse_snapshot") == ["10"]
        assert old.stats()["native_removals"] > before["native_removals"]
    sql("DROP TABLE reuse_snapshot;")

    # Use one record per index page so VACUUM can remove page 1 while a cursor
    # pins page 3. The old graph must stay immutable while a new query builds a
    # different ID namespace after deletion/insertion.
    sql("""
        CREATE TABLE reuse_cursor (id integer, embedding vector(2000));
        INSERT INTO reuse_cursor VALUES
            (1,array_fill(0::real,ARRAY[2000])::vector),
            (2,array_fill(10::real,ARRAY[2000])::vector),
            (3,array_fill(20::real,ARRAY[2000])::vector);
        CREATE INDEX ON reuse_cursor USING ngt (embedding vector_l2_ops);
    """)
    with Session() as reader:
        reader.query("SELECT id FROM reuse_cursor ORDER BY embedding <-> array_fill(20::real,ARRAY[2000])::vector LIMIT 1;")
        sql("DELETE FROM reuse_cursor WHERE id=1;")
        assert reader.query("""
            BEGIN;
            DECLARE r NO SCROLL CURSOR FOR SELECT id FROM reuse_cursor
                ORDER BY embedding <-> array_fill(20::real,ARRAY[2000])::vector LIMIT 3;
            FETCH 1 FROM r;
        """) == ["3"]
        before = reader.stats()
        sql("VACUUM reuse_cursor;", setup="SET statement_timeout='2s';")
        sql("INSERT INTO reuse_cursor VALUES (4,array_fill(30::real,ARRAY[2000])::vector);")
        assert reader.query("SELECT id FROM reuse_cursor ORDER BY embedding <-> array_fill(30::real,ARRAY[2000])::vector LIMIT 1;") == ["4"]
        during = reader.stats()
        assert during["active_graphs"] == 1 and during["builds"] == before["builds"] + 1
        assert during["native_removals"] == before["native_removals"]
        assert reader.query("FETCH ALL FROM r;") == ["2"]
        reader.query("CLOSE r; COMMIT;")
        assert reader.stats()["active_graphs"] == 0
    sql("DROP TABLE reuse_cursor;")
    print("ID reuse tests passed (stable high water, sparse IDs, pending low-ID builds, empty graph, failure cleanup, MVCC, active cursors).")


if __name__ == "__main__":
    main()
