// animated_clusters.cpp

#include "concurrent/animated_clusters.h"

#include <algorithm>
#include <cmath>
#include <random>
#include <stdexcept>

namespace {

constexpr double PI = 3.14159265358979323846;

// Choose a random point in a ball of given radius.
Vec3 random_in_ball(std::mt19937_64& rng, double radius) {
    std::uniform_real_distribution<double> u(-1.0, 1.0);
    std::uniform_real_distribution<double> r(0.0, 1.0);
    for (;;) {
        Vec3 p(u(rng), u(rng), u(rng));
        const double l2 = p.length_sq();
        if (l2 > 1.0) continue;
        if (l2 == 0.0) return Vec3(0.0, 0.0, 0.0);
        return p * (radius * std::cbrt(r(rng)) / std::sqrt(l2));
    }
}

// Choose a random unit vector.
Vec3 random_unit_vector(std::mt19937_64& rng) {
    std::uniform_real_distribution<double> u(-1.0, 1.0);
    for (;;) {
        Vec3 v(u(rng), u(rng), u(rng));
        const double l2 = v.length_sq();
        if (l2 > 1e-12 && l2 <= 1.0) {
            return v * (1.0 / std::sqrt(l2));
        }
    }
}

} // namespace

AnimatedClusters::AnimatedClusters(const Config& config) {
    std::mt19937_64 rng(config.seed);
    std::uniform_real_distribution<double> u01(0.0, 1.0);
    std::uniform_real_distribution<double> u2pi(0.0, 2.0 * PI);
    std::uniform_real_distribution<double> usign(-1.0, 1.0);

    const std::size_t verts_per_cluster = 3 * config.faces_per_cluster;

    clusters_.reserve(config.clusters);
    vertex_offsets_.reserve(config.clusters * verts_per_cluster);
    faces_.reserve(config.clusters * config.faces_per_cluster);
    cluster_vstart_.reserve(config.clusters + 1);
    cluster_vstart_.push_back(0);

    double extent = 0.0;

    for (std::size_t c = 0; c < config.clusters; ++c) {
        Cluster cl;
        cl.base = random_in_ball(rng, config.base_spread);

        // For each axis, compute the Lissajous formula.  
        double amp[3], freq[3], phase[3];
        for (int a = 0; a < 3; ++a) {
            const double sign = usign(rng) < 0.0 ? -1.0 : 1.0;
            amp[a] = config.orbit_amplitude * (0.5 + u01(rng)) * sign;
            freq[a] = 0.015 + 0.035 * u01(rng); // radians per frame
            phase[a] = u2pi(rng);
        }
        cl.amplitude = Vec3(amp[0], amp[1], amp[2]);
        cl.frequency = Vec3(freq[0], freq[1], freq[2]);
        cl.phase = Vec3(phase[0], phase[1], phase[2]);

        cl.spin_axis = random_unit_vector(rng);
        const double spin_sign = usign(rng) < 0.0 ? -1.0 : 1.0;
        cl.spin_rate = config.spin_rate * (0.5 + u01(rng)) * spin_sign;

        const double center_bound = cl.base.length() + cl.amplitude.length();
        extent = std::max(extent, center_bound + config.cluster_radius);

        clusters_.push_back(cl);

        // Soup offsets for each cluster. The face indices are in reference to that soup.
        for (std::size_t f = 0; f < config.faces_per_cluster; ++f) {
            const std::size_t base_v = 3 * f;
            for (int k = 0; k < 3; ++k) {
                vertex_offsets_.push_back(
                    random_in_ball(rng, config.cluster_radius));
            }
            faces_.push_back({(int)(cluster_vstart_.back() + base_v),
                              (int)(cluster_vstart_.back() + base_v + 1),
                              (int)(cluster_vstart_.back() + base_v + 2)});
        }
        cluster_vstart_.push_back(vertex_offsets_.size());
    }

    extent_radius_ = extent;
}

AnimatedClusters AnimatedClusters::from_mesh(const TriangularMesh& mesh,
                                             std::size_t clusters,
                                             unsigned seed,
                                             double orbit_scale,
                                             double spin_rate) {
    if (clusters == 0 || mesh.faces.empty() || mesh.faces.size() < clusters) {
        throw std::invalid_argument(
            "AnimatedClusters::from_mesh: need at least one face per cluster");
    }

    // Recenter on the origin
    const AABB& box = mesh.bounding_box;
    const Vec3 box_center = (box.minv + box.maxv) * 0.5;
    const double mesh_radius = 0.5 * (box.maxv - box.minv).length();

    // Assign faces to clusters: 
    // 1. sort face centroids along the bounding box's
    // longest axis
    // 2. cut into equal-count bands
    const Vec3 extent = box.maxv - box.minv;
    const int axis = extent.x >= extent.y && extent.x >= extent.z
                         ? 0
                         : (extent.y >= extent.z ? 1 : 2);
    const std::size_t n_faces = mesh.faces.size();
    std::vector<std::size_t> order(n_faces);
    std::vector<double> keys(n_faces);
    for (std::size_t f = 0; f < n_faces; ++f) {
        const TriangularFace& fc = mesh.faces[f];
        const Vec3 c = (mesh.vertices[fc.idx0] + mesh.vertices[fc.idx1] +
                        mesh.vertices[fc.idx2]) / 3.0 - box_center;
        keys[f] = c[axis];
        order[f] = f;
    }
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a,
                                                     std::size_t b) {
        return keys[a] < keys[b];
    });

    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> u01(0.0, 1.0);
    std::uniform_real_distribution<double> u2pi(0.0, 2.0 * PI);
    std::uniform_real_distribution<double> usign(-1.0, 1.0);

    AnimatedClusters wl;
    wl.clusters_.reserve(clusters);
    wl.vertex_offsets_.reserve(3 * n_faces);
    wl.faces_.reserve(n_faces);
    wl.cluster_vstart_.reserve(clusters + 1);
    wl.cluster_vstart_.push_back(0);

    double extent_radius = 0.0;

    for (std::size_t c = 0; c < clusters; ++c) {
        const std::size_t begin = c * n_faces / clusters;
        const std::size_t end = (c + 1) * n_faces / clusters;

        // Recentered vertex positions of this band's faces (three
        // per face are unshared, as in the soup layout).
        std::vector<Vec3> pos;
        pos.reserve(3 * (end - begin));
        for (std::size_t f = begin; f < end; ++f) {
            const TriangularFace& fc = mesh.faces[order[f]];
            pos.push_back(mesh.vertices[fc.idx0] - box_center);
            pos.push_back(mesh.vertices[fc.idx1] - box_center);
            pos.push_back(mesh.vertices[fc.idx2] - box_center);
        }

        // Cluster orbit center is the band's centroid.
        Vec3 sum(0.0, 0.0, 0.0);
        for (const Vec3& p : pos) sum = sum + p;
        Cluster cl;
        cl.base = sum / static_cast<double>(pos.size());


        // Lissajous orbit centered around model
        double amp[3], freq[3], phase[3];
        for (int a = 0; a < 3; ++a) {
            const double sign = usign(rng) < 0.0 ? -1.0 : 1.0;
            amp[a] = orbit_scale * mesh_radius * (0.5 + u01(rng)) * sign;
            freq[a] = 0.015 + 0.035 * u01(rng); // radians per frame
            phase[a] = u2pi(rng);
        }
        cl.amplitude = Vec3(amp[0], amp[1], amp[2]);
        cl.frequency = Vec3(freq[0], freq[1], freq[2]);
        cl.phase = Vec3(phase[0], phase[1], phase[2]);

        cl.spin_axis = random_unit_vector(rng);
        const double spin_sign = usign(rng) < 0.0 ? -1.0 : 1.0;
        cl.spin_rate = spin_rate * (0.5 + u01(rng)) * spin_sign;

        double max_offset = 0.0;
        for (Vec3& p : pos) {
            p = p - cl.base;
            max_offset = std::max(max_offset, p.length());
        }
        const double center_bound = cl.base.length() + cl.amplitude.length();
        extent_radius = std::max(extent_radius, center_bound + max_offset);

        const std::size_t base_v = wl.vertex_offsets_.size();
        for (const Vec3& p : pos) wl.vertex_offsets_.push_back(p);
        for (std::size_t f = 0; f < pos.size() / 3; ++f) {
            wl.faces_.push_back({(int)(base_v + 3 * f),
                                 (int)(base_v + 3 * f + 1),
                                 (int)(base_v + 3 * f + 2)});
        }

        wl.clusters_.push_back(cl);
        wl.cluster_vstart_.push_back(wl.vertex_offsets_.size());
    }

    wl.extent_radius_ = extent_radius;
    return wl;
}

void AnimatedClusters::fill_vertices(std::vector<Vec3>& out,
                                     std::int64_t frame) const {
    const double t = static_cast<double>(frame);

    for (std::size_t c = 0; c < clusters_.size(); ++c) {
        const Cluster& cl = clusters_[c];
        // Orbit center at this frame.
        const Vec3 center(
            cl.base.x + cl.amplitude.x * std::sin(cl.frequency.x * t + cl.phase.x),
            cl.base.y + cl.amplitude.y * std::sin(cl.frequency.y * t + cl.phase.y),
            cl.base.z + cl.amplitude.z * std::sin(cl.frequency.z * t + cl.phase.z));

        // Rotate about the cluster's spin axis with Rodrigues' formula
        //   R*o = o*cos + (k x o)*sin + k*(k.o)*(1 - cos)
        const double angle = cl.spin_rate * t;
        const double ca = std::cos(angle);
        const double sa = std::sin(angle);
        const Vec3& k = cl.spin_axis;

        for (std::size_t i = cluster_vstart_[c]; i < cluster_vstart_[c + 1]; ++i) {
            const Vec3& o = vertex_offsets_[i];
            const Vec3 rotated = o * ca + k.cross(o) * sa +
                                 k * (k.dot(o) * (1.0 - ca));
            out[i] = center + rotated;
        }
    }
}