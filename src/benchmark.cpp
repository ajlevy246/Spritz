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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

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

} // namespace

int main(int argc, char** argv) {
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