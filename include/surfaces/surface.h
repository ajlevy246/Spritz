#pragma once

#include <vector>

#include "raytracing.h"

class Surface;
class Material;

struct Intersection;

class Surface { // Abstract base class for all Surfaces
public:
    Material* material;
    
    virtual Intersection hit(const Ray& ray, double t0, double t1) = 0;
    
    // returns false for surfaces with infinite bounds (i.e. Plane)
    virtual bool get_bounds(AABB& out) const {
        return false;
    }
};

struct Intersection {
    // ===== MEMBERS =====
    Material *mat;
    double t;
    Vec3 normal;

    // ===== CONSTRUCTORS =====
    Intersection() {
        t = INFINITY; // default Intersection denotes a miss
    }
    Intersection(Surface* hit_surface, double time, Vec3 intersection_normal) {
        mat = hit_surface->material;
        t = time;
        normal = intersection_normal;
    }
    Intersection(Material* hit_material, double time, Vec3 intersection_normal) {
        mat = hit_material;
        t = time;
        normal = intersection_normal;
    }
};