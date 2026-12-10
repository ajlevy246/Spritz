// benchmark.cpp - benchmark harnesses for the concurrent BVH project.
//
// Subcommands (each writes CSV rows to stdout; run from the project root).
//
//   (none)     refit timing harness - sequential / rebuild / barrier-based /
//              atomic-arrival refit across worker counts {1,2,4,8,16,32},
//              with a small vertex jitter that forces bound recomputation.
//
//   linear     linear scan vs BVH traversal on a fixed scene.
//              [--rays N --reps R --verify-every N --mesh list]
//
//   scale      render scalability - a fixed frame with varying worker count
//              [--rays N --reps R --workers list --mesh list]
//
//   animate    animated workload comparing the three rebuild strategies: refit-only,
//              synchronous rebuild, and asynchronous rebuild.
//              [--model <obj>] builds the workload from the given mesh (see assets/objects/).
//
//   reclaim    reclamation cost with delayed renderers. 
//              Phases:
//              --phase publish (acquire/publish overhead),
//              --phase destroy (version destruction cost vs size),
//              --phase readers (a publisher and readers that delay their release by D ticks).
//
// Build with `make benchmark`.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h> 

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
    {"koenigsegg", "assets/objects/Koenigsegg.obj", 0, 1066u},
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
    std::string model_path;       // empty: synthetic soup clusters
};

// One rendered frame's measurements (collected for the summary).
struct FrameRecord {
    double update_us = 0.0;
    double render_us = 0.0;
    double release_us = 0.0; // timed drop of the held version (sync/async)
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

    std::vector<double> upd, rnd, tot, rel, frame_tot;
    std::size_t total_hits = 0, vchecked = 0, vfail = 0;
    for (const FrameRecord& r : records) {
        upd.push_back(r.update_us);
        rnd.push_back(r.render_us);
        tot.push_back(r.update_us + r.render_us);
        rel.push_back(r.release_us);
        frame_tot.push_back(r.update_us + r.render_us + r.release_us);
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
                 "config: workload=%s clusters=%zu faces_per_cluster=%zu "
                 "rays=%ux%u workers=%u frames=%zu K=%u verify_every=%u "
                 "seed=%u\n",
                 opt.model_path.empty() ? "soup" : opt.model_path.c_str(),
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
    std::fprintf(stderr,
                 "release_us: mean=%.1f median=%.1f p95=%.1f p99=%.1f\n",
                 mean(rel), percentile_sorted(rel, 0.5),
                 percentile_sorted(rel, 0.95), percentile_sorted(rel, 0.99));
    std::fprintf(stderr,
                 "frame_us (update+render+release): mean=%.1f median=%.1f "
                 "p95=%.1f p99=%.1f\n",
                 mean(frame_tot), percentile_sorted(frame_tot, 0.5),
                 percentile_sorted(frame_tot, 0.95),
                 percentile_sorted(frame_tot, 0.99));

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

    // Workload: synthetic soup clusters, or (Stage 6 grounding) a real mesh
    // split into orbiting clusters. Camera, ray set and frame loop are
    // identical either way.
    std::unique_ptr<TriangularMesh> model;
    std::unique_ptr<AnimatedClusters> workload;
    if (!opt.model_path.empty()) {
        try {
            model = std::make_unique<TriangularMesh>(opt.model_path, mat);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "animate: cannot load model %s: %s\n",
                         opt.model_path.c_str(), e.what());
            return;
        }
        try {
            workload = std::make_unique<AnimatedClusters>(
                AnimatedClusters::from_mesh(*model, size.clusters, opt.seed));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "animate: %s\n", e.what());
            return;
        }
    } else {
        AnimatedClusters::Config wl;
        wl.clusters = size.clusters;
        wl.faces_per_cluster = size.faces_per_cluster;
        wl.seed = opt.seed;
        workload = std::make_unique<AnimatedClusters>(wl);
    }

    const std::size_t nv = workload->vertex_count();
    const std::size_t n_rays = (std::size_t)opt.rays * opt.rays;

    // Camera: eye=(0,-d,0), look at the origin, up=(0,0,1) gives u=+x,
    // v=+z, view direction +y. d fits the extent sphere in the view cone.
    const double fov_half = kAnimateFov * kPi / 360.0;
    const double cam_d =
        workload->extent_radius() / std::sin(fov_half) * kCameraMargin;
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
        workload->fill_vertices(verts0, 0);
        live_mesh = std::make_unique<TriangularMesh>(
            std::move(verts0), workload->faces(), mat);
    } else {
        // Load-time init (untimed): publish a frame-0 version so frame 0
        // has something to render.
        std::vector<Vec3> verts0(nv);
        workload->fill_vertices(verts0, 0);
        store.publish(std::make_shared<MeshVersion>(
            std::move(verts0), workload->faces(), mat));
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
                workload->fill_vertices(live_mesh->vertices, frame);
                live_mesh->refit_bvh();
            } else if (mode == Mode::Sync) {
                if (frame % opt.rebuild_period == 0) {
                    workload->fill_vertices(scratch, frame);
                    store.publish(std::make_shared<MeshVersion>(
                        scratch, workload->faces(), mat));
                }
            } else { // Async: non-blocking request; latest-request-wins.
                if (frame % opt.rebuild_period == 0) {
                    workload->fill_vertices(scratch, frame);
                    builder->request(scratch, workload->faces(), mat);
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

        // ----- release (timed) -----
        // Sync/async: dropping the held handle can run the MeshVersion
        // destructor on this thread when it holds the last reference to the
        // rendered version (e.g. the async builder published a newer one
        // mid-frame). That is the destruction-on-the-releasing-thread cost
        // behind frame-time P99. Refit mode has no versions.
        const std::uint64_t rec_version_id =
            (mode == Mode::Refit) ? 0 : held->id;
        double release_us = 0.0;
        if (mode != Mode::Refit) {
            const auto t_rel0 = clock::now();
            held.reset();
            release_us = us(t_rel0, clock::now());
        }

        // ----- record + CSV row -----
        FrameRecord rec;
        rec.update_us = update_us;
        rec.render_us = render_us;
        rec.release_us = release_us;
        rec.node_visits = node_visits;
        rec.prim_tests = prim_tests;
        rec.hits = hits;
        rec.verify_checked = v_checked;
        rec.verify_failures = v_fail;
        rec.version_id = rec_version_id;
        rec.topology_age = topology_age;
        records.push_back(rec);

        std::printf("%s,%s,%d,%llu,%zu,%.3f,%.3f,%.3f,%zu,%zu,%zu,%zu,%zu,%zu\n",
                    mode_name(mode), size.name, frame,
                    static_cast<unsigned long long>(rec.version_id),
                    topology_age, update_us, render_us, release_us, n_rays,
                    node_visits, prim_tests, hits, v_checked, v_fail);
        std::fflush(stdout);
    }

    print_animate_summary(size, mode, opt, records, builder.get(),
                          workload->extent_radius(), cam_d);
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
                 "  --model <obj>                   build the workload from a\n"
                 "                                  real mesh (Stage 6 grounding)\n"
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
        } else if (arg == "--model" && i + 1 < argc) {
            opt.model_path = argv[++i];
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
                 "render_us,release_us,rays,node_visits,prim_tests,hits,"
                 "verify_checked,verify_failures\n");

    for (const SizeConfig* size : opt.sizes) {
        for (Mode mode : opt.modes) {
            run_animate_mode(*size, mode, opt);
        }
    }
    return 0;
}

// ===== Stage 6 helpers (shared by the linear / scale / reclaim harnesses) =====

// Resident set size in KB, from /proc/self/statm (field 2 = resident
// pages). Returns 0 where /proc is unavailable.
std::size_t rss_kb() {
    std::ifstream f("/proc/self/statm");
    if (!f) return 0;
    std::size_t total_pages = 0, resident_pages = 0;
    if (!(f >> total_pages >> resident_pages)) return 0;
    const long page = sysconf(_SC_PAGESIZE);
    return static_cast<std::size_t>(resident_pages) *
           static_cast<std::size_t>(page) / 1024;
}

// Camera that frames a mesh's bounding sphere, using the animate workload's
// convention (eye on -y from the bbox center, up = +z, kAnimateFov). The
// distance fits the bounding sphere in the fov cone with a margin.
PerspectiveCam frame_camera(const TriangularMesh& mesh, double margin = 1.05) {
    const Vec3 lo = mesh.bounding_box.minv;
    const Vec3 hi = mesh.bounding_box.maxv;
    const Vec3 center = (lo + hi) * 0.5;
    const double radius = 0.5 * (hi - lo).length();
    const double fov_half = kAnimateFov * kPi / 360.0;
    const double d = radius / std::sin(fov_half) * margin;
    return PerspectiveCam(center + Vec3(0.0, -d, 0.0), center, 1.0,
                          kAnimateFov);
}

// A rays_per_side x rays_per_side pixel grid through the camera.
// (PerspectiveCam::generate_ray is a non-const virtual.)
std::vector<Ray> grid_rays(PerspectiveCam& cam, unsigned rays_per_side) {
    std::vector<Ray> rays;
    rays.reserve(static_cast<std::size_t>(rays_per_side) * rays_per_side);
    for (unsigned y = 0; y < rays_per_side; ++y) {
        for (unsigned x = 0; x < rays_per_side; ++x) {
            rays.push_back(cam.generate_ray(static_cast<int>(x),
                                            static_cast<int>(y),
                                            static_cast<int>(rays_per_side),
                                            static_cast<int>(rays_per_side)));
        }
    }
    return rays;
}

// Select meshes: "all" or a comma-separated list of kMeshes names.
// Empty vector + message on an unknown name.
std::vector<const MeshPlan*> select_meshes(const std::string& list) {
    std::vector<const MeshPlan*> out;
    if (list == "all") {
        for (const MeshPlan& p : kMeshes) out.push_back(&p);
        return out;
    }
    for (const std::string& part : split_csv(list)) {
        const MeshPlan* found = nullptr;
        for (const MeshPlan& p : kMeshes) {
            if (part == p.name) found = &p;
        }
        if (found == nullptr) {
            std::fprintf(stderr, "unknown mesh: %s\n", part.c_str());
            return {};
        }
        out.push_back(found);
    }
    return out;
}

// Load a plan's mesh (real OBJ or synthetic soup); nullptr + message on
// failure.
std::unique_ptr<TriangularMesh> load_plan_mesh(const MeshPlan& plan) {
    if (plan.obj_path != nullptr) {
        try {
            return std::make_unique<TriangularMesh>(plan.obj_path, &matte_clay);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "skipping %s: %s\n", plan.name, e.what());
            return nullptr;
        }
    }
    return std::make_unique<TriangularMesh>(
        make_soup(plan.soup_faces, plan.seed));
}

using SteadyClock = std::chrono::steady_clock;

double us_between(SteadyClock::time_point a, SteadyClock::time_point b) {
    return std::chrono::duration<double, std::micro>(b - a).count();
}

struct DistStats {
    double mean = 0.0, p50 = 0.0, p95 = 0.0, p99 = 0.0, max = 0.0;
};

DistStats dist_stats(const std::vector<double>& v) {
    DistStats s;
    if (v.empty()) return s;
    double sum = 0.0;
    for (double x : v) sum += x;
    s.mean = sum / static_cast<double>(v.size());
    s.p50 = percentile_sorted(v, 0.5);
    s.p95 = percentile_sorted(v, 0.95);
    s.p99 = percentile_sorted(v, 0.99);
    s.max = *std::max_element(v.begin(), v.end());
    return s;
}

// ===== Stage 6: linear scan vs BVH (linear subcommand, experiment 1) =====
//
// Both passes are single-threaded on one fixed ray set: the comparison
// isolates the acceleration structure, not thread count. The linear scan
// tests every face for every ray (closest hit; lowest face index wins
// ties, matching linear_ref). Equivalence is checked on sampled rays via
// verify_frame (t/material bit-exact, normals within 1e-12).

struct PassResult {
    double time_us = 0.0;
    std::size_t prim_tests = 0;
    std::size_t node_visits = 0;
    std::size_t hits = 0;
};

PassResult linear_pass(const TriangularMesh& mesh,
                       const std::vector<Ray>& rays) {
    const auto t0 = SteadyClock::now();
    PassResult r;
    for (const Ray& ray : rays) {
        const struct Intersection hit = linear_ref(mesh, ray, 0.0, INFINITY);
        if (!std::isinf(hit.t)) ++r.hits;
    }
    const auto t1 = SteadyClock::now();
    r.time_us = us_between(t0, t1);
    r.prim_tests = rays.size() * mesh.faces.size(); // every face, every ray
    return r;
}

PassResult bvh_pass(const TriangularMesh& mesh, const std::vector<Ray>& rays) {
    const auto t0 = SteadyClock::now();
    PassResult r;
    TraversalStats stats;
    for (const Ray& ray : rays) {
        const struct Intersection hit =
            mesh.hit_const(ray, 0.0, INFINITY, stats);
        if (!std::isinf(hit.t)) ++r.hits;
    }
    const auto t1 = SteadyClock::now();
    r.time_us = us_between(t0, t1);
    r.prim_tests = stats.prim_tests;
    r.node_visits = stats.node_visits;
    return r;
}

struct LinearOptions {
    unsigned rays_per_side = 64;
    unsigned reps = 3;
    unsigned verify_every = 64;
};

void run_linear_mesh(const MeshPlan& plan, const LinearOptions& opt) {
    std::unique_ptr<TriangularMesh> mesh = load_plan_mesh(plan);
    if (mesh == nullptr) return;

    const std::size_t faces = mesh->faces.size();
    const std::size_t nodes = mesh->bvh_node_count();
    PerspectiveCam cam = frame_camera(*mesh);
    const std::vector<Ray> rays = grid_rays(cam, opt.rays_per_side);
    const std::size_t n_rays = rays.size();

    std::fprintf(stderr,
                 "\n=== linear: mesh=%s faces=%zu nodes=%zu rays=%zu ===\n",
                 plan.name, faces, nodes, n_rays);

    // Warmup (untimed): both paths once.
    linear_pass(*mesh, rays);
    bvh_pass(*mesh, rays);

    double lin_sum = 0.0, bvh_sum = 0.0;
    PassResult lin{}, bvh{};
    for (unsigned rep = 0; rep < opt.reps; ++rep) {
        const PassResult lr = linear_pass(*mesh, rays);
        const PassResult br = bvh_pass(*mesh, rays);
        lin_sum += lr.time_us;
        bvh_sum += br.time_us;
        lin = lr;
        bvh = br;
        std::printf("%s,%zu,%zu,linear,%u,%zu,%.3f,%zu,%zu,%zu\n",
                    plan.name, faces, nodes, rep, n_rays, lr.time_us,
                    lr.prim_tests, lr.node_visits, lr.hits);
        std::printf("%s,%zu,%zu,bvh,%u,%zu,%.3f,%zu,%zu,%zu\n",
                    plan.name, faces, nodes, rep, n_rays, br.time_us,
                    br.prim_tests, br.node_visits, br.hits);
        std::fflush(stdout);
    }

    // Equivalence: sampled rays, BVH vs linear reference.
    std::size_t checked = 0;
    const std::size_t vfail =
        verify_frame(*mesh, rays, opt.verify_every, checked);

    const double lin_mean = lin_sum / static_cast<double>(opt.reps);
    const double bvh_mean = bvh_sum / static_cast<double>(opt.reps);
    std::fprintf(stderr,
                 "linear mean=%.1f us   bvh mean=%.1f us   speedup=%.1fx\n",
                 lin_mean, bvh_mean, lin_mean / bvh_mean);
    std::fprintf(stderr,
                 "prim tests/ray: linear=%.0f bvh=%.1f (reduction %.0fx)   "
                 "node visits/ray (bvh)=%.1f\n",
                 static_cast<double>(lin.prim_tests) / n_rays,
                 static_cast<double>(bvh.prim_tests) / n_rays,
                 bvh.prim_tests != 0
                     ? static_cast<double>(lin.prim_tests) / bvh.prim_tests
                     : 0.0,
                 static_cast<double>(bvh.node_visits) / n_rays);
    std::fprintf(stderr, "hits: linear=%zu bvh=%zu (of %zu rays)\n",
                 lin.hits, bvh.hits, n_rays);
    std::fprintf(stderr, "equivalence: %zu sampled rays, %zu failures\n",
                 checked, vfail);
    std::fflush(stderr);
}

void print_linear_usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s linear [options]\n"
                 "  --rays N          per-side pixel grid; default 64\n"
                 "  --reps N          timed passes per method; default 3\n"
                 "                    (plus one warmup of each)\n"
                 "  --verify-every N  sampled-ray equivalence check stride;\n"
                 "                    default 64 (0 disables)\n"
                 "  --mesh list       all | comma-separated kMeshes names\n"
                 "CSV: mesh,faces,nodes,method,rep,rays,time_us,prim_tests,"
                 "node_visits,hits\n",
                 prog);
}

int linear_main(int argc, char** argv) {
    LinearOptions opt;
    std::string mesh_list = "all";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_linear_usage(argv[0]);
            return 0;
        } else if (arg == "--rays" && i + 1 < argc) {
            opt.rays_per_side =
                static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--reps" && i + 1 < argc) {
            opt.reps = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--verify-every" && i + 1 < argc) {
            opt.verify_every =
                static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--mesh" && i + 1 < argc) {
            mesh_list = argv[++i];
        } else {
            std::fprintf(stderr, "unknown or incomplete argument: %s\n",
                         argv[i]);
            print_linear_usage(argv[0]);
            return 2;
        }
    }
    if (opt.rays_per_side < 1 || opt.reps < 1) {
        std::fprintf(stderr, "--rays and --reps must be >= 1\n");
        return 2;
    }
    const std::vector<const MeshPlan*> meshes = select_meshes(mesh_list);
    if (meshes.empty()) return 2;

    std::fprintf(stderr,
                 "linear: rays=%ux%u reps=%u verify_every=%u meshes=%zu\n",
                 opt.rays_per_side, opt.rays_per_side, opt.reps,
                 opt.verify_every, meshes.size());
    std::fprintf(stderr,
                 "CSV: mesh,faces,nodes,method,rep,rays,time_us,prim_tests,"
                 "node_visits,hits\n");
    for (const MeshPlan* plan : meshes) run_linear_mesh(*plan, opt);
    return 0;
}

// ===== Stage 6: render scalability (scale subcommand, experiment 3) =====
//
// One fixed frame per mesh: static geometry, fresh BVH, fixed ray set;
// only the worker count varies. Rows are partitioned across the pool
// exactly as the animate harness does (render_frame), so per-ray results
// are deterministic in the worker count. Speedup is relative to the 1-worker
// mean; efficiency is speedup / workers.

struct ScaleOptions {
    unsigned rays_per_side = 128;
    unsigned reps = 9;
    std::vector<unsigned> workers = {1, 2, 4, 8, 16, 32};
};

struct ScaleRow {
    unsigned workers;
    double mean_us;
    double min_us;
    std::size_t node_visits;
    std::size_t prim_tests;
    std::size_t hits;
};

void run_scale_mesh(const MeshPlan& plan, const ScaleOptions& opt) {
    std::unique_ptr<TriangularMesh> mesh = load_plan_mesh(plan);
    if (mesh == nullptr) return;

    const std::size_t faces = mesh->faces.size();
    const std::size_t nodes = mesh->bvh_node_count();
    PerspectiveCam cam = frame_camera(*mesh);
    const std::vector<Ray> rays = grid_rays(cam, opt.rays_per_side);
    const std::size_t n_rays = rays.size();

    std::fprintf(stderr,
                 "\n=== scale: mesh=%s faces=%zu nodes=%zu rays=%zu reps=%u ===\n",
                 plan.name, faces, nodes, n_rays, opt.reps);

    std::vector<double> t_per_ray(n_rays);
    std::vector<ScaleRow> rows;
    rows.reserve(opt.workers.size());

    for (unsigned w : opt.workers) {
        ThreadPool pool(w);

        // Warmups (untimed).
        std::size_t nv = 0, pt = 0, h = 0;
        for (unsigned i = 0; i < 2; ++i) {
            render_frame(*mesh, rays, opt.rays_per_side, w, pool,
                         t_per_ray, nv, pt, h);
        }

        double sum = 0.0;
        double min_us = std::numeric_limits<double>::max();
        for (unsigned rep = 0; rep < opt.reps; ++rep) {
            const auto t0 = SteadyClock::now();
            render_frame(*mesh, rays, opt.rays_per_side, w, pool,
                         t_per_ray, nv, pt, h);
            const double us = us_between(t0, SteadyClock::now());
            sum += us;
            min_us = std::min(min_us, us);
            std::printf("%s,%zu,%zu,%u,%u,%zu,%.3f,%zu,%zu,%zu\n",
                        plan.name, faces, nodes, w, rep, n_rays, us,
                        nv, pt, h);
            std::fflush(stdout);
        }
        rows.push_back({w, sum / static_cast<double>(opt.reps), min_us,
                        nv, pt, h});
    }

    const double base = rows.front().mean_us; // workers=1 baseline
    std::fprintf(stderr,
                 "%-8s %12s %12s %9s %11s %14s\n",
                 "workers", "mean_us", "min_us", "speedup", "efficiency",
                 "rays/sec");
    for (const ScaleRow& r : rows) {
        const double speedup = base / r.mean_us;
        std::fprintf(stderr, "%-8u %12.1f %12.1f %8.2fx %10.2f %14.0f\n",
                     r.workers, r.mean_us, r.min_us, speedup,
                     speedup / static_cast<double>(r.workers),
                     n_rays / r.mean_us * 1e6);
    }
    std::fprintf(stderr,
                 "traversal (worker-independent): node_visits=%zu "
                 "prim_tests=%zu hits=%zu (node visits/ray=%.1f)\n",
                 rows.back().node_visits, rows.back().prim_tests,
                 rows.back().hits,
                 static_cast<double>(rows.back().node_visits) / n_rays);
    std::fflush(stderr);
}

void print_scale_usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s scale [options]\n"
                 "  --rays N          per-side pixel grid; default 128\n"
                 "  --reps N          timed renders per worker count;\n"
                 "                    default 9 (plus two warmups each)\n"
                 "  --workers list    comma-separated worker counts;\n"
                 "                    default 1,2,4,8,16,32\n"
                 "  --mesh list       all | comma-separated kMeshes names\n"
                 "CSV: mesh,faces,nodes,workers,rep,rays,render_us,"
                 "node_visits,prim_tests,hits\n",
                 prog);
}

int scale_main(int argc, char** argv) {
    ScaleOptions opt;
    std::string mesh_list = "all";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_scale_usage(argv[0]);
            return 0;
        } else if (arg == "--rays" && i + 1 < argc) {
            opt.rays_per_side =
                static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--reps" && i + 1 < argc) {
            opt.reps = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--workers" && i + 1 < argc) {
            opt.workers.clear();
            for (const std::string& part : split_csv(argv[++i])) {
                const unsigned w =
                    static_cast<unsigned>(std::strtol(part.c_str(), nullptr, 10));
                if (w == 0) {
                    std::fprintf(stderr, "--workers entries must be >= 1\n");
                    return 2;
                }
                opt.workers.push_back(w);
            }
        } else if (arg == "--mesh" && i + 1 < argc) {
            mesh_list = argv[++i];
        } else {
            std::fprintf(stderr, "unknown or incomplete argument: %s\n",
                         argv[i]);
            print_scale_usage(argv[0]);
            return 2;
        }
    }
    if (opt.rays_per_side < 1 || opt.reps < 1 || opt.workers.empty()) {
        std::fprintf(stderr, "--rays, --reps must be >= 1 and --workers nonempty\n");
        return 2;
    }
    const std::vector<const MeshPlan*> meshes = select_meshes(mesh_list);
    if (meshes.empty()) return 2;

    std::fprintf(stderr, "scale: rays=%ux%u reps=%u meshes=%zu workers={",
                 opt.rays_per_side, opt.rays_per_side, opt.reps, meshes.size());
    for (unsigned w : opt.workers) std::fprintf(stderr, "%u,", w);
    std::fprintf(stderr, "}\n");
    std::fprintf(stderr,
                 "CSV: mesh,faces,nodes,workers,rep,rays,render_us,"
                 "node_visits,prim_tests,hits\n");
    for (const MeshPlan* plan : meshes) run_scale_mesh(*plan, opt);
    return 0;
}

// ===== Stage 6: reclamation cost and delayed readers (reclaim subcommand,
// experiment 6) =====
//
// Three phases, one factor at a time:
//
//   publish  Per-op overhead of the reader/writer handles: acquire (atomic
//            load + refcount up/down), publish swapping two externally
//            held versions (pure atomic exchange - the predecessor still
//            has its external owner, so no destruction runs inside the
//            window), and publish of a freshly built version whose
//            predecessor is store-only owned (that form includes the
//            retirement destruction: publish_swap + destroy decomposes it).
//   destroy  MeshVersion destruction cost vs size: the last reference is
//            dropped on the timing thread - what a releasing reader or
//            builder pays - with RSS before/after. Sizes include the real
//            models (snowden_bust, Koenigsegg) and soups.
//   readers  A paced publisher + R readers that each hold their acquired
//            version for D ticks before releasing it. D >= 1 defers
//            reclamation: the retired version survives D ticks (retained
//            memory, RSS) and its destruction lands on the releasing
//            reader thread (release_us). D = 0 is the contrast case: each
//            version's destruction instead lands inside the publisher's
//            next publish().

int reclaim_publish(int argc, char** argv) {
    unsigned ops = 2000;
    std::string mesh_name = "snowden_bust";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            std::fprintf(stderr,
                         "usage: %s reclaim --phase publish "
                         "[--ops N --mesh name]\n"
                         "  --ops N       timed ops per kind; default 2000\n"
                         "  --mesh name   version geometry template (a\n"
                         "                single kMeshes name); default "
                         "snowden_bust\n"
                         "CSV: op,template,faces,rep,us\n",
                         argv[0]);
            return 0;
        } else if (arg == "--ops" && i + 1 < argc) {
            ops = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--mesh" && i + 1 < argc) {
            mesh_name = argv[++i];
        } else {
            std::fprintf(stderr, "unknown or incomplete argument: %s\n",
                         argv[i]);
            return 2;
        }
    }
    if (ops == 0) {
        std::fprintf(stderr, "--ops must be >= 1\n");
        return 2;
    }
    const std::vector<const MeshPlan*> plans = select_meshes(mesh_name);
    if (plans.size() != 1) return 2;
    std::unique_ptr<TriangularMesh> mesh = load_plan_mesh(*plans[0]);
    if (mesh == nullptr) return 1;

    const std::size_t faces = mesh->faces.size();
    const std::vector<Vec3> verts0 = mesh->vertices;
    const std::vector<TriangularFace> faces0 = mesh->faces;

    SceneStore store;
    std::fprintf(stderr,
                 "publish phase: ops=%u template=%s faces=%zu lock_free=%s\n",
                 ops, plans[0]->name, faces,
                 store.is_lock_free() ? "yes" : "no");
    std::fprintf(stderr,
                 "note: per-op timings include ~20-40 ns of steady_clock "
                 "overhead\n");
    std::fprintf(stderr, "CSV: op,template,faces,rep,us\n");

    std::vector<double> s_acquire, s_swap, s_destroy;
    s_acquire.reserve(ops);
    s_swap.reserve(ops);
    s_destroy.reserve(ops);

    // Seed the store. The external owner (keep) stays alive across all
    // phases, so the seed itself is never destroyed inside a timed window.
    std::shared_ptr<const MeshVersion> keep =
        std::make_shared<MeshVersion>(verts0, faces0, &matte_clay);
    store.publish(keep);

    // 1. acquire: atomic load + immediate drop (refcount up/down; the
    //    store still holds the version, so no destruction can run here).
    for (unsigned rep = 0; rep < ops; ++rep) {
        const auto t0 = SteadyClock::now();
        std::shared_ptr<const MeshVersion> h = store.acquire();
        h.reset(); // refcount down inside the timed window
        const double us = us_between(t0, SteadyClock::now());
        s_acquire.push_back(us);
        std::printf("acquire,%s,%zu,%u,%.4f\n", plans[0]->name, faces, rep,
                    us);
    }

    // 2. publish_swap: alternate two externally held versions. Each
    //    publish drops the store's reference to the predecessor, which
    //    still has its external owner -> pure atomic exchange, no
    //    destruction inside the window.
    std::shared_ptr<const MeshVersion> va =
        std::make_shared<MeshVersion>(verts0, faces0, &matte_clay);
    std::shared_ptr<const MeshVersion> vb =
        std::make_shared<MeshVersion>(verts0, faces0, &matte_clay);
    const std::shared_ptr<const MeshVersion>* cur = &va;
    for (unsigned rep = 0; rep < ops; ++rep) {
        const std::shared_ptr<const MeshVersion>& next =
            (cur == &va) ? vb : va;
        const auto t0 = SteadyClock::now();
        store.publish(next);
        const double us = us_between(t0, SteadyClock::now());
        s_swap.push_back(us);
        std::printf("publish_swap,%s,%zu,%u,%.4f\n", plans[0]->name, faces,
                    rep, us);
        cur = &next;
    }

    // 3. publish_destroy: fresh version per op; the predecessor is
    //    store-only owned, so its destruction runs inside publish().
    //    The build itself is outside the timed window.
    {
        std::shared_ptr<const MeshVersion> v =
            std::make_shared<MeshVersion>(verts0, faces0, &matte_clay);
        store.publish(std::move(v)); // seed; v is null afterwards
    }
    for (unsigned rep = 0; rep < ops; ++rep) {
        std::shared_ptr<const MeshVersion> v =
            std::make_shared<MeshVersion>(verts0, faces0, &matte_clay);
        const auto t0 = SteadyClock::now();
        store.publish(std::move(v)); // includes destroying the predecessor
        const double us = us_between(t0, SteadyClock::now());
        s_destroy.push_back(us);
        std::printf("publish_destroy,%s,%zu,%u,%.4f\n", plans[0]->name,
                    faces, rep, us);
    }
    std::fflush(stdout);

    const DistStats a = dist_stats(s_acquire);
    const DistStats s = dist_stats(s_swap);
    const DistStats d = dist_stats(s_destroy);
    std::fprintf(stderr,
                 "%-16s mean=%8.1f ns  p50=%8.1f  p95=%8.1f  p99=%8.1f  "
                 "max=%9.1f\n",
                 "acquire", a.mean * 1000, a.p50 * 1000, a.p95 * 1000,
                 a.p99 * 1000, a.max * 1000);
    std::fprintf(stderr,
                 "%-16s mean=%8.1f ns  p50=%8.1f  p95=%8.1f  p99=%8.1f  "
                 "max=%9.1f\n",
                 "publish_swap", s.mean * 1000, s.p50 * 1000, s.p95 * 1000,
                 s.p99 * 1000, s.max * 1000);
    std::fprintf(stderr,
                 "%-16s mean=%8.1f ns  p50=%8.1f  p95=%8.1f  p99=%8.1f  "
                 "max=%9.1f\n",
                 "publish_destroy", d.mean * 1000, d.p50 * 1000,
                 d.p95 * 1000, d.p99 * 1000, d.max * 1000);
    std::fprintf(stderr,
                 "decomposition: publish_destroy - publish_swap = %.1f ns "
                 "mean (the retirement destruction)\n",
                 (d.mean - s.mean) * 1000);
    std::fflush(stderr);
    return 0;
}

// Destruction cost vs version size. The size ladder includes the two real
// models so the report can ground destruction costs in recognisable
// geometry.
struct DestroyPlan {
    const char* name;
    const char* obj_path; // nullptr means a synthetic soup
    std::size_t soup_faces;
    unsigned seed;
};

const DestroyPlan kDestroyPlans[] = {
    {"soup_4k",      nullptr, 4096,   1064u},
    {"koenigsegg",   "assets/objects/Koenigsegg.obj", 0, 0u},
    {"snowden_bust", "assets/objects/snowden_bust.obj", 0, 0u},
    {"soup_64k",     nullptr, 65536,  1064u},
    {"soup_256k",    nullptr, 262144, 1256u},
};

// Heap bytes a version owns: vertex positions, face indices, BVH nodes
// and prim records.
std::size_t version_bytes(const TriangularMesh& m) {
    return m.vertices.size() * sizeof(Vec3)
         + m.faces.size() * sizeof(TriangularFace)
         + m.bvh_node_count() * sizeof(TriangularMesh::TriNode)
         + m.bvh_prims().size() * sizeof(TriangularMesh::TriPrim);
}

int reclaim_destroy(int argc, char** argv) {
    unsigned reps = 9;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            std::fprintf(stderr,
                         "usage: %s reclaim --phase destroy [--reps N]\n"
                         "  --reps N   timed destructions per size; default 9\n"
                         "CSV: size,faces,nodes,bytes,rep,destroy_us,"
                         "rss_before_kb,rss_after_kb\n",
                         argv[0]);
            return 0;
        } else if (arg == "--reps" && i + 1 < argc) {
            reps = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else {
            std::fprintf(stderr, "unknown or incomplete argument: %s\n",
                         argv[i]);
            return 2;
        }
    }
    if (reps == 0) {
        std::fprintf(stderr, "--reps must be >= 1\n");
        return 2;
    }

    std::fprintf(stderr,
                 "destroy phase: reps=%u  sizeof: Vec3=%zu "
                 "TriangularFace=%zu TriNode=%zu TriPrim=%zu\n",
                 reps, sizeof(Vec3), sizeof(TriangularFace),
                 sizeof(TriangularMesh::TriNode),
                 sizeof(TriangularMesh::TriPrim));
    std::fprintf(stderr,
                 "note: RSS usually does not drop after destruction - the "
                 "allocator\n      reuses the pages; retention is measured "
                 "in the readers phase.\n");
    std::fprintf(stderr,
                 "CSV: size,faces,nodes,bytes,rep,destroy_us,rss_before_kb,"
                 "rss_after_kb\n");

    for (const DestroyPlan& dp : kDestroyPlans) {
        std::unique_ptr<TriangularMesh> template_mesh;
        if (dp.obj_path != nullptr) {
            try {
                template_mesh =
                    std::make_unique<TriangularMesh>(dp.obj_path, &matte_clay);
            } catch (const std::exception& e) {
                std::fprintf(stderr, "skipping %s: %s\n", dp.name, e.what());
                continue;
            }
        } else {
            template_mesh = std::make_unique<TriangularMesh>(
                make_soup(dp.soup_faces, dp.seed));
        }
        const std::size_t faces = template_mesh->faces.size();

        std::vector<double> samples;
        samples.reserve(reps);
        double sum = 0.0;
        for (unsigned rep = 0; rep < reps; ++rep) {
            // Build the version (untimed): what a builder thread produces.
            std::shared_ptr<MeshVersion> v = std::make_shared<MeshVersion>(
                std::vector<Vec3>(template_mesh->vertices),
                std::vector<TriangularFace>(template_mesh->faces),
                &matte_clay);
            const std::size_t nodes = v->node_count();
            const std::size_t bytes = version_bytes(v->mesh());
            const std::size_t rss0 = rss_kb();
            const auto t0 = SteadyClock::now();
            v.reset(); // last reference -> MeshVersion destructor here
            const double us = us_between(t0, SteadyClock::now());
            const std::size_t rss1 = rss_kb();
            samples.push_back(us);
            sum += us;
            std::printf("%s,%zu,%zu,%zu,%u,%.3f,%zu,%zu\n",
                        dp.name, faces, nodes, bytes, rep, us, rss0, rss1);
            std::fflush(stdout);
        }

        const DistStats s = dist_stats(samples);
        std::fprintf(stderr,
                     "%-14s faces=%7zu bytes=%9zu  mean=%9.1f us  p95=%9.1f "
                     " p99=%9.1f  us/1kfaces=%6.2f\n",
                     dp.name, faces, version_bytes(*template_mesh),
                     s.mean, s.p95, s.p99,
                     s.mean / static_cast<double>(faces) * 1000.0);
    }
    std::fflush(stderr);
    return 0;
}

// One row per (publisher tick | reader cycle). release_us is -1.0 when a
// reader cycle released nothing (cycle <= D).
struct ReaderRow {
    int reader; // -1 = publisher
    std::int64_t tick;
    std::uint64_t version_id;
    double work_us;   // publish_us (publisher) or acquire_us (reader)
    double release_us;
    std::size_t rss_kb_sample;
    std::size_t retained; // versions held by this reader after the tick
};

int reclaim_readers(int argc, char** argv) {
    int frames = 200;
    long period_us = 10000;
    int delay = 4;
    std::size_t faces = 32768;
    unsigned readers = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            std::fprintf(stderr,
                         "usage: %s reclaim --phase readers [options]\n"
                         "  --frames T        ticks; default 200\n"
                         "  --period-us P     publisher period; default "
                         "10000\n"
                         "  --delay D         ticks a reader holds a version\n"
                         "                    before releasing; default 4\n"
                         "  --faces F         version size (soup faces);\n"
                         "                    default 32768\n"
                         "  --readers R       reader threads; default 1\n"
                         "CSV: role,reader,tick,version_id,work_us,"
                         "release_us,rss_kb,retained\n",
                         argv[0]);
            return 0;
        } else if (arg == "--frames" && i + 1 < argc) {
            frames = static_cast<int>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--period-us" && i + 1 < argc) {
            period_us = std::strtol(argv[++i], nullptr, 10);
        } else if (arg == "--delay" && i + 1 < argc) {
            delay = static_cast<int>(std::strtol(argv[++i], nullptr, 10));
        } else if (arg == "--faces" && i + 1 < argc) {
            faces = static_cast<std::size_t>(
                std::strtoull(argv[++i], nullptr, 10));
        } else if (arg == "--readers" && i + 1 < argc) {
            readers = static_cast<unsigned>(std::strtol(argv[++i], nullptr, 10));
        } else {
            std::fprintf(stderr, "unknown or incomplete argument: %s\n",
                         argv[i]);
            return 2;
        }
    }
    if (frames < 2 || period_us < 100 || delay < 0 || faces == 0 ||
        readers == 0) {
        std::fprintf(stderr,
                     "need --frames >= 2, --period-us >= 100, --delay >= 0, "
                     "--faces >= 1, --readers >= 1\n");
        return 2;
    }

    const TriangularMesh template_soup = make_soup(faces, 20261209u);
    const std::vector<Vec3> tmpl_verts = template_soup.vertices;
    const std::vector<TriangularFace> tmpl_faces = template_soup.faces;

    // Deterministic verification rays for the readers: a small fixed grid
    // through the template's framing; three rays per acquired version.
    PerspectiveCam cam = frame_camera(template_soup);
    const std::vector<Ray> verify_rays = grid_rays(cam, 8);
    const std::size_t vr0 = 0;
    const std::size_t vr1 = verify_rays.size() / 3;
    const std::size_t vr2 = 2 * verify_rays.size() / 3;

    SceneStore store;
    const auto start = SteadyClock::now();
    std::mutex rows_mtx;
    std::vector<ReaderRow> rows;
    rows.reserve(static_cast<std::size_t>(frames) * (readers + 1));
    std::size_t verify_failures = 0;

    auto wait_tick = [&](std::int64_t tick) {
        std::this_thread::sleep_until(
            start + std::chrono::microseconds(tick * period_us));
    };

    // Readers: acquire the current version, verify it lightly, hold it D
    // ticks, then release the oldest held version. With D >= 1 the release
    // is the last reference to a version the store retired D ticks ago, so
    // the MeshVersion destructor runs here (on the reader thread).
    auto reader_main = [&](unsigned r) {
        std::vector<std::pair<std::int64_t,
                              std::shared_ptr<const MeshVersion>>> fifo;
        fifo.reserve(static_cast<std::size_t>(delay) + 1);
        for (std::int64_t cycle = 0; cycle < frames; ++cycle) {
            wait_tick(cycle);
            const auto t_a0 = SteadyClock::now();
            std::shared_ptr<const MeshVersion> v = store.acquire();
            const double acquire_us = us_between(t_a0, SteadyClock::now());

            std::size_t vfail = 0;
            if (v) {
                if (!v->bounds_valid()) ++vfail;
                const TriangularMesh& m = v->mesh();
                for (std::size_t k = 0; k < 3; ++k) {
                    const std::size_t idx = k == 0 ? vr0 : (k == 1 ? vr1 : vr2);
                    if (!same_hit(m.hit_const(verify_rays[idx], 0.0, INFINITY),
                                  linear_ref(m, verify_rays[idx], 0.0,
                                             INFINITY)))
                        ++vfail;
                }
            }

            double release_us = -1.0; // -1: no release this cycle
            const std::uint64_t version_id = v ? v->id : 0;
            if (v) {
                fifo.push_back({cycle, v});
                if (fifo.size() > static_cast<std::size_t>(delay)) {
                    auto oldest = std::move(fifo.front());
                    fifo.erase(fifo.begin());
                    const auto t_r0 = SteadyClock::now();
                    oldest.second.reset(); // destruction here if last reference
                    release_us = us_between(t_r0, SteadyClock::now());
                }
            }

            const std::size_t rss = rss_kb();
            const std::size_t retained = fifo.size();
            {
                std::lock_guard<std::mutex> lk(rows_mtx);
                rows.push_back({static_cast<int>(r), cycle, version_id,
                                acquire_us, release_us, rss, retained});
                verify_failures += vfail;
            }
        }
        fifo.clear(); // drain: held versions die with the reader (untimed)
    };

    std::vector<std::thread> reader_threads;
    reader_threads.reserve(readers);
    for (unsigned r = 0; r < readers; ++r) {
        reader_threads.emplace_back(reader_main, r);
    }

    // Publisher: this thread. Each tick: build (untimed) + publish (timed).
    // With D = 0 the readers hold nothing between cycles, so each publish
    // destroys the predecessor inside the window; with D >= 1 a reader
    // still holds recent versions, so publish stays a pure exchange.
    std::fprintf(stderr,
                 "readers phase: frames=%d period=%ld us delay=%d readers=%u "
                 "version_faces=%zu\n",
                 frames, period_us, delay, readers, faces);
    std::fprintf(stderr,
                 "CSV: role,reader,tick,version_id,work_us,release_us,"
                 "rss_kb,retained\n");
    for (std::int64_t tick = 0; tick < frames; ++tick) {
        wait_tick(tick);
        std::shared_ptr<MeshVersion> v = std::make_shared<MeshVersion>(
            std::vector<Vec3>(tmpl_verts),
            std::vector<TriangularFace>(tmpl_faces), &matte_clay);
        const std::uint64_t version_id = v->id;
        const auto t0 = SteadyClock::now();
        store.publish(std::move(v));
        const double publish_us = us_between(t0, SteadyClock::now());
        {
            std::lock_guard<std::mutex> lk(rows_mtx);
            rows.push_back(
                {-1, tick, version_id, publish_us, 0.0, rss_kb(), 0});
        }
    }
    for (std::thread& t : reader_threads) t.join();

    std::sort(rows.begin(), rows.end(),
              [](const ReaderRow& a, const ReaderRow& b) {
                  if (a.reader != b.reader) return a.reader < b.reader;
                  return a.tick < b.tick;
              });
    for (const ReaderRow& row : rows) {
        std::printf("%s,%d,%lld,%llu,%.3f,%.3f,%zu,%zu\n",
                    row.reader < 0 ? "publish" : "read", row.reader,
                    static_cast<long long>(row.tick),
                    static_cast<unsigned long long>(row.version_id),
                    row.work_us, row.release_us, row.rss_kb_sample,
                    row.retained);
    }
    std::fflush(stdout);

    // ----- summary -----
    std::vector<double> pub_us;
    pub_us.reserve(static_cast<std::size_t>(frames));
    std::size_t rss_peak = 0, retained_max = 0;
    for (const ReaderRow& row : rows) {
        rss_peak = std::max(rss_peak, row.rss_kb_sample);
        retained_max = std::max(retained_max, row.retained);
        if (row.reader < 0) pub_us.push_back(row.work_us);
    }
    const DistStats pub = dist_stats(pub_us);
    std::fprintf(stderr,
                 "publisher: publish_us mean=%.1f p95=%.1f p99=%.1f max=%.1f\n",
                 pub.mean, pub.p95, pub.p99, pub.max);
    for (unsigned r = 0; r < readers; ++r) {
        std::vector<double> acq, rel;
        for (const ReaderRow& row : rows) {
            if (row.reader != static_cast<int>(r)) continue;
            acq.push_back(row.work_us);
            if (row.release_us >= 0.0) rel.push_back(row.release_us);
        }
        const DistStats a = dist_stats(acq);
        const DistStats rl = dist_stats(rel);
        std::fprintf(stderr,
                     "reader %u: acquire_us mean=%.1f p95=%.1f p99=%.1f | "
                     "release_us mean=%.1f p95=%.1f p99=%.1f max=%.1f "
                     "(%zu releases)\n",
                     r, a.mean, a.p95, a.p99, rl.mean, rl.p95, rl.p99,
                     rl.max, rel.size());
    }
    std::fprintf(stderr,
                 "rss_peak_kb=%zu retained_max=%zu verify_failures=%zu\n",
                 rss_peak, retained_max, verify_failures);
    if (delay >= 1) {
        std::fprintf(stderr,
                     "note: delay >= 1 - releases land on the reader thread "
                     "(deferred\n      destruction); publishes stay pure "
                     "exchanges.\n");
    } else {
        std::fprintf(stderr,
                     "note: delay = 0 - releases are refcount drops; the "
                     "publisher's\n      next publish carries the "
                     "destruction (see publish_us spikes).\n");
    }
    std::fflush(stderr);
    return 0;
}

int reclaim_main(int argc, char** argv) {
    // argv[0] == "reclaim" (shifted by main). Pull out --phase and filter
    // it from the args the phase parser sees.
    std::string phase;
    std::vector<char*> rest;
    rest.reserve(static_cast<std::size_t>(argc));
    rest.push_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--phase") == 0 && i + 1 < argc) {
            phase = argv[++i];
        } else {
            rest.push_back(argv[i]);
        }
    }
    if (phase == "publish") {
        return reclaim_publish(static_cast<int>(rest.size()), rest.data());
    }
    if (phase == "destroy") {
        return reclaim_destroy(static_cast<int>(rest.size()), rest.data());
    }
    if (phase == "readers") {
        return reclaim_readers(static_cast<int>(rest.size()), rest.data());
    }
    std::fprintf(stderr,
                 "reclaim: --phase must be publish|destroy|readers (got "
                 "'%s'); run with -h for usage\n",
                 phase.c_str());
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    // Subcommand dispatch: `linear`/`scale`/`reclaim` are the Stage 6
    // experiment harnesses and `animate` the Stage 5 workload harness;
    // no-subcommand keeps the refit timing behavior below, unchanged.
    // Only bare words dispatch; option-style arguments (e.g. --reps for
    // the refit harness) fall through to the refit parser below.
    if (argc > 1 && argv[1][0] != '-') {
        const std::string sub = argv[1];
        if (sub == "animate") return animate_main(argc - 1, argv + 1);
        if (sub == "linear") return linear_main(argc - 1, argv + 1);
        if (sub == "scale") return scale_main(argc - 1, argv + 1);
        if (sub == "reclaim") return reclaim_main(argc - 1, argv + 1);
        std::fprintf(stderr, "unknown subcommand: %s\n", sub.c_str());
        return 2;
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