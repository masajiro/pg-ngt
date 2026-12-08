/* PostgreSQL storage and index access method; native search lives in NGT. */
#include "postgres.h"

#include <math.h>

#include "access/amapi.h"
#include "access/amvalidate.h"
#include "access/generic_xlog.h"
#include "access/genam.h"
#include "access/reloptions.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xlog.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/dependency.h"
#include "catalog/index.h"
#include "catalog/pg_opclass.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "common/hashfn.h"
#include "commands/extension.h"
#include "commands/event_trigger.h"
#include "commands/vacuum.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "storage/bufmgr.h"
#include "storage/bufpage.h"
#include "utils/float.h"
#include "utils/acl.h"
#include "utils/guc.h"
#include "utils/builtins.h"
#include "utils/inval.h"
#include "utils/jsonb.h"
#include "utils/json.h"
#include "utils/memutils.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/selfuncs.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/uuid.h"
#include "utils/timestamp.h"
#include "vector.h"

#include "ngt_engine.h"
#include "pg_ngt_snapshot.h"

#if PG_VERSION_NUM < 180000 || PG_VERSION_NUM >= 190000
#error "This prototype currently targets PostgreSQL 18"
#endif

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(pgngt_handler);
PG_FUNCTION_INFO_V1(pgngt_cache_stats);
PG_FUNCTION_INFO_V1(pgngt_clear_cache);
PG_FUNCTION_INFO_V1(pgngt_publish_snapshot);
PG_FUNCTION_INFO_V1(pgngt_drop_snapshot);
PG_FUNCTION_INFO_V1(pgngt_gc_snapshots);
PG_FUNCTION_INFO_V1(pgngt_snapshot_gc_trigger);
PGDLLEXPORT void _PG_init(void);

#define PGNGT_MAGIC 0x50474e47U
#define PGNGT_VERSION 5
#define PGNGT_MAX_DIM 2000
#define PGNGT_DEAD 1
#define PGNGT_ERROR_SIZE 1024
#define PGNGT_DATA_PAGE 1
#define PGNGT_DELETE_PAGE 2
#define PGNGT_SEEN_INLINE 16

typedef struct PgNgtPageOpaque
{
    uint32 magic;
    uint16 kind;
    uint16 reserved;
    BlockNumber next;
} PgNgtPageOpaque;

typedef struct PgNgtDeletion
{
    BlockNumber block;
    OffsetNumber offset;
    uint16 reserved;
} PgNgtDeletion;

typedef struct PgNgtMeta
{
    uint32 magic;
    uint32 version;
    uint32 dimension;
    BlockNumber tail;
    uint32 tail_offset;
    uint64 generation;
    uint64 vacuum_generation;
    pg_uuid_t incarnation;
    BlockNumber delete_head;
    BlockNumber delete_tail;
    uint32 delete_offset;
    uint64 deleted_count;
} PgNgtMeta;

typedef struct PgNgtTuple
{
    ItemPointerData tid;
    uint16 flags;
    char vector[FLEXIBLE_ARRAY_MEMBER];
} PgNgtTuple;

typedef struct PgNgtOptions
{
    int32 vl_len_;
    int edges;
} PgNgtOptions;

typedef struct PgNgtResult
{
    uint32 id;
    double distance;
} PgNgtResult;

typedef struct PgNgtSeenEntry
{
    uint32 id;
    uint8 status;
} PgNgtSeenEntry;

/* Use PostgreSQL's public hash utility, not a pgvector ANN implementation. */
#define SH_PREFIX pgngt_seen
#define SH_ELEMENT_TYPE PgNgtSeenEntry
#define SH_KEY_TYPE uint32
#define SH_KEY id
#define SH_HASH_KEY(tb, key) hash_bytes_uint32(key)
#define SH_EQUAL(tb, a, b) ((a) == (b))
#define SH_SCOPE static inline
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

typedef struct PgNgtNative
{
    MemoryContextCallback cleanup;
    void *engine;
} PgNgtNative;

typedef struct PgNgtCache
{
    struct PgNgtCache *next;
    MemoryContext context;
    PgNgtNative *native;
    Oid index_oid;
    RelFileLocator locator;
    uint64 generation;
    uint64 vacuum_generation;
    pg_uuid_t incarnation;
    BlockNumber tail;
    OffsetNumber tail_offset;
    int dimension;
    int edges;
    int distance;
    int references;
    bool obsolete;
    bool needs_validation;
    uint64 last_used;
    size_t live_count;
    size_t max_id;
    PgNgtEntry *entries;
    size_t capacity;
    PgNgtReverse *reverse;
    size_t reverse_count;
    size_t reverse_capacity;
    BlockNumber delete_block;
    OffsetNumber delete_offset;
    uint64 deleted_count;
    MemoryContext pending_context;
    uint32 *pending_ids;
    size_t pending_count;
    size_t pending_capacity;
} PgNgtCache;

typedef struct PgNgtCacheRef
{
    MemoryContextCallback cleanup;
    PgNgtCache *cache;
} PgNgtCacheRef;

typedef struct PgNgtScan
{
    MemoryContext context;
    MemoryContext batch_context;
    Buffer pinned;
    bool prepared;
    bool exhausted;
    bool returned;
    double last_distance;
    PgNgtCache *cache;
    Vector *query;
    uint32 seen_inline[PGNGT_SEEN_INLINE];
    size_t seen_count;
    pgngt_seen_hash *seen;
    MemoryContext seen_context;
    PgNgtResult *results;
    size_t count;
    size_t position;
    size_t requested;
    size_t maximum;
    bool iterative;
    float epsilon;
    int distance_mode;
    Vector *distance_scratch;
} PgNgtScan;

enum PgNgtDistanceMode
{
    PGNGT_DISTANCE_SQL,
    PGNGT_DISTANCE_NATIVE
};

static const struct config_enum_entry pgngt_distance_modes[] = {
    {"sql", PGNGT_DISTANCE_SQL, false},
    {"native", PGNGT_DISTANCE_NATIVE, false},
    {NULL, 0, false}
};

static relopt_kind pgngt_relopt_kind;
static int pgngt_candidates = 100;
static int pgngt_max_vectors = 0;
static double pgngt_epsilon = 0.1;
static int pgngt_cache_entries = 2;
static int pgngt_max_candidates = 10000;
static bool pgngt_iterative_scan = true;
static int pgngt_distance_mode = PGNGT_DISTANCE_SQL;
static bool pgngt_use_snapshots = true;
static int pgngt_snapshot_gc_interval = 60;
static TimestampTz pgngt_snapshot_last_gc;
static bool pgngt_snapshot_gc_active;
static uint64 pgngt_snapshot_gc_runs;
static PgNgtSnapshotGCStats pgngt_snapshot_gc_totals;
static PgNgtCache *pgngt_caches;
static uint64 pgngt_cache_builds;
static uint64 pgngt_cache_hits;
static uint64 pgngt_cache_refreshes;
static uint64 pgngt_cache_clock;
static uint64 pgngt_searches;
static uint64 pgngt_expansions;
static uint64 pgngt_vector_fetches;
static uint64 pgngt_native_build_calls;
static uint64 pgngt_native_removals;
static uint64 pgngt_id_reuses;
static uint64 pgngt_delete_events;
static uint64 pgngt_delete_pages;
static uint64 pgngt_delete_checks;
static uint64 pgngt_seen_hash_promotions;
static size_t pgngt_seen_last_ids;
static size_t pgngt_seen_last_bytes;
static size_t pgngt_seen_peak_bytes;
static size_t pgngt_seen_last_max_id;
static uint64 pgngt_snapshot_loads;
static uint64 pgngt_snapshot_failures;
static uint64 pgngt_snapshot_publications;

static bool pgngt_gettuple(IndexScanDesc scan, ScanDirection direction);

static void
pgngt_relcache_invalidate(Datum arg, Oid relation)
{
    PgNgtCache *cache;

    /* Do not allocate/free native resources inside an invalidation callback. */
    for (cache = pgngt_caches; cache != NULL; cache = cache->next)
        if (!OidIsValid(relation) || cache->index_oid == relation)
            cache->needs_validation = true;
}

static bool
pgngt_supported_family(Oid family, Oid type, int *distance)
{
    static const struct
    {
        const char *name;
        int code;
    } metrics[] = {
        {"l2_distance", PGNGT_ENGINE_L2},
        {"cosine_distance", PGNGT_ENGINE_COSINE},
        {"l1_distance", PGNGT_ENGINE_L1},
    };
    Oid extension = get_extension_oid("vector", true);
    Oid function = get_opfamily_proc(family, type, type, 1);
    Oid operator = get_opfamily_member(family, type, type, 1);
    HeapTuple tuple;
    bool supported;

    if (distance != NULL)
        *distance = 0;
    if (!OidIsValid(extension) || !OidIsValid(function) || !OidIsValid(operator))
        return false;
    tuple = SearchSysCache1(TYPEOID, ObjectIdGetDatum(type));
    if (!HeapTupleIsValid(tuple))
        return false;
    supported = strcmp(NameStr(((Form_pg_type) GETSTRUCT(tuple))->typname), "vector") == 0 &&
        getExtensionOfObject(TypeRelationId, type) == extension;
    ReleaseSysCache(tuple);
    if (!supported || getExtensionOfObject(ProcedureRelationId, function) != extension)
        return false;
    /* Each supported opclass binds one pgvector distance function; the code
     * selects the NGT metric built underneath the same ordering. */
    for (size_t i = 0; i < lengthof(metrics); i++)
    {
        char *name = get_func_name(function);

        if (name == NULL)
            return false;
        supported = strcmp(name, metrics[i].name) == 0 &&
            check_amproc_signature(function, FLOAT8OID, true, 2, 2, type, type) &&
            get_opcode(operator) == function;
        pfree(name);
        if (supported)
        {
            if (distance != NULL)
                *distance = metrics[i].code;
            return true;
        }
    }
    return false;
}

void
_PG_init(void)
{
    pgngt_relopt_kind = add_reloption_kind();
    add_int_reloption(pgngt_relopt_kind, "edge_size_for_creation",
                      "NGT graph connections used during construction",
                      10, 2, 200, AccessExclusiveLock);
    DefineCustomIntVariable("ngt.search_candidates",
                            "Maximum ANN candidates returned before SQL filtering",
                            NULL, &pgngt_candidates, 100, 1, 100000,
                            PGC_USERSET, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("ngt.max_scan_vectors",
                            "Optional vector-count guard for a backend graph (0 disables)",
                            NULL, &pgngt_max_vectors, 0, 0, PG_INT32_MAX,
                            PGC_USERSET, 0, NULL, NULL, NULL);
    DefineCustomRealVariable("ngt.epsilon", "NGT search exploration coefficient",
                             NULL, &pgngt_epsilon, 0.1, 0.0, 10.0,
                             PGC_USERSET, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("ngt.cache_entries", "Maximum retained idle graphs per backend",
                            NULL, &pgngt_cache_entries, 2, 0, 32,
                            PGC_USERSET, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("ngt.max_candidates", "Maximum candidates for iterative scans",
                            NULL, &pgngt_max_candidates, 10000, 1, 1000000,
                            PGC_USERSET, 0, NULL, NULL, NULL);
    DefineCustomBoolVariable("ngt.iterative_scan", "Expand ANN candidates when the executor needs more rows",
                             NULL, &pgngt_iterative_scan, true,
                             PGC_USERSET, 0, NULL, NULL, NULL);
    DefineCustomEnumVariable("ngt.distance_mode", "Use SQL-compatible or native NGT result distances",
                             "Native distances may differ from the SQL operator by floating-point rounding.",
                             &pgngt_distance_mode, PGNGT_DISTANCE_SQL, pgngt_distance_modes,
                             PGC_USERSET, 0, NULL, NULL, NULL);
    DefineCustomBoolVariable("ngt.use_snapshots", "Load administrator-published derived disk snapshots",
                             NULL, &pgngt_use_snapshots, true,
                              PGC_USERSET, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("ngt.snapshot_gc_interval", "Seconds between backend opportunistic snapshot sweeps (0 disables timed sweeps)",
                            "DDL-triggered and explicit sweeps are independent of this setting.",
                            &pgngt_snapshot_gc_interval, 60, 0, PG_INT32_MAX / 1000,
                            PGC_SUSET, GUC_UNIT_S, NULL, NULL, NULL);
    MarkGUCPrefixReserved("ngt");
    CacheRegisterRelcacheCallback(pgngt_relcache_invalidate, (Datum) 0);
}

static PgNgtMeta *
pgngt_meta(Page page)
{
    PgNgtMeta *meta = (PgNgtMeta *) PageGetContents(page);

    if (PageIsNew(page) ||
        ((PageHeader) page)->pd_lower != SizeOfPageHeaderData + MAXALIGN(sizeof(PgNgtMeta)) ||
        meta->magic != PGNGT_MAGIC || meta->version != PGNGT_VERSION || meta->generation == 0 ||
        meta->vacuum_generation == 0 ||
        (meta->tail == InvalidBlockNumber ? meta->tail_offset != 0 :
         (meta->tail == 0 || meta->tail_offset == 0 || meta->tail_offset > BLCKSZ / sizeof(ItemIdData))) ||
        (meta->deleted_count == 0 ?
         (meta->delete_head != InvalidBlockNumber || meta->delete_tail != InvalidBlockNumber || meta->delete_offset != 0) :
         (meta->tail == InvalidBlockNumber || meta->delete_head == 0 || meta->delete_head == InvalidBlockNumber ||
          meta->delete_tail == InvalidBlockNumber || meta->delete_tail < meta->delete_head ||
          meta->delete_offset == 0 || meta->delete_offset > BLCKSZ / sizeof(ItemIdData))) ||
        meta->dimension < 1 || meta->dimension > PGNGT_MAX_DIM)
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED),
                        errmsg("invalid or unsupported pg_ngt metapage"),
                        errhint("REINDEX pg_ngt indexes created by an older extension version.")));
    return meta;
}

static int
pgngt_snapshot_identity(Relation index, PgNgtSnapshot *identity)
{
    Buffer buffer;
    Page page;
    PgNgtMeta meta;
    bool valid;

    if (index->rd_rel->relkind != RELKIND_INDEX || index->rd_indam->amgettuple != pgngt_gettuple)
        return 0;
    if (!index->rd_index->indisvalid || !index->rd_index->indisready ||
        RelationGetNumberOfBlocks(index) == 0)
        return -1;
    buffer = ReadBuffer(index, 0);
    LockBuffer(buffer, BUFFER_LOCK_SHARE);
    page = BufferGetPage(buffer);
    valid = !PageIsNew(page) &&
        ((PageHeader) page)->pd_lower == SizeOfPageHeaderData + MAXALIGN(sizeof(PgNgtMeta));
    if (valid)
        meta = *(PgNgtMeta *) PageGetContents(page);
    UnlockReleaseBuffer(buffer);
    /* A sweep must not classify an unreadable/legacy identity as garbage. */
    if (!valid || meta.magic != PGNGT_MAGIC || meta.version != PGNGT_VERSION ||
        meta.dimension < 1 || meta.dimension > PGNGT_MAX_DIM)
        return -1;
    memset(identity, 0, sizeof(*identity));
    identity->index_oid = RelationGetRelid(index);
    identity->locator = index->rd_locator;
    identity->incarnation = meta.incarnation;
    identity->dimension = meta.dimension;
    identity->edges = index->rd_options ? ((PgNgtOptions *) index->rd_options)->edges : 10;
    return 1;
}

static void
pgngt_snapshot_gc_run(bool force, PgNgtSnapshotGCStats *result)
{
    TimestampTz now = GetCurrentTimestamp();
    MemoryContext context;
    MemoryContext old;
    PgNgtSnapshotGCStats stats;

    if (result != NULL)
        memset(result, 0, sizeof(*result));
    if (pgngt_snapshot_gc_active || RecoveryInProgress() ||
        (!force && (pgngt_snapshot_gc_interval == 0 ||
         (pgngt_snapshot_last_gc != 0 && !TimestampDifferenceExceeds(pgngt_snapshot_last_gc, now,
            pgngt_snapshot_gc_interval * 1000)))))
        return;
    pgngt_snapshot_last_gc = now;
    context = AllocSetContextCreate(CurrentMemoryContext, "pg_ngt snapshot GC", ALLOCSET_DEFAULT_SIZES);
    old = MemoryContextSwitchTo(context);
    pgngt_snapshot_gc_active = true;
    PG_TRY();
    {
        pgngt_snapshot_gc(pgngt_snapshot_identity, &stats);
    }
    PG_CATCH();
    {
        pgngt_snapshot_gc_active = false;
        MemoryContextSwitchTo(old);
        MemoryContextDelete(context);
        PG_RE_THROW();
    }
    PG_END_TRY();
    pgngt_snapshot_gc_active = false;
    MemoryContextSwitchTo(old);
    MemoryContextDelete(context);
    pgngt_snapshot_gc_runs++;
    pgngt_snapshot_gc_totals.keys_removed += stats.keys_removed;
    pgngt_snapshot_gc_totals.versions_removed += stats.versions_removed;
    pgngt_snapshot_gc_totals.temporary_files_removed += stats.temporary_files_removed;
    pgngt_snapshot_gc_totals.databases_removed += stats.databases_removed;
    pgngt_snapshot_gc_totals.skipped += stats.skipped;
    pgngt_snapshot_gc_totals.errors += stats.errors;
    if (result != NULL)
        *result = stats;
}

Datum
pgngt_gc_snapshots(PG_FUNCTION_ARGS)
{
    PgNgtSnapshotGCStats stats;
    StringInfoData json;

    if (!superuser())
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE), errmsg("must be superuser to run an explicit pg_ngt snapshot sweep")));
    if (RecoveryInProgress())
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED), errmsg("cannot collect NGT snapshots on a standby")));
    pgngt_snapshot_gc_run(true, &stats);
    initStringInfo(&json);
    appendStringInfo(&json,
        "{\"keys_removed\":" UINT64_FORMAT ",\"versions_removed\":" UINT64_FORMAT
        ",\"temporary_files_removed\":" UINT64_FORMAT ",\"databases_removed\":" UINT64_FORMAT
        ",\"skipped\":" UINT64_FORMAT ",\"errors\":" UINT64_FORMAT "}",
        stats.keys_removed, stats.versions_removed, stats.temporary_files_removed,
        stats.databases_removed, stats.skipped, stats.errors);
    PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in, CStringGetDatum(json.data)));
}

Datum
pgngt_snapshot_gc_trigger(PG_FUNCTION_ARGS)
{
    if (!CALLED_AS_EVENT_TRIGGER(fcinfo))
        ereport(ERROR, (errmsg("pg_ngt snapshot GC trigger must be called as an event trigger")));
    pgngt_snapshot_gc_run(true, NULL);
    PG_RETURN_NULL();
}

static void
pgngt_page_init(Page page, int kind)
{
    PgNgtPageOpaque *opaque;

    PageInit(page, BLCKSZ, sizeof(PgNgtPageOpaque));
    opaque = (PgNgtPageOpaque *) PageGetSpecialPointer(page);
    opaque->magic = PGNGT_MAGIC;
    opaque->kind = kind;
    opaque->next = InvalidBlockNumber;
}

static PgNgtPageOpaque *
pgngt_page_opaque(Page page)
{
    PgNgtPageOpaque *opaque;

    if (PageIsNew(page) || PageGetSpecialSize(page) != MAXALIGN(sizeof(PgNgtPageOpaque)))
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt page header")));
    opaque = (PgNgtPageOpaque *) PageGetSpecialPointer(page);
    if (opaque->magic != PGNGT_MAGIC || opaque->reserved != 0 ||
        (opaque->kind != PGNGT_DATA_PAGE && opaque->kind != PGNGT_DELETE_PAGE))
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt page kind")));
    return opaque;
}

static PgNgtTuple *
pgngt_tuple(Page page, OffsetNumber offset, int dimension)
{
    ItemId item = PageGetItemId(page, offset);
    PgNgtTuple *tuple;
    Vector *vector;
    Size size = offsetof(PgNgtTuple, vector) + VECTOR_SIZE(dimension);

    if (pgngt_page_opaque(page)->kind != PGNGT_DATA_PAGE)
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("pg_ngt row reference points to a non-data page")));
    if (!ItemIdIsNormal(item) || ItemIdGetLength(item) != size)
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED),
                        errmsg("invalid pg_ngt index tuple")));
    tuple = (PgNgtTuple *) PageGetItem(page, item);
    vector = (Vector *) tuple->vector;
    if (VARSIZE(vector) != VECTOR_SIZE(dimension) || vector->dim != dimension ||
        !ItemPointerIsValid(&tuple->tid) || (tuple->flags & ~PGNGT_DEAD) != 0)
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED),
                        errmsg("invalid pg_ngt vector or row reference")));
    return tuple;
}

static void
pgngt_initialize(Relation index, int dimension)
{
    Buffer buffer;
    GenericXLogState *state;
    Page page;
    PgNgtMeta *meta;

    buffer = ReadBuffer(index, P_NEW);
    LockBuffer(buffer, BUFFER_LOCK_EXCLUSIVE);
    if (BufferGetBlockNumber(buffer) != 0)
        elog(ERROR, "pg_ngt index is not empty");
    state = GenericXLogStart(index);
    page = GenericXLogRegisterBuffer(state, buffer, GENERIC_XLOG_FULL_IMAGE);
    PageInit(page, BLCKSZ, 0);
    meta = (PgNgtMeta *) PageGetContents(page);
    meta->magic = PGNGT_MAGIC;
    meta->version = PGNGT_VERSION;
    meta->dimension = dimension;
    meta->tail = InvalidBlockNumber;
    meta->generation = 1;
    meta->vacuum_generation = 1;
    meta->delete_head = meta->delete_tail = InvalidBlockNumber;
    if (!pg_strong_random(meta->incarnation.data, UUID_LEN))
        ereport(ERROR, (errmsg("could not generate pg_ngt storage identity")));
    ((PageHeader) page)->pd_lower = SizeOfPageHeaderData + MAXALIGN(sizeof(PgNgtMeta));
    GenericXLogFinish(state);
    UnlockReleaseBuffer(buffer);
}

static void
pgngt_store(Relation index, Vector *vector, ItemPointer tid)
{
    Buffer meta_buffer;
    Buffer data_buffer = InvalidBuffer;
    PgNgtMeta *meta;
    PgNgtTuple *tuple;
    GenericXLogState *state;
    Page meta_page;
    Page data_page;
    Size size = offsetof(PgNgtTuple, vector) + VARSIZE(vector);
    bool new_page = false;
    OffsetNumber offset;

    CHECK_FOR_INTERRUPTS();
    meta_buffer = ReadBuffer(index, 0);
    /* Serializes appenders and VACUUM. No native graph is modified here. */
    LockBuffer(meta_buffer, BUFFER_LOCK_EXCLUSIVE);
    meta = pgngt_meta(BufferGetPage(meta_buffer));
    if (meta->generation == PG_UINT64_MAX)
        ereport(ERROR, (errmsg("pg_ngt generation counter exhausted"), errhint("REINDEX this index.")));
    if ((uint32) vector->dim != meta->dimension)
        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
                        errmsg("pg_ngt expected %u dimensions, not %d", meta->dimension, vector->dim)));
    if (MAXALIGN(size) + sizeof(ItemIdData) > BLCKSZ - SizeOfPageHeaderData - MAXALIGN(sizeof(PgNgtPageOpaque)))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                        errmsg("vector does not fit in a pg_ngt index page")));

    tuple = palloc0(size);
    tuple->tid = *tid;
    memcpy(tuple->vector, vector, VARSIZE(vector));
    if (meta->tail != InvalidBlockNumber)
    {
        data_buffer = ReadBuffer(index, meta->tail);
        LockBuffer(data_buffer, BUFFER_LOCK_EXCLUSIVE);
        if (pgngt_page_opaque(BufferGetPage(data_buffer))->kind != PGNGT_DATA_PAGE)
            ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt data append page")));
        if (PageGetFreeSpace(BufferGetPage(data_buffer)) < MAXALIGN(size))
        {
            UnlockReleaseBuffer(data_buffer);
            data_buffer = InvalidBuffer;
        }
    }
    if (!BufferIsValid(data_buffer))
    {
        data_buffer = ReadBuffer(index, P_NEW);
        LockBuffer(data_buffer, BUFFER_LOCK_EXCLUSIVE);
        new_page = true;
    }
    state = GenericXLogStart(index);
    meta_page = GenericXLogRegisterBuffer(state, meta_buffer, 0);
    data_page = GenericXLogRegisterBuffer(state, data_buffer,
                                          new_page ? GENERIC_XLOG_FULL_IMAGE : 0);
    if (new_page)
        pgngt_page_init(data_page, PGNGT_DATA_PAGE);
    ((PgNgtMeta *) PageGetContents(meta_page))->tail = BufferGetBlockNumber(data_buffer);
    ((PgNgtMeta *) PageGetContents(meta_page))->generation++;
    offset = PageAddItem(data_page, (Item) tuple, size, InvalidOffsetNumber, false, false);
    if (offset == InvalidOffsetNumber)
        elog(ERROR, "could not add pg_ngt index tuple");
    ((PgNgtMeta *) PageGetContents(meta_page))->tail_offset = offset;
    GenericXLogFinish(state);
    UnlockReleaseBuffer(data_buffer);
    UnlockReleaseBuffer(meta_buffer);
    pfree(tuple);
}

static void
pgngt_build_callback(Relation index, ItemPointer tid, Datum *values,
                     bool *isnull, bool tuple_is_alive, void *state)
{
    double *count = state;
    Vector *vector;

    if (isnull[0])
        return;
    vector = DatumGetVector(values[0]);
    pgngt_store(index, vector, tid);
    if ((Pointer) vector != DatumGetPointer(values[0]))
        pfree(vector);
    *count += 1;
}

static void
pgngt_report_unsupported(void)
{
    ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                    errmsg("pg_ngt supports only pgvector's vector type with L2, cosine or L1 distance"),
                    errhint("Use vector_l2_ops, vector_cosine_ops or vector_l1_ops in the opclass.")));
}

static IndexBuildResult *
pgngt_build(Relation heap, Relation index, IndexInfo *info)
{
    IndexBuildResult *result;
    int dimension = TupleDescAttr(index->rd_att, 0)->atttypmod;
    int distance = 0;
    double tuples = 0;

    if (!pgngt_supported_family(index->rd_opfamily[0], index->rd_opcintype[0], &distance))
        pgngt_report_unsupported();
    if (info->ii_Concurrent)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("pg_ngt does not yet support concurrent index builds")));
    if (heap->rd_rel->relpersistence != RELPERSISTENCE_PERMANENT || heap->rd_rel->relam != HEAP_TABLE_AM_OID)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("pg_ngt currently supports only permanent heap tables")));
    if (dimension < 1 || dimension > PGNGT_MAX_DIM)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_ngt requires vector(n) with 1 to %d dimensions", PGNGT_MAX_DIM)));
    pgngt_initialize(index, dimension);
    result = palloc0(sizeof(IndexBuildResult));
    result->heap_tuples = table_index_build_scan(heap, index, info, true, true,
                                                pgngt_build_callback, &tuples, NULL);
    result->index_tuples = tuples;
    return result;
}

static void
pgngt_buildempty(Relation index)
{
    ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                    errmsg("pg_ngt does not yet support unlogged indexes")));
}

static bool
pgngt_insert(Relation index, Datum *values, bool *isnull, ItemPointer tid,
             Relation heap, IndexUniqueCheck check, bool index_unchanged, IndexInfo *info)
{
    Vector *vector;

    if (isnull[0])
        return false;
    vector = DatumGetVector(values[0]);
    pgngt_store(index, vector, tid);
    if ((Pointer) vector != DatumGetPointer(values[0]))
        pfree(vector);
    return false;
}

static void
pgngt_native_cleanup(void *arg)
{
    PgNgtNative *native = arg;

    pgngt_engine_destroy(native->engine);
    native->engine = NULL;
}

static void
pgngt_cache_destroy(PgNgtCache *cache)
{
    PgNgtCache **link = &pgngt_caches;

    Assert(cache->references == 0);
    while (*link != cache)
    {
        Assert(*link != NULL);
        link = &(*link)->next;
    }
    *link = cache->next;
    MemoryContextDelete(cache->context);
    pfree(cache);
}

static void
pgngt_cache_trim(bool validate)
{
    PgNgtCache *cache = pgngt_caches;
    int retained = 0;

    while (cache != NULL)
    {
        PgNgtCache *next = cache->next;

        if (validate && cache->needs_validation && cache->references == 0)
        {
            HeapTuple tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(cache->index_oid));

            if (!HeapTupleIsValid(tuple))
                cache->obsolete = true;
            else
            {
                Form_pg_class relation = (Form_pg_class) GETSTRUCT(tuple);

                if (relation->relkind != RELKIND_INDEX ||
                    relation->relfilenode != cache->locator.relNumber)
                    cache->obsolete = true;
                ReleaseSysCache(tuple);
            }
            /* Options and the incarnation tag are checked against the opened
             * index before borrowing. Statistics invalidations alone do not
             * require throwing away a graph after VACUUM. */
            cache->needs_validation = false;
        }
        if (cache->obsolete && cache->references == 0)
            pgngt_cache_destroy(cache);
        else if (cache->references == 0)
            retained++;
        cache = next;
    }
    while (retained > pgngt_cache_entries)
    {
        PgNgtCache *oldest = NULL;

        for (cache = pgngt_caches; cache != NULL; cache = cache->next)
            if (cache->references == 0 && (oldest == NULL || cache->last_used < oldest->last_used))
                oldest = cache;
        if (oldest == NULL)
            break; /* Active scans own their graph until their reset callback. */
        pgngt_cache_destroy(oldest);
        retained--;
    }
}

static void
pgngt_cache_release(void *arg)
{
    PgNgtCacheRef *reference = arg;

    if (reference->cache == NULL)
        return;
    Assert(reference->cache->references > 0);
    reference->cache->references--;
    reference->cache = NULL;
    pgngt_cache_trim(false); /* Error/reset callbacks must not do catalog I/O. */
}

static PgNgtReverse *
pgngt_reverse_find(PgNgtCache *cache, BlockNumber block, OffsetNumber offset)
{
    size_t low = 0;
    size_t high = cache->reverse_count;

    while (low < high)
    {
        size_t middle = low + (high - low) / 2;
        PgNgtReverse *entry = &cache->reverse[middle];

        if (entry->block == block && entry->offset == offset)
            return entry;
        if (entry->block < block || (entry->block == block && entry->offset < offset))
            low = middle + 1;
        else
            high = middle;
    }
    return NULL;
}

static void
pgngt_reverse_add(PgNgtCache *cache, BlockNumber block, OffsetNumber offset, uint32 id)
{
    PgNgtReverse *entry;

    if (cache->reverse_count > 0)
    {
        PgNgtReverse *last = &cache->reverse[cache->reverse_count - 1];

        if (last->block > block || (last->block == block && last->offset >= offset))
            ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("pg_ngt record locations are not append ordered")));
    }
    if (cache->reverse_count == cache->reverse_capacity)
    {
        cache->reverse_capacity *= 2;
        cache->reverse = repalloc(cache->reverse, cache->reverse_capacity * sizeof(PgNgtReverse));
    }
    entry = &cache->reverse[cache->reverse_count++];
    entry->block = block;
    entry->offset = offset;
    entry->id = id;
}

static void
pgngt_reverse_compact(PgNgtCache *cache)
{
    size_t count = 0;
    size_t capacity = 128;

    if (cache->reverse_count <= 256 || cache->reverse_count - cache->live_count <= cache->live_count)
        return;
    for (size_t i = 0; i < cache->reverse_count; i++)
        if (cache->reverse[i].id != 0)
            cache->reverse[count++] = cache->reverse[i];
    Assert(count == cache->live_count);
    cache->reverse_count = count;
    while (capacity < count)
        capacity *= 2;
    if (capacity < cache->reverse_capacity)
    {
        cache->reverse = repalloc(cache->reverse, capacity * sizeof(PgNgtReverse));
        cache->reverse_capacity = capacity;
    }
}

static void
pgngt_cache_remove_record(Relation index, PgNgtCache *cache, const PgNgtDeletion *deletion)
{
    PgNgtReverse *reverse = pgngt_reverse_find(cache, deletion->block, deletion->offset);
    PgNgtEntry *entry;
    Buffer buffer;
    PgNgtTuple *tuple;
    char error[PGNGT_ERROR_SIZE] = {0};

    /* A cold cache may have skipped a record already marked dead by a newer
     * VACUUM than the captured metapage. It need not contain every log target. */
    if (reverse == NULL || reverse->id == 0)
        return;
    entry = &cache->entries[reverse->id];
    if (!ItemPointerIsValid(&entry->tid) || entry->block != deletion->block || entry->offset != deletion->offset)
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt reverse mapping")));
    buffer = ReadBuffer(index, entry->block);
    LockBuffer(buffer, BUFFER_LOCK_SHARE);
    tuple = pgngt_tuple(BufferGetPage(buffer), entry->offset, cache->dimension);
    pgngt_delete_checks++;
    if (!(tuple->flags & PGNGT_DEAD) || !ItemPointerEquals(&tuple->tid, &entry->tid))
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("pg_ngt deletion log target is not invalidated")));
    UnlockReleaseBuffer(buffer);
    if (!pgngt_engine_remove(cache->native->engine, reverse->id, error, sizeof(error)))
        ereport(ERROR, (errmsg("NGT object removal failed: %s", error)));
    reverse->id = 0;
    memset(entry, 0, sizeof(PgNgtEntry));
    Assert(cache->live_count > 0);
    cache->live_count--;
    pgngt_native_removals++;
}

static void
pgngt_cache_prune(Relation index, PgNgtCache *cache, const PgNgtMeta *meta)
{
    BlockNumber block;
    OffsetNumber first;
    uint64 consumed = 0;

    Assert(cache->references == 0 && cache->pending_count == 0);
    if (cache->deleted_count == meta->deleted_count)
        return;
    if (cache->deleted_count > meta->deleted_count)
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("pg_ngt deletion sequence went backwards")));
    block = cache->delete_block == InvalidBlockNumber ? meta->delete_head : cache->delete_block;
    first = cache->delete_block == InvalidBlockNumber ? FirstOffsetNumber : cache->delete_offset + 1;
    for (;;)
    {
        PgNgtDeletion events[BLCKSZ / sizeof(PgNgtDeletion)];
        size_t count = 0;
        Buffer buffer;
        Page page;
        PgNgtPageOpaque *opaque;
        OffsetNumber max;
        BlockNumber next;

        CHECK_FOR_INTERRUPTS();
        buffer = ReadBuffer(index, block);
        LockBuffer(buffer, BUFFER_LOCK_SHARE);
        page = BufferGetPage(buffer);
        opaque = pgngt_page_opaque(page);
        if (opaque->kind != PGNGT_DELETE_PAGE)
            ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt deletion log page")));
        max = PageGetMaxOffsetNumber(page);
        next = opaque->next;
        if (block == meta->delete_tail)
        {
            if (max < meta->delete_offset)
                ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt deletion log boundary")));
            max = meta->delete_offset;
        }
        for (OffsetNumber offset = first; offset <= max; offset++)
        {
            ItemId item = PageGetItemId(page, offset);
            PgNgtDeletion *event;

            if (!ItemIdIsNormal(item) || ItemIdGetLength(item) != sizeof(PgNgtDeletion))
                ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt deletion log item")));
            event = (PgNgtDeletion *) PageGetItem(page, item);
            if (event->block == 0 || event->block == InvalidBlockNumber || event->block > meta->tail ||
                event->offset == 0 || event->offset > BLCKSZ / sizeof(ItemIdData) || event->reserved != 0)
                ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt deletion log record")));
            events[count++] = *event;
        }
        UnlockReleaseBuffer(buffer);
        /* Never hold a log-page lock while reading a data page: VACUUM's
         * atomic publication locks data -> log, so the reverse order deadlocks. */
        pgngt_delete_pages++;
        for (size_t i = 0; i < count; i++)
        {
            CHECK_FOR_INTERRUPTS();
            pgngt_cache_remove_record(index, cache, &events[i]);
            pgngt_delete_events++;
            consumed++;
        }
        if (block == meta->delete_tail)
            break;
        if (next == InvalidBlockNumber || next <= block || next > meta->delete_tail)
            ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt deletion log chain")));
        block = next;
        first = FirstOffsetNumber;
    }
    if (consumed != meta->deleted_count - cache->deleted_count)
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("pg_ngt deletion sequence mismatch")));
    cache->delete_block = meta->delete_tail;
    cache->delete_offset = meta->delete_offset;
    cache->deleted_count = meta->deleted_count;
    pgngt_reverse_compact(cache);
}

static void
pgngt_cache_add_pending(PgNgtCache *cache, uint32 id)
{
    if (cache->pending_context == NULL)
    {
        cache->pending_context = AllocSetContextCreate(cache->context,
            "pg_ngt pending object IDs", ALLOCSET_DEFAULT_SIZES);
        cache->pending_capacity = 128;
        cache->pending_ids = MemoryContextAlloc(cache->pending_context,
            cache->pending_capacity * sizeof(uint32));
    }
    if (cache->pending_count == cache->pending_capacity)
    {
        cache->pending_capacity *= 2;
        cache->pending_ids = repalloc(cache->pending_ids, cache->pending_capacity * sizeof(uint32));
    }
    cache->pending_ids[cache->pending_count++] = id;
}

static void
pgngt_cache_load(Relation index, PgNgtCache *cache, const PgNgtMeta *meta)
{
    BlockNumber start = cache->tail == InvalidBlockNumber ? 1 : cache->tail;
    char error[PGNGT_ERROR_SIZE] = {0};

    /* Records never move or reuse offsets in this format. Read only the
     * published suffix, excluding concurrent appends beyond tail_offset. */
    for (BlockNumber block = start; meta->tail != InvalidBlockNumber && block <= meta->tail; block++)
    {
        Buffer buffer;
        Page page;
        OffsetNumber max;
        OffsetNumber first = block == cache->tail ? cache->tail_offset + 1 : FirstOffsetNumber;

        CHECK_FOR_INTERRUPTS();
        buffer = ReadBuffer(index, block);
        LockBuffer(buffer, BUFFER_LOCK_SHARE);
        page = BufferGetPage(buffer);
        if (!PageIsNew(page) && pgngt_page_opaque(page)->kind != PGNGT_DATA_PAGE)
        {
            if (block == meta->tail)
                ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("pg_ngt data boundary points to a log page")));
            UnlockReleaseBuffer(buffer);
            continue;
        }
        max = PageIsNew(page) ? 0 : PageGetMaxOffsetNumber(page);
        if (block == meta->tail)
        {
            if (max < meta->tail_offset)
                ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt append boundary")));
            max = meta->tail_offset;
        }
        for (OffsetNumber offset = first; offset <= max; offset++)
        {
            PgNgtTuple *tuple = pgngt_tuple(page, offset, meta->dimension);
            Vector *vector;
            uint32 id;

            CHECK_FOR_INTERRUPTS();
            if (tuple->flags & PGNGT_DEAD)
                continue;
            if (pgngt_max_vectors > 0 && cache->live_count >= (size_t) pgngt_max_vectors)
                ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                                errmsg("pg_ngt graph vector limit exceeded (%d vectors)", pgngt_max_vectors),
                                errhint("Increase ngt.max_scan_vectors or partition the data.")));
            /* insert() copies into NGT before the page lock/pin is released.
             * Keep no per-object Vector allocation in the PostgreSQL cache. */
            vector = (Vector *) tuple->vector;
            id = pgngt_engine_insert(cache->native->engine, vector->x, meta->dimension, error, sizeof(error));
            if (id == 0)
                ereport(ERROR, (errmsg("NGT object mapping failed: %s", error)));
            if (id >= cache->capacity)
            {
                size_t old_capacity = cache->capacity;

                while (id >= cache->capacity)
                    cache->capacity *= 2;
                cache->entries = repalloc(cache->entries, cache->capacity * sizeof(PgNgtEntry));
                memset(cache->entries + old_capacity, 0,
                    (cache->capacity - old_capacity) * sizeof(PgNgtEntry));
            }
            if (ItemPointerIsValid(&cache->entries[id].tid))
                ereport(ERROR, (errmsg("NGT reused an object ID that is still mapped")));
            if (id <= cache->max_id)
                pgngt_id_reuses++;
            cache->max_id = Max(cache->max_id, (size_t) id);
            cache->entries[id].tid = tuple->tid;
            cache->entries[id].block = block;
            cache->entries[id].offset = offset;
            cache->live_count++;
            pgngt_reverse_add(cache, block, offset, id);
            pgngt_cache_add_pending(cache, id);
        }
        UnlockReleaseBuffer(buffer);
    }
    cache->tail = meta->tail;
    cache->tail_offset = meta->tail_offset;
}

static int
pgngt_id_compare(const void *a, const void *b)
{
    uint32 left = *(const uint32 *) a;
    uint32 right = *(const uint32 *) b;

    return left < right ? -1 : left > right;
}

static void
pgngt_cache_build_native(PgNgtCache *cache)
{
    char error[PGNGT_ERROR_SIZE] = {0};
    size_t batch;

    if (cache->pending_count == 0)
        return;
    /* createIndex() restarts its ID traversal each time. Bound outer calls,
     * rather than letting a fixed-size prefix cause quadratic rescans.
     * Larger builds have longer intervals between interrupt checks; native
     * cancellation/progress and background construction remain future work. */
    /* A reused low ID can need construction even when live_count and max_id
     * are unchanged. Sort the actual pending IDs and build through each batch
     * boundary; never infer pending work from a count or high-water increase. */
    qsort(cache->pending_ids, cache->pending_count, sizeof(uint32), pgngt_id_compare);
    batch = Max((size_t) 512, (cache->pending_count + 63) / 64);
    for (size_t built = 0; built < cache->pending_count; )
    {
        size_t end = Min(cache->pending_count, built + batch);
        uint32 boundary = cache->pending_ids[end - 1];

        CHECK_FOR_INTERRUPTS();
        if (!pgngt_engine_build_until(cache->native->engine, boundary, error, sizeof(error)))
            ereport(ERROR, (errmsg("NGT graph build failed: %s", error)));
        pgngt_native_build_calls++;
        CHECK_FOR_INTERRUPTS();
        if (!pgngt_engine_check_indexed(cache->native->engine, cache->pending_ids + built,
                                       end - built, error, sizeof(error)))
            ereport(ERROR, (errmsg("NGT pending object was not constructed: %s", error)));
        built = end;
    }
    MemoryContextDelete(cache->pending_context);
    cache->pending_context = NULL;
    cache->pending_ids = NULL;
    cache->pending_count = cache->pending_capacity = 0;
}

static void
pgngt_cache_refresh(Relation index, PgNgtCache *cache, const PgNgtMeta *meta)
{
    MemoryContext old = MemoryContextSwitchTo(cache->context);

    Assert(cache->references == 0);
    cache->obsolete = true;
    PG_TRY();
    {
        if (cache->deleted_count != meta->deleted_count)
            pgngt_cache_prune(index, cache, meta);
        pgngt_cache_load(index, cache, meta);
        pgngt_cache_build_native(cache);
    }
    PG_CATCH();
    {
        MemoryContextSwitchTo(old);
        /* A failed native update may have partially changed the graph. Do not
         * retain it under the old generation or let another scan borrow it. */
        pgngt_cache_destroy(cache);
        PG_RE_THROW();
    }
    PG_END_TRY();
    MemoryContextSwitchTo(old);
    cache->generation = meta->generation;
    cache->vacuum_generation = meta->vacuum_generation;
    cache->obsolete = false;
    pgngt_cache_refreshes++;
}

static PgNgtCache *
pgngt_cache_acquire(Relation index)
{
    Buffer buffer;
    PgNgtMeta meta;
    PgNgtCache *cache;
    MemoryContext old;
    int edges = index->rd_options ? ((PgNgtOptions *) index->rd_options)->edges : 10;
    int distance = 0;
    char error[PGNGT_ERROR_SIZE] = {0};
    bool from_snapshot = false;

    /* The opclass is immutable per relfilenode, so the metric is derivable
     * here instead of being duplicated into the metapage. */
    if (!pgngt_supported_family(index->rd_opfamily[0], index->rd_opcintype[0], &distance))
        pgngt_report_unsupported();
    pgngt_snapshot_gc_run(false, NULL);
    /* ReadBuffer(0) on a truncated relation would fail inside smgr with a
     * raw error; mirror pgngt_snapshot_identity and fail with a message
     * that names the actual problem. Unreachable while CREATE INDEX /
     * REINDEX / TRUNCATE hold their exclusive rebuild window. */
    if (RelationGetNumberOfBlocks(index) == 0)
        ereport(ERROR,
                (errcode(ERRCODE_INDEX_CORRUPTED),
                 errmsg("pg_ngt index \"%s\" has no metapage",
                        RelationGetRelationName(index))));
    buffer = ReadBuffer(index, 0);
    LockBuffer(buffer, BUFFER_LOCK_SHARE);
    meta = *pgngt_meta(BufferGetPage(buffer));
    UnlockReleaseBuffer(buffer);
    pgngt_cache_trim(true);
    for (cache = pgngt_caches; cache != NULL; cache = cache->next)
    {
        if (cache->index_oid != RelationGetRelid(index))
            continue;
        if (!cache->obsolete && RelFileLocatorEquals(cache->locator, index->rd_locator) &&
            memcmp(cache->incarnation.data, meta.incarnation.data, UUID_LEN) == 0 &&
            cache->edges == edges &&
            cache->distance == distance &&
            cache->dimension == (int) meta.dimension)
        {
            cache->needs_validation = false;
            if (cache->generation != meta.generation && cache->references == 0)
                pgngt_cache_refresh(index, cache, &meta);
            if (cache->generation == meta.generation)
            {
                if (pgngt_max_vectors > 0 && cache->live_count > (size_t) pgngt_max_vectors)
                    ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                                    errmsg("pg_ngt graph vector limit exceeded (%d vectors)", pgngt_max_vectors)));
                cache->references++;
                cache->last_used = ++pgngt_cache_clock;
                pgngt_cache_hits++;
                return cache;
            }
        }
        cache->obsolete = true;
    }
    pgngt_cache_trim(true);
    old = MemoryContextSwitchTo(TopMemoryContext);
    cache = palloc0(sizeof(PgNgtCache));
    cache->context = AllocSetContextCreate(TopMemoryContext, "pg_ngt cached graph", ALLOCSET_DEFAULT_SIZES);
    cache->index_oid = RelationGetRelid(index);
    cache->locator = index->rd_locator;
    cache->generation = meta.generation;
    cache->vacuum_generation = meta.vacuum_generation;
    cache->incarnation = meta.incarnation;
    cache->delete_block = meta.delete_tail;
    cache->delete_offset = meta.delete_offset;
    cache->deleted_count = meta.deleted_count;
    cache->tail = InvalidBlockNumber;
    cache->dimension = meta.dimension;
    cache->edges = edges;
    cache->distance = distance;
    MemoryContextSwitchTo(cache->context);
    PG_TRY();
    {
        cache->native = palloc0(sizeof(PgNgtNative));
        cache->native->cleanup.func = pgngt_native_cleanup;
        cache->native->cleanup.arg = cache->native;
        MemoryContextRegisterResetCallback(cache->context, &cache->native->cleanup);
        if (pgngt_use_snapshots)
        {
            PgNgtSnapshot expected = {
                .index_oid = cache->index_oid, .locator = cache->locator,
                .incarnation = meta.incarnation, .generation = meta.generation,
                .vacuum_generation = meta.vacuum_generation,
                .deleted_count = meta.deleted_count, .tail = meta.tail,
                .tail_offset = meta.tail_offset, .dimension = meta.dimension, .edges = edges,
                .distance = distance
            };
            PgNgtSnapshot loaded;
            MemoryContext snapshot_context = AllocSetContextCreate(cache->context,
                "pg_ngt loaded snapshot", ALLOCSET_DEFAULT_SIZES);
            int status = pgngt_snapshot_load(&expected, pgngt_max_vectors,
                                             snapshot_context, &loaded, error, sizeof(error));

            if (status == 1)
            {
                /* Establish native ownership before any further palloc. */
                cache->native->engine = loaded.engine;
                cache->live_count = loaded.live_count;
                cache->max_id = loaded.max_id;
                cache->entries = loaded.entries;
                cache->reverse = loaded.reverse;
                cache->reverse_count = loaded.reverse_count;
                cache->tail = loaded.tail;
                cache->tail_offset = loaded.tail_offset;
                cache->delete_block = loaded.delete_block;
                cache->delete_offset = loaded.delete_offset;
                cache->deleted_count = loaded.deleted_count;
                cache->generation = loaded.generation;
                cache->vacuum_generation = loaded.vacuum_generation;
                cache->capacity = 128;
                while (cache->max_id >= cache->capacity)
                    cache->capacity *= 2;
                cache->entries = repalloc(cache->entries, cache->capacity * sizeof(PgNgtEntry));
                memset(cache->entries + cache->max_id + 1, 0,
                    (cache->capacity - cache->max_id - 1) * sizeof(PgNgtEntry));
                cache->reverse_capacity = 128;
                while (cache->reverse_count > cache->reverse_capacity)
                    cache->reverse_capacity *= 2;
                cache->reverse = repalloc(cache->reverse, cache->reverse_capacity * sizeof(PgNgtReverse));
                pgngt_snapshot_loads++;
                from_snapshot = true;
            }
            else
            {
                MemoryContextDelete(snapshot_context);
                if (status < 0)
                {
                    pgngt_snapshot_failures++;
                    ereport(DEBUG1, (errmsg("ignoring derived NGT snapshot: %s", error)));
                }
            }
        }
        if (!from_snapshot)
        {
            cache->native->engine = pgngt_engine_create(meta.dimension, distance, edges, error, sizeof(error));
            if (cache->native->engine == NULL)
                ereport(ERROR, (errmsg("NGT initialization failed: %s", error)));
            cache->capacity = 128;
            cache->entries = palloc0(cache->capacity * sizeof(PgNgtEntry));
            cache->reverse_capacity = 128;
            cache->reverse = palloc0(cache->reverse_capacity * sizeof(PgNgtReverse));
        }
        if (cache->deleted_count != meta.deleted_count)
            pgngt_cache_prune(index, cache, &meta);
        pgngt_cache_load(index, cache, &meta);
        pgngt_cache_build_native(cache);
        cache->generation = meta.generation;
        cache->vacuum_generation = meta.vacuum_generation;
    }
    PG_CATCH();
    {
        MemoryContextSwitchTo(old);
        MemoryContextDelete(cache->context);
        pfree(cache);
        PG_RE_THROW();
    }
    PG_END_TRY();
    MemoryContextSwitchTo(old);
    cache->references = 1;
    cache->last_used = ++pgngt_cache_clock;
    cache->next = pgngt_caches;
    pgngt_caches = cache;
    if (!from_snapshot)
        pgngt_cache_builds++;
    return cache;
}

Datum
pgngt_cache_stats(PG_FUNCTION_ARGS)
{
    StringInfoData json;
    size_t graphs = 0;
    size_t vectors = 0;
    size_t active = 0;
    size_t slots = 0;
    size_t max_id = 0;
    size_t pending = 0;
    Size pg_bytes = 0;
    Size mapping_bytes = 0;
    Size reverse_bytes = 0;
    size_t reverse_entries = 0;
    PgNgtCache *cache;

    pgngt_snapshot_gc_run(false, NULL);
    pgngt_cache_trim(true);
    for (cache = pgngt_caches; cache != NULL; cache = cache->next)
    {
        graphs++;
        vectors += cache->live_count;
        slots += cache->max_id;
        max_id = Max(max_id, cache->max_id);
        pending += cache->pending_count;
        pg_bytes += MemoryContextMemAllocated(cache->context, true);
        mapping_bytes += cache->capacity * sizeof(PgNgtEntry);
        reverse_bytes += cache->reverse_capacity * sizeof(PgNgtReverse);
        reverse_entries += cache->reverse_count;
        if (cache->references > 0)
            active++;
    }
    initStringInfo(&json);
    appendStringInfo(&json,
        "{\"builds\":" UINT64_FORMAT ",\"hits\":" UINT64_FORMAT
        ",\"incremental_refreshes\":" UINT64_FORMAT
        ",\"searches\":" UINT64_FORMAT ",\"expansions\":" UINT64_FORMAT
        ",\"vector_fetches\":" UINT64_FORMAT
        ",\"native_build_calls\":" UINT64_FORMAT
        ",\"native_removals\":" UINT64_FORMAT ",\"id_reuses\":" UINT64_FORMAT
        ",\"delete_log_events\":" UINT64_FORMAT ",\"delete_log_pages\":" UINT64_FORMAT
        ",\"delete_record_checks\":" UINT64_FORMAT
        ",\"cached_graphs\":%zu,\"cached_vectors\":%zu,\"active_graphs\":%zu"
        ",\"cached_pg_bytes\":%zu,\"cached_mapping_bytes\":%zu"
        ",\"cached_id_slots\":%zu,\"cached_max_id\":%zu,\"pending_registrations\":%zu"
        ",\"cached_reverse_bytes\":%zu,\"cached_reverse_entries\":%zu"
        ",\"seen_last_ids\":%zu,\"seen_last_bytes\":%zu,\"seen_peak_bytes\":%zu"
        ",\"seen_last_max_id\":%zu,\"seen_hash_promotions\":" UINT64_FORMAT
        ",\"snapshot_loads\":" UINT64_FORMAT ",\"snapshot_failures\":" UINT64_FORMAT
        ",\"snapshot_publications\":" UINT64_FORMAT
        ",\"snapshot_gc_runs\":" UINT64_FORMAT
        ",\"snapshot_gc_keys_removed\":" UINT64_FORMAT
        ",\"snapshot_gc_versions_removed\":" UINT64_FORMAT
        ",\"snapshot_gc_temporary_files_removed\":" UINT64_FORMAT
        ",\"snapshot_gc_databases_removed\":" UINT64_FORMAT
        ",\"snapshot_gc_skipped\":" UINT64_FORMAT ",\"snapshot_gc_errors\":" UINT64_FORMAT "}",
        pgngt_cache_builds, pgngt_cache_hits, pgngt_cache_refreshes,
        pgngt_searches, pgngt_expansions, pgngt_vector_fetches, pgngt_native_build_calls,
        pgngt_native_removals, pgngt_id_reuses, pgngt_delete_events, pgngt_delete_pages,
        pgngt_delete_checks, graphs, vectors, active,
        pg_bytes, mapping_bytes, slots, max_id, pending, reverse_bytes, reverse_entries,
        pgngt_seen_last_ids, pgngt_seen_last_bytes, pgngt_seen_peak_bytes,
        pgngt_seen_last_max_id, pgngt_seen_hash_promotions,
        pgngt_snapshot_loads, pgngt_snapshot_failures, pgngt_snapshot_publications,
        pgngt_snapshot_gc_runs, pgngt_snapshot_gc_totals.keys_removed,
        pgngt_snapshot_gc_totals.versions_removed, pgngt_snapshot_gc_totals.temporary_files_removed,
        pgngt_snapshot_gc_totals.databases_removed, pgngt_snapshot_gc_totals.skipped,
        pgngt_snapshot_gc_totals.errors);
    PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in, CStringGetDatum(json.data)));
}

Datum
pgngt_clear_cache(PG_FUNCTION_ARGS)
{
    PgNgtCache *cache;

    for (cache = pgngt_caches; cache != NULL; cache = cache->next)
        cache->obsolete = true;
    pgngt_cache_trim(false);
    PG_RETURN_VOID();
}

static Relation
pgngt_snapshot_index(Oid oid)
{
    Relation index = index_open(oid, AccessShareLock);

    if (RecoveryInProgress())
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED), errmsg("cannot publish NGT snapshots on a standby")));
    if (index->rd_indam->amgettuple != pgngt_gettuple)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("relation is not a pg_ngt index")));
    if (!index->rd_index->indisvalid || !index->rd_index->indisready)
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE), errmsg("NGT index is not valid and ready")));
    if (!object_ownercheck(RelationRelationId, oid, GetUserId()))
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE), errmsg("must own the NGT index")));
    return index;
}

Datum
pgngt_publish_snapshot(PG_FUNCTION_ARGS)
{
    Relation index = pgngt_snapshot_index(PG_GETARG_OID(0));
    PgNgtCacheRef *reference = palloc0(sizeof(PgNgtCacheRef));
    PgNgtCache *cache;
    PgNgtSnapshot snapshot;
    StringInfoData json;
    char *base;

    reference->cleanup.func = pgngt_cache_release;
    reference->cleanup.arg = reference;
    MemoryContextRegisterResetCallback(CurrentMemoryContext, &reference->cleanup);
    cache = pgngt_cache_acquire(index);
    reference->cache = cache;
    /* A derived file must not survive ahead of its source WAL: otherwise
     * recovery could later reuse a generation for different registrations. */
    XLogFlush(GetXLogInsertRecPtr());
    snapshot = (PgNgtSnapshot) {
        .index_oid = cache->index_oid, .locator = cache->locator, .incarnation = cache->incarnation,
        .generation = cache->generation, .vacuum_generation = cache->vacuum_generation,
        .deleted_count = cache->deleted_count, .tail = cache->tail, .tail_offset = cache->tail_offset,
        .delete_block = cache->delete_block, .delete_offset = cache->delete_offset,
        .dimension = cache->dimension, .edges = cache->edges, .distance = cache->distance,
        .live_count = cache->live_count,
        .max_id = cache->max_id, .reverse_count = cache->reverse_count,
        .entries = cache->entries, .reverse = cache->reverse, .engine = cache->native->engine
    };
    base = pgngt_snapshot_publish(&snapshot);
    pgngt_snapshot_publications++;
    initStringInfo(&json);
    appendStringInfo(&json, "{\"generation\":" UINT64_FORMAT ",\"live_objects\":%zu,\"max_id\":%zu,\"directory\":",
                      cache->generation, cache->live_count, cache->max_id);
    escape_json(&json, base);
    appendStringInfoChar(&json, '}');
    /* Release explicitly; make the reset callback harmless on normal return. */
    pgngt_cache_release(reference);
    index_close(index, AccessShareLock);
    PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in, CStringGetDatum(json.data)));
}

Datum
pgngt_drop_snapshot(PG_FUNCTION_ARGS)
{
    Oid oid = PG_GETARG_OID(0);
    Relation index = pgngt_snapshot_index(oid);
    int count = pgngt_snapshot_drop(oid);

    index_close(index, AccessShareLock);
    PG_RETURN_INT32(count);
}

static int
pgngt_result_compare(const void *a, const void *b)
{
    const PgNgtResult *left = a;
    const PgNgtResult *right = b;

    if (left->distance < right->distance)
        return -1;
    if (left->distance > right->distance)
        return 1;
    return left->id < right->id ? -1 : left->id > right->id;
}

static void
pgngt_seen_observe(PgNgtScan *scan)
{
    Size bytes = sizeof(scan->seen_inline);

    if (scan->seen != NULL)
        bytes += sizeof(pgngt_seen_hash) + scan->seen->size * sizeof(PgNgtSeenEntry);
    pgngt_seen_last_ids = scan->seen_count;
    pgngt_seen_last_bytes = bytes;
    pgngt_seen_peak_bytes = Max(pgngt_seen_peak_bytes, bytes);
    pgngt_seen_last_max_id = scan->cache == NULL ? 0 : scan->cache->max_id;
}

static bool
pgngt_seen_contains(PgNgtScan *scan, uint32 id)
{
    if (scan->seen != NULL)
        return pgngt_seen_lookup(scan->seen, id) != NULL;
    for (size_t i = 0; i < scan->seen_count; i++)
        if (scan->seen_inline[i] == id)
            return true;
    return false;
}

/* Returns true if already present. Memory depends on processed candidates,
 * never on the largest ID or the number of objects in the index. */
static bool
pgngt_seen_mark(PgNgtScan *scan, uint32 id)
{
    bool found;

    if (scan->seen == NULL)
    {
        if (pgngt_seen_contains(scan, id))
            return true;
        if (scan->seen_count < PGNGT_SEEN_INLINE)
        {
            scan->seen_inline[scan->seen_count++] = id;
            pgngt_seen_observe(scan);
            return false;
        }
        scan->seen_context = AllocSetContextCreate(scan->context,
            "pg_ngt candidate ID set", ALLOCSET_DEFAULT_SIZES);
        scan->seen = pgngt_seen_create(scan->seen_context, 128, NULL);
        for (size_t i = 0; i < scan->seen_count; i++)
            pgngt_seen_insert(scan->seen, scan->seen_inline[i], &found);
        pgngt_seen_hash_promotions++;
    }
    pgngt_seen_insert(scan->seen, id, &found);
    if (!found)
        scan->seen_count++;
    pgngt_seen_observe(scan);
    return found;
}

static void
pgngt_fetch_batch(IndexScanDesc scan, size_t requested)
{
    PgNgtScan *opaque = scan->opaque;
    MemoryContext old;
    PgNgtEngineResult *native_results;
    size_t found = 0;
    char error[PGNGT_ERROR_SIZE] = {0};
    FmgrInfo *distance = NULL;

    MemoryContextReset(opaque->batch_context);
    old = MemoryContextSwitchTo(opaque->batch_context);
    opaque->count = opaque->position = 0;
    opaque->requested = requested;
    opaque->exhausted = !opaque->iterative || requested >= opaque->maximum;
    native_results = palloc(requested * sizeof(PgNgtEngineResult));
    CHECK_FOR_INTERRUPTS();
    if (!pgngt_engine_search(opaque->cache->native->engine, opaque->query->x,
                             opaque->cache->dimension, requested, opaque->epsilon,
                             native_results, &found, error, sizeof(error)))
    {
        opaque->cache->obsolete = true;
        ereport(ERROR, (errmsg("NGT search failed: %s", error)));
    }
    pgngt_searches++;
    CHECK_FOR_INTERRUPTS();
    opaque->results = palloc(found * sizeof(PgNgtResult));
    if (opaque->distance_mode == PGNGT_DISTANCE_SQL)
        distance = index_getprocinfo(scan->indexRelation, 1, 1);
    for (size_t i = 0; i < found; i++)
    {
        double value;
        uint32 id = native_results[i].id;

        CHECK_FOR_INTERRUPTS();
        if (id == 0 || id > opaque->cache->max_id ||
            !ItemPointerIsValid(&opaque->cache->entries[id].tid))
            ereport(ERROR, (errmsg("NGT returned an invalid object ID")));
        if (pgngt_seen_contains(opaque, id))
            continue;
        if (opaque->distance_mode == PGNGT_DISTANCE_SQL)
        {
            if (!pgngt_engine_copy_vector(opaque->cache->native->engine, id,
                                          opaque->cache->dimension, opaque->distance_scratch->x,
                                          error, sizeof(error)))
                ereport(ERROR, (errmsg("NGT candidate vector read failed: %s", error)));
            pgngt_vector_fetches++;
            value = DatumGetFloat8(FunctionCall2Coll(distance,
                scan->indexRelation->rd_indcollation[0],
                PointerGetDatum(opaque->distance_scratch), PointerGetDatum(opaque->query)));
        }
        else
            value = native_results[i].distance;
        /* Expanded ANN searches can discover a closer candidate late. Never
         * emit it out of order; the search remains approximate, not globally exact. */
        if (opaque->returned && value < opaque->last_distance)
        {
            pgngt_seen_mark(opaque, id);
            continue;
        }
        opaque->results[opaque->count].id = id;
        opaque->results[opaque->count].distance = value;
        opaque->count++;
    }
    qsort(opaque->results, opaque->count, sizeof(PgNgtResult), pgngt_result_compare);
    MemoryContextSwitchTo(old);
}

static void
pgngt_prepare(IndexScanDesc scan)
{
    PgNgtScan *opaque = scan->opaque;
    PgNgtCacheRef *reference;
    MemoryContext old;
    Vector *query;

    opaque->prepared = true;
    opaque->exhausted = true;
    pgngt_seen_observe(opaque);
    if (scan->orderByData[0].sk_flags & SK_ISNULL)
        return;
    if (RecoveryInProgress())
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("pg_ngt does not yet support index scans on a standby")));
    if (!IsMVCCSnapshot(scan->xs_snapshot))
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("pg_ngt requires an MVCC snapshot")));
    old = MemoryContextSwitchTo(opaque->context);
    reference = palloc0(sizeof(PgNgtCacheRef));
    reference->cleanup.func = pgngt_cache_release;
    reference->cleanup.arg = reference;
    MemoryContextRegisterResetCallback(opaque->context, &reference->cleanup);
    opaque->cache = pgngt_cache_acquire(scan->indexRelation);
    reference->cache = opaque->cache;
    query = DatumGetVector(scan->orderByData[0].sk_argument);
    if (query->dim != opaque->cache->dimension)
        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
                        errmsg("pg_ngt expected %d query dimensions, not %d", opaque->cache->dimension, query->dim)));
    opaque->query = palloc(VARSIZE(query));
    memcpy(opaque->query, query, VARSIZE(query));
    if ((Pointer) query != DatumGetPointer(scan->orderByData[0].sk_argument))
        pfree(query);
    opaque->maximum = Min(opaque->cache->live_count, (size_t) pgngt_max_candidates);
    /* Small queries stay in the scan's fixed 16-ID buffer. Large/filtered
     * scans lazily promote to a sparse set, not a max_id-sized bitmap. */
    pgngt_seen_observe(opaque);
    opaque->iterative = pgngt_iterative_scan;
    opaque->epsilon = pgngt_epsilon;
    opaque->distance_mode = pgngt_distance_mode;
    opaque->distance_scratch = NULL;
    if (opaque->distance_mode == PGNGT_DISTANCE_SQL)
    {
        opaque->distance_scratch = palloc0(VECTOR_SIZE(opaque->cache->dimension));
        SET_VARSIZE(opaque->distance_scratch, VECTOR_SIZE(opaque->cache->dimension));
        opaque->distance_scratch->dim = opaque->cache->dimension;
    }
    if (opaque->maximum > 0)
        pgngt_fetch_batch(scan, Min(opaque->maximum, (size_t) pgngt_candidates));
    MemoryContextSwitchTo(old);
}

static IndexScanDesc
pgngt_beginscan(Relation index, int nkeys, int norderbys)
{
    IndexScanDesc scan;
    PgNgtScan *opaque;

    if (nkeys != 0 || norderbys != 1)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("pg_ngt requires one distance ORDER BY expression")));
    scan = RelationGetIndexScan(index, nkeys, norderbys);
    opaque = palloc0(sizeof(PgNgtScan));
    opaque->context = AllocSetContextCreate(CurrentMemoryContext, "pg_ngt scan", ALLOCSET_DEFAULT_SIZES);
    opaque->batch_context = AllocSetContextCreate(opaque->context, "pg_ngt search batch", ALLOCSET_DEFAULT_SIZES);
    opaque->pinned = InvalidBuffer;
    scan->opaque = opaque;
    scan->xs_orderbyvals = palloc0(sizeof(Datum));
    scan->xs_orderbynulls = palloc0(sizeof(bool));
    return scan;
}

static void
pgngt_rescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys)
{
    PgNgtScan *opaque = scan->opaque;

    if (BufferIsValid(opaque->pinned))
        ReleaseBuffer(opaque->pinned);
    opaque->pinned = InvalidBuffer;
    if (opaque->seen_context != NULL)
        MemoryContextDelete(opaque->seen_context);
    opaque->seen_context = NULL;
    opaque->seen = NULL;
    opaque->seen_count = 0;
    MemoryContextReset(opaque->batch_context);
    MemoryContextResetOnly(opaque->context);
    opaque->prepared = false;
    opaque->returned = false;
    opaque->cache = NULL;
    opaque->results = NULL;
    opaque->count = 0;
    opaque->position = 0;
    opaque->requested = 0;
    if (orderbys != NULL)
        memmove(scan->orderByData, orderbys, sizeof(ScanKeyData) * scan->numberOfOrderBys);
}

static bool
pgngt_gettuple(IndexScanDesc scan, ScanDirection direction)
{
    PgNgtScan *opaque = scan->opaque;

    if (!ScanDirectionIsForward(direction))
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("pg_ngt supports only forward scans")));
    if (BufferIsValid(opaque->pinned))
        ReleaseBuffer(opaque->pinned);
    opaque->pinned = InvalidBuffer;
    if (!opaque->prepared)
        pgngt_prepare(scan);
    for (;;)
    {
        PgNgtResult *result;
        PgNgtEntry *entry;
        Buffer buffer;
        PgNgtTuple *tuple;

        CHECK_FOR_INTERRUPTS();
        if (opaque->position >= opaque->count)
        {
            if (opaque->exhausted)
                return false;
            pgngt_expansions++;
            pgngt_fetch_batch(scan, Min(opaque->maximum, opaque->requested * 2));
            continue;
        }
        result = &opaque->results[opaque->position++];
        if (pgngt_seen_mark(opaque, result->id))
            continue;
        entry = &opaque->cache->entries[result->id];
        buffer = ReadBuffer(scan->indexRelation, entry->block);
        LockBuffer(buffer, BUFFER_LOCK_SHARE);
        tuple = pgngt_tuple(BufferGetPage(buffer), entry->offset, opaque->cache->dimension);
        if ((tuple->flags & PGNGT_DEAD) || !ItemPointerEquals(&tuple->tid, &entry->tid))
        {
            UnlockReleaseBuffer(buffer);
            continue;
        }
        scan->xs_heaptid = tuple->tid;
        /* Keep the pin until the next amgettuple/rescan/endscan. VACUUM takes
         * a cleanup lock before invalidating this record, preventing TID reuse
         * while PostgreSQL is fetching the heap row. No heap ShareLock needed. */
        LockBuffer(buffer, BUFFER_LOCK_UNLOCK);
        opaque->pinned = buffer;
        opaque->returned = true;
        opaque->last_distance = result->distance;
        scan->xs_recheck = false;
        scan->xs_recheckorderby = false;
        scan->xs_orderbyvals[0] = Float8GetDatum(result->distance);
        scan->xs_orderbynulls[0] = false;
        return true;
    }
}

static void
pgngt_endscan(IndexScanDesc scan)
{
    PgNgtScan *opaque = scan->opaque;

    if (BufferIsValid(opaque->pinned))
        ReleaseBuffer(opaque->pinned);
    MemoryContextDelete(opaque->context);
    pfree(opaque);
    pfree(scan->xs_orderbyvals);
    pfree(scan->xs_orderbynulls);
}

static size_t
pgngt_log_removals(Relation index, Buffer data_buffer, OffsetNumber *removals, size_t count)
{
    Buffer meta_buffer;
    Buffer log_buffer = InvalidBuffer;
    Buffer old_log_buffer = InvalidBuffer;
    GenericXLogState *state;
    PgNgtMeta *meta;
    Page meta_page;
    Page data_page;
    Page log_page;
    bool new_log = false;
    size_t actual = 0;

    /* Take meta -> data only if cleanup locking is immediately possible.
     * Never wait for another backend's pin while keeping the meta lock. */
    for (;;)
    {
        CHECK_FOR_INTERRUPTS();
        meta_buffer = ReadBuffer(index, 0);
        LockBuffer(meta_buffer, BUFFER_LOCK_EXCLUSIVE);
        if (ConditionalLockBufferForCleanup(data_buffer))
            break;
        UnlockReleaseBuffer(meta_buffer);
        LockBufferForCleanup(data_buffer);
        LockBuffer(data_buffer, BUFFER_LOCK_UNLOCK);
    }
    meta = pgngt_meta(BufferGetPage(meta_buffer));
    data_page = BufferGetPage(data_buffer);
    for (size_t i = 0; i < count; i++)
        if (!(pgngt_tuple(data_page, removals[i], meta->dimension)->flags & PGNGT_DEAD))
            removals[actual++] = removals[i];
    if (actual == 0)
    {
        UnlockReleaseBuffer(data_buffer);
        UnlockReleaseBuffer(meta_buffer);
        return 0;
    }
    if (meta->generation == PG_UINT64_MAX || meta->vacuum_generation == PG_UINT64_MAX ||
        meta->deleted_count > PG_UINT64_MAX - actual)
        ereport(ERROR, (errmsg("pg_ngt generation counter exhausted"), errhint("REINDEX this index.")));
    if (meta->delete_tail != InvalidBlockNumber)
    {
        log_buffer = ReadBuffer(index, meta->delete_tail);
        LockBuffer(log_buffer, BUFFER_LOCK_EXCLUSIVE);
        if (pgngt_page_opaque(BufferGetPage(log_buffer))->kind != PGNGT_DELETE_PAGE ||
            pgngt_page_opaque(BufferGetPage(log_buffer))->next != InvalidBlockNumber)
            ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED), errmsg("invalid pg_ngt deletion append page")));
        if (PageGetExactFreeSpace(BufferGetPage(log_buffer)) <
            actual * (MAXALIGN(sizeof(PgNgtDeletion)) + sizeof(ItemIdData)))
        {
            old_log_buffer = log_buffer;
            log_buffer = InvalidBuffer;
        }
    }
    if (!BufferIsValid(log_buffer))
    {
        log_buffer = ReadBuffer(index, P_NEW);
        LockBuffer(log_buffer, BUFFER_LOCK_EXCLUSIVE);
        new_log = true;
    }
    state = GenericXLogStart(index);
    meta_page = GenericXLogRegisterBuffer(state, meta_buffer, 0);
    data_page = GenericXLogRegisterBuffer(state, data_buffer, 0);
    log_page = GenericXLogRegisterBuffer(state, log_buffer, new_log ? GENERIC_XLOG_FULL_IMAGE : 0);
    if (new_log)
        pgngt_page_init(log_page, PGNGT_DELETE_PAGE);
    if (BufferIsValid(old_log_buffer))
    {
        Page old_page = GenericXLogRegisterBuffer(state, old_log_buffer, 0);

        pgngt_page_opaque(old_page)->next = BufferGetBlockNumber(log_buffer);
    }
    meta = (PgNgtMeta *) PageGetContents(meta_page);
    for (size_t i = 0; i < actual; i++)
    {
        PgNgtTuple *tuple = pgngt_tuple(data_page, removals[i], meta->dimension);
        PgNgtDeletion event = {BufferGetBlockNumber(data_buffer), removals[i], 0};
        OffsetNumber offset;

        tuple->flags |= PGNGT_DEAD;
        offset = PageAddItem(log_page, (Item) &event, sizeof(event), InvalidOffsetNumber, false, false);
        if (offset == InvalidOffsetNumber)
            elog(ERROR, "could not append pg_ngt deletion event");
        meta->delete_offset = offset;
    }
    if (meta->delete_head == InvalidBlockNumber)
        meta->delete_head = BufferGetBlockNumber(log_buffer);
    meta->delete_tail = BufferGetBlockNumber(log_buffer);
    meta->deleted_count += actual;
    meta->generation++;
    meta->vacuum_generation++;
    GenericXLogFinish(state);
    UnlockReleaseBuffer(log_buffer);
    if (BufferIsValid(old_log_buffer))
        UnlockReleaseBuffer(old_log_buffer);
    UnlockReleaseBuffer(data_buffer);
    UnlockReleaseBuffer(meta_buffer);
    return actual;
}

static IndexBulkDeleteResult *
pgngt_bulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats,
                 IndexBulkDeleteCallback callback, void *callback_state)
{
    Buffer meta_buffer;
    BlockNumber blocks;
    int dimension;

    if (stats == NULL)
        stats = palloc0(sizeof(IndexBulkDeleteResult));
    stats->num_index_tuples = 0;
    meta_buffer = ReadBuffer(info->index, 0);
    LockBuffer(meta_buffer, BUFFER_LOCK_SHARE);
    dimension = pgngt_meta(BufferGetPage(meta_buffer))->dimension;
    blocks = RelationGetNumberOfBlocks(info->index);
    UnlockReleaseBuffer(meta_buffer);
    for (BlockNumber block = 1; block < blocks; block++)
    {
        Buffer buffer;
        Page page;
        OffsetNumber max;
        OffsetNumber removals[BLCKSZ / sizeof(ItemIdData)];
        size_t remove_count = 0;

        vacuum_delay_point(false);
        buffer = ReadBuffer(info->index, block);
        LockBuffer(buffer, BUFFER_LOCK_SHARE);
        page = BufferGetPage(buffer);
        if (!PageIsNew(page) && pgngt_page_opaque(page)->kind != PGNGT_DATA_PAGE)
        {
            UnlockReleaseBuffer(buffer);
            continue;
        }
        max = PageIsNew(page) ? 0 : PageGetMaxOffsetNumber(page);
        for (OffsetNumber offset = FirstOffsetNumber; offset <= max; offset++)
        {
            PgNgtTuple *tuple = pgngt_tuple(page, offset, dimension);

            if (tuple->flags & PGNGT_DEAD)
                continue;
            if (callback(&tuple->tid, callback_state))
                removals[remove_count++] = offset;
            else
                stats->num_index_tuples++;
        }
        if (remove_count == 0)
        {
            UnlockReleaseBuffer(buffer);
            continue;
        }
        LockBuffer(buffer, BUFFER_LOCK_UNLOCK);
        stats->tuples_removed += pgngt_log_removals(info->index, buffer, removals, remove_count);
    }
    stats->num_pages = RelationGetNumberOfBlocks(info->index);
    stats->estimated_count = false;
    return stats;
}

static bool
pgngt_keep_tuple(ItemPointer tid, void *arg)
{
    return false;
}

static IndexBulkDeleteResult *
pgngt_vacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats)
{
    if (info->analyze_only)
        return stats;
    if (stats == NULL)
        stats = pgngt_bulkdelete(info, stats, pgngt_keep_tuple, NULL);
    return stats;
}

static bytea *
pgngt_options(Datum options, bool validate)
{
    static const relopt_parse_elt table[] = {
        {"edge_size_for_creation", RELOPT_TYPE_INT, offsetof(PgNgtOptions, edges)}
    };

    return (bytea *) build_reloptions(options, validate, pgngt_relopt_kind,
                                      sizeof(PgNgtOptions), table, lengthof(table));
}

static void
pgngt_costestimate(PlannerInfo *root, IndexPath *path, double loop_count,
                   Cost *startup, Cost *total, Selectivity *selectivity,
                   double *correlation, double *pages)
{
    GenericCosts costs = {0};

    if (path->indexorderbys == NIL || (root->tuple_fraction <= 0 && enable_seqscan))
    {
        *startup = *total = get_float8_infinity();
        *selectivity = *correlation = *pages = 0;
        path->path.disabled_nodes = 2;
        return;
    }
    genericcostestimate(root, path, loop_count, &costs);
    /* Approximate steady-state cost: native graph traversal plus heap fetches.
     * Cold cache construction is a separate one-time cost, not paid per query.
     * This estimate still needs calibration against representative workloads. */
    *startup = cpu_operator_cost * (pgngt_candidates + log(Max(path->indexinfo->tuples, 2.0)) * 20);
    *total = *startup + costs.indexTotalCost *
        Min(1.0, pgngt_candidates / Max(path->indexinfo->tuples, 1.0));
    *selectivity = costs.indexSelectivity;
    *correlation = 0;
    *pages = costs.numIndexPages;
}

static bool
pgngt_validate(Oid opclass)
{
    HeapTuple tuple = SearchSysCache1(CLAOID, ObjectIdGetDatum(opclass));
    Form_pg_opclass definition;
    bool supported;

    if (!HeapTupleIsValid(tuple))
        return false;
    definition = (Form_pg_opclass) GETSTRUCT(tuple);
    supported = pgngt_supported_family(definition->opcfamily, definition->opcintype, NULL);
    ReleaseSysCache(tuple);
    if (!supported)
        ereport(INFO, (errmsg("pg_ngt requires pgvector's vector type with the L2, cosine or L1 distance support function")));
    return supported;
}

Datum
pgngt_handler(PG_FUNCTION_ARGS)
{
    IndexAmRoutine *am = makeNode(IndexAmRoutine);

    am->amstrategies = 0;
    am->amsupport = 1;
    am->amcanorderbyop = true;
    am->amoptionalkey = true;
    am->amkeytype = InvalidOid;
    am->ambuild = pgngt_build;
    am->ambuildempty = pgngt_buildempty;
    am->aminsert = pgngt_insert;
    am->ambulkdelete = pgngt_bulkdelete;
    am->amvacuumcleanup = pgngt_vacuumcleanup;
    am->amcostestimate = pgngt_costestimate;
    am->amoptions = pgngt_options;
    am->amvalidate = pgngt_validate;
    am->ambeginscan = pgngt_beginscan;
    am->amrescan = pgngt_rescan;
    am->amgettuple = pgngt_gettuple;
    am->amendscan = pgngt_endscan;
    PG_RETURN_POINTER(am);
}
