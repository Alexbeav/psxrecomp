/* Live scene renderer. Contract: include/scene_live.h. */

#include "scene_live.h"

#if !defined(_WIN32)

extern "C" {
void scene_live_start(const SceneLiveOptions *) {}
void scene_live_stop(void) {}
void scene_live_stats(SceneLiveStats *out) { *out = SceneLiveStats{}; }
void scene_live_shot(const char *) {}
void scene_live_test_from_env(void) {}
}

#else

#include "cpu_state.h"
#include "gpu.h"
#include "mod_netplay.h"
#include "scene_capture.h"
#include "scene_d3d9.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" void *psx_host_native_window(void);      /* main.cpp: the HWND of the game, or null */

namespace {

struct Frame {
    std::vector<ScenePrim> prims;
    std::vector<SceneVertex> vertices;
    std::vector<SceneTransform> transforms;
    std::vector<uint16_t> vram;
    uint32_t w = 0, h = 0, vblank = 0;
    double arrived = 0;
    float squash = 1;
    float fog_from = 0, fog_full = 0;  /* SZ; full 0: no fog */
    uint32_t fog_rgb = 0;
};

struct Live {
    std::mutex lock;
    Frame box;                     /* newest frame, guarded */
    bool fresh = false;
    SceneLiveOptions opt{};
    SceneLiveStats stats{};
    std::string shot;
    std::thread thread;
    std::atomic<bool> quit{false}, failed{false};
    HWND child = nullptr, parent = nullptr;
    bool own_window = false;
    float squash = 1;              /* of the frame the game is drawing */
};

Live &live() {
    static Live *l = new Live;     /* never destroyed: the thread may outlive static teardown */
    return *l;
}

double now_s() {
    static const double tick = [] {
        LARGE_INTEGER v;
        QueryPerformanceFrequency(&v);
        return 1.0 / (double)v.QuadPart;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * tick;
}

void write_bmp(const std::string &path, int w, int h) {
    std::vector<uint32_t> px((size_t)w * (size_t)h);
    if (!scene_d3d9_read(px.data(), w, h, 0)) return;
    if (FILE *f = std::fopen(path.c_str(), "wb")) {
        BITMAPFILEHEADER fh{};
        BITMAPINFOHEADER bh{};
        bh.biSize = sizeof bh;
        bh.biWidth = w;
        bh.biHeight = -h;
        bh.biPlanes = 1;
        bh.biBitCount = 32;
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof fh + sizeof bh;
        fh.bfSize = fh.bfOffBits + (DWORD)(w * h * 4);
        std::fwrite(&fh, sizeof fh, 1, f);
        std::fwrite(&bh, sizeof bh, 1, f);
        std::fwrite(px.data(), 4, px.size(), f);
        std::fclose(f);
    }
}

/* The part of the window the picture covers: never taller than the game's 4:3,
 * never wider than what the game draws. */
RECT picture_rect(const SceneLiveOptions &o) {
    Live &L = live();
    RECT r{};
    GetClientRect(L.own_window ? L.child : L.parent, &r);
    const int W = (int)r.right, H = (int)r.bottom;
    const int h = std::min(H, W * 3 / 4);
    const int w = o.wide ? (o.sides ? std::min(W, h * 2) : W) : h * 4 / 3;
    return {(W - w) / 2, (H - h) / 2, (W - w) / 2 + w, (H - h) / 2 + h};
}

void render_thread() {
    Live &L = live();
    SceneLiveOptions o;
    {
        std::lock_guard<std::mutex> g(L.lock);
        o = L.opt;
    }
    RECT at{};                     /* the child was made in make_window, anywhere */
    const RECT first = picture_rect(o);
    int w = (int)(first.right - first.left), h = (int)(first.bottom - first.top);
    char err[160] = "";
    if (!scene_d3d9_open(L.child, std::max(w, 64), std::max(h, 64), o.dll[0] ? o.dll : nullptr, err, sizeof err)) {
        std::lock_guard<std::mutex> g(L.lock);
        std::snprintf(L.stats.error, sizeof L.stats.error, "%s", err);
        L.failed = true;
        return;
    }
    Frame cur;
    uint32_t updates = 0, presents = 0, window_presents = 0, window_updates = 0;
    double per_vblank = 1.0 / 60, interval = 1.0 / 30, shown_at = 0, window_start = now_s();
    double update_time = 0, present_time = 0, next = 0;
    bool visible = false;
    int flat_frames = 0;
    SceneD3d9Counts counts{};
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* high resolution */, TIMER_ALL_ACCESS);
    while (!L.quit.load()) {
        bool fresh = false;
        std::string shot;
        {
            std::lock_guard<std::mutex> g(L.lock);
            o = L.opt;
            if (L.fresh) {
                const uint32_t vb = cur.vblank;
                const double at = cur.arrived;
                std::swap(cur, L.box);
                L.fresh = false;
                fresh = true;
                const uint32_t n = cur.vblank - vb;
                if (at > 0 && n > 0 && n < 8) {
                    const double each = (cur.arrived - at) / n;
                    if (each > 0.002 && each < 0.05) per_vblank += (each - per_vblank) * 0.05;
                    interval = per_vblank * n;
                }
            }
            if (visible) shot.swap(L.shot);
        }
        const RECT pr = picture_rect(o);
        const int nw = (int)(pr.right - pr.left), nh = (int)(pr.bottom - pr.top);
        if (nw >= 64 && nh >= 64) {
            if (!L.own_window && !EqualRect(&pr, &at)) {
                SetWindowPos(L.child, nullptr, pr.left, pr.top, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                at = pr;
            }
            if ((nw != w || nh != h) && scene_d3d9_resize(nw, nh)) {
                w = nw;
                h = nh;
            }
        }
        SceneD3d9Options d{};
        d.unit_scale = 0.1f;
        d.near_z = 1.0f;
        d.far_z = 20000.0f;
        d.draw_hud = 1;
        d.aspect = o.wide && h > 0 ? (float)w / (float)h : 0;
        d.remember = o.remember;
        d.vertex_color = o.path_traced ? o.baked : 1.0f;
        d.auto_lights = o.path_traced ? 160 : 0;
        d.auto_light_gain = o.light_gain;
        d.auto_light_range = 0;
        d.squash = cur.squash;
        d.fog_from = cur.fog_from;
        d.fog_full = o.path_traced ? 0 : cur.fog_full;
        d.fog_rgb = cur.fog_rgb;
        d.water = o.path_traced && o.water;
        double t = now_s();
        if (fresh) {
            const SceneFrame f = {cur.prims.data(), (uint32_t)cur.prims.size(), cur.vertices.data(), (uint32_t)cur.vertices.size(),
                                  cur.transforms.data(), (uint32_t)cur.transforms.size(), cur.vram.data(), cur.w, cur.h};
            scene_d3d9_update(&f, &d);
            updates++;
            window_updates++;
            shown_at = t;
            update_time += now_s() - t;
            scene_d3d9_counts(&counts);
            /* A scene is 3D when the camera was found; a frame or two without
             * one do not flicker the picture. */
            flat_frames = counts.camera ? 0 : flat_frames + 1;
        }
        const bool show = updates > 0 && flat_frames < 3 && t - shown_at < 0.5;
        if (show != visible) {
            visible = show;
            if (!L.own_window) ShowWindowAsync(L.child, show ? SW_SHOWNA : SW_HIDE);
        }
        if (!visible) {
            Sleep(4);
        } else {
            t = now_s();
            const float alpha = o.smooth ? (float)std::min(1.0, (t - shown_at) / interval) : 1.0f;
            if (o.smooth || fresh) {
                if (!scene_d3d9_present(alpha, &d)) scene_d3d9_resize(w, h);
                presents++;
                window_presents++;
                present_time += now_s() - t;
            } else {
                Sleep(1);
            }
            if (!shot.empty()) write_bmp(shot, w, h);
            if (o.max_fps) {
                next = std::max(next + 1.0 / o.max_fps, now_s() - 0.5 / o.max_fps);
                const double wait = next - now_s();
                if (wait > 0.0006 && timer) {
                    LARGE_INTEGER due;
                    due.QuadPart = -(LONGLONG)((wait - 0.0005) * 1e7);
                    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(timer, 100);
                }
                while (now_s() < next) YieldProcessor();
            }
        }
        t = now_s();
        std::lock_guard<std::mutex> g(L.lock);
        SceneLiveStats &s = L.stats;
        s.running = 1;
        s.visible = visible;
        s.width = w;
        s.height = h;
        s.updates = updates;
        s.presents = presents;
        s.polys = counts.polys;
        s.flat = counts.flat;
        s.remembered = counts.remembered;
        s.dark_from = counts.dark_from;
        s.dark_left = counts.dark_left;
        s.lights = counts.lights;
        s.corners_open = counts.corners_open;
        s.corners_halved = counts.corners_halved;
        s.corners_plane = counts.corners_plane;
        s.corners_guessed = counts.corners_guessed;
        s.corners_guessed_near = counts.corners_guessed_near;
        if (t - window_start >= 1) {
            s.fps = (float)(window_presents / (t - window_start));
            s.update_ms = window_updates ? (float)(update_time * 1000 / window_updates) : 0;
            s.present_ms = window_presents ? (float)(present_time * 1000 / window_presents) : 0;
            window_presents = window_updates = 0;
            update_time = present_time = 0;
            window_start = t;
        }
    }
    if (timer) CloseHandle(timer);
    scene_d3d9_close();
}

/* On the thread of the game, which also pumps the messages of the window. */
bool make_window() {
    Live &L = live();
    static bool registered = false;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = inst;
        wc.lpszClassName = L"psxrecomp_scene";
        RegisterClassW(&wc);
        registered = true;
    }
    if (L.own_window) {
        L.child = CreateWindowExW(WS_EX_NOACTIVATE, L"psxrecomp_scene", L"", WS_POPUP | WS_VISIBLE, 0, 0, 1280, 720, nullptr, nullptr,
                                  inst, nullptr);
    } else {
        L.parent = (HWND)psx_host_native_window();
        if (!L.parent) return false;
        RECT r{};
        GetClientRect(L.parent, &r);
        /* Disabled: mouse and keyboard stay with the window of the game. */
        L.child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, L"psxrecomp_scene", L"", WS_CHILD | WS_DISABLED, 0, 0, r.right, r.bottom, L.parent,
                                  nullptr, inst, nullptr);
    }
    return L.child != nullptr;
}

void on_frame() {
    Live &L = live();
    /* This frame was drawn with the last one. */
    const bool wide = !L.failed && L.opt.wide && L.opt.sides && !psx_mod_netplay_is_active();
    const float drawn = L.squash;
    L.squash = wide ? 2 / 3.0f : 1;
    gte_set_scene_squash(wide ? 2 : 1, wide ? 3 : 1);
    float from = 0, full = 0;
    uint32_t rgb = 0;
    gte_take_scene_fog(&from, &full, &rgb);
    gte_set_scene_fog(L.failed || !L.opt.no_fog || psx_mod_netplay_is_active());
    if (L.failed) return;
    if (!L.child) {
        if (!make_window()) return;
        L.quit = false;
        L.thread = std::thread(render_thread);
    }
    const ScenePrim *p;
    const SceneVertex *v;
    const SceneTransform *t;
    SceneCaptureStats st;
    scene_capture_stats(&st);
    GpuDisplayInfo di{};
    gpu_get_display_info(&di);
    const uint32_t np = scene_capture_frame_prims(&p), nv = scene_capture_frame_vertices(&v), nt = scene_capture_frame_transforms(&t);
    const uint16_t *vram = gpu_get_vram();
    std::lock_guard<std::mutex> g(L.lock);
    Frame &b = L.box;
    b.prims.assign(p, p + np);
    b.vertices.assign(v, v + nv);
    b.transforms.assign(t, t + nt);
    b.vram.assign(vram, vram + 1024 * 512);
    b.squash = drawn;
    b.fog_from = from;
    b.fog_full = full;
    b.fog_rgb = rgb;
    b.w = di.width;
    b.h = di.height;
    b.vblank = st.vblank_close;
    b.arrived = now_s();
    L.fresh = true;
}

}  // namespace

extern "C" {

void scene_live_start(const SceneLiveOptions *o) {
    Live &L = live();
    {
        std::lock_guard<std::mutex> g(L.lock);
        L.opt = *o;
    }
    scene_capture_set_enabled(1);
    scene_capture_set_frame_sink(on_frame);
}

void scene_live_stop(void) {
    Live &L = live();
    scene_capture_set_frame_sink(nullptr);
    gte_set_scene_squash(1, 1);
    gte_set_scene_fog(1);
    L.squash = 1;
    L.quit = true;
    if (L.thread.joinable()) L.thread.join();
    if (L.child) DestroyWindow(L.child);
    L.child = L.parent = nullptr;
    L.failed = false;
    std::lock_guard<std::mutex> g(L.lock);
    L.stats.running = L.stats.visible = 0;
    L.fresh = false;
}

void scene_live_stats(SceneLiveStats *out) {
    Live &L = live();
    std::lock_guard<std::mutex> g(L.lock);
    *out = L.stats;
}

void scene_live_shot(const char *path) {
    Live &L = live();
    std::lock_guard<std::mutex> g(L.lock);
    L.shot = path;
}

void scene_live_test_from_env(void) {
    static bool done = false;
    if (done) return;
    done = true;
    const char *env = std::getenv("PSX_SCENE_LIVE_TEST");
    if (!env) return;
    SceneLiveOptions o{};
    std::snprintf(o.dll, sizeof o.dll, "%s", std::strcmp(env, "system") ? env : "");
    o.smooth = o.wide = o.remember = 1;
    o.path_traced = o.dll[0] != 0;
    o.light_gain = 3;
    o.baked = 0.35f;
    o.water = 1;
    o.sides = 1;
    o.no_fog = 1;
    if (const char *to = std::getenv("PSX_SCENE_LIVE_TEXTURES")) scene_d3d9_dump_textures(to);
    live().own_window = true;
    scene_live_start(&o);
}

}  // extern "C"

#endif
