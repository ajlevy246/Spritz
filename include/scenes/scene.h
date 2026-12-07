#pragma once

#include <vector>
#include <memory> // smart pointers
#include <atomic>

#include "cameras.h"
#include "lighting.h"
#include "raytracing.h"
#include "surfaces.h"

struct SceneVersion; // defined in bvh.h;

const int MAX_BOUNCES = 5;

class Scene {
public:
    // ===== MEMBERS =====
    std::shared_ptr<Camera> cam;
    std::vector<Surface*> objects;
    std::vector<Light*> lights;
    float* background_data; // loaded from .hdr file

    // BVH dispatch hook. If the hook is non-null, Scene::hit traverses the published
    // BVH version instead of using the default linear scan.
    // The owner of the scene version is reponsible for the SceneVersion and setting this hook.
    std::atomic<const SceneVersion*> active_version{nullptr};

    // ===== CONSTRUCTORS =====
    Scene();
    Scene(std::shared_ptr<Camera> camera);

    // ===== METHODS =====
    void load_background(const std::string  &filename);
    void add_surface(Surface* new_object);
    void add_light(Light* new_light);
    void set_camera(std::shared_ptr<Camera> new_camera);

    Vec3 project_background(const Ray& ray) const;
    Intersection hit(const Ray& ray, const double t0, const double t1) const;
    Vec3 shade_ray(const Ray& ray, int bounce) const;
    std::vector<Vec3> render(int width, int height) const;
    
private:
    int bg_width = 0;
    int bg_height = 0;
    int bg_channels = 0;
};

// class SurfaceGroup : public Surface {
// public:
//     // ===== MEMBERS =====
//     std::vector<Surface*> surfaces;

//     // ===== CONSTRUCTORS =====
//     SurfaceGroup() = default;
//     SurfaceGroup(const std::vector<Surface*>& init_surfaces) : surfaces(init_surfaces) {}

//     // ===== METHODS =====
//     void add_surface(Surface* s) { surfaces.push_back(s); }

//     Intersection hit(Ray ray, double t0, double t1) {
//         Intersection closest; // default t == INFINITY means no hit
//         for (Surface* s : surfaces) {
//             Intersection curr = s->hit(ray, t0, t1);
//             if (curr.t == INFINITY) continue;
//             closest = curr;
//             t1 = closest.t;
//         }
//         return closest;
//     }    
// };

