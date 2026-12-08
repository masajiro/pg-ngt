"""Automatic snapshot reclamation, transactional DDL and in-flight file locks."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
from queue import Queue
import subprocess
import sys
import time

from cache_concurrency import Session
from integration import sql


SNAP_MAGIC = 0x4E475453


def publish(session, index="gc_ngt"):
    info = json.loads(session.query(f"SELECT ngt_publish_snapshot('{index}');")[0])
    return Path(info["directory"])


def sweep(session):
    stats = json.loads(session.query("SELECT ngt_gc_snapshots();")[0])
    assert stats["errors"] == 0, stats
    return stats


def orphan(base, number):
    name = f"v{number:032x}"
    version = base / name
    version.mkdir(mode=0o700)
    (version / "obj").write_bytes(b"incomplete native save")
    temporary = base / f"CURRENT.{name}"
    temporary.write_bytes(b"incomplete pointer")
    return version, temporary


def nearest(session):
    assert session.nearest(1, table="gc_items") == ["1"]


def main():
    work = Path(sys.argv[1])
    sql("""
        CREATE TABLE gc_items (id integer, embedding vector(3));
        INSERT INTO gc_items SELECT i, ('['||i||',0,0]')::vector FROM generate_series(1,1000) i;
        CREATE INDEX gc_ngt ON gc_items USING ngt (embedding vector_l2_ops);
    """)
    with Session() as writer, Session() as collector:
        writer.query("SET ngt.snapshot_gc_interval=0;")
        collector.query("SET ngt.snapshot_gc_interval=0;")
        base = publish(writer)
        current = (base / "CURRENT").read_bytes()
        stale, temporary = orphan(base, 1)

        # A fresh ordinary query automatically sweeps before loading the graph.
        with Session() as reader:
            nearest(reader)
            stats = reader.stats()
            assert stats["snapshot_loads"] == 1 and stats["native_build_calls"] == 0
            assert stats["snapshot_gc_versions_removed"] >= 1, stats
        assert not stale.exists() and not temporary.exists()
        assert (base / "CURRENT").read_bytes() == current

        # Never recurse into unfamiliar files/directories or follow symlinks.
        unknown, temporary = orphan(base, 2)
        (unknown / "notes.txt").write_text("leave this alone")
        external = work / "gc-external"
        external.mkdir(mode=0o700)
        (external / "keep").write_text("outside snapshot tree")
        linked, _ = orphan(base, 3)
        (linked / "obj").unlink()
        (linked / "obj").symlink_to(external, target_is_directory=True)
        odd = base.parent / "not-a-snapshot-key"
        odd.mkdir(mode=0o700)
        (odd / "keep").write_text("unknown directory")
        result = sweep(collector)
        assert result["skipped"] >= 3, result
        assert (unknown / "notes.txt").read_text() == "leave this alone"
        assert (external / "keep").read_text() == "outside snapshot tree"
        assert (odd / "keep").exists()
        (unknown / "notes.txt").unlink()
        (linked / "obj").unlink()
        (odd / "keep").unlink()
        odd.rmdir()
        sweep(collector)
        assert not unknown.exists() and not linked.exists()

        oid = int(writer.query("SELECT 'gc_ngt'::regclass::oid;")[0])
        pointer_lock = (SNAP_MAGIC << 32) | oid

        # A shared file-lifetime lock is exactly what a native loader holds.
        with Session() as holder:
            holder.query(f"SELECT pg_advisory_lock_shared({pointer_lock}::bigint);")
            stale, temporary = orphan(base, 4)
            collector.query("SET statement_timeout='2s';")
            assert sweep(collector)["skipped"] >= 1
            assert stale.exists() and temporary.exists() and (base / "CURRENT").exists()
            holder.query(f"SELECT pg_advisory_unlock_shared({pointer_lock}::bigint);")
        sweep(collector)
        assert not stale.exists() and not temporary.exists()

        # Hold a loader lock so an actual publisher stops at pointer publication.
        # Its staging lock must protect all files, without making GC wait.
        for terminate in (False, True):
            pids = Queue()

            def blocked_publish():
                try:
                    with Session() as publisher:
                        publisher.query("SET ngt.snapshot_gc_interval=0;")
                        pids.put(int(publisher.query("SELECT pg_backend_pid();")[0]))
                        publish(publisher)
                except (AssertionError, BrokenPipeError):
                    if terminate:
                        return
                    raise

            with Session() as holder, ThreadPoolExecutor(max_workers=1) as pool:
                holder.query(f"SELECT pg_advisory_lock_shared({pointer_lock}::bigint);")
                before = set(base.iterdir())
                future = pool.submit(blocked_publish)
                pid = pids.get(timeout=10)
                deadline = time.monotonic() + 8
                while collector.query(f"SELECT count(*) FROM pg_locks WHERE pid={pid} AND locktype='advisory' AND NOT granted;") != ["1"]:
                    assert time.monotonic() < deadline, "publisher did not reach pointer lock"
                    time.sleep(0.01)
                staged = set(base.iterdir()) - before
                assert len(staged) == 2, staged
                assert sweep(collector)["skipped"] >= 1
                assert all(path.exists() for path in staged)
                if terminate:
                    collector.query(f"SELECT pg_terminate_backend({pid});")
                    future.result(timeout=10)
                    assert all(path.exists() for path in staged), "terminated publisher did not leave its staged files"
                holder.query(f"SELECT pg_advisory_unlock_shared({pointer_lock}::bigint);")
                future.result(timeout=10)
            collected = sweep(collector)
            if terminate:
                assert collected["versions_removed"] >= 1 and collected["temporary_files_removed"] >= 1, collected
            assert len(list(base.glob("v*"))) == 1
            assert not list(base.glob("CURRENT.*"))
            with Session() as reader:
                nearest(reader)
                assert reader.stats()["snapshot_loads"] == 1

        # Uncommitted new relations are absent from another backend's catalog,
        # but are not garbage. Conditional relation locks preserve them.
        writer.query("""
            BEGIN;
            CREATE TABLE gc_uncommitted (embedding vector(3));
            INSERT INTO gc_uncommitted VALUES ('[1,0,0]');
            CREATE INDEX gc_uncommitted_ngt ON gc_uncommitted USING ngt(embedding vector_l2_ops);
        """)
        uncommitted = publish(writer, "gc_uncommitted_ngt")
        assert sweep(collector)["skipped"] >= 1
        assert uncommitted.exists()
        writer.query("ROLLBACK;")
        sweep(collector)
        assert not uncommitted.exists()

        # DDL-triggered sweeps run even with timed collection disabled and in a
        # backend which has never scanned or published an NGT graph.
        old = base
        sql("SET ngt.snapshot_gc_interval=0; ALTER INDEX gc_ngt SET (edge_size_for_creation=12);")
        assert not old.exists()
        base = publish(writer)
        sql("REINDEX INDEX gc_ngt;")
        assert not base.exists()
        base = publish(writer)
        sql("TRUNCATE gc_items; INSERT INTO gc_items VALUES (1,'[1,0,0]');")
        with Session() as reader:
            nearest(reader)
        assert not base.exists()
        base = publish(writer)

        # File cleanup is derived/nontransactional: rollback restores the index
        # but the cache need not survive. Source rebuild remains usable.
        sql("BEGIN; DROP INDEX gc_ngt; ROLLBACK;")
        assert not base.exists()
        with Session() as reader:
            nearest(reader)
            assert reader.stats()["builds"] == 1
        base = publish(writer)
        sql("DROP INDEX gc_ngt;")
        assert not base.exists()
        sql("CREATE INDEX gc_ngt ON gc_items USING ngt(embedding vector_l2_ops);")
        base = publish(writer)
        sql("DROP TABLE gc_items;")
        assert not base.exists()

        # Ordinary users cannot request an arbitrary global sweep directly,
        # including after an accidental EXECUTE grant.
        sql("CREATE ROLE gc_reader;")
        result = sql("SET ROLE gc_reader; SELECT ngt_gc_snapshots();", check=False)
        assert result.returncode != 0 and "permission denied for function" in result.stderr
        sql("GRANT EXECUTE ON FUNCTION ngt_gc_snapshots() TO gc_reader;")
        result = sql("SET ROLE gc_reader; SELECT ngt_gc_snapshots();", check=False)
        assert result.returncode != 0 and "must be superuser" in result.stderr
        sql("DROP OWNED BY gc_reader; DROP ROLE gc_reader;")

        # Do not inspect another live DB's pg_class through this connection.
        # After DROP DATABASE, its shared object lock and pg_database decide it.
        sql("CREATE DATABASE gc_other;")
        result = subprocess.run(["psql", "-X", "-qAt", "-v", "ON_ERROR_STOP=1", "-d", "gc_other", "-c", """
            CREATE EXTENSION vector; CREATE EXTENSION pg_ngt;
            CREATE TABLE items(embedding vector(3));
            INSERT INTO items VALUES ('[1,0,0]');
            CREATE INDEX items_ngt ON items USING ngt(embedding vector_l2_ops);
            SELECT ngt_publish_snapshot('items_ngt');
        """], check=True, text=True, capture_output=True)
        foreign = Path(json.loads(result.stdout.strip().splitlines()[-1])["directory"])
        sweep(collector)
        assert foreign.exists()
        sql("DROP DATABASE gc_other;")
        with Session() as reader:
            stats = reader.stats()  # Timed automatic sweep, no explicit GC.
            assert stats["snapshot_gc_databases_removed"] >= 1, stats
        assert not foreign.parent.exists()

    # Whole-server immediate shutdown leaves the same file-lifetime locks free
    # after recovery. No explicit sweep should be needed on the first scan.
    sql("""
        CREATE TABLE gc_restart (id integer, embedding vector(3));
        INSERT INTO gc_restart VALUES (1,'[1,0,0]');
        CREATE INDEX gc_restart_ngt ON gc_restart USING ngt(embedding vector_l2_ops);
    """)
    with Session() as writer:
        base = publish(writer, "gc_restart_ngt")
    stale, temporary = orphan(base, 5)
    subprocess.run(["pg_ctl", "-D", str(work / "data"), "-m", "immediate", "-w", "stop"], check=True)
    subprocess.run(["pg_ctl", "-D", str(work / "data"), "-l", str(work / "server.log"),
                    "-o", f"-k {work} -p {os.environ['PGPORT']} -c listen_addresses='' -c huge_pages=off -c io_method=sync",
                    "-w", "start"], check=True)
    with Session() as reader:
        assert reader.nearest(1, table="gc_restart") == ["1"]
        stats = reader.stats()
        assert stats["snapshot_loads"] == 1 and stats["native_build_calls"] == 0
        assert stats["snapshot_gc_versions_removed"] >= 1
    assert not stale.exists() and not temporary.exists()
    sql("DROP TABLE gc_restart;")
    assert not base.exists()
    print("Snapshot GC tests passed (automatic query/DDL sweeps, orphan/staging cleanup, unknown/symlink preservation, loader/publisher locks, killed publisher, transactional DDL, DROP INDEX/TABLE/DATABASE, permissions, restart).")


if __name__ == "__main__":
    main()
