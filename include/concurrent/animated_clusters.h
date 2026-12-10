// animated_clusters.h
//
// This is an animated workload for stress testing and benchmarking 
// the concurrent BVH rebuilding. The idea is that as K clusters of 
// triangle 'soups' orbit a static position in the scene, we continually
// rebuild the BVH concurrently with rendering so that each frame sees
// an up-to-date acceleration structure.
//
// At a frame t, each cluster is transformed as:
//
//  vertex position = center(t) + R(t) * offset
//
// - where center(t) follows a Lissajous orbit (for the given cluster). 
// - where R(t) is a rotation (Rodrigues formula) about the cluster's random axis
// this motion yields an interesting benchmark since clusters will approach,
// separate, cross, and occlude one another.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "raytracing/vec3.h"
#include "surfaces/mesh.h" // TriangularMesh and TriangularFace

class AnimatedClusters {
public:
    struct Config {
        std::size_t clusters = 4;             // K
        std::size_t faces_per_cluster = 1024; // soup faces per cluster
        unsigned seed = 20261209;             // RNG seed for geometry and motion

        // defaults
        double cluster_radius = 1.0;   // soup blob radius (per cluster)
        double base_spread = 2.5;      // cluster bases
        double orbit_amplitude = 2.0;  // Lissajous amplitude
        double spin_rate = 0.02;       // base spin rate (radians per frame)
    };

    explicit AnimatedClusters(const Config& config);

    // Build the same workload but with a loaded .obj mesh. 
    // Faces are assigned to clusters by sorting their centroids along the bounding box's longest axis
    // before following the same orbit as the soups.
    static AnimatedClusters from_mesh(const TriangularMesh& mesh,
                                      std::size_t clusters,
                                      unsigned seed,
                                      double orbit_scale = 0.5,
                                      double spin_rate = 0.02);

    // Face topology is the same for every frame. 
    const std::vector<TriangularFace>& faces() const { return faces_; }

    std::size_t face_count() const { return faces_.size(); }
    std::size_t vertex_count() const { return vertex_offsets_.size(); }
    std::size_t cluster_count() const { return clusters_.size(); }

    // Write the frame's vertices in place.
    void fill_vertices(std::vector<Vec3>& out, std::int64_t frame) const;

    // The distance from the origin the camera is placed.
    double extent_radius() const { return extent_radius_; }

private:
    // Used by from_mesh, which fills the members directly.
    AnimatedClusters() = default;

    struct Cluster {
        Vec3 base;       // static orbit center
        Vec3 amplitude;  // per-axis Lissajous amplitude
        Vec3 frequency;  // per-axis angular frequency (radians per frame)
        Vec3 phase;      // per-axis phase offset
        Vec3 spin_axis;  // unit rotation axis
        double spin_rate = 0.0; // signed spin rate (radians per frame)
    };

    std::vector<Cluster> clusters_;
    std::vector<Vec3> vertex_offsets_; // concatenated over clusters
    // cluster_vstart_[c] is the first offset index of cluster c; the size
    // is clusters_.size() + 1. Vertices of cluster c are the range
    // [cluster_vstart_[c], cluster_vstart_[c + 1]).
    std::vector<std::size_t> cluster_vstart_;
    std::vector<TriangularFace> faces_;
    double extent_radius_ = 0.0;
};