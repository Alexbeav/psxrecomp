#ifndef SCENE_LIVE_H
#define SCENE_LIVE_H

/* Shows the running game through the scene renderer (docs/scene_render.md).
 * Each closed scene-capture frame is copied to a render thread that redraws it
 * as 3D at its own rate, in a child window over the game picture. The game
 * itself runs and draws as always; whenever a frame is not a 3D scene (menus,
 * movies, loading) the child window hides and the game picture shows. Windows
 * only; elsewhere scene_live_start does nothing. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SceneLiveOptions {
    char  dll[1024];      /* d3d9.dll to load; "" = the system one */
    int   smooth;         /* redraw between game frames */
    int   wide;           /* fill the window; 0 = keep 4:3 */
    int   remember;       /* keep level polygons the game stopped drawing */
    int   path_traced;    /* pass recovered lights, mix out the baked ones */
    uint32_t max_fps;     /* 0 unlimited */
    float light_gain;
    float baked;          /* 0 to 1: how much of the baked vertex colours stays */
    int   no_fog;          /* take the depth fog of the game out of its colours */
    int   sides;           /* the game draws a wider part of its scene, for wide */
    int   water;           /* path traced: clear sheets over see-through level floors */
} SceneLiveOptions;

void scene_live_start(const SceneLiveOptions *o);   /* also changes a running one */
void scene_live_stop(void);

typedef struct SceneLiveStats {
    int      running, visible, width, height;
    uint32_t updates, presents, polys, flat, remembered, lights;
    float dark_from, dark_left;    /* where the game starts to darken with distance, and what it leaves in the end */
    uint32_t corners_open, corners_halved, corners_plane, corners_guessed, corners_guessed_near;   /* SceneD3d9Counts */
    float    fps, update_ms, present_ms;            /* over the last second */
    char     error[160];
} SceneLiveStats;
void scene_live_stats(SceneLiveStats *out);
/* Writes the next presented picture as a BMP. */
void scene_live_shot(const char *path);
/* Debug builds: PSX_SCENE_LIVE_TEST="<dll or empty>" starts it with a window
 * of its own, for a run that has none. */
void scene_live_test_from_env(void);

#ifdef __cplusplus
}
#endif
#endif
