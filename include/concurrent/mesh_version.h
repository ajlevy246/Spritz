// mesh_version.h
//
// Immutable snapshots of a triangular mesh, used for concurrent operations
// that shouldn't have meshes changed while they're being traversed.
//
// Versions are passed around as shared MeshVersion pointers.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "surfaces/mesh.h"

struct MeshVersion {

    // Build the immutable mesh version from a fully constructed TriangularMesh
    // by copying it. Ensures that a version isn't published that's in an 
    // inconsistent state.
    explicit MeshVersion(TriangularMesh mesh)
        : id(next_id()), mesh_(std::move(mesh)) {
        mesh_.rebuild_bvh();
    }

    // Build the immutable mesh version directly from geometry.
    // Material* mat is a process-wide immutable material.
    MeshVersion(std::vector<Vec3> verts,
                std::vector<TriangularFace> faces,
                Material* mat)
        : id(next_id()), mesh_(std::move(verts), std::move(faces), mat) {}


    // Versions should be shared with shared_ptr's and never deep-copied.
    MeshVersion(const MeshVersion&) = delete;
    MeshVersion& operator=(const MeshVersion&) = delete;
    MeshVersion(MeshVersion&&) = default;
    MeshVersion& operator=(MeshVersion&&) = default;

    // Version id (for tests)
    std::uint64_t id;

    // Const access to the version's mesh.
    const TriangularMesh& mesh() const { return mesh_; }

    // Const BVH query
    struct Intersection hit(const Ray& ray, double t0, double t1) const {
        return mesh_.hit_const(ray, t0, t1);
    }

    bool bounds_valid() const { return mesh_.bounds_valid(); }
    std::size_t face_count() const { return mesh_.faces.size(); }
    std::size_t node_count() const { return mesh_.bvh_node_count(); }

private:
    static std::uint64_t next_id() {
        // Ids start at 1 (0 means no-version).
        static std::atomic<std::uint64_t> counter{1};
        return counter.fetch_add(1, std::memory_order_relaxed);
    }

    TriangularMesh mesh_;
};
