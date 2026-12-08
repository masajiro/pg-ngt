"""Additional tests using only Python's standard library and psql/pg_ctl.

Run against the disposable cluster created by scripts/test-local.sh, not a
production server. SQL is intentionally fixed test input, not an application API.
"""
import json
import os
from pathlib import Path
import subprocess
import sys


def sql(statement, *, check=True, setup=None):
    command = ["psql", "-X", "-qAt", "-v", "ON_ERROR_STOP=1"]
    if setup is not None:
        command.extend(["-c", setup])
    command.extend(["-c", statement])
    return subprocess.run(
        command,
        text=True, capture_output=True, check=check,
    )


def nearest(query="[0.1,0,0]", limit=3, table="integration_items"):
    return sql(
        "SET enable_seqscan=off; SET ngt.search_candidates=1000; "
        f"SELECT id FROM {table} ORDER BY embedding <-> '{query}' LIMIT {limit};"
    ).stdout.strip().splitlines()


def main():
    work = Path(sys.argv[1])
    sql("""
        CREATE TABLE integration_items (id integer PRIMARY KEY, embedding vector(3));
        INSERT INTO integration_items SELECT i, ('[' || i || ',0,0]')::vector
            FROM generate_series(1, 300) i;
        CREATE INDEX integration_ngt ON integration_items USING ngt (embedding vector_l2_ops);
    """)
    plan = json.loads(sql("""
        SET enable_seqscan=off;
        EXPLAIN (FORMAT JSON) SELECT id FROM integration_items
        ORDER BY embedding <-> '[0.1,0,0]' LIMIT 3;
    """).stdout)
    assert plan[0]["Plan"]["Plans"][0]["Index Name"] == "integration_ngt", plan
    assert nearest() == ["1", "2", "3"]

    # Parameterized rescans, prepared queries, and expression/partial indexes.
    assert sql("""
        SET enable_seqscan=off; SET enable_material=off; SET ngt.search_candidates=1000;
        SELECT string_agg(n.id::text, ',' ORDER BY q.id) FROM
            (VALUES (1, '[1,0,0]'::vector), (2, '[100,0,0]'::vector)) q(id, v)
            CROSS JOIN LATERAL (SELECT id FROM integration_items
                ORDER BY embedding <-> q.v LIMIT 1) n;
    """).stdout.strip() == "1,100"
    assert sql("""
        SET enable_seqscan=off; SET ngt.search_candidates=1000;
        PREPARE nearest(vector) AS SELECT id FROM integration_items
            ORDER BY embedding <-> $1 LIMIT 1;
        EXECUTE nearest('[1,0,0]'); EXECUTE nearest('[100,0,0]');
    """).stdout.strip().splitlines() == ["1", "100"]

    sql("""
        CREATE TABLE integration_expr (id integer, embedding vector);
        INSERT INTO integration_expr VALUES (1, '[1,0,0]'), (2, '[100,0,0]');
        CREATE INDEX ON integration_expr USING ngt ((embedding::vector(3)) vector_l2_ops)
            WHERE id < 2;
    """)
    assert sql("""
        SET enable_seqscan=off;
        SELECT id FROM integration_expr WHERE id < 2
        ORDER BY embedding::vector(3) <-> '[0,0,0]' LIMIT 1;
    """).stdout.strip() == "1"

    # TOAST/detoasting and the largest supported dimension.
    sql("""
        CREATE TABLE integration_wide (id integer, embedding vector(2000));
        INSERT INTO integration_wide VALUES
            (1, array_fill(0::real, ARRAY[2000])::vector),
            (2, array_fill(1::real, ARRAY[2000])::vector);
        CREATE INDEX ON integration_wide USING ngt (embedding vector_l2_ops);
    """)
    assert sql("""
        SET enable_seqscan=off;
        SELECT id FROM integration_wide
        ORDER BY embedding <-> array_fill(0::real, ARRAY[2000])::vector LIMIT 1;
    """).stdout.strip() == "1"

    # Other sessions' uncommitted inserts must not be returned.
    writer = subprocess.Popen(
        ["psql", "-X", "-qAt", "-v", "ON_ERROR_STOP=1"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        writer.stdin.write(
            "BEGIN; INSERT INTO integration_items VALUES (999, '[0.1,0,0]');\n"
            "SELECT 'ready';\n"
        )
        writer.stdin.flush()
        assert writer.stdout.readline().strip() == "ready"
        # No table ShareLock: skip the uncommitted candidate and expand instead.
        visible = sql("""
            SET enable_seqscan=off; SET lock_timeout='200ms'; SET ngt.search_candidates=1;
            SELECT id FROM integration_items ORDER BY embedding <-> '[0.1,0,0]' LIMIT 1;
        """)
        assert visible.stdout.strip() == "1", visible
        writer.stdin.write("ROLLBACK;\n\\q\n")
        writer.stdin.flush()
        writer.communicate(timeout=15)
        assert writer.returncode == 0
    finally:
        if writer.poll() is None:
            writer.kill()
            writer.wait()
    assert nearest(limit=1) == ["1"]

    # A cursor pins an index page, not the entire table. Writes remain possible;
    # VACUUM must wait for that pin before invalidating records on the page.
    # Delete before the cursor's snapshot so the record is actually vacuumable.
    sql("DELETE FROM integration_items WHERE id=2;")
    reader = subprocess.Popen(
        ["psql", "-X", "-qAt", "-v", "ON_ERROR_STOP=1"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        reader.stdin.write("""
            BEGIN;
            SET enable_seqscan=off;
            DECLARE c NO SCROLL CURSOR FOR SELECT id FROM integration_items
                ORDER BY embedding <-> '[0.1,0,0]' LIMIT 3;
            FETCH 1 FROM c;
            SELECT 'ready';
        """)
        reader.stdin.flush()
        assert reader.stdout.readline().strip() == "1"
        assert reader.stdout.readline().strip() == "ready"
        sql("SET lock_timeout='200ms'; DELETE FROM integration_items WHERE id=1;")
        blocked = sql("VACUUM integration_items;", setup="SET statement_timeout='200ms';", check=False)
        assert blocked.returncode != 0 and "statement timeout" in blocked.stderr, blocked
        reader.stdin.write("CLOSE c; COMMIT;\n\\q\n")
        reader.stdin.flush()
        reader.communicate(timeout=15)
        assert reader.returncode == 0
    finally:
        if reader.poll() is None:
            reader.kill()
            reader.wait()
    sql("INSERT INTO integration_items VALUES (1, '[1,0,0]');")
    sql("INSERT INTO integration_items VALUES (2, '[2,0,0]');")

    # Delete/vacuum/insert repeatedly, exercising removal and potential TID reuse.
    for i in range(3):
        sql("DELETE FROM integration_items WHERE id <= 3;")
        sql("VACUUM integration_items;")
        sql("INSERT INTO integration_items SELECT i, ('[' || i || ',0,0]')::vector FROM generate_series(1,3) i;")
        assert nearest() == ["1", "2", "3"]

    # WAL recovery of committed changes not protected by a preceding checkpoint.
    sql("CHECKPOINT;")
    sql("INSERT INTO integration_items VALUES (1000, '[0.1,0,0]');")
    env = os.environ.copy()
    subprocess.run(["pg_ctl", "-D", str(work / "data"), "-m", "immediate", "-w", "stop"], check=True, env=env)
    subprocess.run([
        "pg_ctl", "-D", str(work / "data"), "-l", str(work / "server.log"),
        "-o", f"-k {work} -p {env['PGPORT']} -c listen_addresses='' -c huge_pages=off -c io_method=sync", "-w", "start",
    ], check=True, env=env)
    assert nearest(limit=1) == ["1000"]
    sql("REINDEX INDEX integration_ngt;")
    assert nearest(limit=1) == ["1000"]
    sql("DROP TABLE integration_items, integration_expr, integration_wide;")
    print("Integration tests passed (NGT plan, rescans, locks, VACUUM/TID reuse, WAL recovery).")


if __name__ == "__main__":
    main()
