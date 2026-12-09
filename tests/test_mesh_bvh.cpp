// tests/test_mesh_bvh.cpp
//
// Brute-force validation of the triangle-level BVH inside TriangularMesh.
// For random rays and meshes, mesh.hit() (BVH traversal) must return
// exactly the same closest hit as an independent linear scan over all
// faces (the reference below, built on the unchanged static Moller-Trumbore).
//
// Coverage:
//   - random triangle soups (including degenerate zero-area faces) at
//     several sizes and BVH leaf sizes
//   - rebuild_bvh() after in-place vertex translation (the harness's
//     fit_mesh / move path)
//   - real OBJ assets (skipped when the file is absent)
//   - empty mesh
//   - finite t intervals (shadow-ray style)
//
// Build and run: make test

#include <cmath>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "surfaces/mesh.h"
#include "materials.h"

namespace {

constexpr double PI = 3.14159265358979323846;

long long g_checks = 0;
int g_failures = 0;

// ---------------------------------------------------------------- reference

// Linear scan over every face - the pre-BVH algorithm, kept independent
// of the BVH code. Closest hit within (t0, t1); on equal t the lowest face
// index wins (strict < while scanning in index order).
struct Intersection linear_ref(const TriangularMesh& mesh,
                               const Ray& ray,
                               double t0, double t1) {
    struct Intersection best; // t == INFINITY denotes a miss
    double t_min = t1;
    for (std::size_t i = 0; i < mesh.faces.size(); ++i) {
        const TriangularFace& f = mesh.faces[i];
        const Vec3& v1 = mesh.vertices[f.idx0];
        const Vec3& v2 = mesh.vertices[f.idx1];
        const Vec3& v3 = mesh.vertices[f.idx2];
        double t;
        if (!TriangularMesh::intersect(ray, v1, v2, v3, t)) continue;
        if (t <= t0) continue;
        if (t < t_min) {
            t_min = t;
            best.t = t;
            best.mat = mesh.material;
            best.normal = face_normal(v1, v2, v3, ray.d);
        }
    }
    return best;
}

// ----------------------------------------------------------------- checking

void compare(const char* what,
             const struct Intersection& bvh,
             const struct Intersection& ref) {
    ++g_checks;
    const bool bvh_miss = std::isinf(bvh.t);
    const bool ref_miss = std::isinf(ref.t);

    if (bvh_miss != ref_miss) {
        std::printf("FAIL [%s]: miss mismatch (bvh t=%.17g, ref t=%.17g)\n",
                    what, bvh.t, ref.t);
        ++g_failures;
        return;
    }
    if (bvh_miss) return; // both miss; mat/normal are indeterminate

    // t and material must match bit-exactly. The normal gets a tiny
    // tolerance: face_normal() is the same expression in both paths, but
    // when it is inlined into differently-shaped loops GCC may contract its
    // mul+add into FMA in one translation unit and not the other
    // (-ffp-contract=fast is context-dependent), shifting a component by a
    // few ulps (~1e-16). Any real face-selection error differs by orders of
    // magnitude more than this tolerance, so it still catches every bug it
    // is meant to catch.
    const bool normal_ok =
        std::fabs(bvh.normal[0] - ref.normal[0]) <= 1e-12 &&
        std::fabs(bvh.normal[1] - ref.normal[1]) <= 1e-12 &&
        std::fabs(bvh.normal[2] - ref.normal[2]) <= 1e-12;

    if (bvh.t != ref.t || bvh.mat != ref.mat || !normal_ok) {
        std::printf("FAIL [%s]: hit mismatch\n"
                    "  bvh: t=%.17g n=(%.17g, %.17g, %.17g)\n"
                    "  ref: t=%.17g n=(%.17g, %.17g, %.17g)\n",
                    what,
                    bvh.t, bvh.normal[0], bvh.normal[1], bvh.normal[2],
                    ref.t, ref.normal[0], ref.normal[1], ref.normal[2]);
        ++g_failures;
    }
}

// ------------------------------------------------------------- ray helpers

// Random ray from a sphere of radius R around the box center, aimed at a
// random point inside (or near) the box. Mostly produces hits.
Ray aimed_ray(const AABB& box, std::mt19937_64& rng) {
    std::uniform_real_distribution<double> pick(0.0, 1.0);

    const Vec3 center = box.centroid();
    const double R = 3.0 + 6.0 * pick(rng);
    const double theta = 2.0 * PI * pick(rng);
    const double phi = std::acos(2.0 * pick(rng) - 1.0);

    Vec3 o = center + Vec3(R * std::sin(phi) * std::cos(theta),
                           R * std::sin(phi) * std::sin(theta),
                           R * std::cos(phi));
    Vec3 target(
        box.minv[0] + pick(rng) * (box.maxv[0] - box.minv[0]),
        box.minv[1] + pick(rng) * (box.maxv[1] - box.minv[1]),
        box.minv[2] + pick(rng) * (box.maxv[2] - box.minv[2]));

    Vec3 d = target - o;
    return Ray(o, d);
}

// Ray with a fully random origin and direction. Mostly produces misses and
// grazing hits.
Ray random_ray(std::mt19937_64& rng) {
    std::uniform_real_distribution<double> pick(-1.0, 1.0);
    Vec3 o(10.0 * pick(rng), 10.0 * pick(rng), 10.0 * pick(rng));
    Vec3 d(pick(rng), pick(rng), pick(rng));
    return Ray(o, d);
}

// ------------------------------------------------------------------- soups

// Random triangle soup in [-1, 1]^3 plus degenerate zero-area faces.
TriangularMesh make_soup(std::size_t n_faces, unsigned seed) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> u(-1.0, 1.0);

    std::vector<Vec3> verts;
    std::vector<TriangularFace> faces;
    verts.reserve(3 * n_faces);
    faces.reserve(n_faces + 2);

    for (std::size_t i = 0; i < n_faces; ++i) {
        verts.emplace_back(u(rng), u(rng), u(rng));
        verts.emplace_back(u(rng), u(rng), u(rng));
        verts.emplace_back(u(rng), u(rng), u(rng));
        faces.push_back({(int)(3 * i), (int)(3 * i + 1), (int)(3 * i + 2)});
    }

    // Degenerate faces (repeated vertices): zero area, must stay harmless.
    if (verts.size() >= 3) {
        faces.push_back({0, 1, 0});
        faces.push_back({2, 2, 2});
    }

    return TriangularMesh(std::move(verts), std::move(faces), &matte_clay);
}

// Run the BVH-vs-linear comparison for one mesh over random rays.
void run_ray_suite(const char* label,
                   TriangularMesh& mesh,
                   std::size_t rays,
                   unsigned seed) {
    AABB box;
    if (!mesh.get_bounds(box)) return; // empty mesh: nothing to compare

    if (mesh.bvh_node_count() == 0) {
        std::printf("FAIL [%s]: mesh has %zu faces but no BVH nodes\n",
                    label, mesh.faces.size());
        ++g_failures;
        return;
    }

    std::mt19937_64 rng(seed);
    for (std::size_t r = 0; r < rays; ++r) {
        Ray ray = (r % 4 == 3) ? random_ray(rng) : aimed_ray(box, rng);

        double t0 = 0.0;
        double t1 = INFINITY;
        if (r % 5 == 4) { // shadow-ray style finite interval
            t0 = 2.0;
            t1 = 8.0;
        }

        char what[160];
        std::snprintf(what, sizeof(what), "%s ray=%zu", label, r);
        compare(what, mesh.hit(ray, t0, t1), linear_ref(mesh, ray, t0, t1));
    }
}

// -------------------------------------------------------------------- tests

void test_soups() {
    const std::size_t sizes[] = {1, 2, 5, 64, 1000, 5000};
    const std::size_t leaves[] = {1, 4, 64};

    for (std::size_t n : sizes) {
        for (std::size_t leaf : leaves) {
            TriangularMesh mesh = make_soup(n, 1000u + (unsigned)(n * 10 + leaf));

            // Exercise the rebuild path with a non-default leaf size.
            mesh.rebuild_bvh(leaf);

            char label[96];
            std::snprintf(label, sizeof(label), "soup n=%zu leaf=%zu", n, leaf);
            run_ray_suite(label, mesh, n >= 1000 ? 200 : 400, 42u + (unsigned)(n * 100 + leaf));
        }
    }
}

void test_move_rebuild() {
    // Translate every vertex in place (like the harness's move command),
    // refresh bounding_box, rebuild the BVH, and re-compare.
    TriangularMesh mesh = make_soup(800, 777);

    const Vec3 delta(3.7, -2.1, 5.3);
    for (Vec3& v : mesh.vertices) v = v + delta;
    mesh.bounding_box = AABB();
    for (const Vec3& v : mesh.vertices) mesh.bounding_box.extend(v);
    mesh.rebuild_bvh();

    run_ray_suite("soup moved+rebuilt", mesh, 400, 99);
}

void test_assets() {
    const char* paths[] = {
        "assets/objects/triang_sphere.obj",
        "assets/objects/blendered.obj",
        "assets/objects/snowden_bust.obj",
    };

    for (const char* path : paths) {
        TriangularMesh mesh(path, &matte_clay); // throws if unreadable

        char label[128];
        std::snprintf(label, sizeof(label), "asset %s", path);
        const std::size_t rays =
            std::string(path).find("snowden") != std::string::npos ? 150 : 400;

        run_ray_suite(label, mesh, rays, 9);

        std::printf("  %-38s faces=%6zu  bvh_nodes=%6zu\n",
                    path, mesh.faces.size(), mesh.bvh_node_count());
    }
}

void test_empty() {
    TriangularMesh empty(std::vector<Vec3>{}, std::vector<TriangularFace>{},
                         &matte_clay);

    if (empty.bvh_node_count() != 0) {
        std::printf("FAIL [empty]: expected 0 BVH nodes, got %zu\n",
                    empty.bvh_node_count());
        ++g_failures;
    }

    Vec3 o(0.0, 0.0, -5.0);
    Vec3 d(0.0, 0.0, 1.0);
    Ray ray(o, d);
    struct Intersection h = empty.hit(ray, 0.0, INFINITY);
    if (!std::isinf(h.t)) {
        std::printf("FAIL [empty]: expected miss, got t=%.17g\n", h.t);
        ++g_failures;
    }
}

} // namespace

int main() {
    test_soups();
    test_move_rebuild();
    test_empty();

    try {
        test_assets();
    }
    catch (const std::exception& e) {
        std::printf("SKIP asset tests (%s)\n", e.what());
    }

    std::printf("%s: %lld comparisons, %d failures\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}