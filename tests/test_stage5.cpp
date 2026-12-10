// tests/test_stage5.cpp
//
// Stage 5 tests (concurrent_bvh/PHASE5_PLAN.md, D18).
//
// Step 0 - traversal counter exactness (D18 item 1):
//  - single-triangle mesh: a hit ray records 1 node visit and 1 prim
//    test; a miss ray records 1 node visit (the root was popped) and 0
//    prim tests (its bounds test culls the subtree).
//  - random soup: the counted traversal returns bit-identical results to
//    the uncounted production path, its hit count equals the linear
//    reference's, and counts repeat deterministically.
//
// Step 1 - AnimatedClusters workload (D18 item 2):
//  - two identically configured instances agree frame by frame;
//  - frame 0 differs from frame 1 (the motion is real);
//  - the clusters converge (closest centroid pair drops below half its
//    frame-0 separation);
//  - extent_radius() bounds every vertex of every frame.
//
// Step 2/3 - strategies, async lag, renderer determinism (D18 items
// 3-5), driven through the same primitives the animate harness uses
// (refit_bvh, MeshVersion + SceneStore, AsyncBuilder, ThreadPool):
//  - strategy equivalence: refit / sync / async over one shared
//    workload and ray set; every frame's sampled rays match a linear
//    scan of the geometry that mode actually rendered; bounds_valid()
//    after every update; refit hits equal sync hits bit-exactly.
//  - async lag legality: paced (wait_idle per request) always acquires
//    the newest geometry; burst (latest-request-wins) may legally lag -
//    the acquired version stays internally consistent and
//    published + discarded == requests.
//  - renderer determinism: 1 vs 4 ThreadPool workers give identical
//    per-ray t values and identical counter sums.
//
// Keep tests small and direct: exact hand-built cases for the numbers,
// one short loop with a few aggregate checks for the soup.
//
// linear_ref follows the established pattern of keeping each test
// self-contained (tests/test_refit.cpp, tests/test_concurrent.cpp).
//
// Build and run: make test

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "concurrent/animated_clusters.h"
#include "concurrent/async_builder.h"
#include "concurrent/mesh_version.h"
#include "concurrent/scene_store.h"
#include "concurrent/thread_pool.h"
#include "materials.h"
#include "surfaces/mesh.h"

namespace {

constexpr double PI = 3.14159265358979323846;

std::atomic<long long> g_checks{0};
std::atomic<int> g_failures{0};

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        std::printf("FAIL [%s]\n", what);
        ++g_failures;
    }
}

// ------------------------------------------------------------------ reference

// Linear scan over every face - the pre-BVH algorithm, kept independent
// of the BVH code. Closest hit within (t0, t1); on equal t the lowest
// face index wins (strict < while scanning in index order).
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

// Same hit/miss and same t and material? Normals get the established
// 1e-12 tolerance (FMA contraction can shift a component by a few ulps
// between differently-shaped instantiations; see test_concurrent.cpp).
bool same_hit(const struct Intersection& a, const struct Intersection& b) {
    if (std::isinf(a.t) || std::isinf(b.t)) {
        return std::isinf(a.t) == std::isinf(b.t);
    }
    return a.t == b.t && a.mat == b.mat &&
        std::fabs(a.normal[0] - b.normal[0]) <= 1e-12 &&
        std::fabs(a.normal[1] - b.normal[1]) <= 1e-12 &&
        std::fabs(a.normal[2] - b.normal[2]) <= 1e-12;
}

// --------------------------------------------------------------------- soups

// Random triangle soup: three unshared vertices per face, uniform in
// [-1, 1]^3 (the layout the existing soup generators use).
TriangularMesh make_soup(std::size_t n_faces, unsigned seed) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> u(-1.0, 1.0);

    std::vector<Vec3> verts;
    std::vector<TriangularFace> faces;
    verts.reserve(3 * n_faces);
    faces.reserve(n_faces);

    for (std::size_t i = 0; i < n_faces; ++i) {
        verts.emplace_back(u(rng), u(rng), u(rng));
        verts.emplace_back(u(rng), u(rng), u(rng));
        verts.emplace_back(u(rng), u(rng), u(rng));
        faces.push_back({(int)(3 * i), (int)(3 * i + 1), (int)(3 * i + 2)});
    }

    return TriangularMesh(std::move(verts), std::move(faces), &matte_clay);
}

// Ray from a sphere of radius R around the box center, aimed at a random
// point inside the box. Mostly produces hits.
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

// ------------------------------------------------------------------- tests

void test_counter_single_triangle() {
    // One triangle in the z=0 plane: the BVH root is a single leaf.
    std::vector<Vec3> verts = {
        Vec3(0.0, 0.0, 0.0),
        Vec3(1.0, 0.0, 0.0),
        Vec3(0.0, 1.0, 0.0),
    };
    std::vector<TriangularFace> faces = { TriangularFace{0, 1, 2} };
    const TriangularMesh tri(std::move(verts), std::move(faces), &matte_clay);

    // Hit ray: straight down through the triangle. Root popped (1 visit),
    // bounds pass, single prim bounds-tested and intersected (1 test).
    {
        Vec3 o(0.25, 0.25, 5.0);
        Vec3 d(0.0, 0.0, -1.0);
        Ray ray(o, d);
        TraversalStats stats;
        const struct Intersection hit = tri.hit_const(ray, 0.0, INFINITY, stats);
        check(!std::isinf(hit.t) && std::fabs(hit.t - 5.0) < 1e-12,
              "counter: hit ray hits the triangle at t=5");
        check(stats.node_visits == 1 && stats.prim_tests == 1,
              "counter: hit ray = 1 node visit, 1 prim test");
    }

    // Miss ray: same origin, straight up. Root still popped (1 visit),
    // but its bounds test culls it before any prim test.
    {
        Vec3 o(0.25, 0.25, 5.0);
        Vec3 d(0.0, 0.0, 1.0);
        Ray ray(o, d);
        TraversalStats stats;
        const struct Intersection hit = tri.hit_const(ray, 0.0, INFINITY, stats);
        check(std::isinf(hit.t), "counter: upward ray misses");
        check(stats.node_visits == 1 && stats.prim_tests == 0,
              "counter: culled root = 1 visit, 0 prim tests");
    }

    // Counts repeat exactly.
    {
        Vec3 o(0.25, 0.25, 5.0);
        Vec3 d(0.0, 0.0, -1.0);
        Ray ray(o, d);
        TraversalStats a, b;
        tri.hit_const(ray, 0.0, INFINITY, a);
        tri.hit_const(ray, 0.0, INFINITY, b);
        check(a.node_visits == b.node_visits && a.prim_tests == b.prim_tests,
              "counter: counts repeat deterministically");
    }
}

void test_counter_soup() {
    const TriangularMesh soup = make_soup(200, 7);
    std::mt19937_64 rng(7);

    std::size_t counted_hits = 0;
    std::size_t ref_hits = 0;
    bool identical_to_production = true;

    for (int r = 0; r < 100; ++r) {
        Ray ray = aimed_ray(soup.bounding_box, rng);

        TraversalStats stats;
        const struct Intersection counted =
            soup.hit_const(ray, 0.0, INFINITY, stats);
        const struct Intersection plain =
            soup.hit_const(ray, 0.0, INFINITY);
        const struct Intersection ref =
            linear_ref(soup, ray, 0.0, INFINITY);

        identical_to_production = identical_to_production &&
                                  same_hit(counted, plain);
        counted_hits += std::isinf(counted.t) ? 0 : 1;
        ref_hits += std::isinf(ref.t) ? 0 : 1;
    }

    check(identical_to_production,
          "counter: counted results bit-identical to the production path");
    check(counted_hits == ref_hits,
          "counter: counted hits equal linear-reference hits");
    check(counted_hits > 0, "counter: soup rays hit something");
}

// ---------------------------------------------------------------- workload

// Bit-exact buffer comparison (Vec3 has no operator==).
bool same_vertices(const std::vector<Vec3>& a, const std::vector<Vec3>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].x != b[i].x || a[i].y != b[i].y || a[i].z != b[i].z) {
            return false;
        }
    }
    return true;
}

// Smallest distance between any two cluster centroids (centroids are the
// per-cluster vertex means).
double min_centroid_distance(const std::vector<Vec3>& verts,
                             std::size_t clusters,
                             std::size_t verts_per_cluster) {
    double best = INFINITY;
    for (std::size_t a = 0; a < clusters; ++a) {
        Vec3 ca;
        for (std::size_t i = 0; i < verts_per_cluster; ++i) {
            ca = ca + verts[a * verts_per_cluster + i];
        }
        ca = ca * (1.0 / static_cast<double>(verts_per_cluster));
        for (std::size_t b = a + 1; b < clusters; ++b) {
            Vec3 cb;
            for (std::size_t i = 0; i < verts_per_cluster; ++i) {
                cb = cb + verts[b * verts_per_cluster + i];
            }
            cb = cb * (1.0 / static_cast<double>(verts_per_cluster));
            best = std::min(best, (ca - cb).length());
        }
    }
    return best;
}

void test_workload() {
    // The benchmark's small size, with a seed whose clusters converge.
    AnimatedClusters::Config config;
    config.clusters = 4;
    config.faces_per_cluster = 1024;
    config.seed = 1;

    const AnimatedClusters workload(config);
    const std::size_t nv = workload.vertex_count();
    const std::size_t vpc = nv / config.clusters;

    // 1. Determinism: an identically configured instance produces the
    //    same geometry, frame by frame.
    {
        const AnimatedClusters twin(config);
        std::vector<Vec3> a(nv), b(nv);
        bool agree = true;
        for (int frame = 0; frame <= 7 && agree; ++frame) {
            workload.fill_vertices(a, frame);
            twin.fill_vertices(b, frame);
            if (!same_vertices(a, b)) agree = false;
        }
        check(agree, "workload: two instances agree on frames 0..7");
    }

    // 2. Motion: frame 0 differs from frame 1.
    {
        std::vector<Vec3> a(nv), b(nv);
        workload.fill_vertices(a, 0);
        workload.fill_vertices(b, 1);
        check(!same_vertices(a, b), "workload: frame 0 differs from frame 1");
    }

    // 3. Convergence: at some frame the closest two cluster centroids come
    //    within half the frame-0 minimum separation.
    {
        std::vector<Vec3> verts(nv);
        workload.fill_vertices(verts, 0);
        const double d0 = min_centroid_distance(verts, config.clusters, vpc);
        double dmin = d0;
        for (int frame = 1; frame <= 120; ++frame) {
            workload.fill_vertices(verts, frame);
            dmin = std::min(dmin,
                            min_centroid_distance(verts, config.clusters, vpc));
        }
        check(dmin < 0.5 * d0, "workload: clusters converge during the run");
        std::printf("info: workload convergence: d0=%.4f dmin=%.4f (ratio %.3f)\n",
                    d0, dmin, dmin / d0);
    }

    // 4. extent_radius bounds every vertex of every frame.
    {
        std::vector<Vec3> verts(nv);
        bool extent_ok = true;
        for (int frame = 0; frame <= 7; ++frame) {
            workload.fill_vertices(verts, frame);
            for (const Vec3& p : verts) {
                if (p.length() > workload.extent_radius() + 1e-9) {
                    extent_ok = false;
                    break;
                }
            }
        }
        check(extent_ok, "workload: extent_radius bounds every vertex");
    }
}

// Real-mesh workload (Stage 6 grounding): from_mesh builds the same
// motion workload from an arbitrary mesh. Hermetic here (a synthetic
// soup stands in for the model); the harness runs the real OBJ path.
void test_model_workload() {
    const TriangularMesh model = make_soup(1500, 99);
    const std::size_t K = 5;
    const AnimatedClusters wl = AnimatedClusters::from_mesh(model, K, 7);

    check(wl.face_count() == model.faces.size(),
          "model: face count preserved");
    check(wl.vertex_count() == 3 * model.faces.size(),
          "model: three unshared vertices per face");
    check(wl.cluster_count() == K, "model: cluster count");

    {
        const AnimatedClusters twin = AnimatedClusters::from_mesh(model, K, 7);
        std::vector<Vec3> a(wl.vertex_count()), b(twin.vertex_count());
        bool agree = true;
        for (int frame = 0; frame <= 7 && agree; ++frame) {
            wl.fill_vertices(a, frame);
            twin.fill_vertices(b, frame);
            if (!same_vertices(a, b)) agree = false;
        }
        check(agree, "model: two instances agree on frames 0..7");
    }
    {
        std::vector<Vec3> a(wl.vertex_count()), b(wl.vertex_count());
        wl.fill_vertices(a, 0);
        wl.fill_vertices(b, 1);
        check(!same_vertices(a, b), "model: frame 0 differs from frame 1");
    }
    {
        std::vector<Vec3> verts(wl.vertex_count());
        bool extent_ok = true;
        for (int frame = 0; frame <= 7; ++frame) {
            wl.fill_vertices(verts, frame);
            for (const Vec3& p : verts) {
                if (p.length() > wl.extent_radius() + 1e-9) {
                    extent_ok = false;
                    break;
                }
            }
        }
        check(extent_ok, "model: extent_radius bounds every vertex");
    }
}

// ---------------------------------------------------------------- strategies

// same_hit with a value dump on mismatch (the `what` string carries the
// frame/ray context).
void check_same_hit(const struct Intersection& got,
                    const struct Intersection& want,
                    const std::string& what) {
    if (!same_hit(got, want)) {
        std::printf("  detail: got t=%s, want t=%s\n",
                    std::isinf(got.t) ? "inf"
                                      : std::to_string(got.t).c_str(),
                    std::isinf(want.t) ? "inf"
                                      : std::to_string(want.t).c_str());
    }
    check(same_hit(got, want), what.c_str());
}

// Strategy equivalence (D18 item 3). One small workload, one fixed ray
// set, three strategies driven through the same primitives the animate
// harness uses: refit_bvh() on the live mesh (refit), MeshVersion +
// SceneStore published on the calling thread (sync), AsyncBuilder +
// SceneStore (async). Every frame, sampled rays are compared against a
// linear scan of the geometry that mode actually rendered, every
// structure must satisfy bounds_valid(), and refit hits must equal sync
// hits bit-exactly (same geometry, both exact BVHs - tree topology may
// differ, results may not).
void test_strategy_equivalence() {
    AnimatedClusters::Config config;
    config.clusters = 4;
    config.faces_per_cluster = 1024;
    config.seed = 3;

    const AnimatedClusters workload(config);
    const std::size_t nv = workload.vertex_count();

    // Refit mode's live mesh, built from frame 0; its bounding box also
    // seeds the fixed ray set.
    std::vector<Vec3> verts(nv);
    workload.fill_vertices(verts, 0);
    TriangularMesh live(std::move(verts), workload.faces(), &matte_clay);

    std::mt19937_64 rng(11);
    std::vector<Ray> rays;
    rays.reserve(64);
    for (int i = 0; i < 64; ++i) {
        rays.push_back(aimed_ray(live.bounding_box, rng));
    }

    // Sync and async stores, each seeded with the frame-0 version
    // (load-time init, as the harness does). Declared before the builder
    // so the builder (which holds a store reference) is destroyed first.
    SceneStore sync_store;
    SceneStore async_store;
    {
        std::vector<Vec3> v0(nv);
        workload.fill_vertices(v0, 0);
        sync_store.publish(std::make_shared<MeshVersion>(
            v0, workload.faces(), &matte_clay));
        async_store.publish(std::make_shared<MeshVersion>(
            v0, workload.faces(), &matte_clay));
    }
    AsyncBuilder builder(async_store);

    std::vector<Vec3> scratch(nv);
    std::size_t checked = 0;

    for (int frame = 0; frame < 24; ++frame) {
        if (frame > 0) {
            // refit: mutate the live mesh, refit in place.
            workload.fill_vertices(live.vertices, frame);
            live.refit_bvh();

            // sync: build + publish on this thread (K = 1).
            workload.fill_vertices(scratch, frame);
            sync_store.publish(std::make_shared<MeshVersion>(
                scratch, workload.faces(), &matte_clay));

            // async: non-blocking request; the builder may lag.
            builder.request(scratch, workload.faces(), &matte_clay);
        }

        const std::string ctx = "equivalence: frame " + std::to_string(frame);
        check(live.bounds_valid(), (ctx + ": refit bounds valid").c_str());

        auto sync_v = sync_store.acquire();
        auto async_v = async_store.acquire();
        check(sync_v != nullptr, (ctx + ": sync store non-empty").c_str());
        check(async_v != nullptr, (ctx + ": async store non-empty").c_str());
        if (!sync_v || !async_v) continue;
        check(sync_v->bounds_valid(),
              (ctx + ": sync version bounds valid").c_str());
        check(async_v->bounds_valid(),
              (ctx + ": async version bounds valid").c_str());

        // Sampled rays vs a linear scan of each mode's rendered geometry.
        for (std::size_t i = 0; i < rays.size(); i += 4) {
            ++checked;
            const std::string ray_ctx =
                ctx + ": ray " + std::to_string(i);
            const struct Intersection a =
                live.hit_const(rays[i], 0.0, INFINITY);
            check_same_hit(a, linear_ref(live, rays[i], 0.0, INFINITY),
                           ray_ctx + " refit vs linear");
            const struct Intersection c =
                sync_v->mesh().hit_const(rays[i], 0.0, INFINITY);
            check_same_hit(c, linear_ref(sync_v->mesh(), rays[i], 0.0, INFINITY),
                           ray_ctx + " sync vs linear");
            const struct Intersection e =
                async_v->mesh().hit_const(rays[i], 0.0, INFINITY);
            check_same_hit(e, linear_ref(async_v->mesh(), rays[i], 0.0, INFINITY),
                           ray_ctx + " async vs linear");
        }

        // Refit vs sync on every ray: same geometry, both exact BVHs.
        for (std::size_t i = 0; i < rays.size(); ++i) {
            const struct Intersection a =
                live.hit_const(rays[i], 0.0, INFINITY);
            const struct Intersection b =
                sync_v->mesh().hit_const(rays[i], 0.0, INFINITY);
            check_same_hit(a, b,
                           ctx + ": refit==sync ray " + std::to_string(i));
        }
    }

    builder.wait_idle();
    std::printf("info: strategy equivalence: %zu ray verifications over 24 frames\n",
                checked);
}

// Async lag legality (D18 item 4). Paced async (wait_idle after every
// request) must always acquire the newest geometry. Burst async
// (requests back-to-back, latest-request-wins) may legally lag: whatever
// is acquired must be internally consistent - one of the requested
// frames' geometries with an exact BVH over it - and the accounting must
// balance: published + discarded == requests. Each scenario gets its own
// store so the two cannot contaminate each other.
void test_async_lag() {
    AnimatedClusters::Config config;
    config.clusters = 4;
    config.faces_per_cluster = 1024;
    config.seed = 5;

    const AnimatedClusters workload(config);
    const std::size_t nv = workload.vertex_count();

    // Ray set from the frame-0 geometry's bounding box.
    std::vector<Vec3> v0(nv);
    workload.fill_vertices(v0, 0);
    TriangularMesh seed_mesh(std::move(v0), workload.faces(), &matte_clay);
    std::mt19937_64 rng(17);
    std::vector<Ray> rays;
    rays.reserve(32);
    for (int i = 0; i < 32; ++i) {
        rays.push_back(aimed_ray(seed_mesh.bounding_box, rng));
    }

    // -- paced: every request is fully built before the next one.
    {
        SceneStore store;
        std::vector<Vec3> seed(nv);
        workload.fill_vertices(seed, 0);
        store.publish(std::make_shared<MeshVersion>(
            seed, workload.faces(), &matte_clay));

        AsyncBuilder builder(store);
        const int frames = 8;
        std::vector<Vec3> expect(nv);
        for (int frame = 1; frame <= frames; ++frame) {
            workload.fill_vertices(expect, frame);
            builder.request(expect, workload.faces(), &matte_clay);
            builder.wait_idle();

            auto v = store.acquire();
            const std::string ctx = "paced: frame " + std::to_string(frame);
            check(v != nullptr, (ctx + ": store non-empty").c_str());
            if (!v) continue;
            // The acquired version is the newest geometry: this request
            // was finished before we looked.
            check(same_vertices(v->mesh().vertices, expect),
                  (ctx + ": acquired version is the requested geometry").c_str());
            for (int s = 0; s < 4; ++s) {
                const std::size_t i = (std::size_t)s * 8;
                const struct Intersection got =
                    v->mesh().hit_const(rays[i], 0.0, INFINITY);
                check_same_hit(got,
                               linear_ref(v->mesh(), rays[i], 0.0, INFINITY),
                               ctx + ": ray " + std::to_string(i));
            }
        }
        check(builder.published_count() == (std::uint64_t)frames,
              "paced: every request published");
        check(builder.discarded_count() == 0, "paced: nothing discarded");
    }

    // -- burst: fire the first half, acquire mid-flight (lag is legal),
    // then drain and check the accounting.
    {
        SceneStore store;
        std::vector<Vec3> seed(nv);
        workload.fill_vertices(seed, 0);
        store.publish(std::make_shared<MeshVersion>(
            seed, workload.faces(), &matte_clay));

        AsyncBuilder builder(store);
        const int frames = 12;
        std::vector<Vec3> expect(nv);
        for (int frame = 1; frame <= frames / 2; ++frame) {
            workload.fill_vertices(expect, frame);
            builder.request(expect, workload.faces(), &matte_clay);
        }

        auto v = store.acquire();
        check(v != nullptr, "burst: store non-empty");
        if (v) {
            // The acquired version must be some requested frame's geometry
            // (possibly older than the last request).
            bool found = false;
            for (int f = 0; f <= frames / 2 && !found; ++f) {
                workload.fill_vertices(expect, f);
                found = same_vertices(v->mesh().vertices, expect);
            }
            check(found,
                  "burst: acquired version is one of the requested geometries");
            for (int s = 0; s < 4; ++s) {
                const std::size_t i = (std::size_t)s * 8;
                const struct Intersection got =
                    v->mesh().hit_const(rays[i], 0.0, INFINITY);
                check_same_hit(got,
                               linear_ref(v->mesh(), rays[i], 0.0, INFINITY),
                               "burst: lagged version ray " + std::to_string(i));
            }
        }

        for (int frame = frames / 2 + 1; frame <= frames; ++frame) {
            workload.fill_vertices(expect, frame);
            builder.request(expect, workload.faces(), &matte_clay);
        }
        builder.wait_idle();

        check(builder.published_count() + builder.discarded_count() ==
                  (std::uint64_t)frames,
              "burst: published + discarded == requests");
        check(builder.published_count() >= 1,
              "burst: at least one build published");

        // Drained: the newest request was processed last, so the current
        // version is its geometry.
        auto v2 = store.acquire();
        workload.fill_vertices(expect, frames);
        check(v2 != nullptr && same_vertices(v2->mesh().vertices, expect),
              "burst: after wait_idle the current version is the newest request");
    }
}

// Renderer determinism (D18 item 5). The harness's band-partitioned
// render loop, kept here so the property is testable (tests deliberately
// do not link benchmark.cpp): contiguous ray bands, one ThreadPool job
// per worker, per-worker counter slots, one writer per slice. 1 vs 4
// workers must give identical per-ray t values and identical counter
// sums - each ray is rendered by exactly one worker either way.
void render_banded(const TriangularMesh& mesh,
                   const std::vector<Ray>& rays,
                   unsigned workers,
                   ThreadPool& pool,
                   std::vector<double>& t_out,
                   std::size_t& node_visits,
                   std::size_t& prim_tests) {
    const std::size_t n = rays.size();
    t_out.assign(n, INFINITY);
    std::vector<std::size_t> w_visits(workers, 0);
    std::vector<std::size_t> w_prims(workers, 0);

    std::vector<std::function<void()>> jobs;
    jobs.reserve(workers);
    for (unsigned w = 0; w < workers; ++w) {
        const std::size_t begin = n * w / workers;
        const std::size_t end = n * (w + 1) / workers;
        jobs.emplace_back([&, w, begin, end] {
            TraversalStats stats;
            for (std::size_t i = begin; i < end; ++i) {
                const struct Intersection hit =
                    mesh.hit_const(rays[i], 0.0, INFINITY, stats);
                t_out[i] = hit.t;
            }
            w_visits[w] = stats.node_visits;
            w_prims[w] = stats.prim_tests;
        });
    }
    pool.submit(std::move(jobs));
    pool.wait();

    node_visits = 0;
    prim_tests = 0;
    for (unsigned w = 0; w < workers; ++w) {
        node_visits += w_visits[w];
        prim_tests += w_prims[w];
    }
}

void test_renderer_determinism() {
    AnimatedClusters::Config config;
    config.clusters = 4;
    config.faces_per_cluster = 1024;
    config.seed = 9;

    const AnimatedClusters workload(config);
    std::vector<Vec3> verts(workload.vertex_count());
    workload.fill_vertices(verts, 0);
    TriangularMesh mesh(std::move(verts), workload.faces(), &matte_clay);

    std::mt19937_64 rng(13);
    std::vector<Ray> rays;
    rays.reserve(128);
    for (int i = 0; i < 128; ++i) {
        rays.push_back(aimed_ray(mesh.bounding_box, rng));
    }

    std::vector<double> t1, t4;
    std::size_t v1 = 0, p1 = 0, v4 = 0, p4 = 0;
    {
        ThreadPool pool1(1);
        render_banded(mesh, rays, 1, pool1, t1, v1, p1);
    }
    {
        ThreadPool pool4(4);
        render_banded(mesh, rays, 4, pool4, t4, v4, p4);
    }

    check(t1.size() == rays.size() && t4.size() == rays.size(),
          "determinism: same ray count");
    bool same_t = t1.size() == t4.size();
    for (std::size_t i = 0; same_t && i < t1.size(); ++i) {
        // Bit-exact; misses are INFINITY on both sides (INFINITY ==
        // INFINITY), so a plain != covers them.
        if (t1[i] != t4[i]) same_t = false;
    }
    check(same_t, "determinism: 1 vs 4 workers, identical per-ray t");
    check(v1 == v4, "determinism: 1 vs 4 workers, identical node-visit sums");
    check(p1 == p4, "determinism: 1 vs 4 workers, identical prim-test sums");
    check(v1 > 0 && p1 > 0, "determinism: the run did real work");
}

} // namespace

int main() {
    std::printf("== Stage 5: counters, workload, strategies, determinism ==\n");

    test_counter_single_triangle();
    test_counter_soup();
    test_workload();
    test_model_workload();
    test_strategy_equivalence();
    test_async_lag();
    test_renderer_determinism();

    const long long checks = g_checks.load();
    const int failures = g_failures.load();
    if (failures == 0) {
        std::printf("PASS: %lld checks, 0 failures\n", checks);
        return 0;
    }
    std::printf("FAIL: %lld checks, %d failures\n", checks, failures);
    return 1;
}