#pragma once

#include <cstddef>
#include <vector>

#include "raytracing/aabb.h"
#include "surfaces/surface.h"

class BVH {
public:
    // Build a BVH over the bounded objects in a scene.
    // Objects without finite bounds are stored separately.
    explicit BVH(
        const std::vector<Surface*>& objects,
        std::size_t max_leaf_size = 4 // maximum number of primitives left in a leaf
    );

    BVH() = default;

    // Rebuild from a new set of objects.
    void build(
        const std::vector<Surface*>& objects,
        std::size_t max_leaf_size = 4
    );

    // Traverse the BVH and find the closest intersection.
    Intersection hit(const Ray& ray, double t0, double t1) const;

    std::size_t node_count() const { return nodes.size(); }
    std::size_t bounded_primitive_count() const { return primitives.size(); }
    std::size_t unbounded_primitive_count() const { return unbounded.size(); }

private:
    struct Primitive {
        Surface* surface;
        AABB bounds;
        Vec3 centroid;
        std::size_t scene_index;
    };

    struct UnboundedPrimitive {
        Surface* surface;
        std::size_t scene_index;
    };

    struct Node {
        AABB bounds;

        // For a leaf, [first, first + count) identifies its primitives.
        std::size_t first = 0;
        std::size_t count = 0;

        // For an internal node, these identify its children.
        std::size_t left = 0;
        std::size_t right = 0;

        bool is_leaf() const {
            return count > 0;
        }
    };

    std::vector<Node> nodes;
    std::vector<Primitive> primitives;
    std::vector<UnboundedPrimitive> unbounded;

    std::size_t max_leaf_size = 4;

    // Recursively construct a node over primitives[begin, end).
    std::size_t build_recursive(std::size_t begin, std::size_t end);
};


// A published scene version contains the BVH used for ray traversal.
// - surface pointers are owned by the underlying scene.
struct SceneVersion {
    explicit SceneVersion(
        const std::vector<Surface*>& objects,
        std::size_t max_leaf_size = 4
    ) : bvh(objects, max_leaf_size) {}

    BVH bvh;
};


// Dispatch hook used by Scene::hit().
Intersection bvh_hit(
    const SceneVersion& version,
    const Ray& ray,
    double t0,
    double t1
);