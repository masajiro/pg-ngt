"""Reuse pgvector-python's public Psycopg 3 type registration."""


def register_vector(conn) -> None:
    from pgvector.psycopg import register_vector as register

    register(conn)


async def register_vector_async(conn) -> None:
    from pgvector.psycopg import register_vector_async as register

    await register(conn)
