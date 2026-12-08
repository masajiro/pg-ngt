# pg-ngt for Python

Python client helpers for the **pg_ngt PostgreSQL extension**, using the existing
pgvector vector type and its public Python adapters. No ANN implementation is
copied or reimplemented in Python.

## Install

```sh
pip install 'pg-ngt[psycopg]'
```

This is the package's intended installation command **after publication**. It has
not been uploaded to PyPI. For a locally built release, install the wheel instead:

```sh
pip install './dist/pg_ngt-0.8.0-py3-none-any.whl[psycopg]'
```

As with **pgvector-python**, pip installs the **Python client, not the PostgreSQL
server extension**. Your database administrator must separately install pgvector
and pg_ngt on the PostgreSQL **server host**. This client wheel contains no
`pg_ngt.so`, PostgreSQL server or NGT native library. It does not modify server
directories, start a server, connect to a database on import, or run post-install
commands. Installing on a client machine cannot install extensions on a remote
database server. Managed services must support the server extension themselves.

Requires Python 3.10+ and PostgreSQL 18 with server-side pg_ngt (0.8.0 recommended).
The `psycopg` extra installs Psycopg 3 and its binary driver. Without the extra,
pgvector-python is installed but you must supply Psycopg 3 yourself to use these
helpers. Wheels are pure Python; there is no C/C++ compilation during pip install.

## Example

```python
import psycopg
from pgvector import Vector
from pgngt import create_extensions, create_index
from pgngt.psycopg import register_vector

with psycopg.connect("postgresql://localhost/mydb") as conn:
    # Administrative, one-time step. Runs CREATE EXTENSION only; it checks that
    # the administrator has already installed the extension files on the server.
    create_extensions(conn)
    register_vector(conn)

    conn.execute("""
        CREATE TABLE items (
            id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
            embedding vector(3)
        )
    """)
    with conn.cursor() as cur:
        cur.executemany(
            "INSERT INTO items (embedding) VALUES (%s)",
            [(Vector([1, 2, 3]),), (Vector([4, 5, 6]),), (Vector([1, 2, 4]),)],
        )

    create_index(conn, table="items", column="embedding", name="items_ngt_idx", edges=12)
    # op_class="vector_cosine_ops" or "vector_l1_ops" selects the metric; the
    # default "vector_l2_ops" matches the <-> operator used below.
    query = Vector([1, 2, 3])
    rows = conn.execute("""
        SELECT id, embedding <-> %s AS distance
        FROM items ORDER BY embedding <-> %s LIMIT %s
    """, (query, query, 2)).fetchall()
    print(rows)
```

Regular application connections only need `register_vector(conn)` and ordinary
SQL; they do not need to create extensions or indexes on every connection.
Register each connection in a pool through that pool's configure hook.
`register_vector_async(conn)` is also available for Psycopg's async connections;
the other convenience functions in this initial client are synchronous only.
There is no pg_ngt-specific vector type: NumPy arrays (with NumPy installed) and `pgvector.Vector` use
pgvector-python's existing adapters.

The server's planner chooses the index. Small tables can use a sequential scan;
use `EXPLAIN` to inspect the plan. NGT search is approximate, supports float
`vector(n)`/L2 with 1–2000 dimensions, and may return fewer rows with filters.
The SQL result distance is still pgvector's `<->` expression.

## Administrative helpers

```python
from pgngt import cache_stats, clear_cache, publish_snapshot, drop_snapshot, gc_snapshots

info = publish_snapshot(conn, ("public", "items_ngt_idx"))
stats = cache_stats(conn)
clear_cache(conn)
removed = drop_snapshot(conn, ("public", "items_ngt_idx"))
collected = gc_snapshots(conn)  # pg_ngt 0.7.0+, superuser only
```

Publish/drop require the SQL EXECUTE privilege and ownership of the index;
`cache_stats` requires its SQL EXECUTE privilege. Those administrative functions
are not granted to PUBLIC by default. Normal searches do not require these
privileges. Python does not bypass PostgreSQL permissions.

All helpers use the supplied connection, close only their own cursor, and **never
commit, roll back or close the connection**. The caller owns transaction handling.
`create_extensions` does not upgrade existing extension versions. Database
exceptions propagate without automatic retry, especially for nontransactional
snapshot operations. Snapshot publication/drop/GC changes server files, so their
file effects cannot be undone by rolling back a SQL transaction.

A string relation name is a single quoted identifier; dots are literal. Use a
`(schema, name)` tuple for qualified tables/index references. `create_index` takes
an unqualified index name because PostgreSQL creates it in the table's schema.
`op_class` must be `vector_l2_ops` (default), `vector_cosine_ops` (`<=>`) or
`vector_l1_ops` (`<+>`); the index only serves its own operator.
Column/index names are quoted, not interpolated as SQL. `if_not_exists=True` uses
PostgreSQL's IF NOT EXISTS behavior; it does not check the existing index definition.
Expression/partial/concurrent indexes and other drivers can use SQL directly;
the server currently does not support concurrent NGT index creation.

## Build locally (no upload or GitHub Actions required)

```sh
python -m build
pip install './dist/pg_ngt-0.8.0-py3-none-any.whl[psycopg]'
```

Building this Python distribution does not build the server extension or fetch
NGT. The source distribution is also client-only. Server installation/build
instructions are maintained in the repository's main `README.md`.

The distribution name is `pg-ngt`, but the import name is `pgngt`, avoiding a
collision with the server's `pg_ngt.so` when running Python in a server build tree.

To test an installed wheel with Psycopg against the repository's isolated server:

```sh
/path/to/venv/bin/python -m unittest discover -s test -p test_python_client.py -v
PGNGT_TEST_PYTHON=/path/to/venv/bin/python bash scripts/test-local.sh
```

The second command requires the native development dependencies described by the
server build instructions. It creates a disposable cluster, not a connection to
your normal database. `test/python_client.py` must only run in that test environment.
