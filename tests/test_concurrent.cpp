// tests/test_concurrent.cpp
//
// Stage 4.1 tests: safe publication and reclamation of MeshVersions
// (concurrent_bvh/PHASE4_PLAN.md, IMPLEMENTATION.md 4.1).
//
// Coverage:
//  1. store basics: nullptr before the first publish, monotonic version
//     ids, publish(nullptr) rejected, current_id logging.
//  2. version correctness: BVH queries through a const MeshVersion match
//     an independent linear-scan reference computed from the exact same
//     version's geometry (bounds_valid() alone is not sufficient,
//     PHASE4_PLAN.md D9).
//  3. snapshot independence: mutating and refitting the live mesh after
//     snapshotting leaves the published version untouched (D5).
//  4. deterministic reclamation (no sleeps): a retired version stays
//     alive while a reader holds it, is released after its last release,
//     and multiple readers hold different versions at the same time.
//  5. concurrent acquire/publish: reader threads acquire once per frame
//     and hold for the whole frame while a publisher thread replaces
//     versions; every acquired version is fully constructed and query-
//     correct against its own geometry. Synchronization uses
//     std::barrier/std::latch, never sleeps (D9).
//  6. reclamation performance (informational, printed): is_lock_free(),
//     acquire round-trip cost, publish cost, and the cost of dropping the
//     last reference (destruction happens on the releasing thread, D6).
//  7. async builder (Step 2): background rebuild and publication, D7
//     latest-request-wins discarding, D8 clean shutdown, and an
//     integration test where readers traverse old versions while the
//     builder publishes new ones.
//  8. lifetime stress (Step 1, IMPLEMENTATION.md 4.2): a reader parks
//     while holding version A across hundreds of publications; new
//     readers acquire newer versions; the parked reader resumes,
//     finishes traversing A, and releases. weak_ptr/use_count
//     observations prove liveness while held, reclamation on the
//     releasing thread, and no resurrection (D6/D9).
//
// The ray-comparison harness (linear_ref / compare / aimed_ray /
// random_ray / make_soup) is copied from tests/test_refit.cpp, following
// the established pattern of keeping each test self-contained.
//
// Build and run: make test

#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <latch>
#include <memory>
#include <random>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "concurrent/async_builder.h"
#include "concurrent/mesh_version.h"
#include "concurrent/scene_store.h"
#include "surfaces/mesh.h"
#include "materials.h"

namespace {

constexpr double PI = 3.14159265358979323846;

// Atomics: the concurrent test checks from reader threads too.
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

std::shared_ptr<MeshVersion> make_version(std::size_t n_faces, unsigned seed) {
    return std::make_shared<MeshVersion>(make_soup(n_faces, seed));
}

// Run the BVH-vs-linear comparison for one published version. The linear
// reference is computed from the exact same version's geometry, so the
// comparison tests the version's internal consistency, not agreement with
// some other mesh (PHASE4_PLAN.md D9).
void run_version_ray_suite(const char* label,
                           const MeshVersion& version,
                           std::size_t rays,
                           unsigned seed) {
    const TriangularMesh& mesh = version.mesh();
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
        compare(what, version.hit(ray, t0, t1), linear_ref(mesh, ray, t0, t1));
    }
}

// ------------------------------------------------------------------- tests

void test_store_basics() {
    SceneStore store;
    check(store.acquire() == nullptr, "acquire before any publish returns nullptr");
    check(store.current_id() == 0, "current_id is 0 before any publish");

    auto v1 = make_version(64, 11);
    auto v2 = make_version(64, 22);
    check(v2->id > v1->id, "version ids increase monotonically");

    bool threw = false;
    try {
        store.publish(nullptr);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw, "publish(nullptr) is rejected");
    check(store.acquire() == nullptr, "a rejected publish leaves the store empty");

    store.publish(v1);
    std::shared_ptr<const MeshVersion> got = store.acquire();
    check(got != nullptr, "acquire returns the published version");
    check(got.get() == v1.get(), "acquire returns the same object that was published");
    check(store.current_id() == v1->id, "current_id tracks the published version");

    store.publish(v2);
    std::shared_ptr<const MeshVersion> got2 = store.acquire();
    check(got2 != nullptr && got2->id == v2->id, "publish replaces the current version");
    check(store.current_id() == v2->id, "current_id after replacement");
    check(v2->id > v1->id, "successive publishes have increasing ids");
}

void test_version_queries_match_reference() {
    struct Case { const char* name; std::size_t faces; unsigned seed; };
    const Case cases[] = {
        {"version-small", 20, 1},
        {"version-medium", 500, 2},
        {"version-large", 4000, 3},
    };
    for (const Case& c : cases) {
        auto version = make_version(c.faces, c.seed);
        check(version->bounds_valid(), "bounds_valid() passes on a published version");
        check(version->face_count() > 0 && version->node_count() > 0,
              "version carries faces and BVH nodes");
        run_version_ray_suite(c.name, *version, 300, c.seed + 100);
    }
}

void test_snapshot_independence() {
    // Snapshot protocol (PHASE4_PLAN.md D5): the mutating thread copies
    // the live geometry into an independently owned mesh and wraps it in
    // a version. Later mutation and refit of the live mesh must not be
    // reachable through the version.
    TriangularMesh live = make_soup(1000, 7);
    for (Vec3& v : live.vertices) v = v + Vec3(0.25, -0.1, 0.05);

    TriangularMesh snapshot = live; // deep copy; the version owns it from here
    auto version = std::make_shared<MeshVersion>(std::move(snapshot));

    // Mutate and refit the live mesh after snapshotting.
    for (Vec3& v : live.vertices) v = v * 1.5 + Vec3(0.1, 0.1, 0.1);
    live.refit_bvh();

    // The version still describes the snapshot geometry: its queries must
    // match the linear reference over the version's own vertices/faces.
    run_version_ray_suite("snapshot", *version, 400, 999);

    // And the live mesh's own BVH is still correct after the refit.
    check(live.bounds_valid(), "live mesh bounds_valid after post-snapshot refit");
    AABB box;
    check(live.get_bounds(box), "live mesh still has bounds after refit");
}

void test_reclamation_deterministic() {
    // No sleeps: weak_ptr expiry is the deterministic observation point.
    SceneStore store;

    auto v1 = make_version(32, 1);
    std::weak_ptr<const MeshVersion> w1 = v1;
    store.publish(v1);

    auto reader1 = store.acquire(); // reader 1 holds v1
    check(reader1 != nullptr && reader1->id == v1->id, "reader 1 holds v1");

    v1.reset(); // the store and reader 1 hold it
    check(!w1.expired(), "a version survives losing its publisher-side reference");

    auto v2 = make_version(32, 2);
    store.publish(v2); // v1 retired from the store
    check(!w1.expired(), "a retired version stays alive while a reader holds it");

    auto v3 = make_version(32, 3);
    std::weak_ptr<const MeshVersion> w3 = v3;
    store.publish(v3);
    auto reader2 = store.acquire(); // reader 2 holds v3
    check(reader2 != nullptr && reader2->id == v3->id, "reader 2 holds v3");
    check(reader1.get() != reader2.get(), "two readers hold different versions");

    // Both held versions are still fully usable.
    run_version_ray_suite("held-v1", *reader1, 60, 11);
    run_version_ray_suite("held-v3", *reader2, 60, 12);

    // reader 1 releases: v1's last reference is gone -> reclaimable now.
    reader1.reset();
    check(w1.expired(), "a version is released after its last reader releases");
    check(w1.lock() == nullptr, "the released version no longer resolves");
    check(!w3.expired(), "the current version is unaffected by the release");
}

void test_concurrent_acquire_publish() {
    // Frame protocol under concurrent publication: readers acquire once
    // per frame and hold for the whole frame; the publisher replaces the
    // version between and during frames. Synchronization is deterministic
    // (barrier/latch), never sleeps.
    constexpr int kReaders = 4;
    constexpr int kFrames = 16;
    constexpr std::size_t kRaysPerFrame = 48;
    constexpr int kPublishes = 256;

    SceneStore store;

    // Publisher-side snapshots: independent geometries, one per version.
    auto first = make_version(1500, 0);
    store.publish(first); // a non-null version exists before readers start
    const std::uint64_t first_id = first->id;

    std::barrier start(kReaders + 1);
    std::latch readers_done(kReaders);
    std::vector<std::thread> readers;

    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r] {
            start.arrive_and_wait();
            for (int frame = 0; frame < kFrames; ++frame) {
                // Acquire once at the start of the frame, hold for the
                // whole frame (IMPLEMENTATION.md 4.1).
                std::shared_ptr<const MeshVersion> held = store.acquire();
                check(held != nullptr, "a reader always sees a published version");
                if (!held) break;
                check(held->id >= first_id,
                      "acquired ids are never older than the first version");
                char label[64];
                std::snprintf(label, sizeof(label), "reader%d-frame%d", r, frame);
                run_version_ray_suite(label, *held, kRaysPerFrame,
                                      1000u + (unsigned)r * 1000u + (unsigned)frame);
            }
            readers_done.count_down();
        });
    }

    std::thread publisher([&] {
        start.arrive_and_wait();
        for (int i = 1; i <= kPublishes; ++i) {
            store.publish(make_version(1500, (unsigned)i));
        }
    });

    readers_done.wait();
    publisher.join();
    for (std::thread& t : readers) t.join();

    // Final state: the store holds the newest version.
    std::shared_ptr<const MeshVersion> final = store.acquire();
    check(final != nullptr, "the store is non-empty after the race");
    check(final->id > first_id, "the final version is newer than the first");
}

// ---------------------------------------------------------------------------
// Step 1: lifetime stress test (Stage 4.2, PHASE4_PLAN.md)
// ---------------------------------------------------------------------------

// Per-reader record, written by the owning thread and read after join.
struct LifetimeSlot {
    std::uint64_t id = 0;
    const MeshVersion* ptr = nullptr;
};

void test_lifetime_stress() {
    // The Stage 4.2 scenario, deterministic (D9: latches, never sleeps):
    // a reader acquires version A and parks while holding it; the
    // publisher retires A and publishes B, then churn versions C, D, ...;
    // a new reader acquires B; another acquires the latest; all three
    // hold distinct versions at the same time; the parked reader resumes,
    // finishes traversing A, and releases. Repeated over rounds so the
    // total publication count reaches hundreds.
    //
    // "Destroyed exactly once" is observed through shared_ptr's own
    // semantics, keeping this step test-file-only: the sole holder sees
    // use_count() == 1 once the store retires the version, expired()
    // flips on its own thread immediately after the final reset
    // (destruction happens on the releasing thread, D6), and the weak
    // pointer never resolves again afterwards.
    constexpr int kRounds = 8;
    constexpr int kChurnPerRound = 48; // publications after A and B

    std::uint64_t publications = 0;

    for (int round = 0; round < kRounds; ++round) {
        SceneStore store;
        const std::size_t faces = 800 + 400 * (std::size_t)round;

        // Version A: weak point kept for the lifetime assertions; after
        // the publish the main thread holds no reference (D6).
        auto a = make_version(faces, 1000u + (unsigned)round);
        std::weak_ptr<const MeshVersion> weak_a = a;
        const std::uint64_t id_a = a->id;
        store.publish(std::move(a));
        ++publications;

        std::latch have_a(1), has_b(1), has_latest(1);
        std::latch resume_a(1), release_b(1), release_latest(1);
        LifetimeSlot slot_a, slot_b, slot_latest;

        std::thread reader_a([&] {
            std::shared_ptr<const MeshVersion> held = store.acquire();
            check(held != nullptr && held->id == id_a,
                  "lifetime: reader A acquires the published version A");
            if (held) {
                slot_a.id = held->id;
                slot_a.ptr = held.get();
                run_version_ray_suite("lifetime-a-pre", *held, 32,
                                      7000u + (unsigned)round);
            }
            have_a.count_down(); // A is held; the publisher may retire it
            resume_a.wait();     // park until every churn version is out

            if (held) {
                // A was retired when B was published and has stayed
                // retired across all churn: the parked reader must be its
                // only holder, and the version must still traverse
                // correctly against its own geometry (D9).
                check(held.use_count() == 1,
                      "lifetime: a retired held version has exactly one "
                      "reference");
                run_version_ray_suite("lifetime-a-post", *held, 48,
                                      8000u + (unsigned)round);
                held.reset(); // last reference: destroyed on this thread
                check(weak_a.expired(),
                      "lifetime: A is reclaimed on its releasing thread");
            }
        });

        have_a.wait();

        // Version B: published, then acquired by the second reader while
        // it is still current (deterministic; the plan's event set is
        // unchanged).
        auto b = make_version(faces, 2000u + (unsigned)round);
        std::weak_ptr<const MeshVersion> weak_b = b;
        const std::uint64_t id_b = b->id;
        store.publish(std::move(b));
        ++publications;

        std::thread reader_b([&] {
            std::shared_ptr<const MeshVersion> held = store.acquire();
            check(held != nullptr && held->id == id_b,
                  "lifetime: a new reader acquires version B");
            if (held) {
                slot_b.id = held->id;
                slot_b.ptr = held.get();
            }
            has_b.count_down();
            release_b.wait();
            if (held) {
                held.reset(); // B's last reference: the store retired it
                check(weak_b.expired(),
                      "lifetime: B is reclaimed on its releasing thread");
            }
        });

        has_b.wait();

        // Churn: C, D, ... retire B and every version before the latest,
        // while A and B stay held by their readers.
        std::weak_ptr<const MeshVersion> weak_latest;
        std::uint64_t id_latest = 0;
        for (int i = 0; i < kChurnPerRound; ++i) {
            auto v = make_version(faces, 3000u + (unsigned)(round * 100 + i));
            if (i + 1 == kChurnPerRound) {
                weak_latest = v;
                id_latest = v->id;
            }
            store.publish(std::move(v));
            ++publications;
        }

        // A third reader arrives and acquires the latest version.
        std::thread reader_latest([&] {
            std::shared_ptr<const MeshVersion> held = store.acquire();
            check(held != nullptr && held->id == id_latest,
                  "lifetime: a new reader acquires the latest version");
            if (held) {
                slot_latest.id = held->id;
                slot_latest.ptr = held.get();
            }
            has_latest.count_down();
            release_latest.wait();
            if (held) {
                held.reset();
                // The store still holds the latest version: dropping a
                // reader's handle must not reclaim it.
                check(!weak_latest.expired(),
                      "lifetime: the current version outlives its reader");
            }
        });

        has_latest.wait();

        // Simultaneity: A (parked since before B was published), B
        // (retired by the churn), and the latest (current) are alive at
        // the same moment, held by three different readers.
        check(!weak_a.expired(),
              "lifetime: A survives every retirement while held");
        check(!weak_b.expired(), "lifetime: B survives retirement while held");
        check(!weak_latest.expired(), "lifetime: the latest version is alive");
        check(store.current_id() == id_latest,
              "lifetime: the store's current version is the latest");

        // Release: the parked reader finishes with A; the newer readers
        // let go. Each thread checks its own version's reclamation point.
        resume_a.count_down();
        release_latest.count_down();
        release_b.count_down();

        reader_a.join();
        reader_b.join();
        reader_latest.join();

        // Post-stress state: the store still holds the latest version;
        // A and B are gone and stay gone (no resurrection).
        auto current = store.acquire();
        check(current != nullptr && current->id == id_latest,
              "lifetime: the latest version is still current");
        check(slot_a.id == id_a && slot_b.id == id_b &&
              slot_latest.id == id_latest,
              "lifetime: each reader held the intended version");
        check(id_a < id_b && id_b < id_latest,
              "lifetime: version ids order A < B < latest");
        check(slot_a.ptr != slot_b.ptr && slot_b.ptr != slot_latest.ptr &&
              slot_a.ptr != slot_latest.ptr,
              "lifetime: three distinct versions held simultaneously");
        check(weak_a.expired() && weak_a.lock() == nullptr,
              "lifetime: A stays reclaimed after the final release");
        check(weak_b.expired(), "lifetime: B stays reclaimed");

        std::printf("info: lifetime round %d: A=%llu held across %d "
                    "publications; B=%llu; latest=%llu\n",
                    round, (unsigned long long)id_a, kChurnPerRound + 2,
                    (unsigned long long)id_b, (unsigned long long)id_latest);
    }

    std::printf("info: lifetime stress: %d rounds, %llu publications\n",
                kRounds, (unsigned long long)publications);
}

void test_reclamation_performance() {
    // Informational measurements for the report (PHASE4_PLAN.md D6):
    // check is_lock_free() rather than assuming, and measure the acquire
    // round-trip, publish cost, and last-reference destruction cost.
    SceneStore store;
    std::printf("info: atomic<shared_ptr<const MeshVersion>> is_lock_free() = %s\n",
                store.is_lock_free() ? "true" : "false");

    // Acquire round-trip: atomic load + reference-count increment +
    // decrement on the temporary handle.
    auto v = make_version(2000, 5);
    store.publish(v);
    const int kAcquireIters = 100000;
    for (int i = 0; i < 1000; ++i) { // warm-up
        std::shared_ptr<const MeshVersion> h = store.acquire();
        (void)h;
    }
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kAcquireIters; ++i) {
        std::shared_ptr<const MeshVersion> h = store.acquire();
        (void)h;
    }
    auto t1 = std::chrono::steady_clock::now();
    const double acquire_ns =
        std::chrono::duration<double, std::nano>(t1 - t0).count() / kAcquireIters;
    std::printf("info: acquire round-trip ~ %.0f ns/op (single thread)\n",
                acquire_ns);

    // Publish cost: atomic store + retire of the previous handle. The
    // pool keeps references, so no destruction happens inside the loop.
    std::vector<std::shared_ptr<MeshVersion>> pool;
    for (int i = 0; i < 64; ++i) pool.push_back(make_version(2000, (unsigned)(50 + i)));
    const int kPublishIters = 6400;
    for (int i = 0; i < 64; ++i) store.publish(pool[(std::size_t)i]); // warm-up
    t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kPublishIters; ++i) {
        store.publish(pool[(std::size_t)i % pool.size()]);
    }
    t1 = std::chrono::steady_clock::now();
    const double publish_ns =
        std::chrono::duration<double, std::nano>(t1 - t0).count() / kPublishIters;
    std::printf("info: publish ~ %.0f ns/op (single thread)\n", publish_ns);

    // Destruction cost: the thread that drops the last reference performs
    // the actual destruction. A 64k-face version approximates a full mesh
    // snapshot (snowden_bust is 26k faces).
    const int kTrials = 10;
    double destroy_us_sum = 0.0;
    double destroy_us_worst = 0.0;
    for (int i = 0; i < kTrials; ++i) {
        auto version = make_version(65536, (unsigned)(100 + i));
        store.publish(version);
        auto next = make_version(8, (unsigned)(200 + i));
        store.publish(std::move(next)); // retire `version` from the store
        const auto d0 = std::chrono::steady_clock::now();
        version.reset(); // last reference -> destroy here, on this thread
        const auto d1 = std::chrono::steady_clock::now();
        const double us = std::chrono::duration<double, std::micro>(d1 - d0).count();
        destroy_us_sum += us;
        if (us > destroy_us_worst) destroy_us_worst = us;
    }
    std::printf("info: destruction of a 65536-face version ~ %.0f us mean, "
                "%.0f us worst (on the releasing thread)\n",
                destroy_us_sum / kTrials, destroy_us_worst);
}

// ---------------------------------------------------------------------------
// Step 2: AsyncBuilder (Stage 4.3)
// ---------------------------------------------------------------------------

void test_async_builder_basics() {
    SceneStore store;
    AsyncBuilder builder(store);

    check(store.acquire() == nullptr, "async: store starts empty");
    check(builder.latest_generation() == 0, "async: no generations yet");

    const TriangularMesh soup = make_soup(200, 7);
    const std::uint64_t gen =
        builder.request(soup.vertices, soup.faces, soup.material);
    check(gen == 1, "async: first generation is 1");
    builder.wait_idle();

    auto version = store.acquire();
    check(version != nullptr, "async: version published");
    if (version != nullptr) {
        check(version->face_count() == soup.faces.size(),
              "async: face count matches the request");
        check(version->bounds_valid(), "async: published bounds are valid");
        check(store.current_id() == version->id,
              "async: store id matches version id");
        run_version_ray_suite("async-basic", *version, 200, 1234);
    }
    check(builder.published_count() == 1, "async: one published");
    check(builder.discarded_count() == 0, "async: none discarded");
}

void test_async_builder_discards_obsolete_builds() {
    SceneStore store;
    AsyncBuilder builder(store);

    // The large soup makes the in-flight build long enough that the second
    // request deterministically arrives mid-build (D9: wait_building is the
    // synchronization point, not a sleep).
    const TriangularMesh slow = make_soup(40000, 11);
    const std::uint64_t gen_a =
        builder.request(slow.vertices, slow.faces, slow.material);
    builder.wait_building(gen_a);

    const TriangularMesh fast = make_soup(100, 12);
    const std::uint64_t gen_b =
        builder.request(fast.vertices, fast.faces, fast.material);
    check(gen_b == gen_a + 1, "async-discard: generations are consecutive");

    builder.wait_idle();

    check(builder.discarded_count() == 1,
          "async-discard: obsolete build discarded");
    check(builder.published_count() == 1,
          "async-discard: only the latest request published");

    auto version = store.acquire();
    check(version != nullptr, "async-discard: a version was published");
    if (version != nullptr) {
        // The published version must carry B's geometry, not A's.
        check(version->face_count() == fast.faces.size(),
              "async-discard: published version is the latest request");
        run_version_ray_suite("async-discard", *version, 200, 5678);
    }
}

void test_async_builder_shutdown() {
    SceneStore store;
    {
        AsyncBuilder builder(store);
        const TriangularMesh soup = make_soup(20000, 21);
        const std::uint64_t gen =
            builder.request(soup.vertices, soup.faces, soup.material);
        builder.wait_building(gen);

        // D8: stop accepting, discard pending, finish the in-flight build,
        // discard its result, join.
        builder.shutdown();

        check(store.acquire() == nullptr,
              "async-shutdown: partial version never published");
        check(store.current_id() == 0, "async-shutdown: store stays empty");
        check(builder.published_count() == 0,
              "async-shutdown: nothing published");
        check(builder.discarded_count() == 1,
              "async-shutdown: in-flight result discarded");

        bool threw = false;
        try {
            builder.request({}, {}, nullptr);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "async-shutdown: request after shutdown throws");
    } // destructor: shutdown again; the join is a no-op

    // Reaching this point at all proves the join did not hang.
    check(store.acquire() == nullptr,
          "async-shutdown: store still empty after the builder died");
}

void test_async_builder_integration() {
    SceneStore store;
    AsyncBuilder builder(store);

    constexpr int kReaders = 3;
    constexpr int kFrames = 48;
    constexpr int kRaysPerFrame = 16;
    constexpr int kMutations = 32;
    constexpr std::size_t kFaces = 4000;
    const std::size_t expected_faces = kFaces + 2; // make_soup's degenerate faces

    // Seed the store so readers never observe an empty store. The seed has
    // the same topology as `live`, so every published version carries
    // expected_faces faces - the invariant the readers check.
    const TriangularMesh seed = make_soup(kFaces, 1);
    builder.request(seed.vertices, seed.faces, seed.material);
    builder.wait_idle();
    check(store.acquire() != nullptr, "async-live: seeded store");

    // The live mesh the writer mutates and snapshots from. Every request
    // copies its geometry, so the builder never touches it (D5).
    TriangularMesh live = make_soup(kFaces, 2);
    const std::vector<Vec3> base = live.vertices; // pristine copy for scaling
    check(live.faces.size() == expected_faces, "async-live: seed topology");

    std::vector<std::uint64_t> last_id(kReaders, 0);
    std::atomic<int> frames_done{0};
    std::vector<std::thread> readers;
    readers.reserve(kReaders);
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back(
            [&store, &last_id, &frames_done, r, expected_faces,
             kFrames, kRaysPerFrame] {
                for (int frame = 0; frame < kFrames; ++frame) {
                    auto version = store.acquire();
                    if (version == nullptr) {
                        check(false, "async-live: reader saw an empty store");
                        continue;
                    }
                    // Stage 4 exit condition: the reader keeps traversing
                    // this version while the builder may publish a newer
                    // one. Consistency is checked against the acquired
                    // version's own geometry (D9), not the newest geometry.
                    check(version->face_count() == expected_faces,
                          "async-live: topology is unchanged");
                    check(version->id >= last_id[r],
                          "async-live: observed ids never go backwards");
                    last_id[r] = version->id;
                    run_version_ray_suite("async-live", *version,
                                          kRaysPerFrame,
                                          10000u + (unsigned)r * 1000u +
                                              (unsigned)frame);
                    ++frames_done;
                }
            });
    }

    // Writer: mutate the live geometry and request new versions while the
    // readers run. Paced writer: one request per "frame", each awaited
    // before the next mutation. Every request is the latest when its build
    // runs, so all versions publish (nothing obsolete, nothing dropped);
    // the readers get a steady stream of versions to traverse while newer
    // ones are built, and versions retired from the store are reclaimed
    // while readers may still hold them (Stage 4 exit condition, D6).
    for (int i = 0; i < kMutations; ++i) {
        const double s = 1.0 + 0.05 * i; // bounded absolute scaling
        for (std::size_t j = 0; j < live.vertices.size(); ++j) {
            live.vertices[j] = base[j] * s;
        }
        builder.request(live.vertices, live.faces, live.material);
        builder.wait_idle();
    }

    for (std::thread& t : readers) t.join();
    builder.wait_idle();

    check(frames_done.load() == kReaders * kFrames,
          "async-live: all reader frames ran");
    check(builder.published_count() == (unsigned)(kMutations + 1),
          "async-live: every version published");
    check(builder.discarded_count() == 0,
          "async-live: paced writer leaves nothing obsolete");

    // The final version must be internally consistent: BVH queries match a
    // linear scan over the same version's geometry (D9).
    auto final_version = store.acquire();
    check(final_version != nullptr, "async-live: final version present");
    if (final_version != nullptr) {
        check(final_version->bounds_valid(), "async-live: final bounds valid");
        run_version_ray_suite("async-final", *final_version, 200, 424242u);
    }

    std::printf("info: async builder published %llu, discarded %llu "
                "(%d reader frames)\n",
                (unsigned long long)builder.published_count(),
                (unsigned long long)builder.discarded_count(),
                kReaders * kFrames);
}

} // namespace

int main() {
    std::printf("== Stage 4: MeshVersion + SceneStore + AsyncBuilder ==\n");

    test_store_basics();
    test_version_queries_match_reference();
    test_snapshot_independence();
    test_reclamation_deterministic();
    test_concurrent_acquire_publish();
    test_lifetime_stress();
    test_reclamation_performance();
    test_async_builder_basics();
    test_async_builder_discards_obsolete_builds();
    test_async_builder_shutdown();
    test_async_builder_integration();

    const long long checks = g_checks.load();
    const int failures = g_failures.load();
    if (failures == 0) {
        std::printf("PASS: %lld checks, 0 failures\n", checks);
        return 0;
    }
    std::printf("FAIL: %lld checks, %d failures\n", checks, failures);
    return 1;
}
