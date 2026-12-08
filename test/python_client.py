"""Installed wheel integration; only run against test-local.sh's disposable DB."""

import asyncio
import math

import psycopg
from psycopg import sql
from psycopg.pq import TransactionStatus
from pgvector import Vector

from pgngt import (
    cache_stats, clear_cache, create_extensions, create_index, drop_snapshot,
    gc_snapshots, publish_snapshot,
)
from pgngt.psycopg import register_vector, register_vector_async


async def async_registration():
    async with await psycopg.AsyncConnection.connect("") as conn:
        await register_vector_async(conn)
        cur = await conn.execute("SELECT %s <-> %s", (Vector([1, 2, 3]), Vector([1, 2, 3])))
        assert await cur.fetchone() == (0.0,)


def main():
    # Argument validation runs before any SQL is sent; a connection is not
    # needed and create_index(None, ...) must never reach one.
    for kwargs in (
        {"op_class": "vector_ip_ops"}, {"op_class": "vector_l2_ops "},
        {"edges": 1}, {"edges": 201}, {"edges": True}, {"edges": 2.5},
        {"name": ""}, {"name": "x\0y"}, {"column": ""}, {"column": "x\0y"},
        {"table": ""}, {"table": ("a",)}, {"table": ("a", "b", "c")},
        {"table": ("a", "b\0c")}, {"if_not_exists": "yes"},
    ):
        options = {"table": "t", "column": "v", "name": "ix"}
        options.update(kwargs)
        try:
            create_index(None, **options)
        except ValueError:
            continue
        raise AssertionError(f"create_index accepted {kwargs}")

    schema = 'python "client"; schema'
    table = "items.with.dot"
    column = 'embedding"value'
    index = 'nearest"; index'
    relation = sql.Identifier(schema, table)
    vector_column = sql.Identifier(column)

    with psycopg.connect("") as conn:
        create_extensions(conn)
        register_vector(conn)
        conn.commit()
        conn.execute(sql.SQL("CREATE SCHEMA {}").format(sql.Identifier(schema)))
        conn.execute(sql.SQL("CREATE TABLE {} (id integer, {} vector(3))").format(relation, vector_column))
        with conn.cursor() as cur:
            cur.executemany(
                sql.SQL("INSERT INTO {} VALUES (%s, %s)").format(relation),
                [(i, Vector([i, 0, 0])) for i in range(1, 301)],
            )
        create_index(conn, table=(schema, table), column=column, name=index, edges=12)
        assert conn.info.transaction_status == TransactionStatus.INTRANS
        with psycopg.connect("") as observer:
            assert observer.execute("SELECT count(*) FROM pg_namespace WHERE nspname=%s", (schema,)).fetchone() == (0,)
        conn.commit()

        # A caller-managed rollback must also roll back index creation.
        try:
            with conn.transaction():
                create_index(conn, table=(schema, table), column=column, name="rolled_back")
                raise RuntimeError("intentional rollback")
        except RuntimeError:
            pass
        assert conn.execute("SELECT count(*) FROM pg_class WHERE relname='rolled_back'").fetchone() == (0,)
        conn.execute("SET enable_seqscan=off")
        query = Vector([0, 0, 0])
        statement = sql.SQL("SELECT id, {} <-> %s FROM {} ORDER BY {} <-> %s LIMIT %s").format(
            vector_column, relation, vector_column,
        )
        assert conn.execute(statement, (query, query, 3)).fetchall() == [(1, 1.0), (2, 2.0), (3, 3.0)]
        plan = conn.execute(sql.SQL("EXPLAIN (FORMAT JSON) ") + statement, (query, query, 3)).fetchone()[0]
        assert plan[0]["Plan"]["Plans"][0]["Index Name"] == index, plan

        # The op_class option selects the metric on a dedicated table; only the
        # matching operator is served by each index.
        metric_relation = sql.Identifier(schema, "directions")
        conn.execute(sql.SQL("CREATE TABLE {} (id integer, {} vector(3))").format(metric_relation, vector_column))
        with conn.cursor() as cur:
            cur.executemany(
                sql.SQL("INSERT INTO {} VALUES (%s, %s)").format(metric_relation),
                [(1, Vector([100, 0, 0])), (2, Vector([0, 1, 0])),
                 (3, Vector([-4, 0, 0])), (4, Vector([2.5, 1.5, 0]))],
            )
        cosine_index = "cosine directions"
        create_index(conn, table=(schema, "directions"), column=column,
                     name=cosine_index, op_class="vector_cosine_ops")
        conn.commit()
        cosine = sql.SQL("SELECT id, {} <=> %s FROM {} ORDER BY {} <=> %s LIMIT %s").format(
            vector_column, metric_relation, vector_column,
        )
        direction = Vector([1, 0, 0])
        rows = conn.execute(cosine, (direction, direction, 4)).fetchall()
        assert [row[0] for row in rows] == [1, 4, 2, 3], rows
        assert rows[0][1] == 0.0
        assert abs(rows[1][1] - (1 - 2.5 / math.sqrt(8.5))) < 1e-6
        assert abs(rows[2][1] - 1.0) < 1e-9 and abs(rows[3][1] - 2.0) < 1e-9
        plan = conn.execute(sql.SQL("EXPLAIN (FORMAT JSON) ") + cosine, (direction, direction, 4)).fetchone()[0]
        assert plan[0]["Plan"]["Plans"][0]["Index Name"] == cosine_index, plan
        conn.execute(sql.SQL("DROP TABLE {}").format(metric_relation))
        conn.commit()

        # Resolving admin functions by extension namespace defeats a shadow in
        # the caller's search_path. No raw identifier is interpolated as SQL.
        conn.execute(sql.SQL("CREATE FUNCTION {}() RETURNS jsonb LANGUAGE SQL AS $$ SELECT '{{\"shadow\":true}}'::jsonb $$").format(
            sql.Identifier(schema, "ngt_cache_stats"),
        ))
        conn.execute(sql.SQL("SET search_path TO {}, public").format(sql.Identifier(schema)))
        info = publish_snapshot(conn, (schema, index))
        assert info["live_objects"] == 300
        before = cache_stats(conn)
        assert before["cached_vectors"] == 300 and "shadow" not in before
        clear_cache(conn)
        assert conn.execute(statement, (query, query, 1)).fetchone() == (1, 1.0)
        after = cache_stats(conn)
        assert after["snapshot_loads"] == before["snapshot_loads"] + 1
        assert after["builds"] == before["builds"]
        assert drop_snapshot(conn, (schema, index)) >= 1
        assert gc_snapshots(conn)["errors"] == 0
        conn.execute(sql.SQL("DROP SCHEMA {} CASCADE").format(sql.Identifier(schema)))

    # Bootstrap a fresh DB: Python runs SQL, server files are already installed.
    with psycopg.connect("", autocommit=True) as admin:
        admin.execute("CREATE DATABASE python_client_bootstrap")
        try:
            with psycopg.connect("", dbname="python_client_bootstrap") as conn:
                create_extensions(conn)
                register_vector(conn)
                value = conn.execute("SELECT %s::vector", (Vector([1, 2, 3]),)).fetchone()[0]
                values = value.to_list() if isinstance(value, Vector) else value.tolist()
                assert values == [1, 2, 3]
                assert gc_snapshots(conn)["errors"] == 0
        finally:
            admin.execute("DROP DATABASE python_client_bootstrap")
    asyncio.run(async_registration())
    print("Python client tests passed (installed wheel, sync/async adapters, quoted NGT index/plan, transactions, snapshot roundtrip, search_path, fresh-DB bootstrap).")


if __name__ == "__main__":
    main()
