"""Distance-source selection and absence of dimension-sized PG cache copies."""
from math import sqrt
from cache_concurrency import Session
from integration import sql


def query(table, dimensions, where="", limit=3):
    return (
        f"SELECT id FROM {table} {where} "
        f"ORDER BY embedding <-> array_fill(0::real,ARRAY[{dimensions}])::vector LIMIT {limit};"
    )


def main():
    for table, dimensions in (("distance_low", 3), ("distance_high", 2000)):
        sql(f"""
            CREATE TABLE {table} (id integer, embedding vector({dimensions}));
            INSERT INTO {table} SELECT i, array_fill(i::real,ARRAY[{dimensions}])::vector
                FROM generate_series(1,64) i;
            CREATE INDEX ON {table} USING ngt (embedding vector_l2_ops);
        """)
    with Session() as session:
        session.query("SET ngt.cache_entries=1; SET ngt.distance_mode=sql;")
        before = session.stats()
        assert session.query(query("distance_low", 3)) == ["1", "2", "3"]
        low = session.stats()
        assert low["vector_fetches"] > before["vector_fetches"]
        session.query("SELECT ngt_clear_cache();")
        assert session.query(query("distance_high", 2000)) == ["1", "2", "3"]
        high = session.stats()
        assert low["cached_vectors"] == high["cached_vectors"] == 64
        # Retained PostgreSQL memory is mapping/metadata, not N * dimensions.
        # This intentionally excludes NGT's native allocations and PG buffer cache.
        assert low["cached_mapping_bytes"] == high["cached_mapping_bytes"]
        assert low["cached_pg_bytes"] == high["cached_pg_bytes"], (low, high)

        session.query("SET ngt.distance_mode=native;")
        before = session.stats()
        assert session.query(query("distance_high", 2000)) == ["1", "2", "3"]
        native = session.stats()
        assert native["vector_fetches"] == before["vector_fetches"]
        assert native["builds"] == before["builds"]
        assert native["hits"] == before["hits"] + 1
        session.query("SET ngt.search_candidates=2;")
        assert session.query(query("distance_high", 2000, "WHERE id % 20=0")) == ["20", "40", "60"]
        assert session.stats()["vector_fetches"] == before["vector_fetches"]

        # The mode belongs to the scan, not a mutable backend-global setting.
        session.query("""
            BEGIN;
            DECLARE d NO SCROLL CURSOR FOR
                SELECT id FROM distance_high
                ORDER BY embedding <-> array_fill(0::real,ARRAY[2000])::vector LIMIT 3;
            FETCH 1 FROM d;
        """)
        before = session.stats()
        session.query("SET ngt.distance_mode=sql;")
        assert session.query("FETCH ALL FROM d;") == ["2", "3"]
        assert session.stats()["vector_fetches"] == before["vector_fetches"]
        session.query("CLOSE d; COMMIT;")
    sql("DROP TABLE distance_low, distance_high;")
    print(
        "Distance tests passed (candidate-only SQL scratch, native distances, iteration, fixed scan mode). "
        f"Retained PG cache for 64 vectors: dim=3 {low['cached_pg_bytes']} bytes, "
        f"dim=2000 {high['cached_pg_bytes']} bytes; mapping={high['cached_mapping_bytes']} bytes."
    )


VECTORS = [(100, 0, 0), (0, 1, 0), (-4, 0, 0), (2.5, 1.5, 0)]
QUERY = (1.0, 0.0, 0.0)


def distances(metric, vector):
    a, b = QUERY, vector
    if metric == "l2":
        return sqrt(sum((x - y) ** 2 for x, y in zip(a, b)))
    if metric == "l1":
        return sum(abs(x - y) for x, y in zip(a, b))
    assert metric == "cosine"
    dot = sum(x * y for x, y in zip(a, b))
    norm = sqrt(sum(x * x for x in a)) * sqrt(sum(y * y for y in b))
    return 1 - dot / norm


def metrics():
    sql("""
        CREATE TABLE metric_cosine (id integer PRIMARY KEY, embedding vector(3));
        CREATE TABLE metric_l1 (id integer PRIMARY KEY, embedding vector(3));
        INSERT INTO metric_cosine VALUES (1,'[100,0,0]'),(2,'[0,1,0]'),(3,'[-4,0,0]'),(4,'[2.5,1.5,0]');
        INSERT INTO metric_l1 SELECT * FROM metric_cosine;
        CREATE INDEX ON metric_cosine USING ngt (embedding vector_cosine_ops);
        CREATE INDEX ON metric_l1 USING ngt (embedding vector_l1_ops);
    """)
    query = "ORDER BY embedding {} '[1,0,0]' LIMIT 4"
    with Session() as session:
        for metric, operator in (("cosine", "<=>"), ("l1", "<+>")):
            table = f"metric_{metric}"
            expected = sorted(range(1, 5), key=lambda i: (distances(metric, VECTORS[i - 1]), i))
            # The index serves its own operator, and SQL-mode distances are
            # exactly the pgvector function values the opclass binds.
            assert session.query(
                f"SELECT id FROM {table} {query.format(operator)};") == [str(i) for i in expected]
            shown = session.query(
                f"SELECT embedding {operator} '[1,0,0]' FROM {table} "
                f"{query.format(operator)};")
            for value, index in zip(shown, expected):
                assert abs(float(value) - distances(metric, VECTORS[index - 1])) < 1e-6
            # Native distances come from NGT's own metric for the same opclass;
            # the ordering must agree with the SQL function within rounding.
            session.query("SET ngt.distance_mode=native;")
            native = session.query(
                f"SELECT id, embedding {operator} '[1,0,0]' FROM {table} "
                f"{query.format(operator)};")
            assert [row.split("|")[0] for row in native] == [str(i) for i in expected]
            for row, index in zip(native, expected):
                assert abs(float(row.split("|")[1]) - distances(metric, VECTORS[index - 1])) < 1e-5
            session.query("SET ngt.distance_mode=sql;")
            # Published derived snapshots must keep the index's metric.
            session.query(f"SELECT ngt_publish_snapshot('{table}_embedding_idx');")
            before = session.stats()
            session.query("SELECT ngt_clear_cache();")
            assert session.query(
                f"SELECT id FROM {table} {query.format(operator)};") == [str(i) for i in expected]
            after = session.stats()
            assert after["snapshot_loads"] == before["snapshot_loads"] + 1
            assert after["builds"] == before["builds"]
        session.query("SELECT ngt_drop_snapshot('metric_cosine_embedding_idx');"
                      "SELECT ngt_drop_snapshot('metric_l1_embedding_idx');")
    sql("DROP TABLE metric_cosine, metric_l1;")
    print("Distance opclass tests passed (cosine/L1 ordering, exact SQL and native distances, metric snapshots).")


if __name__ == "__main__":
    main()
    metrics()
