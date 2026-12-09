"""Validate the extension SQL install and update paths in a disposable database.

This verifies a fresh install of the current version (0.1.0), a fresh install
pinned to the previous version (0.0.0), and the 0.0.0 -> 0.1.0 ALTER EXTENSION
UPDATE path, each with all three operator classes working right after
installation.  This test does not claim to test old binaries' on-disk formats.
"""
import subprocess

from integration import sql

ITEMS = (
    "CREATE TABLE items (embedding vector(3));"
    " INSERT INTO items VALUES ('[1,2,3]');"
    " CREATE INDEX items_ngt ON items USING ngt (embedding vector_l2_ops);"
    " REINDEX INDEX items_ngt;"
    " CREATE INDEX items_cosine ON items USING ngt (embedding vector_cosine_ops);"
    " CREATE INDEX items_l1 ON items USING ngt (embedding vector_l1_ops);"
)


def run(name, commands, expected_version):
    sql("CREATE DATABASE pgngt_upgrade_test;")
    try:
        args = ["psql", "-X", "-qAt", "-v", "ON_ERROR_STOP=1", "-d", "pgngt_upgrade_test"]
        for command in commands:
            args += ["-c", command]
        result = subprocess.run(args, check=True, capture_output=True, text=True)
        assert result.stdout.strip().splitlines() == [
            expected_version, "[1,2,3]", "[1,2,3]", "[1,2,3]", "t", "1"], result
    finally:
        sql("DROP DATABASE pgngt_upgrade_test;")
    print(f"Extension SQL test passed ({name}).")


def main():
    version_query = "SELECT extversion FROM pg_extension WHERE extname='pg_ngt';"
    checks = [
        "SET enable_seqscan=off; SELECT embedding FROM items ORDER BY embedding <-> '[1,2,3]' LIMIT 1;",
        "SET enable_seqscan=off; SELECT embedding FROM items ORDER BY embedding <=> '[1,0,0]' LIMIT 1;",
        "SET enable_seqscan=off; SELECT embedding FROM items ORDER BY embedding <+> '[1,0,0]' LIMIT 1;",
        "SELECT (ngt_cache_stats()->>'builds')::integer > 0;",
        "SELECT count(*) FROM pg_event_trigger WHERE evtname='pg_ngt_snapshot_gc' AND evtenabled='O';",
    ]
    run(
        "fresh 0.1.0 default install",
        ["CREATE EXTENSION vector; CREATE EXTENSION pg_ngt;", ITEMS, version_query, *checks],
        "0.1.0",
    )
    run(
        "fresh 0.0.0 pinned install",
        ["CREATE EXTENSION vector; CREATE EXTENSION pg_ngt VERSION '0.0.0';", ITEMS, version_query, *checks],
        "0.0.0",
    )
    run(
        "0.0.0 -> 0.1.0 update with existing indexes",
        ["CREATE EXTENSION vector; CREATE EXTENSION pg_ngt VERSION '0.0.0';", ITEMS,
         "ALTER EXTENSION pg_ngt UPDATE TO '0.1.0';", version_query, *checks],
        "0.1.0",
    )


if __name__ == "__main__":
    main()
