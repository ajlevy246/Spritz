// scene_store.cpp

#include "concurrent/scene_store.h"

#include <stdexcept>
#include <utility>

std::shared_ptr<const MeshVersion> SceneStore::acquire() const {
    // Return a stable handle and increment the reference count inside the atomic op.
    return current_.load(std::memory_order_acquire);
}

void SceneStore::publish(std::shared_ptr<const MeshVersion> version) {
    if (!version) {
        throw std::invalid_argument("SceneStore::publish: null version");
    }
    // Retire the previous version; free'd with the last reference to drop it.
    current_.store(std::move(version), std::memory_order_release);
}

std::uint64_t SceneStore::current_id() const {
    std::shared_ptr<const MeshVersion> v = current_.load(std::memory_order_acquire);
    return v ? v->id : 0;
}
