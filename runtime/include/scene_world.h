#ifndef SCENE_WORLD_H
#define SCENE_WORLD_H

/* Turns scene-capture frames into a world: a camera, textured polygons with
 * stable world positions, and the polygons the game has shown before but is
 * not drawing now (docs/scene_render.md).
 *
 * The camera needs no game knowledge. The level rests, so the rotation most
 * vertices used is the world-to-view rotation. Its row lengths are the
 * picture scale the game folds into it, which belongs to the projection.
 * Meshes that rest, each with an origin of its own, are put in one world by
 * where the eye is from each. */

#include "scene_capture.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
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
    bool moved;            /* seen from a second place, so no chance line-up of other points */
    float eye[3];          /* the first */
    bool away;             /* remembered polygons: seen from behind, where the game never drew it */
    uint32_t misses;       /* frames it was due on screen and not drawn */
    uint32_t drawn[4];     /* the colours the game gave it, prim's are without the dark of distance */
    uint32_t close[4];     /* those of when it was closest ... */
    float close_z;         /* ... and how far that was */
    uint32_t first[4];     /* further away, on the way there */
    float first_z;
    void *texture;         /* the renderer's, kept with a remembered polygon */
};

struct SceneMatrixKey {
    int32_t v[15];
    bool operator<(const SceneMatrixKey &o) const { return std::memcmp(v, o.v, sizeof v) < 0; }
};

class SceneWorld {
public:
    /* Reads one frame. Later calls replace the result of the earlier ones,
     * except the remembered static polygons. */
    void update(const SceneFrame &f);
    void forget() { memory_.clear(); objects_.clear(); corner_of_.clear(); last_.clear(); k_ = 0; lost_ = 0; levels++; paint_.clear(); }
    /* How much of its colour the game leaves at a distance, 0 to 1. */
    float left(float z) const;

    SceneCamera camera{};
    SceneCamera previous{};                    /* the frame before; equal to camera after a cut */
    /* The camera at a point between the two, 0 to 1. */
    SceneCamera between(float a) const;
    std::vector<ScenePoly> polys;              /* this frame, submission order */
    std::vector<ScenePoly> pieces;             /* subdivided parts replaced by their remembered polygon */
    uint32_t levels = 0;                       /* how often a new level began */
    uint32_t restored = 0;                     /* the last polys are remembered ones drawn for their pieces */
    std::vector<ScenePrim> flat;               /* picture-space primitives, submission order */
    /* Parallel to flat: 1 where the primitive copies the game's own picture
     * back over it (a tint, a blur). Not a surface; scene_copy_tint says what
     * it does to the picture under it. */
    std::vector<uint8_t> flat_copy;
    std::unordered_map<uint64_t, ScenePoly> &memory() { return memory_; }
    uint32_t frame() const { return frame_; }
    uint32_t corners_open = 0, corners_halved = 0;   /* without a projection; of those, placed as middles of edges */
    /* Of the rest: placed on their patch's plane, or guessed (at a depth fitted
     * to a patch that is not flat, or at the mean depth of their polygon's known
     * corners; near: closer than four times the projection distance), where
     * slivers come from. */
    uint32_t corners_plane = 0, corners_guessed = 0, corners_guessed_near = 0;
    int origin_x = 0, origin_y = 0;            /* the picture's corner in VRAM */

private:
    struct Group;
    /* A mesh that stays where it is: part of the level. */
    struct Object { float at[3] = {}, k = 1; uint32_t seen = 0, last = 0, corners = 0; };
    SceneCamera locate(const SceneFrame &f, std::map<SceneMatrixKey, Group> &groups,
                       std::unordered_map<uint32_t, const Group *> &group_of, SceneMatrixKey &main);
    void whole();
    void prune(const SceneFrame &f);
    void undim();
    struct Dim { float left = 1, seen = 1, n = 0; };
    Dim dim_[40];                              /* by distance, four steps to its double */
    struct Paint { float rgb[3] = {}, n = 0; };
    std::unordered_map<uint64_t, Paint> paint_;   /* what a material is painted with, close up */
    std::vector<Object> objects_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> corner_of_;   /* local corner -> objects */
    std::unordered_map<uint64_t, ScenePoly> memory_;
    uint32_t frame_ = 0;
    float k_ = 0;
    int areas_[2][2] = {{-1, -1}, {-1, -1}};   /* corners of the pictures it draws in turn */
    uint32_t lost_ = 0;                        /* frames in a row with the level moving */
    std::unordered_map<uint64_t, std::vector<std::array<float, 12>>> last_;   /* polygon identity -> places */
};

/* What a copy of the picture drawn back over it does to that picture, per
 * channel: out = picture * k. The copy is the picture modulated by its colour
 * (128 is 1); opaque it replaces the picture, semi-transparent it blends
 * with it in the GPU's mode. A blur, half the old picture over the new at the
 * neutral colour, gives k = 1: the tint stays and the blur is left out.
 * The GPU blends only the texels whose bit 15 is set and draws the others
 * opaque; stp is the share of such texels among those drawn. Texels of 0000
 * are not drawn at all and leave the picture as it was; drawn is the share of
 * the others. */
void scene_copy_tint(const ScenePrim &p, float k[3], float stp = 1.0f, float drawn = 1.0f);
/* Those shares, from the 1024x512 VRAM the frame closed with: a grid over the
 * texels a copy (15-bit texture) reads, through its texture window. Returns
 * stp; *drawn, when given, gets the drawn share. */
float scene_copy_stp(const ScenePrim &p, const uint16_t *vram, float *drawn = nullptr);

#endif
