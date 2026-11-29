/* Scene recorder: writes closed scene-capture frames to one binary file that
 * tools can replay without the game (docs/scene_capture.md, "Recording").
 *
 * PSX_SCENE_RECORD="<path>,<frames>[,<skip>]" arms it; it records from the
 * first frame capture closes, or after <skip> of them, and stops after <frames>. Debug builds only. The file holds
 * game data (VRAM), so it stays on the player's machine. */

#include "scene_capture.h"
#include "gpu.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

FILE *s_file;
uint32_t s_left, s_skip;

void put(const void *p, size_t n) { std::fwrite(p, 1, n, s_file); }

void record_frame() {
    if (!s_file) return;
    if (s_skip) { s_skip--; return; }
    const ScenePrim *p; const SceneVertex *v; const SceneTransform *t;
    SceneCaptureStats st;
    scene_capture_stats(&st);
    GpuDisplayInfo di{};
    gpu_get_display_info(&di);
    const uint32_t np = scene_capture_frame_prims(&p);
    const uint32_t nv = scene_capture_frame_vertices(&v);
    const uint32_t nt = scene_capture_frame_transforms(&t);
    const uint32_t head[8] = {st.frame_number, st.vblank_close, np, nv, nt,
                              di.display_x | (di.display_y << 16), di.width | (di.height << 16),
                              (uint32_t)di.depth24};
    put(head, sizeof head);
    put(p, np * sizeof *p);
    put(v, nv * sizeof *v);
    put(t, nt * sizeof *t);
    put(gpu_get_vram(), 1024u * 512u * 2u);
    if (--s_left == 0) {
        std::fclose(s_file);
        s_file = nullptr;
        scene_capture_set_frame_sink(nullptr);
    }
}

}  // namespace

extern "C" void scene_record_arm_from_env(void) {
    static bool done = false;
    if (done) return;
    done = true;
    const char *env = std::getenv("PSX_SCENE_RECORD");
    const char *comma = env ? std::strchr(env, ',') : nullptr;
    if (!comma) return;
    char *end = nullptr;
    s_left = (uint32_t)std::strtoul(comma + 1, &end, 10);
    if (*end == ',') s_skip = (uint32_t)std::strtoul(end + 1, nullptr, 10);
    s_file = s_left ? std::fopen(std::string(env, comma).c_str(), "wb") : nullptr;
    if (!s_file) return;
    const uint32_t head[4] = {0x4E435350u /* PSCN */, (uint32_t)sizeof(ScenePrim),
                              (uint32_t)sizeof(SceneVertex), (uint32_t)sizeof(SceneTransform)};
    put(head, sizeof head);
    scene_capture_set_frame_sink(record_frame);
}
