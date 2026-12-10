// animated_clusters.cpp

#include "concurrent/animated_clusters.h"

#include <cmath>
#include <random>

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

    verts_per_cluster_ = 3 * config.faces_per_cluster;

    clusters_.reserve(config.clusters);
    vertex_offsets_.reserve(config.clusters * verts_per_cluster_);
    faces_.reserve(config.clusters * config.faces_per_cluster);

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
        const std::size_t base_v = c * verts_per_cluster_;
        for (std::size_t f = 0; f < config.faces_per_cluster; ++f) {
            for (int k = 0; k < 3; ++k) {
                vertex_offsets_.push_back(
                    random_in_ball(rng, config.cluster_radius));
            }
            faces_.push_back({(int)(base_v + 3 * f),
                              (int)(base_v + 3 * f + 1),
                              (int)(base_v + 3 * f + 2)});
        }
    }

    extent_radius_ = extent;
}

void AnimatedClusters::fill_vertices(std::vector<Vec3>& out,
                                     std::int64_t frame) const {
    const double t = static_cast<double>(frame);

    std::size_t v = 0;
    for (const Cluster& cl : clusters_) {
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

        for (std::size_t i = 0; i < verts_per_cluster_; ++i) {
            const Vec3& o = vertex_offsets_[v];
            const Vec3 rotated = o * ca + k.cross(o) * sa +
                                 k * (k.dot(o) * (1.0 - ca));
            out[v] = center + rotated;
            ++v;
        }
    }
}