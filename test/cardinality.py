"""No mandatory count cap; explicit guards and bounded native build calls."""
from cache_concurrency import Session
from integration import sql


def main():
    sql("""
        CREATE TABLE build_batch_items (id integer, embedding vector(3));
        CREATE INDEX ON build_batch_items USING ngt (embedding vector_l2_ops);
    """)
    with Session() as session:
        total = 0
        for added, calls in ((1, 1), (512, 1), (513, 2)):
            sql(f"""
                INSERT INTO build_batch_items SELECT i, ('[' || i || ',0,0]')::vector
                    FROM generate_series({total + 1},{total + added}) i;
            """)
            total += added
            before = session.stats()
            assert session.nearest(total, table="build_batch_items") == [str(total)]
            after = session.stats()
            assert after["native_build_calls"] - before["native_build_calls"] == calls, after
            assert after["pending_registrations"] == 0
            assert session.nearest(total, table="build_batch_items") == [str(total)]
            assert session.stats()["native_build_calls"] == after["native_build_calls"]
    sql("DROP TABLE build_batch_items;")
    sql("""
        CREATE TABLE cardinality_items (id integer, embedding vector(3));
        INSERT INTO cardinality_items SELECT i, ('[' || i || ',0,0]')::vector
            FROM generate_series(1,18000) i;
        CREATE INDEX cardinality_ngt ON cardinality_items USING ngt (embedding vector_l2_ops);
    """)
    with Session() as session:
        session.stats()  # Load the extension in this new backend before SHOW.
        # The 80k-phase incremental refresh exceeds the 10s session default on
        # slower CI runners (the 40k phase passes); give the native builds room.
        session.query("SET statement_timeout='120s';")
        assert session.query("SHOW ngt.max_scan_vectors;") == ["0"]
        session.query("SET ngt.distance_mode=native;")
        before = session.stats()
        assert session.nearest(18000, table="cardinality_items") == ["18000"]
        first = session.stats()
        assert first["cached_vectors"] == 18000
        assert first["builds"] == before["builds"] + 1
        assert first["native_build_calls"] - before["native_build_calls"] == 36

        # A caller may still choose a count guard, including values beyond the
        # former one-million configuration ceiling. This is not a 10M-data test.
        session.query("SET ngt.max_scan_vectors=10000000;")
        assert session.query("SHOW ngt.max_scan_vectors;") == ["10000000"]
        session.query("SET ngt.max_scan_vectors=1000;")
        assert session.query("""
            DO $$ BEGIN
                PERFORM id FROM cardinality_items ORDER BY embedding <-> '[0,0,0]' LIMIT 1;
                RAISE EXCEPTION 'the requested guard was not enforced';
            EXCEPTION WHEN program_limit_exceeded THEN NULL; END $$;
        """) == []
        session.query("RESET ngt.max_scan_vectors;")
        assert session.nearest(18000, table="cardinality_items") == ["18000"]

        sql("""
            INSERT INTO cardinality_items SELECT i, ('[' || i || ',0,0]')::vector
                FROM generate_series(18001,40000) i;
        """)
        before = session.stats()
        assert session.nearest(40000, table="cardinality_items") == ["40000"]
        after = session.stats()
        assert after["cached_vectors"] == 40000
        assert after["builds"] == before["builds"]
        assert after["incremental_refreshes"] == before["incremental_refreshes"] + 1
        assert after["native_build_calls"] - before["native_build_calls"] == 43

        # Above 512*64 pending IDs, adaptive batching still bounds calls at 64.
        sql("""
            INSERT INTO cardinality_items SELECT i, ('[' || i || ',0,0]')::vector
                FROM generate_series(40001,80000) i;
        """)
        before = session.stats()
        assert session.nearest(80000, table="cardinality_items") == ["80000"]
        after = session.stats()
        assert after["cached_vectors"] == 80000
        assert after["builds"] == before["builds"]
        assert after["native_build_calls"] - before["native_build_calls"] == 64
    sql("DROP TABLE cardinality_items;")
    print("Cardinality tests passed (1/512/513 additions: 1/1/2 build calls, 18K/40K/80K vectors, explicit guards, adaptive 64-call bound).")


if __name__ == "__main__":
    main()
