"""Public SQL coexistence and RLS checks; no pgvector implementation is copied."""
import json

from cache_concurrency import Session
from integration import sql


def uses_index(plan, name):
    return plan.get("Index Name") == name or any(
        uses_index(child, name) for child in plan.get("Plans", [])
    )


def main():
    sql("""
        CREATE TABLE interface_items (id integer PRIMARY KEY, embedding vector(3));
        INSERT INTO interface_items SELECT i, ('[' || i || ',0,0]')::vector FROM generate_series(1,100) i;
        CREATE INDEX interface_hnsw ON interface_items USING hnsw (embedding vector_l2_ops);
        CREATE INDEX interface_ngt ON interface_items USING ngt (embedding vector_l2_ops);
        UPDATE interface_items SET embedding='[0,0,0]' WHERE id=1;
    """)
    assert sql("""
        SELECT array_agg(a.amname ORDER BY a.amname) FROM pg_index i
        JOIN pg_class c ON c.oid=i.indexrelid JOIN pg_am a ON a.oid=c.relam
        WHERE i.indrelid='interface_items'::regclass AND a.amname IN ('hnsw','ngt');
    """).stdout.strip() == "{hnsw,ngt}"
    sql("DROP INDEX interface_hnsw;")
    with Session() as session:
        assert session.nearest(table="interface_items") == ["1"]
        plan = json.loads("\n".join(session.query("""
            EXPLAIN (FORMAT JSON) SELECT id FROM interface_items
            ORDER BY embedding <-> '[0.1,0,0]' LIMIT 1;
        """)))[0]
        assert uses_index(plan["Plan"], "interface_ngt"), plan
        sql("CREATE INDEX interface_hnsw ON interface_items USING hnsw (embedding vector_l2_ops);")
        sql("DROP INDEX interface_ngt;")
        assert session.stats()["cached_graphs"] == 0
        assert session.nearest(table="interface_items") == ["1"]
        plan = json.loads("\n".join(session.query("""
            EXPLAIN (FORMAT JSON) SELECT id FROM interface_items
            ORDER BY embedding <-> '[0.1,0,0]' LIMIT 1;
        """)))[0]
        assert uses_index(plan["Plan"], "interface_hnsw"), plan
    sql("DROP TABLE interface_items;")

    sql("""
        CREATE TABLE interface_rls (id integer PRIMARY KEY, embedding vector(3));
        INSERT INTO interface_rls SELECT i, ('[' || i || ',0,0]')::vector FROM generate_series(1,300) i;
        CREATE INDEX interface_rls_ngt ON interface_rls USING ngt (embedding vector_l2_ops);
        CREATE ROLE pgngt_rls_reader;
        GRANT SELECT ON interface_rls TO pgngt_rls_reader;
        ALTER TABLE interface_rls ENABLE ROW LEVEL SECURITY;
        CREATE POLICY allowed_rows ON interface_rls FOR SELECT TO pgngt_rls_reader USING (id % 50 = 0);
    """)
    with Session() as session:
        session.query("SET ROLE pgngt_rls_reader; SET ngt.search_candidates=2; SET ngt.max_candidates=1000;")
        assert session.query("SELECT has_function_privilege(current_user,'ngt_cache_stats()','EXECUTE');") == ["f"]
        assert session.nearest(table="interface_rls", limit=3) == ["50", "100", "150"]
        plan = json.loads("\n".join(session.query("""
            EXPLAIN (FORMAT JSON) SELECT id FROM interface_rls
            ORDER BY embedding <-> '[0.1,0,0]' LIMIT 3;
        """)))[0]
        assert uses_index(plan["Plan"], "interface_rls_ngt"), plan
    sql("DROP TABLE interface_rls; DROP ROLE pgngt_rls_reader;")
    print("Public SQL tests passed (HNSW/NGT coexistence, DROP invalidation, RLS with iterative NGT search).")


if __name__ == "__main__":
    main()
