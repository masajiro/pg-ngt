"""Validate the extension SQL install path in a disposable database.

This verifies a fresh install of the current version (0.0.0) and that all
three operator classes work right after installation.  Update paths will be
covered here as update scripts are added with future releases; this test does
not claim to test old binaries' on-disk formats.
"""
import json
from pathlib import Path
import subprocess

from integration import sql


def main():
    sql("CREATE DATABASE pgngt_upgrade_test;")
    result = subprocess.run(
        ["psql", "-X", "-qAt", "-v", "ON_ERROR_STOP=1", "-d", "pgngt_upgrade_test",
         "-c", "CREATE EXTENSION vector; CREATE EXTENSION pg_ngt VERSION '0.0.0';",
         "-c", "CREATE TABLE items (embedding vector(3)); INSERT INTO items VALUES ('[1,2,3]'); CREATE INDEX items_ngt ON items USING ngt (embedding vector_l2_ops);",
         "-c", "REINDEX INDEX items_ngt;",
         "-c", "CREATE INDEX items_cosine ON items USING ngt (embedding vector_cosine_ops); CREATE INDEX items_l1 ON items USING ngt (embedding vector_l1_ops);",
         "-c", "SELECT extversion FROM pg_extension WHERE extname='pg_ngt';",
         "-c", "SET enable_seqscan=off; SELECT embedding FROM items ORDER BY embedding <-> '[1,2,3]' LIMIT 1;",
         "-c", "SET enable_seqscan=off; SELECT embedding FROM items ORDER BY embedding <=> '[1,0,0]' LIMIT 1;",
         "-c", "SET enable_seqscan=off; SELECT embedding FROM items ORDER BY embedding <+> '[1,0,0]' LIMIT 1;",
         "-c", "SELECT (ngt_cache_stats()->>'builds')::integer > 0;",
         "-c", "SELECT count(*) FROM pg_event_trigger WHERE evtname='pg_ngt_snapshot_gc' AND evtenabled='O';"],
        check=True, capture_output=True, text=True,
    )
    assert result.stdout.strip().splitlines() == ["0.0.0", "[1,2,3]", "[1,2,3]", "[1,2,3]", "t", "1"], result
    sql("DROP DATABASE pgngt_upgrade_test;")
    print("Extension SQL install test passed (fresh 0.0.0, three operator classes, searches, cache, GC trigger).")


if __name__ == "__main__":
    main()
