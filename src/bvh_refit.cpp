// bvh_refit.cpp
//
// BVH refit code: refresh bounds after a vertex mutation (tree topology doesn't change).
// 
// Methods:
// - refit_bvh()
//      A sequential bottom-up refit. 
// - refit_bvh_barrier()
//      Parallel refit. Disjoint complete-subtree chunks are refitted by a threadpool.
//      They're synchronized with calls to pool.wait() as a barrier, and then remaining
//      ancestors are completed by the calling thread.
// - refit_bvh_atomic()
//      Another parallel refit implementation, but here, groups of leaves are organized
//      into jobs. When the leaves are complete, the task is propagated upwards using
//      arrival counters at each internal node. The last arrival to reach an internal node
//      is then in charge of recomputing the children's bounds.
//
// Invariants:
//  These methods rely on some invariants of the BVH implementation, so I've restated them here:
//      1. Pre-order numbering: nodes are allocated before their children. 
//          Since we use a flat BVH implementation, this means that a parent's
//          index is always smaller than its children's. The subtree of node i
//          occupies the array range  [i, i + subtree_size(i)].
//
//      2. Iterating over the BVH array in reverse over a range that contains a node's descendants 
//          is thus guaranteed to process the children before the parents! This allows us to avoid
//          the need for a stack or a second loop.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <vector>

#include "concurrent/thread_pool.h"
#include "surfaces/mesh.h"

namespace {

// True when every component of the box is finite.
bool box_finite(const AABB& b) {
    return std::isfinite(b.minv.x) && std::isfinite(b.minv.y) && std::isfinite(b.minv.z) &&
           std::isfinite(b.maxv.x) && std::isfinite(b.maxv.y) && std::isfinite(b.maxv.z);
}

// True when the box is correctly oriented: (i.e. min <= max for each axis)
bool box_oriented(const AABB& b) {
    return b.minv.x <= b.maxv.x && b.minv.y <= b.maxv.y && b.minv.z <= b.maxv.z;
}

// True when `inner` is fully contained in `outer` (componentwise).
bool encloses(const AABB& outer, const AABB& inner) {
    return outer.minv.x <= inner.minv.x && outer.minv.y <= inner.minv.y && outer.minv.z <= inner.minv.z &&
           outer.maxv.x >= inner.maxv.x && outer.maxv.y >= inner.maxv.y && outer.maxv.z >= inner.maxv.z;
}

// Refresh the mesh-wide bounding box from the current vertices.
void refresh_mesh_bounds(TriangularMesh& mesh) {
    mesh.bounding_box = AABB();
    for (const Vec3& v : mesh.vertices) {
        mesh.bounding_box.extend(v);
    }
}

// One chunk of the node array: the contiguous pre-order range [begin, end)
// of a complete subtree.
struct RefitChunk {
    std::size_t begin;
    std::size_t end;
};

// Sentinel for "no parent"; i.e. for the root or other nodes without a parent.
constexpr std::size_t NO_PARENT = static_cast<std::size_t>(-1);

// Process-wide overlap guard. Refit runs at frame boundaries, one refit at
// a time; a second concurrent entry is a caller error, and the guard turns
// it into a loud failure instead of interleaved writes to the same nodes.
// Held for the whole call (including pool.wait()), so a refused entry can
// never touch the mesh. Per-mesh guards are deferred to the later stages.

// The implementations here are designed to run in between frame renders. 
// A refitting thread should hold this flag so that no two threads can 
//   run a refit at the same time.
std::atomic_flag g_refit_in_flight = ATOMIC_FLAG_INIT;

class RefitInFlight {
public:
    RefitInFlight() {
        if (g_refit_in_flight.test_and_set(std::memory_order_acquire)) {
            throw std::runtime_error(
                "refit: another refit is already in flight");
        }
    }
    ~RefitInFlight() {
        g_refit_in_flight.clear(std::memory_order_release);
    }
    RefitInFlight(const RefitInFlight&) = delete;
    RefitInFlight& operator=(const RefitInFlight&) = delete;
};

} // namespace

// Recompute node i's bounds from the current geometry.
// A leaf re-computes each of its prims' bounds from the CURRENT vertices, 
//   then takes the union.
void TriangularMesh::refit_node(std::size_t i) {
    TriNode& node = tri_nodes[i];

    if (node.is_leaf()) {
        AABB bounds;
        for (std::size_t j = node.first; j < node.first + node.count; ++j) {
            const TriangularFace& f = faces[tri_prims[j].face];
            const AABB prim = AABB::from_triangle(
                vertices[f.idx0], vertices[f.idx1], vertices[f.idx2]);
            tri_prims[j].bounds = prim;
            bounds.extend(prim);
        }
        node.bounds = bounds;

        // tri_prims[j].centroid is deliberately left.
    }
    else {
        AABB bounds;
        bounds.extend(tri_nodes[node.left].bounds);
        bounds.extend(tri_nodes[node.right].bounds);
        node.bounds = bounds;
    }
}

// Sequential refit: just sweep in reverse over the node array.
void TriangularMesh::refit_bvh() {
    if (tri_nodes.empty()) return;

    refresh_mesh_bounds(*this);

    for (std::size_t i = tri_nodes.size(); i-- > 0; ) {
        refit_node(i);
    }
}

bool TriangularMesh::bounds_valid() const {
    for (const TriNode& node : tri_nodes) {
        if (!box_finite(node.bounds) || !box_oriented(node.bounds)) return false;

        if (node.is_leaf()) {
            for (std::size_t j = node.first; j < node.first + node.count; ++j) {
                const AABB& prim = tri_prims[j].bounds;
                if (!box_finite(prim) || !box_oriented(prim)) return false;
                if (!encloses(node.bounds, prim)) return false;
            }
        }
        else {
            if (!encloses(node.bounds, tri_nodes[node.left].bounds)) return false;
            if (!encloses(node.bounds, tri_nodes[node.right].bounds)) return false;
        }
    }
    return true;
}

// Barrier-based parallel refit.
// 
// 1. Plans the split by first computing the size of each subtree bottom-up,
//   and then using a greedy top-down cut to chunk the tree to split 
//   across workers.
//
// 2. Refits the tree in chunks. Submits to a threadpool each chunk.
//   Each chunk is processed bottom-up in parallel (the chunks are
//   independent subtrees).
//   
// 3. Each thread waits for all chunks to finish with pool.wait().
//   Then the ancestors are processed: each one's children are either a chunk 
//   subtree (which finished before the barrier) or another uncovered node (which
//   would have finished in the same pass, since children have higher indices
//   than parents).   
void TriangularMesh::refit_bvh_barrier(ThreadPool& pool) {
    const std::size_t n = tri_nodes.size();
    if (n == 0) return;

    refresh_mesh_bounds(*this);

    // ---- Phase 1: plan the split.

    // Subtree sizes, bottom-up (children always have higher indices).
    std::vector<std::size_t> subtree(n);
    for (std::size_t i = n; i-- > 0; ) {
        const TriNode& node = tri_nodes[i];
        subtree[i] = node.is_leaf()
                         ? 1
                         : 1 + subtree[node.left] + subtree[node.right];
    }

    // Aim for ~2*worker_count chunks: enough parallelism to spread the
    // work, big enough chunks to minimize overhead.
    const std::size_t target =
        std::max<std::size_t>(1, n / (2 * pool.worker_count()));

    std::vector<RefitChunk> chunks;      // disjoint, sorted by begin
    std::vector<std::size_t> uncovered;  // ancestors above the cut, ascending
    std::vector<std::size_t> stack{0};
    while (!stack.empty()) {
        const std::size_t i = stack.back();
        stack.pop_back();

        if (subtree[i] <= target) {
            // Whole subtree fits inside the target; leave as one chunk.
            chunks.push_back({i, i + subtree[i]});
            continue;
        }

        // Too big: uncovered ancestor. Cut through into the children.
        uncovered.push_back(i);
        stack.push_back(tri_nodes[i].right);
        stack.push_back(tri_nodes[i].left);
    }

    // ---- Phase 2: process chunks in the pool.

    std::vector<std::function<void()>> jobs;
    jobs.reserve(chunks.size());
    for (const RefitChunk& chunk : chunks) {
        jobs.emplace_back([this, begin = chunk.begin, end = chunk.end] {
            for (std::size_t i = end; i-- > begin; ) {
                refit_node(i);
            }
        });
    }
    pool.submit(std::move(jobs));

    // ---- Phase 3: barrier! (then process the ancestors)

    pool.wait();

    for (std::size_t k = uncovered.size(); k-- > 0; ) {
        refit_node(uncovered[k]);
    }
}

// Atomic-arrival-counter parallel refit.
// 
// 1. Plans the jobs. We start by collecting the leaves' indices separately.
//   In a thread-local variable, each internal node gets an arrival counter
//   that's set to 2 (one for each child subtree). Leaves are then chunked into
//   groups.
//
// 2. Each job refits its leaves, and then continues upward, decrementing 
//   the parent's arrival counter. If a thread observes a 1 before decrementing,
//   then it was the last thread to arrive and can compute the internal node's 
//   new bounds. 
//
// 3. Worker threads call pool.wait() after finishing, so we know that the 
//   job is complete when the barrier returns.
void TriangularMesh::refit_bvh_atomic(ThreadPool& pool) {
    const std::size_t n = tri_nodes.size();
    if (n == 0) return;

    RefitInFlight guard; // throws if another refit is in running in the same process

    refresh_mesh_bounds(*this);

    // ---- Phase 1: initialize parent map, leaf list, and arrival counters.

    std::vector<std::size_t> parent(n, NO_PARENT);
    std::vector<std::atomic<uint32_t>> counters(n);
    std::vector<std::size_t> leaves;
    leaves.reserve(n);

    for (std::size_t i = 0; i < n; ++i) {
        const TriNode& node = tri_nodes[i];
        if (node.is_leaf()) {
            leaves.push_back(i);
        }
        else {
            parent[node.left] = i;
            parent[node.right] = i;
            counters[i].store(2, std::memory_order_relaxed);
        }
    }

    // ---- Phase 2: one leaf-group job each.

    const std::size_t target =
        std::max<std::size_t>(1, leaves.size() / (8 * pool.worker_count()));

    std::vector<std::function<void()>> jobs;
    jobs.reserve((leaves.size() + target - 1) / target);
    for (std::size_t begin = 0; begin < leaves.size(); begin += target) {
        const std::size_t end = std::min(begin + target, leaves.size());
        jobs.emplace_back([this, &parent, &counters, &leaves, begin, end] {
            for (std::size_t k = begin; k < end; ++k) {
                std::size_t cur = leaves[k];
                refit_node(cur); // leaf and its primitives
                for (;;) {
                    const std::size_t p = parent[cur];
                    if (p == NO_PARENT) break; // cur is the root
                    // If this was the last arrival (old value 1), we pick
                    // up the other child's writes and the parent can be
                    // computed now.
                    if (counters[p].fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        refit_node(p); // internal node; both children are final
                        cur = p;       // continue the walk upward
                    }
                    else {
                        break; // first arrival so wait for the other child
                    }
                }
            }
        });
    }
    pool.submit(std::move(jobs));

    // ---- Phase 3: wait() is the completion barrier (see above).
    pool.wait();
}