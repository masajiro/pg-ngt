#include "ngt_engine.h"

#include <cstdio>
#include <cfloat>
#include <cstring>
#include <exception>
#include <fstream>
#include <memory>
#include <vector>

#include <NGT/Index.h>

namespace {
void report(char *error, size_t size, const char *message) noexcept {
    if (size != 0) {
        std::snprintf(error, size, "%s", message);
    }
}

/* Map the stable engine ABI codes to NGT's own property values. Only float
 * metrics with a well-defined pgvector SQL counterpart are accepted here;
 * NGT's Float InnerProduct/DotProduct modes fall back to L2 graph semantics
 * internally and must not be exposed as if they ranked by inner product. */
bool distance_property(int code, NGT::Property &property) {
    switch (code) {
    case PGNGT_ENGINE_L2:
        property.distanceType = NGT::ObjectSpace::DistanceType::DistanceTypeL2;
        return true;
    case PGNGT_ENGINE_COSINE:
        property.distanceType = NGT::ObjectSpace::DistanceType::DistanceTypeCosine;
        return true;
    case PGNGT_ENGINE_L1:
        property.distanceType = NGT::ObjectSpace::DistanceType::DistanceTypeL1;
        return true;
    default:
        return false;
    }
}

int distance_code(const NGT::Property &property) {
    if (property.objectType != NGT::ObjectSpace::ObjectType::Float) {
        return 0;
    }
    switch (property.distanceType) {
    case NGT::ObjectSpace::DistanceType::DistanceTypeL2:
        return PGNGT_ENGINE_L2;
    case NGT::ObjectSpace::DistanceType::DistanceTypeCosine:
        return PGNGT_ENGINE_COSINE;
    case NGT::ObjectSpace::DistanceType::DistanceTypeL1:
        return PGNGT_ENGINE_L1;
    default:
        return 0;
    }
}

/* NGT queries are native objects; release them even if search throws. */
struct QueryDeleter {
    NGT::Index *index;
    void operator()(NGT::Object *object) const {
        index->deleteObject(object);
    }
};

/* Reuse upstream serializers, but own their streams so short writes/close
 * failures throw. Upstream saveIndex opens streams with failbit exceptions
 * disabled; checksumming an already-truncated output would not detect that
 * the save itself was incomplete. No serialized payload/layout is reimplemented. */
template <typename Serialize>
void save_checked(const std::string &path, Serialize serialize) {
    std::ofstream stream;
    stream.exceptions(std::ios::failbit | std::ios::badbit);
    stream.open(path, std::ios::binary | std::ios::trunc);
    serialize(stream);
    stream.flush();
    stream.close();
}
}

extern "C" void *pgngt_engine_create(int dimension, int distance, int edges,
                                    char *error, size_t error_size) {
    try {
        NGT::Property property;
        property.dimension = dimension;
        property.objectType = NGT::ObjectSpace::ObjectType::Float;
        if (!distance_property(distance, property)) {
            report(error, error_size, "Unsupported NGT distance code");
            return nullptr;
        }
        property.edgeSizeForCreation = edges;
        auto index = std::make_unique<NGT::Index>(property);
        index->disableLog();
        return index.release();
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception creating NGT index");
    }
    return nullptr;
}

extern "C" uint32_t pgngt_engine_append(void *engine, const float *vector,
                                       int dimension, char *error, size_t error_size) {
    try {
        if (engine == nullptr || vector == nullptr || dimension <= 0) {
            report(error, error_size, "Invalid NGT object append arguments");
            return 0;
        }
        std::vector<float> values(vector, vector + dimension);
        return static_cast<NGT::Index *>(engine)->append(values);
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception appending NGT object");
    }
    return 0;
}

extern "C" const char *pgngt_engine_snapshot_abi(void) {
    /* Recompiling the adapter/archive invalidates derived snapshots. On-disk
     * cache compatibility is deliberately narrower than SQL compatibility. */
    return "NGT adapter " __DATE__ " " __TIME__;
}

extern "C" void *pgngt_engine_open_snapshot(const char *path, char *error, size_t error_size) {
    try {
        auto index = std::make_unique<NGT::Index>(std::string(path), false);
        index->disableLog();
        return index.release();
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception loading NGT snapshot");
    }
    return nullptr;
}

extern "C" int pgngt_engine_save_snapshot(void *engine, const char *path,
                                        char *error, size_t error_size) {
    try {
        auto index = static_cast<NGT::Index *>(engine);
        auto &graph = dynamic_cast<NGT::GraphAndTreeIndex &>(index->getIndex());
        auto &space = graph.getObjectSpace();
        const std::string directory(path);
        save_checked(directory + "/obj", [&](std::ofstream &stream) {
            space.getRepository().NGT::ObjectRepository::Parent::serialize(stream, &space);
        });
#ifdef NGT_REFINEMENT
        if (graph.refinementObjectSpace != nullptr) {
            auto &refinement = *graph.refinementObjectSpace;
            save_checked(directory + "/robj", [&](std::ofstream &stream) {
                refinement.getRepository().NGT::ObjectRepository::Parent::serialize(stream, &refinement);
            });
        }
#endif
        save_checked(directory + "/grp", [&](std::ofstream &stream) {
            graph.repository.serialize(stream);
        });
        save_checked(directory + "/tre", [&](std::ofstream &stream) {
            graph.NGT::DVPTree::serialize(stream);
        });
        NGT::PropertySet properties;
        graph.getGraphIndexProperty().exportProperty(properties);
        graph.getGraphProperty().exportProperty(properties);
        save_checked(directory + "/prf", [&](std::ofstream &stream) {
            properties.save(stream);
        });
        return 1;
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception saving NGT snapshot");
    }
    return 0;
}

extern "C" int pgngt_engine_build(void *engine, char *error, size_t error_size) {
    return pgngt_engine_build_until(engine, 0, error, error_size);
}

extern "C" uint32_t pgngt_engine_insert(void *engine, const float *vector,
                                       int dimension, char *error, size_t error_size) {
    try {
        if (engine == nullptr || vector == nullptr || dimension <= 0) {
            report(error, error_size, "Invalid NGT object insert arguments");
            return 0;
        }
        auto index = static_cast<NGT::Index *>(engine);
        const size_t size = index->getObjectRepositorySize();
        if (size >= UINT32_MAX && index->getNumberOfObjects() >= size - 1) {
            report(error, error_size, "NGT object ID range exhausted");
            return 0;
        }
        std::vector<float> values(vector, vector + dimension);
        const size_t id = index->insert(values);
        if (id == 0 || id >= UINT32_MAX) {
            report(error, error_size, "NGT returned an unsupported object ID");
            return 0;
        }
        return static_cast<uint32_t>(id);
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception inserting NGT object");
    }
    return 0;
}

extern "C" int pgngt_engine_remove(void *engine, uint32_t id,
                                  char *error, size_t error_size) {
    try {
        static_cast<NGT::Index *>(engine)->remove(id);
        return 1;
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception removing NGT object");
    }
    return 0;
}

extern "C" int pgngt_engine_check_indexed(void *engine, const uint32_t *ids,
                                         size_t count, char *error, size_t error_size) {
    try {
        auto index = static_cast<NGT::Index *>(engine);
        auto &graph = dynamic_cast<NGT::GraphIndex &>(index->getIndex());
        for (size_t i = 0; i < count; ++i) {
            /* Repository::get throws NGTException for empty (pending) slots
             * rather than returning null; the range checks funnel that into
             * the handlers below. */
            if (ids[i] == 0 || ids[i] >= index->getObjectRepositorySize() ||
                graph.getNode(ids[i]) == nullptr) {
                report(error, error_size, "An NGT object has no constructed graph node");
                return 0;
            }
        }
        return 1;
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception validating NGT graph nodes");
    }
    return 0;
}

extern "C" int pgngt_engine_get_state(void *engine, PgNgtEngineState *state,
                                     char *error, size_t error_size) {
    try {
        auto index = static_cast<NGT::Index *>(engine);
        const size_t size = index->getObjectRepositorySize();
        state->live_objects = index->getNumberOfObjects();
        state->max_id = size == 0 ? 0 : size - 1;
        state->indexed_objects = index->getNumberOfIndexedObjects();
        NGT::Property property;
        index->getProperty(property);
        state->dimension = property.dimension;
        state->edges = property.edgeSizeForCreation;
        state->distance = distance_code(property);
        return 1;
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception inspecting NGT state");
    }
    return 0;
}

extern "C" int pgngt_engine_build_until(void *engine, size_t objects,
                                      char *error, size_t error_size) {
    try {
        /* Repository size includes the reserved zero ID. A bounded prefix
         * lets PostgreSQL check interrupts between native construction batches. */
        static_cast<NGT::Index *>(engine)->createIndex(1, objects == 0 ? 0 : objects + 1);
        return 1;
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception building NGT graph");
    }
    return 0;
}

extern "C" int pgngt_engine_search(void *engine, const float *query, int dimension,
                                   size_t capacity, float epsilon, PgNgtEngineResult *output,
                                   size_t *count, char *error, size_t error_size) {
    try {
        if (engine == nullptr || query == nullptr || output == nullptr ||
            count == nullptr || dimension <= 0) {
            report(error, error_size, "Invalid NGT search arguments");
            return 0;
        }
        auto index = static_cast<NGT::Index *>(engine);
        std::vector<float> values(query, query + dimension);
        std::unique_ptr<NGT::Object, QueryDeleter> object(
            index->allocateObject(values), QueryDeleter{index});
        NGT::ObjectDistances results;
        NGT::SearchContainer search(*object);
        search.setResults(&results);
        search.setSize(capacity);
        search.setRadius(FLT_MAX);
        search.setEpsilon(epsilon);
        index->search(search);
        if (results.size() > capacity) {
            report(error, error_size, "NGT returned more candidates than requested");
            return 0;
        }
        *count = results.size();
        for (size_t i = 0; i < results.size(); ++i) {
            output[i].id = results[i].id;
            output[i].distance = results[i].distance;
        }
        return 1;
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception searching NGT graph");
    }
    return 0;
}

extern "C" int pgngt_engine_copy_vector(void *engine, uint32_t id, int dimension,
                                       float *destination, char *error, size_t error_size) {
    try {
        if (engine == nullptr || destination == nullptr || dimension <= 0) {
            report(error, error_size, "Invalid NGT candidate vector copy arguments");
            return 0;
        }
        auto index = static_cast<NGT::Index *>(engine);
        auto &space = index->getObjectSpace();
        if (index->getDimension() != static_cast<size_t>(dimension) ||
            space.getObjectType() != typeid(float)) {
            report(error, error_size, "SQL distance mode requires an original float vector from this NGT engine");
            return 0;
        }
        const void *source = space.getObject(id);
        std::memcpy(destination, source, static_cast<size_t>(dimension) * sizeof(float));
        return 1;
    } catch (const std::exception &e) {
        report(error, error_size, e.what());
    } catch (...) {
        report(error, error_size, "Unknown C++ exception reading an NGT candidate vector");
    }
    return 0;
}

extern "C" void pgngt_engine_destroy(void *engine) {
    /* Runs from PostgreSQL memory-context cleanup on arbitrary error-unwind
     * paths; no exception may cross the C boundary and no error channel
     * remains, so destruction failures are swallowed. */
    try {
        delete static_cast<NGT::Index *>(engine);
    } catch (...) {
    }
}
