#!/usr/bin/env python3
"""Build a deterministic client-only Go source archive, never upload anything."""

import gzip
import io
from pathlib import Path
import re
import tarfile


def main():
    root = Path(__file__).resolve().parents[1]
    source = root / "go"
    match = re.search(r'^const Version = "(\d+\.\d+\.\d+)"$', (source / "pgngt.go").read_text(), re.M)
    if match is None:
        raise SystemExit("Cannot read Go client version")
    name = f"pg-ngt-go-{match.group(1)}"
    files = sorted([*source.glob("*.go"), *(source / filename for filename in ("go.mod", "go.sum", "README.md", "LICENSE"))])
    for path in files:
        if not path.is_file() or path.is_symlink():
            raise SystemExit(f"Missing/nonregular Go source file: {path}")
    output = root / "dist" / f"{name}.tar.gz"
    output.parent.mkdir(exist_ok=True)
    with output.open("wb") as raw:
        with gzip.GzipFile(fileobj=raw, mode="wb", filename="", mtime=0) as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.PAX_FORMAT) as archive:
                for path in files:
                    data = path.read_bytes()
                    member = tarfile.TarInfo(f"{name}/{path.name}")
                    member.size = len(data)
                    member.mode = 0o644
                    member.mtime = 0
                    archive.addfile(member, io.BytesIO(data))
    print(output)


if __name__ == "__main__":
    main()
