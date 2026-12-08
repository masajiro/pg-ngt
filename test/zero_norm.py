"""Zero-norm vectors: exact under L2/L1 (see ngt_edge regression); cosine is
lossy today. NGT's cosine graph build can silently drop zero-norm rows and
can also drop non-zero rows near them; which rows survive varies between
builds. This test asserts only stable properties across fresh builds in both
distance modes: no error, unique valid ids, exact pgvector distances for
returned non-zero rows, and ascending distances. The zero-norm row itself has
no reliable value or position. See NOTES.md.
"""
from math import isclose

from cache_concurrency import Session
from integration import sql

# Insert orders: zero vector first (most damaging), middle (partial loss in
# observations), last (usually only the zero row is affected). None marks the
# zero-norm row, whose returned distance and position are not pinned.
CONFIGS = {
    "zero_first": (
        "(1,'[0,0,0]'),(2,'[1,0,0]'),(3,'[0,2,0]')",
        {1: None, 2: 0.0, 3: 1.0},
    ),
    "zero_middle": (
        "(1,'[1,0,0]'),(2,'[0,0,0]'),(3,'[0,2,0]')",
        {1: 0.0, 2: None, 3: 1.0},
    ),
    "zero_last": (
        "(1,'[1,0,0]'),(2,'[0,2,0]'),(3,'[0,0,0]')",
        {1: 0.0, 2: 1.0, 3: None},
    ),
}
# A zero-norm row added only after the build; rows 1 and 2 predate the graph.
LATE = {1: 0.0, 2: 1.0, 4: None}


def check_rows(rows, expected):
    pairs = [row.split("|") for row in rows]
    ids = [index for index, _ in pairs]
    assert len(ids) == len(set(ids)), rows
    assert set(ids) <= {str(index) for index in expected}, rows
    finite = [(index, float(distance)) for index, distance in pairs
              if distance != "NaN"]
    values = [distance for _, distance in finite]
    assert values == sorted(values), rows
    for index, distance in finite:
        if expected[int(index)] is None:
            continue
        assert isclose(distance, expected[int(index)], abs_tol=1e-5), rows


def main():
    for name, (values, _) in CONFIGS.items():
        sql(f"""
            CREATE TABLE {name} (id integer PRIMARY KEY, v vector(3));
            INSERT INTO {name} VALUES {values};
            CREATE INDEX ON {name} USING ngt (v vector_cosine_ops);
        """)
    sql("""
        CREATE TABLE zero_late (id integer PRIMARY KEY, v vector(3));
        INSERT INTO zero_late VALUES (1,'[1,0,0]'),(2,'[0,2,0]');
        CREATE INDEX ON zero_late USING ngt (v vector_cosine_ops);
    """)
    try:
        with Session() as session:
            for mode in ("sql", "native"):
                session.query(f"SET ngt.distance_mode={mode};")
                for name, (_, expected) in CONFIGS.items():
                    for _ in range(3):
                        session.query("SELECT ngt_clear_cache();")
                        rows = session.query(
                            f"SELECT id, v <=> '[1,0,0]' FROM {name} ORDER BY v <=> '[1,0,0]';")
                        check_rows(rows, expected)
            # A zero-norm row inserted after the build must not disturb the
            # rows the graph already holds.
            session.query("SET ngt.distance_mode=sql;")
            session.query("SELECT ngt_clear_cache();")
            before = session.query(
                "SELECT id FROM zero_late ORDER BY v <=> '[1,0,0]';")
            check_rows([f"{row}|0" if row == "1" else f"{row}|1" for row in before], LATE)
            session.query("INSERT INTO zero_late VALUES (4, '[0,0,0]');")
            for _ in range(2):
                rows = session.query(
                    "SELECT id, v <=> '[1,0,0]' FROM zero_late ORDER BY v <=> '[1,0,0]';")
                check_rows(rows, LATE)
                assert set(before) <= {row.split("|")[0] for row in rows}, (before, rows)
    finally:
        sql("DROP TABLE zero_first, zero_middle, zero_last, zero_late;")
    print("Zero-norm tests passed (cosine loss bounded to stable invariants, "
          "post-build insert harmless, both distance modes).")


if __name__ == "__main__":
    main()
