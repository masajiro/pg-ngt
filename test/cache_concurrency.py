"""Backend graph lifetime, invalidation, iterative search and concurrent writes.

Uses original fixed SQL test fixtures and PostgreSQL's public SQL/API behavior;
no pgvector ANN implementation or tests are copied.
"""
from concurrent.futures import ThreadPoolExecutor
import json
import subprocess

from integration import sql


class Session:
    def __enter__(self):
        self.process = subprocess.Popen(
            ["psql", "-X", "-qAt", "-v", "ON_ERROR_STOP=1"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        self.sequence = 0
        self.query("SET statement_timeout='10s'; SET enable_seqscan=off;")
        return self

    def query(self, statement):
        self.sequence += 1
        marker = f"__pg_ngt_sync_{self.sequence}__"
        # psql processes this meta-command only after the preceding SQL has
        # completed (including ReadyForQuery). A SELECT marker's DataRow can
        # arrive before its transaction snapshot has been released.
        self.process.stdin.write(statement + f"\n\\echo {marker}\n")
        self.process.stdin.flush()
        lines = []
        while True:
            line = self.process.stdout.readline()
            if not line:
                raise AssertionError(self.process.stderr.read())
            if line.strip() == marker:
                return lines
            if line.strip():
                lines.append(line.strip())

    def stats(self):
        return json.loads(self.query("SELECT ngt_cache_stats();")[0])

    def nearest(self, value=0.1, table="cache_items", limit=1):
        return self.query(
            f"SELECT id FROM {table} ORDER BY embedding <-> '[{value},0,0]' LIMIT {limit};"
        )

    def __exit__(self, exc_type, exc, traceback):
        if self.process.poll() is None:
            self.process.stdin.write("\\q\n")
            self.process.stdin.flush()
            try:
                _, self.stderr = self.process.communicate(timeout=15)
            except subprocess.TimeoutExpired:
                self.process.kill()
                _, self.stderr = self.process.communicate()
        if exc_type is None:
            assert self.process.returncode == 0


def main():
    sql("""
        CREATE TABLE cache_items (id integer PRIMARY KEY, embedding vector(3));
        INSERT INTO cache_items SELECT i, ('[' || i || ',0,0]')::vector FROM generate_series(1,300) i;
        CREATE INDEX cache_items_ngt ON cache_items USING ngt (embedding vector_l2_ops);
        CREATE TABLE cache_other (id integer, embedding vector(3));
        INSERT INTO cache_other VALUES (1,'[1,0,0]'), (2,'[2,0,0]');
        CREATE INDEX ON cache_other USING ngt (embedding vector_l2_ops);
    """)
    with Session() as session:
        session.query("SELECT ngt_clear_cache();")
        before = session.stats()
        assert session.nearest() == ["1"]
        cold = session.stats()
        assert cold["builds"] == before["builds"] + 1
        assert session.nearest(2) == ["2"]
        warm = session.stats()
        assert warm["builds"] == cold["builds"] and warm["hits"] == cold["hits"] + 1
        assert warm["active_graphs"] == 0
        assert session.nearest(300) == ["300"]  # beyond the first native build batch

        # Errors after acquiring a cache reference must release it, including
        # caught subtransaction errors in PL/pgSQL.
        session.query("""
            DO $$ BEGIN
                PERFORM id FROM cache_items ORDER BY embedding <-> '[1,2]' LIMIT 1;
            EXCEPTION WHEN data_exception THEN NULL; END $$;
        """)
        assert session.stats()["active_graphs"] == 0
        session.query("SET ngt.max_scan_vectors=1;")
        session.query("""
            DO $$ BEGIN
                PERFORM id FROM cache_items ORDER BY embedding <-> '[0,0,0]' LIMIT 1;
            EXCEPTION WHEN program_limit_exceeded THEN NULL; END $$;
        """)
        assert session.stats()["active_graphs"] == 0
        session.query("SELECT ngt_clear_cache();")
        session.query("""
            DO $$ BEGIN
                PERFORM id FROM cache_items ORDER BY embedding <-> '[0,0,0]' LIMIT 1;
            EXCEPTION WHEN program_limit_exceeded THEN NULL; END $$;
        """)
        assert session.stats()["cached_graphs"] == 0
        session.query("RESET ngt.max_scan_vectors;")

        # Iteration fills a selective WHERE query without duplicates or an
        # out-of-order result, while the off switch retains bounded ANN behavior.
        session.query("SET ngt.search_candidates=2; SET ngt.max_candidates=1000;")
        before = session.stats()
        filtered = session.query("""
            SELECT id FROM cache_items WHERE id % 50 = 0
            ORDER BY embedding <-> '[0.1,0,0]' LIMIT 3;
        """)
        assert filtered == ["50", "100", "150"], filtered
        assert session.stats()["expansions"] > before["expansions"]
        session.query("SET ngt.iterative_scan=off;")
        assert session.query("""
            SELECT id FROM cache_items WHERE id % 50 = 0
            ORDER BY embedding <-> '[0.1,0,0]' LIMIT 3;
        """) == []
        session.query("RESET ngt.iterative_scan; RESET ngt.search_candidates;")

        # Committed writes in a different backend invalidate a previously warm
        # graph via the WAL-persisted metapage generation.
        assert session.nearest() == ["1"]
        before = session.stats()
        sql("INSERT INTO cache_items VALUES (0, '[0,0,0]');")
        assert session.nearest() == ["0"]
        refreshed = session.stats()
        assert refreshed["builds"] == before["builds"]
        assert refreshed["incremental_refreshes"] == before["incremental_refreshes"] + 1
        sql("DELETE FROM cache_items WHERE id=0;")
        sql("VACUUM cache_items;")
        before = session.stats()
        assert session.nearest() == ["1"]
        pruned = session.stats()
        assert pruned["builds"] == before["builds"]
        assert pruned["native_removals"] > before["native_removals"]
        sql("REINDEX INDEX cache_items_ngt;")
        before = session.stats()
        assert session.nearest() == ["1"]
        assert session.stats()["builds"] == before["builds"] + 1
        sql("ALTER INDEX cache_items_ngt SET (edge_size_for_creation=12);")
        before = session.stats()
        assert session.nearest() == ["1"]
        assert session.stats()["builds"] == before["builds"] + 1

        # LRU retention and a zero-retention policy.
        session.query("SET ngt.cache_entries=1;")
        session.nearest(table="cache_other")
        assert session.stats()["cached_graphs"] == 1
        before = session.stats()
        session.nearest()
        assert session.stats()["builds"] == before["builds"] + 1
        session.query("SET ngt.cache_entries=0;")
        before = session.stats()
        session.nearest()
        session.nearest()
        after = session.stats()
        assert after["builds"] == before["builds"] + 2 and after["cached_graphs"] == 0
        session.query("SET ngt.cache_entries=1;")

        # Explicit clearing or generation changes must not free a graph still
        # referenced by a cursor. A nested scan may use a newer graph safely.
        session.query("""
            BEGIN;
            DECLARE c NO SCROLL CURSOR FOR SELECT id FROM cache_items
                ORDER BY embedding <-> '[0.1,0,0]' LIMIT 3;
            FETCH 1 FROM c;
        """)
        assert session.stats()["active_graphs"] == 1
        session.query("SELECT ngt_clear_cache();")
        assert session.stats()["active_graphs"] == 1
        sql("INSERT INTO cache_items VALUES (0, '[0,0,0]');")
        assert session.nearest() == ["0"]
        assert session.stats()["active_graphs"] == 1
        assert session.query("FETCH 1 FROM c;") == ["2"]
        session.query("CLOSE c; COMMIT;")
        assert session.stats()["active_graphs"] == 0
        sql("DELETE FROM cache_items WHERE id=0;")
        sql("VACUUM cache_items;")

        # TRUNCATE replaces the index storage identity, even when a new
        # generation number happens to resemble the old one.
        sql("TRUNCATE cache_other;")
        assert session.nearest(table="cache_other") == []
        sql("INSERT INTO cache_other VALUES (99,'[0,0,0]');")
        assert session.nearest(table="cache_other") == ["99"]

        # A relation created and truncated in one transaction may use a different
        # storage replacement path. Invalidation must prevent suffix-refreshing
        # a cached old record over an overwritten heap/index position.
        session.query("""
            BEGIN;
            CREATE TABLE cache_txtruncate (id integer, embedding vector(3));
            INSERT INTO cache_txtruncate VALUES (1,'[0,0,0]');
            CREATE INDEX ON cache_txtruncate USING ngt (embedding vector_l2_ops);
        """)
        assert session.nearest(table="cache_txtruncate") == ["1"]
        session.query("""
            TRUNCATE cache_txtruncate;
            INSERT INTO cache_txtruncate VALUES (100,'[100,0,0]'), (2,'[1,0,0]');
        """)
        assert session.nearest(table="cache_txtruncate", limit=2) == ["2", "100"]
        session.query("DROP TABLE cache_txtruncate; COMMIT;")

    # While VACUUM waits on an outer cursor's page pin, it must not hold the
    # metapage lock: inserts and nested scans must still complete.
    sql("DELETE FROM cache_items WHERE id=1;")
    with Session() as reader:
        reader.query("""
            BEGIN;
            DECLARE c NO SCROLL CURSOR FOR SELECT id FROM cache_items
                ORDER BY embedding <-> '[0.1,0,0]' LIMIT 3;
            FETCH 1 FROM c;
        """)
        with ThreadPoolExecutor(max_workers=1) as pool:
            vacuum = pool.submit(sql, "VACUUM cache_items;", check=False,
                                 setup="SET statement_timeout='2s';")
            sql("INSERT INTO cache_items VALUES (1001,'[400,0,0]');", setup="SET statement_timeout='1s';")
            assert reader.nearest(2) == ["2"]
            blocked = vacuum.result(timeout=10)
            assert blocked.returncode != 0 and "statement timeout" in blocked.stderr, blocked
        reader.query("CLOSE c; COMMIT;")
    sql("INSERT INTO cache_items VALUES (1,'[1,0,0]');")
    sql("VACUUM cache_items;")

    # Repeated readers race real updates, deletes, insertions, and VACUUM.
    # Check each returned row's actual distance rather than requiring exact ANN recall.
    def read_workload():
        with Session() as reader:
            reader.query("SET ngt.search_candidates=2;")
            for _ in range(25):
                rows = reader.query("""
                    SELECT json_build_object('id',id,'distance',embedding <-> '[0,0,0]')
                    FROM cache_items ORDER BY embedding <-> '[0,0,0]' LIMIT 5;
                """)
                rows = [json.loads(row) for row in rows]
                assert len(rows) == 5, rows
                assert len({row['id'] for row in rows}) == 5, rows
                distances = [row['distance'] for row in rows]
                assert distances == sorted(distances), rows

    def write_workload():
        with Session() as writer:
            for i in range(15):
                writer.query(f"UPDATE cache_items SET embedding='[{0.5 if i % 2 else 1},0,0]' WHERE id=1;")
                writer.query("DELETE FROM cache_items WHERE id=2;")
                writer.query("INSERT INTO cache_items VALUES (2,'[2,0,0]');")
                writer.query("VACUUM cache_items;")

    with ThreadPoolExecutor(max_workers=2) as pool:
        reads = pool.submit(read_workload)
        writes = pool.submit(write_workload)
        reads.result(timeout=60)
        writes.result(timeout=60)

    # A failed incremental refresh must discard the partially modified native
    # graph, rather than retaining it with the old generation.
    with Session() as session:
        session.nearest()
        live = session.stats()["cached_vectors"]
        session.query(f"SET ngt.max_scan_vectors={live};")
        sql("INSERT INTO cache_items VALUES (2000,'[500,0,0]');")
        session.query("""
            DO $$ BEGIN
                PERFORM id FROM cache_items ORDER BY embedding <-> '[0,0,0]' LIMIT 1;
            EXCEPTION WHEN program_limit_exceeded THEN NULL; END $$;
        """)
        failed = session.stats()
        assert failed["active_graphs"] == 0 and failed["cached_graphs"] == 0, failed
        session.query("RESET ngt.max_scan_vectors;")
        assert len(session.nearest()) == 1
    sql("DELETE FROM cache_items WHERE id=2000;")
    sql("VACUUM cache_items;")

    # Updating an unindexed column can form a HOT chain. A retained root TID
    # must still fetch the new visible tuple without changing the graph.
    sql("""
        CREATE TABLE cache_hot (id integer PRIMARY KEY, description text, embedding vector(3))
            WITH (fillfactor=50);
        INSERT INTO cache_hot SELECT i, 'old', ('[' || i || ',0,0]')::vector FROM generate_series(1,20) i;
        CREATE INDEX ON cache_hot USING ngt (embedding vector_l2_ops);
    """)
    with Session() as clean_reader:
        clean_reader.query("""
            BEGIN;
            DECLARE h NO SCROLL CURSOR FOR SELECT id FROM cache_hot
                ORDER BY embedding <-> '[0,0,0]' LIMIT 2;
            FETCH 1 FROM h;
        """)
        # No dead references: statistics collection must not wait on the pin.
        sql("VACUUM cache_hot;", setup="SET statement_timeout='200ms';")
        clean_reader.query("CLOSE h; COMMIT;")
    with Session() as session:
        assert session.query("SELECT description FROM cache_hot ORDER BY embedding <-> '[0,0,0]' LIMIT 1;") == ["old"]
        before = session.stats()
        session.query("BEGIN; UPDATE cache_hot SET description='new' WHERE id=1;")
        assert int(session.query("SELECT pg_stat_get_xact_tuples_hot_updated('cache_hot'::regclass);")[0]) > 0
        assert session.query("SELECT description FROM cache_hot ORDER BY embedding <-> '[0,0,0]' LIMIT 1;") == ["new"]
        assert session.stats()["builds"] == before["builds"]
        session.query("COMMIT;")
        sql("DELETE FROM cache_hot WHERE id=1;")
        sql("VACUUM cache_hot;")
        sql("INSERT INTO cache_hot VALUES (1,'reused','[0.1,0,0]');")
        assert session.query("SELECT description FROM cache_hot ORDER BY embedding <-> '[0,0,0]' LIMIT 1;") == ["reused"]

    # Cancel a cold graph build; PostgreSQL raises its error only between native
    # calls, and the incomplete graph must not escape into the backend cache.
    sql("""
        CREATE TABLE cache_cancel (id integer, embedding vector(32));
        INSERT INTO cache_cancel SELECT i, array_fill(i::real, ARRAY[32])::vector
            FROM generate_series(1,10000) i;
        CREATE INDEX ON cache_cancel USING ngt (embedding vector_l2_ops);
    """)
    with Session() as cancelled:
        before = cancelled.stats()
        cancelled.query(
            "\\set ON_ERROR_STOP off\nSET statement_timeout='5ms';\n"
            "SELECT id FROM cache_cancel ORDER BY embedding <-> array_fill(0::real,ARRAY[32])::vector LIMIT 1;\n"
            "SET statement_timeout='10s';\n\\set ON_ERROR_STOP on\n"
        )
        after = cancelled.stats()
        assert after["builds"] == before["builds"] and after["cached_graphs"] == 0 and after["active_graphs"] == 0, after
    assert "statement timeout" in cancelled.stderr, cancelled.stderr
    sql("DROP TABLE cache_hot, cache_cancel;")
    sql("DROP TABLE cache_items, cache_other;")
    print("Cache/concurrency tests passed (warm reuse, incremental refresh, iteration, generations, LRU, concurrent VACUUM, HOT, cancellation).")


if __name__ == "__main__":
    main()
