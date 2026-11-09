// axis-aligned bounding boxes for acceleration structures
#pragma once

#include <limits>
#include <algorithm>

#include "raytracing/vec3.h"
#include "raytracing/ray.h"
#include <cmath>
#include <iostream>

class AABB {
public:
    // ===== MEMBERS =====
    Vec3 minv;
    Vec3 maxv;

    // ===== CONSTRUCTORS =====
    AABB(Vec3 min_v, Vec3 max_v) {
        minv = min_v;
        maxv = max_v;
    }

    AABB() {
        minv = Vec3(std::numeric_limits<double>::max());
        maxv = Vec3(std::numeric_limits<double>::lowest());
    }

    // ===== METHODS =====
    bool intersect(const Ray& ray, double t0, double t1) const {
        double tmin = t0;
        double tmax = t1;

        auto slab = [&](double o, double d, double minv, double maxv) {
            if (std::abs(d) < 1e-8) {
                // Ray parallel to slab
                if (o < minv || o > maxv) return false;
                return true;
            }
            double invD = 1.0 / d;
            double t0s = (minv - o) * invD;
            double t1s = (maxv - o) * invD;
            if (t0s > t1s) std::swap(t0s, t1s);
            tmin = std::max(tmin, t0s);
            tmax = std::min(tmax, t1s);
            return tmin <= tmax;
        };

        if (!slab(ray.o.x, ray.d.x, minv.x, maxv.x)) return false;
        if (!slab(ray.o.y, ray.d.y, minv.y, maxv.y)) return false;
        if (!slab(ray.o.z, ray.d.z, minv.z, maxv.z)) return false;

        return true;
    }

    // ===== UTILS =====
    void extend(const Vec3& p) {
        minv.x = std::min(minv.x, p.x);
        minv.y = std::min(minv.y, p.y);
        minv.z = std::min(minv.z, p.z);
        maxv.x = std::max(maxv.x, p.x);
        maxv.y = std::max(maxv.y, p.y);
        maxv.z = std::max(maxv.z, p.z);
    }

    void extend(const AABB& other) {
        minv.x = std::min(minv.x, other.minv.x);
        minv.y = std::min(minv.y, other.minv.y);
        minv.z = std::min(minv.z, other.minv.z);
        maxv.x = std::max(maxv.x, other.maxv.x);
        maxv.y = std::max(maxv.y, other.maxv.y);
        maxv.z = std::max(maxv.z, other.maxv.z);
    }

    Vec3 centroid() const {
        return (minv + maxv) * 0.5;
    }

    // Longest axis: 0=x, 1=y, 2=z (spatial-median split axis).
    int longest_axis() const {
        double ex = maxv.x - minv.x, ey = maxv.y - minv.y, ez = maxv.z - minv.z;
        if (ex >= ey && ex >= ez) return 0;
        if (ey >= ez) return 1;
        return 2;
    }

    // Surface area, used for SAH-style quality/degradation curves; 0 for empty boxes.
    double area() const {
        double ex = maxv.x - minv.x, ey = maxv.y - minv.y, ez = maxv.z - minv.z;
        if (ex <= 0.0 || ey <= 0.0 || ez <= 0.0) return 0.0;
        return 2.0 * (ex * ey + ey * ez + ez * ex);
    }

    static AABB from_triangle(const Vec3& a, const Vec3& b, const Vec3& c) {
        AABB box;
        box.extend(a);
        box.extend(b);
        box.extend(c);
        return box;
    }
};