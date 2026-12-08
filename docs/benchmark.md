# Small-scale cold/warm cache measurement

Recorded: 2026-12-04. A measurement confirming that the initial implementation's "build the graph on every search" is gone.
**This is not a benchmark of superiority over NGT alone or HNSW, nor of performance on large datasets.**

## Conditions

- ARM64, PostgreSQL 18.6, pgvector 0.8.7, an early pg_ngt development build, NGT 2.9.2.
- 2,000 16-dimensional vectors generated with sine functions.
- L2, k=10, initial candidate count 100, epsilon=0.1, no filters.
- On the same connection: one search with an empty cache, then ten subsequent searches.
- EXPLAIN ANALYZE Execution Time. Client startup and communication time are not included.
- Each measurement was confirmed via the JSON plan to have used the NGT index.

## Results in this environment

The records below are from before the full recomputation copy was removed. Distance-mode measurements of the current implementation follow.

| Item | Value |
| --- | ---: |
| First SQL execution (includes the graph build) | 18.479 ms |
| Median warm-cache SQL execution | 0.0255 ms |
| Warm-cache min–max | 0.024–0.047 ms |
| Full graph builds | 1 |
| Cache hits in the following 10 searches | 10 |
| recall@10 of this query (vs exact search) | 1.0 |

In this measurement, the subsequent searches completed without rebuilding the graph.
These are results for one query on a small dataset; they are not a general guarantee of recall, latency, or throughput.

## Additional measurement after dropping the full copy

Both sql / native modes were measured under the same data conditions. Each test cluster was independent, but because the two tests were run simultaneously this time, this is not a strict speed comparison.

| Item | sql (candidates only) | native (NGT distances) |
| --- | ---: | ---: |
| First SQL execution | 21.651 ms | 21.145 ms |
| Median warm-cache SQL execution | 0.0285 ms | 0.0125 ms |
| Candidate vector fetches across the 11 searches | 1,100 | 0 |
| PostgreSQL-side cache size | 49,200 bytes | 49,200 bytes |
| Mapping allocation | 24,576 bytes | 24,576 bytes |
| Full graph builds / warm-cache hits | 1 / 10 | 1 / 10 |
| recall@10 of the target query | 1.0 | 1.0 |

Cache sizes exclude NGT's native memory and shared_buffers.
In another test, the same 64 vectors at 3 and 2,000 dimensions both kept the PostgreSQL-side cache at 8,192 bytes, confirming that no full-vector copy is retained.
For the meaning of the distance modes and the rounding difference, see `docs/distance-design.md`.

## Rerunning

```sh
PGNGT_BENCHMARK=1 bash scripts/test-local.sh
PGNGT_BENCHMARK=1 PGNGT_DISTANCE_MODE=native bash scripts/test-local.sh
```

This runs after the regression and integration tests on an isolated test cluster.
Results go to standard output and to `benchmark.json` in the test directory.
It never connects to existing databases.
