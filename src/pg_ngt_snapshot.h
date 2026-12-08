#ifndef PGNGT_SNAPSHOT_H
#define PGNGT_SNAPSHOT_H

#include "postgres.h"
#include "storage/relfilelocator.h"
#include "storage/itemptr.h"
#include "utils/memutils.h"
#include "utils/uuid.h"
#include "utils/relcache.h"

typedef struct PgNgtEntry
{
    ItemPointerData tid;
    OffsetNumber offset;
    BlockNumber block;
} PgNgtEntry;

typedef struct PgNgtReverse
{
    BlockNumber block;
    uint32 id;
    OffsetNumber offset;
} PgNgtReverse;

/* No process pointers are written to disk; this view is an in-memory API. */
typedef struct PgNgtSnapshot
{
    Oid index_oid;
    RelFileLocator locator;
    pg_uuid_t incarnation;
    uint64 generation;
    uint64 vacuum_generation;
    uint64 deleted_count;
    BlockNumber tail;
    OffsetNumber tail_offset;
    BlockNumber delete_block;
    OffsetNumber delete_offset;
    int dimension;
    int edges;
    int distance;
    size_t live_count;
    size_t max_id;
    size_t reverse_count;
    PgNgtEntry *entries;
    PgNgtReverse *reverse;
    void *engine;
} PgNgtSnapshot;

/* 1=loaded, 0=not present (no valid CURRENT pointer), -1=present but
 * invalid/incompatible; authoritative PG storage is always the fallback.
 * Allocations belong to the supplied context. */
int pgngt_snapshot_load(const PgNgtSnapshot *expected, int count_guard,
                        MemoryContext context, PgNgtSnapshot *loaded,
                        char *error, size_t error_size);
char *pgngt_snapshot_publish(const PgNgtSnapshot *snapshot);
int pgngt_snapshot_drop(Oid index_oid);

typedef struct PgNgtSnapshotGCStats
{
    uint64 keys_removed;
    uint64 versions_removed;
    uint64 temporary_files_removed;
    uint64 databases_removed;
    uint64 skipped;
    uint64 errors;
} PgNgtSnapshotGCStats;

/* Identity: 1=current NGT storage, 0=not an NGT index, -1=unknown (preserve).
 * GC holds a conditional relation lock throughout identity check and removal. */
typedef int (*PgNgtSnapshotIdentity)(Relation index, PgNgtSnapshot *identity);
void pgngt_snapshot_gc(PgNgtSnapshotIdentity identity, PgNgtSnapshotGCStats *stats);

#endif
