/* test_scene_world.cpp — world reconstruction (scene_world.h): the camera is
 * recovered from the shared transform, world positions stay put while it
 * moves, frames in between run from the frame before to this one, polygons
 * the game stopped drawing are remembered, and corners without a projection
 * record are placed on the plane of their patch. */

#include "scene_world.h"

#include <cmath>
#include <cstdio>
#include <vector>

static int g_failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,     \
                         #cond);                                             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static const double kScaleY = 0.9;      /* picture scale the game folds into the rows */

struct Scene {
    std::vector<ScenePrim> prims;
    std::vector<SceneVertex> vertices;
    std::vector<SceneTransform> transforms;
    std::vector<uint16_t> vram = std::vector<uint16_t>(1024 * 512);
    uint32_t next = 1;

    void camera(double yaw, int tx, int ty, int tz) {
        SceneTransform t{};
        t.id = 1;
        t.h = 320;
        t.ofx = 160 << 16;
        t.ofy = 120 << 16;
        const double c = std::cos(yaw), s = std::sin(yaw);
        const double m[9] = {c, 0, s, 0, kScaleY, 0, -s, 0, c};
        for (int i = 0; i < 9; i++) t.rt[i] = (int16_t)std::lround(m[i] * 4096);
        t.tr[0] = tx; t.tr[1] = ty; t.tr[2] = tz;
        transforms.assign(1, t);
        prims.clear();
        vertices.clear();
    }
    uint32_t vertex(int x, int y, int z, int16_t *sx, int16_t *sy) {
        const SceneTransform &t = transforms[0];
        SceneVertex v{};
        v.id = next++;
        v.transform = 1;
        const int in[3] = {x, y, z};
        for (int r = 0; r < 3; r++) {
            v.v[r] = (int16_t)in[r];
            v.view[r] = t.tr[r] + (t.rt[r * 3] * x + t.rt[r * 3 + 1] * y + t.rt[r * 3 + 2] * z) / 4096;
        }
        *sx = (int16_t)(160 + std::lround((double)v.view[0] * t.h / v.view[2]));
        *sy = (int16_t)(120 + std::lround((double)v.view[1] * t.h / v.view[2]));
        vertices.push_back(v);
        return v.id;
    }
    /* A wall tile facing the camera; with forget, its last corner has no record. */
    void tile(int x, int y, int z, bool forget = false) {
        ScenePrim p{};
        p.index = (uint32_t)prims.size();
        p.kind = SCENE_PRIM_POLY;
        p.nverts = 4;
        for (int k = 0; k < 4; k++) p.vertex[k] = vertex(x + (k & 1) * 200, y + (k >> 1) * 200, z, &p.x[k], &p.y[k]);
        if (forget) p.vertex[3] = SCENE_NO_VERTEX;
        prims.push_back(p);
    }
    SceneFrame frame() const {
        return {prims.data(), (uint32_t)prims.size(), vertices.data(), (uint32_t)vertices.size(),
                transforms.data(), (uint32_t)transforms.size(), vram.data(), 320, 240};
    }
};

static float eye(const SceneCamera &c, int j) { return -(c.r[j] * c.t[0] + c.r[3 + j] * c.t[1] + c.r[6 + j] * c.t[2]); }

static bool near_to(double a, double b, double by) { return std::fabs(a - b) <= by; }

static bool same(const SceneCamera &a, const SceneCamera &b, double by) {
    for (int i = 0; i < 9; i++) if (!near_to(a.r[i], b.r[i], by)) return false;
    for (int i = 0; i < 3; i++) if (!near_to(a.t[i], b.t[i], by * 4096)) return false;
    return true;
}

int main() {
    SceneWorld w;
    Scene s;
    s.camera(0, 0, 0, 2000);
    for (int i = 0; i < 6; i++) s.tile(-600 + i * 200, 0, 0);
    s.tile(600, 0, 0, true);
    w.update(s.frame());
    const SceneCamera first = w.camera;
    CHECK(first.valid);
    CHECK(near_to(first.sy / first.sx, kScaleY, 0.002));
    CHECK(near_to(eye(first, 2), -2000, 3));
    CHECK(w.polys.size() == 7);
    const ScenePoly &patch = w.polys[6];
    CHECK(patch.source & SCENE_SRC_ESTIMATED);
    CHECK(near_to(patch.pos[3][0], 800, 8) && near_to(patch.pos[3][1], 200, 8) && near_to(patch.pos[3][2], 0, 25));
    CHECK(w.memory().size() == 6);

    /* The camera turns and moves, and two tiles leave the picture. */
    s.camera(0.05, 40, 10, 1950);
    for (int i = 0; i < 4; i++) s.tile(-600 + i * 200, 0, 0);
    w.update(s.frame());
    CHECK(w.camera.valid && w.polys.size() == 4 && w.memory().size() == 6);
    for (int k = 0; k < 4; k++) {
        CHECK(near_to(w.polys[0].pos[k][0], -600 + (k & 1) * 200, 1));
        CHECK(near_to(w.polys[0].pos[k][2], 0, 1));
    }
    /* In between: from the frame before to this one, and halfway the eye is halfway. */
    CHECK(same(w.between(0), first, 1e-3));
    CHECK(same(w.between(1), w.camera, 1e-6));
    const SceneCamera half = w.between(0.5f);
    for (int j = 0; j < 3; j++) CHECK(near_to(eye(half, j), (eye(first, j) + eye(w.camera, j)) / 2, 1));
    for (int r = 0; r < 3; r++) {
        double len = 0;
        for (int j = 0; j < 3; j++) len += half.r[r * 3 + j] * half.r[r * 3 + j];
        CHECK(near_to(len, 1, 1e-4));
    }

    /* A cut does not sweep the camera across the level. */
    s.camera(1.5, 4000, 0, 9000);
    for (int i = 0; i < 6; i++) s.tile(-600 + i * 200, 0, 0);
    w.update(s.frame());
    CHECK(same(w.between(0), w.camera, 1e-6));

    /* Nothing projected: no camera. */
    s.prims.clear();
    s.vertices.clear();
    w.update(s.frame());
    CHECK(!w.camera.valid);

    if (g_failures) return 1;
    std::printf("scene_world_test: all passed\n");
    return 0;
}
