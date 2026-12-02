/* scene_lights.h — where a light recovered from painted shading sits and how
 * strong it may be (docs/scene_render.md, "Lights").
 *
 * A PS1 game paints light into vertex colours: a bright spot on a wall fades
 * over some distance. A point light at height h above a flat surface gives it
 * h / (h^2 + x^2)^1.5 at a distance x along it, which is half of the light's
 * peak at x = 0.766 h. So the height at which a light reproduces the painted
 * spot follows from how far the painted brightness takes to halve. A light put
 * much closer than that makes a small spot far brighter than the game painted
 * it: the hot spots and white blobs of a light that sits on its wall.
 *
 * Pure functions, so that the Windows-only renderer and the tests share them. */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

/* What a light of strength 1 gives a surface point at squared distance d2,
 * seen at cos_in from its normal. The light's size softens the near field. */
inline float scene_light_share(float unit2, float d2, float cos_in) {
    if (cos_in <= 0) return 0;
    return unit2 / (d2 + unit2 * 0.1f) * cos_in;
}

/* x at which a point light's light on a flat surface below it falls to half. */
constexpr float kSceneLightHalfAt = 0.766f;

/* Distance along the surface at which the painted brightness around a light's
 * place falls to half of it, from the other samples on the same surface. A
 * spot that never halves within `limit` returns `limit`.
 *
 * S has float pos[3], normal[3] (unit) and lum. Samples lie off their
 * surface by the same lift as the light's own place, so the plane test
 * compares them directly: a sample more than `plane` off it is on another
 * surface, such as a parallel one nearby. */
template <class S>
float scene_light_half_radius(const S &at, const S *samples, size_t n, float limit, float plane) {
    float half = limit;
    for (size_t i = 0; i < n; i++) {
        const S &b = samples[i];
        if (b.lum >= at.lum * 0.5f) continue;
        float facing = 0, off = 0, d2 = 0;
        for (int j = 0; j < 3; j++) {
            const float dv = b.pos[j] - at.pos[j];
            facing += b.normal[j] * at.normal[j];
            off += dv * at.normal[j];
            d2 += dv * dv;
        }
        if (facing < 0.9f || std::fabs(off) > plane) continue;
        const float along = std::sqrt(std::max(d2 - off * off, 0.0f));
        if (along > 0) half = std::min(half, along);
    }
    return half;
}

/* Height above its surface for a light whose painted spot halves at `half`. */
inline float scene_light_height(float half, float lo, float hi) {
    return std::min(std::max(half / kSceneLightHalfAt, lo), std::max(lo, hi));
}

/* Most strength a light at height h may have so that the spot right below it
 * is no brighter than the game painted it there. */
inline float scene_light_cap(float painted, float unit2, float h) {
    const float peak = scene_light_share(unit2, h * h, 1.0f);
    return peak > 0 ? painted / peak : painted;
}
