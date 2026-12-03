/* test_scene_world.cpp — world reconstruction (scene_world.h): the camera is
 * recovered from the shared transform, world positions stay put while it
 * moves, frames in between run from the frame before to this one, polygons
 * the game stopped drawing are remembered, and corners without a projection
 * record are placed on the plane of their patch. */

#include "scene_world.h"

#include <algorithm>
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
    /* Later vertices belong to a mesh with an origin of its own, at x. */
    void room(int x) {
        SceneTransform t = transforms[0];
        t.id = (uint32_t)transforms.size() + 1;
        for (int r = 0; r < 3; r++) t.tr[r] += (int)std::lround(t.rt[r * 3] * x / 4096.0);
        transforms.push_back(t);
    }
    uint32_t vertex(int x, int y, int z, int16_t *sx, int16_t *sy) {
        const SceneTransform &t = transforms.back();
        SceneVertex v{};
        v.id = next++;
        v.transform = t.id;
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

    /* A slanted quad the game halved in the picture: the middles of its edges
     * and then of those have no projection, and lie where its edges do. */
    s.camera(0, 0, 0, 2000);
    for (int i = 0; i < 6; i++) s.tile(-600 + i * 200, 0, 0);
    {
        int16_t x[25], y[25];
        uint32_t id[25];
        for (int i = 0; i < 25; i++) id[i] = SCENE_NO_VERTEX;
        for (int i = 0; i < 4; i++) {
            const int at = (i & 1) * 4 + (i >> 1) * 20;
            id[at] = s.vertex(-800 + (i & 1) * 1600, -400 + (i >> 1) * 800, i == 3 ? 1200 : (i & 1) * 600, &x[at], &y[at]);
        }
        auto half = [&](int to, int a, int b) {
            x[to] = (int16_t)((x[a] + x[b]) >> 1);
            y[to] = (int16_t)((y[a] + y[b]) >> 1);
        };
        for (int step = 4; step > 1; step /= 2) {
            for (int r = 0; r < 5; r += step)
                for (int q = 0; q + step < 5; q += step) {
                    half(r * 5 + q + step / 2, r * 5 + q, r * 5 + q + step);
                    half((q + step / 2) * 5 + r, q * 5 + r, (q + step) * 5 + r);
                }
            if (step == 4) half(12, 10, 14);
        }
        half(6, 5, 7); half(8, 7, 9); half(16, 15, 17); half(18, 17, 19);
        for (int r = 0; r < 4; r++)
            for (int q = 0; q < 4; q++) {
                ScenePrim p{};
                p.index = (uint32_t)s.prims.size();
                p.kind = SCENE_PRIM_POLY;
                p.nverts = 4;
                p.textured = 1;
                p.texpage = 5;
                for (int k = 0; k < 4; k++) {
                    const int at = (r + (k >> 1)) * 5 + q + (k & 1);
                    p.vertex[k] = id[at];
                    p.x[k] = x[at];
                    p.y[k] = y[at];
                    p.u[k] = (uint8_t)((q + (k & 1)) * 16);
                    p.v[k] = (uint8_t)((r + (k >> 1)) * 16);
                }
                s.prims.push_back(p);
            }
    }
    w.update(s.frame());
    CHECK(w.corners_open > 0 && w.corners_halved == w.corners_open);
    CHECK(w.polys.size() == 22 && w.flat.empty());
    for (size_t i = 6; i < w.polys.size(); i++)
        for (int k = 0; k < 4; k++) CHECK(w.polys[i].pos[k][2] > -40 && w.polys[i].pos[k][2] < 1240);

    /* Larger than the GPU draws: left out, and a quad keeps the half that fits. */
    {
        SceneWorld big;
        s.camera(0, 0, 0, 2000);
        for (int i = 0; i < 6; i++) s.tile(-600 + i * 200, 0, 0);
        ScenePrim p{};
        p.kind = SCENE_PRIM_POLY;
        p.nverts = 4;
        for (uint32_t &id : p.vertex) id = SCENE_NO_VERTEX;
        p.x[0] = p.x[2] = -400;
        p.x[1] = p.x[3] = 600;
        p.y[2] = p.y[3] = 500;
        s.prims.push_back(p);
        p.x[3] = 1000;
        s.prims.push_back(p);
        p.x[2] = -466;
        p.x[1] = 1023;
        s.prims.push_back(p);
        big.update(s.frame());
        CHECK(big.flat.size() == 2 && big.flat[0].nverts == 4 && big.flat[1].nverts == 3);
    }

    /* Two rooms, each with its own origin: once the second has rested, it
     * stays where it is and is remembered when it becomes the larger one,
     * and the first keeps its place. */
    {
        SceneWorld rooms;
        auto both = [&](int cx, int first, int second) {
            s.camera(0, cx, 0, 2000);
            for (int i = 0; i < first; i++) s.tile(-600 + i * 200, 0, 0);
            s.room(1000);
            for (int i = 0; i < second; i++) s.tile(i * 200 - 600, -300, 100);
            rooms.update(s.frame());
        };
        for (int i = 0; i < 6; i++) both(-i * 10, 6, 3);
        CHECK(rooms.polys.size() == 9 && rooms.polys[8].source == SCENE_SRC_STATIC);
        CHECK(near_to(rooms.polys[6].pos[0][0], 400, 8) && near_to(rooms.polys[6].pos[0][2], 100, 8));
        const float x = rooms.polys[6].pos[0][0];
        both(-60, 0, 9);
        CHECK(rooms.camera.valid && near_to(eye(rooms.camera, 0), 60, 8));
        CHECK(near_to(rooms.polys[0].pos[0][0], x, 0.01));
        CHECK(rooms.memory().size() >= 15);
        /* Nothing known in sight: a new level. */
        s.camera(0, 0, 0, 2000);
        for (int i = 0; i < 9; i++) s.tile(i * 150 - 777, 33, 5);
        rooms.update(s.frame());
        CHECK(rooms.camera.valid && rooms.memory().size() == 9);
    }

    /* A tile that goes, with another behind it: forgotten. One outside the
     * picture stays. */
    {
        SceneWorld door;
        int from = 0;
        auto wall = [&](bool closed, bool aside) {
            s.camera(0, from, 0, 2000);
            for (int i = 0; i < 6; i++) s.tile(-600 + i * 200, -100, 800);
            if (closed) s.tile(-100, -100, 0);
            if (aside) s.tile(3000, 0, 0);
            door.update(s.frame());
        };
        /* Seen from one place only, corners may line up by chance: not yet
         * remembered for good, and from a second place they are. */
        for (int i = 0; i < 8; i++) wall(true, true);
        for (const auto &m : door.memory()) CHECK(m.second.seen == 3);
        from = 100;
        wall(true, true);
        CHECK(door.memory().size() == 8);
        for (const auto &m : door.memory()) CHECK(m.second.seen == 4);
        for (int i = 0; i < 5; i++) wall(false, false);
        CHECK(door.memory().size() == 7);
    }

    /* What rests moves with the camera (a hand, a weapon) and the far larger
     * level does not: start over from the level. */
    {
        SceneWorld held;
        for (int i = 0; i < 24; i++) {
            s.camera(0, 0, 0, 2000);
            for (int j = 0; j < 4; j++) s.tile(j * 200, 0, -1000);
            if (i >= 6) {
                s.room(i * 40);
                for (int j = 0; j < 32; j++) s.tile(j * 100 - 1600, j * 7, 900);
            }
            held.update(s.frame());
        }
        CHECK(held.levels > 1);   /* one at the start */
        CHECK(held.polys[10].source == SCENE_SRC_STATIC && held.polys[0].source != SCENE_SRC_STATIC);
    }

    /* Painted over the old picture before the scene: left out. Copied from a
     * picture of the game's own: kept in order and marked, it is a tint or a
     * blur of the picture rather than a surface. */
    {
        SceneWorld w2;
        s.camera(0, 0, 0, 2000);
        auto flat = [&](bool textured, uint16_t page) {
            ScenePrim p{};
            p.index = (uint32_t)s.prims.size();
            p.kind = SCENE_PRIM_RECT;
            p.nverts = 4;
            p.textured = textured;
            p.texpage = page;
            s.prims.push_back(p);
        };
        flat(false, 0);          /* behind */
        for (int i = 0; i < 6; i++) s.tile(-600 + i * 200, 0, 0);
        flat(false, 0);          /* stays */
        flat(true, 0x100);       /* 15-bit, its own picture */
        flat(true, 0x10E);       /* 15-bit, elsewhere: stays */
        flat(true, 0x000);       /* 4-bit: stays */
        w2.update(s.frame());
        CHECK(w2.flat.size() == 4);
        CHECK(w2.flat_copy.size() == w2.flat.size());
        if (w2.flat_copy.size() == 4) {
            CHECK(!w2.flat_copy[0] && w2.flat_copy[1] && !w2.flat_copy[2] && !w2.flat_copy[3]);
            CHECK(w2.flat[1].texpage == 0x100);
        }
        /* With no scene nothing is a copy: the renderer stands aside then. */
        SceneWorld w3;
        Scene menu;
        menu.prims.push_back(s.prims[0]);
        menu.prims[0].index = 0;
        menu.prims[0].textured = 1;
        menu.prims[0].texpage = 0x100;
        w3.update(menu.frame());
        CHECK(w3.flat.size() == 1 && w3.flat_copy.size() == 1 && !w3.flat_copy[0]);
    }

    /* What a copy of the picture does to the picture under it. */
    {
        ScenePrim p{};
        p.kind = SCENE_PRIM_RECT;
        p.textured = 1;
        p.texpage = 0x100;
        float k[3];
        /* Opaque, green: the picture through a green filter (night vision). */
        p.rgb[0] = 0x00208010u;   /* r 0x10, g 0x80, b 0x20 */
        scene_copy_tint(p, k);
        CHECK(std::fabs(k[0] - 0.125f) < 1e-4f && std::fabs(k[1] - 1.0f) < 1e-4f && std::fabs(k[2] - 0.25f) < 1e-4f);
        /* Half over half at the neutral colour, a blur: no change of colour. */
        p.semi_trans = 1;
        p.rgb[0] = 0x00808080u;
        scene_copy_tint(p, k);
        CHECK(std::fabs(k[0] - 1) < 1e-4f && std::fabs(k[1] - 1) < 1e-4f && std::fabs(k[2] - 1) < 1e-4f);
        /* Added: brighter; subtracted: darker, never below black. */
        p.texpage = 0x100 | (1 << 5);
        scene_copy_tint(p, k);
        CHECK(std::fabs(k[0] - 2) < 1e-4f);
        p.texpage = 0x100 | (2 << 5);
        p.rgb[0] = 0x00FF4000u;
        scene_copy_tint(p, k);
        CHECK(std::fabs(k[0] - 1) < 1e-4f && std::fabs(k[1] - 0.5f) < 1e-4f && k[2] == 0);
        p.texpage = 0x100 | (3 << 5);
        p.rgb[0] = 0x00808080u;
        scene_copy_tint(p, k);
        CHECK(std::fabs(k[0] - 1.25f) < 1e-4f);
        /* A raw texture is not modulated. */
        p.texpage = 0x100;
        p.semi_trans = 0;
        p.raw_texture = 1;
        p.rgb[0] = 0x00000000u;
        scene_copy_tint(p, k);
        CHECK(k[0] == 1 && k[1] == 1 && k[2] == 1);

        /* Only texels with bit 15 set are blended; the rest are drawn opaque.
         * Added green over a picture none of whose texels has the bit is the
         * opaque green filter; half of them gives half of each. */
        p.raw_texture = 0;
        p.semi_trans = 1;
        p.texpage = 0x100 | (1 << 5);
        p.rgb[0] = 0x00008000u;   /* g 0x80 */
        scene_copy_tint(p, k, 0.0f);
        CHECK(k[0] == 0 && std::fabs(k[1] - 1) < 1e-4f);
        scene_copy_tint(p, k, 0.5f);
        CHECK(std::fabs(k[0] - 0.5f) < 1e-4f && std::fabs(k[1] - 1.5f) < 1e-4f);
        /* Opaque copies ignore the share. */
        p.semi_trans = 0;
        scene_copy_tint(p, k, 1.0f);
        CHECK(k[0] == 0 && std::fabs(k[1] - 1) < 1e-4f);
    }

    /* That share, read from VRAM under the copy's texels. */
    {
        std::vector<uint16_t> vram(1024 * 512, 0x1234);
        ScenePrim p{};
        p.kind = SCENE_PRIM_RECT;
        p.textured = 1;
        p.semi_trans = 1;
        p.texpage = 0x100 | 1;    /* 15-bit, page x 64 */
        p.w = 64;
        p.h = 64;
        CHECK(scene_copy_stp(p, vram.data()) == 0);
        for (int y = 0; y < 64; y++)
            for (int x = 64; x < 96; x++) vram[(size_t)y * 1024 + x] |= 0x8000;
        const float half = scene_copy_stp(p, vram.data());
        CHECK(half > 0.4f && half < 0.6f);
        /* 0000 is not drawn at all: it counts for neither, and leaves the
         * picture under it as it was. */
        for (int y = 0; y < 64; y++)
            for (int x = 96; x < 128; x++) vram[(size_t)y * 1024 + x] = 0;
        float drawn = 0;
        CHECK(scene_copy_stp(p, vram.data(), &drawn) == 1);
        CHECK(drawn > 0.4f && drawn < 0.6f);
        for (int y = 0; y < 64; y++)
            for (int x = 64; x < 96; x++) vram[(size_t)y * 1024 + x] = 0;
        const float none = scene_copy_stp(p, vram.data(), &drawn);
        CHECK(drawn == 0);
        {
            float k[3];
            ScenePrim q = p;
            q.semi_trans = 0;
            q.rgb[0] = 0x00008000u;
            scene_copy_tint(q, k, none, drawn);
            CHECK(k[0] == 1 && k[1] == 1 && k[2] == 1);
        }
        /* The texture window moves what is read: mask the top bit of u and
         * force it from the offset, so the clear half is read twice. */
        for (int y = 0; y < 64; y++)
            for (int x = 64; x < 128; x++) vram[(size_t)y * 1024 + x] = (uint16_t)(x < 96 ? 0x9234 : 0x1234);
        CHECK(scene_copy_stp(p, vram.data()) > 0.4f);
        p.tex_window = 4u | (4u << 10);   /* mask x 32, offset x 32 */
        CHECK(scene_copy_stp(p, vram.data()) == 0);
        p.tex_window = 0;
        /* Elsewhere in VRAM does not count; an all-clear area reads none. */
        p.texpage = 0x100 | 3;
        CHECK(scene_copy_stp(p, vram.data()) == 0);
        /* Not a 15-bit read: the share is unknown, keep the blend. */
        p.texpage = 0x80 | 1;
        CHECK(scene_copy_stp(p, vram.data()) == 1);
    }

    /* A depth that is not a number reads as near, never outside the table
     * (it crashed Alien Resurrection while relighting). */
    {
        SceneWorld w;
        for (float z : {std::nanf(""), INFINITY, -INFINITY, -5.0f, 0.0f, 1e30f}) {
            const float l = w.left(z);
            CHECK(l >= 0 && l <= 1);
        }
    }

    /* A game that paints what is far black: learnt on the way there, and taken
     * back on what is seen from afar later. */
    {
        SceneWorld far;
        Scene v;
        auto look = [&](int tz) {
            v.camera(0, 0, 0, tz);
            for (int i = 0; i < 32; i++) v.tile(-800 + i % 8 * 200, -400 + i / 8 * 200, i * 100);
            for (size_t i = 0; i < v.prims.size(); i++) {
                ScenePrim &p = v.prims[i];
                p.textured = true;
                const double z = tz + (double)i * 100;
                const uint32_t c = (uint32_t)(128 * std::min(std::max((11000 - z) / 5000, 0.0), 1.0));
                for (uint32_t k = 0; k < 4; k++) p.rgb[k] = c * 0x10101u;
            }
            far.update(v.frame());
        };
        for (int i = 0; i < 12; i++) look(14000);
        CHECK(far.left(20000) == 1 && far.polys[0].prim.rgb[0] == 0);
        for (int tz = 14000; tz > 2000; tz -= 100) look(tz);
        CHECK(far.left(3000) > 0.9f && far.left(14000) < 0.1f);
        /* A depth that is not a number, or below 1, reads as the nearest; an
         * infinite one as the farthest. */
        CHECK(far.left(std::nanf("")) == far.left(1) && far.left(-5) == far.left(1) && far.left(-INFINITY) == far.left(1));
        CHECK(far.left(INFINITY) == far.left(1e30f) && far.left(1e30f) < 0.1f && far.left(1) > 0.9f);
        CHECK(far.polys[0].prim.rgb[0] == 0x808080u);
        look(14000);
        CHECK((far.polys[0].prim.rgb[0] & 255) > 40 && (far.polys[0].prim.rgb[0] & 255) <= 64);
        CHECK(far.polys[0].drawn[0] == 0);
    }

    /* Nothing projected: no camera. */
    s.prims.clear();
    s.vertices.clear();
    w.update(s.frame());
    CHECK(!w.camera.valid);

    if (g_failures) return 1;
    std::printf("scene_world_test: all passed\n");
    return 0;
}
