/* The live scene renderer at process exit (scene_live.h).
 *
 * The game leaves by std::exit (PSX_EXIT_AFTER_MS, netplay, the window closing),
 * which runs static destructors while the renderer's thread may still be in
 * scene_d3d9_update. That thread used the Direct3D 9 state of scene_d3d9.cpp
 * while the state's destructor was freeing it: an access violation (MGS,
 * 2026-12-03). The state now outlives the thread; exit also must not wait for
 * the thread, which can be stuck inside the d3d9 runtime.
 *
 * The test runs itself as a child: the child starts the live renderer on the
 * system d3d9 with a window of its own, feeds it frames from a second thread,
 * and calls std::exit(0) while the renderer is busy. Each child must exit 0
 * within 30 s.
 * When Direct3D 9 cannot open a device here, the test says so and skips. */

#include "scene_capture.h"
#include "scene_live.h"
#include "cpu_state.h"
#include "gpu.h"
#include "mod_netplay.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

/* What scene_live.cpp reads from the rest of the runtime. */
namespace {
SceneFrameSink g_sink = nullptr;
/* Never destroyed: the producer thread still writes it while std::exit runs. */
std::vector<uint16_t> &g_vram = *new std::vector<uint16_t>(1024 * 512, 0x8001);
std::atomic<uint32_t> g_vblank{0};
}  // namespace

extern "C" {
void scene_capture_set_enabled(int) {}
void scene_capture_set_frame_sink(SceneFrameSink sink) { g_sink = sink; }
void scene_capture_stats(SceneCaptureStats *out) {
    *out = SceneCaptureStats{};
    out->vblank_close = g_vblank.load();
}
uint32_t scene_capture_frame_prims(const ScenePrim **out) { static const ScenePrim empty{}; *out = &empty; return 0; }
uint32_t scene_capture_frame_vertices(const SceneVertex **out) { static const SceneVertex empty{}; *out = &empty; return 0; }
uint32_t scene_capture_frame_transforms(const SceneTransform **out) { static const SceneTransform empty{}; *out = &empty; return 0; }
void gpu_get_display_info(GpuDisplayInfo *out) {
    *out = GpuDisplayInfo{};
    out->width = 320;
    out->height = 240;
}
const uint16_t *gpu_get_vram(void) { return g_vram.data(); }
void gte_set_scene_squash(int, int) {}
void gte_set_scene_fog(int) {}
int gte_take_scene_fog(float *start, float *full, uint32_t *rgb) { *start = *full = 0; *rgb = 0; return 0; }
int psx_mod_netplay_is_active(void) { return 0; }
void *psx_host_native_window(void) { return nullptr; }
}

namespace {

constexpr int kSkip = 77;

int child() {
    _putenv("PSX_SCENE_LIVE_TEST=system");
    scene_live_test_from_env();
    if (!g_sink) return 2;
    /* The first frame makes the window and starts the render thread. */
    g_vblank++;
    g_sink();
    SceneLiveStats s{};
    for (int i = 0; i < 400; i++) {
        scene_live_stats(&s);
        if (s.running || s.error[0]) break;
        Sleep(5);
    }
    if (s.error[0] || !s.running) {
        std::printf("no Direct3D 9 device: %s\n", s.error);
        return kSkip;
    }
    std::thread([] {
        for (;;) {
            g_vblank++;
            /* Change the picture so every update copies and compares VRAM. */
            g_vram[(g_vblank.load() * 4099u) % g_vram.size()] ^= 0x1F;
            g_sink();
            Sleep(1);
        }
    }).detach();
    for (int i = 0; i < 400; i++) {
        scene_live_stats(&s);
        if (s.updates > 20) break;
        Sleep(5);
    }
    /* Exit only while the renderer is busy, or the run proves nothing. */
    if (s.updates <= 20) {
        std::printf("renderer never got busy: %u updates\n", (unsigned)s.updates);
        std::fflush(stdout);
        std::_Exit(3);
    }
    std::exit(0);
}

}  // namespace

int main(int argc, char **argv) {
    if (argc > 1 && !std::strcmp(argv[1], "--child")) return child();
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, sizeof self);
    const std::string cmd = std::string("\"") + self + "\" --child";
    int bad = 0;
    for (int run = 0; run < 12; run++) {
        STARTUPINFOA si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        std::vector<char> line(cmd.begin(), cmd.end());
        line.push_back(0);
        if (!CreateProcessA(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            std::printf("scene_live_exit_test: cannot start the child (%lu)\n", GetLastError());
            return 1;
        }
        DWORD code = 0;
        if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess, 0xDEAD);
            WaitForSingleObject(pi.hProcess, 5000);
            std::printf("scene_live_exit_test: run %d did not exit within 30 s\n", run);
        }
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (code == kSkip) {
            std::printf("scene_live_exit_test: skipped, Direct3D 9 has no device on this host\n");
            return 0;
        }
        if (code != 0) {
            std::printf("scene_live_exit_test: run %d exited 0x%08lX\n", run, code);
            bad++;
        }
    }
    if (bad) {
        std::printf("scene_live_exit_test: %d of 12 exits failed\n", bad);
        return 1;
    }
    std::printf("scene_live_exit_test: all passed\n");
    return 0;
}
