// mesh.h - Triangular mesh implementation

#pragma once

#include <cstddef>

#include "surface.h"
#include "materials.h"
#include "raytracing.h"

class ThreadPool; // for the barrier-based parallel refit

struct TriangularFace { 
    int idx0, idx1, idx2; // indices of the three vertices that make up this face.
};

// Compute a triangle face normal (facing an incoming ray)
// This is inlined here to avoid a strange compilation issue (with -O3)
inline Vec3 face_normal(const Vec3& v1, const Vec3& v2, const Vec3& v3, const Vec3& ray_dir) {
    Vec3 n = (v2 - v1).cross(v3 - v1).normalized();
    if (n.dot(ray_dir) > 0.0f) n = n * -1.0f;
    return n;
}

// Keep track of traversals for each ray for measurements.
// Node visits: +1 for each node popped from the traversal stack.
// Prim tests: +1 for each Moller-Trumbore intersect() call.
struct TraversalStats {
    std::size_t node_visits = 0;
    std::size_t prim_tests = 0;
};

class TriangularMesh : public Surface {
public:
    // ===== MEMBERS =====
    std::vector<Vec3> vertices; // One Vec3 for each vertex
    std::vector<TriangularFace> faces; // One TriangularFace for each face
    AABB bounding_box;

    // ===== CONSTRUCTORS =====
    
    // Load mesh from .obj file
    TriangularMesh(const std::string &filename, Material* mat);

    // Load Mesh from vertices and face indices lists.
    TriangularMesh(std::vector<Vec3> verts, std::vector<TriangularFace> faceIndices, Material* mat) {
        vertices = std::move(verts);
        faces = std::move(faceIndices);
        material = mat;

        for (const Vec3& vertex : vertices) {
            bounding_box.extend(vertex);
        }

        rebuild_bvh();
    }

    // ===== METHODS =====
    
    // set new object material
    void setMaterial(Material *mat) {
        material = mat;   
    }

    // ray-triangle intersection with moller-trumbore
    // - hits return true and populate t with the time of intersection
    // - misses return false
    static bool intersect(
        const Ray& ray, 
        const Vec3& v1, 
        const Vec3& v2, 
        const Vec3& v3,
        double &t
        ) 
    {
        const double EPS = 1e-8;
        Vec3 edge1 = v2 - v1;
        Vec3 edge2 = v3 - v1;

        Vec3 pvec = ray.d.cross(edge2);
        double det = edge1.dot(pvec);

        if (fabs(det) < EPS) return false; // ray is parallel to triangle

        double invDet = 1.0 / det;
        Vec3 tvec = ray.o - v1;
        double u = tvec.dot(pvec) * invDet;
        if (u < 0.0 || u > 1.0) return false;

        Vec3 qvec = tvec.cross(edge1);
        double v = ray.d.dot(qvec) * invDet;
        if (v < 0.0 || u + v > 1.0) return false;

        t = edge2.dot(qvec) * invDet;
        return t > EPS;
    }
        
    // ray-mesh intersection traverses the triangle-level BVH
    struct Intersection hit(const Ray& ray, double t0, double t1) override;

    // Const BVH query: identical traversal and tie-breaks to hit(), for
    // immutable meshes that must not be modified.
    struct Intersection hit_const(const Ray& ray, double t0, double t1) const;

    // Const BVH query with tracking.
    struct Intersection hit_const(const Ray& ray, double t0, double t1,
                                  TraversalStats& stats) const;

    bool get_bounds(AABB& out) const override;

    // ===== TRIANGLE-LEVEL BVH =====

    // (Re)build the triangle-level BVH from the current vertices and faces.
    // Both constructors call this, and make sure to call it again after 
    // modifying vertices or faces.
    void rebuild_bvh(std::size_t max_leaf_size = 4);

    // Number of nodes in the triangle-level BVH.
    std::size_t bvh_node_count() const { return tri_nodes.size(); }

    // A face of the mesh with precomputed bounds for BVH construction.
    struct TriPrim {
        std::size_t face;    // index into faces[]
        AABB bounds;         // bounding box of the three vertices
        Vec3 centroid;       // bounds.centroid(), the split key
    };

    // A flat BVH node. Same as the scene-level BVH in src/bvh.cpp.
    struct TriNode {
        AABB bounds;
        std::size_t first = 0;
        std::size_t count = 0;
        std::size_t left = 0;
        std::size_t right = 0;

        bool is_leaf() const { return count > 0; }
    };

    // ===== BVH REFIT =====

    // Refresh every BVH bound in place after vertex mutation, keeping the
    // tree topology. Also refreshes the mesh-wide bounding_box from the current vertices.
    void refit_bvh();

    // True if every node's bounds enclose the contents. 
    // Will be used for tests/correctness benchmarks.
    bool bounds_valid() const;

    // Barrier-based parallel refit: 
    //   1. partition the node array into disjoint complete-subtree chunks, 
    //   2. refit each chunk bottom-up in parallel on the pool (synchronize on pool.wait())
    //   3. then refit the remaining ancestors above the cut on the calling thread.  
    // The caller can not run overlapping refits or change geometry while one is running.
    void refit_bvh_barrier(ThreadPool& pool);

    // Atomic-arrival-counter parallel refit: 
    //   Exactly one thread computes each internal node.
    //   Then signals upwards at an arrival counter for each internal node.
    void refit_bvh_atomic(ThreadPool& pool);

    // Const accessors for tests and benchmark code.
    const std::vector<TriNode>& bvh_nodes() const { return tri_nodes; }
    const std::vector<TriPrim>& bvh_prims() const { return tri_prims; }

private:

    // True if we're benchmarking and should keep track of traversal counters.
    template <bool Count>
    struct Intersection hit_impl(const Ray& ray, double t0, double t1,
                                 TraversalStats* stats) const;

    // Recompute node i's bounds from the current geometry.
    // Each leaf re-computes its primitives bounds from the
    //  current vertices and unions them.
    // Each internal node unions its children's bounds, which the caller must
    // have finished first (see refit_bvh / refit_bvh_barrier).
    void refit_node(std::size_t i);

    std::vector<TriNode> tri_nodes;
    std::vector<TriPrim> tri_prims;
    std::size_t tri_leaf_size = 4;

    // Recursively construct a node over tri_prims[begin, end).
    std::size_t build_tri_recursive(std::size_t begin, std::size_t end);
};