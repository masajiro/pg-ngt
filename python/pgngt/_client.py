"""Synchronous Psycopg 3 helpers. Transactions belong to the caller."""

from typing import Any, Union

RelationName = Union[str, tuple[str, str]]


class ServerExtensionNotInstalled(RuntimeError):
    """The database does not have the requested server extension available."""


def _sql():
    try:
        from psycopg import sql
    except ImportError as exc:
        raise ImportError("Install Psycopg 3 with: pip install 'pg-ngt[psycopg]'") from exc
    return sql


def _name(value: str) -> str:
    if not isinstance(value, str) or not value or "\0" in value:
        raise ValueError("An SQL identifier must be a nonempty string without NUL")
    return value


def _relation(value: RelationName):
    sql = _sql()
    if isinstance(value, str):
        return sql.Identifier(_name(value))
    if isinstance(value, tuple) and len(value) == 2:
        return sql.Identifier(*(_name(part) for part in value))
    raise ValueError("Use a relation name or a (schema, name) tuple")


def create_extensions(conn: Any) -> None:
    """Run CREATE EXTENSION for vector/pg_ngt, never install OS/server files.

    Requires a PostgreSQL 18 connection and sufficient database privileges.
    Existing extensions are not upgraded. No implicit commit is performed.
    """
    if not 180000 <= conn.info.server_version < 190000:
        raise RuntimeError("pg_ngt currently requires PostgreSQL 18")
    with conn.cursor() as cur:
        cur.execute(
            "SELECT name FROM pg_catalog.pg_available_extensions WHERE name = ANY(%s)",
            (["vector", "pg_ngt"],),
        )
        available = {row[0] for row in cur.fetchall()}
        missing = {"vector", "pg_ngt"} - available
        if missing:
            raise ServerExtensionNotInstalled(
                "Missing PostgreSQL server extension files: " + ", ".join(sorted(missing))
                + ". pip installs the Python client only, like pgvector-python. "
                "Ask the server administrator to install these extensions on the database host."
            )
        cur.execute("CREATE EXTENSION IF NOT EXISTS vector")
        cur.execute("CREATE EXTENSION IF NOT EXISTS pg_ngt")


def create_index(
    conn: Any,
    *,
    table: RelationName,
    column: str,
    name: str,
    edges: int = 10,
    op_class: str = "vector_l2_ops",
    if_not_exists: bool = False,
) -> None:
    """Create an NGT index with an explicit vector operator class.

    A string is one identifier, including any dots. Use (schema, table) for
    qualification. The index name itself is unqualified, as PostgreSQL requires.
    IF NOT EXISTS does not validate the definition of an existing index.
    op_class must be one of the operator classes this server extension supports:
    vector_l2_ops (default), vector_cosine_ops or vector_l1_ops.
    """
    if isinstance(edges, bool) or not isinstance(edges, int) or not 2 <= edges <= 200:
        raise ValueError("edges must be an integer between 2 and 200")
    if op_class not in ("vector_l2_ops", "vector_cosine_ops", "vector_l1_ops"):
        raise ValueError(
            "op_class must be vector_l2_ops, vector_cosine_ops or vector_l1_ops"
        )
    if not isinstance(if_not_exists, bool):
        raise ValueError("if_not_exists must be a bool")
    sql = _sql()
    statement = sql.SQL(
        "CREATE INDEX {}{} ON {} USING ngt ({} {}) WITH (edge_size_for_creation = {})"
    ).format(
        sql.SQL("IF NOT EXISTS " if if_not_exists else ""),
        sql.Identifier(_name(name)),
        _relation(table),
        sql.Identifier(_name(column)),
        sql.Identifier(op_class),
        sql.Literal(edges),
    )
    with conn.cursor() as cur:
        cur.execute(statement)


def _call(conn: Any, function: str, index: RelationName | None = None):
    sql = _sql()
    # Resolve the extension schema explicitly rather than trusting search_path.
    # No schema cache: ALTER EXTENSION/drop/recreate may occur between calls.
    argument = None if index is None else _relation(index).as_string()
    with conn.cursor() as cur:
        cur.execute("""
            SELECT n.nspname FROM pg_catalog.pg_extension e
            JOIN pg_catalog.pg_namespace n ON n.oid=e.extnamespace
            WHERE e.extname='pg_ngt'
        """)
        row = cur.fetchone()
        if row is None:
            raise ServerExtensionNotInstalled(
                "pg_ngt is not enabled in this database. Run create_extensions(conn) "
                "with administrator privileges after installing the server extension files."
            )
        qualified = sql.Identifier(row[0], function)
        if argument is None:
            cur.execute(sql.SQL("SELECT {}()").format(qualified))
        else:
            cur.execute(
                sql.SQL("SELECT {}(%s::pg_catalog.regclass)").format(qualified),
                (argument,),
            )
        return cur.fetchone()[0]


def publish_snapshot(conn: Any, index: RelationName) -> dict[str, Any]:
    """Publish a derived server-side graph. File effects are not rolled back."""
    return _call(conn, "ngt_publish_snapshot", index)


def drop_snapshot(conn: Any, index: RelationName) -> int:
    """Remove saved graphs, not SQL data or existing backend memory caches."""
    return _call(conn, "ngt_drop_snapshot", index)


def gc_snapshots(conn: Any) -> dict[str, Any]:
    """Attempt snapshot GC (server extension 0.7.0+, superuser only)."""
    return _call(conn, "ngt_gc_snapshots")


def cache_stats(conn: Any) -> dict[str, Any]:
    """Return this connection's cache counters (SQL execution grant required)."""
    return _call(conn, "ngt_cache_stats")


def clear_cache(conn: Any) -> None:
    """Clear this connection's idle graphs. Do not delete saved server files."""
    _call(conn, "ngt_clear_cache")
