#include "bvh.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

// Verify that a bounding box is finite and properly oriented.
bool valid_bounds(const AABB& bounds) {
    const Vec3& lo = bounds.minv;
    const Vec3& hi = bounds.maxv;

    return
        std::isfinite(lo.x) && std::isfinite(lo.y) && std::isfinite(lo.z) &&
        std::isfinite(hi.x) && std::isfinite(hi.y) && std::isfinite(hi.z) &&
        lo.x <= hi.x &&
        lo.y <= hi.y &&
        lo.z <= hi.z;
}


// ===== CONSTRUCTORS =====

BVH::BVH(
    const std::vector<Surface*>& objects,
    std::size_t max_leaf_size
) {
    build(objects, max_leaf_size);
}


void BVH::build(
    const std::vector<Surface*>& objects,
    std::size_t max_leaf_size
) {
    if (max_leaf_size == 0) {
        throw std::invalid_argument("BVH leaf size must be greater than zero");
    }

    this->max_leaf_size = max_leaf_size;

    nodes.clear();
    primitives.clear();
    unbounded.clear();

    // Classify scene objects.
    for (std::size_t i = 0; i < objects.size(); ++i) {
        Surface* object = objects[i];

        if (object == nullptr) {
            continue;
        }

        AABB bounds;

        if (object->get_bounds(bounds)) {
            if (!valid_bounds(bounds)) {
                throw std::invalid_argument(
                    "Surface returned an invalid bounding box"
                );
            }

            primitives.push_back({
                object,
                bounds,
                bounds.centroid(),
                i
            });
        }
        else {
            // infinite planes
            unbounded.push_back({object, i});
        }
    }

    // There is no tree to construct if all objects are unbounded.
    if (primitives.empty()) {
        return;
    }

    // A binary tree with N leaves has at most 2N - 1 nodes.
    nodes.reserve(2 * primitives.size());

    build_recursive(0, primitives.size());
}


// Construct a subtree over primitives[begin, end).
std::size_t BVH::build_recursive(
    std::size_t begin,
    std::size_t end
) {
    const std::size_t count = end - begin;

    // Calculate the bounds of all primitives in this range,
    // as well as the bounds of their centroids.
    AABB bounds;
    AABB centroid_bounds;

    for (std::size_t i = begin; i < end; ++i) {
        bounds.extend(primitives[i].bounds);
        centroid_bounds.extend(primitives[i].centroid);
    }

    // Allocate this node before constructing its children.
    const std::size_t node_index = nodes.size();
    nodes.emplace_back();

    nodes[node_index].bounds = bounds;

    // Small enough: create a leaf.
    if (count <= max_leaf_size) {
        nodes[node_index].first = begin;
        nodes[node_index].count = count;
        return node_index;
    }

    // Split along the longest centroid axis.
    const int axis = centroid_bounds.longest_axis();
    const std::size_t mid = begin + count / 2;

    // Partition around the median centroid.
    // Use scene_index as a deterministic tie-breaker.
    std::nth_element(
        primitives.begin() + begin,
        primitives.begin() + mid,
        primitives.begin() + end,
        [axis](const Primitive& a, const Primitive& b) {
            const double ca = a.centroid[axis];
            const double cb = b.centroid[axis];

            if (ca != cb) {
                return ca < cb;
            }

            return a.scene_index < b.scene_index;
        }
    );

    // Recursively construct the two children.
    const std::size_t left = build_recursive(begin, mid);
    const std::size_t right = build_recursive(mid, end);

    // Store child indices. Use indices rather than references because
    // recursive calls may reallocate the nodes vector.
    nodes[node_index].left = left;
    nodes[node_index].right = right;

    return node_index;
}


// ===== TRAVERSAL =====

Intersection BVH::hit(
    const Ray& ray,
    double t0,
    double t1
) const {
    Intersection closest;
    double closest_t = t1;

    bool found_hit = false;
    std::size_t closest_scene_index = 0;

    // Test a candidate while preserving scene-order tie-breaking.
    auto consider = [&](Surface* surface, std::size_t scene_index) {
        // Pass the original t1 so the result does not depend on
        // the order in which the BVH happens to visit objects.
        Intersection candidate = surface->hit(ray, t0, t1);

        if (candidate.t < t0 || candidate.t > t1) {
            return;
        }

        if (!found_hit ||
            candidate.t < closest_t ||
            (candidate.t == closest_t &&
             scene_index > closest_scene_index)) {

            closest = candidate;
            closest_t = candidate.t;
            closest_scene_index = scene_index;
            found_hit = true;
        }
    };

    // Traverse the bounded-object BVH.
    if (!nodes.empty()) {
        std::vector<std::size_t> stack;
        stack.push_back(0); // Root node.

        while (!stack.empty()) {
            const std::size_t node_index = stack.back();
            stack.pop_back();

            const Node& node = nodes[node_index];

            // Skip subtrees that cannot contain a closer hit.
            if (!node.bounds.intersect(ray, t0, closest_t)) {
                continue;
            }

            if (node.is_leaf()) {
                // Test the primitives stored in this leaf.
                for (std::size_t i = node.first;
                     i < node.first + node.count;
                     ++i) {

                    const Primitive& primitive = primitives[i];

                    // Avoid invoking the surface intersection if its
                    // own bounding box cannot contain a closer hit.
                    if (!primitive.bounds.intersect(ray, t0, closest_t)) {
                        continue;
                    }

                    consider(
                        primitive.surface,
                        primitive.scene_index
                    );
                }
            }
            else {
                // Visit both children. Can add near-first ordering later.
                stack.push_back(node.left);
                stack.push_back(node.right);
            }
        }
    }

    // Test unbounded objects separately.
    for (const UnboundedPrimitive& primitive : unbounded) {
        consider(primitive.surface, primitive.scene_index);
    }

    return closest;
}


// ===== SCENE DISPATCH =====

Intersection bvh_hit(
    const SceneVersion& version,
    const Ray& ray,
    double t0,
    double t1
) {
    return version.bvh.hit(ray, t0, t1);
}