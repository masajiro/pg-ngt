/* Optional derived disk cache. PostgreSQL records/WAL remain authoritative. */
#include "postgres.h"

#include <ctype.h>
#include <sys/stat.h>

#include "access/xlog.h"
#include "access/relation.h"
#include "catalog/pg_database.h"
#include "miscadmin.h"
#include "storage/fd.h"
#include "storage/lock.h"
#include "storage/lmgr.h"
#include "port/pg_crc32c.h"
#include "utils/inval.h"
#include "utils/syscache.h"

#include "ngt_engine.h"
#include "pg_ngt_snapshot.h"

#define SNAP_MAGIC 0x4e475453U
/* Version 2 added the distance metric to the map header. Directory names and
 * the CURRENT/manifest layout are unchanged, so collectors still recognize
 * version-1 leftovers of an upgraded installation. */
#define SNAP_VERSION 2
#define SNAP_FILES 32
#define SNAP_NAME 64

typedef struct SnapshotHeader
{
    uint32 magic;
    uint32 version;
    uint32 byte_order;
    uint32 pg_major;
    uint64 system_identifier;
    TimeLineID timeline;
    Oid index_oid;
    RelFileLocator locator;
    pg_uuid_t incarnation;
    uint64 generation;
    uint64 vacuum_generation;
    uint64 deleted_count;
    uint64 live_count;
    uint64 max_id;
    uint64 reverse_count;
    BlockNumber tail;
    uint32 tail_offset;
    BlockNumber delete_block;
    uint32 delete_offset;
    int32 dimension;
    int32 edges;
    int32 distance; /* A PGNGT_ENGINE_* code; snapshots adopt only this metric. */
    uint32 entry_size;
    uint32 reverse_size;
    char engine_abi[64];
} SnapshotHeader;

typedef struct SnapshotFile
{
    char name[SNAP_NAME];
    uint64 size;
    pg_crc32c crc;
} SnapshotFile;

typedef struct SnapshotManifest
{
    uint32 magic;
    uint32 version;
    uint32 count;
    SnapshotFile files[SNAP_FILES];
    pg_crc32c checksum;
} SnapshotManifest;

typedef struct SnapshotCurrent
{
    uint32 magic;
    uint32 version;
    uint64 generation;
    char directory[40];
    pg_crc32c checksum;
} SnapshotCurrent;

static void
snapshot_lock_key(Oid index_oid, uint32 namespace, LOCKMODE mode, bool acquire)
{
    LOCKTAG tag;

    /* A reserved advisory-key namespace for snapshot file lifetime only.
     * No PostgreSQL buffer lock is held while acquiring this lock. */
    SET_LOCKTAG_ADVISORY(tag, MyDatabaseId, namespace, index_oid, 1);
    if (acquire)
        LockAcquire(&tag, mode, false, false);
    else
        LockRelease(&tag, mode, false);
}

static void
snapshot_lock(Oid index_oid, LOCKMODE mode, bool acquire)
{
    snapshot_lock_key(index_oid, SNAP_MAGIC, mode, acquire);
}

static bool
snapshot_try_lock(Oid index_oid, uint32 namespace)
{
    LOCKTAG tag;

    SET_LOCKTAG_ADVISORY(tag, MyDatabaseId, namespace, index_oid, 1);
    return LockAcquire(&tag, ExclusiveLock, false, true) != LOCKACQUIRE_NOT_AVAIL;
}

static bool
private_directory(const char *path, bool create)
{
    struct stat st;

    if (lstat(path, &st) != 0)
    {
        if (!create || errno != ENOENT)
            return false;
        if ((mkdir(path, 0700) != 0 && errno != EEXIST) || lstat(path, &st) != 0)
            return false;
    }
    return S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 077) == 0;
}

static void
snapshot_paths(const PgNgtSnapshot *snapshot, char *base, bool create)
{
    char root[MAXPGPATH];
    char database[MAXPGPATH];
    char uuid[33];

    for (int i = 0; i < UUID_LEN; i++)
        snprintf(uuid + i * 2, 3, "%02x", snapshot->incarnation.data[i]);
    if (snprintf(root, sizeof(root), "%s/pg_ngt_snapshots", DataDir) >= sizeof(root) ||
        snprintf(database, sizeof(database), "%s/%u", root, MyDatabaseId) >= sizeof(database) ||
        snprintf(base, MAXPGPATH, "%s/%u-%u-%u-%s-%d-%d-%u", database,
                 snapshot->index_oid, snapshot->locator.spcOid, snapshot->locator.relNumber,
                 uuid, snapshot->dimension, snapshot->edges, GetWALInsertionTimeLine()) >= MAXPGPATH - 128)
        ereport(ERROR, (errmsg("pg_ngt snapshot path is too long")));
    if (create && (!private_directory(root, true) || !private_directory(database, true) ||
                   !private_directory(base, true)))
        ereport(ERROR, (errcode_for_file_access(), errmsg("could not create private pg_ngt snapshot directory")));
}

/* Checked composition of the snapshot root and per-database directory for
 * callers that need them without a full snapshot path. */
static bool
snapshot_root(char *root, char *database)
{
    return snprintf(root, MAXPGPATH, "%s/pg_ngt_snapshots", DataDir) < MAXPGPATH &&
        snprintf(database, MAXPGPATH, "%s/%u", root, MyDatabaseId) < MAXPGPATH;
}

static bool
safe_file(const char *name, size_t capacity)
{
    size_t length = strnlen(name, capacity);

    if (length == 0 || length == capacity || !isalnum((unsigned char) name[0]) || strstr(name, "..") != NULL)
        return false;
    for (size_t i = 0; i < length; i++)
        if (!isalnum((unsigned char) name[i]) && name[i] != '_' && name[i] != '-' && name[i] != '.')
            return false;
    return true;
}

static bool
safe_snapshot(const char *name)
{
    if (strnlen(name, 40) != 33 || name[0] != 'v')
        return false;
    for (int i = 1; i < 33; i++)
        if (!isxdigit((unsigned char) name[i]))
            return false;
    return true;
}

static bool
file_crc(const char *path, uint64 *size, pg_crc32c *crc)
{
    char buffer[32768];
    struct stat st;
    FILE *file;
    size_t count;
    bool valid;

    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode))
        return false;
    file = AllocateFile(path, "rb");
    if (file == NULL)
        return false;
    *size = 0;
    INIT_CRC32C(*crc);
    while ((count = fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        CHECK_FOR_INTERRUPTS();
        COMP_CRC32C(*crc, buffer, count);
        *size += count;
    }
    valid = !ferror(file) && *size == (uint64) st.st_size;
    FIN_CRC32C(*crc);
    if (FreeFile(file) != 0)
        valid = false;
    return valid;
}

static bool
read_fixed(const char *path, void *data, size_t size)
{
    struct stat st;
    FILE *file;
    bool valid;

    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || (uint64) st.st_size != size)
        return false;
    file = AllocateFile(path, "rb");
    if (file == NULL)
        return false;
    valid = fread(data, 1, size, file) == size && !ferror(file);
    if (FreeFile(file) != 0)
        valid = false;
    return valid;
}

static bool
read_current(const char *base, SnapshotCurrent *current)
{
    char path[MAXPGPATH];
    pg_crc32c crc;

    snprintf(path, sizeof(path), "%s/CURRENT", base);
    if (!read_fixed(path, current, sizeof(*current)) || current->magic != SNAP_MAGIC ||
        current->version != SNAP_VERSION || !safe_snapshot(current->directory))
        return false;
    INIT_CRC32C(crc);
    COMP_CRC32C(crc, current, offsetof(SnapshotCurrent, checksum));
    FIN_CRC32C(crc);
    return EQ_CRC32C(crc, current->checksum);
}

static bool
verify_files(const char *directory)
{
    SnapshotManifest manifest;
    pg_crc32c crc;
    char path[MAXPGPATH];
    const char *required[] = {"obj", "grp", "prf", "tre", "pgngt.map"};
    bool present[lengthof(required)] = {false};

    snprintf(path, sizeof(path), "%s/CHECKSUMS", directory);
    if (!read_fixed(path, &manifest, sizeof(manifest)) || manifest.magic != SNAP_MAGIC ||
        manifest.version != SNAP_VERSION || manifest.count == 0 || manifest.count > SNAP_FILES)
        return false;
    INIT_CRC32C(crc);
    COMP_CRC32C(crc, &manifest, offsetof(SnapshotManifest, checksum));
    FIN_CRC32C(crc);
    if (!EQ_CRC32C(crc, manifest.checksum))
        return false;
    for (uint32 i = 0; i < manifest.count; i++)
    {
        uint64 size;

        if (!safe_file(manifest.files[i].name, sizeof(manifest.files[i].name)))
            return false;
        for (uint32 j = 0; j < i; j++)
            if (strcmp(manifest.files[i].name, manifest.files[j].name) == 0)
                return false;
        snprintf(path, sizeof(path), "%s/%s", directory, manifest.files[i].name);
        if (!file_crc(path, &size, &crc) || size != manifest.files[i].size ||
            !EQ_CRC32C(crc, manifest.files[i].crc))
            return false;
        for (size_t j = 0; j < lengthof(required); j++)
            present[j] |= strcmp(manifest.files[i].name, required[j]) == 0;
    }
    for (size_t j = 0; j < lengthof(required); j++)
        if (!present[j])
            return false;
    return true;
}

static bool
load_map(const char *directory, const PgNgtSnapshot *expected, int guard,
         MemoryContext context, PgNgtSnapshot *loaded)
{
    SnapshotHeader header;
    char path[MAXPGPATH];
    FILE *file;
    struct stat st;
    uint64 bytes;
    size_t active = 0;
    size_t reverse_active = 0;
    bool valid;

    snprintf(path, sizeof(path), "%s/pgngt.map", directory);
    file = AllocateFile(path, "rb");
    if (file == NULL)
        return false;
    valid = fread(&header, 1, sizeof(header), file) == sizeof(header);
    if (!valid || header.magic != SNAP_MAGIC || header.version != SNAP_VERSION ||
        header.byte_order != 0x01020304U || header.pg_major != PG_VERSION_NUM / 10000 ||
        header.system_identifier != GetSystemIdentifier() || header.timeline != GetWALInsertionTimeLine() ||
        header.index_oid != expected->index_oid || !RelFileLocatorEquals(header.locator, expected->locator) ||
        memcmp(header.incarnation.data, expected->incarnation.data, UUID_LEN) != 0 ||
        header.dimension != expected->dimension || header.edges != expected->edges ||
        header.distance != expected->distance || header.distance < 1 ||
        strncmp(header.engine_abi, pgngt_engine_snapshot_abi(), sizeof(header.engine_abi)) != 0 ||
        header.generation == 0 || header.vacuum_generation == 0 ||
        header.generation > expected->generation || header.vacuum_generation > expected->vacuum_generation ||
        header.deleted_count > expected->deleted_count ||
        header.live_count > header.max_id || header.reverse_count < header.live_count ||
        header.max_id >= PG_UINT32_MAX ||
        /* The consumer doubles its capacity from 128 until it strictly
         * exceeds the count, so a loadable map must leave room for that
         * final doubling without exceeding MaxAllocSize (pg_ngt.c). */
        header.reverse_count > MaxAllocSize / 2 / sizeof(PgNgtReverse) ||
        header.max_id + 1 > MaxAllocSize / 2 / sizeof(PgNgtEntry) ||
        header.entry_size != sizeof(PgNgtEntry) || header.reverse_size != sizeof(PgNgtReverse) ||
        (header.tail == InvalidBlockNumber ?
         (header.tail_offset != 0 || header.live_count != 0) :
         (header.tail == 0 || header.tail_offset == 0 || header.tail_offset > BLCKSZ / sizeof(ItemIdData))) ||
        (header.deleted_count == 0 ?
         (header.delete_block != InvalidBlockNumber || header.delete_offset != 0) :
         (header.delete_block == 0 || header.delete_block == InvalidBlockNumber ||
          header.delete_offset == 0 || header.delete_offset > BLCKSZ / sizeof(ItemIdData))) ||
        (guard > 0 && header.live_count > (uint64) guard) ||
        (header.tail != InvalidBlockNumber &&
         (expected->tail == InvalidBlockNumber || header.tail > expected->tail ||
          (header.tail == expected->tail && header.tail_offset > expected->tail_offset))))
    {
        FreeFile(file);
        return false;
    }
    bytes = sizeof(header) + (header.max_id + 1) * sizeof(PgNgtEntry) + header.reverse_count * sizeof(PgNgtReverse);
    if (fstat(fileno(file), &st) != 0 || bytes != (uint64) st.st_size)
    {
        FreeFile(file);
        return false;
    }
    loaded->entries = MemoryContextAlloc(context, (header.max_id + 1) * sizeof(PgNgtEntry));
    loaded->reverse = MemoryContextAlloc(context, Max((uint64) 1, header.reverse_count) * sizeof(PgNgtReverse));
    valid = fread(loaded->entries, sizeof(PgNgtEntry), header.max_id + 1, file) == header.max_id + 1 &&
        fread(loaded->reverse, sizeof(PgNgtReverse), header.reverse_count, file) == header.reverse_count && !ferror(file);
    if (FreeFile(file) != 0)
        valid = false;
    if (!valid || ItemPointerIsValid(&loaded->entries[0].tid))
        return false;
    for (size_t id = 1; id <= header.max_id; id++)
    {
        PgNgtEntry *entry = &loaded->entries[id];

        CHECK_FOR_INTERRUPTS();
        if (!ItemPointerIsValid(&entry->tid))
            continue;
        if (entry->block == 0 || entry->block == InvalidBlockNumber || entry->offset == 0 || entry->block > header.tail)
            return false;
        active++;
    }
    for (size_t i = 0; i < header.reverse_count; i++)
    {
        PgNgtReverse *entry = &loaded->reverse[i];

        CHECK_FOR_INTERRUPTS();
        if (entry->block == 0 || entry->block == InvalidBlockNumber || entry->offset == 0 || entry->id > header.max_id ||
            (i > 0 && (loaded->reverse[i-1].block > entry->block ||
             (loaded->reverse[i-1].block == entry->block && loaded->reverse[i-1].offset >= entry->offset))))
            return false;
        if (entry->id != 0)
        {
            PgNgtEntry *forward = &loaded->entries[entry->id];

            if (!ItemPointerIsValid(&forward->tid) || forward->block != entry->block || forward->offset != entry->offset)
                return false;
            reverse_active++;
        }
    }
    if (active != header.live_count || reverse_active != active)
        return false;
    *loaded = (PgNgtSnapshot) {
        .index_oid = header.index_oid, .locator = header.locator, .incarnation = header.incarnation,
        .generation = header.generation, .vacuum_generation = header.vacuum_generation,
        .deleted_count = header.deleted_count, .tail = header.tail, .tail_offset = header.tail_offset,
        .delete_block = header.delete_block, .delete_offset = header.delete_offset,
        .dimension = header.dimension, .edges = header.edges, .distance = header.distance,
        .live_count = header.live_count, .max_id = header.max_id, .reverse_count = header.reverse_count,
        .entries = loaded->entries, .reverse = loaded->reverse
    };
    return true;
}

int
pgngt_snapshot_load(const PgNgtSnapshot *expected, int count_guard, MemoryContext context,
                    PgNgtSnapshot *loaded, char *error, size_t error_size)
{
    char base[MAXPGPATH];
    char directory[MAXPGPATH];
    SnapshotCurrent current;
    PgNgtEngineState state;
    int result = 0;

    memset(loaded, 0, sizeof(*loaded));
    snapshot_paths(expected, base, false);
    if (!private_directory(base, false))
        return 0;
    snapshot_lock(expected->index_oid, ShareLock, true);
    PG_TRY();
    {
        if (read_current(base, &current))
        {
            snprintf(directory, sizeof(directory), "%s/%s", base, current.directory);
            result = -1;
            if (private_directory(directory, false) && verify_files(directory) &&
                load_map(directory, expected, count_guard, context, loaded))
            {
                loaded->engine = pgngt_engine_open_snapshot(directory, error, error_size);
                if (loaded->engine != NULL)
                {
                    if (pgngt_engine_get_state(loaded->engine, &state, error, error_size) &&
                        state.live_objects == loaded->live_count && state.max_id == loaded->max_id &&
                        state.indexed_objects == loaded->live_count && state.dimension == loaded->dimension &&
                        state.edges == loaded->edges && state.distance == expected->distance)
                        result = 1;
                    else
                    {
                        pgngt_engine_destroy(loaded->engine);
                        loaded->engine = NULL;
                    }
                }
            }
        }
    }
    PG_CATCH();
    {
        snapshot_lock(expected->index_oid, ShareLock, false);
        PG_RE_THROW();
    }
    PG_END_TRY();
    snapshot_lock(expected->index_oid, ShareLock, false);
    if (result < 0 && error_size > 0 && error[0] == '\0')
        snprintf(error, error_size, "invalid or incompatible derived snapshot");
    return result;
}

static void
write_part(FILE *file, const void *data, size_t size)
{
    const char *bytes = data;

    while (size > 0)
    {
        size_t part = Min(size, (size_t) 32768);

        CHECK_FOR_INTERRUPTS();
        if (fwrite(bytes, 1, part, file) != part)
            ereport(ERROR, (errcode_for_file_access(), errmsg("could not write pg_ngt snapshot")));
        bytes += part;
        size -= part;
    }
}

static void
write_fixed(const char *path, const void *data, size_t size)
{
    FILE *file = AllocateFile(path, "wb");

    if (file == NULL)
        ereport(ERROR, (errcode_for_file_access(), errmsg("could not create pg_ngt snapshot file")));
    write_part(file, data, size);
    if (FreeFile(file) != 0)
        ereport(ERROR, (errcode_for_file_access(), errmsg("could not close pg_ngt snapshot file")));
}

char *
pgngt_snapshot_publish(const PgNgtSnapshot *snapshot)
{
    char base[MAXPGPATH];
    char directory[MAXPGPATH];
    char path[MAXPGPATH];
    char temporary[MAXPGPATH];
    SnapshotCurrent current = {0};
    SnapshotCurrent previous;
    SnapshotHeader header = {0};
    SnapshotManifest manifest = {0};
    unsigned char nonce[16];
    char error[1024] = {0};
    volatile bool locked = false;
    volatile bool published = false;
    volatile bool staging_created = false;

    /* Publishers share a separate staging-lifetime lock. DROP takes it
     * exclusively before the pointer lock; simultaneous publishers never
     * upgrade a shared pointer lock and therefore cannot deadlock. */
    if (!pg_strong_random(nonce, sizeof(nonce)))
        ereport(ERROR, (errmsg("could not generate snapshot publication name")));
    current.directory[0] = 'v';
    for (int i = 0; i < 16; i++)
        snprintf(current.directory + 1 + 2*i, 3, "%02x", nonce[i]);
    snapshot_paths(snapshot, base, false);
    snprintf(directory, sizeof(directory), "%s/%s", base, current.directory);
    snprintf(temporary, sizeof(temporary), "%s/CURRENT.%s", base, current.directory);
    snapshot_lock_key(snapshot->index_oid, SNAP_MAGIC + 1, ShareLock, true);
    PG_TRY();
    {
        FILE *map;
        DIR *dir;
        struct dirent *entry;

        snapshot_paths(snapshot, base, true);
        if (mkdir(directory, 0700) != 0)
            ereport(ERROR, (errcode_for_file_access(), errmsg("could not create snapshot staging directory")));
        staging_created = true;
        if (!pgngt_engine_save_snapshot(snapshot->engine, directory, error, sizeof(error)))
            ereport(ERROR, (errmsg("NGT snapshot save failed: %s", error)));
        header.magic = SNAP_MAGIC;
        header.version = SNAP_VERSION;
        header.byte_order = 0x01020304U;
        header.pg_major = PG_VERSION_NUM / 10000;
        header.system_identifier = GetSystemIdentifier();
        header.timeline = GetWALInsertionTimeLine();
        header.index_oid = snapshot->index_oid;
        header.locator = snapshot->locator;
        header.incarnation = snapshot->incarnation;
        header.generation = snapshot->generation;
        header.vacuum_generation = snapshot->vacuum_generation;
        header.deleted_count = snapshot->deleted_count;
        header.live_count = snapshot->live_count;
        header.max_id = snapshot->max_id;
        header.reverse_count = snapshot->reverse_count;
        header.tail = snapshot->tail;
        header.tail_offset = snapshot->tail_offset;
        header.delete_block = snapshot->delete_block;
        header.delete_offset = snapshot->delete_offset;
        header.dimension = snapshot->dimension;
        header.edges = snapshot->edges;
        header.distance = snapshot->distance;
        header.entry_size = sizeof(PgNgtEntry);
        header.reverse_size = sizeof(PgNgtReverse);
        snprintf(header.engine_abi, sizeof(header.engine_abi), "%s", pgngt_engine_snapshot_abi());
        snprintf(path, sizeof(path), "%s/pgngt.map", directory);
        map = AllocateFile(path, "wb");
        if (map == NULL)
            ereport(ERROR, (errcode_for_file_access(), errmsg("could not create snapshot ID map")));
        write_part(map, &header, sizeof(header));
        write_part(map, snapshot->entries, (snapshot->max_id + 1) * sizeof(PgNgtEntry));
        write_part(map, snapshot->reverse, snapshot->reverse_count * sizeof(PgNgtReverse));
        if (FreeFile(map) != 0)
            ereport(ERROR, (errcode_for_file_access(), errmsg("could not close snapshot ID map")));
        manifest.magic = SNAP_MAGIC;
        manifest.version = SNAP_VERSION;
        dir = AllocateDir(directory);
        if (dir == NULL)
            ereport(ERROR, (errcode_for_file_access(), errmsg("could not inspect snapshot files")));
        while ((entry = ReadDir(dir, directory)) != NULL)
        {
            SnapshotFile *item;

            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                continue;
            if (manifest.count == SNAP_FILES || !safe_file(entry->d_name, SNAP_NAME))
                ereport(ERROR, (errmsg("unexpected NGT snapshot file layout")));
            item = &manifest.files[manifest.count++];
            strlcpy(item->name, entry->d_name, sizeof(item->name));
            snprintf(path, sizeof(path), "%s/%s", directory, item->name);
            if (!file_crc(path, &item->size, &item->crc))
                ereport(ERROR, (errcode_for_file_access(), errmsg("could not checksum snapshot file")));
            fsync_fname(path, false);
        }
        FreeDir(dir);
        INIT_CRC32C(manifest.checksum);
        COMP_CRC32C(manifest.checksum, &manifest, offsetof(SnapshotManifest, checksum));
        FIN_CRC32C(manifest.checksum);
        snprintf(path, sizeof(path), "%s/CHECKSUMS", directory);
        write_fixed(path, &manifest, sizeof(manifest));
        fsync_fname(path, false);
        fsync_fname(directory, true);
        fsync_fname(base, true);
        /* A directory fsync makes its entries durable, not the directory's
         * own dirent in its parent: sync the ancestor chain too, or a crash
         * after publication could lose a freshly created tree. */
        {
            char root[MAXPGPATH];
            char database[MAXPGPATH];

            if (!snapshot_root(root, database))
                ereport(ERROR, (errmsg("pg_ngt snapshot path is too long")));
            fsync_fname(database, true);
            fsync_fname(root, true);
            fsync_fname(DataDir, true);
        }
        current.magic = SNAP_MAGIC;
        current.version = SNAP_VERSION;
        current.generation = snapshot->generation;
        INIT_CRC32C(current.checksum);
        COMP_CRC32C(current.checksum, &current, offsetof(SnapshotCurrent, checksum));
        FIN_CRC32C(current.checksum);
        write_fixed(temporary, &current, sizeof(current));
        /* Long serialization/checksumming does not block snapshot readers.
         * Only pointer publication and old-directory removal are exclusive. */
        snapshot_lock(snapshot->index_oid, ExclusiveLock, true);
        locked = true;
        if (read_current(base, &previous) && previous.generation > current.generation)
        {
            unlink(temporary);
            rmtree(directory, true);
        }
        else
        {
            bool had_previous = read_current(base, &previous);

            snprintf(path, sizeof(path), "%s/CURRENT", base);
            if (rename(temporary, path) != 0)
                ereport(ERROR, (errcode_for_file_access(), errmsg("could not publish NGT snapshot")));
            published = true;
            fsync_fname(path, false);
            fsync_fname(base, true);
            if (had_previous)
            {
                snprintf(path, sizeof(path), "%s/%s", base, previous.directory);
                rmtree(path, true);
            }
        }
        snapshot_lock(snapshot->index_oid, ExclusiveLock, false);
        locked = false;
        snapshot_lock_key(snapshot->index_oid, SNAP_MAGIC + 1, ShareLock, false);
    }
    PG_CATCH();
    {
        if (locked)
            snapshot_lock(snapshot->index_oid, ExclusiveLock, false);
        unlink(temporary);
        if (staging_created && !published)
            rmtree(directory, true); /* Only this operation's generated staging path. */
        snapshot_lock_key(snapshot->index_oid, SNAP_MAGIC + 1, ShareLock, false);
        PG_RE_THROW();
    }
    PG_END_TRY();
    return pstrdup(base);
}

int
pgngt_snapshot_drop(Oid index_oid)
{
    char root[MAXPGPATH];
    char database[MAXPGPATH];
    char prefix[32];
    char path[MAXPGPATH];
    DIR *dir;
    struct dirent *entry;
    int removed = 0;

    snprintf(prefix, sizeof(prefix), "%u-", index_oid);
    if (!snapshot_root(root, database))
        return 0;
    if (!private_directory(database, false))
        return 0;
    snapshot_lock_key(index_oid, SNAP_MAGIC + 1, ExclusiveLock, true);
    snapshot_lock(index_oid, ExclusiveLock, true);
    PG_TRY();
    {
        dir = AllocateDir(database);
        if (dir == NULL)
            ereport(ERROR, (errcode_for_file_access(), errmsg("could not inspect snapshot directory")));
        while ((entry = ReadDir(dir, database)) != NULL)
        {
            if (strncmp(entry->d_name, prefix, strlen(prefix)) != 0 || !safe_file(entry->d_name, 128))
                continue;
            if (snprintf(path, sizeof(path), "%s/%s", database, entry->d_name) >= sizeof(path))
                continue;
            if (private_directory(path, false) && rmtree(path, true))
                removed++;
        }
        FreeDir(dir);
    }
    PG_CATCH();
    {
        snapshot_lock(index_oid, ExclusiveLock, false);
        snapshot_lock_key(index_oid, SNAP_MAGIC + 1, ExclusiveLock, false);
        PG_RE_THROW();
    }
    PG_END_TRY();
    snapshot_lock(index_oid, ExclusiveLock, false);
    snapshot_lock_key(index_oid, SNAP_MAGIC + 1, ExclusiveLock, false);
    return removed;
}

/* Accept only canonical names generated by this adapter. In particular, never
 * treat an arbitrary numeric prefix or an unfamiliar file as disposable. */
static bool
gc_key(const char *name, Oid *index_oid)
{
    unsigned int oid, tablespace, number, timeline;
    int dimension, edges, consumed = 0;
    char incarnation[33];
    char canonical[160];

    if (sscanf(name, "%u-%u-%u-%32[0-9a-f]-%d-%d-%u%n", &oid, &tablespace,
               &number, incarnation, &dimension, &edges, &timeline, &consumed) != 7 ||
        name[consumed] != '\0' || strlen(incarnation) != 32 || oid == 0 ||
        number == 0 || timeline == 0 || dimension < 1 || dimension > 2000 || edges < 2 || edges > 200)
        return false;
    snprintf(canonical, sizeof(canonical), "%u-%u-%u-%s-%d-%d-%u", oid, tablespace,
             number, incarnation, dimension, edges, timeline);
    if (strcmp(name, canonical) != 0)
        return false;
    *index_oid = oid;
    return true;
}

static bool
gc_oid(const char *name, Oid *oid)
{
    unsigned int value;
    int consumed = 0;
    char canonical[32];

    if (sscanf(name, "%u%n", &value, &consumed) != 1 || name[consumed] != '\0' || value == 0)
        return false;
    snprintf(canonical, sizeof(canonical), "%u", value);
    if (strcmp(name, canonical) != 0)
        return false;
    *oid = value;
    return true;
}

static bool
gc_regular(const char *path)
{
    struct stat st;

    return lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid();
}

static bool
gc_unlink(const char *path, PgNgtSnapshotGCStats *stats)
{
    if (!gc_regular(path))
    {
        stats->skipped++;
        return false;
    }
    if (unlink(path) != 0)
    {
        stats->errors++;
        ereport(LOG, (errcode_for_file_access(), errmsg("could not remove pg_ngt cache file \"%s\": %m", path)));
        return false;
    }
    return true;
}

static bool
gc_version(const char *directory, PgNgtSnapshotGCStats *stats)
{
    const char *known[] = {"obj", "grp", "prf", "tre", "robj", "pgngt.map", "CHECKSUMS"};
    DIR *dir;
    struct dirent *entry;
    List *files = NIL;
    ListCell *cell;
    char path[MAXPGPATH];
    bool valid = true;

    if (!private_directory(directory, false))
    {
        stats->skipped++;
        return false;
    }
    dir = AllocateDir(directory);
    if (dir == NULL)
    {
        stats->errors++;
        return false;
    }
    while ((entry = ReadDirExtended(dir, directory, LOG)) != NULL)
    {
        bool recognized = false;

        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        CHECK_FOR_INTERRUPTS();
        for (size_t i = 0; i < lengthof(known); i++)
            recognized |= strcmp(entry->d_name, known[i]) == 0;
        snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        if (!recognized || !gc_regular(path))
            valid = false;
        else
            files = lappend(files, pstrdup(path));
    }
    FreeDir(dir);
    /* Preflight the entire version: preserve unknown/nested/symlink contents. */
    if (!valid)
        stats->skipped++;
    else
    {
        foreach(cell, files)
            valid &= gc_unlink(lfirst(cell), stats);
        if (valid)
        {
            if (rmdir(directory) == 0)
                stats->versions_removed++;
            else
            {
                stats->errors++;
                ereport(LOG, (errcode_for_file_access(), errmsg("could not remove pg_ngt cache directory \"%s\": %m", directory)));
                valid = false;
            }
        }
    }
    list_free_deep(files);
    return valid;
}

static void
gc_prune_key(const char *base, bool keep_current, PgNgtSnapshotGCStats *stats)
{
    DIR *dir;
    struct dirent *entry;
    SnapshotCurrent current;
    bool keep = keep_current && read_current(base, &current);
    char path[MAXPGPATH];

    if (!private_directory(base, false))
    {
        stats->skipped++;
        return;
    }
    dir = AllocateDir(base);
    if (dir == NULL)
    {
        stats->errors++;
        return;
    }
    while ((entry = ReadDirExtended(dir, base, LOG)) != NULL)
    {
        CHECK_FOR_INTERRUPTS();
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        snprintf(path, sizeof(path), "%s/%s", base, entry->d_name);
        if (safe_snapshot(entry->d_name))
        {
            if (!keep || strcmp(entry->d_name, current.directory) != 0)
                gc_version(path, stats);
        }
        else if (strncmp(entry->d_name, "CURRENT.", 8) == 0 && safe_snapshot(entry->d_name + 8))
        {
            if (gc_unlink(path, stats))
                stats->temporary_files_removed++;
        }
        else if (strcmp(entry->d_name, "CURRENT") == 0)
        {
            if (!keep && gc_unlink(path, stats))
                stats->temporary_files_removed++;
        }
        else
            stats->skipped++;
    }
    FreeDir(dir);
    if (rmdir(base) == 0)
        stats->keys_removed++;
    else if (errno != ENOTEMPTY && errno != EEXIST)
    {
        stats->errors++;
        ereport(LOG, (errcode_for_file_access(), errmsg("could not remove pg_ngt cache directory \"%s\": %m", base)));
    }
}

static void
gc_index(const char *base, Oid oid, PgNgtSnapshotIdentity identity, PgNgtSnapshotGCStats *stats)
{
    Relation relation;
    PgNgtSnapshot expected;
    char current_base[MAXPGPATH];
    int status = 0;
    bool keep = false;

    /* The relation lock protects the catalog/key decision, not just file
     * lifetime. An uncommitted CREATE/DROP/REINDEX must not look like garbage.
     * Never wait: sweeping several indexes from DDL could invert lock order. */
    if (!ConditionalLockRelationOid(oid, AccessShareLock))
    {
        stats->skipped++;
        return;
    }
    relation = try_relation_open(oid, NoLock);
    if (relation != NULL)
    {
        status = identity(relation, &expected);
        relation_close(relation, NoLock);
    }
    if (status < 0)
    {
        UnlockRelationOid(oid, AccessShareLock);
        stats->skipped++;
        return;
    }
    if (status == 1)
    {
        snapshot_paths(&expected, current_base, false);
        keep = strcmp(base, current_base) == 0;
    }
    if (!snapshot_try_lock(oid, SNAP_MAGIC + 1))
    {
        UnlockRelationOid(oid, AccessShareLock);
        stats->skipped++;
        return;
    }
    if (!snapshot_try_lock(oid, SNAP_MAGIC))
    {
        snapshot_lock_key(oid, SNAP_MAGIC + 1, ExclusiveLock, false);
        UnlockRelationOid(oid, AccessShareLock);
        stats->skipped++;
        return;
    }
    PG_TRY();
    {
        gc_prune_key(base, keep, stats);
    }
    PG_CATCH();
    {
        snapshot_lock(oid, ExclusiveLock, false);
        snapshot_lock_key(oid, SNAP_MAGIC + 1, ExclusiveLock, false);
        UnlockRelationOid(oid, AccessShareLock);
        PG_RE_THROW();
    }
    PG_END_TRY();
    snapshot_lock(oid, ExclusiveLock, false);
    snapshot_lock_key(oid, SNAP_MAGIC + 1, ExclusiveLock, false);
    UnlockRelationOid(oid, AccessShareLock);
}

static void
gc_database(const char *database, bool dropped, PgNgtSnapshotIdentity identity,
            PgNgtSnapshotGCStats *stats)
{
    DIR *dir;
    struct dirent *entry;
    char path[MAXPGPATH];

    if (!private_directory(database, false))
    {
        stats->skipped++;
        return;
    }
    dir = AllocateDir(database);
    if (dir == NULL)
    {
        stats->errors++;
        return;
    }
    while ((entry = ReadDirExtended(dir, database, LOG)) != NULL)
    {
        Oid oid;

        CHECK_FOR_INTERRUPTS();
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        if (!gc_key(entry->d_name, &oid))
        {
            stats->skipped++;
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", database, entry->d_name);
        if (dropped)
            gc_prune_key(path, false, stats);
        else
            gc_index(path, oid, identity, stats);
    }
    FreeDir(dir);
    /* Never remove a live DB's parent: a concurrent publisher may be about to
     * mkdir its key. A missing DB has no possible publisher while DB-locked. */
    if (dropped)
    {
        if (rmdir(database) == 0)
            stats->databases_removed++;
        else if (errno != ENOTEMPTY && errno != EEXIST)
        {
            stats->errors++;
            ereport(LOG, (errcode_for_file_access(), errmsg("could not remove pg_ngt cache directory \"%s\": %m", database)));
        }
    }
}

void
pgngt_snapshot_gc(PgNgtSnapshotIdentity identity, PgNgtSnapshotGCStats *stats)
{
    char root[MAXPGPATH];
    char path[MAXPGPATH];
    DIR *dir;
    struct dirent *entry;

    memset(stats, 0, sizeof(*stats));
    if (RecoveryInProgress())
        return;
    if (snprintf(root, sizeof(root), "%s/pg_ngt_snapshots", DataDir) >= sizeof(root))
        return;
    if (!private_directory(root, false))
        return;
    dir = AllocateDir(root);
    if (dir == NULL)
    {
        stats->errors++;
        return;
    }
    while ((entry = ReadDirExtended(dir, root, LOG)) != NULL)
    {
        Oid database;

        CHECK_FOR_INTERRUPTS();
        if (!gc_oid(entry->d_name, &database))
            continue;
        if (snprintf(path, sizeof(path), "%s/%s", root, entry->d_name) >= sizeof(path))
            continue;
        if (database == MyDatabaseId)
            gc_database(path, false, identity, stats);
        else if (SearchSysCacheExists1(DATABASEOID, ObjectIdGetDatum(database)))
            continue;
        /* Exclusive on the shared database object: serialize collectors in
         * different databases and prevent a recreated/reused DB OID from
         * admitting new publishers during removal. Never wait for this lock. */
        else if (ConditionalLockSharedObject(DatabaseRelationId, database, 0, AccessExclusiveLock))
        {
            PG_TRY();
            {
                AcceptInvalidationMessages();
                if (!SearchSysCacheExists1(DATABASEOID, ObjectIdGetDatum(database)))
                    gc_database(path, true, identity, stats);
            }
            PG_CATCH();
            {
                UnlockSharedObject(DatabaseRelationId, database, 0, AccessExclusiveLock);
                PG_RE_THROW();
            }
            PG_END_TRY();
            UnlockSharedObject(DatabaseRelationId, database, 0, AccessExclusiveLock);
        }
        else
            stats->skipped++;
    }
    FreeDir(dir);
}
