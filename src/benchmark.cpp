// benchmark.cpp - refit timing harness
//
// Measures how long each refit variant takes to restore the triangle-level
// BVH after the geometry has moved: the sequential refit_bvh(), the
// barrier-based refit_bvh_barrier(), and the atomic-arrival
// refit_bvh_atomic(), across differing worker counts {1, 2, 4, 8, 16, 32}.
//
// Methodology
//   * Every timed refit is preceded by a small random jitter of all
//     vertices (+/- 0.1% of the bounding-box diagonal), which forces the
//     bounds to be recomputed.
//   * Computes fifteeen reps for each mesh, variant, and worker count combo (after two warmups).
//   * Each (mesh, variant, worker count) combination gets two warmup
//     refits, then --reps timed ones (default 15). Record minimum and mean.
//
// Meshes
//   * We use a sample obj file (assets/objects/snowden_bust.obj ~26K faces),
//   and then some sample random meshes ('soups').
//
// Output
//   stdout: one CSV row per timed refit,
//       mesh,faces,nodes,variant,workers,rep,duration_us
//
// Usage:  ./build/benchmark [--reps N]
//
// Build with `make benchmark`.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "cameras/perspective.h"
#include "concurrent/animated_clusters.h"
#include "concurrent/async_builder.h"
#include "concurrent/mesh_version.h"
#include "concurrent/scene_store.h"
#include "concurrent/thread_pool.h"
#include "imageio.h"
#include "materials.h"
#include "surfaces/mesh.h"

namespace {

// ----- configuration -----

constexpr unsigned kDefaultReps = 15;
constexpr unsigned kWarmups = 2;
const unsigned kWorkerCounts[] = {1, 2, 4, 8, 16, 32};
constexpr std::size_t kNumWorkerCounts =
    sizeof(kWorkerCounts) / sizeof(kWorkerCounts[0]);

// Jitter magnitude as a fraction of the bounding-box diagonal
constexpr double kJitterFraction = 1e-3;

enum class Variant { Sequential, Rebuild, Barrier, Atomic };

const char* variant_name(Variant v) {
    switch (v) {
        case Variant::Sequential: return "sequential";
        case Variant::Rebuild:    return "rebuild";
        case Variant::Barrier:    return "barrier";
        case Variant::Atomic:     return "atomic";
    }
    return "?";
}

// ----- meshes -----

struct MeshPlan {
    const char* name;
    const char* obj_path; // nullptr means to use a synthetic soup
    std::size_t soup_faces;
    unsigned seed; // fixed geometry + jitter RNG seed
};

const MeshPlan kMeshes[] = {
    {"snowden_bust", "assets/objects/snowden_bust.obj", 0, 42u},
    {"soup_64k", nullptr, 65536, 1064u},
    {"soup_256k", nullptr, 262144, 1256u},
};

// Random triangle soup"
// - three  unshared vertices per face, uniform in [-1, 1]^3.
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

// ----- measurement helpers -----

// Jitter every vertex by a small random offset (not timed)
void jitter_vertices(TriangularMesh& mesh, std::mt19937_64& rng) {
    const Vec3 lo = mesh.bounding_box.minv;
    const Vec3 hi = mesh.bounding_box.maxv;
    const double m = kJitterFraction * (hi - lo).length();
    std::uniform_real_distribution<double> u(-m, m);
    for (Vec3& v : mesh.vertices) {
        v = v + Vec3(u(rng), u(rng), u(rng));
    }
}

template <typename Fn>
double time_oneshot(Fn&& fn) {
    const auto t0 = std::chrono::steady_clock::now();
    fn();
    const auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::micro>(t1 - t0).count();
}

struct RepStats {
    double min_us = 0.0;
    double mean_us = 0.0;
};

RepStats summarize(const std::vector<double>& samples) {
    RepStats s;
    s.min_us = *std::min_element(samples.begin(), samples.end());
    double sum = 0.0;
    for (double t : samples) {
        sum += t;
    }
    s.mean_us = sum / static_cast<double>(samples.size());
    return s;
}

std::size_t count_leaves(const std::vector<TriangularMesh::TriNode>& nodes) {
    std::size_t n = 0;
    for (const auto& node : nodes) {
        n += node.is_leaf() ? 1 : 0;
    }
    return n;
}

// Depth of the tree rooted at i (leaves are depth 1). Recursion should be fine here
// because of how shallow the trees are.
std::size_t tree_depth(const std::vector<TriangularMesh::TriNode>& nodes,
                       std::size_t i) {
    const auto& node = nodes[i];
    if (node.is_leaf()) {
        return 1;
    }
    return 1 + std::max(tree_depth(nodes, node.left),
                        tree_depth(nodes, node.right));
}

// ----- one (mesh, variant, workers) measurement run -----

struct SummaryRow {
    Variant variant;
    unsigned workers;
    double min_us;
    double mean_us;
};

void run_variant(const char* mesh_name,
                 std::size_t faces,
                 std::size_t nodes,
                 TriangularMesh& mesh,
                 Variant variant,
                 unsigned workers,
                 ThreadPool* pool,
                 unsigned reps,
                 std::mt19937_64& rng,
                 std::vector<SummaryRow>& out) {
    auto refit = [&] {
        switch (variant) {
            case Variant::Sequential: mesh.refit_bvh(); break;
            case Variant::Rebuild:    mesh.rebuild_bvh(); break;
            case Variant::Barrier:    mesh.refit_bvh_barrier(*pool); break;
            case Variant::Atomic:     mesh.refit_bvh_atomic(*pool); break;
        }
    };

    for (unsigned i = 0; i < kWarmups; ++i) {
        jitter_vertices(mesh, rng);
        refit();
    }

    std::vector<double> samples;
    samples.reserve(reps);
    for (unsigned rep = 0; rep < reps; ++rep) {
        jitter_vertices(mesh, rng);
        const double us = time_oneshot(refit);
        samples.push_back(us);
        std::printf("%s,%zu,%zu,%s,%u,%u,%.3f\n",
                    mesh_name, faces, nodes, variant_name(variant),
                    workers, rep, us);
        std::fflush(stdout); // keep `2>&1 | tee` live
    }

    const RepStats s = summarize(samples);
    out.push_back({variant, workers, s.min_us, s.mean_us});
}

// ----- one mesh, all variants -----

void benchmark_mesh(const MeshPlan& plan, unsigned reps) {
    std::unique_ptr<TriangularMesh> mesh;
    if (plan.obj_path != nullptr) {
        try {
            mesh = std::make_unique<TriangularMesh>(plan.obj_path, &matte_clay);
        }
        catch (const std::exception& e) {
            std::fprintf(stderr, "skipping %s: %s\n", plan.name, e.what());
            return;
        }
    }
    else {
        mesh = std::make_unique<TriangularMesh>(
            make_soup(plan.soup_faces, plan.seed));
    }

    const std::size_t faces = mesh->faces.size();
    const std::size_t nodes = mesh->bvh_node_count();
    const std::vector<TriangularMesh::TriNode>& tri = mesh->bvh_nodes();
    const std::size_t leaves = count_leaves(tri);
    const std::size_t depth = nodes != 0 ? tree_depth(tri, 0) : 0;

    std::fprintf(stderr,
                 "%s: faces=%zu nodes=%zu leaves=%zu depth=%zu "
                 "prims_per_leaf=%.1f\n",
                 plan.name, faces, nodes, leaves, depth,
                 leaves != 0 ? static_cast<double>(faces) / leaves : 0.0);

    std::mt19937_64 rng(plan.seed);

    std::vector<SummaryRow> rows;
    rows.reserve(2 + 2 * kNumWorkerCounts);

    // Sequential baseline first: (we use the minimum here as the speedup baseline)
    run_variant(plan.name, faces, nodes, *mesh, Variant::Sequential, 0,
                nullptr, reps, rng, rows);

    // Periodic synchronous rebuild baseline
    run_variant(plan.name, faces, nodes, *mesh, Variant::Rebuild, 0,
                nullptr, reps, rng, rows);

    for (unsigned w : kWorkerCounts) {
        ThreadPool pool(w);
        run_variant(plan.name, faces, nodes, *mesh, Variant::Barrier, w,
                    &pool, reps, rng, rows);
        run_variant(plan.name, faces, nodes, *mesh, Variant::Atomic, w,
                    &pool, reps, rng, rows);
    }

    // Per-mesh summary to stderr.
    const double seq_min = rows.front().min_us;
    std::fprintf(stderr, "\n%-10s %-7s %12s %12s %9s\n",
                 "variant", "workers", "min_us", "mean_us", "speedup");
    for (const SummaryRow& r : rows) {
        std::fprintf(stderr, "%-10s %-7u %12.1f %12.1f %8.2fx\n",
                     variant_name(r.variant), r.workers, r.min_us,
                     r.mean_us, seq_min / r.min_us);
    }

    // Atomic overhead: atomic min minus barrier min at the same worker
    // count. 
    // delta is the counter/synchronization cost.
    double lo = std::numeric_limits<double>::max();
    double hi = 0.0;
    for (const SummaryRow& a : rows) {
        if (a.variant != Variant::Atomic) {
            continue;
        }
        for (const SummaryRow& b : rows) {
            if (b.variant == Variant::Barrier && b.workers == a.workers) {
                const double d = a.min_us - b.min_us;
                lo = std::min(lo, d);
                hi = std::max(hi, d);
                break;
            }
        }
    }
    if (lo <= hi) {
        std::fprintf(stderr,
                     "atomic overhead vs barrier (min delta): %.1f .. %.1f us\n",
                     lo, hi);
    }

    // Sanity check: a final refit should leave valid bounds.
    jitter_vertices(*mesh, rng);
    mesh->refit_bvh();
    std::fprintf(stderr, "bounds_valid after final refit: %s\n",
                 mesh->bounds_valid() ? "yes" : "NO");
    std::fprintf(stderr, "\n");
}

// ----- CLI -----

void print_usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s [--reps N]\n"
                 "  --reps N   timed refits per (mesh, variant, workers);\n"
                 "             default %u, plus %u warmups each\n"
                 "CSV rows go to stdout (redirect to a file); tree info,\n"
                 "summary and checks go to stderr. Run from the repo root.\n",
                 prog, kDefaultReps, kWarmups);
}

// ===== Stage 5: animated workload (animate subcommand) =====
//
// Three rebuild strategies - refit-only, periodic synchronous rebuild,
// asynchronous rebuild - run over one shared animated workload, camera,
// and ray set, recording per-frame traversal quality against frames since
// the structure was last rebuilt (PHASE5_PLAN.md D13-D16).

constexpr double kPi = 3.14159265358979323846;
constexpr double kAnimateFov = 55.0;   // degrees
constexpr double kCameraMargin = 1.0;  // tuned empirically (hit fraction)

enum class Mode { Refit, Sync, Async };

const char* mode_name(Mode m) {
    switch (m) {
        case Mode::Refit: return "refit";
        case Mode::Sync:  return "sync";
        case Mode::Async: return "async";
    }
    return "?";
}

struct SizeConfig {
    const char* name;
    std::size_t clusters;
    std::size_t faces_per_cluster;
};

const SizeConfig kAnimateSizes[] = {
    {"small",  4, 1024},
    {"medium", 8, 4096},
    {"large",  16, 8192},
};

struct AnimateOptions {
    std::vector<const SizeConfig*> sizes;
    std::vector<Mode> modes;
    int frames = 120;
    unsigned render_workers = 4;
    unsigned rays = 64;           // N x N pixel grid
    unsigned seed = 20261209;
    unsigned rebuild_period = 1;  // K
    unsigned verify_every = 64;   // 0 disables verification
};

// One rendered frame's measurements (collected for the summary).
struct FrameRecord {
    double update_us = 0.0;
    double render_us = 0.0;
    std::size_t node_visits = 0;
    std::size_t prim_tests = 0;
    std::size_t hits = 0;
    std::size_t verify_checked = 0;
    std::size_t verify_failures = 0;
    std::uint64_t version_id = 0;
    std::size_t topology_age = 0;
};

// ----- verification reference (independent of the BVH) -----

// Linear scan over every face. Closest hit within (t0, t1); on equal t the
// lowest face index wins (strict < while scanning in index order).
struct Intersection linear_ref(const TriangularMesh& mesh, const Ray& ray,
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

// Same hit/miss, same t and material? Normals get the established 1e-12
// FMA-contraction tolerance (see tests/test_concurrent.cpp).
bool same_hit(const struct Intersection& a, const struct Intersection& b) {
    if (std::isinf(a.t) || std::isinf(b.t)) {
        return std::isinf(a.t) == std::isinf(b.t);
    }
    return a.t == b.t && a.mat == b.mat &&
        std::fabs(a.normal[0] - b.normal[0]) <= 1e-12 &&
        std::fabs(a.normal[1] - b.normal[1]) <= 1e-12 &&
        std::fabs(a.normal[2] - b.normal[2]) <= 1e-12;
}

double percentile_sorted(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double idx = p * static_cast<double>(v.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(idx);
    const std::size_t hi = std::min(lo + 1, v.size() - 1);
    const double frac = idx - static_cast<double>(lo);
    return v[lo] * (1.0 - frac) + v[hi] * frac;
}

// ----- render loop (D14) -----

// Render the fixed ray set against one mesh, partitioning pixel rows into
// render_workers contiguous ThreadPool jobs. Each worker accumulates its
// own counter sums and writes only its own output slice (one writer per
// slice; no atomics, no contention). Determinism is by construction: each
// ray is rendered by exactly one worker regardless of the worker count.
void render_frame(const TriangularMesh& mesh,
                  const std::vector<Ray>& rays,
                  unsigned rays_per_side,
                  unsigned render_workers,
                  ThreadPool& pool,
                  std::vector<double>& t_per_ray,
                  std::size_t& node_visits,
                  std::size_t& prim_tests,
                  std::size_t& hits) {
    const std::size_t n_rays = rays.size();
    t_per_ray.assign(n_rays, INFINITY);
    node_visits = 0;
    prim_tests = 0;
    hits = 0;

    const std::size_t H = rays_per_side;
    std::vector<std::size_t> w_visits(render_workers, 0);
    std::vector<std::size_t> w_prims(render_workers, 0);
    std::vector<std::size_t> w_hits(render_workers, 0);

    std::vector<std::function<void()>> jobs;
    jobs.reserve(render_workers);
    for (unsigned w = 0; w < render_workers; ++w) {
        const std::size_t y_begin = H * w / render_workers;
        const std::size_t y_end = H * (w + 1) / render_workers;
        jobs.emplace_back([&, w, y_begin, y_end] {
            TraversalStats stats; // hit_const accumulates into it
            std::size_t band_hits = 0;
            for (std::size_t y = y_begin; y < y_end; ++y) {
                for (unsigned x = 0; x < rays_per_side; ++x) {
                    const std::size_t idx = y * rays_per_side + x;
                    const struct Intersection hit =
                        mesh.hit_const(rays[idx], 0.0, INFINITY, stats);
                    t_per_ray[idx] = hit.t;
                    if (!std::isinf(hit.t)) ++band_hits;
                }
            }
            w_visits[w] = stats.node_visits;
            w_prims[w] = stats.prim_tests;
            w_hits[w] = band_hits;
        });
    }
    pool.submit(std::move(jobs));
    pool.wait();

    for (unsigned w = 0; w < render_workers; ++w) {
        node_visits += w_visits[w];
        prim_tests += w_prims[w];
        hits += w_hits[w];
    }
}

// Verification (D15): sampled rays against a linear scan of the geometry
// the frame actually rendered. Returns the mismatch count; checked
// receives the number of rays sampled.
std::size_t verify_frame(const TriangularMesh& mesh,
                         const std::vector<Ray>& rays,
                         unsigned verify_every,
                         std::size_t& checked) {
    checked = 0;
    if (verify_every == 0) return 0;
    std::size_t failures = 0;
    for (std::size_t i = 0; i < rays.size(); i += verify_every) {
        const struct Intersection bvh = mesh.hit_const(rays[i], 0.0, INFINITY);
        const struct Intersection ref = linear_ref(mesh, rays[i], 0.0, INFINITY);
        ++checked;
        if (!same_hit(bvh, ref)) ++failures;
    }
    return failures;
}

// ----- summary (D16) -----

void print_animate_summary(const SizeConfig& size, Mode mode,
                           const AnimateOptions& opt,
                           const std::vector<FrameRecord>& records,
                           const AsyncBuilder* builder,
                           double extent_radius, double cam_d) {
    if (records.empty()) return;

    const std::size_t n_rays = (std::size_t)opt.rays * opt.rays;
    const std::size_t n_frames = records.size();

    std::vector<double> upd, rnd, tot;
    std::size_t total_hits = 0, vchecked = 0, vfail = 0;
    for (const FrameRecord& r : records) {
        upd.push_back(r.update_us);
        rnd.push_back(r.render_us);
        tot.push_back(r.update_us + r.render_us);
        total_hits += r.hits;
        vchecked += r.verify_checked;
        vfail += r.verify_failures;
    }

    auto mean = [](const std::vector<double>& v) {
        double s = 0.0;
        for (double x : v) s += x;
        return v.empty() ? 0.0 : s / static_cast<double>(v.size());
    };

    std::fprintf(stderr, "\n=== animate summary: mode=%s size=%s ===\n",
                 mode_name(mode), size.name);
    std::fprintf(stderr,
                 "config: clusters=%zu faces_per_cluster=%zu rays=%ux%u "
                 "workers=%u frames=%zu K=%u verify_every=%u seed=%u\n",
                 size.clusters, size.faces_per_cluster, opt.rays, opt.rays,
                 opt.render_workers, n_frames, opt.rebuild_period,
                 opt.verify_every, opt.seed);
    std::fprintf(stderr, "camera: d=%.3f extent_radius=%.3f fov=%.0f\n",
                 cam_d, extent_radius, kAnimateFov);

    std::fprintf(stderr, "update_us: mean=%.1f median=%.1f p95=%.1f p99=%.1f\n",
                 mean(upd), percentile_sorted(upd, 0.5),
                 percentile_sorted(upd, 0.95), percentile_sorted(upd, 0.99));
    std::fprintf(stderr, "render_us: mean=%.1f median=%.1f p95=%.1f p99=%.1f\n",
                 mean(rnd), percentile_sorted(rnd, 0.5),
                 percentile_sorted(rnd, 0.95), percentile_sorted(rnd, 0.99));
    std::fprintf(stderr, "total_us:  mean=%.1f median=%.1f p95=%.1f p99=%.1f\n",
                 mean(tot), percentile_sorted(tot, 0.5),
                 percentile_sorted(tot, 0.95), percentile_sorted(tot, 0.99));

    // Traversal quality: node_visits/ray and prim_tests/ray over the first
    // 10 vs the last 10 frames (fresh vs stale) plus run min/max.
    const std::size_t tail = std::min<std::size_t>(10, n_frames);
    std::vector<double> nv_all, pt_all;
    nv_all.reserve(n_frames);
    pt_all.reserve(n_frames);
    for (const FrameRecord& r : records) {
        nv_all.push_back(static_cast<double>(r.node_visits) / n_rays);
        pt_all.push_back(static_cast<double>(r.prim_tests) / n_rays);
    }
    double nv_first = 0.0, pt_first = 0.0, nv_last = 0.0, pt_last = 0.0;
    for (std::size_t i = 0; i < tail; ++i) {
        nv_first += nv_all[i];
        pt_first += pt_all[i];
        nv_last += nv_all[n_frames - 1 - i];
        pt_last += pt_all[n_frames - 1 - i];
    }
    const double inv_tail = 1.0 / static_cast<double>(tail);
    nv_first *= inv_tail; pt_first *= inv_tail;
    nv_last *= inv_tail;  pt_last *= inv_tail;

    std::fprintf(stderr,
                 "node_visits/ray: first10=%.2f last10=%.2f min=%.2f max=%.2f\n",
                 nv_first, nv_last,
                 *std::min_element(nv_all.begin(), nv_all.end()),
                 *std::max_element(nv_all.begin(), nv_all.end()));
    std::fprintf(stderr,
                 "prim_tests/ray:  first10=%.2f last10=%.2f min=%.2f max=%.2f\n",
                 pt_first, pt_last,
                 *std::min_element(pt_all.begin(), pt_all.end()),
                 *std::max_element(pt_all.begin(), pt_all.end()));

    std::fprintf(stderr, "hit_fraction=%.3f (%zu hits / %zu ray-frames)\n",
                 static_cast<double>(total_hits) /
                     (static_cast<double>(n_frames) * n_rays),
                 total_hits, n_frames * n_rays);
    std::fprintf(stderr, "verify: %zu checked, %zu failures\n", vchecked, vfail);

    if (builder != nullptr) {
        std::fprintf(stderr, "async builder: published=%llu discarded=%llu\n",
                     static_cast<unsigned long long>(builder->published_count()),
                     static_cast<unsigned long long>(builder->discarded_count()));
    }
    std::fflush(stderr);
}

// ----- one (size, mode) run -----

void run_animate_mode(const SizeConfig& size, Mode mode,
                      const AnimateOptions& opt) {
    using clock = std::chrono::steady_clock;
    auto us = [](clock::time_point a, clock::time_point b) {
        return std::chrono::duration<double, std::micro>(b - a).count();
    };

    Material* mat = &matte_clay;

    // Workload, camera, and the fixed ray set for this run.
    AnimatedClusters::Config wl;
    wl.clusters = size.clusters;
    wl.faces_per_cluster = size.faces_per_cluster;
    wl.seed = opt.seed;
    AnimatedClusters workload(wl);

    const std::size_t nv = workload.vertex_count();
    const std::size_t n_rays = (std::size_t)opt.rays * opt.rays;

    // Camera: eye=(0,-d,0), look at the origin, up=(0,0,1) gives u=+x,
    // v=+z, view direction +y. d fits the extent sphere in the view cone.
    const double fov_half = kAnimateFov * kPi / 360.0;
    const double cam_d =
        workload.extent_radius() / std::sin(fov_half) * kCameraMargin;
    PerspectiveCam cam(Vec3(0.0, -cam_d, 0.0), Vec3(0.0, 0.0, 0.0),
                       1.0, kAnimateFov);

    std::vector<Ray> rays;
    rays.reserve(n_rays);
    for (unsigned y = 0; y < opt.rays; ++y) {
        for (unsigned x = 0; x < opt.rays; ++x) {
            rays.push_back(cam.generate_ray(x, y, opt.rays, opt.rays));
        }
    }

    // Mode-specific state.
    std::unique_ptr<TriangularMesh> live_mesh;          // refit
    SceneStore store;                                   // sync/async
    std::unique_ptr<AsyncBuilder> builder;              // async
    std::vector<Vec3> scratch(nv);                      // snapshot buffer

    if (mode == Mode::Refit) {
        std::vector<Vec3> verts0(nv);
        workload.fill_vertices(verts0, 0);
        live_mesh = std::make_unique<TriangularMesh>(
            std::move(verts0), workload.faces(), mat);
    } else {
        // Load-time init (untimed): publish a frame-0 version so frame 0
        // has something to render.
        std::vector<Vec3> verts0(nv);
        workload.fill_vertices(verts0, 0);
        store.publish(std::make_shared<MeshVersion>(
            std::move(verts0), workload.faces(), mat));
        if (mode == Mode::Async) {
            builder = std::make_unique<AsyncBuilder>(store);
        }
    }

    ThreadPool pool(opt.render_workers);

    std::vector<FrameRecord> records;
    records.reserve((std::size_t)opt.frames);

    // Sentinel, not store.current_id(): the load-time version just became
    // current, so the first age sample must reset to 0 (D16: sync ages
    // cycle 0..K-1; initializing to the current id would age the first
    // cycle by one). Version ids start at 1, so 0 never matches a real id.
    std::uint64_t last_id = 0;
    std::size_t topology_age = 0;
    std::vector<double> t_per_ray(n_rays);

    for (int frame = 0; frame < opt.frames; ++frame) {
        // ----- update phase (timed) -----
        const auto t_u0 = clock::now();
        if (frame > 0) {
            if (mode == Mode::Refit) {
                workload.fill_vertices(live_mesh->vertices, frame);
                live_mesh->refit_bvh();
            } else if (mode == Mode::Sync) {
                if (frame % opt.rebuild_period == 0) {
                    workload.fill_vertices(scratch, frame);
                    store.publish(std::make_shared<MeshVersion>(
                        scratch, workload.faces(), mat));
                }
            } else { // Async: non-blocking request; latest-request-wins.
                if (frame % opt.rebuild_period == 0) {
                    workload.fill_vertices(scratch, frame);
                    builder->request(scratch, workload.faces(), mat);
                }
            }
        }
        const double update_us = us(t_u0, clock::now());

        // ----- topology age (D16) -----
        if (mode != Mode::Refit) {
            const std::uint64_t cur_id = store.current_id();
            if (cur_id != last_id) {
                topology_age = 0;
                last_id = cur_id;
            } else {
                ++topology_age;
            }
        } else {
            topology_age = 0; // refit re-tightens every frame
        }

        // ----- render phase (timed) -----
        std::shared_ptr<const MeshVersion> held; // sync/async, held all frame
        const TriangularMesh* target = nullptr;
        if (mode == Mode::Refit) {
            target = live_mesh.get();
        } else {
            held = store.acquire(); // acquire once, hold for the whole frame
            if (!held) {
                std::fprintf(stderr, "animate: empty store at frame %d\n", frame);
                break;
            }
            target = &held->mesh();
        }

        const auto t_r0 = clock::now();
        std::size_t node_visits = 0, prim_tests = 0, hits = 0;
        render_frame(*target, rays, opt.rays, opt.render_workers, pool,
                     t_per_ray, node_visits, prim_tests, hits);
        const double render_us = us(t_r0, clock::now());

        // ----- verify (D15) -----
        std::size_t v_checked = 0;
        const std::size_t v_fail =
            verify_frame(*target, rays, opt.verify_every, v_checked);

        // ----- record + CSV row -----
        FrameRecord rec;
        rec.update_us = update_us;
        rec.render_us = render_us;
        rec.node_visits = node_visits;
        rec.prim_tests = prim_tests;
        rec.hits = hits;
        rec.verify_checked = v_checked;
        rec.verify_failures = v_fail;
        rec.version_id = (mode == Mode::Refit) ? 0 : held->id;
        rec.topology_age = topology_age;
        records.push_back(rec);

        std::printf("%s,%s,%d,%llu,%zu,%.3f,%.3f,%zu,%zu,%zu,%zu,%zu,%zu\n",
                    mode_name(mode), size.name, frame,
                    static_cast<unsigned long long>(rec.version_id),
                    topology_age, update_us, render_us, n_rays,
                    node_visits, prim_tests, hits, v_checked, v_fail);
        std::fflush(stdout);
    }

    print_animate_summary(size, mode, opt, records, builder.get(),
                          workload.extent_radius(), cam_d);
}

// ----- animate CLI (D17) -----

void print_animate_usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s animate [options]\n"
                 "  --size small|medium|large|all   default all\n"
                 "  --frames N                      default 120\n"
                 "  --modes refit,sync,async|all    default all\n"
                 "  --render-workers W              default 4 (1 = sequential)\n"
                 "  --rays N                        default 64 (N x N grid)\n"
                 "  --seed S                        default 20261209\n"
                 "  --rebuild-period K              default 1\n"
                 "  --verify-every N                default 64 (0 disables)\n"
                 "CSV rows go to stdout (redirect to a file); summaries and\n"
                 "checks go to stderr. Run from the repo root.\n",
                 prog);
}

const SizeConfig* find_size(const std::string& name) {
    for (const SizeConfig& s : kAnimateSizes) {
        if (name == s.name) return &s;
    }
    return nullptr;
}

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(cur);
    return out;
}

bool parse_animate_options(int argc, char** argv, AnimateOptions& opt) {
    // Defaults: every size, every mode.
    for (const SizeConfig& s : kAnimateSizes) opt.sizes.push_back(&s);
    opt.modes = {Mode::Refit, Mode::Sync, Mode::Async};

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_animate_usage(argv[0]);
            std::exit(0);
        } else if (arg == "--size" && i + 1 < argc) {
            const std::string v = argv[++i];
            opt.sizes.clear();
            if (v == "all") {
                for (const SizeConfig& s : kAnimateSizes) opt.sizes.push_back(&s);
            } else {
                for (const std::string& part : split_csv(v)) {
                    const SizeConfig* s = find_size(part);
                    if (s == nullptr) {
                        std::fprintf(stderr, "unknown size: %s\n", part.c_str());
                        return false;
                    }
                    opt.sizes.push_back(s);
                }
            }
        } else if (arg == "--modes" && i + 1 < argc) {
            const std::string v = argv[++i];
            opt.modes.clear();
            if (v == "all") {
                opt.modes = {Mode::Refit, Mode::Sync, Mode::Async};
            } else {
                for (const std::string& part : split_csv(v)) {
                    if (part == "refit") opt.modes.push_back(Mode::Refit);
                    else if (part == "sync") opt.modes.push_back(Mode::Sync);
                    else if (part == "async") opt.modes.push_back(Mode::Async);
                    else {
                        std::fprintf(stderr, "unknown mode: %s\n", part.c_str());
                        return false;
                    }
                }
            }
        } else if (arg == "--frames" && i + 1 < argc) {
            opt.frames = static_cast<int>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--render-workers" && i + 1 < argc) {
            opt.render_workers = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--rays" && i + 1 < argc) {
            opt.rays = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--seed" && i + 1 < argc) {
            opt.seed = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--rebuild-period" && i + 1 < argc) {
            opt.rebuild_period = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--verify-every" && i + 1 < argc) {
            opt.verify_every = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else {
            std::fprintf(stderr, "unknown or incomplete argument: %s\n", argv[i]);
            print_animate_usage(argv[0]);
            return false;
        }
    }

    if (opt.frames < 1) {
        std::fprintf(stderr, "--frames must be >= 1\n");
        return false;
    }
    if (opt.render_workers < 1) {
        std::fprintf(stderr, "--render-workers must be >= 1\n");
        return false;
    }
    if (opt.rays < 1) {
        std::fprintf(stderr, "--rays must be >= 1\n");
        return false;
    }
    if (opt.rebuild_period < 1) {
        std::fprintf(stderr, "--rebuild-period must be >= 1\n");
        return false;
    }
    if (opt.sizes.empty() || opt.modes.empty()) {
        std::fprintf(stderr, "no sizes or modes selected\n");
        return false;
    }
    return true;
}

int animate_main(int argc, char** argv) {
    AnimateOptions opt;
    if (!parse_animate_options(argc, argv, opt)) {
        return 2;
    }

    std::fprintf(stderr,
                 "animate: frames=%d rays=%ux%u workers=%u K=%u "
                 "verify_every=%u seed=%u sizes=%zu modes=%zu\n",
                 opt.frames, opt.rays, opt.rays, opt.render_workers,
                 opt.rebuild_period, opt.verify_every, opt.seed,
                 opt.sizes.size(), opt.modes.size());
    std::fprintf(stderr,
                 "CSV: mode,size,frame,version_id,topology_age,update_us,"
                 "render_us,rays,node_visits,prim_tests,hits,verify_checked,"
                 "verify_failures\n");

    for (const SizeConfig* size : opt.sizes) {
        for (Mode mode : opt.modes) {
            run_animate_mode(*size, mode, opt);
        }
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    // Subcommand dispatch: `animate` runs the Stage 5 workload harness;
    // no subcommand keeps the refit timing behavior below, unchanged.
    if (argc > 1 && std::strcmp(argv[1], "animate") == 0) {
        return animate_main(argc - 1, argv + 1);
    }

    unsigned reps = kDefaultReps;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--reps") == 0 && i + 1 < argc) {
            const long n = std::strtol(argv[++i], nullptr, 10);
            if (n < 1 || n > 100000) {
                std::fprintf(stderr, "--reps must be in [1, 100000]\n");
                return 2;
            }
            reps = static_cast<unsigned>(n);
        }
        else if (std::strcmp(argv[i], "-h") == 0 ||
                 std::strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        else {
            std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    std::fprintf(stderr, "refit benchmark: reps=%u workers={", reps);
    for (unsigned w : kWorkerCounts) {
        std::fprintf(stderr, "%u,", w);
    }
    std::fprintf(stderr, "}\n\n");

    for (const MeshPlan& plan : kMeshes) {
        benchmark_mesh(plan, reps);
    }

    std::fprintf(stderr, "done\n");
    return 0;
}