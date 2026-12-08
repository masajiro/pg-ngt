"""Small cold/warm SQL-path benchmark, only for the disposable test cluster."""
import json
import os
from pathlib import Path
import statistics

from cache_concurrency import Session
from integration import sql


def uses_ngt(plan):
    return plan.get("Index Name") == "benchmark_ngt" or any(
        uses_ngt(child) for child in plan.get("Plans", [])
    )


def main():
    sql("""
        CREATE TABLE benchmark_items (id integer PRIMARY KEY, embedding vector(16));
        INSERT INTO benchmark_items SELECT i,
            ARRAY(SELECT sin((i*j)::double precision * 0.01)::real FROM generate_series(1,16) j)::vector
            FROM generate_series(1,2000) i;
        CREATE INDEX benchmark_ngt ON benchmark_items USING ngt (embedding vector_l2_ops);
        ANALYZE benchmark_items;
    """)
    with Session() as session:
        mode = os.environ.get("PGNGT_DISTANCE_MODE", "sql")
        assert mode in ("sql", "native"), mode
        session.query(f"SET ngt.distance_mode={mode};")
        query = session.query("SELECT embedding::text FROM benchmark_items WHERE id=1000;")[0]
        statement = f"SELECT id FROM benchmark_items ORDER BY embedding <-> '{query}' LIMIT 10;"
        session.query("SELECT ngt_clear_cache();")
        before = session.stats()

        def measure():
            plan = json.loads("\n".join(session.query("EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) " + statement)))[0]
            assert uses_ngt(plan["Plan"]), plan
            return plan["Execution Time"]

        cold = measure()
        warm = [measure() for _ in range(10)]
        stats = session.stats()
        assert stats["builds"] == before["builds"] + 1, stats
        assert stats["hits"] >= before["hits"] + 10, stats
        approximate = set(session.query(statement))
        session.query("SET enable_indexscan=off; SET enable_seqscan=on;")
        exact = set(session.query(statement))
        # Read the extension version from pg_ngt.control so this label never
        # goes stale across releases.
        version = next(
            line.split("'")[1]
            for line in (Path(__file__).resolve().parent.parent / "pg_ngt.control").read_text().splitlines()
            if line.startswith("default_version")
        )
        report = {
            "extension": f"pg_ngt {version}", "ngt": "2.9.2", "postgresql": "18.6",
            "rows": 2000, "dimensions": 16, "k": 10, "candidates": 100,
            "epsilon": 0.1, "warm_queries": 10,
            "distance_mode": mode,
            "cold_sql_ms": cold, "warm_sql_median_ms": statistics.median(warm),
            "warm_sql_min_ms": min(warm), "warm_sql_max_ms": max(warm),
            "recall_at_10": len(approximate & exact) / len(exact),
            "graph_builds": stats["builds"] - before["builds"],
            "cache_hits": stats["hits"] - before["hits"],
            "candidate_vector_fetches": stats["vector_fetches"] - before["vector_fetches"],
            "cached_pg_bytes": stats["cached_pg_bytes"],
            "cached_mapping_bytes": stats["cached_mapping_bytes"],
            "note": "EXPLAIN execution time; excludes client/network time. Small synthetic workload, not a production benchmark.",
        }
    sql("DROP TABLE benchmark_items;")
    destination = Path(os.environ["PGHOST"]) / "benchmark.json"
    destination.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    print(f"Benchmark report: {destination}")


if __name__ == "__main__":
    main()
