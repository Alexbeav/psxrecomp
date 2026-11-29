/*
 * Framework-owned 3D scene renderer mod, available to every game.
 *
 * mods/builtin/packages/psx.enhancement.scene-render targets game_id "*".
 * Default off. It observes the game through scene capture and redraws it in a
 * window of its own over the game picture. Guest memory is never written; with
 * sides or clear_fog the GTE answers the game a little differently.
 */
#include "mod_plugins.h"
#include "scene_live.h"

#include <stdlib.h>
#include <string.h>

#define PKG "psx.enhancement.scene-render"

static int text_is(const char *id, const char *want) {
    char v[32] = "";
    (void)psx_mod_option_value(PKG, "scene-render", id, v, sizeof v);
    return strcmp(v, want) == 0;
}

static int number(const char *id, int lo, int hi, int fallback) {
    char v[32] = "";
    (void)psx_mod_option_value(PKG, "scene-render", id, v, sizeof v);
    char *end = v;
    const long n = strtol(v, &end, 10);
    return end == v || n < lo || n > hi ? fallback : (int)n;
}

static void scene_render_request(void) {
    SceneLiveOptions o;
    memset(&o, 0, sizeof o);
    o.path_traced = text_is("renderer", "path_traced");
    if (o.path_traced && !psx_mod_current_resource_path("runtime", o.dll, sizeof o.dll))
        o.path_traced = 0;
    o.smooth = text_is("smooth", "true");
    o.wide = text_is("wide", "true");
    o.remember = text_is("draw_distance", "true");
    o.sides = text_is("sides", "true");
    o.no_fog = text_is("clear_fog", "true");
    o.water = text_is("water", "true");
    o.max_fps = (uint32_t)number("limit", 0, 1000, 0);
    o.light_gain = (float)number("light", 1, 400, 100) * 0.03f;
    o.baked = (float)number("baked", 0, 100, 35) / 100.0f;
    scene_live_start(&o);
}

static int scene_render_changed(const char *id, const char *value) {
    (void)id; (void)value;
    scene_render_request();
    return 1;
}

PSX_MOD_CONSTRUCTOR(psx_register_builtin_scene_render_plugin) {
    (void)psx_mod_register_activation_plugin("psx.scene-render", scene_render_request);
    (void)psx_mod_register_option_changed_plugin("psx.scene-render", scene_render_changed);
}
