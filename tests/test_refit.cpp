// tests/test_refit.cpp
//
// Refit validation suite (concurrent BVH project).
//
// Step 1: smoke tests for the minimal ThreadPool (FIFO execution,
// exception propagation, clean shutdown).
//
// Step 2: sequential refit_bvh() validation over a soup x leaf-size
// matrix with three in-place mutations (whole-mesh translate,
// cluster-local jitter, non-rigid half-vertex scale):
//   - bounds_valid() must pass after every refit,
//   - mesh.hit() must match the independent linear-scan reference,
//     including finite shadow-ray intervals (catches over-tight bounds
//     culling valid hits),
//   - a refit mesh and a freshly rebuilt clone of the same mutated
//     geometry must give identical hits on random rays (tree shapes may
//     differ; geometry and tie-breaks do not).
//
// Step 3: the barrier-based parallel refit (refit_bvh_barrier) runs the
// same full suite at worker counts {1, 2, 4, 8, 32}; node and prim bounds
// are compared bit-exactly against the sequential refit of the same
// mutated geometry (both paths call one refit_node() and AABB unions are
// exact min/max, so no tolerance is needed).
//
// Step 4: the atomic-arrival-counter refit (refit_bvh_atomic) runs the
// same full Step 2/3 suite at worker counts {1, 2, 4, 8, 32}, plus a
// repeated-refit stress (alternating mutations across pool sizes {1, 4,
// 16}: the arrival counters are call-local, so a lost reset would show
// up as invalid or non-bit-identical bounds) and a two-thread overlap
// race against the process-wide refit guard. Whether a given race
// attempt actually overlaps is not deterministic, so the race asserts
// correctness only and prints the completed/refused counts as info;
// ThreadSanitizer is what catches a real ordering bug.
//
// The ray-comparison harness (linear_ref / compare / aimed_ray) is copied
// from tests/test_mesh_bvh.cpp rather than shared, so the verified
// Stage 1 test stays untouched.
//
// Build and run: make test

#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "concurrent/thread_pool.h"
#include "surfaces/mesh.h"
#include "materials.h"

namespace {

constexpr double PI = 3.14159265358979323846;

long long g_checks = 0;
int g_failures = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        std::printf("FAIL [%s]\n", what);
        ++g_failures;
    }
}

// ------------------------------------------------------------------ pool

void test_pool_runs_jobs() {
    const unsigned n_workers = 4;
    const int n_jobs = 1000;

    std::atomic<int> counter{0};
    {
        ThreadPool pool(n_workers);

        std::vector<std::function<void()>> batch;
        batch.reserve(n_jobs);
        for (int i = 0; i < n_jobs; ++i) {
            batch.push_back([&counter] { counter.fetch_add(1); });
        }
        pool.submit(std::move(batch));
        pool.wait();

        check(counter.load() == n_jobs, "1000 jobs all ran exactly once");
        check(pool.worker_count() == n_workers, "worker count matches");
    } // destructor drains and joins here; reaching the next line proves it
    check(true, "destructor joined cleanly");
}

void test_pool_exception_propagation() {
    ThreadPool pool(2);

    std::atomic<int> counter{0};
    std::vector<std::function<void()>> batch = {
        [&counter] { counter.fetch_add(1); },
        [] { throw std::runtime_error("boom"); },
        [&counter] { counter.fetch_add(1); },
    };
    pool.submit(std::move(batch));

    bool threw = false;
    std::string message;
    try {
        pool.wait();
    } catch (const std::runtime_error& e) {
        threw = true;
        message = e.what();
    }
    check(threw, "wait() propagates the worker exception");
    check(message == "boom", "exception message preserved");

    // The throwing job must not have killed the workers: the job queued
    // after it still ran.
    check(counter.load() == 2, "workers kept draining after the failure");

    // The exception is delivered once; the pool stays reusable.
    std::atomic<int> second{0};
    pool.submit(std::vector<std::function<void()>>{
        [&second] { second.fetch_add(1); },
        [&second] { second.fetch_add(1); },
    });
    bool rethrew = false;
    try {
        pool.wait();
    } catch (...) {
        rethrew = true;
    }
    check(!rethrew, "second wait() does not rethrow the old exception");
    check(second.load() == 2, "pool reusable after an exception");
}

// ------------------------------------------------------- reference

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
             const struct Intersection& a,
             const struct Intersection& b) {
    ++g_checks;
    const bool a_miss = std::isinf(a.t);
    const bool b_miss = std::isinf(b.t);

    if (a_miss != b_miss) {
        std::printf("FAIL [%s]: miss mismatch (a t=%.17g, b t=%.17g)\n",
                    what, a.t, b.t);
        ++g_failures;
        return;
    }
    if (a_miss) return; // both miss; mat/normal are indeterminate

    // t and material must match bit-exactly. The normal gets a tiny
    // tolerance: face_normal() is the same expression in both paths, but
    // when it is inlined into differently-shaped loops GCC may contract its
    // mul+add into FMA in one translation unit and not the other
    // (-ffp-contract=fast is context-dependent), shifting a component by a
    // few ulps (~1e-16). Any real face-selection error differs by orders of
    // magnitude more than this tolerance, so it still catches every bug it
    // is meant to catch.
    const bool normal_ok =
        std::fabs(a.normal[0] - b.normal[0]) <= 1e-12 &&
        std::fabs(a.normal[1] - b.normal[1]) <= 1e-12 &&
        std::fabs(a.normal[2] - b.normal[2]) <= 1e-12;

    if (a.t != b.t || a.mat != b.mat || !normal_ok) {
        std::printf("FAIL [%s]: hit mismatch\n"
                    "  a: t=%.17g n=(%.17g, %.17g, %.17g)\n"
                    "  b: t=%.17g n=(%.17g, %.17g, %.17g)\n",
                    what,
                    a.t, a.normal[0], a.normal[1], a.normal[2],
                    b.t, b.normal[0], b.normal[1], b.normal[2]);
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
// Every face gets its own three vertices, so a contiguous vertex range is
// a face-aligned cluster.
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

// ---------------------------------------------------------------- mutations

// Rigid translation of the whole mesh.
void mutate_translate(TriangularMesh& mesh, const Vec3& delta) {
    for (Vec3& v : mesh.vertices) v = v + delta;
}

// Cluster-local jitter: displace a contiguous vertex range (roughly a
// quarter of the mesh, from n/4 to n/2) by small random amounts.
void mutate_jitter(TriangularMesh& mesh, std::mt19937_64& rng) {
    std::uniform_real_distribution<double> u(-0.15, 0.15);
    const std::size_t n = mesh.vertices.size();
    for (std::size_t i = n / 4; i < n / 2; ++i) {
        mesh.vertices[i] = mesh.vertices[i] + Vec3(u(rng), u(rng), u(rng));
    }
}

// Non-rigid: scale half the vertices about their own centroid by 1.7x.
// This changes the spatial relationships between clusters (the Stage 5
// workload requirement), unlike a rigid translate.
void mutate_scale_half(TriangularMesh& mesh) {
    const std::size_t n = mesh.vertices.size();
    if (n < 2) return;
    const std::size_t half = n / 2;

    Vec3 c;
    for (std::size_t i = 0; i < half; ++i) c = c + mesh.vertices[i];
    c = c / (double)half;

    const double s = 1.7;
    for (std::size_t i = 0; i < half; ++i) {
        mesh.vertices[i] = c + (mesh.vertices[i] - c) * s;
    }
}

// ------------------------------------------------------------ refit tests

void check_valid(const char* label, const TriangularMesh& mesh) {
    ++g_checks;
    if (!mesh.bounds_valid()) {
        std::printf("FAIL [%s]: bounds_valid() failed after refit\n", label);
        ++g_failures;
    }
}

// AABB::extend is an exact componentwise min/max (no floating-point
// arithmetic) and every refit variant calls the same refit_node() in one
// translation unit, so parallel and sequential bounds must be
// bit-identical. Compare with ==, no tolerance.
bool same_box(const AABB& a, const AABB& b) {
    return a.minv.x == b.minv.x && a.minv.y == b.minv.y && a.minv.z == b.minv.z &&
           a.maxv.x == b.maxv.x && a.maxv.y == b.maxv.y && a.maxv.z == b.maxv.z;
}

void compare_bounds_bitexact(const char* label,
                             const TriangularMesh& parallel,
                             const TriangularMesh& sequential) {
    ++g_checks;

    if (parallel.bvh_node_count() != sequential.bvh_node_count()) {
        std::printf("FAIL [%s]: node count differs from sequential refit\n", label);
        ++g_failures;
        return;
    }

    const std::vector<TriangularMesh::TriNode>& pn = parallel.bvh_nodes();
    const std::vector<TriangularMesh::TriNode>& sn = sequential.bvh_nodes();
    for (std::size_t i = 0; i < pn.size(); ++i) {
        if (!same_box(pn[i].bounds, sn[i].bounds)) {
            std::printf("FAIL [%s]: node %zu bounds differ from sequential refit\n",
                        label, i);
            ++g_failures;
            return;
        }
    }

    const std::vector<TriangularMesh::TriPrim>& pp = parallel.bvh_prims();
    const std::vector<TriangularMesh::TriPrim>& sp = sequential.bvh_prims();
    for (std::size_t j = 0; j < pp.size(); ++j) {
        if (!same_box(pp[j].bounds, sp[j].bounds)) {
            std::printf("FAIL [%s]: prim %zu bounds differ from sequential refit\n",
                        label, j);
            ++g_failures;
            return;
        }
    }
}

// On the same mutated geometry, hits from the refit mesh and a freshly
// rebuilt clone must be identical on random rays. Tree shapes may differ;
// geometry and tie-breaks (lowest face index wins) do not.
void test_refit_vs_rebuild(const char* label,
                           TriangularMesh& mesh,
                           std::size_t leaf,
                           std::size_t rays,
                           unsigned seed) {
    TriangularMesh clone = mesh; // the mesh must stay copyable
    clone.rebuild_bvh(leaf);

    AABB box;
    if (!mesh.get_bounds(box)) return;

    std::mt19937_64 rng(seed);
    for (std::size_t r = 0; r < rays; ++r) {
        Ray ray = (r % 4 == 3) ? random_ray(rng) : aimed_ray(box, rng);

        double t0 = 0.0;
        double t1 = INFINITY;
        if (r % 5 == 4) {
            t0 = 2.0;
            t1 = 8.0;
        }

        char what[192];
        std::snprintf(what, sizeof(what), "%s vs-rebuild ray=%zu", label, r);
        compare(what, mesh.hit(ray, t0, t1), clone.hit(ray, t0, t1));
    }
}

// One mutation case: build, rebuild with the given leaf size, mutate,
// refit, then validate bounds, ray hits, and refit-vs-rebuild equivalence.
void run_refit_case(std::size_t n,
                    std::size_t leaf,
                    const char* mutation,
                    unsigned build_seed,
                    void (*mutate)(TriangularMesh&, std::mt19937_64&)) {
    TriangularMesh mesh = make_soup(n, build_seed);
    mesh.rebuild_bvh(leaf);

    std::mt19937_64 rng(build_seed + 1);
    mutate(mesh, rng);
    mesh.refit_bvh();

    char label[192];
    std::snprintf(label, sizeof(label), "soup n=%zu leaf=%zu %s", n, leaf, mutation);
    check_valid(label, mesh);

    const std::size_t rays = n >= 1000 ? 150 : 300;
    run_ray_suite(label, mesh, rays, 42u + (unsigned)(n * 100 + leaf));
    test_refit_vs_rebuild(label, mesh, leaf, rays, 7u + (unsigned)(n * 10 + leaf));
}

// Mutation wrappers with a fixed argument, so they fit the function-pointer
// shape above.
void mutate_translate_case(TriangularMesh& mesh, std::mt19937_64&) {
    mutate_translate(mesh, Vec3(3.7, -2.1, 5.3));
}

void mutate_jitter_case(TriangularMesh& mesh, std::mt19937_64& rng) {
    mutate_jitter(mesh, rng);
}

void mutate_scale_case(TriangularMesh& mesh, std::mt19937_64&) {
    mutate_scale_half(mesh);
}

void test_refit_soups() {
    const std::size_t sizes[] = {1, 2, 5, 64, 1000, 5000};
    const std::size_t leaves[] = {1, 4, 64};

    for (std::size_t n : sizes) {
        for (std::size_t leaf : leaves) {
            run_refit_case(n, leaf, "translate", 1000u + (unsigned)(n * 10 + leaf),
                           mutate_translate_case);
            run_refit_case(n, leaf, "jitter", 2000u + (unsigned)(n * 10 + leaf),
                           mutate_jitter_case);
            run_refit_case(n, leaf, "scale-half", 3000u + (unsigned)(n * 10 + leaf),
                           mutate_scale_case);
        }
    }
}

// One mutation case under the barrier refit: the full Step 2 validation
// (valid bounds, ray agreement with the linear reference, refit-vs-rebuild
// equivalence) plus bit-identical bounds against the sequential refit of
// the same mutated geometry.
void run_refit_barrier_case(std::size_t n,
                            std::size_t leaf,
                            const char* mutation,
                            unsigned build_seed,
                            ThreadPool& pool,
                            void (*mutate)(TriangularMesh&, std::mt19937_64&)) {
    TriangularMesh mesh = make_soup(n, build_seed);
    mesh.rebuild_bvh(leaf);

    std::mt19937_64 rng(build_seed + 1);
    mutate(mesh, rng);
    mesh.refit_bvh_barrier(pool);

    char label[224];
    std::snprintf(label, sizeof(label), "soup n=%zu leaf=%zu barrier(w=%zu) %s",
                  n, leaf, pool.worker_count(), mutation);
    check_valid(label, mesh);

    const std::size_t rays = n >= 1000 ? 150 : 300;
    run_ray_suite(label, mesh, rays, 42u + (unsigned)(n * 100 + leaf));
    test_refit_vs_rebuild(label, mesh, leaf, rays, 7u + (unsigned)(n * 10 + leaf));

    // Same geometry, refit sequentially: bounds must be bit-identical.
    // The copy happens after the barrier refit; refit derives every bound
    // from the current vertices, so the carried-over bounds never matter.
    TriangularMesh sequential = mesh;
    sequential.refit_bvh();
    compare_bounds_bitexact(label, mesh, sequential);
}

void test_refit_barrier_soups() {
    const std::size_t sizes[] = {1, 2, 5, 64, 1000, 5000};
    const std::size_t leaves[] = {1, 4, 64};
    const unsigned workers[] = {1, 2, 4, 8, 32};

    for (unsigned w : workers) {
        ThreadPool pool(w); // joins cleanly at the end of each scope
        for (std::size_t n : sizes) {
            for (std::size_t leaf : leaves) {
                run_refit_barrier_case(n, leaf, "translate",
                                       1000u + (unsigned)(n * 10 + leaf),
                                       pool, mutate_translate_case);
                run_refit_barrier_case(n, leaf, "jitter",
                                       2000u + (unsigned)(n * 10 + leaf),
                                       pool, mutate_jitter_case);
                run_refit_barrier_case(n, leaf, "scale-half",
                                       3000u + (unsigned)(n * 10 + leaf),
                                       pool, mutate_scale_case);
            }
        }
    }
}

// One mutation case under the atomic-arrival refit: the same full
// validation as run_refit_barrier_case (valid bounds, ray agreement with
// the linear reference, refit-vs-rebuild equivalence) plus bit-identical
// bounds against the sequential refit of the same mutated geometry.
void run_refit_atomic_case(std::size_t n,
                           std::size_t leaf,
                           const char* mutation,
                           unsigned build_seed,
                           ThreadPool& pool,
                           void (*mutate)(TriangularMesh&, std::mt19937_64&)) {
    TriangularMesh mesh = make_soup(n, build_seed);
    mesh.rebuild_bvh(leaf);

    std::mt19937_64 rng(build_seed + 1);
    mutate(mesh, rng);
    mesh.refit_bvh_atomic(pool);

    char label[224];
    std::snprintf(label, sizeof(label), "soup n=%zu leaf=%zu atomic(w=%zu) %s",
                  n, leaf, pool.worker_count(), mutation);
    check_valid(label, mesh);

    const std::size_t rays = n >= 1000 ? 150 : 300;
    run_ray_suite(label, mesh, rays, 42u + (unsigned)(n * 100 + leaf));
    test_refit_vs_rebuild(label, mesh, leaf, rays, 7u + (unsigned)(n * 10 + leaf));

    // Same geometry, refit sequentially: bounds must be bit-identical.
    TriangularMesh sequential = mesh;
    sequential.refit_bvh();
    compare_bounds_bitexact(label, mesh, sequential);
}

void test_refit_atomic_soups() {
    const std::size_t sizes[] = {1, 2, 5, 64, 1000, 5000};
    const std::size_t leaves[] = {1, 4, 64};
    const unsigned workers[] = {1, 2, 4, 8, 32};

    for (unsigned w : workers) {
        ThreadPool pool(w); // joins cleanly at the end of each scope
        for (std::size_t n : sizes) {
            for (std::size_t leaf : leaves) {
                run_refit_atomic_case(n, leaf, "translate",
                                      1000u + (unsigned)(n * 10 + leaf),
                                      pool, mutate_translate_case);
                run_refit_atomic_case(n, leaf, "jitter",
                                      2000u + (unsigned)(n * 10 + leaf),
                                      pool, mutate_jitter_case);
                run_refit_atomic_case(n, leaf, "scale-half",
                                      3000u + (unsigned)(n * 10 + leaf),
                                      pool, mutate_scale_case);
            }
        }
    }
}

// Repeated refits with alternating mutations across pool sizes: the
// arrival counters are call-local, so every refit must start from a
// clean state. A lost reset or a stuck counter would show up as invalid
// or non-bit-identical bounds on a later iteration.
void test_atomic_refit_stress() {
    const unsigned workers[] = {1, 4, 16};

    for (unsigned w : workers) {
        ThreadPool pool(w);
        TriangularMesh mesh = make_soup(1000, 4242u);
        mesh.rebuild_bvh(4);

        std::mt19937_64 rng(99u);
        for (int it = 0; it < 80; ++it) {
            switch (it % 3) {
                case 0:
                    mutate_translate(mesh, Vec3(0.3, -0.2, 0.1));
                    break;
                case 1:
                    mutate_jitter(mesh, rng);
                    break;
                case 2:
                    mutate_scale_half(mesh);
                    break;
            }
            mesh.refit_bvh_atomic(pool);

            char label[128];
            std::snprintf(label, sizeof(label), "stress atomic(w=%u) it=%d", w, it);
            check_valid(label, mesh);

            TriangularMesh sequential = mesh;
            sequential.refit_bvh();
            compare_bounds_bitexact(label, mesh, sequential);
        }
    }
}

// Two threads call refit_bvh_atomic on the same mesh in a loop. The
// process-wide guard lets one refit run at a time; a second concurrent
// entry throws. Geometry never changes during the race, so every
// completed refit leaves valid bounds and the final state must be
// bit-identical to a sequential refit. Whether a given attempt overlaps
// is not deterministic, so the throw count is printed as information;
// the assertions are the invariant ones (every attempt either completed
// or was refused, and the bounds are correct at the end).
void test_atomic_overlap_race() {
    constexpr int k_iters = 100;

    TriangularMesh mesh = make_soup(2000, 777u);
    mesh.rebuild_bvh(4);

    std::atomic<int> completed{0};
    std::atomic<int> refused{0};

    ThreadPool pool(2);
    auto runner = [&] {
        for (int it = 0; it < k_iters; ++it) {
            try {
                mesh.refit_bvh_atomic(pool);
                completed.fetch_add(1, std::memory_order_relaxed);
            }
            catch (const std::runtime_error&) {
                refused.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::yield(); // don't hot-spin while a refit runs
            }
        }
    };

    std::thread a(runner);
    std::thread b(runner);
    a.join();
    b.join();

    check(completed.load() + refused.load() == 2 * k_iters,
          "race: every refit attempt either completed or was refused");

    check_valid("race: bounds valid after concurrent refits", mesh);
    TriangularMesh sequential = mesh;
    sequential.refit_bvh();
    compare_bounds_bitexact("race: bounds bit-identical after concurrent refits",
                            mesh, sequential);

    std::printf("info: overlap race -> %d completed, %d refused\n",
                completed.load(), refused.load());
}

void test_empty_refit() {
    TriangularMesh empty(std::vector<Vec3>{}, std::vector<TriangularFace>{},
                         &matte_clay);

    check(empty.bvh_node_count() == 0, "empty mesh: no BVH nodes");

    empty.refit_bvh(); // no-op, must not crash
    check(empty.bounds_valid(), "empty mesh: bounds_valid() is vacuously true");

    {
        ThreadPool pool(2);
        empty.refit_bvh_barrier(pool); // no-op, must not crash
        check(empty.bvh_node_count() == 0, "empty mesh: barrier refit is a no-op");
        check(empty.bounds_valid(), "empty mesh: still valid after barrier refit");

        empty.refit_bvh_atomic(pool); // no-op, must not crash
        check(empty.bvh_node_count() == 0, "empty mesh: atomic refit is a no-op");
        check(empty.bounds_valid(), "empty mesh: still valid after atomic refit");
    }

    Vec3 o(0.0, 0.0, -5.0);
    Vec3 d(0.0, 0.0, 1.0);
    Ray ray(o, d);
    struct Intersection h = empty.hit(ray, 0.0, INFINITY);
    check(std::isinf(h.t), "empty mesh: still a miss");
}

} // namespace

int main() {
    test_pool_runs_jobs();
    test_pool_exception_propagation();
    test_refit_soups();
    test_refit_barrier_soups();
    test_refit_atomic_soups();
    test_atomic_refit_stress();
    test_atomic_overlap_race();
    test_empty_refit();

    std::printf("%s: %lld checks, %d failures\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}