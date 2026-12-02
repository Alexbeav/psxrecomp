#ifndef SCENE_D3D9_H
#define SCENE_D3D9_H

/* Draws one scene-capture frame as real 3D through a Direct3D 9
 * fixed-function device (docs/scene_render.md). The d3d9.dll is loaded from a
 * caller-chosen folder, so the same code drives the system Direct3D 9 (for
 * debugging) or a ray-tracing replacement such as the RTX Remix runtime. */

#include "scene_world.h"

extern "C" {

typedef struct SceneD3d9Light {
    float pos[3];          /* world space, renderer units, y up */
    float color[3];        /* linear, may exceed 1 */
    float range;
    int   directional;     /* pos is then the direction the light travels */
} SceneD3d9Light;

typedef struct SceneD3d9Options {
    float unit_scale;      /* guest units -> renderer units (1 = 1 cm) */
    float near_z, far_z;   /* renderer units */
    float aspect;          /* picture aspect of the 3D view; 0 = the guest 4:3 */
    const SceneD3d9Light *lights;
    uint32_t nlights;
    int   draw_hud;
    uint32_t auto_lights;  /* at most this many lights recovered from the baked vertex colours; 0 none */
    float auto_light_gain; /* brightness of those */
    float auto_light_offset, auto_light_range;   /* distance off the lit surface and spacing, renderer units; range 0 fits both to the level */
    float vertex_color;    /* 0 white, 1 the baked colours of the game; between mixes */
    float squash;          /* gte_set_scene_squash of the frame; 0 is 1 */
    float fog_from, fog_full;  /* the depth fog taken out of the game (SZ), for a lighter one; full 0 none */
    uint32_t fog_rgb;
    int   water;           /* lay a clear sheet over level see-through surfaces */
    int   remember;        /* also draw level polygons the game is not drawing now */
} SceneD3d9Options;

/* dll: full path of d3d9.dll, or NULL for the system one. Returns 1. */
int  scene_d3d9_open(void *hwnd, int width, int height, const char *dll, char *err, uint32_t err_size);
void scene_d3d9_close(void);
int  scene_d3d9_resize(int width, int height);   /* also recovers a lost device */
typedef struct SceneD3d9Counts {
    uint32_t polys, flat, remembered, lights;
    int camera;
    float dark_from, dark_left;
    /* Corners without a projection: all, middles of edges, on their patch's
     * plane, guessed, guessed near the camera (scene_world.h). */
    uint32_t corners_open, corners_halved, corners_plane, corners_guessed, corners_guessed_near;
} SceneD3d9Counts;
void scene_d3d9_counts(SceneD3d9Counts *out);    /* of the last update */
/* A new game frame; then any number of pictures of it. alpha 0 to 1 moves the
 * camera and everything that moves from the frame before to this one. */
void scene_d3d9_update(const SceneFrame *f, const SceneD3d9Options *o);
int  scene_d3d9_present(float alpha, const SceneD3d9Options *o);   /* 0 on device loss */
/* Dumps every texture as <dir>/<hash>.bmp as it is created; NULL stops. */
void scene_d3d9_dump_textures(const char *dir);
/* Copies the back buffer (or the presented picture) as XRGB, top row first.
 * 0 when the picture is not w by h. */
int  scene_d3d9_read(uint32_t *out, int w, int h, int front);

}
#endif
