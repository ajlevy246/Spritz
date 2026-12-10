// mesh.cpp

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <stdexcept>
#include <string>
#include <sstream>
#include <iostream>
#include <limits>

#include "surfaces/mesh.h"

void parse_face_vertex(
    const std::string& token,
    int& v, int& vt, int& vn
) {
    v = vt = vn = -1;

    size_t first = token.find('/');
    size_t second = token.find('/', first + 1);

    if (first == std::string::npos) {
        v = std::stoi(token);
    } else {
        v = std::stoi(token.substr(0, first));

        if (second == std::string::npos) {
            vt = std::stoi(token.substr(first + 1));
        } else {
            if (second > first + 1)
                vt = std::stoi(token.substr(first + 1, second - first - 1));
            vn = std::stoi(token.substr(second + 1));
        }
    }
}


// Load mesh from .obj file - scoped to just triangularized meshes
TriangularMesh::TriangularMesh(const std::string& filename, Material* mat) {
    material = mat;

    std::ifstream file(filename);
    if (!file)
        throw std::runtime_error("Cannot open OBJ file '" + filename + "'");

    std::vector<Vec3> temp_vertices;
    std::vector<Vec3> temp_normals;

    std::string line;

    while (std::getline(file, line)) {
        std::istringstream iss(line);
        std::string tag;
        iss >> tag;

        if (tag == "v") {
            Vec3 v;
            iss >> v.x >> v.y >> v.z;
            temp_vertices.push_back(v);
        }
        else if (tag == "vn") {
            Vec3 n;
            iss >> n.x >> n.y >> n.z;
            temp_normals.push_back(n.normalized());
        }
        else if (tag == "f") {
            std::vector<int> v_idx, vn_idx;

            std::string tok;
            while (iss >> tok) {
                int v, vt, vn;
                parse_face_vertex(tok, v, vt, vn);

                auto fix = [&](int idx, int size) {
                    return idx > 0 ? idx - 1 : size + idx;
                };

                v_idx.push_back(fix(v, temp_vertices.size()));
                vn_idx.push_back(
                    vn != -1 ? fix(vn, temp_normals.size()) : -1
                );
            }

            // Triangulate
            for (size_t i = 1; i + 1 < v_idx.size(); ++i) {
                TriangularFace face;
                face.idx0 = v_idx[0];
                face.idx1 = v_idx[i];
                face.idx2 = v_idx[i + 1];
                faces.push_back(face);
            }
        }
    }

    vertices = std::move(temp_vertices);

    // Calculate mesh bounding box.
    for (const Vec3& vertex : vertices) {
        bounding_box.extend(vertex);
    }

    rebuild_bvh();
}


// Traverses the triangle-level BVH: 
// 1. descend from the root, 
// 2. if the ray misses a subtrees bounds, cull that subtree
// 3. Test the faces in surviving leaves.
// Returns the closest hit within (t0, t1), the lowest face index wins for a tie.
struct Intersection TriangularMesh::hit(const Ray& ray, double t0, double t1) {
    return hit_const(ray, t0, t1);
}

// If Count=true, we're benchmarking and should keep track of the 
//  per-ray traversal counters.
template <bool Count>
struct Intersection TriangularMesh::hit_impl(const Ray& ray, double t0,
                                             double t1,
                                             TraversalStats* stats) const {
    Intersection hit; // empty hit record denotes a miss

    // No triangles/nothing loaded: nothing to hit.
    if (tri_nodes.empty()) return hit;

    double t_min = t1;
    std::size_t best_face = 0;
    bool found_hit = false;
    double t;

    // Stack-based descent over the flat node array (same shape as the
    // scene-level BVH traversal in src/bvh.cpp).
    std::vector<std::size_t> stack;
    stack.push_back(0); // root node

    while (!stack.empty()) {
        const std::size_t node_index = stack.back();
        stack.pop_back();

        // Add a node visit whenever we pop.
        if constexpr (Count) ++stats->node_visits;

        const TriNode& node = tri_nodes[node_index];

        // Skip subtrees that cannot contain a closer hit.
        if (!node.bounds.intersect(ray, t0, t_min)) continue;

        if (node.is_leaf()) {
            for (std::size_t i = node.first; i < node.first + node.count; ++i) {
                const TriPrim& prim = tri_prims[i];

                // Skip faces whose bounds can't contain a closer hit.
                if (!prim.bounds.intersect(ray, t0, t_min)) continue;

                // Increment prim_tests since we're computing the intersection.
                if constexpr (Count) ++stats->prim_tests;

                const TriangularFace& face = faces[prim.face];
                const Vec3& v1 = vertices[face.idx0];
                const Vec3& v2 = vertices[face.idx1];
                const Vec3& v3 = vertices[face.idx2];

                if (!intersect(ray, v1, v2, v3, t)) continue;
                if (t <= t0) continue;

                // Keep the closest hit within (t0, t1)
                if (t < t_min ||
                    (found_hit && t == t_min && prim.face < best_face)) {
                    found_hit = true;
                    t_min = t;
                    best_face = prim.face;

                    hit.t = t;
                    hit.mat = material;
                    hit.normal = face_normal(v1, v2, v3, ray.d);
                }
            }
        }
        else {
            stack.push_back(node.left);
            stack.push_back(node.right);
        }
    }

    return hit;
}

// Const form of hit() for immutable scene versions.
struct Intersection TriangularMesh::hit_const(const Ray& ray, double t0, double t1) const {
    return hit_impl<false>(ray, t0, t1, nullptr);
}

// Same as above but with the per-ray counters.
struct Intersection TriangularMesh::hit_const(const Ray& ray, double t0,
                                              double t1,
                                              TraversalStats& stats) const {
    return hit_impl<true>(ray, t0, t1, &stats);
}

bool TriangularMesh::get_bounds(AABB& out) const {
    if (vertices.empty() || faces.empty()) {
        return false;
    }
    
    out = bounding_box;
    return true;
}


// ===== TRIANGLE-LEVEL BVH =====

// (Re)build the triangle-level BVH from the current vertices and faces.
// Centroid-median splitting along the longest axis of the centroid bounds, 
// partitions at the median centroid, 
// recurses until leaves hold at most max_leaf_size faces.
void TriangularMesh::rebuild_bvh(std::size_t max_leaf_size) {
    if (max_leaf_size == 0) {
        throw std::invalid_argument("BVH leaf size must be greater than zero");
    }

    tri_leaf_size = max_leaf_size;

    tri_nodes.clear();
    tri_prims.clear();

    if (vertices.empty() || faces.empty()) {
        return; // nothing to accelerate
    }

    // One primitive per face.
    tri_prims.reserve(faces.size());
    for (std::size_t i = 0; i < faces.size(); ++i) {
        const TriangularFace& f = faces[i];
        AABB bounds = AABB::from_triangle(
            vertices[f.idx0], vertices[f.idx1], vertices[f.idx2]
        );
        tri_prims.push_back({i, bounds, bounds.centroid()});
    }

    tri_nodes.reserve(2 * tri_prims.size());

    build_tri_recursive(0, tri_prims.size());
}


// Construct a subtree over tri_prims[begin, end) and return the node index.
std::size_t TriangularMesh::build_tri_recursive(std::size_t begin, std::size_t end) {
    const std::size_t count = end - begin;

    // Bounds of all primitives in this range and of their centroids.
    AABB bounds;
    AABB centroid_bounds;

    for (std::size_t i = begin; i < end; ++i) {
        bounds.extend(tri_prims[i].bounds);
        centroid_bounds.extend(tri_prims[i].centroid);
    }

    // Allocate this node before constructing its children
    const std::size_t node_index = tri_nodes.size();
    tri_nodes.emplace_back();

    tri_nodes[node_index].bounds = bounds;

    // Small enough, make a leaf.
    if (count <= tri_leaf_size) {
        tri_nodes[node_index].first = begin;
        tri_nodes[node_index].count = count;
        return node_index;
    }

    // Split along the longest centroid axis.
    const int axis = centroid_bounds.longest_axis();
    const std::size_t mid = begin + count / 2;

    // Partition around the median centroid.
    std::nth_element(
        tri_prims.begin() + begin,
        tri_prims.begin() + mid,
        tri_prims.begin() + end,
        [axis](const TriPrim& a, const TriPrim& b) {
            const double ca = a.centroid[axis];
            const double cb = b.centroid[axis];

            if (ca != cb) {
                return ca < cb;
            }

            return a.face < b.face;
        }
    );

    // Recursively construct the two children.
    const std::size_t left = build_tri_recursive(begin, mid);
    const std::size_t right = build_tri_recursive(mid, end);

    // Store child indices by value.
    tri_nodes[node_index].left = left;
    tri_nodes[node_index].right = right;

    return node_index;
}