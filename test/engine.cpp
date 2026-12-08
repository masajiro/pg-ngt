#include "ngt_engine.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <cstdlib>
#include <string>

static void roundtrip(void *&engine) {
    char error[1024] = {};
    const char *temp = std::getenv("TMPDIR");
    std::string prefix = std::string(temp && *temp ? temp : "/tmp") + "/ngt-roundtrip-XXXXXX";
    char path[256];
    assert(prefix.size() < sizeof(path));
    std::strcpy(path, prefix.c_str());
    assert(mkdtemp(path) != nullptr);
    PgNgtEngineState before = {}, after = {};
    assert(pgngt_engine_get_state(engine, &before, error, sizeof(error)));
    for (const char *name : {"obj", "grp", "tre", "prf"}) {
        const auto output = std::filesystem::path(path) / name;
        std::filesystem::create_symlink("/dev/full", output);
        assert(!pgngt_engine_save_snapshot(engine, path, error, sizeof(error)));
        std::filesystem::remove(output);
    }
    assert(pgngt_engine_save_snapshot(engine, path, error, sizeof(error)));
    void *loaded = pgngt_engine_open_snapshot(path, error, sizeof(error));
    if (!loaded) std::fprintf(stderr, "%s\n", error);
    assert(loaded != nullptr);
    assert(pgngt_engine_get_state(loaded, &after, error, sizeof(error)));
    assert(before.live_objects == after.live_objects && before.max_id == after.max_id);
    assert(before.indexed_objects == after.indexed_objects && after.dimension == before.dimension);
    assert(after.edges == before.edges && after.distance == before.distance);
    assert(after.distance != 0);
    pgngt_engine_destroy(engine);
    engine = loaded;
    std::filesystem::remove_all(path); // Only this test's mkdtemp directory.
}

static void metric(int distance) {
    char error[1024] = {};
    void *engine = pgngt_engine_create(3, distance, 10, error, sizeof(error));
    assert(engine != nullptr);
    /* Query (1,0,0): every metric orders the same three vectors, with exact
     * float-representable values and no ties. */
    const float values[][3] = {{2, 0, 0}, {0, 3, 0}, {-4, 0, 0}};
    double expected[3][3] = {
        {1, 4, 5},                     /* L1 */
        {1, std::sqrt(10.0), 5},       /* L2, returned as Euclidean distance */
        {0, 1, 2},                     /* cosine distance */
    };
    const int row = distance == PGNGT_ENGINE_L1 ? 0 : distance == PGNGT_ENGINE_L2 ? 1 : 2;
    for (unsigned int i = 0; i < 3; ++i) {
        assert(pgngt_engine_append(engine, values[i], 3, error, sizeof(error)) == i + 1);
    }
    assert(pgngt_engine_build(engine, error, sizeof(error)));
    const float query[] = {1, 0, 0};
    PgNgtEngineResult results[3] = {};
    size_t count = 0;
    assert(pgngt_engine_search(engine, query, 3, 3, 0.1f, results, &count, error, sizeof(error)));
    assert(count == 3);
    for (size_t i = 0; i < 3; ++i) {
        assert(results[i].id == i + 1);
        assert(std::fabs(results[i].distance - expected[row][i]) < 1e-6);
    }
    float copied[3] = {};
    assert(pgngt_engine_copy_vector(engine, 2, 3, copied, error, sizeof(error)));
    assert(copied[0] == 0 && copied[1] == 3 && copied[2] == 0);
    PgNgtEngineState state = {};
    assert(pgngt_engine_get_state(engine, &state, error, sizeof(error)));
    assert(state.distance == distance);
    pgngt_engine_destroy(engine);
    /* Snapshot round trips must keep the metric of the saved index. */
    engine = pgngt_engine_create(3, distance, 10, error, sizeof(error));
    assert(engine != nullptr);
    for (unsigned int i = 0; i < 3; ++i) {
        assert(pgngt_engine_append(engine, values[i], 3, error, sizeof(error)) == i + 1);
    }
    assert(pgngt_engine_build(engine, error, sizeof(error)));
    roundtrip(engine);
    assert(pgngt_engine_get_state(engine, &state, error, sizeof(error)));
    assert(state.distance == distance);
    pgngt_engine_destroy(engine);
}

int main() {
    char error[1024] = {};
    void *engine = pgngt_engine_create(3, PGNGT_ENGINE_L2, 10, error, sizeof(error));
    assert(engine != nullptr);
    const float values[][3] = {{0, 0, 0}, {1, 0, 0}, {3, 0, 0}};
    for (unsigned int i = 0; i < 3; ++i) {
        assert(pgngt_engine_append(engine, values[i], 3, error, sizeof(error)) == i + 1);
    }
    assert(pgngt_engine_build(engine, error, sizeof(error)));
    const float query[] = {0.25f, 0, 0};
    PgNgtEngineResult results[3] = {};
    size_t count = 0;
    assert(pgngt_engine_search(engine, query, 3, 3, 0.1f, results, &count, error, sizeof(error)));
    assert(count == 3 && results[0].id == 1 && results[1].id == 2 && results[2].id == 3);
    assert(results[0].distance == 0.25 && results[1].distance == 0.75 && results[2].distance == 2.75);
    float copied[3] = {};
    assert(pgngt_engine_copy_vector(engine, 2, 3, copied, error, sizeof(error)));
    assert(copied[0] == 1 && copied[1] == 0 && copied[2] == 0);
    assert(!pgngt_engine_copy_vector(engine, 0, 3, copied, error, sizeof(error)));
    assert(!pgngt_engine_copy_vector(engine, 2, 4, copied, error, sizeof(error)));
    PgNgtEngineState state = {};
    assert(pgngt_engine_remove(engine, 2, error, sizeof(error)));
    const float replacement[] = {100, 0, 0};
    const uint32_t reused = pgngt_engine_insert(engine, replacement, 3, error, sizeof(error));
    assert(reused == 2);
    assert(pgngt_engine_get_state(engine, &state, error, sizeof(error)));
    assert(state.live_objects == 3 && state.max_id == 3 && state.indexed_objects == 2);
    assert(!pgngt_engine_check_indexed(engine, &reused, 1, error, sizeof(error)));
    assert(pgngt_engine_build_until(engine, reused, error, sizeof(error)));
    assert(pgngt_engine_check_indexed(engine, &reused, 1, error, sizeof(error)));
    assert(pgngt_engine_search(engine, replacement, 3, 3, 0.1f, results, &count, error, sizeof(error)));
    assert(count == 3 && results[0].id == reused && results[0].distance == 0);
    roundtrip(engine);
    assert(pgngt_engine_search(engine, replacement, 3, 3, 0.1f, results, &count, error, sizeof(error)));
    assert(count == 3 && results[0].id == reused && results[0].distance == 0);
    assert(pgngt_engine_remove(engine, 1, error, sizeof(error)));
    roundtrip(engine); // Sparse IDs survive serialization.
    assert(pgngt_engine_insert(engine, values[0], 3, error, sizeof(error)) == 1);
    assert(pgngt_engine_build_until(engine, 1, error, sizeof(error)));
    for (uint32_t id = 1; id <= 3; ++id) {
        assert(pgngt_engine_remove(engine, id, error, sizeof(error)));
    }
    assert(pgngt_engine_get_state(engine, &state, error, sizeof(error)));
    assert(state.live_objects == 0 && state.max_id == 3 && state.indexed_objects == 0);
    roundtrip(engine); // Empty high-water graph, including its free-ID list.
    for (unsigned int cycle = 0; cycle < 20; ++cycle) {
        const float value[] = {static_cast<float>(cycle), 0, 0};
        const uint32_t id = pgngt_engine_insert(engine, value, 3, error, sizeof(error));
        assert(id == 1);
        assert(pgngt_engine_build_until(engine, id, error, sizeof(error)));
        assert(pgngt_engine_search(engine, value, 3, 1, 0.1f, results, &count, error, sizeof(error)));
        assert(count == 1 && results[0].id == id && results[0].distance == 0);
        assert(pgngt_engine_remove(engine, id, error, sizeof(error)));
    }
    pgngt_engine_destroy(engine);
    engine = pgngt_engine_create(3, PGNGT_ENGINE_L2, 10, error, sizeof(error));
    assert(engine != nullptr);
    for (unsigned int i = 0; i < 600; ++i) {
        const float vector[] = {static_cast<float>(i), 0, 0};
        assert(pgngt_engine_append(engine, vector, 3, error, sizeof(error)) == i + 1);
    }
    assert(pgngt_engine_build_until(engine, 256, error, sizeof(error)));
    assert(pgngt_engine_build_until(engine, 512, error, sizeof(error)));
    assert(pgngt_engine_build_until(engine, 600, error, sizeof(error)));
    const float last_query[] = {599, 0, 0};
    count = 0;
    assert(pgngt_engine_search(engine, last_query, 3, 3, 0.1f, results, &count, error, sizeof(error)));
    assert(count > 0 && results[0].id == 600 && results[0].distance == 0);
    pgngt_engine_destroy(engine);
    pgngt_engine_destroy(nullptr);
    for (int distance : {PGNGT_ENGINE_L2, PGNGT_ENGINE_COSINE, PGNGT_ENGINE_L1}) {
        metric(distance);
    }
    char rejected[1024] = {};
    assert(pgngt_engine_create(3, 0, 10, rejected, sizeof(rejected)) == nullptr);
    assert(pgngt_engine_create(3, 4, 10, rejected, sizeof(rejected)) == nullptr);
    std::puts("Native NGT engine test passed.");
}
