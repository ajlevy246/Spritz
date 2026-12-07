// mesh.h - Triangular mesh implementation

#pragma once

#include <cstddef>

#include "surface.h"
#include "materials.h"
#include "raytracing.h"

struct TriangularFace { 
    int idx0, idx1, idx2; // indices of the three vertices that make up this face.
};

// The renderer's triangle-normal convention: the geometric face normal,
// flipped so it faces the incoming ray. Every hit path (and the test suite)
// shares this one expression: the same formula compiled in different
// translation units can differ by an ulp when -O3 contracts mul+add into
// FMA, which would break bit-exact comparison of hits.
inline Vec3 face_normal(const Vec3& v1, const Vec3& v2, const Vec3& v3, const Vec3& ray_dir) {
    Vec3 n = (v2 - v1).cross(v3 - v1).normalized();
    if (n.dot(ray_dir) > 0.0f) n = n * -1.0f;
    return n;
}

class TriangularMesh : public Surface {
public:
    // ===== MEMBERS =====
    std::vector<Vec3> vertices; // One Vec3 for each vertex
    std::vector<TriangularFace> faces; // On TriangularFace for each face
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
        
    // ray-mesh intersection - traverses the triangle-level BVH
    struct Intersection hit(const Ray& ray, double t0, double t1) override;

    bool get_bounds(AABB& out) const override;

    // ===== TRIANGLE-LEVEL BVH =====
    // The mesh carries its own BVH over its faces, so hit() culls whole
    // regions of the mesh instead of testing every triangle.

    // (Re)build the triangle-level BVH from the current vertices and faces.
    // Both constructors call this; call it again after modifying vertices or
    // faces in place (otherwise traversal uses stale bounds and may cull
    // valid hits). Nothing may mutate the mesh while a render is in flight.
    void rebuild_bvh(std::size_t max_leaf_size = 4);

    // Number of nodes in the triangle-level BVH (diagnostics/tests).
    std::size_t bvh_node_count() const { return tri_nodes.size(); }

private:
    // A face of the mesh with precomputed bounds for BVH construction.
    // The build permutes tri_prims (median split), so faces[] keeps its
    // original order and each primitive points back at its face index.
    struct TriPrim {
        std::size_t face;    // index into faces[]
        AABB bounds;         // bounding box of the three vertices
        Vec3 centroid;       // bounds.centroid(), the split key
    };

    // Flat BVH node, same layout as the scene-level BVH (src/bvh.cpp):
    // leaves carry a [first, first + count) range over tri_prims; internal
    // nodes carry child indices. count == 0 marks an internal node.
    struct TriNode {
        AABB bounds;
        std::size_t first = 0;
        std::size_t count = 0;
        std::size_t left = 0;
        std::size_t right = 0;

        bool is_leaf() const { return count > 0; }
    };

    std::vector<TriNode> tri_nodes;
    std::vector<TriPrim> tri_prims;
    std::size_t tri_leaf_size = 4;

    // Recursively construct a node over tri_prims[begin, end).
    std::size_t build_tri_recursive(std::size_t begin, std::size_t end);
};