// scene_store.h
//
// Copies a scene (including MeshVersions) and is in charge of publication
// and reclamation for it. A new scene version is published when the current
// shared pointer is replaced.
//
// Readers call acquire() at the start of a frame and then hold the handle
// for the full frame. The last thread to drop a reference handles the deletion
// & memory reclamation 
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

#include "concurrent/mesh_version.h"

class SceneStore {
public:
    SceneStore() = default;

    // The atomic reference shouldn't be copied.
    SceneStore(const SceneStore&) = delete;
    SceneStore& operator=(const SceneStore&) = delete;

    // The current version. Null if it's yet to be published.
    // This can be called concurrently with publish().
    std::shared_ptr<const MeshVersion> acquire() const;

    // Publish a fully constructed version and retire the previous one.
    // Throws if the version is nullptr.
    void publish(std::shared_ptr<const MeshVersion> version);

    // Id of the current version, or 0 if nothing is published (for tests).
    std::uint64_t current_id() const;

    // Whether the atomic handle is lock-free on this implementation (for reporting).
    bool is_lock_free() const { return current_.is_lock_free(); }

private:
    std::atomic<std::shared_ptr<const MeshVersion>> current_;
};
