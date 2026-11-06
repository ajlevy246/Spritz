// axis-aligned bounding boxes for acceleration structures
#pragma once

#include <limits>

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
        minv = Vec3(std::numeric_limits<float>::max());
        maxv = Vec3(std::numeric_limits<float>::min());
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

};