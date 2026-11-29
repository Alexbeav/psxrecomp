/* Typed scene capture: GTE projections joined to GP0 primitives.
 * Contract and data model: include/scene_capture.h. Format of the per-game
 * adapter: docs/scene_capture.md. Host memory only; never touches guest
 * state. */

#include "scene_capture.h"
#include "cpu_state.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" {
int g_scene_capture_on = 0;
}

namespace {

constexpr uint32_t kVertexCap = 1u << 17;
constexpr uint32_t kTransformCap = 1u << 14;
constexpr uint32_t kMaxFramePrims = 1u << 16;

struct TransformKeyFields {        /* the fields compared to detect a change */
    int16_t rt[9]; int32_t tr[3]; uint16_t h; int32_t ofx, ofy;
    int16_t l[9], lc[9]; int32_t bk[3], fc[3]; int16_t dqa; int32_t dqb;
    bool operator==(const TransformKeyFields &o) const {
        return std::memcmp(rt, o.rt, sizeof rt) == 0 && std::memcmp(tr, o.tr, sizeof tr) == 0 &&
               h == o.h && ofx == o.ofx && ofy == o.ofy &&
               std::memcmp(l, o.l, sizeof l) == 0 && std::memcmp(lc, o.lc, sizeof lc) == 0 &&
               std::memcmp(bk, o.bk, sizeof bk) == 0 && std::memcmp(fc, o.fc, sizeof fc) == 0 &&
               dqa == o.dqa && dqb == o.dqb;
    }
};

struct State {
    uint32_t window = 4;
    std::string adapter_game;

    uint32_t vblank = 0;
    uint32_t caller_ra = 0;
    uint32_t pending_rot = 0, pending_trans = 0;

    std::vector<SceneVertex> vertices = std::vector<SceneVertex>(kVertexCap);
    uint32_t next_vertex = 1;
    std::vector<uint32_t> before = std::vector<uint32_t>(kVertexCap);   /* by vertex: an earlier one with the same SXY */
    std::vector<SceneTransform> transforms = std::vector<SceneTransform>(kTransformCap);
    uint32_t next_transform = 1;
    bool have_transform = false;
    TransformKeyFields last{};
    std::unordered_map<uint32_t, uint32_t> by_sxy;          /* packed -> vertex id */
    std::unordered_map<uint32_t, uint32_t> ra_ordinal;      /* caller ra -> count this frame */

    /* open frame */
    std::vector<ScenePrim> prims;
    uint32_t ot_walk = 0, ot_rank = 0, frame_ot_walks = 0, draw_calls = 0;
    bool in_ot = false;
    uint32_t vblank_open = 0, stale = 0, ambiguous = 0;
    uint16_t draw_mode = 0;                                 /* last GP0(E1) */
    uint32_t tex_window = 0;                                /* last GP0(E2) */
    int16_t off_x = 0, off_y = 0;                           /* last GP0(E5) */
    int16_t clip[4] = {0, 0, 1023, 511};                    /* last GP0(E3/E4) */
    SceneFrameSink sink = nullptr;

    /* last closed frame */
    std::vector<ScenePrim> f_prims;
    std::vector<SceneVertex> f_vertices;
    std::vector<SceneTransform> f_transforms;
    SceneCaptureStats f_stats{};
    uint64_t frames = 0, projections = 0, transforms_made = 0;
};

State &S() {
    static State s;
    return s;
}

uint32_t mix(uint32_t h, uint32_t v) {     /* FNV-1a over a word */
    for (int i = 0; i < 4; i++) { h ^= (v >> (i * 8)) & 0xFFu; h *= 16777619u; }
    return h;
}

const SceneVertex *vertex_by_id(const State &s, uint32_t id) {
    if (id == 0 || id >= s.next_vertex || s.next_vertex - id > kVertexCap) return nullptr;
    return &s.vertices[id % kVertexCap];
}

const SceneTransform *transform_by_id(const State &s, uint32_t id) {
    if (id == 0 || id >= s.next_transform || s.next_transform - id > kTransformCap) return nullptr;
    return &s.transforms[id % kTransformCap];
}

uint32_t new_transform(State &s, const SceneGteProjection &p, const TransformKeyFields &k) {
    const uint32_t id = s.next_transform++;
    SceneTransform &t = s.transforms[id % kTransformCap];
    t = {};
    t.id = id;
    t.caller_ra = s.caller_ra;
    t.rot_src = s.pending_rot;
    t.trans_src = s.pending_trans;
    std::memcpy(t.rt, k.rt, sizeof t.rt);
    std::memcpy(t.tr, k.tr, sizeof t.tr);
    t.h = k.h; t.ofx = k.ofx; t.ofy = k.ofy;
    std::memcpy(t.l, k.l, sizeof t.l);
    std::memcpy(t.lc, k.lc, sizeof t.lc);
    std::memcpy(t.bk, k.bk, sizeof t.bk);
    std::memcpy(t.fc, k.fc, sizeof t.fc);
    t.dqa = k.dqa; t.dqb = k.dqb;
    /* Object key: the MATRIX the game passed when the adapter hooks it (one
     * per object in libgte games); otherwise the issuing code address and the
     * how-many-th transform it made this frame. */
    uint32_t key = 2166136261u;
    if (t.rot_src || t.trans_src) {
        key = mix(mix(mix(key, 1), t.rot_src), t.trans_src);
    } else {
        const uint32_t nth = s.ra_ordinal[s.caller_ra]++;
        key = mix(mix(mix(key, 2), s.caller_ra), nth);
    }
    t.object_key = key ? key : 1;
    (void)p;
    s.transforms_made++;
    return id;
}

int32_t sext11(uint32_t v) {
    int32_t x = (int32_t)(v & 0x7FFu);
    return (x & 0x400) ? x - 0x800 : x;
}

void close_frame(State &s) {
    std::unordered_set<uint32_t> vids, tids, objs;
    SceneCaptureStats st{};
    for (ScenePrim &p : s.prims) {
        uint32_t linked = 0;
        for (uint32_t i = 0; i < p.nverts; i++) {
            if (p.vertex[i] == SCENE_NO_VERTEX) continue;
            const SceneVertex *v = vertex_by_id(s, p.vertex[i]);
            if (!v) { p.vertex[i] = SCENE_NO_VERTEX; continue; }
            linked++;
            vids.insert(v->id);
            if (const SceneTransform *t = transform_by_id(s, v->transform)) {
                tids.insert(t->id);
                if (!p.object_key) p.object_key = t->object_key;
            }
        }
        if (p.object_key) objs.insert(p.object_key);
        st.prims++;
        if (p.kind == SCENE_PRIM_POLY) {
            st.polys++;
            if (linked == p.nverts) st.polys_linked++;
            else if (linked) st.polys_partial++;
            else st.polys_unlinked++;
        } else if (p.kind == SCENE_PRIM_LINE) {
            st.lines++;
        } else {
            st.rects++;
            if (linked) st.rects_linked++;
        }
    }
    s.f_vertices.clear();
    for (uint32_t id : vids) s.f_vertices.push_back(*vertex_by_id(s, id));
    std::sort(s.f_vertices.begin(), s.f_vertices.end(),
              [](const SceneVertex &a, const SceneVertex &b) { return a.id < b.id; });
    s.f_transforms.clear();
    for (uint32_t id : tids) s.f_transforms.push_back(*transform_by_id(s, id));
    std::sort(s.f_transforms.begin(), s.f_transforms.end(),
              [](const SceneTransform &a, const SceneTransform &b) { return a.id < b.id; });
    s.f_prims.swap(s.prims);
    s.prims.clear();

    s.frames++;
    st.frames = s.frames;
    st.frame_number = (uint32_t)s.frames;
    st.vblank_open = s.vblank_open;
    st.vblank_close = s.vblank;
    st.vertices = (uint32_t)s.f_vertices.size();
    st.transforms = (uint32_t)s.f_transforms.size();
    st.objects = (uint32_t)objs.size();
    st.ot_walks = s.frame_ot_walks;
    st.draw_calls = s.draw_calls;
    st.stale_links = s.stale;
    st.ambiguous_links = s.ambiguous;
    st.projections_total = s.projections;
    st.transforms_total = s.transforms_made;
    s.f_stats = st;

    s.frame_ot_walks = 0;
    s.draw_calls = 0;
    s.stale = 0;
    s.ambiguous = 0;
    s.ra_ordinal.clear();
    /* Drop SXY entries that fell out of the window so the map stays small. */
    if (s.by_sxy.size() > (kVertexCap >> 1)) {
        for (auto it = s.by_sxy.begin(); it != s.by_sxy.end();) {
            const SceneVertex *v = vertex_by_id(s, it->second);
            if (!v || s.vblank - v->vblank > s.window) it = s.by_sxy.erase(it);
            else ++it;
        }
    }
}

uint32_t link(State &s, uint32_t word) {
    auto it = s.by_sxy.find(word);
    if (it == s.by_sxy.end()) return SCENE_NO_VERTEX;
    const SceneVertex *v = vertex_by_id(s, it->second);
    if (!v || s.vblank - v->vblank > s.window) { s.stale++; return SCENE_NO_VERTEX; }
    if (v->ambiguous) s.ambiguous++;
    return v->id;
}

/* Vertices of different meshes can land on one pixel; the last one is not
 * always the polygon's. Of the candidates, take the corners that lie closest
 * together, were projected close together and share a transform. */
void disambiguate(State &s, ScenePrim &p) {
    static const uint32_t kMost = 8;
    const SceneVertex *c[SCENE_PRIM_MAX_VERTS][kMost];
    uint32_t n[SCENE_PRIM_MAX_VERTS] = {}, total = 1, corners[SCENE_PRIM_MAX_VERTS], used = 0;
    /* Around the edge: a quad is two triangles. */
    static const uint8_t kRound[4] = {0, 1, 3, 2};
    for (uint32_t i = 0; i < p.nverts; i++) {
        const uint32_t k = p.nverts == 4 ? kRound[i] : i;
        const SceneVertex *v = p.vertex[k] == SCENE_NO_VERTEX ? nullptr : vertex_by_id(s, p.vertex[k]);
        if (!v) continue;
        corners[used++] = k;
        const uint32_t sxy = v->packed_sxy;
        while (v && v->packed_sxy == sxy && s.vblank - v->vblank <= s.window && n[k] < kMost) {
            c[k][n[k]++] = v;
            const uint32_t id = s.before[v->id % kVertexCap];
            v = id && id < v->id ? vertex_by_id(s, id) : nullptr;
        }
        total *= n[k];
    }
    if (used < 2 || total < 2) return;
    double best = 0;
    uint32_t pick = 0;
    for (uint32_t t = 0; t < total; t++) {
        const SceneVertex *q[SCENE_PRIM_MAX_VERTS];
        uint32_t rest = t, lo = 0xFFFFFFFFu, hi = 0, others = 0;
        for (uint32_t i = 0; i < used; i++) {
            q[i] = c[corners[i]][rest % n[corners[i]]];
            rest /= n[corners[i]];
            lo = std::min(lo, q[i]->id);
            hi = std::max(hi, q[i]->id);
            others += q[i]->transform != q[0]->transform;
        }
        double round = 1;
        for (uint32_t i = 0; i < used; i++) {
            const SceneVertex *a = q[i], *b = q[(i + 1) % used];
            double d = 0;
            for (int j = 0; j < 3; j++) d += (double)(a->view[j] - b->view[j]) * (a->view[j] - b->view[j]);
            round += std::sqrt(d);
        }
        const double cost = round * std::sqrt(1 + (hi - lo) / 32.0) * (1 + 0.5 * others);
        if (!t || cost < best) {
            best = cost;
            pick = t;
        }
    }
    for (uint32_t i = 0; i < used; i++) {
        p.vertex[corners[i]] = c[corners[i]][pick % n[corners[i]]]->id;
        pick /= n[corners[i]];
    }
}

}  // namespace

extern "C" {

void scene_capture_set_enabled(int on) {
    if (on && !g_scene_capture_on) scene_capture_reset();
    g_scene_capture_on = on ? 1 : 0;
}

void scene_capture_reset(void) {
    State &s = S();
    const uint32_t window = s.window;
    const std::string game = s.adapter_game;
    const uint32_t vb = s.vblank;
    const SceneFrameSink sink = s.sink;
    s.~State();
    new (&s) State();
    s.window = window;
    s.adapter_game = game;
    s.vblank = vb;
    s.sink = sink;
}

void scene_capture_set_link_window(uint32_t vblanks) {
    S().window = vblanks < 1 ? 1 : (vblanks > 60 ? 60 : vblanks);
}

uint32_t scene_capture_link_window(void) { return S().window; }

const char *scene_capture_adapter_game(void) { return S().adapter_game.c_str(); }

void scene_capture_set_adapter_game(const char *game) { S().adapter_game = game ? game : ""; }

void scene_capture_gte_command(uint32_t caller_ra) { S().caller_ra = caller_ra; }

void scene_capture_note_rot_matrix(uint32_t matrix_addr) { S().pending_rot = matrix_addr; }
void scene_capture_note_trans_matrix(uint32_t matrix_addr) { S().pending_trans = matrix_addr; }
void scene_capture_note_draw_call(uint32_t, uint32_t) { S().draw_calls++; }

void scene_capture_gte_project(const SceneGteProjection *p) {
    if (!p) return;
    State &s = S();
    TransformKeyFields k{};
    std::memcpy(k.rt, p->rt, sizeof k.rt);
    std::memcpy(k.tr, p->tr, sizeof k.tr);
    k.h = p->h; k.ofx = p->ofx; k.ofy = p->ofy;
    std::memcpy(k.l, p->l, sizeof k.l);
    std::memcpy(k.lc, p->lc, sizeof k.lc);
    std::memcpy(k.bk, p->bk, sizeof k.bk);
    std::memcpy(k.fc, p->fc, sizeof k.fc);
    k.dqa = p->dqa; k.dqb = p->dqb;
    const SceneTransform *cur = s.have_transform ? transform_by_id(s, s.next_transform - 1) : nullptr;
    const bool same_src = cur && cur->rot_src == s.pending_rot && cur->trans_src == s.pending_trans &&
                          cur->caller_ra == s.caller_ra;
    uint32_t tid;
    if (cur && same_src && k == s.last) {
        tid = cur->id;
    } else {
        tid = new_transform(s, *p, k);
        s.last = k;
        s.have_transform = true;
    }

    const uint32_t id = s.next_vertex++;
    SceneVertex &v = s.vertices[id % kVertexCap];
    v = {};
    v.id = id;
    v.transform = tid;
    v.vblank = s.vblank;
    std::memcpy(v.v, p->v, sizeof v.v);
    std::memcpy(v.view, p->view, sizeof v.view);
    v.sx16 = p->sx16; v.sy16 = p->sy16;
    v.packed_sxy = p->packed_sxy;
    v.sz = p->sz;
    s.projections++;
    s.before[id % kVertexCap] = 0;

    auto it = s.by_sxy.find(p->packed_sxy);
    if (it != s.by_sxy.end()) {
        SceneVertex *old = const_cast<SceneVertex *>(vertex_by_id(s, it->second));
        if (old && s.vblank - old->vblank <= s.window &&
            (old->view[0] != v.view[0] || old->view[1] != v.view[1] || old->view[2] != v.view[2])) {
            old->ambiguous = 1;
            v.ambiguous = 1;
            s.before[id % kVertexCap] = old->id;
        } else if (old) {
            /* The same point again: older ones under it stay candidates. */
            s.before[id % kVertexCap] = s.before[old->id % kVertexCap];
        }
        it->second = id;
    } else {
        s.by_sxy.emplace(p->packed_sxy, id);
    }
}

void scene_capture_ot_begin(uint32_t) {
    State &s = S();
    s.in_ot = true;
    s.ot_walk = s.frame_ot_walks++;
    s.ot_rank = 0;
}

void scene_capture_ot_node(uint32_t, uint32_t word_count) {
    /* The source-model linked-list path reports nodes without a walk begin;
     * rank counts only inside a walk. */
    State &s = S();
    if (s.in_ot && word_count == 0) s.ot_rank++;
}

void scene_capture_ot_end(void) { S().in_ot = false; }

void scene_capture_gp0(const uint32_t *w, uint32_t count, uint32_t src_addr) {
    if (!w || count == 0) return;
    State &s = S();
    const uint8_t op = (uint8_t)(w[0] >> 24);
    switch (op) {
        case 0xE1: s.draw_mode = (uint16_t)(w[0] & 0x3FFFu); return;
        case 0xE2: s.tex_window = w[0] & 0xFFFFFu; return;
        case 0xE3: s.clip[0] = (int16_t)(w[0] & 0x3FF); s.clip[1] = (int16_t)((w[0] >> 10) & 0x1FF); return;
        case 0xE4: s.clip[2] = (int16_t)(w[0] & 0x3FF); s.clip[3] = (int16_t)((w[0] >> 10) & 0x1FF); return;
        case 0xE5: s.off_x = (int16_t)sext11(w[0]); s.off_y = (int16_t)sext11(w[0] >> 11); return;
        default: break;
    }
    if (op < 0x20 || op > 0x7F) return;
    if (s.prims.size() >= kMaxFramePrims) return;
    if (s.prims.empty()) s.vblank_open = s.vblank;

    ScenePrim p{};
    p.index = (uint32_t)s.prims.size();
    p.packet_addr = src_addr == 0xFFFFFFFFu ? 0 : src_addr;
    p.ot_index = s.in_ot ? s.ot_walk : 0xFFFFFFFFu;
    p.ot_rank = s.in_ot ? s.ot_rank : 0;
    p.opcode = op;
    p.semi_trans = (op >> 1) & 1;
    p.raw_texture = op & 1;
    p.texpage = s.draw_mode;
    p.tex_window = s.tex_window;
    p.off_x = s.off_x; p.off_y = s.off_y;
    p.clip_x0 = s.clip[0]; p.clip_y0 = s.clip[1];
    p.clip_x1 = s.clip[2]; p.clip_y1 = s.clip[3];
    for (uint32_t &c : p.rgb) c = w[0] & 0xFFFFFFu;
    for (uint32_t &vid : p.vertex) vid = SCENE_NO_VERTEX;

    uint32_t vw[SCENE_PRIM_MAX_VERTS] = {};
    uint32_t i = 1;
    auto word = [&](uint32_t n) { return n < count ? w[n] : 0u; };
    if (op < 0x40) {                                    /* polygon */
        p.kind = SCENE_PRIM_POLY;
        p.gouraud = (op >> 4) & 1;
        p.textured = (op >> 2) & 1;
        p.nverts = (op & 0x08) ? 4 : 3;
        for (uint32_t k = 0; k < p.nverts; k++) {
            if (p.gouraud && k > 0) p.rgb[k] = word(i++) & 0xFFFFFFu;
            vw[k] = word(i++);
            if (p.textured) {
                const uint32_t uv = word(i++);
                p.u[k] = (uint8_t)uv; p.v[k] = (uint8_t)(uv >> 8);
                if (k == 0) p.clut = (uint16_t)(uv >> 16);
                if (k == 1) p.texpage = (uint16_t)(uv >> 16);
            }
        }
    } else if (op < 0x60) {                             /* line, first segment */
        p.kind = SCENE_PRIM_LINE;
        p.gouraud = (op >> 4) & 1;
        p.nverts = 2;
        vw[0] = word(1);
        vw[1] = word(p.gouraud ? 3 : 2);
        if (p.gouraud) p.rgb[1] = word(2) & 0xFFFFFFu;
    } else {                                            /* rectangle */
        p.kind = SCENE_PRIM_RECT;
        p.textured = (op >> 2) & 1;
        p.nverts = 1;
        vw[0] = word(1);
        if (p.textured) {
            const uint32_t uv = word(2);
            p.clut = (uint16_t)(uv >> 16);
            p.u[0] = (uint8_t)uv; p.v[0] = (uint8_t)(uv >> 8);
        }
        switch (op & 0x18) {
            case 0x08: p.w = p.h = 1; break;
            case 0x10: p.w = p.h = 8; break;
            case 0x18: p.w = p.h = 16; break;
            default: {
                const uint32_t wh = word(p.textured ? 3 : 2);
                p.w = (uint16_t)(wh & 0x3FF); p.h = (uint16_t)((wh >> 16) & 0x1FF);
            }
        }
    }
    for (uint32_t k = 0; k < p.nverts; k++) {
        p.x[k] = (int16_t)sext11(vw[k]);
        p.y[k] = (int16_t)sext11(vw[k] >> 16);
        p.vertex[k] = link(s, vw[k]);
    }
    if (p.kind == SCENE_PRIM_POLY) disambiguate(s, p);
    s.prims.push_back(p);
}

void scene_capture_vblank(void) {
    State &s = S();
    if (!s.prims.empty()) {
        close_frame(s);
        if (s.sink) s.sink();
    }
    s.vblank++;
}

/* PSX_SCENE_CAPTURE_FRAMES="<on>,<off>" turns capture on at guest frame <on>
 * and off at <off>, from boot, so a file replay captures the same frame every
 * run without a TCP command racing the route. The last closed frame stays
 * readable after <off>. Capture is host memory only; the guest never sees it. */
void scene_capture_frame_boundary(uint64_t frame) {
    static int parsed = 0;
    static uint64_t on_at = 0, off_at = 0;
    if (!parsed) {
        parsed = 1;
        const char *env = std::getenv("PSX_SCENE_CAPTURE_FRAMES");
        unsigned long long a = 0, b = 0;
        if (env && std::sscanf(env, "%llu,%llu", &a, &b) == 2 && a > 0 && b > a) {
            on_at = a;
            off_at = b;
        }
    }
    if (!on_at) return;
    if (frame == on_at) scene_capture_set_enabled(1);
    else if (frame == off_at) scene_capture_set_enabled(0);
}

void scene_capture_stats(SceneCaptureStats *out) {
    if (out) *out = S().f_stats;
}

void scene_capture_set_frame_sink(SceneFrameSink sink) { S().sink = sink; }

uint32_t scene_capture_frame_prims(const ScenePrim **out) {
    if (out) *out = S().f_prims.data();
    return (uint32_t)S().f_prims.size();
}

uint32_t scene_capture_frame_vertices(const SceneVertex **out) {
    if (out) *out = S().f_vertices.data();
    return (uint32_t)S().f_vertices.size();
}

uint32_t scene_capture_frame_transforms(const SceneTransform **out) {
    if (out) *out = S().f_transforms.data();
    return (uint32_t)S().f_transforms.size();
}

}  // extern "C"
