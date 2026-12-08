"""Legacy metapage detection and REINDEX, in an offline disposable cluster.

Row records are unchanged. Build a faithful format-3 metapage
metapage fixture offline, restoring checksums before restarting PostgreSQL.
Never run this against a production cluster.
"""
import os
from pathlib import Path
import struct
import subprocess
import sys

from integration import sql


def main():
    work = Path(sys.argv[1]).resolve()
    assert Path(os.environ["PGHOST"]).resolve() == work and work.name.startswith("test-")
    data = work / "data"
    sql("""
        CREATE TABLE storage_upgrade_items (id integer, embedding vector(3));
        INSERT INTO storage_upgrade_items VALUES (1,'[1,0,0]'),(2,'[2,0,0]');
        CREATE INDEX storage_upgrade_ngt ON storage_upgrade_items USING ngt (embedding vector_l2_ops);
    """)
    relation = (data / sql("SELECT pg_relation_filepath('storage_upgrade_ngt');").stdout.strip()).resolve()
    assert relation.is_relative_to(data.resolve())
    checksums = sql("SHOW data_checksums;").stdout.strip() == "on"
    subprocess.run(["pg_ctl", "-D", str(data), "-m", "fast", "-w", "stop"], check=True)
    if checksums:
        subprocess.run(["pg_checksums", "--disable", "-D", str(data)], check=True, capture_output=True)
    with relation.open("r+b") as index:
        page = bytearray(index.read(8192))
        # PostgreSQL 18 page header = 24 bytes; old format-3 metadata = 40 bytes.
        assert len(page) == 8192 and struct.unpack_from("=I", page, 28)[0] == 5
        assert struct.unpack_from("=H", page, 12)[0] == 104
        struct.pack_into("=I", page, 28, 3)
        struct.pack_into("=H", page, 12, 64)
        page[64:104] = bytes(40)
        index.seek(0)
        index.write(page)
    if checksums:
        subprocess.run(["pg_checksums", "--enable", "-D", str(data)], check=True, capture_output=True)
    subprocess.run([
        "pg_ctl", "-D", str(data), "-l", str(work / "server.log"),
        "-o", f"-k {work} -p {os.environ['PGPORT']} -c listen_addresses='' -c huge_pages=off -c io_method=sync",
        "-w", "start",
    ], check=True)
    old = sql("""
        SET enable_seqscan=off;
        SELECT id FROM storage_upgrade_items ORDER BY embedding <-> '[0,0,0]' LIMIT 1;
    """, check=False)
    assert old.returncode != 0 and "unsupported pg_ngt metapage" in old.stderr and "REINDEX" in old.stderr, old
    sql("REINDEX INDEX storage_upgrade_ngt;")
    assert sql("""
        SET enable_seqscan=off;
        SELECT id FROM storage_upgrade_items ORDER BY embedding <-> '[0,0,0]' LIMIT 1;
    """).stdout.strip() == "1"
    sql("DROP TABLE storage_upgrade_items;")
    print("Storage upgrade test passed (format-3 metapage fixture rejected, REINDEX creates format 5).")


if __name__ == "__main__":
    main()
