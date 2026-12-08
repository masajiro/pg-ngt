"""Incremental deletion logs: scaling, cursor independence, WAL and compaction."""
import os
from pathlib import Path
import subprocess
import sys

from cache_concurrency import Session
from integration import sql


def main():
    work = Path(sys.argv[1])
    sql("""
        CREATE TABLE log_items (id integer PRIMARY KEY, embedding vector(3));
        INSERT INTO log_items SELECT i, ('[' || i || ',0,0]')::vector FROM generate_series(1,6000) i;
        CREATE INDEX log_ngt ON log_items USING ngt (embedding vector_l2_ops);
    """)
    with Session() as first, Session() as second:
        first.query("SET ngt.distance_mode=native;")
        second.query("SET ngt.distance_mode=native;")
        assert first.nearest(6000, table="log_items") == ["6000"]
        assert second.nearest(6000, table="log_items") == ["6000"]
        a = first.stats()
        b = second.stats()
        sql("DELETE FROM log_items WHERE id=10;")
        sql("VACUUM log_items;")
        assert first.nearest(6000, table="log_items") == ["6000"]
        done = first.stats()
        assert done["builds"] == a["builds"]
        assert done["delete_record_checks"] - a["delete_record_checks"] == 1
        assert done["delete_log_events"] - a["delete_log_events"] == 1
        assert second.nearest(6000, table="log_items") == ["6000"]
        done = second.stats()
        assert done["delete_record_checks"] - b["delete_record_checks"] == 1
        assert done["delete_log_events"] - b["delete_log_events"] == 1

        # Cold caches start at the captured log boundary rather than replaying
        # deletions for vectors they did not load.
        with Session() as cold:
            cold.nearest(6000, table="log_items")
            assert cold.stats()["delete_log_events"] == 0
            before = cold.stats()
            sql("DELETE FROM log_items WHERE id=20;")
            sql("VACUUM log_items;")
            cold.nearest(6000, table="log_items")
            assert cold.stats()["delete_log_events"] - before["delete_log_events"] == 1

        first.nearest(6000, table="log_items")
        before = first.stats()
        sql("DELETE FROM log_items WHERE id <= 1000;")
        sql("VACUUM log_items;")
        assert first.nearest(1001, table="log_items") == ["1001"]
        bulk = first.stats()
        assert bulk["cached_vectors"] == 5000
        assert bulk["delete_log_events"] - before["delete_log_events"] == 998
        assert bulk["delete_record_checks"] - before["delete_record_checks"] == 998
        assert bulk["delete_log_pages"] - before["delete_log_pages"] >= 2

        # Log pages sit between old and newly allocated data pages. Suffix and
        # cold loaders must skip them, not interpret log entries as vectors.
        sql("""
            INSERT INTO log_items SELECT i, ('[' || i || ',0,0]')::vector
                FROM generate_series(6001,15000) i;
        """)
        assert first.nearest(15000, table="log_items") == ["15000"]
        assert first.stats()["cached_vectors"] == 14000
        assert second.nearest(15000, table="log_items") == ["15000"]
        with Session() as fresh:
            assert fresh.nearest(15000, table="log_items") == ["15000"]
            assert fresh.stats()["cached_vectors"] == 14000
        sql("DELETE FROM log_items WHERE id=15000;")
        sql("VACUUM log_items;")
        before = first.stats()
        assert first.nearest(14999, table="log_items") == ["14999"]
        assert first.stats()["delete_record_checks"] - before["delete_record_checks"] == 1
        sql("REINDEX INDEX log_ngt;")
        assert first.nearest(14999, table="log_items") == ["14999"]
        assert first.stats()["cached_max_id"] == 13999
    sql("DROP TABLE log_items;")

    sql("""
        CREATE TABLE log_churn (id integer PRIMARY KEY, embedding vector(3));
        INSERT INTO log_churn VALUES (1,'[1,0,0]'),(2,'[2,0,0]');
        CREATE INDEX ON log_churn USING ngt (embedding vector_l2_ops);
    """)
    with Session() as reader, Session() as writer:
        reader.nearest(1, table="log_churn")
        for cycle in range(300):
            writer.query("DELETE FROM log_churn WHERE id=1;")
            writer.query("VACUUM log_churn;")
            writer.query(f"INSERT INTO log_churn VALUES (1,'[{cycle+10},0,0]');")
            before = reader.stats()
            assert reader.nearest(cycle+10, table="log_churn") == ["1"]
            after = reader.stats()
            assert after["cached_vectors"] == after["cached_max_id"] == 2
            assert after["delete_record_checks"] - before["delete_record_checks"] == 1
        assert reader.stats()["cached_reverse_entries"] < 128
    sql("DROP TABLE log_churn;")

    # Replay a multi-page deletion log and its atomically paired data flags.
    sql("""
        CREATE TABLE log_recovery (id integer, embedding vector(3));
        INSERT INTO log_recovery SELECT i, ('[' || i || ',0,0]')::vector FROM generate_series(1,1200) i;
        CREATE INDEX ON log_recovery USING ngt (embedding vector_l2_ops);
        CREATE TABLE log_wal_flush (id integer);
    """)
    sql("CHECKPOINT;")
    sql("DELETE FROM log_recovery WHERE id <= 1000;")
    sql("VACUUM log_recovery;")
    # VACUUM need not force its maintenance WAL to disk before returning.
    # A synchronous commit flushes preceding WAL without checkpointing pages.
    sql("INSERT INTO log_wal_flush VALUES (1);")
    subprocess.run(["pg_ctl", "-D", str(work / "data"), "-m", "immediate", "-w", "stop"], check=True)
    subprocess.run([
        "pg_ctl", "-D", str(work / "data"), "-l", str(work / "server.log"),
        "-o", f"-k {work} -p {os.environ['PGPORT']} -c listen_addresses='' -c huge_pages=off -c io_method=sync",
        "-w", "start",
    ], check=True)
    with Session() as recovered:
        assert recovered.nearest(1001, table="log_recovery") == ["1001"]
        recovered_state = recovered.stats()
        assert recovered_state["cached_vectors"] == 200, recovered_state
        before = recovered.stats()
        sql("DELETE FROM log_recovery WHERE id=1001;")
        sql("VACUUM log_recovery;")
        assert recovered.nearest(1002, table="log_recovery") == ["1002"]
        assert recovered.stats()["delete_record_checks"] - before["delete_record_checks"] == 1
    sql("DROP TABLE log_recovery, log_wal_flush;")
    print("Deletion-log tests passed (1 of 6000 checks, independent cursors, multi-page logs, interleaved pages, reverse compaction, WAL replay).")


if __name__ == "__main__":
    main()
