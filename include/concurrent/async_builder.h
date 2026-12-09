// async_builder.h
//
// Asynchronous rebuild and scene version publication.
// 
// First, a writer thread passes in an immutable snapshot of the live scene.
// Then, the builder thread constructs the triangle-level BVH over the snapshot,
// finally returning the finished version by publishing through a SceneStore.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "concurrent/mesh_version.h"
#include "concurrent/scene_store.h"
#include "surfaces/mesh.h"

class AsyncBuilder {
public:
    // Start the builder thread. The SceneStore should be owned elsewhere.
    explicit AsyncBuilder(SceneStore& store);

    // Idempotent shutdown.
    ~AsyncBuilder();

    // Shouldn't copy or move since we own the builder thread.
    AsyncBuilder(const AsyncBuilder&) = delete;
    AsyncBuilder& operator=(const AsyncBuilder&) = delete;
    AsyncBuilder(AsyncBuilder&&) = delete;
    AsyncBuilder& operator=(AsyncBuilder&&) = delete;

    // Queue a new version from a snapshot of geometry.
    // The geometry is copied into the request, and a generation id (handle) is returned.
    // If an older request hasn't started yet, it's replaced fully by this one.
    std::uint64_t request(std::vector<Vec3> vertices,
                          std::vector<TriangularFace> faces,
                          Material* material);

    // Blocks until every request submitted before this call has been
    // processed (published or discarded) and no build is running.
    // Used in tests.
    void wait_idle();

    // Blocks until the builder is running the given generation, has already finished it,
    // or has shut down. Used in tests for scenarios where we discard an active build.
    void wait_building(std::uint64_t generation);

    // Stop accepting requests. Discard pending requests. Discard results
    // for any ongoing request (without publishing). Idempotent but shouldn't
    // be called from the building thread.
    void shutdown();

    // Counters for tests
    std::uint64_t published_count() const;
    std::uint64_t discarded_count() const;
    std::uint64_t latest_generation() const;

private:
    struct Request {
        std::uint64_t generation = 0;
        std::vector<Vec3> vertices;
        std::vector<TriangularFace> faces;
        Material* material = nullptr;
    };

    void builder_loop();

    SceneStore& store_;
    std::thread worker_;

    mutable std::mutex mtx_;
    std::condition_variable cv_;

    Request pending_;                 // latest pending request
    bool has_pending_ = false;
    bool busy_ = false;               // a build is running
    std::uint64_t building_gen_ = 0;  // generation being constructed (0 for none)
    std::uint64_t done_gen_ = 0;      // generation of the most recent finished build
    std::uint64_t latest_generation_ = 0;
    bool stop_ = false;

    std::uint64_t published_ = 0;
    std::uint64_t discarded_ = 0;
};