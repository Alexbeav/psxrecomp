/* Direct3D 9 fixed-function scene renderer. Contract: include/scene_d3d9.h. */

#include "scene_d3d9.h"
#include "scene_lights.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define XXH_INLINE_ALL
#include "../third_party/xxhash.h"

namespace {

struct Vtx { float x, y, z, nx, ny, nz; DWORD c; float u, v; };
constexpr DWORD kFvf = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | D3DFVF_TEX1;

/* at: the painted place it was found at, lifted off its surface like every
 * sample; pos: where it shines from, h above that surface; own: the painted
 * shading at its place, which its spot may not outshine. */
struct Light { float lum, rgb[3], pos[3], normal[3], reach = 0, at[3] = {}, own[3] = {}, h = 0; };

/* x, y and size of the part of a page a polygon samples: what else lies on the
 * page comes and goes without changing the texture. */
struct Cell { uint32_t x, y, n; };
struct TexKey {
    uint32_t page, clut, window;
    Cell cell;
    std::tuple<uint64_t, uint32_t, uint32_t> id() const {
        return std::make_tuple((uint64_t)page << 32 | clut, window, cell.x << 20 | cell.y << 10 | cell.n);
    }
};
struct Texture { IDirect3DTexture9 *tex; uint32_t last_use; };

/* World-space normals of a polygon's corners, rounded over its neighbours. */
struct Normals { float n[4][3]; uint32_t at; };
typedef std::unordered_map<uint64_t, std::vector<std::array<float, 3>>> Corners;

struct Piece { uint64_t key; const ScenePoly *q; const Normals *n; };
struct Batch {
    const ScenePrim *first;
    IDirect3DTexture9 *tex;
    std::vector<Piece> level;       /* unmoving polygons */
    std::vector<Piece> moving;
};

/* What a decoded page was made of, so an untouched one is not decoded again. */
struct Decoded { IDirect3DTexture9 *tex; uint64_t hash; uint32_t blocks; std::vector<uint16_t> clut; };

/* A level of water: the squares of a grid that its polygons cover. */
struct Pool {
    float y, top;                                     /* world, renderer units; top: the highest wave of late */
    std::set<std::pair<int, int>> squares;
};

struct Device {
    HMODULE dll = nullptr;
    IDirect3D9 *d3d = nullptr;
    IDirect3DDevice9 *dev = nullptr;
    int w = 0, h = 0;
    uint32_t frame = 0;
    std::vector<uint16_t> vram;                       /* of the last update */
    uint32_t changed[32] = {};                        /* update each 64x256 block last changed */
    std::map<std::tuple<uint64_t, uint32_t, uint32_t>, Decoded> decoded;
    D3DPRESENT_PARAMETERS pp{};
    std::unordered_map<uint64_t, Texture> textures;   /* content hash -> texture */
    uint32_t update = 0;
    float display_w = 320, display_h = 240;
    std::vector<Batch> batches;
    std::vector<Light> use;
    std::vector<IDirect3DTexture9 *> flat_tex;
    std::vector<float> flat_stp;    /* of each copy: share of drawn texels the GPU blends */
    std::vector<float> flat_drawn;  /* and share of texels drawn at all */
    std::unordered_set<void *> keep;
    SceneWorld world;
    std::vector<Light> lights;    /* recovered, world space */
    std::vector<Light> fill;      /* of what moves */
    Corners corners;                                  /* of the level */
    std::unordered_map<uint64_t, Normals> shade;      /* of the level, by polygon */
    std::vector<Normals> moving;
    float room = 0;                                   /* sight distance of late */
    std::vector<Pool> pools;
    float square = 0;                                 /* of those grids */
    IDirect3DTexture9 *surface = nullptr;
    char dump[512] = "";
    std::vector<uint32_t> px = std::vector<uint32_t>(256 * 256);  /* texture_for's decode buffer */
};

/* Never destroyed: the live renderer's thread may still be drawing while a game
 * that leaves by std::exit runs the static destructors (scene_live.cpp), and
 * waiting for that thread at exit can hang when the d3d9 runtime is stuck. */
Device &g = *new Device;

/* How much of a semi-transparent texel shows: half, all, all, a quarter. */
uint32_t semi_alpha(uint32_t mode) { return mode == 0 ? 128 : mode == 3 ? 64 : 255; }

uint32_t to_argb(uint16_t p, uint32_t semi) {
    if (p == 0) return 0;                             /* transparent texel */
    const uint32_t r = (p & 31) * 255 / 31, gg = ((p >> 5) & 31) * 255 / 31, b = ((p >> 10) & 31) * 255 / 31;
    /* Semi-transparency applies per texel where the STP bit is set. */
    const uint32_t a = p & 0x8000 ? semi : 255;
    return (a << 24) | (r << 16) | (gg << 8) | b;
}

void dump_texture(const uint32_t *px, uint32_t n) {
    if (!g.dump[0]) return;
    char path[600];
    std::snprintf(path, sizeof path, "%s/%016llX.bmp", g.dump, (unsigned long long)XXH3_64bits(px, n * n * 4));
    if (FILE *o = std::fopen(path, "wb")) {
        BITMAPFILEHEADER fh{};
        BITMAPINFOHEADER bh{};
        bh.biSize = sizeof bh;
        bh.biWidth = (LONG)n;
        bh.biHeight = -(LONG)n;
        bh.biPlanes = 1;
        bh.biBitCount = 32;
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof fh + sizeof bh;
        fh.bfSize = fh.bfOffBits + n * n * 4;
        std::fwrite(&fh, sizeof fh, 1, o);
        std::fwrite(&bh, sizeof bh, 1, o);
        std::fwrite(px, 4, n * n, o);
        std::fclose(o);
    }
}

IDirect3DTexture9 *make_texture(const uint32_t *px, uint32_t n) {
    IDirect3DTexture9 *tex = nullptr;
    if (FAILED(g.dev->CreateTexture(n, n, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr))) return nullptr;
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, 0))) {
        for (uint32_t y = 0; y < n; y++)
            std::memcpy((char *)lr.pBits + y * lr.Pitch, px + y * n, n * 4);
        tex->UnlockRect(0);
    }
    dump_texture(px, n);
    return tex;
}

/* Decodes the part of the page the primitive samples, with its palette. */
IDirect3DTexture9 *texture_for(const SceneFrame &f, const TexKey &k) {
    std::vector<uint32_t> &px = g.px;
    const uint32_t px0 = (k.page & 15) * 64, py0 = ((k.page >> 4) & 1) * 256;
    const uint32_t depth = (k.page >> 7) & 3;
    const uint32_t semi = k.window >> 31 ? semi_alpha((k.window >> 29) & 3) : 255;
    const uint32_t cx = (k.clut & 63) * 16, cy = (k.clut >> 6) & 511;
    const uint32_t mx = (k.window & 31) * 8, my = ((k.window >> 5) & 31) * 8;
    const uint32_t ox = ((k.window >> 10) & 31) * 8, oy = ((k.window >> 15) & 31) * 8;
    uint32_t blocks = 0;
    for (uint32_t i = 0; i < (depth == 0 ? 1u : depth == 1 ? 2u : 4u); i++)
        blocks = std::max(blocks, g.changed[(py0 ? 16 : 0) + (((k.page & 15) + i) & 15)]);
    const auto id = k.id();
    const uint32_t n = k.cell.n;
    const uint32_t entries = depth == 0 ? 16 : depth == 1 ? 256 : 0;
    std::vector<uint16_t> clut(entries);
    for (uint32_t i = 0; i < entries; i++) clut[i] = f.vram[cy * 1024 + ((cx + i) & 1023)];
    auto was = g.decoded.find(id);
    if (was != g.decoded.end() && was->second.blocks >= blocks && was->second.clut == clut) {
        auto t = g.textures.find(was->second.hash);
        if (t != g.textures.end() && t->second.tex == was->second.tex) {
            t->second.last_use = g.update;
            return t->second.tex;
        }
    }
    uint64_t hash = 1469598103934665603ull ^ n;
    for (uint32_t y = 0; y < n; y++)
        for (uint32_t x = 0; x < n; x++) {
            const uint32_t u = k.cell.x + x, v = k.cell.y + y;
            const uint32_t tu = (u & ~mx) | (ox & mx), tv = (v & ~my) | (oy & my);
            const uint16_t *row = f.vram + ((py0 + tv) & 511) * 1024;
            uint16_t t;
            if (depth == 0) {
                const uint16_t w = row[(px0 + tu / 4) & 1023];
                t = f.vram[cy * 1024 + ((cx + ((w >> ((tu & 3) * 4)) & 15)) & 1023)];
            } else if (depth == 1) {
                const uint16_t w = row[(px0 + tu / 2) & 1023];
                t = f.vram[cy * 1024 + ((cx + ((w >> ((tu & 1) * 8)) & 255)) & 1023)];
            } else {
                t = row[(px0 + tu) & 1023];
            }
            const uint32_t c = to_argb(t, semi);
            px[y * n + x] = c;
            hash = (hash ^ c) * 1099511628211ull;
        }
    auto it = g.textures.find(hash);
    if (it != g.textures.end()) {
        it->second.last_use = g.update;
        g.decoded[id] = {it->second.tex, hash, g.update, std::move(clut)};
        return it->second.tex;
    }
    IDirect3DTexture9 *tex = make_texture(px.data(), n);
    if (!tex) return nullptr;
    g.textures[hash] = {tex, g.update};
    g.decoded[id] = {tex, hash, g.update, std::move(clut)};
    return tex;
}

/* PS1 colour 128 is full. The device doubles it, or the vertex colour does
 * (Remix does not take the doubling stage). */
DWORD diffuse(const ScenePrim &p, uint32_t k, float vertex_color, bool twice) {
    if (p.textured && p.raw_texture) return twice ? 0xFFFFFFFFu : 0xFF808080u;
    const uint32_t c = p.rgb[k];
    uint32_t r = c & 255, gg = (c >> 8) & 255, b = (c >> 16) & 255;
    if (p.textured && !p.semi_trans && vertex_color < 1) {
        /* Part of the shading as a factor, the lights bring the rest. */
        auto blend = [&](uint32_t v) { return (uint32_t)(128 * std::pow(std::max((float)v, 2.0f) / 128, vertex_color)); };
        r = blend(r);
        gg = blend(gg);
        b = blend(b);
    }
    if (p.textured && twice) {
        r = std::min(r * 2, 255u);
        gg = std::min(gg * 2, 255u);
        b = std::min(b * 2, 255u);
    }
    uint32_t a = p.semi_trans && !p.textured ? semi_alpha((p.texpage >> 5) & 3) : 255;
    if (twice && p.semi_trans && p.textured && (p.texpage >> 5 & 1)) {
        /* What adds light: Remix takes its strength from the alpha alone. */
        const uint32_t most = std::max({r, gg, b, 1u});
        a = (uint32_t)(255 * std::pow((float)most / 255, 1.4f));
        r = r * 255 / most;
        gg = gg * 255 / most;
        b = b * 255 / most;
    }
    return (a << 24) | (r << 16) | (gg << 8) | b;
}

void set_blend(const ScenePrim &p) {
    IDirect3DDevice9 *d = g.dev;
    d->SetRenderState(D3DRS_ALPHATESTENABLE, p.textured && !p.semi_trans);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, p.semi_trans);
    d->SetRenderState(D3DRS_ZWRITEENABLE, !p.semi_trans);
    if (!p.semi_trans) return;
    const uint32_t mode = (p.texpage >> 5) & 3;
    d->SetRenderState(D3DRS_BLENDOP, mode == 2 ? D3DBLENDOP_REVSUBTRACT : D3DBLENDOP_ADD);
    d->SetRenderState(D3DRS_SRCBLEND, mode == 2 ? D3DBLEND_ONE : D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND, mode == 0 ? D3DBLEND_INVSRCALPHA : D3DBLEND_ONE);
}

void set_stages(bool textured, bool twice) {
    IDirect3DDevice9 *d = g.dev;
    if (!textured) d->SetTexture(0, nullptr);
    d->SetTextureStageState(0, D3DTSS_COLOROP, !textured ? D3DTOP_SELECTARG2 : twice ? D3DTOP_MODULATE : D3DTOP_MODULATE2X);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, textured ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
}

Cell cell_of(const ScenePrim &p) {
    if (p.kind != SCENE_PRIM_POLY || (p.tex_window & 0xFFFFF)) return {0, 0, 256};
    uint32_t u0 = 255, u1 = 0, v0 = 255, v1 = 0;
    for (uint32_t i = 0; i < p.nverts; i++) {
        u0 = std::min<uint32_t>(u0, p.u[i]);
        u1 = std::max<uint32_t>(u1, p.u[i]);
        v0 = std::min<uint32_t>(v0, p.v[i]);
        v1 = std::max<uint32_t>(v1, p.v[i]);
    }
    for (uint32_t n = 32; n < 256; n *= 2)
        if (u0 / n == u1 / n && v0 / n == v1 / n) return {u0 / n * n, v0 / n * n, n};
    return {0, 0, 256};
}

TexKey key_of(const ScenePrim &p) {
    return {p.texpage & 0x19Fu, p.clut, (p.tex_window & 0xFFFFF) | (p.semi_trans ? 0x80000000u | (uint32_t)((p.texpage >> 5) & 3) << 29 : 0u), cell_of(p)};
}

uint64_t corner(const float *p) {
    uint64_t h = 1469598103934665603ull;
    for (int j = 0; j < 3; j++) h = (h ^ (uint64_t)(int64_t)std::lround(p[j])) * 1099511628211ull;
    return h;
}

/* The polygon's own normal, on the side the eye is. */
bool face(const ScenePoly &q, const float *eye, float *n) {
    float e1[3], e2[3];
    const uint32_t last = q.prim.nverts - 1;
    for (int j = 0; j < 3; j++) {
        /* A quad by its diagonals. */
        e1[j] = last == 3 ? q.pos[3][j] - q.pos[0][j] : q.pos[1][j] - q.pos[0][j];
        e2[j] = last == 3 ? q.pos[2][j] - q.pos[1][j] : q.pos[2][j] - q.pos[0][j];
    }
    n[0] = e1[1] * e2[2] - e1[2] * e2[1];
    n[1] = e1[2] * e2[0] - e1[0] * e2[2];
    n[2] = e1[0] * e2[1] - e1[1] * e2[0];
    const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (!(len > 1e-3f)) return false;
    float side = 0;
    for (int j = 0; j < 3; j++) side += n[j] * (eye[j] - q.pos[0][j]);
    for (int j = 0; j < 3; j++) n[j] *= (side < 0 ? -1.0f : 1.0f) / len;
    return true;
}

void add_corners(Corners &to, const ScenePoly &q, const float *n) {
    for (uint32_t k = 0; k < q.prim.nverts; k++) {
        auto &v = to[corner(q.pos[k])];
        bool have = v.size() >= 12;
        for (const auto &e : v) have |= e[0] * n[0] + e[1] * n[1] + e[2] * n[2] > 0.995f;
        if (!have) v.push_back({n[0], n[1], n[2]});
    }
}

/* Rounds over the neighbours less than an angle away. */
void round_off(const Corners &from, const ScenePoly &q, const float *n, float least, Normals &out) {
    for (uint32_t k = 0; k < q.prim.nverts; k++) {
        float sum[3] = {n[0], n[1], n[2]};
        auto it = from.find(corner(q.pos[k]));
        if (it != from.end())
            for (const auto &e : it->second) {
                const float d = e[0] * n[0] + e[1] * n[1] + e[2] * n[2];
                if (d < least || d > 0.995f) continue;
                for (int j = 0; j < 3; j++) sum[j] += e[j];
            }
        const float len = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
        for (int j = 0; j < 3; j++) out.n[k][j] = sum[j] / len;
    }
}

/* Level, see-through, in one level plane below the eye: the surface of water. */
void flood(const ScenePoly &q, const float *eye, float s, float down) {
    const ScenePrim &p = q.prim;
    if (!p.semi_trans || !p.textured || ((p.texpage >> 5) & 3) != 0 || q.source != SCENE_SRC_STATIC || g.room <= 0) return;
    float lo[3], hi[3];
    for (int j = 0; j < 3; j++) {
        lo[j] = hi[j] = q.pos[0][j];
        for (uint32_t k = 1; k < p.nverts; k++) {
            lo[j] = std::min(lo[j], q.pos[k][j]);
            hi[j] = std::max(hi[j], q.pos[k][j]);
        }
        lo[j] *= s;
        hi[j] *= s;
    }
    const float wide = std::max(hi[0] - lo[0], hi[2] - lo[2]), y = (lo[1] + hi[1]) / 2;
    /* Nearly: it may have waves. */
    if (hi[1] - lo[1] > wide * 0.15f || (y - eye[1] * s) * down < 0 || wide > g.room) return;
    if (g.square <= 0) g.square = g.room / 60;
    Pool *pool = nullptr;
    for (Pool &e : g.pools)
        if (std::fabs(e.y - y) < g.square * 0.5f) pool = &e;
    if (!pool) {
        if (g.pools.size() >= 16) return;
        g.pools.push_back({y, y, {}});
        pool = &g.pools.back();
    }
    pool->y += (y - pool->y) * 0.01f;
    const float high = down > 0 ? lo[1] : hi[1];
    pool->top = (high - pool->top) * down < 0 ? high : pool->top + (pool->y - pool->top) * 0.0001f;
    const float sq = g.square;
    for (uint32_t t = 0; t + 2 < p.nverts; t++)
        for (int x = (int)std::floor(lo[0] / sq); x <= (int)std::floor(hi[0] / sq); x++)
            for (int z = (int)std::floor(lo[2] / sq); z <= (int)std::floor(hi[2] / sq); z++) {
                const float px = ((float)x + 0.5f) * sq / s, pz = ((float)z + 0.5f) * sq / s;
                int left = 0, right = 0;
                for (uint32_t k = 0; k < 3; k++) {
                    const float *a = q.pos[t + k], *b = q.pos[t + (k + 1) % 3];
                    const float d = (b[0] - a[0]) * (pz - a[2]) - (b[2] - a[2]) * (px - a[0]);
                    left += d >= 0;
                    right += d <= 0;
                }
                if (left == 3 || right == 3) pool->squares.insert({x, z});
            }
}

/* A part is decoded once per frame however many polygons sample it. */
struct FrameTextures {
    const SceneFrame &f;
    std::map<std::tuple<uint64_t, uint32_t, uint32_t>, IDirect3DTexture9 *> have;
    IDirect3DTexture9 *get(const ScenePrim &p) {
        const TexKey k = key_of(p);
        auto r = have.emplace(k.id(), nullptr);
        if (r.second) r.first->second = texture_for(f, k);
        return r.first->second;
    }
};

}  // namespace

extern "C" void scene_d3d9_dump_textures(const char *dir) {
    std::snprintf(g.dump, sizeof g.dump, "%s", dir ? dir : "");
}

extern "C" int scene_d3d9_open(void *hwnd, int width, int height, const char *dll, char *err, uint32_t err_size) {
    auto fail = [&](const char *what, long code) {
        std::snprintf(err, err_size, "%s (0x%08lX)", what, (unsigned long)code);
        scene_d3d9_close();
        return 0;
    };
    /* Remix loads more of its own files by name, up to device creation. */
    const std::string folder = dll ? std::string(dll).substr(0, std::string(dll).find_last_of("\\/")) : "";
    struct Search {
        explicit Search(const char *d) { SetDllDirectoryA(d); }
        ~Search() { SetDllDirectoryA(nullptr); }
    } search(dll ? folder.c_str() : nullptr);
    g.dll = dll ? LoadLibraryExA(dll, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) : LoadLibraryA("d3d9.dll");
    if (!g.dll) return fail("d3d9.dll did not load", (long)GetLastError());
    typedef IDirect3D9 *(WINAPI *Create9)(UINT);
    Create9 create = (Create9)(void *)GetProcAddress(g.dll, "Direct3DCreate9");
    if (!create || !(g.d3d = create(D3D_SDK_VERSION))) return fail("Direct3DCreate9 failed", 0);
    D3DPRESENT_PARAMETERS &pp = g.pp;
    pp = {};
    pp.BackBufferWidth = (UINT)width;
    pp.BackBufferHeight = (UINT)height;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferCount = 1;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = (HWND)hwnd;
    pp.Windowed = TRUE;
    pp.EnableAutoDepthStencil = TRUE;
    pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    const HRESULT hr = g.d3d->CreateDevice(0, D3DDEVTYPE_HAL, (HWND)hwnd,
                                           D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &g.dev);
    if (FAILED(hr)) return fail("CreateDevice failed", hr);
    g.w = width;
    g.h = height;
    return 1;
}

extern "C" void scene_d3d9_close(void) {
    for (auto &t : g.textures) if (t.second.tex) t.second.tex->Release();
    g.textures.clear();
    g.decoded.clear();
    g.vram.clear();
    g.batches.clear();
    g.flat_tex.clear();
    g.lights.clear();
    g.use.clear();
    g.corners.clear();
    g.shade.clear();
    g.moving.clear();
    g.room = 0;
    g.pools.clear();
    g.square = 0;
    if (g.surface) g.surface->Release();
    g.surface = nullptr;
    g.world = SceneWorld{};
    if (g.dev) g.dev->Release();
    if (g.d3d) g.d3d->Release();
    g.dev = nullptr;
    g.d3d = nullptr;
}

extern "C" int scene_d3d9_resize(int width, int height) {
    if (!g.dev) return 0;
    g.pp.BackBufferWidth = (UINT)width;
    g.pp.BackBufferHeight = (UINT)height;
    if (FAILED(g.dev->Reset(&g.pp))) return 0;
    g.w = width;
    g.h = height;
    return 1;
}

extern "C" void scene_d3d9_counts(SceneD3d9Counts *out) {
    *out = {(uint32_t)g.world.polys.size(), (uint32_t)g.world.flat.size(), (uint32_t)g.world.memory().size(),
            (uint32_t)g.use.size(), g.world.camera.valid, 0, g.world.left(1e9f),
            g.world.corners_open, g.world.corners_halved, g.world.corners_plane, g.world.corners_guessed,
            g.world.corners_guessed_near};
    for (float z = 64; z < 60000 && !out->dark_from; z *= 1.1f)
        if (g.world.left(z) < 0.7f) out->dark_from = z;
}

extern "C" void scene_d3d9_update(const SceneFrame *fp, const SceneD3d9Options *o) {
    if (!g.dev) return;
    const SceneFrame &f = *fp;
    g.update++;
    if (g.vram.empty()) g.vram.assign(1024 * 512, 0x8001);
    for (uint32_t b = 0; b < 32; b++)
        for (uint32_t y = 0; y < 256; y++) {
            const size_t at = ((b >> 4) * 256 + y) * 1024 + (b & 15) * 64;
            if (!std::memcmp(&g.vram[at], f.vram + at, 128)) continue;
            g.changed[b] = g.update;
            break;
        }
    std::memcpy(g.vram.data(), f.vram, 1024 * 512 * 2);
    SceneWorld &world = g.world;
    const uint32_t levels = world.levels;
    world.update(f);
    if (world.levels != levels) {
        g.lights.clear();
        g.corners.clear();
        g.shade.clear();
        g.room = 0;
        g.pools.clear();
        g.square = 0;
    }
    const SceneCamera &c = world.camera;
    const float s = o->unit_scale / c.k, W = (float)f.display_w, Hh = (float)f.display_h;
    const float fy[3] = {1, -1, 1};
    g.display_w = W;
    g.display_h = Hh;

    /* Polygons batched by material in first-use order. */
    FrameTextures tex{f, {}};
    struct MatKey {
        int blend, cx, cy, cz;
        void *tex;
        bool operator<(const MatKey &o) const {
            return std::tie(blend, cx, cy, cz, tex) < std::tie(o.blend, o.cx, o.cy, o.cz, o.tex);
        }
    };
    std::map<MatKey, size_t> index;
    g.batches.clear();
    std::vector<Batch> &batches = g.batches;
    const bool lit = o->nlights + o->auto_lights != 0;
    auto subtractive = [](const ScenePrim &p) { return p.semi_trans && ((p.texpage >> 5) & 3) == 2; };
    auto add = [&](const ScenePoly &q, IDirect3DTexture9 *t, bool level) {
        const ScenePrim &p = q.prim;
        MatKey k = {p.semi_trans ? 1 + ((p.texpage >> 5) & 3) : 0, 0, 0, 0, (void *)t};
        if (level) {
            /* The level in cells, so that one polygon coming or going leaves
             * the other meshes as they were. */
            float m[3] = {};
            for (uint32_t i = 0; i < p.nverts; i++)
                for (int j = 0; j < 3; j++) m[j] += q.pos[i][j] * s / (float)p.nverts;
            k.cx = 1 + (int)std::floor(m[0] / 400.0f);
            k.cy = (int)std::floor(m[1] / 400.0f);
            k.cz = (int)std::floor(m[2] / 400.0f);
        } else {
            k.cx = 1 << 30;
        }
        auto r = index.emplace(k, batches.size());
        if (r.second) batches.push_back({&p, t, {}, {}});
        Batch &b = batches[r.first->second];
        (level ? b.level : b.moving).push_back({q.key, &q, nullptr});
    };
    const float eye[3] = {-(c.r[0] * c.t[0] + c.r[3] * c.t[1] + c.r[6] * c.t[2]),
                          -(c.r[1] * c.t[0] + c.r[4] * c.t[1] + c.r[7] * c.t[2]),
                          -(c.r[2] * c.t[0] + c.r[5] * c.t[1] + c.r[8] * c.t[2])};
    std::vector<Light> bright;
    double far_sum = 0;
    const float rest = 2.2f;
    const float lift = o->auto_light_range > 0 ? o->auto_light_offset : g.room * 0.09f;
    auto sample = [&](const ScenePoly &q) {
        const ScenePrim &p = q.prim;
        if (!o->auto_lights || (q.source & (SCENE_SRC_STATIC | SCENE_SRC_MOVING)) != SCENE_SRC_STATIC || p.semi_trans || p.raw_texture) return;
        float e1[3], e2[3], n[3];
        for (int j = 0; j < 3; j++) {
            e1[j] = q.pos[1][j] - q.pos[0][j];
            e2[j] = q.pos[2][j] - q.pos[0][j];
        }
        n[0] = e1[1] * e2[2] - e1[2] * e2[1];
        n[1] = e1[2] * e2[0] - e1[0] * e2[2];
        n[2] = e1[0] * e2[1] - e1[1] * e2[0];
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len < 1e-3f) return;
        /* The lit side is the one the camera sees. */
        float side = 0;
        for (int j = 0; j < 3; j++) side += n[j] * (eye[j] - q.pos[0][j]);
        side = (side > 0 ? 1.0f : -1.0f) / len * lift;
        for (uint32_t k = 0; k < p.nverts; k++) {
            Light l{};
            /* Shading multiplies display values; light adds up in linear ones. */
            for (int j = 0; j < 3; j++) l.rgb[j] = std::pow((float)((q.drawn[k] >> (8 * j)) & 255) / 128.0f, p.textured ? rest : 2.2f);
            l.lum = std::max(l.rgb[0], std::max(l.rgb[1], l.rgb[2]));
            for (int j = 0; j < 3; j++) {
                l.pos[j] = (q.pos[k][j] * s + n[j] * side) * fy[j];
                l.normal[j] = n[j] * (side < 0 ? -1.0f : 1.0f) / len * fy[j];
            }
            float far2 = 0;
            for (int j = 0; j < 3; j++) far2 += (q.pos[k][j] - eye[j]) * (q.pos[k][j] - eye[j]);
            far_sum += std::sqrt(far2) * s;
            bright.push_back(l);
        }
    };
    for (const ScenePoly &q : world.polys) {
        const ScenePrim &p = q.prim;
        if (lit && subtractive(p)) continue;          /* a drawn shadow: real ones replace it */
        IDirect3DTexture9 *t = p.textured ? tex.get(p) : nullptr;
        bool level = false;
        if (q.source == SCENE_SRC_STATIC) {
            auto m = world.memory().find(q.key);
            if (m != world.memory().end()) {
                m->second.texture = t;
                level = m->second.seen >= 4;
            }
        }
        add(q, t, level);
        if (o->water) flood(q, eye, s, c.r[4] < 0 ? -1.0f : 1.0f);
        /* A remembered polygon has the shading of when it was last whole. */
        if (&q < world.polys.data() + world.polys.size() - world.restored) sample(q);
    }
    for (const ScenePoly &q : world.pieces) sample(q);
    if (o->remember && c.valid) {
        /* What the game dropped for distance or for leaving its 4:3 picture. */
        for (auto &e : world.memory()) {
            const ScenePoly &q = e.second;
            if (q.last_seen == world.frame() || q.prim.semi_trans || q.seen < 4 || q.away) continue;
            if (q.texture || !q.prim.textured) add(q, (IDirect3DTexture9 *)q.texture, true);
        }
    }
    float n[3];
    if (g.shade.size() > 60000) {
        g.shade.clear();
        g.corners.clear();
    }
    Corners here;
    size_t moving = 0;
    for (const Batch &b : batches) {
        for (const Piece &i : b.level)
            if (!g.shade.count(i.key) && face(*i.q, eye, n)) add_corners(g.corners, *i.q, n);
        for (const Piece &i : b.moving)
            if (face(*i.q, eye, n)) add_corners(here, *i.q, n);
        moving += b.moving.size();
    }
    g.moving.assign(moving, Normals{});
    moving = 0;
    for (Batch &b : batches) {
        for (Piece &i : b.level) {
            auto r = g.shade.emplace(i.key, Normals{});
            Normals &s0 = r.first->second;
            /* Now and then again: neighbours come into sight later. */
            if ((r.second || g.update - s0.at > 60 + i.key % 64) && face(*i.q, eye, n)) {
                round_off(g.corners, *i.q, n, 0.45f, s0);
                s0.at = g.update;
            }
            i.n = &s0;
        }
        for (Piece &i : b.moving) {
            Normals &s0 = g.moving[moving++];
            if (face(*i.q, eye, n)) round_off(here, *i.q, n, 0.1f, s0);
            i.n = &s0;
        }
    }
    /* Lights the artists baked into the vertex colours: the brightest points
     * of the level, spread apart, kept where they were found. */
    if (!bright.empty()) {
        const float sight = (float)(far_sum / (double)bright.size());
        g.room = g.room > 0 ? g.room + (sight - g.room) * 0.01f : sight;
        std::sort(bright.begin(), bright.end(), [](const Light &a, const Light &b) { return a.lum > b.lum; });
        const float sep = o->auto_light_range > 0 ? o->auto_light_range : g.room * 0.35f;
        for (Light &l : bright) l.reach = sep;
        for (const Light &q : bright) {
            if (q.lum < 0.002f) break;
            bool near_one = false;
            for (const Light &e : g.lights) {
                const float x = e.at[0] - q.pos[0], y = e.at[1] - q.pos[1], z = e.at[2] - q.pos[2];
                near_one |= x * x + y * y + z * z < sep * sep;
            }
            if (near_one || g.lights.size() >= 256) continue;
            /* Bright for its surroundings: a dim place has its own lights. */
            float around = 0, n = 0;
            for (size_t i = 0; i < bright.size(); i += bright.size() / 300 + 1) {
                const float x = bright[i].pos[0] - q.pos[0], y = bright[i].pos[1] - q.pos[1], z = bright[i].pos[2] - q.pos[2];
                if (x * x + y * y + z * z > sep * sep * 4) continue;
                around += bright[i].lum;
                n++;
            }
            if (q.lum * n < around) continue;
            /* As high above its surface as the painted spot is wide: closer, a
             * light makes a small spot much brighter than the game painted. */
            Light l = q;
            l.h = scene_light_height(scene_light_half_radius(q, bright.data(), bright.size(), sep * 2, lift * 0.5f), lift, sep * 0.5f);
            for (int j = 0; j < 3; j++) {
                l.at[j] = q.pos[j];
                l.own[j] = q.rgb[j];
                l.pos[j] = q.pos[j] + q.normal[j] * (l.h - lift);
                l.rgb[j] = std::max(q.rgb[j], 0.001f) * 0.2f;
            }
            g.lights.push_back(l);
        }
    }
    /* Strengths: the lights together should shine on the level as the painted
     * shading says. Each is scaled by what its surroundings lack or exceed. */
    if (!bright.empty() && !g.lights.empty()) {
        std::vector<std::array<float, 6>> sums(g.lights.size());
        std::vector<float> share(g.lights.size()), weight(g.lights.size());
        const size_t step = bright.size() / 400 + 1;
        for (size_t i = g.update % step; i < bright.size(); i += step) {
            const Light &q = bright[i];
            float shine[3] = {};
            for (size_t j = 0; j < g.lights.size(); j++) {
                const Light &l = g.lights[j];
                float d2 = 0, facing = 0, dv[3];
                for (int a = 0; a < 3; a++) {
                    dv[a] = l.pos[a] - (q.pos[a] - q.normal[a] * lift);
                    d2 += dv[a] * dv[a];
                    facing += dv[a] * q.normal[a];
                }
                share[j] = 0;
                if (d2 > l.reach * l.reach * 16 || facing <= 0) continue;
                share[j] = scene_light_share(l.reach * l.reach / 16, d2, facing / std::sqrt(d2 + 1e-6f));
                for (int a = 0; a < 3; a++) shine[a] += share[j] * l.rgb[a];
            }
            for (size_t j = 0; j < g.lights.size(); j++) weight[j] += share[j];
            for (size_t j = 0; j < g.lights.size(); j++)
                for (int a = 0; share[j] > 0 && a < 3; a++) {
                    sums[j][a] += share[j] * q.rgb[a];
                    sums[j][3 + a] += share[j] * shine[a];
                }
        }
        /* What is in view decides the strengths of the lights that reach it; the
         * other lights drift to the mean of those, so that a change of mood (an
         * alarm, a blackout) reaches the whole room. */
        float seen = 0, mean[3] = {};
        for (size_t j = 0; j < g.lights.size(); j++) {
            seen += weight[j];
            for (int a = 0; a < 3; a++) mean[a] += weight[j] * g.lights[j].rgb[a];
        }
        if (seen > 0) {
            const float k = 0.05f * seen / (float)g.lights.size();
            for (size_t j = 0; j < g.lights.size(); j++)
                for (int a = 0; a < 3; a++) {
                    float &v = g.lights[j].rgb[a];
                    const float by = std::sqrt((sums[j][a] + k * mean[a] / seen) / (sums[j][3 + a] + k * v + 1e-9f));
                    v = std::min(std::max(v * std::min(std::max(by, 0.7f), 1.4f), 1e-4f), 1.5f);
                }
        }
    }
    /* However dark around it, no light outshines the painted spot it was
     * found at. In a dim place the fit pushes a light to its limit, which made
     * it a white blob on its wall. */
    for (Light &l : g.lights)
        if (l.h > 0)
            for (int a = 0; a < 3; a++)
                l.rgb[a] = std::min(l.rgb[a], scene_light_cap(l.own[a], l.reach * l.reach / 16, l.h));
    g.use = g.lights;
    std::vector<Light> &use = g.use;
    auto dist = [&](const Light &l) {
        float q = 0;
        for (int j = 0; j < 3; j++) q += (l.pos[j] * fy[j] - eye[j] * s) * (l.pos[j] * fy[j] - eye[j] * s);
        return q;
    };
    std::sort(use.begin(), use.end(), [&](const Light &a, const Light &b) { return dist(a) < dist(b); });
    if (use.size() > o->auto_lights) use.resize(o->auto_lights);
    /* The game lights what moves by other means than the level. Where the
     * level's lights give it less than its painted shading, it gets a light of
     * its own for the rest, above it on the camera's side. */
    struct Body { float pos[3] = {}, rgb[3] = {}, n = 0, r = 0; };
    std::unordered_map<uint32_t, Body> parts;
    if (o->auto_lights && g.room > 0)
        for (int pass = 0; pass < 2; pass++)
            for (const Batch &b : batches)
                for (const Piece &i : b.moving) {
                    const ScenePoly &q = *i.q;
                    const ScenePrim &p = q.prim;
                    if (p.semi_trans || !p.object_key || !(q.source & SCENE_SRC_MOVING)) continue;
                    Body &w = parts[p.object_key];
                    for (uint32_t k = 0; k < p.nverts; k++)
                        if (pass == 0) {
                            w.n++;
                            for (int j = 0; j < 3; j++) {
                                w.pos[j] += q.pos[k][j] * s * fy[j];
                                w.rgb[j] += p.textured && p.raw_texture ? 1.0f : std::pow((float)((p.rgb[k] >> (8 * j)) & 255) / 128.0f, p.textured ? rest : 2.2f);
                            }
                        } else {
                            float d2 = 0;
                            for (int j = 0; j < 3; j++) d2 += std::pow(q.pos[k][j] * s * fy[j] - w.pos[j] / w.n, 2.0f);
                            w.r = std::max(w.r, std::sqrt(d2));
                        }
                }
    std::vector<Body> bodies;
    for (auto &e : parts) {
        Body b = e.second;
        for (int j = 0; j < 3; j++) b.pos[j] /= b.n;
        if (b.r > 0 && b.r < g.room * 0.4f) bodies.push_back(b);
    }
    std::sort(bodies.begin(), bodies.end(), [](const Body &a, const Body &b) { return std::tie(a.r, a.pos[0]) > std::tie(b.r, b.pos[0]); });
    /* Parts that touch are one body. */
    for (size_t i = 0; i < bodies.size(); i++)
        for (size_t j = i + 1; j < bodies.size();) {
            Body &a = bodies[i];
            const Body &b = bodies[j];
            float d2 = 0;
            for (int k = 0; k < 3; k++) d2 += (a.pos[k] - b.pos[k]) * (a.pos[k] - b.pos[k]);
            const float d = std::sqrt(d2);
            if (d > (a.r + b.r) * 1.1f || std::max(a.r, d * b.n / (a.n + b.n) + b.r) > g.room * 0.4f) {
                j++;
                continue;
            }
            const float w = b.n / (a.n + b.n);
            a.r = std::max(a.r + d * w, d * (1 - w) + b.r);
            for (int k = 0; k < 3; k++) {
                a.pos[k] += (b.pos[k] - a.pos[k]) * w;
                a.rgb[k] += b.rgb[k];
            }
            a.n += b.n;
            bodies.erase(bodies.begin() + (ptrdiff_t)j);
            j = i + 1;
        }
    float at[3];
    for (int j = 0; j < 3; j++) at[j] = eye[j] * s * fy[j];
    auto away = [&](const Body &b) { return std::sqrt(std::pow(b.pos[0] - at[0], 2.0f) + std::pow(b.pos[1] - at[1], 2.0f) + std::pow(b.pos[2] - at[2], 2.0f)); };
    std::sort(bodies.begin(), bodies.end(), [&](const Body &a, const Body &b) { return away(a) / a.r < away(b) / b.r; });
    if (bodies.size() > 6) bodies.resize(6);
    std::vector<Light> fill;
    for (const Body &b : bodies) {
        const float d = away(b);
        if (d < b.r * 0.2f) continue;
        Light l{};
        l.reach = b.r * 4;
        float to[3], shine[3] = {};
        for (int j = 0; j < 3; j++) to[j] = (at[j] - b.pos[j]) / d;
        for (int j = 0; j < 3; j++) l.pos[j] = b.pos[j] + b.r * (to[j] * 1.2f + (j == 1 ? 0.8f : 0));
        for (const Light &e : use) {
            float d2 = 0, facing = 0;
            for (int j = 0; j < 3; j++) {
                d2 += (e.pos[j] - b.pos[j]) * (e.pos[j] - b.pos[j]);
                facing += (e.pos[j] - b.pos[j]) * to[j];
            }
            if (d2 > e.reach * e.reach * 16 || facing <= 0) continue;
            const float unit2 = e.reach * e.reach / 16;
            const float s = scene_light_share(unit2, d2, facing / std::sqrt(d2 + 1e-6f));
            for (int j = 0; j < 3; j++) shine[j] += e.rgb[j] * s;
        }
        const Light *was = nullptr;
        for (const Light &e : g.fill)
            if (std::pow(e.pos[0] - l.pos[0], 2.0f) + std::pow(e.pos[1] - l.pos[1], 2.0f) + std::pow(e.pos[2] - l.pos[2], 2.0f) < b.r * b.r * 4) was = &e;
        float lack[3];
        for (int j = 0; j < 3; j++) lack[j] = std::max(b.rgb[j] / b.n - shine[j], 0.0f);
        const float grey = (lack[0] + lack[1] + lack[2]) / 3;
        for (int j = 0; j < 3; j++) {
            /* At the body this light comes to 0.38 of its strength. Pale and
             * weaker than it lacks, since its surroundings get it too. */
            l.rgb[j] = std::min((lack[j] + grey) * 0.5f / 0.38f * 0.35f, 2.0f);
            if (was) l.rgb[j] = was->rgb[j] + (l.rgb[j] - was->rgb[j]) * 0.3f;
        }
        fill.push_back(l);
    }
    g.fill.swap(fill);
    use.insert(use.end(), g.fill.begin(), g.fill.end());
    /* Remembered polygons keep their textures alive. */
    for (auto &m : world.memory())
        if (m.second.texture) g.keep.insert(m.second.texture);
    for (auto it = g.textures.begin(); g.update % 60 == 0 && it != g.textures.end();) {
        if (g.update - it->second.last_use > 600 && !g.keep.count(it->second.tex)) {
            it->second.tex->Release();
            it = g.textures.erase(it);
        } else {
            ++it;
        }
    }
    if (g.decoded.size() > 4096) g.decoded.clear();
    g.keep.clear();
    g.flat_tex.clear();
    g.flat_stp.clear();
    g.flat_drawn.clear();
    for (size_t i = 0; i < world.flat.size(); i++) {
        const ScenePrim &p = world.flat[i];
        const bool copy = i < world.flat_copy.size() && world.flat_copy[i];
        g.flat_tex.push_back(p.textured && !copy ? tex.get(p) : nullptr);
        float drawn = 1.0f;
        g.flat_stp.push_back(copy ? scene_copy_stp(p, g.vram.data(), &drawn) : 1.0f);
        g.flat_drawn.push_back(drawn);
    }
}

extern "C" int scene_d3d9_present(float alpha, const SceneD3d9Options *o) {
    IDirect3DDevice9 *d = g.dev;
    if (!d) return 0;
    g.frame++;
    SceneWorld &world = g.world;
    const SceneCamera c = world.between(alpha);
    const bool lit = o->nlights + o->auto_lights != 0;

    const float s = o->unit_scale / c.k, W = g.display_w, Hh = g.display_h;
    /* The guest picture is shown 4:3 whatever its pixel count. */
    const float guest_aspect = 4.0f / 3.0f, aspect = o->aspect > 0 ? o->aspect : guest_aspect;
    D3DMATRIX proj{}, view{}, ident{};
    ident._11 = ident._22 = ident._33 = ident._44 = 1;
    const float zn = o->near_z, zf = o->far_z;
    proj._11 = 2.0f * c.h * c.sx / W * (guest_aspect / aspect) / (o->squash > 0 ? o->squash : 1);
    proj._22 = 2.0f * c.h * c.sy / Hh;
    proj._33 = zf / (zf - zn);
    proj._34 = 1.0f;
    proj._43 = -zn * zf / (zf - zn);
    /* Projection centre relative to the picture centre, when the game sets one. */
    if (c.ofx > W * 0.25f) proj._31 = (2.0f * c.ofx / W - 1.0f) * (guest_aspect / aspect);
    if (c.ofy > Hh * 0.25f) proj._32 = 1.0f - 2.0f * c.ofy / Hh;
    /* Both spaces flip y, so the rotation stays proper. */
    const float fy[3] = {1, -1, 1};
    for (int row = 0; row < 3; row++) {
        for (int j = 0; j < 3; j++) view.m[j][row] = c.r[row * 3 + j] * fy[row] * fy[j];
        view.m[3][row] = c.t[row] * fy[row] * s;
    }
    view._44 = 1;

    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    d->BeginScene();
    d->SetTransform(D3DTS_PROJECTION, &proj);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_WORLD, &ident);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    d->SetRenderState(D3DRS_ALPHAREF, 8);
    d->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_COLORVERTEX, TRUE);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

    std::vector<D3DLIGHT9> lights;
    auto add_light = [&](const float *pos, const float *rgb, float gain, float range, bool directional, float unit = 100) {
        D3DLIGHT9 l{};
        l.Type = directional ? D3DLIGHT_DIRECTIONAL : D3DLIGHT_POINT;
        l.Diffuse = {rgb[0] * gain, rgb[1] * gain, rgb[2] * gain, 1};
        l.Specular = l.Diffuse;
        l.Position = {pos[0], pos[1], pos[2]};
        l.Direction = l.Position;
        l.Range = range > 0 ? range : 1000.0f;
        l.Attenuation2 = 1.0f / (unit * unit);
        lights.push_back(l);
    };
    for (uint32_t i = 0; i < o->nlights; i++)
        add_light(o->lights[i].pos, o->lights[i].color, 1, o->lights[i].range, o->lights[i].directional != 0);
    for (const Light &l : g.use) add_light(l.pos, l.rgb, o->auto_light_gain, l.reach * 4, false, l.reach / 4);

    if (o->fog_full > 0) {
        /* Starts where the game starts it, full at two and a half times as far. */
        const float from = o->fog_from * s, full = o->fog_full * s * 2.5f;
        DWORD bits[2];
        std::memcpy(&bits[0], &from, 4);
        std::memcpy(&bits[1], &full, 4);
        d->SetRenderState(D3DRS_FOGENABLE, TRUE);
        d->SetRenderState(D3DRS_FOGCOLOR, o->fog_rgb);
        d->SetRenderState(D3DRS_FOGTABLEMODE, D3DFOG_NONE);
        d->SetRenderState(D3DRS_FOGVERTEXMODE, D3DFOG_LINEAR);
        d->SetRenderState(D3DRS_FOGSTART, bits[0]);
        d->SetRenderState(D3DRS_FOGEND, bits[1]);
    }
    d->SetFVF(kFvf);
    size_t next_light = 0;
    for (int pass = 0; pass < 2; pass++)
        for (Batch &b : g.batches) {
            if ((b.first->semi_trans != 0) != (pass == 1)) continue;
            /* Direct3D 9 enables eight lights at a time. A ray-traced back end
             * collects them over the frame, so each draw brings the next eight. */
            if (next_light < lights.size())
                for (DWORD i = 0; i < 8; i++) {
                    const bool on = next_light < lights.size();
                    if (on) d->SetLight(i, &lights[next_light++]);
                    d->LightEnable(i, on);
                }
            set_stages(b.first->textured != 0, lit);
            if (b.first->textured) d->SetTexture(0, b.tex);
            set_blend(*b.first);
            std::vector<Vtx> vtx;
            std::vector<uint16_t> tri;
            uint64_t salt = 0;
            auto emit = [&](const Piece &i) {
                const ScenePoly &q = *i.q;
                const ScenePrim &p = q.prim;
                const uint16_t base = (uint16_t)vtx.size();
                const Cell part = cell_of(p);
                for (uint32_t k = 0; k < p.nverts; k++) {
                    float x[3];
                    for (int j = 0; j < 3; j++) x[j] = (q.from[k][j] + (q.pos[k][j] - q.from[k][j]) * alpha) * s;
                    vtx.push_back({x[0], -x[1], x[2], i.n->n[k][0], -i.n->n[k][1], i.n->n[k][2], diffuse(p, k, o->vertex_color, lit), ((float)p.u[k] - (float)part.x + 0.5f) / (float)part.n,
                                   ((float)p.v[k] - (float)part.y + 0.5f) / (float)part.n});
                }
                static const uint8_t kIdx[2][3] = {{0, 1, 2}, {1, 3, 2}};
                for (uint32_t t = 0; t + 2 < p.nverts; t++, salt >>= 1) {
                    /* Where a triangle starts is free. Remix treats meshes with
                     * equal indices as one mesh that moved, so a level piece
                     * spends the choice on telling itself apart. */
                    for (uint32_t k = 0; k < 3; k++) tri.push_back((uint16_t)(base + kIdx[t][(k + (salt & 1)) % 3]));
                }
            };
            std::sort(b.level.begin(), b.level.end(), [](const Piece &a, const Piece &c) { return a.key < c.key; });
            for (const Piece &q : b.level) salt = (salt ^ q.key) * 1099511628211ull;
            salt ^= salt >> 32;
            for (const Piece &q : b.level)
                if (vtx.size() < 65000) emit(q);
            salt = 0;
            for (const Piece &q : b.moving)
                if (vtx.size() < 65000) emit(q);
            d->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, (UINT)vtx.size(), (UINT)tri.size() / 3, tri.data(), D3DFMT_INDEX16,
                                      vtx.data(), sizeof(Vtx));
        }
    if (o->water && !g.pools.empty()) {
        /* A clear sheet over the painted water, for a material of water. */
        if (!g.surface) {
            uint32_t px[64];
            for (uint32_t i = 0; i < 64; i++) px[i] = 0xFF405A60u + (i & 7) * 0x10000 + (i >> 3);
            g.surface = make_texture(px, 8);
        }
        d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
        d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
        d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
        set_stages(true, lit);
        d->SetTexture(0, g.surface);
        const float sq = g.square, wave = 1 / (sq * 8);
        for (const Pool &e : g.pools) {
            if (e.squares.size() < 100) continue;
            std::map<std::pair<int, int>, std::vector<std::pair<int, int>>> parts;
            for (const auto &q : e.squares) parts[{q.first >> 5, q.second >> 5}].push_back(q);
            for (const auto &part : parts) {
                std::vector<Vtx> vtx;
                std::vector<uint16_t> tri;
                for (const auto &q : part.second) {
                    const uint16_t base = (uint16_t)vtx.size();
                    for (int k = 0; k < 4; k++) {
                        const float x = (float)(q.first + (k & 1)), z = (float)(q.second + (k >> 1));
                        vtx.push_back({x * sq, -e.top, z * sq, 0, c.r[4] < 0 ? -1.0f : 1.0f, 0, 0xFFFFFFFFu, x * sq * wave, z * sq * wave});
                    }
                    for (int k : {0, 2, 1, 1, 2, 3}) tri.push_back((uint16_t)(base + k));
                }
                d->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, (UINT)vtx.size(), (UINT)tri.size() / 3, tri.data(), D3DFMT_INDEX16,
                                          vtx.data(), sizeof(Vtx));
            }
        }
        d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    }
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    /* Picture-space primitives in the order the game drew them. */
    if (o->draw_hud) {
        D3DMATRIX ortho{};
        ortho._11 = 2.0f / g.w;
        ortho._22 = -2.0f / g.h;
        ortho._33 = 1;
        ortho._41 = -1.0f;
        ortho._42 = 1.0f;
        ortho._44 = 1;
        d->SetTransform(D3DTS_PROJECTION, &ortho);
        d->SetTransform(D3DTS_VIEW, &ident);
        d->SetRenderState(D3DRS_ZENABLE, FALSE);
        d->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
        const float sy = g.h / Hh, sx = sy * (guest_aspect * Hh / W), x0 = (g.w - W * sx) * 0.5f;
        /* Remix traces at the first such draw and loses it: an unseen one. */
        if (!world.flat.empty()) {
            Vtx q[3] = {};
            q[1].x = q[2].y = 2;
            set_stages(false, lit);
            d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
            d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
            d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
            d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
            d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
            d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, q, sizeof(Vtx));
            if (lit) {
                /* Haze and dull reflections leave no black: move it down. */
                Vtx all[4] = {};
                for (int k = 0; k < 4; k++) {
                    all[k].x = (k & 1) ? (float)g.w : 0.0f;
                    all[k].y = (k & 2) ? (float)g.h : 0.0f;
                    all[k].c = 0xFF0E0E0Eu;
                }
                const RECT whole = {0, 0, g.w, g.h};
                d->SetScissorRect(&whole);
                d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_REVSUBTRACT);
                d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_INVDESTCOLOR);
                d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
                d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, all, sizeof(Vtx));
            }
        }
        for (size_t i = 0; i < world.flat.size(); i++) {
            const ScenePrim &p = world.flat[i];
            Vtx q[4] = {};
            int n = p.nverts;
            /* Draw offsets place the picture inside its VRAM buffer. */
            const float ox = (float)(p.off_x - world.origin_x), oy = (float)(p.off_y - world.origin_y);
            if (p.kind == SCENE_PRIM_RECT) {
                n = 4;
                for (int k = 0; k < 4; k++) {
                    const float dx = (k & 1) ? (float)p.w : 0.0f, dy = (k & 2) ? (float)p.h : 0.0f;
                    q[k].x = p.x[0] + dx;
                    q[k].y = p.y[0] + dy;
                    q[k].u = (p.u[0] + dx) / 256.0f;
                    q[k].v = (p.v[0] + dy) / 256.0f;
                    q[k].c = diffuse(p, 0, 1, lit);
                }
            } else {
                const Cell part = cell_of(p);
                for (int k = 0; k < n; k++) {
                    q[k].x = p.x[k];
                    q[k].y = p.y[k];
                    q[k].u = ((float)p.u[k] - (float)part.x + 0.5f) / (float)part.n;
                    q[k].v = ((float)p.v[k] - (float)part.y + 0.5f) / (float)part.n;
                    q[k].c = diffuse(p, (uint32_t)k, 1, lit);
                }
            }
            /* A bar across the whole picture crosses the wide picture too, and
             * so does a copy of the whole picture. */
            const bool copy = i < world.flat_copy.size() && world.flat_copy[i];
            bool bar = (!p.textured || copy) && p.kind != SCENE_PRIM_LINE;
            float lo = 1e9f, hi = -1e9f;
            for (int k = 0; k < n; k++) {
                lo = std::min(lo, q[k].x + ox);
                hi = std::max(hi, q[k].x + ox);
            }
            bar &= lo <= 1 && hi >= W - 1;
            for (int k = 0; k < n; k++) {
                const float px = q[k].x + ox;
                /* A copy laid in strips: the edges of the picture are the edges of the window. */
                q[k].x = bar ? (px > W * 0.5f ? (float)g.w : 0.0f) : copy && px <= 1 ? 0.0f : copy && px >= W - 1 ? (float)g.w : x0 + px * sx;
                q[k].y = (q[k].y + oy) * sy;
            }
            const float cl = (float)(p.clip_x0 - world.origin_x), ct = (float)(p.clip_y0 - world.origin_y);
            RECT rc = {(LONG)(x0 + cl * sx), (LONG)(ct * sy), (LONG)(x0 + (float)(p.clip_x1 + 1 - world.origin_x) * sx),
                       (LONG)((float)(p.clip_y1 + 1 - world.origin_y) * sy)};
            if (bar || copy) {
                if (bar || lo <= 1) rc.left = 0;
                if (bar || hi >= W - 1) rc.right = g.w;
            }
            rc.left = std::max(rc.left, 0L);
            rc.top = std::max(rc.top, 0L);
            rc.right = std::min(rc.right, (LONG)g.w);
            rc.bottom = std::min(rc.bottom, (LONG)g.h);
            if (rc.left >= rc.right || rc.top >= rc.bottom) continue;
            d->SetScissorRect(&rc);
            if (copy) {
                /* A copy of the picture over itself (Metal Gear Solid's night
                 * vision, a fade through a colour): the picture times k, as a
                 * darkening pass and, where k is above 1, a brightening one. */
                if (p.kind == SCENE_PRIM_LINE) continue;
                float k[3];
                scene_copy_tint(p, k, i < g.flat_stp.size() ? g.flat_stp[i] : 1.0f,
                                i < g.flat_drawn.size() ? g.flat_drawn[i] : 1.0f);
                set_stages(false, lit);
                d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                for (int pass = 0; pass < 2; pass++) {
                    float most = 0;
                    DWORD rgb = 0xFF000000u;
                    for (int j = 0; j < 3; j++) {
                        const float v = pass == 0 ? std::min(k[j], 1.0f) : std::min(std::max(k[j] - 1, 0.0f), 1.0f);
                        most = std::max(most, v);
                        rgb |= (DWORD)std::lround(v * 255) << (16 - 8 * j);
                    }
                    if (pass == 0 ? std::min(k[0], std::min(k[1], k[2])) >= 0.999f : most <= 0.001f) continue;
                    d->SetRenderState(D3DRS_SRCBLEND, pass == 0 ? D3DBLEND_ZERO : D3DBLEND_DESTCOLOR);
                    d->SetRenderState(D3DRS_DESTBLEND, pass == 0 ? D3DBLEND_SRCCOLOR : D3DBLEND_ONE);
                    for (Vtx &e : q) e.c = rgb;
                    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, (UINT)n - 2, q, sizeof(Vtx));
                }
                continue;
            }
            set_stages(p.textured != 0, lit);
            if (p.textured) d->SetTexture(0, g.flat_tex[i]);
            set_blend(p);
            if (p.kind == SCENE_PRIM_LINE) {
                /* As thick as a pixel of the game's picture. */
                const float dx = q[1].x - q[0].x, dy = q[1].y - q[0].y, len = std::max(std::sqrt(dx * dx + dy * dy), 1e-3f);
                const float nx = -dy / len * sy * 0.5f, ny = dx / len * sy * 0.5f;
                q[2] = q[0];
                q[3] = q[1];
                q[0].x -= nx; q[0].y -= ny;
                q[1].x -= nx; q[1].y -= ny;
                q[2].x += nx; q[2].y += ny;
                q[3].x += nx; q[3].y += ny;
                for (Vtx &e : q) {
                    e.x += sx * 0.5f;
                    e.y += sy * 0.5f;
                }
                n = 4;
            }
            d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, (UINT)n - 2, q, sizeof(Vtx));
        }
    }
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->EndScene();
    const HRESULT hr = d->Present(nullptr, nullptr, nullptr, nullptr);
    return SUCCEEDED(hr);
}

extern "C" int scene_d3d9_read(uint32_t *out, int w, int h, int front) {
    IDirect3DDevice9 *d = g.dev;
    if (!d || w != g.w || h != g.h) return 0;
    IDirect3DSurface9 *src = nullptr, *dst = nullptr;
    int ok = 0;
    if (SUCCEEDED(d->CreateOffscreenPlainSurface((UINT)g.w, (UINT)g.h, front ? D3DFMT_A8R8G8B8 : D3DFMT_X8R8G8B8,
                                                 D3DPOOL_SYSTEMMEM, &dst, nullptr))) {
        HRESULT hr;
        if (front) hr = d->GetFrontBufferData(0, dst);
        else if (SUCCEEDED(hr = d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &src))) hr = d->GetRenderTargetData(src, dst);
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(hr) && SUCCEEDED(dst->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            for (int y = 0; y < g.h; y++) std::memcpy(out + y * g.w, (char *)lr.pBits + y * lr.Pitch, (size_t)g.w * 4);
            dst->UnlockRect();
            ok = 1;
        }
    }
    if (src) src->Release();
    if (dst) dst->Release();
    return ok;
}
