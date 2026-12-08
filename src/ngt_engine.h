#ifndef PGNGT_ENGINE_H
#define PGNGT_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* No PostgreSQL calls inside these functions: C++ unwinds before returning. */
typedef struct PgNgtEngineResult {
    uint32_t id;
    double distance;
} PgNgtEngineResult;

/* Distance codes are part of the engine ABI; snapshot adoption rejects
 * unknown values, so a rebuilt adapter cannot adopt an unreadable metric. */
#define PGNGT_ENGINE_L2 1
#define PGNGT_ENGINE_COSINE 2
#define PGNGT_ENGINE_L1 3

typedef struct PgNgtEngineState {
    size_t live_objects;
    size_t max_id;
    size_t indexed_objects;
    int dimension;
    int edges;
    int distance; /* A PGNGT_ENGINE_* code for float objects, otherwise 0. */
} PgNgtEngineState;

void *pgngt_engine_create(int dimension, int distance, int edges, char *error, size_t error_size);
void *pgngt_engine_open_snapshot(const char *path, char *error, size_t error_size);
int pgngt_engine_save_snapshot(void *engine, const char *path, char *error, size_t error_size);
const char *pgngt_engine_snapshot_abi(void);
uint32_t pgngt_engine_append(void *engine, const float *vector, int dimension,
                             char *error, size_t error_size);
uint32_t pgngt_engine_insert(void *engine, const float *vector, int dimension,
                            char *error, size_t error_size);
int pgngt_engine_remove(void *engine, uint32_t id, char *error, size_t error_size);
int pgngt_engine_check_indexed(void *engine, const uint32_t *ids, size_t count,
                             char *error, size_t error_size);
/* Diagnostic: indexed_objects requires a repository traversal. */
int pgngt_engine_get_state(void *engine, PgNgtEngineState *state,
                          char *error, size_t error_size);
int pgngt_engine_build(void *engine, char *error, size_t error_size);
int pgngt_engine_build_until(void *engine, size_t objects, char *error, size_t error_size);
int pgngt_engine_search(void *engine, const float *query, int dimension,
                       size_t capacity, float epsilon, PgNgtEngineResult *results,
                       size_t *count, char *error, size_t error_size);
/* Copy only a requested candidate; never retain a second full vector dataset. */
int pgngt_engine_copy_vector(void *engine, uint32_t id, int dimension,
                            float *destination, char *error, size_t error_size);
void pgngt_engine_destroy(void *engine);

#ifdef __cplusplus
}
#endif

#endif
