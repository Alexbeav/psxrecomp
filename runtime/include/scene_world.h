#ifndef SCENE_WORLD_H
#define SCENE_WORLD_H

/* Turns scene-capture frames into a world: a camera, textured polygons with
 * stable world positions, and the polygons the game has shown before but is
 * not drawing now (docs/scene_render.md).
 *
 * The camera needs no game knowledge. Level geometry is projected through
 * one matrix that nothing else shares, so the transform most vertices used
 * is the world-to-view matrix. Its row lengths are the picture scale the
 * game folds into it, which belongs to the projection. */

#include "scene_capture.h"

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

struct SceneFrame {
    const ScenePrim *prims;
    uint32_t nprims;
    const SceneVertex *vertices;        /* sorted by id */
    uint32_t nvertices;
    const SceneTransform *transforms;   /* sorted by id */
    uint32_t ntransforms;
    const uint16_t *vram;               /* 1024 x 512 */
    uint32_t display_w, display_h;
};

struct SceneCamera {
    bool  valid;           /* false: world space is view space this frame */
    float r[9];            /* world to view, orthonormal rows, y down */
    float t[3];
    float sx, sy;          /* picture scale of the matrix rows, relative to the depth row */
    float k;               /* world units to view units */
    float h;
    float ofx, ofy;        /* projection centre, pixels */
};

enum : uint8_t { SCENE_SRC_STATIC = 1, SCENE_SRC_MOVING = 2, SCENE_SRC_ESTIMATED = 4 };

struct ScenePoly {
    ScenePrim prim;
    float pos[4][3];       /* world, already times camera k, y down */
    float from[4][3];      /* where the frame before had it; pos when unmatched */
    uint8_t source;        /* SCENE_SRC_* bits of its corners */
    uint64_t key;          /* static polygons: identity across frames */
    uint32_t last_seen;
    uint32_t seen;         /* frames it was drawn; animated surfaces stay low */
    uint32_t misses;       /* frames it was due on screen and not drawn */
    void *texture;         /* the renderer's, kept with a remembered polygon */
};

class SceneWorld {
public:
    /* Reads one frame. Later calls replace the result of the earlier ones,
     * except the remembered static polygons. */
    void update(const SceneFrame &f);
    void forget() { memory_.clear(); k_ = 0; }

    SceneCamera camera{};
    SceneCamera previous{};                    /* the frame before; equal to camera after a cut */
    /* The camera at a point between the two, 0 to 1. */
    SceneCamera between(float a) const;
    std::vector<ScenePoly> polys;              /* this frame, submission order */
    std::vector<ScenePrim> flat;               /* picture-space primitives, submission order */
    std::unordered_map<uint64_t, ScenePoly> &memory() { return memory_; }
    uint32_t frame() const { return frame_; }
    int origin_x = 0, origin_y = 0;            /* the picture's corner in VRAM */

private:
    std::unordered_map<uint64_t, ScenePoly> memory_;
    uint32_t frame_ = 0;
    float k_ = 0;
    std::unordered_map<uint64_t, std::vector<std::array<float, 12>>> last_;   /* polygon identity -> places */
};

#endif
