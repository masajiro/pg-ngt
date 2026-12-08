# Distance output and vector retention policy

Recorded: 2026-12-04. Following feedback, the full-vector recomputation copy was removed.
0.8.0 implemented the distance-type expansion (see "Distance selection implemented in 0.8.0" at the end).

## Principles

- For non-quantized graph search, only the neighborhood search range is approximate; as long as candidate distances are computed from the original vectors, re-ranking to improve ANN recall is not mandatory.
- QG/QBG will also be handled in the future. Specifications requiring exact distances will use NGT-side features and take their output distances.
- pg_ngt never keeps a full copy of NGT's original vectors or quantized data for recomputation.
- Other compatibility processing that needs original vectors likewise reads only the required candidates and reuses its working area.

## Current implementation

### Cache build/update

Vectors from saved pages are registered into NGT, and the page is released after copying. Since 0.3.0, `insert()` is used for freed-ID reuse.
On the PostgreSQL side, no per-object `Vector` is allocated or retained.
The ID mapping holds only the TID, block number, and offset (12 bytes per entry in the verification environment).

### `ngt.distance_mode = 'sql'` (default)

The mode that matches SQL `<->` numerically in distance and ordering.
Only the search candidates are fetched from NGT's object space, and a single-candidate buffer is reused to call pgvector's distance functions.
This computation is not for correcting ANN search misses.

The working vector is one candidate's worth, so vector retention is O(D), not O(ND).
Raising the candidate count does not store that many vectors. The search query's own copy and the ID seen-array are held separately.

### `ngt.distance_mode = 'native'`

The distances attached to NGT's results are used directly in candidate order.
Candidate vector fetches and recomputation are skipped, and no distance working vector is allocated.
The metric is the NGT one matching the opclass (L2/Cosine/L1) with non-quantized distance computation.

NGT's current result distances are floats; widening to double in the bridge does not add precision.
Rounding and compute kernels may differ from pgvector's SQL operators, so strict ascending order per the SQL operator is not guaranteed.
The evaluation of SQL's `SELECT embedding <-> query AS distance` itself is still performed by the SQL operator.

Example of re-sorting already-fetched candidates by the SQL definition:

```sql
SET ngt.distance_mode = 'native';
WITH candidates AS MATERIALIZED (
    SELECT id, embedding <-> '[1,2,3]' AS distance
    FROM items ORDER BY embedding <-> '[1,2,3]' LIMIT 10
)
SELECT * FROM candidates ORDER BY distance + 0;
```

The outer sort processes only the chosen candidates; no full-vector copy of everything is needed.
This is not an exact-nearest-neighbor guarantee. To keep numerical and ordering compatibility as-is, use the default `sql`.

## Future QG/QBG implementation

- In the current build, QG/QBG are disabled and no search adapter is implemented.
- The design passes the method and distance-output specification to NGT's search API and uses the exact distances NGT returns.
- `ngt.distance_mode` currently selects the SQL/NGT distance source; it is not an exact-distance specification for QG/QBG.
- Do not confuse NGT-side "exact distance" with bit-for-bit equality against the SQL operator.
- Management of the required original vectors / quantized codes stays on NGT's side; do not return to a pg_ngt full recomputation copy.
- An adapter that cannot fetch candidate original vectors in SQL-compatible mode must explicitly reject that mode or provide a candidates-only fetch path. There is no implicit fallback via a full copy.

## What was verified

- With 64 vectors at 3 and 2,000 dimensions, the PostgreSQL-side cache is 8,192 bytes in both cases. The mapping is 1,536 bytes (allocation for 128 entries).
- These figures exclude NGT's native memory and shared_buffers. NGT-side vector retention grows with dimensionality.
- In native mode, `vector_fetches` does not increase, and changing the setting mid iterative scan or mid cursor keeps the scan's distance mode.
- The tests for native distance handoff, candidate vector fetch, SQL regression, concurrent updates/VACUUM, RLS, and WAL recovery all passed.
- At the time of this memory improvement, the storage format was unchanged (format 3). A later 0.3.0 moved to format 4 for ID reuse and snapshot-area identity. Old indexes updating to 0.3.0 need REINDEX. When updating the library, terminate existing connections and reload.
- 0.4.0 then became format 5, adding the deletion log and page kinds. Updating to 0.4.0 also requires REINDEX for old indexes. The added reverse map is position/ID metadata only and carries no full-vector recomputation copy.

## Distance selection implemented in 0.8.0

Following the instruction "you may include everything NGT supports that can be included", only distance types that actually work with NGT v2.9.2 float objects and that equal pgvector's SQL functions were added. Findings:

- `ObjectSpaceRepository::setDistanceType` accepts, for float: L1/L2/Hamming/Angle/Cosine/NormalizedAngle/NormalizedCosine/Jaccard/SparseJaccard/NormalizedL2/InnerProduct/DotProduct/Poincare/Lorentz.
- **InnerProduct/DotProduct degrade to L2 on float graphs.** The search-method selection in `Graph.cpp` (the `makeMethods<...>` switch) has no Float+InnerProduct case and falls to the default L2. `comparator=ComparatorL2 + setInnerProduct()` is used only in the quantized/refinement families. Exposing inner-product maximization (MIPS) would return wrong results, so it is not allowed.
- **Cosine's formula is `|1−cos|`** (`compareCosineSimilarity` in `PrimitiveComparatorArm.h`), equal to pgvector's `cosine_distance`. L1/L2 are equal as well (L2 is the Euclidean distance, not squared).
- **Angle is radians**, a different scale from pgvector. The Normalized variants set `normalization=true`, which normalizes the stored objects and loses the original vectors (inconsistent with later fetches and SQL recomputation). Both are monotonic transforms of Cosine/L2 with identical ordering, so there is no value in adding them.
- Hamming/Jaccard/SparseJaccard take binary/sparse inputs. Poincare/Lorentz have no pgvector counterparts.

The three adopted types (cosine and L1 in addition to the existing L2):

- The SQL side adds `vector_cosine_ops` (`<=>` / `cosine_distance`) and `vector_l1_ops` (`<+>` / `l1_distance`), included both in the 0.8.0 fresh install and in the 0.7.0→0.8.0 update script.
- The distance kind is not stored in the metapage. An opclass is immutable per relfilenode, so `pgngt_supported_family()` derives it from the distance function name at cache acquisition (no REINDEX).
- The engine ABI is `PGNGT_ENGINE_L2=1 / COSINE=2 / L1=3`; unknown codes are rejected at creation.
- The derived-snapshot map header gains the distance code and `SNAP_VERSION` goes 1→2. Header validation rejects loads whose opclass-derived value does not match, and old-format leftovers safely fall back to a rebuild. The directory naming grammar is unchanged, so automatic collection (GC) still cleans up old-format leftovers as before.
- Unsupported opclasses (e.g. `vector_ip_ops`) are rejected at `CREATE INDEX` build time. PG18 does not automatically call `amvalidate` from `CREATE OPERATOR CLASS` / `CREATE INDEX`, so the build-time `pgngt_report_unsupported()` is the first line of defense and `amvalidate(oid)` is auxiliary diagnostics.
