// Spritz interactive harness.
//
// The old main() rendered one hardcoded scene to one PNG and exited. This
// harness drives the same renderer from a terminal REPL (plus one-shot CLI
// flags and --script files), so scenes, cameras, materials, and the BVH
// acceleration structure can be tweaked and re-rendered without rebuilding.
//
// Usage:
//   ./spritz                                  interactive REPL (loads 'cornell')
//   ./spritz --script cmds.txt                run harness commands from a file
//   ./spritz --scene cornell --res 800x600 --out img.png --bvh
//                                             one-shot render, then exit
//   ./spritz --help
//
// The BVH toggle publishes/unpublishes a SceneVersion through
// Scene::active_version - the same hook the concurrent_bvh benchmark will
// use (see concurrent_bvh/IMPLEMENTATION.md, Stage 1). The harness owns the
// published version and every Surface it points at; nothing is mutated while
// a render is in flight.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <unistd.h> // isatty (prompt suppression when stdin is piped)
#include <sys/wait.h> // WEXITSTATUS (exit codes from system())

#include "imageio.h"
#include "cameras.h"
#include "scenes.h"
#include "surfaces.h"
#include "bvh.h"

// ===== SMALL HELPERS =====

namespace {

constexpr double kPi = 3.14159265358979323851;

std::string num(double d) {
    std::ostringstream os;
    os << std::setprecision(4) << d;
    return os.str();
}

std::string fmt_vec(const Vec3& v) {
    std::ostringstream os;
    os << "(" << num(v.x) << ", " << num(v.y) << ", " << num(v.z) << ")";
    return os.str();
}

bool parse_double(const std::string& s, double& out) {
    if (s.empty()) return false;
    try {
        size_t pos = 0;
        double d = std::stod(s, &pos);
        if (pos != s.size()) return false;
        out = d;
        return true;
    } catch (...) {
        return false;
    }
}

// Expand a leading '~' to $HOME, shell-style. Only a bare '~' and '~/...'
// are touched; anything else (~user, ordinary words) passes through.
std::string expand_tilde(const std::string& token) {
    if (token.empty() || token[0] != '~') return token;
    if (token.size() > 1 && token[1] != '/') return token;
    const char* home = std::getenv("HOME");
    if (!home) return token;
    return std::string(home) + token.substr(1);
}

std::vector<std::string> tokenize(const std::string& line) {
    std::vector<std::string> tokens;
    std::istringstream iss(line);
    std::string t;
    while (iss >> t) tokens.push_back(expand_tilde(t));
    return tokens;
}

// All materials defined in src/materials/material.cpp, by name.
const std::map<std::string, Material*>& material_registry() {
    static const std::map<std::string, Material*> registry = {
        {"amber_glass",  &amber_glass},  {"chrome",        &chrome},
        {"copper",       &copper},        {"diamond",       &diamond},
        {"dulled_chrome",&dulled_chrome},{"emerald",       &emerald},
        {"green_glass", &green_glass},   {"green_plastic", &green_plastic},
        {"frosted_glass",&frosted_glass},{"glass",         &glass},
        {"gold",         &gold},          {"jade",          &jade},
        {"lava",         &lava},          {"matte_clay",    &matte_clay},
        {"neon_blue",    &neon_blue},     {"red_plastic",   &red_plastic},
        {"ruby",         &ruby},          {"soap_bubble",   &soap_bubble},
        {"water",        &water},
    };
    return registry;
}

Material* find_material(const std::string& name) {
    auto it = material_registry().find(name);
    return it == material_registry().end() ? nullptr : it->second;
}

std::string material_name(const Material* m) {
    for (const auto& [name, mat] : material_registry()) {
        if (mat == m) return name;
    }
    return "<custom>";
}

std::string describe_surface(const Surface* s) {
    if (const auto* o = dynamic_cast<const Sphere*>(s))
        return "sphere r=" + num(o->r) + " center=" + fmt_vec(o->c);
    if (const auto* c = dynamic_cast<const Cuboid*>(s))
        return "cuboid " + fmt_vec(c->min_p) + " .. " + fmt_vec(c->max_p);
    if (const auto* p = dynamic_cast<const Plane*>(s))
        return "plane n=" + fmt_vec(p->n) + " p=" + fmt_vec(p->p);
    if (const auto* m = dynamic_cast<const TriangularMesh*>(s))
        return "mesh verts=" + std::to_string(m->vertices.size()) +
               " faces=" + std::to_string(m->faces.size()) +
               " tri_bvh=" + std::to_string(m->bvh_node_count()) + " nodes";
    if (const auto* t = dynamic_cast<const Triangle*>(s))
        return "triangle " + fmt_vec(t->v1) + " .. " + fmt_vec(t->v3);
    return "surface";
}

// ----- ffmpeg helpers (used by the 'animate' command) -----

// Single-quote a token for /bin/sh so arbitrary filenames reach ffmpeg safely.
std::string sh_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

bool ffmpeg_available() {
    static const bool ok = std::system("ffmpeg -version >/dev/null 2>&1") == 0;
    return ok;
}

// Encode the PNG sequence <prefix>_NNNN.png into <prefix>.mp4 with ffmpeg.
// Prefers H.264 via libx264; falls back to MPEG-4 on builds without it.
// yuv420p + faststart keeps the result playable in ordinary players.
// Throws on failure; raw frames are left on disk either way.
std::string encode_frames_to_mp4(const std::string& prefix, double fps) {
    const std::string out = prefix + ".mp4";
    const bool h264 = std::system("ffmpeg -hide_banner -loglevel error "
                                  "-h encoder=libx264 >/dev/null 2>&1") == 0;

    std::ostringstream fps_ss;
    fps_ss << std::setprecision(10) << fps;

    std::ostringstream cmd;
    cmd << "ffmpeg -hide_banner -loglevel error -y"
        << " -framerate " << fps_ss.str()
        << " -i " << sh_quote(prefix + "_%04d.png")
        << (h264 ? " -c:v libx264 -preset medium -crf 18"
                 : " -c:v mpeg4 -q:v 4")
        << " -pix_fmt yuv420p -movflags +faststart " << sh_quote(out);

    std::cout << "encoding video -> " << out << " ..." << std::flush;
    const int status = std::system(cmd.str().c_str());
    const int code = (status == -1) ? -1 : WEXITSTATUS(status);
    if (code != 0)
        throw std::runtime_error("ffmpeg failed (exit " + std::to_string(code) +
                                 "); raw frames kept as " + prefix + "_*.png");
    std::cout << " ok\n";
    return out;
}

} // namespace

// ===== HARNESS =====

class Harness {
public:
    Harness() { load_scene("cornell"); }

    // Run one command line. Returns false when the session should end.
    bool execute(const std::string& line) {
        auto t = tokenize(line);
        if (t.empty()) return true;
        const std::string& cmd = t[0];
        try {
            if (cmd == "quit" || cmd == "exit" || cmd == "q") return false;
            if (cmd == "help")                          { print_help(); }
            else if (cmd == "list")                     { cmd_list(); }
            else if (cmd == "scene")                    { cmd_scene(t); }
            else if (cmd == "add")                      { cmd_add(t); }
            else if (cmd == "remove")                   { cmd_remove(t); }
            else if (cmd == "move")                     { cmd_move(t); }
            else if (cmd == "material")                 { cmd_material(t); }
            else if (cmd == "camera")                   { cmd_camera(t); }
            else if (cmd == "bvh")                      { cmd_bvh(t); }
            else if (cmd == "render")                   { cmd_render(t); }
            else if (cmd == "animate")                  { cmd_animate(t); }
            else if (cmd == "time")                     { cmd_time(t); }
            else if (cmd == "background")               { cmd_background(t); }
            else if (cmd == "materials")                { cmd_materials(); }
            else if (cmd == "save")                     { cmd_save(t); }
            else if (cmd == "clear")                    { cmd_clear(); }
            else throw std::runtime_error("unknown command '" + cmd + "' (try 'help')");
        } catch (const std::exception& e) {
            std::cout << "error: " << e.what() << "\n";
        }
        return true;
    }

    // ----- public API for one-shot CLI mode -----

    void apply_scene_spec(const std::string& spec) {
        if (spec.rfind("mesh:", 0) == 0) load_scene("mesh", spec.substr(5));
        else load_scene(spec);
    }

    void load_background_checked(const std::string& file) {
        std::ifstream probe(file);
        if (!probe) throw std::runtime_error("cannot open background file '" + file + "'");
        scene->load_background(file);
        std::cout << "loaded background '" << file << "'\n";
    }

    void set_bvh_enabled(bool on) {
        bvh_enabled = on;
        if (on) rebuild_bvh(true);
        else publish_none();
    }

    void render_and_save(int w, int h, const std::string& out) {
        do_render(w, h, out, true);
    }

private:
    // ===== STATE =====

    std::unique_ptr<Scene> scene;
    std::vector<std::unique_ptr<Surface>> objects; // owned geometry
    std::vector<std::unique_ptr<Light>> lights;    // owned lights

    std::unique_ptr<SceneVersion> version; // published BVH, if any
    bool bvh_enabled = false;
    bool bvh_dirty = false;
    std::size_t leaf_size = 4;

    std::vector<Vec3> last_image;
    int last_w = 0, last_h = 0;
    double last_secs = 0.0;
    std::string last_out;

    // Camera state; rebuilt into the scene on demand (z is up).
    Vec3 cam_eye{0.0, 3.75, 1.5};
    Vec3 cam_look{0.0, 0.0, 1.5};
    double cam_fov = 114.0;
    double cam_aspect = 1.0;
    bool cam_aspect_locked = false;

    // Render settings (last render wins, so bare 'render' repeats it).
    int res_w = 800, res_h = 600;
    std::string out_path = "render.png";

    // ===== SCENE CONSTRUCTION =====

    std::shared_ptr<Camera> make_camera() const {
        return std::make_shared<PerspectiveCam>(cam_eye, cam_look, cam_aspect, cam_fov);
    }

    void reset_scene_state() {
        if (scene) scene->active_version.store(nullptr, std::memory_order_release);
        version.reset();
        objects.clear();
        lights.clear();
        scene.reset();
        bvh_dirty = false;
    }

    Surface* own(Surface* s) {
        objects.emplace_back(s);
        scene->add_surface(s);
        bvh_dirty = true;
        return s;
    }

    void add_light(Light* l) {
        lights.emplace_back(l);
        scene->add_light(l);
    }

    void load_scene(const std::string& name, const std::string& mesh_file = "") {
        const bool known = name == "cornell" || name == "spheres" ||
                           name == "bottle" || name == "empty" || name == "mesh";
        if (!known)
            throw std::runtime_error("unknown scene '" + name +
                                     "' (cornell | spheres | bottle | empty | mesh <file>)");
        if (name == "mesh" && mesh_file.empty())
            throw std::runtime_error("usage: scene mesh <file.obj>");

        reset_scene_state();
        scene = std::make_unique<Scene>(); // camera set at the end

        if (name == "cornell")      build_cornell();
        else if (name == "spheres") build_spheres();
        else if (name == "bottle")  build_bottle();
        else if (name == "empty")   build_empty();
        else                        build_mesh_scene(mesh_file);

        scene->set_camera(make_camera());
        std::cout << "loaded scene '" << name << "' (" << objects.size()
                  << " objects, " << lights.size() << " lights)\n";
    }

    void build_cornell() {
        cam_eye = Vec3(0, 3.75, 1.5); cam_look = Vec3(0, 0, 1.5);
        cam_fov = 114.0; cam_aspect = 1.0; cam_aspect_locked = false;

        own(new Cuboid(Vec3(1.5, 0, 0), Vec3(1.51, 3, 3), &green_plastic));   // left wall
        own(new Cuboid(Vec3(-1.5, 0, 0), Vec3(-1.49, 3, 3), &red_plastic));   // right wall
        own(new Cuboid(Vec3(-1.5, 0, -0.01), Vec3(1.5, 3, 0), &matte_clay));  // floor
        own(new Cuboid(Vec3(-1.5, 0, 3), Vec3(1.5, 3, 3.01), &matte_clay));   // ceiling
        own(new Cuboid(Vec3(-1.5, -0.01, 0), Vec3(1.5, 0, 3), &matte_clay));  // back wall
        own(new Sphere(0.5, Vec3(0, 2.5, 0.5), &glass));
        own(new Sphere(0.5, Vec3(0.75, 0.55, 0.5), &ruby));
        own(new Sphere(0.5, Vec3(-1, 1, 0.5), &chrome));
        own(new Triangle(Vec3(0, 0, 3), Vec3(-1.5, 0, 1.5), Vec3(-1.5, 1, 3), &gold));

        add_light(new PointLight(Vec3(0, 15, 0), Vec3(1), 90));
        add_light(new PointLight(Vec3(2, 5, 5), Vec3(1), 45));
    }

    void build_spheres() {
        cam_eye = Vec3(0, -5, 3); cam_look = Vec3(0, 0, 0.5);
        cam_fov = 60.0; cam_aspect = 1.0; cam_aspect_locked = false;

        own(new Plane(Vec3(0, 0, 1), Vec3(0, 0, 0), &matte_clay));

        const double xs[3] = {-1.5, 0.0, 1.5};
        const double ys[3] = {-1.5, 0.0, 1.5};
        Material* mats[9] = {&glass, &ruby, &gold,
                             &chrome, &diamond, &jade,
                             &neon_blue, &green_glass, &soap_bubble};
        int k = 0;
        for (double x : xs)
            for (double y : ys)
                own(new Sphere(0.5, Vec3(x, y, 0.5), mats[k++]));

        add_light(new PointLight(Vec3(3, -3, 5), Vec3(1), 80));
        add_light(new PointLight(Vec3(-4, 3, 4), Vec3(0.8, 0.8, 1.0), 40));
    }

    void build_bottle() {
        // Replicates the original hardcoded main() scene.
        cam_eye = Vec3(0, 3.75, 1.5); cam_look = Vec3(0, 0, 1.5);
        cam_fov = 114.0; cam_aspect = 1.0; cam_aspect_locked = false;

        own(new Cuboid(Vec3(-1.5, 0, -0.01), Vec3(1.5, 3, 0), &matte_clay));
        own(new Sphere(0.5, Vec3(0, 2.5, 0.5), &green_glass));

        add_light(new PointLight(Vec3(0, 15, 0), Vec3(1), 90));
    }

    void build_empty() {
        cam_eye = Vec3(0, -4, 2.5); cam_look = Vec3(0, 0, 0.5);
        cam_fov = 60.0; cam_aspect = 1.0; cam_aspect_locked = false;
        add_light(new PointLight(Vec3(2, -2, 4), Vec3(1), 60));
    }

    void build_mesh_scene(const std::string& file) {
        cam_look = Vec3(0, 0, 0.5);
        cam_fov = 60.0; cam_aspect = 1.0; cam_aspect_locked = false;

        Material* mat = resolve_material("default");
        auto* mesh = new TriangularMesh(file, mat); // throws if unreadable
        fit_mesh(mesh);                             // center + scale to ~2 units

        AABB bb;
        if (mesh->get_bounds(bb)) {
            Vec3 center = bb.centroid();
            cam_look = center;
            cam_eye = center + Vec3(0, -4, 2.5);
        }

        own(mesh);
        add_light(new PointLight(cam_look + Vec3(3, -3, 5), Vec3(1), 80));
    }

    static void fit_mesh(TriangularMesh* m) {
        if (m->vertices.empty()) return;
        AABB bb = m->bounding_box;
        Vec3 center = bb.centroid();
        double extent = std::max({bb.maxv.x - bb.minv.x,
                                  bb.maxv.y - bb.minv.y,
                                  bb.maxv.z - bb.minv.z});
        if (!(extent > 0.0)) return;
        double s = 2.0 / extent;
        for (Vec3& v : m->vertices) v = (v - center) * s;
        m->bounding_box = AABB();
        for (const Vec3& v : m->vertices) m->bounding_box.extend(v);
        m->rebuild_bvh(); // vertices moved: refresh the triangle-level BVH
    }

    Material* resolve_material(const std::string& name) {
        if (name.empty() || name == "default") return &matte_clay;
        Material* m = find_material(name);
        if (!m) throw std::runtime_error("unknown material '" + name + "' (see 'materials')");
        return m;
    }

    // ===== BVH PUBLICATION =====

    void rebuild_bvh(bool verbose) {
        version = std::make_unique<SceneVersion>(scene->objects, leaf_size);
        scene->active_version.store(version.get(), std::memory_order_release);
        bvh_dirty = false;
        if (verbose) {
            std::cout << "bvh: built " << version->bvh.node_count() << " nodes, "
                      << version->bvh.bounded_primitive_count() << " bounded, "
                      << version->bvh.unbounded_primitive_count() << " unbounded "
                      << "(leaf size " << leaf_size << ")\n";
        }
    }

    void publish_none() {
        scene->active_version.store(nullptr, std::memory_order_release);
        version.reset();
        bvh_dirty = false;
    }

    void ensure_bvh() {
        if (!bvh_enabled) return;
        if (!version || bvh_dirty) rebuild_bvh(false);
    }

    void apply_render_aspect(int w, int h) {
        if (cam_aspect_locked) return;
        cam_aspect = static_cast<double>(w) / static_cast<double>(h);
        scene->set_camera(make_camera());
    }

    // ===== RENDERING =====

    void do_render(int w, int h, const std::string& out, bool save) {
        if (w <= 0 || h <= 0) throw std::runtime_error("render size must be positive");
        ensure_bvh();
        apply_render_aspect(w, h);

        std::cout << "rendering " << w << "x" << h
                  << (bvh_enabled ? " [bvh]" : " [linear]") << " ... " << std::flush;
        auto t0 = std::chrono::steady_clock::now();
        last_image = scene->render(w, h);
        auto t1 = std::chrono::steady_clock::now();
        last_secs = std::chrono::duration<double>(t1 - t0).count();

        res_w = w; res_h = h; last_out = out;
        if (save) {
            save_png_from_vec(last_image, w, h, out);
            std::cout << num(last_secs) << " s -> " << out << "\n";
        } else {
            std::cout << num(last_secs) << " s\n";
        }
    }

    Vec3 scene_center() const {
        AABB bb;
        bool any = false;
        for (const auto& o : objects) {
            AABB b;
            if (o->get_bounds(b)) { bb.extend(b); any = true; }
        }
        if (!any) return cam_look;
        return bb.centroid();
    }

    // ===== COMMANDS =====

    void print_help() {
        std::cout <<
            "Commands:\n"
            "  help                              this text\n"
            "  list                              scene contents and state\n"
            "  scene <name>                      cornell | spheres | bottle | empty\n"
            "  scene mesh <file.obj> [mat]       load an .obj (auto-centered/scaled)\n"
            "  add sphere <r> <x> <y> <z> [mat]\n"
            "  add cube <x0> <y0> <z0> <x1> <y1> <z1> [mat]\n"
            "  add plane <nx> <ny> <nz> <px> <py> <pz> [mat]\n"
            "  add mesh <file.obj> [mat]\n"
            "  add light <x> <y> <z> [intensity] [r g b]\n"
            "  remove object <i> | remove light <i>\n"
            "  move object <i> <x> <y> <z>       sphere: set center; others: translate\n"
            "  move light <i> <x> <y> <z>        set light position\n"
            "  material <i> <name>               assign material (see 'materials')\n"
            "  camera eye|look <x> <y> <z>       camera position / target\n"
            "  camera fov <deg> | aspect <a>     aspect locks automatically once set\n"
            "  bvh on|off|rebuild|leaf <n>       acceleration structure (off = linear)\n"
            "  render [w h] [file.png]           render + save (default 800x600)\n"
            "  animate <n> <prefix> [radius] [fps]\n"
            "                                    n turntable frames -> <prefix>.mp4\n"
            "  time [n]                          render n times, report timings (no save)\n"
            "  background <file.hdr>             HDR environment background\n"
            "  materials                         list material names\n"
            "  save <file.png>                   save the last render\n"
            "  clear                             remove all objects and lights\n"
            "  quit | exit | q                   leave\n"
            "\n"
            "Notes:\n"
            "  - z is up; default material is matte_clay.\n"
            "  - scene edits mark the BVH dirty; it rebuilds on the next render.\n"
            "  - 'time' is the BVH-vs-linear measurement tool: toggle with 'bvh'.\n";
    }

    void cmd_list() {
        std::cout << "camera: eye=" << fmt_vec(cam_eye) << " look=" << fmt_vec(cam_look)
                  << " fov=" << num(cam_fov) << " aspect=" << num(cam_aspect)
                  << (cam_aspect_locked ? " (locked)" : " (auto)") << "\n";
        std::cout << "objects (" << objects.size() << "):\n";
        for (std::size_t i = 0; i < objects.size(); ++i) {
            Surface* s = objects[i].get();
            std::cout << "  [" << i << "] " << describe_surface(s)
                      << "  material=" << material_name(s->material) << "\n";
        }
        std::cout << "lights (" << lights.size() << "):\n";
        for (std::size_t i = 0; i < lights.size(); ++i) {
            if (auto* p = dynamic_cast<PointLight*>(lights[i].get())) {
                std::cout << "  [" << i << "] point pos=" << fmt_vec(p->position)
                          << " intensity=" << num(p->intensity)
                          << " color=" << fmt_vec(p->color) << "\n";
            } else {
                std::cout << "  [" << i << "] light\n";
            }
        }
        if (!bvh_enabled) {
            std::cout << "bvh: off (linear scan)\n";
        } else if (version) {
            std::cout << "bvh: on" << (bvh_dirty ? " [dirty]" : "")
                      << " nodes=" << version->bvh.node_count()
                      << " bounded=" << version->bvh.bounded_primitive_count()
                      << " unbounded=" << version->bvh.unbounded_primitive_count()
                      << " leaf=" << leaf_size << "\n";
        } else {
            std::cout << "bvh: on (no version yet)\n";
        }
        if (!last_image.empty()) {
            std::cout << "last render: " << last_w << "x" << last_h
                      << " -> " << last_out << " (" << num(last_secs) << " s)\n";
        }
    }

    void cmd_scene(const std::vector<std::string>& t) {
        if (t.size() < 2) {
            std::cout << "scenes: cornell | spheres | bottle | empty | mesh <file.obj> [mat]\n";
            return;
        }
        const std::string name = t[1];
        if (name == "mesh") {
            if (t.size() < 3) throw std::runtime_error("usage: scene mesh <file.obj> [mat]");
            load_scene("mesh", t[2]);
            return;
        }
        load_scene(name);
    }

    void cmd_add(const std::vector<std::string>& t) {
        if (t.size() < 2)
            throw std::runtime_error("usage: add sphere|cube|plane|mesh|light ...");
        const std::string kind = t[1];
        auto need = [&](std::size_t n) {
            if (t.size() < n) throw std::runtime_error("not enough arguments for 'add " + kind + "'");
        };
        auto pnum = [&](std::size_t i) {
            double d;
            if (!parse_double(t[i], d))
                throw std::runtime_error("expected a number, got '" + t[i] + "'");
            return d;
        };

        if (kind == "sphere") {
            need(6); // add sphere r x y z
            double r = pnum(2);
            Material* m = resolve_material(t.size() > 6 ? t[6] : "default");
            own(new Sphere(r, Vec3(pnum(3), pnum(4), pnum(5)), m));
        } else if (kind == "cube") {
            need(8); // add cube x0 y0 z0 x1 y1 z1
            Material* m = resolve_material(t.size() > 8 ? t[8] : "default");
            own(new Cuboid(Vec3(pnum(2), pnum(3), pnum(4)),
                           Vec3(pnum(5), pnum(6), pnum(7)), m));
        } else if (kind == "plane") {
            need(8); // add plane nx ny nz px py pz
            Material* m = resolve_material(t.size() > 8 ? t[8] : "default");
            own(new Plane(Vec3(pnum(2), pnum(3), pnum(4)),
                          Vec3(pnum(5), pnum(6), pnum(7)), m));
        } else if (kind == "mesh") {
            need(3); // add mesh file [mat]
            Material* m = resolve_material(t.size() > 3 ? t[3] : "default");
            own(new TriangularMesh(t[2], m)); // throws if unreadable
        } else if (kind == "light") {
            need(5); // add light x y z [intensity] [r g b]
            Vec3 pos(pnum(2), pnum(3), pnum(4));
            double intensity = t.size() > 5 ? pnum(5) : 60.0;
            Vec3 color = t.size() > 8 ? Vec3(pnum(6), pnum(7), pnum(8)) : Vec3(1, 1, 1);
            add_light(new PointLight(pos, color, intensity));
        } else {
            throw std::runtime_error("unknown add kind '" + kind +
                                     "' (sphere | cube | plane | mesh | light)");
        }
        std::cout << "added " << kind << " [" << objects.size() - 1 << "]"
                  << (bvh_enabled && bvh_dirty ? " (bvh dirty)" : "") << "\n";
    }

    Surface* object_at(std::size_t i) {
        if (i >= objects.size())
            throw std::runtime_error("no object " + std::to_string(i) +
                                     " (have " + std::to_string(objects.size()) + ")");
        return objects[i].get();
    }

    Light* light_at(std::size_t i) {
        if (i >= lights.size())
            throw std::runtime_error("no light " + std::to_string(i) +
                                     " (have " + std::to_string(lights.size()) + ")");
        return lights[i].get();
    }

    std::size_t parse_index(const std::string& s) {
        double d;
        if (!parse_double(s, d)) throw std::runtime_error("expected an index, got '" + s + "'");
        if (d < 0 || d != std::floor(d)) throw std::runtime_error("index must be a whole number");
        return static_cast<std::size_t>(d);
    }

    void cmd_remove(const std::vector<std::string>& t) {
        if (t.size() < 3) throw std::runtime_error("usage: remove object <i> | remove light <i>");
        std::size_t i = parse_index(t[2]);
        if (t[1] == "object") {
            Surface* s = object_at(i);
            scene->objects.erase(std::find(scene->objects.begin(), scene->objects.end(), s));
            objects.erase(objects.begin() + static_cast<long>(i));
            bvh_dirty = true;
            std::cout << "removed object " << i << "\n";
        } else if (t[1] == "light") {
            Light* l = light_at(i);
            scene->lights.erase(std::find(scene->lights.begin(), scene->lights.end(), l));
            lights.erase(lights.begin() + static_cast<long>(i));
            std::cout << "removed light " << i << "\n";
        } else {
            throw std::runtime_error("usage: remove object <i> | remove light <i>");
        }
    }

    void cmd_move(const std::vector<std::string>& t) {
        if (t.size() < 6)
            throw std::runtime_error("usage: move object|light <i> <x> <y> <z>");
        std::size_t i = parse_index(t[2]);
        double dx, dy, dz;
        if (!parse_double(t[3], dx) || !parse_double(t[4], dy) || !parse_double(t[5], dz))
            throw std::runtime_error("expected numbers for x y z");
        Vec3 d(dx, dy, dz);

        if (t[1] == "object") {
            Surface* s = object_at(i);
            if (auto* sp = dynamic_cast<Sphere*>(s)) {
                sp->c = d; // sphere: set center
            } else if (auto* cu = dynamic_cast<Cuboid*>(s)) {
                cu->min_p = cu->min_p + d; cu->max_p = cu->max_p + d;
            } else if (auto* pl = dynamic_cast<Plane*>(s)) {
                pl->p = pl->p + d;
            } else if (auto* me = dynamic_cast<TriangularMesh*>(s)) {
                for (Vec3& v : me->vertices) v = v + d;
                me->bounding_box = AABB();
                for (const Vec3& v : me->vertices) me->bounding_box.extend(v);
                me->rebuild_bvh(); // vertices moved: refresh the triangle-level BVH
            } else if (auto* tr = dynamic_cast<Triangle*>(s)) {
                tr->v1 = tr->v1 + d; tr->v2 = tr->v2 + d; tr->v3 = tr->v3 + d;
                tr->edge1 = tr->v2 - tr->v1;
                tr->edge2 = tr->v3 - tr->v1;
                tr->normal = tr->edge1.cross(tr->edge2).normalized();
            } else {
                throw std::runtime_error("cannot move this surface type");
            }
            bvh_dirty = true;
            std::cout << "moved object " << i << "\n";
        } else if (t[1] == "light") {
            auto* p = dynamic_cast<PointLight*>(light_at(i));
            if (!p) throw std::runtime_error("light " + std::to_string(i) + " is not a point light");
            p->position = d;
            std::cout << "moved light " << i << "\n";
        } else {
            throw std::runtime_error("usage: move object|light <i> <x> <y> <z>");
        }
    }

    void cmd_material(const std::vector<std::string>& t) {
        if (t.size() < 3) throw std::runtime_error("usage: material <i> <name>");
        std::size_t i = parse_index(t[1]);
        Surface* s = object_at(i);
        s->material = resolve_material(t[2]);
        std::cout << "object " << i << " material -> " << t[2] << "\n";
    }

    void cmd_camera(const std::vector<std::string>& t) {
        if (t.size() < 2)
            throw std::runtime_error("usage: camera eye|look <x y z> | fov <deg> | aspect <a>");
        const std::string sub = t[1];
        if (sub == "eye" || sub == "look") {
            if (t.size() < 5) throw std::runtime_error("usage: camera " + sub + " <x> <y> <z>");
            double x, y, z;
            if (!parse_double(t[2], x) || !parse_double(t[3], y) || !parse_double(t[4], z))
                throw std::runtime_error("expected numbers for x y z");
            if (sub == "eye") cam_eye = Vec3(x, y, z);
            else cam_look = Vec3(x, y, z);
        } else if (sub == "fov") {
            if (t.size() < 3) throw std::runtime_error("usage: camera fov <deg>");
            double f;
            if (!parse_double(t[2], f) || f <= 0.0 || f >= 180.0)
                throw std::runtime_error("fov must be in (0, 180) degrees");
            cam_fov = f;
        } else if (sub == "aspect") {
            if (t.size() < 3) throw std::runtime_error("usage: camera aspect <a>");
            double a;
            if (!parse_double(t[2], a) || a <= 0.0)
                throw std::runtime_error("aspect must be positive");
            cam_aspect = a;
            cam_aspect_locked = true;
        } else {
            throw std::runtime_error("usage: camera eye|look <x y z> | fov <deg> | aspect <a>");
        }
        scene->set_camera(make_camera());
        std::cout << "camera: eye=" << fmt_vec(cam_eye) << " look=" << fmt_vec(cam_look)
                  << " fov=" << num(cam_fov) << " aspect=" << num(cam_aspect) << "\n";
    }

    void cmd_bvh(const std::vector<std::string>& t) {
        if (t.size() < 2)
            throw std::runtime_error("usage: bvh on|off|rebuild|leaf <n>");
        const std::string sub = t[1];
        if (sub == "on") {
            bvh_enabled = true;
            rebuild_bvh(true);
        } else if (sub == "off") {
            bvh_enabled = false;
            publish_none();
            std::cout << "bvh off (linear scan)\n";
        } else if (sub == "rebuild") {
            if (!bvh_enabled) throw std::runtime_error("bvh is off; 'bvh on' first");
            rebuild_bvh(true);
        } else if (sub == "leaf") {
            if (t.size() < 3) throw std::runtime_error("usage: bvh leaf <n>");
            double n;
            if (!parse_double(t[2], n) || n < 1.0 || n != std::floor(n))
                throw std::runtime_error("leaf size must be a whole number >= 1");
            leaf_size = static_cast<std::size_t>(n);
            if (bvh_enabled) rebuild_bvh(true);
            else std::cout << "leaf size -> " << leaf_size << " (applies on next 'bvh on')\n";
        } else {
            throw std::runtime_error("usage: bvh on|off|rebuild|leaf <n>");
        }
    }

    void cmd_render(const std::vector<std::string>& t) {
        std::vector<std::string> rest(t.begin() + 1, t.end());
        int w = res_w, h = res_h;
        std::string out;
        std::size_t i = 0;
        double d;
        if (!rest.empty() && parse_double(rest[i], d) && d > 0) { w = static_cast<int>(d); ++i; }
        if (i < rest.size() && parse_double(rest[i], d) && d > 0) { h = static_cast<int>(d); ++i; }
        if (i < rest.size()) out = rest[i];
        if (out.empty()) out = out_path;
        do_render(w, h, out, true);
    }

    void cmd_animate(const std::vector<std::string>& t) {
        if (t.size() < 3) throw std::runtime_error("usage: animate <frames> <prefix> [radius] [fps]");
        double nf;
        if (!parse_double(t[1], nf) || nf < 1.0 || nf > 10000.0 || nf != std::floor(nf))
            throw std::runtime_error("frames must be a whole number in [1, 10000]");
        int frames = static_cast<int>(nf);
        const std::string prefix = t[2];

        double radius_opt = -1.0;
        if (t.size() > 3) {
            if (!parse_double(t[3], radius_opt) || radius_opt <= 0.0)
                throw std::runtime_error("radius must be positive");
        }

        double fps = 24.0; // playback rate for the encoded video
        if (t.size() > 4) {
            if (!parse_double(t[4], fps) || fps <= 0.0 || fps > 240.0)
                throw std::runtime_error("fps must be in (0, 240]");
        }

        Vec3 center = scene_center();
        Vec3 offset = cam_eye - center;
        double radius = radius_opt > 0.0 ? radius_opt : std::hypot(offset.x, offset.y);
        if (radius < 1e-6) radius = 4.0;
        double height = offset.z;

        Vec3 saved_eye = cam_eye, saved_look = cam_look;
        std::cout << "animating " << frames << " frames around " << fmt_vec(center)
                  << " (radius " << num(radius) << ")\n";
        for (int f = 0; f < frames; ++f) {
            double theta = 2.0 * kPi * f / frames;
            cam_eye = center + Vec3(radius * std::cos(theta), radius * std::sin(theta), height);
            scene->set_camera(make_camera());

            std::ostringstream os;
            os << prefix << "_" << std::setw(4) << std::setfill('0') << f << ".png";
            do_render(res_w, res_h, os.str(), true);
        }
        cam_eye = saved_eye; cam_look = saved_look;
        scene->set_camera(make_camera());
        std::cout << "animation done; camera restored\n";

        if (!ffmpeg_available()) {
            std::cout << "ffmpeg not found; kept " << frames << " raw frames "
                      << prefix << "_0000.png ... (install ffmpeg to encode video)\n";
            return;
        }
        encode_frames_to_mp4(prefix, fps);
    }

    void cmd_time(const std::vector<std::string>& t) {
        int n = 3;
        if (t.size() > 1) {
            double d;
            if (!parse_double(t[1], d) || d < 1.0 || d > 1000.0 || d != std::floor(d))
                throw std::runtime_error("usage: time [n] with n a whole number in [1, 1000]");
            n = static_cast<int>(d);
        }
        ensure_bvh();
        apply_render_aspect(res_w, res_h);

        std::cout << "timing " << n << " render(s) at " << res_w << "x" << res_h
                  << (bvh_enabled ? " [bvh]" : " [linear]") << " (leaf " << leaf_size << ")\n";
        double sum = 0.0, best = 1e300, worst = 0.0;
        for (int i = 0; i < n; ++i) {
            auto t0 = std::chrono::steady_clock::now();
            last_image = scene->render(res_w, res_h);
            auto t1 = std::chrono::steady_clock::now();
            double s = std::chrono::duration<double>(t1 - t0).count();
            sum += s;
            best = std::min(best, s);
            worst = std::max(worst, s);
            std::cout << "  run " << (i + 1) << "/" << n << ": " << num(s) << " s ("
                      << num(static_cast<double>(res_w) * res_h / s / 1e6)
                      << " M primary rays/s)\n";
        }
        std::cout << "min " << num(best) << " s | avg " << num(sum / n) << " s | max "
                  << num(worst) << " s\n";
    }

    void cmd_background(const std::vector<std::string>& t) {
        if (t.size() < 2) throw std::runtime_error("usage: background <file.hdr>");
        load_background_checked(t[1]);
    }

    void cmd_materials() {
        std::cout << "materials:";
        for (const auto& [name, mat] : material_registry()) std::cout << " " << name;
        std::cout << "\n(default = matte_clay)\n";
    }

    void cmd_save(const std::vector<std::string>& t) {
        if (last_image.empty()) throw std::runtime_error("nothing rendered yet");
        if (t.size() < 2) throw std::runtime_error("usage: save <file.png>");
        save_png_from_vec(last_image, last_w, last_h, t[1]);
        std::cout << "saved " << t[1] << "\n";
    }

    void cmd_clear() {
        objects.clear();
        lights.clear();
        scene->objects.clear();
        scene->lights.clear();
        publish_none();
        std::cout << "scene cleared\n";
    }
};

// ===== USAGE / MAIN =====

namespace {

void print_usage(std::ostream& os) {
    os <<
       "Spritz interactive harness\n"
       "\n"
       "Usage:\n"
       "  spritz                       start the interactive REPL (default scene: cornell)\n"
       "  spritz --script FILE         run harness commands from FILE ('#' comments ok)\n"
       "  spritz [options]             one-shot render, then exit\n"
       "\n"
       "One-shot options:\n"
       "  --scene NAME                 cornell | spheres | bottle | empty | mesh:FILE.obj\n"
       "  --res WxH                    render resolution (default 800x600)\n"
       "  --out FILE.png               output image (default render.png)\n"
       "  --bvh                        enable the BVH acceleration structure\n"
       "  --background FILE.hdr        HDR environment background\n"
       "  --help                       this text\n";
}

bool parse_res(const std::string& spec, int& w, int& h) {
    auto x = spec.find('x');
    if (x == std::string::npos) return false;
    try {
        w = std::stoi(spec.substr(0, x));
        h = std::stoi(spec.substr(x + 1));
    } catch (...) {
        return false;
    }
    return w > 0 && h > 0;
}

} // namespace

int main(int argc, char** argv) {
    std::string scene_spec, res_spec, out_path, bg_path, script_path;
    bool want_bvh = false, show_help = false, one_shot = false;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "error: " << flag << " requires a value\n";
                std::exit(1);
            }
            return argv[++i];
        };
        if (a == "--help" || a == "-h")       show_help = true;
        else if (a == "--scene")              { scene_spec = next("--scene"); one_shot = true; }
        else if (a == "--res")                { res_spec = next("--res"); one_shot = true; }
        else if (a == "--out")                { out_path = next("--out"); one_shot = true; }
        else if (a == "--background")         { bg_path = next("--background"); one_shot = true; }
        else if (a == "--bvh")                { want_bvh = true; one_shot = true; }
        else if (a == "--script")             script_path = next("--script");
        else {
            std::cerr << "error: unknown argument '" << a << "'\n\n";
            print_usage(std::cerr);
            return 1;
        }
    }

    if (show_help) {
        print_usage(std::cout);
        return 0;
    }

    Harness harness; // loads the cornell scene

    // ----- script mode -----
    if (!script_path.empty()) {
        std::ifstream in(script_path);
        if (!in) {
            std::cerr << "error: cannot open script '" << script_path << "'\n";
            return 1;
        }
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto start = line.find_first_not_of(" \t");
            if (start == std::string::npos) continue;
            const std::string trimmed = line.substr(start);
            if (trimmed[0] == '#') continue;
            std::cout << "spritz< " << trimmed << "\n";
            if (!harness.execute(trimmed)) break;
        }
        return 0;
    }

    // ----- one-shot mode -----
    if (one_shot) {
        try {
            if (!scene_spec.empty()) harness.apply_scene_spec(scene_spec);
            if (!bg_path.empty()) harness.load_background_checked(bg_path);
            if (want_bvh) harness.set_bvh_enabled(true);

            int w = 800, h = 600;
            if (!res_spec.empty() && !parse_res(res_spec, w, h)) {
                std::cerr << "error: --res expects WxH, e.g. 800x600\n";
                return 1;
            }
            std::string out = out_path.empty() ? "render.png" : out_path;
            harness.render_and_save(w, h, out);
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 1;
        }
        return 0;
    }

    // ----- interactive REPL -----
    std::cout << "Spritz interactive harness\n";
    std::cout << "scenes: cornell, spheres, bottle, empty, mesh <file>  |  type 'help'\n\n";

    const bool tty = isatty(STDIN_FILENO) != 0;
    std::string line;
    while (true) {
        if (tty) std::cout << "spritz> " << std::flush;
        if (!std::getline(std::cin, line)) {
            if (tty) std::cout << "\n";
            break;
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos) continue; // blank line
        const std::string trimmed = line.substr(start);
        if (trimmed[0] == '#') continue; // comment
        if (!harness.execute(trimmed)) break;
    }
    return 0;
}