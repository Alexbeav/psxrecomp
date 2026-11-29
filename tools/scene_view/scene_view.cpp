/* Replays a scene recording (runtime/src/scene_record.cpp) in a window through
 * runtime/src/scene_d3d9.cpp, without the game. Windows only.
 *
 * scene_view <scene.bin> [--dll <d3d9.dll>] [--size WxH] [--frame N] [--play] [--smooth]
 *            [--seconds S] [--shot <file.bmp>] [--scale F] [--aspect F]
 *            [--no-hud] [--vertex-color F] [--warm N] [--remember]
 *            [--auto-lights max,gain,offset,range] [--dump-textures <dir>]
 *            [--light x,y,z,r,g,b,range] [--sun x,y,z,r,g,b] */

#include "scene_d3d9.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

struct Frame {
    uint32_t head[8];
    std::vector<ScenePrim> p;
    std::vector<SceneVertex> v;
    std::vector<SceneTransform> t;
    std::vector<uint16_t> vram;
};

static bool load(const char *path, std::vector<Frame> &out) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    uint32_t h[4];
    if (std::fread(h, 4, 4, f) != 4 || h[0] != 0x4E435350u || h[1] != sizeof(ScenePrim) ||
        h[2] != sizeof(SceneVertex) || h[3] != sizeof(SceneTransform)) {
        std::fclose(f);
        return false;
    }
    for (;;) {
        Frame r;
        if (std::fread(r.head, 4, 8, f) != 8) break;
        r.p.resize(r.head[2]);
        r.v.resize(r.head[3]);
        r.t.resize(r.head[4]);
        r.vram.resize(1024 * 512);
        if (std::fread(r.p.data(), sizeof r.p[0], r.p.size(), f) != r.p.size() ||
            std::fread(r.v.data(), sizeof r.v[0], r.v.size(), f) != r.v.size() ||
            std::fread(r.t.data(), sizeof r.t[0], r.t.size(), f) != r.t.size() ||
            std::fread(r.vram.data(), 2, r.vram.size(), f) != r.vram.size()) break;
        out.push_back(std::move(r));
    }
    std::fclose(f);
    return !out.empty();
}

static void shot(int cw, int ch, const char *path, int front) {
    std::vector<uint32_t> px((size_t)cw * (size_t)ch);
    if (!scene_d3d9_read(px.data(), cw, ch, front)) { std::puts(front ? "no front buffer" : "no back buffer"); return; }
    if (FILE *f = std::fopen(path, "wb")) {
        BITMAPFILEHEADER fh{};
        BITMAPINFOHEADER bh{};
        bh.biSize = sizeof bh;
        bh.biWidth = cw;
        bh.biHeight = -ch;
        bh.biPlanes = 1;
        bh.biBitCount = 32;
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof fh + sizeof bh;
        fh.bfSize = fh.bfOffBits + (DWORD)(cw * ch * 4);
        std::fwrite(&fh, sizeof fh, 1, f);
        std::fwrite(&bh, sizeof bh, 1, f);
        std::fwrite(px.data(), 4, px.size(), f);
        std::fclose(f);
    }
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcA(h, m, w, l);
}

int main(int argc, char **argv) {
    if (argc < 2) { std::puts("usage: scene_view <scene.bin> [options]"); return 2; }
    const char *dll = nullptr, *out = nullptr;
    int W = 1280, H = 720, frame = 0, play = 0, warm = 0, interpolate = 0;
    double seconds = 0;
    float fixed_alpha = 1;
    std::vector<SceneD3d9Light> lights;
    SceneD3d9Options o{};
    o.unit_scale = 0.1f;
    o.near_z = 1.0f;
    o.far_z = 20000.0f;
    o.draw_hud = 1;
    o.vertex_color = 1;
    for (int i = 2; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--dll") dll = next();
        else if (a == "--size") std::sscanf(next(), "%dx%d", &W, &H);
        else if (a == "--frame") frame = std::atoi(next());
        else if (a == "--play") play = 1;
        else if (a == "--smooth") interpolate = 1;
        else if (a == "--alpha") fixed_alpha = (float)std::atof(next());
        else if (a == "--seconds") seconds = std::atof(next());
        else if (a == "--shot") out = next();
        else if (a == "--scale") o.unit_scale = (float)std::atof(next());
        else if (a == "--aspect") o.aspect = (float)std::atof(next());
        else if (a == "--no-hud") o.draw_hud = 0;
        else if (a == "--vertex-color") o.vertex_color = (float)std::atof(next());
        else if (a == "--warm") warm = std::atoi(next());
        else if (a == "--remember") o.remember = 1;
        else if (a == "--auto-lights")
            std::sscanf(next(), "%u,%f,%f,%f", &o.auto_lights, &o.auto_light_gain, &o.auto_light_offset, &o.auto_light_range);
        else if (a == "--dump-textures") scene_d3d9_dump_textures(next());
        else if (a == "--light" || a == "--sun") {
            SceneD3d9Light l{};
            l.directional = a == "--sun";
            std::sscanf(next(), "%f,%f,%f,%f,%f,%f,%f", &l.pos[0], &l.pos[1], &l.pos[2],
                        &l.color[0], &l.color[1], &l.color[2], &l.range);
            lights.push_back(l);
        }
    }
    o.lights = lights.data();
    o.nlights = (uint32_t)lights.size();
    std::vector<Frame> fr;
    if (!load(argv[1], fr)) { std::puts("cannot read the recording"); return 1; }
    std::printf("%zu frames\n", fr.size());

    SetProcessDPIAware();
    WNDCLASSA wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "scene_view";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassA(&wc);
    HWND w = CreateWindowExA(WS_EX_TOPMOST, "scene_view", "scene_view", WS_POPUP | WS_VISIBLE,
                             0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
    char err[256] = "";
    if (!scene_d3d9_open(w, W, H, dll, err, sizeof err)) { std::printf("%s\n", err); return 1; }
    std::puts("device open");
    std::fflush(stdout);
    const ULONGLONG t0 = GetTickCount64();
    unsigned long long n = 0;
    bool run = true;
    size_t shown = (size_t)-1;
    while (run) {
        MSG m;
        while (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT || (m.message == WM_KEYDOWN && m.wParam == VK_F12)) run = false;
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
        const double t = (double)(GetTickCount64() - t0) / 1000.0;
        size_t i = (size_t)frame % fr.size();
        /* Show the frames before it first, so the remembered level is there. */
        if (!play && n < (unsigned long long)warm) i = (size_t)(frame - warm + (int)n < 0 ? 0 : frame - warm + (int)n);
        if (play) i = (i + (size_t)(t * 30)) % fr.size();
        const Frame &r = fr[i];
        SceneFrame f = {r.p.data(), (uint32_t)r.p.size(), r.v.data(), (uint32_t)r.v.size(),
                        r.t.data(), (uint32_t)r.t.size(), r.vram.data(), r.head[6] & 0xFFFF, r.head[6] >> 16};
        float alpha = fixed_alpha;
        if (play) alpha = interpolate ? (float)(t * 30 - (double)(size_t)(t * 30)) : 1.0f;
        if (i != shown) scene_d3d9_update(&f, &o);
        shown = i;
        if (!scene_d3d9_present(alpha, &o)) { std::puts("present failed"); break; }
        n++;
        if (seconds > 0 && t >= seconds) run = false;
    }
    std::printf("%llu presents, %.1f fps\n", n, (double)n / ((double)(GetTickCount64() - t0) / 1000.0));
    if (out) {
        shot(W, H, out, 0);
        shot(W, H, (std::string(out) + ".front.bmp").c_str(), 1);
    }
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 0);
}
