"""Client unit tests. Run using the locally installed wheel plus [psycopg]."""

import importlib.metadata
import unittest
from unittest.mock import AsyncMock, MagicMock, patch

import pgngt as pg_ngt
from pgngt.psycopg import register_vector, register_vector_async


class ClientTests(unittest.TestCase):
    def setUp(self):
        self.conn = MagicMock()
        self.conn.info.server_version = 180006
        self.cur = self.conn.cursor.return_value.__enter__.return_value

    def tearDown(self):
        self.conn.commit.assert_not_called()
        self.conn.rollback.assert_not_called()
        self.conn.close.assert_not_called()

    def statement(self, position=-1):
        value = self.cur.execute.call_args_list[position].args[0]
        return value if isinstance(value, str) else value.as_string()

    def test_installed_version(self):
        self.assertEqual(importlib.metadata.version("pg-ngt"), pg_ngt.__version__)

    def test_create_extensions(self):
        self.cur.fetchall.return_value = [("vector",), ("pg_ngt",)]
        pg_ngt.create_extensions(self.conn)
        self.assertEqual(self.cur.execute.call_count, 3)
        self.assertEqual(self.statement(1), "CREATE EXTENSION IF NOT EXISTS vector")
        self.assertEqual(self.statement(2), "CREATE EXTENSION IF NOT EXISTS pg_ngt")

    def test_missing_server_files(self):
        self.cur.fetchall.return_value = [("vector",)]
        with self.assertRaisesRegex(pg_ngt.ServerExtensionNotInstalled, "pip installs the Python client only"):
            pg_ngt.create_extensions(self.conn)
        self.assertEqual(self.cur.execute.call_count, 1)

    def test_server_major(self):
        for version in (170000, 190000):
            self.conn.info.server_version = version
            with self.assertRaisesRegex(RuntimeError, "PostgreSQL 18"):
                pg_ngt.create_extensions(self.conn)
        self.cur.execute.assert_not_called()

    def test_create_index_quotes_identifiers(self):
        pg_ngt.create_index(
            self.conn, table=('odd" schema', "items.with.dot"), column='v"; --',
            name='ix"; DROP TABLE items; --', edges=12, if_not_exists=True,
        )
        self.assertEqual(self.statement(),
            'CREATE INDEX IF NOT EXISTS "ix""; DROP TABLE items; --" '
            'ON "odd"" schema"."items.with.dot" USING ngt ("v""; --" "vector_l2_ops") '
            'WITH (edge_size_for_creation = 12)')

    def test_default_index(self):
        pg_ngt.create_index(self.conn, table="a.b", column="v", name="ix")
        self.assertEqual(self.statement(),
            'CREATE INDEX "ix" ON "a.b" USING ngt ("v" "vector_l2_ops") '
            'WITH (edge_size_for_creation = 10)')

    def test_op_class_selection(self):
        for op_class in ("vector_cosine_ops", "vector_l1_ops"):
            with self.subTest(op_class=op_class):
                pg_ngt.create_index(self.conn, table="items", column="v", name="ix", op_class=op_class)
        self.assertEqual(self.statement(),
            'CREATE INDEX "ix" ON "items" USING ngt ("v" "vector_l1_ops") '
            'WITH (edge_size_for_creation = 10)')

    def test_invalid_op_class(self):
        for op_class in ("vector_ip_ops", "vector_ops", "l2_ops", "", None, 12, ("vector_l2_ops",)):
            with self.subTest(op_class=op_class), self.assertRaises(ValueError):
                pg_ngt.create_index(self.conn, table="items", column="v", name="ix", op_class=op_class)
        self.cur.execute.assert_not_called()

    def test_invalid_edges(self):
        for edges in (True, False, 1, 201, 12.5, "12", None):
            with self.subTest(edges=edges), self.assertRaises(ValueError):
                pg_ngt.create_index(self.conn, table="items", column="v", name="ix", edges=edges)
        self.cur.execute.assert_not_called()

    def test_invalid_names(self):
        for table in ("", "a\0b", (), ("a",), ("a", "b", "c"), ("a", ""), ["a", "b"]):
            with self.subTest(table=table), self.assertRaises(ValueError):
                pg_ngt.create_index(self.conn, table=table, column="v", name="ix")
        self.cur.execute.assert_not_called()

    def test_invalid_if_not_exists(self):
        with self.assertRaises(ValueError):
            pg_ngt.create_index(self.conn, table="items", column="v", name="ix", if_not_exists="yes")

    def test_snapshot_schema_and_regclass(self):
        self.cur.fetchone.side_effect = [("helper schema",), ({"generation": 3},)]
        result = pg_ngt.publish_snapshot(self.conn, ('odd"schema', "index.name"))
        self.assertEqual(result, {"generation": 3})
        self.assertEqual(self.statement(),
            'SELECT "helper schema"."ngt_publish_snapshot"(%s::pg_catalog.regclass)')
        self.assertEqual(self.cur.execute.call_args.args[1], ('"odd""schema"."index.name"',))

    def test_drop_snapshot(self):
        self.cur.fetchone.side_effect = [("public",), (2,)]
        self.assertEqual(pg_ngt.drop_snapshot(self.conn, "ix"), 2)
        self.assertIn('"ngt_drop_snapshot"', self.statement())
        self.assertEqual(self.cur.execute.call_args.args[1], ('"ix"',))

    def test_no_argument_helpers(self):
        for function, sql_name, value, expected in (
            (pg_ngt.cache_stats, "ngt_cache_stats", {"builds": 1}, {"builds": 1}),
            (pg_ngt.gc_snapshots, "ngt_gc_snapshots", {"errors": 0}, {"errors": 0}),
            (pg_ngt.clear_cache, "ngt_clear_cache", "", None),
        ):
            with self.subTest(function=sql_name):
                self.cur.fetchone.side_effect = [("public",), (value,)]
                self.assertEqual(function(self.conn), expected)
                self.assertEqual(self.statement(), f'SELECT "public"."{sql_name}"()')

    def test_missing_enabled_extension(self):
        self.cur.fetchone.return_value = None
        with self.assertRaisesRegex(pg_ngt.ServerExtensionNotInstalled, "not enabled"):
            pg_ngt.cache_stats(self.conn)
        self.assertEqual(self.cur.execute.call_count, 1)

    def test_database_errors_propagate(self):
        error = RuntimeError("database rejected the statement")
        self.cur.execute.side_effect = error
        with self.assertRaises(RuntimeError) as caught:
            pg_ngt.create_index(self.conn, table="items", column="v", name="ix")
        self.assertIs(caught.exception, error)
        self.assertEqual(self.cur.execute.call_count, 1)

    def test_reuses_public_pgvector_registration(self):
        with patch("pgvector.psycopg.register_vector") as register:
            register_vector(self.conn)
            register.assert_called_once_with(self.conn)


class AsyncRegistrationTests(unittest.IsolatedAsyncioTestCase):
    async def test_async_registration(self):
        conn = object()
        with patch("pgvector.psycopg.register_vector_async", new_callable=AsyncMock) as register:
            await register_vector_async(conn)
            register.assert_awaited_once_with(conn)


if __name__ == "__main__":
    unittest.main()
