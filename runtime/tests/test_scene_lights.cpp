/* test_scene_lights.cpp — where a recovered light sits and how strong it may be
 * (scene_lights.h): a light as high above its wall as its painted spot is
 * wide reproduces that spot's falloff, other surfaces and brighter samples do
 * not shorten the spot, and no light outshines the painted spot it came from.
 * These are the rules that keep path traced lights from making hot spots and
 * white blobs on the surface they were found on. */

#include "scene_lights.h"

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

struct Sample { float pos[3], normal[3], lum; };

/* A wall in the plane z = lift facing +z, painted brightest at the origin and
 * falling to half at `half`, sampled on a grid. */
static std::vector<Sample> wall(float half, float lift, float size, int n) {
    std::vector<Sample> s;
    for (int i = -n; i <= n; i++)
        for (int j = -n; j <= n; j++) {
            const float x = size * (float)i / (float)n, y = size * (float)j / (float)n;
            const float r2 = x * x + y * y;
            s.push_back({{x, y, lift}, {0, 0, 1}, 1.0f / (1.0f + r2 / (half * half))});
        }
    return s;
}

static void share_falls_with_distance_and_angle() {
    const float unit2 = 1;
    CHECK(scene_light_share(unit2, 4, 1) < scene_light_share(unit2, 1, 1));
    CHECK(scene_light_share(unit2, 1, 0.5f) < scene_light_share(unit2, 1, 1));
    CHECK(scene_light_share(unit2, 1, 0) == 0);
    CHECK(scene_light_share(unit2, 1, -0.5f) == 0);
    /* Far from the light it is the inverse square law. */
    CHECK(std::fabs(scene_light_share(unit2, 100, 1) * 100 - 1) < 0.01f);
}

static void half_radius_of_a_painted_spot() {
    const float lift = 5;
    std::vector<Sample> s = wall(40, lift, 200, 40);
    const Sample &at = s[s.size() / 2];
    CHECK(at.pos[0] == 0 && at.pos[1] == 0);
    const float half = scene_light_half_radius(at, s.data(), s.size(), 400, 2.5f);
    /* The grid steps 5: the first sample under half lies just past 40. */
    CHECK(half > 40 && half < 46);

    /* A uniformly lit wall never halves: the spot is as wide as the limit. */
    std::vector<Sample> flat = s;
    for (Sample &b : flat) b.lum = 1;
    CHECK(scene_light_half_radius(at, flat.data(), flat.size(), 300, 2.5f) == 300);

    /* Dark samples on another surface (the floor below, a wall at right angles
     * or one behind) do not cut the spot short. */
    std::vector<Sample> more = flat;
    more.push_back({{5, 0, lift}, {1, 0, 0}, 0.0f});      /* other facing */
    more.push_back({{5, 0, lift + 60}, {0, 0, 1}, 0.0f}); /* parallel, off the plane */
    more.push_back({{5, 0, lift + 4}, {0, 0, 1}, 0.0f});  /* parallel and close */
    more.push_back({{5, 0, lift}, {0, 0, -1}, 0.0f});     /* back side */
    CHECK(scene_light_half_radius(at, more.data(), more.size(), 300, 2.5f) == 300);
}

static void height_reproduces_the_painted_falloff() {
    const float half = 40;
    const float h = scene_light_height(half, 1, 1000);
    /* A point light at h: on the wall below, h / (h^2 + x^2)^1.5 relative to
     * its peak 1 / h^2 halves at the painted half. */
    const float x = half;
    const float rel = h * h * h / std::pow(h * h + x * x, 1.5f);
    CHECK(std::fabs(rel - 0.5f) < 0.01f);
    /* Bounds: never closer than the lift, never further than the limit. */
    CHECK(scene_light_height(0.1f, 9, 100) == 9);
    CHECK(scene_light_height(1e6f, 9, 100) == 100);
    CHECK(scene_light_height(1e6f, 9, 4) == 9);
}

static void close_lights_were_hot_spots() {
    /* The old rule put every light a fixed short lift off its wall. Against a
     * spot that halves at 40, a light 5 off the wall made a spot that halved at
     * under 4: a hot spot ten times smaller than the painted one. */
    const float h_old = 5, x_old_half = h_old * kSceneLightHalfAt;
    CHECK(x_old_half < 4);
    CHECK(scene_light_height(40, 5, 1000) > 50);
}

static void cap_keeps_the_spot_at_its_painted_brightness() {
    const float unit2 = 400, h = 30, painted = 0.8f;
    const float cap = scene_light_cap(painted, unit2, h);
    CHECK(std::fabs(cap * scene_light_share(unit2, h * h, 1) - painted) < 1e-4f);
    /* Closer lights may be less strong; a black spot allows no light. */
    CHECK(scene_light_cap(painted, unit2, h / 2) < cap);
    CHECK(scene_light_cap(0, unit2, h) == 0);
}

int main() {
    share_falls_with_distance_and_angle();
    half_radius_of_a_painted_spot();
    height_reproduces_the_painted_falloff();
    close_lights_were_hot_spots();
    cap_keeps_the_spot_at_its_painted_brightness();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("scene_lights_test: all passed\n");
    return 0;
}
