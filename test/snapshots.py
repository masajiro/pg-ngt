"""Derived snapshots: reuse, deltas, corruption, permissions and file lifetime."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys

from cache_concurrency import Session
from integration import sql


def publish(session, index="snapshot_ngt"):
    return json.loads(session.query(f"SELECT ngt_publish_snapshot('{index}');")[0])


def load(value=1, *, loaded=True, builds=0, removals=None, table="snapshot_items"):
    with Session() as session:
        assert session.nearest(value, table=table) == [str(value)]
        stats = session.stats()
        assert stats["snapshot_loads"] == int(loaded), stats
        assert stats["builds"] == builds, stats
        if removals is not None:
            assert stats["native_removals"] == removals, stats
        assert stats["active_graphs"] == 0
        return stats


def main():
    work = Path(sys.argv[1])
    sql("""
        CREATE TABLE snapshot_items(id integer PRIMARY KEY, embedding vector(3));
        INSERT INTO snapshot_items SELECT i, ('['||i||',0,0]')::vector FROM generate_series(1,1000) i;
        CREATE INDEX snapshot_ngt ON snapshot_items USING ngt(embedding vector_l2_ops);
    """)
    with Session() as writer:
        info = publish(writer)
        # A save failure must not discard the old published cache or leak a
        # graph reference, including when caught inside a subtransaction.
        base = Path(info["directory"])
        base.chmod(0o750)
        try:
            writer.query("""
                DO $$ BEGIN
                    PERFORM ngt_publish_snapshot('snapshot_ngt');
                    RAISE EXCEPTION 'expected snapshot directory failure';
                EXCEPTION WHEN insufficient_privilege OR io_error THEN NULL;
                WHEN OTHERS THEN
                    IF SQLERRM NOT LIKE 'could not create private pg_ngt snapshot directory%' THEN RAISE; END IF;
                END $$;
            """)
            assert writer.stats()["active_graphs"] == 0
        finally:
            base.chmod(0o700)
        load(1)
        base = Path(info["directory"])
        assert base.is_dir() and info["live_objects"] == 1000
        stats = load(1000)
        assert stats["native_build_calls"] == 0, stats
        assert writer.stats()["snapshot_publications"] == 1
        # Retained objects may be removed only after PG's authorized VACUUM.
        sql("DELETE FROM snapshot_items WHERE id=1;")
        sql("VACUUM snapshot_items;")
        sql("INSERT INTO snapshot_items VALUES (0,'[0,0,0]');")
        stats = load(0, removals=1)
        assert stats["id_reuses"] == 1 and stats["native_build_calls"] > 0, stats
        assert stats["delete_record_checks"] == 1
        info = publish(writer)
        assert writer.stats()["cached_max_id"] == 1000
        assert load(0)["native_build_calls"] == 0
        # Sparse namespace and an entirely empty graph both load without build.
        sql("DELETE FROM snapshot_items WHERE id<1000;")
        sql("VACUUM snapshot_items;")
        publish(writer)
        sparse = load(1000)
        assert sparse["cached_vectors"] == 1 and sparse["cached_max_id"] == 1000
        sql("DELETE FROM snapshot_items;")
        sql("VACUUM snapshot_items;")
        publish(writer)
        with Session() as empty:
            assert empty.nearest(table="snapshot_items") == []
            # Force the AM to prepare even if the planner prefers an empty heap.
            assert empty.stats()["snapshot_loads"] == 1
            assert empty.stats()["native_build_calls"] == 0
        sql("INSERT INTO snapshot_items VALUES (1,'[1,0,0]');")
        load(1)
        publish(writer)

    # CRC errors and missing native files must cause a source rebuild, not error.
    for name in ("obj", "pgngt.map", "CHECKSUMS", "CURRENT"):
        with Session() as writer:
            info = publish(writer)
        base = Path(info["directory"])
        path = base / "CURRENT" if name == "CURRENT" else next(base.glob("v*")) / name
        content = path.read_bytes()
        assert content
        path.write_bytes(bytes([content[0] ^ 0x80]) + content[1:])
        load(1, loaded=False, builds=1)
    with Session() as writer:
        info = publish(writer)
    (next(Path(info["directory"]).glob("v*")) / "tre").unlink()
    load(1, loaded=False, builds=1)
    with Session() as writer:
        publish(writer)
    with Session() as disabled:
        disabled.query("SET ngt.use_snapshots=off;")
        assert disabled.nearest(1, table="snapshot_items") == ["1"]
        assert disabled.stats()["snapshot_loads"] == 0 and disabled.stats()["builds"] == 1

    # File cache is explicitly not transactional, but rolled-back registrations
    # cannot become visible through it. VACUUM subsequently reconciles them.
    with Session() as writer:
        writer.query("BEGIN; INSERT INTO snapshot_items VALUES (2,'[2,0,0]');")
        publish(writer)
        writer.query("ROLLBACK;")
    load(1)
    sql("VACUUM snapshot_items;")
    load(1, removals=1)

    # Options and physical storage replacement never adopt the wrong graph.
    sql("ALTER INDEX snapshot_ngt SET (edge_size_for_creation=12);")
    load(1, loaded=False, builds=1)
    with Session() as writer:
        publish(writer)
    sql("REINDEX INDEX snapshot_ngt;")
    load(1, loaded=False, builds=1)
    with Session() as writer:
        publish(writer)
    sql("TRUNCATE snapshot_items; INSERT INTO snapshot_items VALUES (1,'[1,0,0]');")
    load(1, loaded=False, builds=1)

    # PUBLIC cannot write files; even explicit grants still require ownership.
    sql("CREATE ROLE snapshot_reader; GRANT SELECT ON snapshot_items TO snapshot_reader;")
    result = sql("SET ROLE snapshot_reader; SELECT ngt_publish_snapshot('snapshot_ngt');", check=False)
    assert result.returncode != 0 and "permission denied for function" in result.stderr, result
    sql("GRANT EXECUTE ON FUNCTION ngt_publish_snapshot(regclass),ngt_drop_snapshot(regclass) TO snapshot_reader;")
    for function in ("ngt_publish_snapshot", "ngt_drop_snapshot"):
        result = sql(f"SET ROLE snapshot_reader; SELECT {function}('snapshot_ngt');", check=False)
        assert result.returncode != 0 and "must own" in result.stderr, result
    result = sql("SELECT ngt_publish_snapshot('snapshot_items');", check=False)
    assert result.returncode != 0
    with Session() as writer:
        publish(writer)
    assert sql("SET ROLE snapshot_reader; SET enable_seqscan=off; SELECT id FROM snapshot_items ORDER BY embedding <-> '[1,0,0]' LIMIT 1;").stdout.strip() == "1"

    # Readers/loaders, publishers and explicit removals contend without losing
    # the SQL data, dangling native pointers, or publication staging directories.
    def exercise(kind):
        with Session() as session:
            for _ in range(8):
                if kind == "publish":
                    publish(session)
                elif kind == "drop":
                    session.query("SELECT ngt_drop_snapshot('snapshot_ngt');")
                else:
                    session.query("SELECT ngt_clear_cache();")
                    assert session.nearest(1, table="snapshot_items") == ["1"]
            assert session.stats()["active_graphs"] == 0
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(exercise, ["publish", "publish", "drop", "load"]))
    with Session() as writer:
        writer.query("SET synchronous_commit=off; INSERT INTO snapshot_items VALUES (2,'[2,0,0]');")
        info = publish(writer)

    # Publication flushes source WAL, not data pages. Crash recovery must never
    # leave the saved graph ahead of its authoritative registrations.
    subprocess.run(["pg_ctl", "-D", str(work / "data"), "-m", "immediate", "-w", "stop"], check=True)
    subprocess.run(["pg_ctl", "-D", str(work / "data"), "-l", str(work / "server.log"),
                    "-o", f"-k {work} -p {os.environ['PGPORT']} -c listen_addresses='' -c huge_pages=off -c io_method=sync",
                    "-w", "start"], check=True)
    assert load(1)["native_build_calls"] == 0
    assert load(2)["native_build_calls"] == 0
    with Session() as session:
        assert int(session.query("SELECT ngt_drop_snapshot('snapshot_ngt');")[0]) >= 1
        assert session.query("SELECT ngt_drop_snapshot('snapshot_ngt');") == ["0"]
    load(1, loaded=False, builds=1)
    sql("DROP TABLE snapshot_items; DROP OWNED BY snapshot_reader; DROP ROLE snapshot_reader;")
    print("Snapshot tests passed (separate backends, zero rebuild, deltas/reuse/sparse/empty IDs, CRC/missing fallback, rollback, options/REINDEX/TRUNCATE, permissions, concurrent publish/load/drop, restart).")


if __name__ == "__main__":
    main()
