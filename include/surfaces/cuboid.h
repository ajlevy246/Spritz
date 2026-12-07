#pragma once

#include "surfaces/surface.h"
#include "materials.h"

// Axis-aligned cuboid... for now
// - Rotation transformation will come later
class Cuboid : public Surface {
public:
    // ===== MEMBERS =====
    Vec3 min_p, max_p;

    // ===== CONSTRUCTORS =====
    Cuboid(Vec3 min_, Vec3 max_, Material* mat);

    // ===== METHODS =====
    struct Intersection hit(const Ray& ray, double t0, double t1) override;
    bool get_bounds(AABB& out) const override;
};