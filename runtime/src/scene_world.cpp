/* World reconstruction from scene capture. Contract: include/scene_world.h. */

#include "scene_world.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace {

template <class T> const T *find(const T *p, uint32_t n, uint32_t id) {
    const T *e = p + n;
    const T *it = std::lower_bound(p, e, id, [](const T &a, uint32_t b) { return a.id < b; });
    return it != e && it->id == id ? it : nullptr;
}

/* The GPU leaves out a triangle wider than 1023 or higher than 511 pixels. A
 * quad is two; one that keeps only a half becomes a triangle. */
bool drawable(ScenePrim &p) {
    auto fits = [&](int a) {
        const int x0 = std::min({p.x[a], p.x[a + 1], p.x[a + 2]}), x1 = std::max({p.x[a], p.x[a + 1], p.x[a + 2]});
        const int y0 = std::min({p.y[a], p.y[a + 1], p.y[a + 2]}), y1 = std::max({p.y[a], p.y[a + 1], p.y[a + 2]});
        return x1 - x0 <= 1023 && y1 - y0 <= 511;
    };
    const bool first = fits(0), second = p.nverts == 4 && fits(1);
    if (p.nverts == 4 && first != second) {
        if (second)
            for (int k = 0; k < 3; k++) {
                p.x[k] = p.x[k + 1];
                p.y[k] = p.y[k + 1];
                p.u[k] = p.u[k + 1];
                p.v[k] = p.v[k + 1];
                p.rgb[k] = p.rgb[k + 1];
                p.vertex[k] = p.vertex[k + 1];
            }
        p.nverts = 3;
    }
    return first || second;
}

uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ull; }

SceneMatrixKey matrix_key(const SceneTransform &t) {
    SceneMatrixKey k;
    for (int i = 0; i < 9; i++) k.v[i] = t.rt[i];
    for (int i = 0; i < 3; i++) k.v[9 + i] = t.tr[i];
    k.v[12] = t.h;
    k.v[13] = t.ofx;
    k.v[14] = t.ofy;
    return k;
}

float eye_of(const SceneCamera &c, int j) {
    return -(c.r[j] * c.t[0] + c.r[3 + j] * c.t[1] + c.r[6 + j] * c.t[2]);
}

struct Corner { float view[3]; float world[3]; bool known, is_static, halved; };

uint64_t pack(const int16_t *v) { return (uint64_t)(uint16_t)v[0] << 32 | (uint64_t)(uint16_t)v[1] << 16 | (uint16_t)v[2]; }

}  // namespace

/* One transform of the frame, with the mesh it projected. */
struct SceneWorld::Group {
    const SceneTransform *t = nullptr;
    uint32_t n = 0;
    std::vector<uint64_t> mesh;      /* packed local corners */
    float r[9], k, sx, sy;           /* rows without their lengths */
    float move[3];                   /* translation without the picture scale */
    float eye[3];                    /* the eye seen from this mesh's origin */
    std::vector<std::pair<uint32_t, uint32_t>> like;   /* known objects with the same corners, and how many */
    float at[3] = {};                /* its origin in the world, when static */
    bool is_static = false;
};

/* A level may be one mesh or many, each with an origin of its own: rooms,
 * doors, props. The camera's rotation is shared by all that rest, so the
 * transforms with the same rotation as the level tell where the eye is from
 * each origin; a mesh that rested at a known place then places the eye, and
 * the eye places the others. */
SceneCamera SceneWorld::locate(const SceneFrame &f, std::map<SceneMatrixKey, Group> &groups,
                               std::unordered_map<uint32_t, const Group *> &group_of, SceneMatrixKey &main) {
    static const uint32_t kRest = 4;   /* frames at one place before a mesh counts as resting */
    static const uint32_t kNone = UINT32_MAX;
    if (objects_.size() >= 4096 || lost_ >= 8) forget();
    SceneCamera c{};
    c.k = 1;
    c.sx = c.sy = 1;
    c.r[0] = c.r[4] = c.r[8] = 1;
    c.h = 320;
    uint32_t total = 0;
    std::unordered_map<uint32_t, Group *> by_id;
    for (uint32_t i = 0; i < f.nvertices; i++) {
        Group *&g = by_id[f.vertices[i].transform];
        if (!g) {
            const SceneTransform *t = find(f.transforms, f.ntransforms, f.vertices[i].transform);
            if (!t) continue;
            g = &groups[matrix_key(*t)];
            g->t = t;
            group_of[t->id] = g;
        }
        g->n++;
        total++;
        if (g->mesh.size() < 512) g->mesh.push_back(pack(f.vertices[i].v));
    }
    std::vector<Group *> order;
    for (auto &e : groups) {
        Group &g = e.second;
        float len[3];
        for (int r = 0; r < 3; r++) {
            const float a = g.t->rt[r * 3] / 4096.0f, b = g.t->rt[r * 3 + 1] / 4096.0f, d = g.t->rt[r * 3 + 2] / 4096.0f;
            len[r] = std::sqrt(a * a + b * b + d * d);
        }
        if (len[0] <= 0.01f || len[1] <= 0.01f || len[2] <= 0.01f) continue;
        g.k = len[2];
        g.sx = len[0] / len[2];
        g.sy = len[1] / len[2];
        for (int r = 0; r < 3; r++) {
            for (int j = 0; j < 3; j++) g.r[r * 3 + j] = g.t->rt[r * 3 + j] / 4096.0f / len[r];
            g.move[r] = g.t->tr[r] / (len[r] / len[2]);
        }
        for (int j = 0; j < 3; j++) g.eye[j] = -(g.r[j] * g.move[0] + g.r[3 + j] * g.move[1] + g.r[6 + j] * g.move[2]);
        order.push_back(&g);
    }
    std::stable_sort(order.begin(), order.end(), [](const Group *a, const Group *b) { return a->n > b->n; });

    /* Transforms that turn together. */
    struct Cluster { std::vector<Group *> g; uint32_t n = 0; };
    std::vector<Cluster> clusters;
    auto together = [](const Group &a, const Group &b) {
        if (a.t->h != b.t->h || a.t->ofx != b.t->ofx || a.t->ofy != b.t->ofy) return false;
        if (std::fabs(a.sx - b.sx) > 0.004f || std::fabs(a.sy - b.sy) > 0.004f) return false;
        for (int i = 0; i < 9; i++)
            if (std::fabs(a.r[i] - b.r[i]) > 0.0015f) return false;
        return true;
    };
    for (Group *g : order) {
        Cluster *in = nullptr;
        for (Cluster &q : clusters)
            if (together(*q.g[0], *g)) {
                in = &q;
                break;
            }
        if (!in) {
            clusters.emplace_back();
            in = &clusters.back();
        }
        in->g.push_back(g);
        in->n += g->n;
    }
    std::stable_sort(clusters.begin(), clusters.end(), [](const Cluster &a, const Cluster &b) { return a.n > b.n; });

    /* Is this mesh where that object rests, with the eye there? */
    auto is_at = [](const Object &o, const Group &g, const float *eye) {
        if (std::fabs(o.k / g.k - 1) > 0.02f) return false;
        const float slack = 6 + (std::fabs(g.move[0]) + std::fabs(g.move[1]) + std::fabs(g.move[2])) / 2048;
        for (int j = 0; j < 3; j++)
            if (std::fabs(eye[j] - g.eye[j] - o.at[j]) > slack) return false;
        return true;
    };
    for (Group *g : order) {
        std::unordered_map<uint32_t, uint32_t> count;
        const size_t step = g->mesh.size() > 64 ? g->mesh.size() / 64 : 1;
        for (size_t i = 0; i < g->mesh.size(); i += step) {
            const auto r = corner_of_.find(g->mesh[i]);
            if (r == corner_of_.end()) continue;
            for (const uint32_t id : r->second) count[id]++;
        }
        for (auto &e : count)
            if (e.second >= 3) g->like.push_back(e);
        std::sort(g->like.begin(), g->like.end());
    }

    /* The eye that the most resting corners agree on. */
    const Cluster *level = nullptr;
    const Group *anchor = nullptr;
    float eye[3] = {}, anchor_at[3] = {};
    for (size_t q = 0; q < clusters.size() && q < 4 && !level; q++) {
        uint32_t most = 0;
        float nearest = 0;
        for (size_t i = 0; i < clusters[q].g.size() && i < 8; i++) {
            const Group &g = *clusters[q].g[i];
            for (auto &l : g.like) {
                const Object &o = objects_[l.first];
                if (o.seen < kRest || std::fabs(o.k / g.k - 1) > 0.02f) continue;
                float e[3], far = 0;
                for (int j = 0; j < 3; j++) {
                    e[j] = o.at[j] + g.eye[j];
                    far = std::max(far, std::fabs(e[j] - eye_of(camera, j)));
                }
                uint32_t score = 0;
                for (const Group *m : clusters[q].g)
                    for (auto &k : m->like)
                        if (objects_[k.first].seen >= kRest && is_at(objects_[k.first], *m, e)) {
                            score += m->n;
                            break;
                        }
                if (score > most || (score == most && far < nearest)) {
                    most = score;
                    nearest = far;
                    anchor = &g;
                    std::memcpy(eye, e, sizeof eye);
                    std::memcpy(anchor_at, o.at, sizeof anchor_at);
                }
            }
        }
        if (most >= 12) level = &clusters[q];
        else anchor = nullptr;
    }
    bool fresh = false;
    if (!level && !clusters.empty()) {
        Group &g = *clusters[0].g[0];
        if (g.n >= 12 && clusters[0].n * 3 >= total && (objects_.empty() || clusters[0].n >= 30)) {
            /* Nothing known is in sight: another level. */
            forget();
            fresh = true;
            level = &clusters[0];
            anchor = &g;
            k_ = g.k;
            std::memcpy(eye, g.eye, sizeof eye);
            std::memset(anchor_at, 0, sizeof anchor_at);
        }
    }
    if (!order.empty()) {
        const Group &g = anchor ? *anchor : *order[0];
        main = matrix_key(*g.t);
        c.h = g.t->h;
        c.ofx = g.t->ofx / 65536.0f;
        c.ofy = g.t->ofy / 65536.0f;
    }
    if (level) {
        c.valid = true;
        c.k = k_;
        c.sx = anchor->sx;
        c.sy = anchor->sy;
        std::memcpy(c.r, anchor->r, sizeof c.r);
        for (int r = 0; r < 3; r++)
            c.t[r] = anchor->move[r] - (c.r[r * 3] * anchor_at[0] + c.r[r * 3 + 1] * anchor_at[1] + c.r[r * 3 + 2] * anchor_at[2]);

        /* Place the others; what stays at one place is part of the level. */
        for (Group *g : level->g) {
            uint32_t found = kNone, spare = kNone;
            if (fresh) g->like.clear();
            for (auto &l : g->like) {
                const Object &o = objects_[l.first];
                if (is_at(o, *g, eye)) {
                    if (found == kNone || o.seen > objects_[found].seen) found = l.first;
                } else if (o.seen < kRest && o.last != frame_) {
                    spare = l.first;
                }
            }
            if (found == kNone) {
                if (g->n < 3) continue;
                found = spare;
                if (found == kNone) {
                    found = (uint32_t)objects_.size();
                    objects_.emplace_back();
                }
                Object &o = objects_[found];
                o.seen = fresh && g == anchor ? kRest : 0;
                o.k = g->k;
                for (int j = 0; j < 3; j++) o.at[j] = g == anchor ? anchor_at[j] : eye[j] - g->eye[j];
            }
            Object &o = objects_[found];
            if (o.last != frame_ && o.seen < kRest) o.seen++;
            o.last = frame_;
            g->is_static = o.seen >= kRest;
            g->k = o.k;
            std::memcpy(g->at, o.at, sizeof g->at);
            for (const uint64_t v : g->mesh) {
                if (o.corners >= 65536) break;
                std::vector<uint32_t> &l = corner_of_[v];
                if (l.size() < 64 && std::find(l.begin(), l.end(), found) == l.end()) {
                    l.push_back(found);
                    o.corners++;
                }
            }
        }
    }
    /* One mesh far larger than all that rests, yet it never does: what rests
     * here is something that moves with the camera. */
    uint32_t resting = 0;
    if (level)
        for (const Group *g : level->g)
            if (g->is_static) resting += g->n;
    const Group *big = order.empty() ? nullptr : order[0];
    if (big && !big->is_static && big->n >= 100 && big->n > resting * 4) lost_++;
    else lost_ = 0;
    /* A cut is a turn or a jump no moving camera makes in one frame. */
    previous = frame_ > 1 ? camera : c;
    float turn = 0, jump = 0;
    for (int i = 0; i < 9; i++) turn += previous.r[i] * c.r[i];
    for (int i = 0; i < 3; i++) jump = std::max(jump, std::fabs(eye_of(previous, i) - eye_of(c, i)));
    if (fresh || !previous.valid || !c.valid || previous.h != c.h || turn < 2.75f || jump > c.h * 2 * c.k) previous = c;
    return c;
}

void SceneWorld::update(const SceneFrame &f) {
    frame_++;
    polys.clear();
    flat.clear();
    flat_copy.clear();
    pieces.clear();
    restored = 0;

    std::map<SceneMatrixKey, Group> groups;
    std::unordered_map<uint32_t, const Group *> group_of;
    SceneMatrixKey main{};
    const SceneCamera c = locate(f, groups, group_of, main);
    camera = c;

    /* The picture's corner: the draw area most polygons use. */
    std::map<std::pair<int, int>, uint32_t> areas;
    for (uint32_t i = 0; i < f.nprims; i++) areas[{f.prims[i].clip_x0, f.prims[i].clip_y0}]++;
    uint32_t most = 0;
    for (auto &a : areas)
        if (a.second > most) {
            most = a.second;
            origin_x = a.first.first;
            origin_y = a.first.second;
        }

    auto to_world = [&](const float *view, float *w) {
        const float d[3] = {view[0] / c.sx - c.t[0], view[1] / c.sy - c.t[1], view[2] - c.t[2]};
        for (int j = 0; j < 3; j++) w[j] = c.r[j] * d[0] + c.r[3 + j] * d[1] + c.r[6 + j] * d[2];
    };
    auto unproject = [&](float sx, float sy, float z, float *view) {
        view[0] = (sx - c.ofx) * z / c.h;
        view[1] = (sy - c.ofy) * z / c.h;
        view[2] = z;
    };

    /* Corners with a projection record. */
    std::vector<uint32_t> idx;
    std::vector<Corner> corners;
    for (uint32_t i = 0; i < f.nprims; i++) {
        const ScenePrim &p = f.prims[i];
        idx.push_back((uint32_t)corners.size());
        if (p.kind != SCENE_PRIM_POLY) continue;
        for (uint32_t k = 0; k < p.nverts; k++) {
            Corner q{};
            const SceneVertex *v = find(f.vertices, f.nvertices, p.vertex[k]);
            const SceneTransform *t = v ? find(f.transforms, f.ntransforms, v->transform) : nullptr;
            if (t && v->view[2] > 0) {
                q.known = true;
                if (t->ofx == main.v[13] && t->ofy == main.v[14] && t->h == main.v[12]) {
                    for (int j = 0; j < 3; j++) q.view[j] = (float)v->view[j];
                } else {
                    unproject(v->sx16 / 65536.0f, v->sy16 / 65536.0f, (float)v->view[2], q.view);
                }
                const Group &g = *group_of[t->id];
                q.is_static = c.valid && g.is_static;
                if (q.is_static)
                    for (int j = 0; j < 3; j++) q.world[j] = g.at[j] + v->v[j] * g.k;
                else
                    to_world(q.view, q.world);
            }
            corners.push_back(q);
        }
    }

    /* Games subdivide near polygons and average the new corners in screen
     * space, so those have no projection. On a flat surface 1/z is linear in
     * the picture: fit it per connected patch of one material. */
    std::vector<uint32_t> parent(f.nprims);
    for (uint32_t i = 0; i < f.nprims; i++) parent[i] = i;
    auto root = [&](uint32_t a) {
        while (parent[a] != a) a = parent[a] = parent[parent[a]];
        return a;
    };
    std::map<std::pair<uint32_t, uint64_t>, uint32_t> at;
    std::vector<uint8_t> partial(f.nprims);
    for (uint32_t i = 0; i < f.nprims; i++) {
        const ScenePrim &p = f.prims[i];
        if (p.kind != SCENE_PRIM_POLY) continue;
        for (uint32_t k = 0; k < p.nverts; k++) partial[i] |= !corners[idx[i] + k].known;
        if (!partial[i] || p.semi_trans) continue;
        for (uint32_t k = 0; k < p.nverts; k++) {
            const uint32_t xy = (uint16_t)p.x[k] | (uint32_t)(uint16_t)p.y[k] << 16;
            auto r = at.emplace(std::make_pair(xy, (uint64_t)p.texpage << 16 | p.clut), i);
            if (!r.second) parent[root(i)] = root(r.first->second);
        }
    }
    struct Fit { double m[6] = {}, b[3] = {}; uint32_t n = 0; double a[3] = {}; bool ok = false, is_static = true; double off = 0; };
    std::unordered_map<uint32_t, Fit> fits;
    for (uint32_t i = 0; i < f.nprims; i++) {
        const ScenePrim &p = f.prims[i];
        if (p.kind != SCENE_PRIM_POLY || !partial[i] || p.semi_trans) continue;
        Fit &ft = fits[root(i)];
        for (uint32_t k = 0; k < p.nverts; k++) {
            const Corner &q = corners[idx[i] + k];
            if (!q.known) continue;
            const double x = p.x[k], y = p.y[k], w = 1.0 / q.view[2];
            ft.m[0] += x * x; ft.m[1] += x * y; ft.m[2] += x;
            ft.m[3] += y * y; ft.m[4] += y; ft.m[5] += 1;
            ft.b[0] += x * w; ft.b[1] += y * w; ft.b[2] += w;
            ft.n++;
            ft.is_static &= q.is_static;
        }
    }
    for (auto &e : fits) {
        Fit &ft = e.second;
        if (ft.n < 3) continue;
        const double *m = ft.m;
        const double c0 = m[3] * m[5] - m[4] * m[4], c1 = m[2] * m[4] - m[1] * m[5], c2 = m[1] * m[4] - m[2] * m[3];
        const double det = m[0] * c0 + m[1] * c1 + m[2] * c2;
        if (std::fabs(det) < 1e-3 * ft.n) continue;
        const double c3 = m[0] * m[5] - m[2] * m[2], c4 = m[1] * m[2] - m[0] * m[4], c5 = m[0] * m[3] - m[1] * m[1];
        ft.a[0] = (c0 * ft.b[0] + c1 * ft.b[1] + c2 * ft.b[2]) / det;
        ft.a[1] = (c1 * ft.b[0] + c3 * ft.b[1] + c4 * ft.b[2]) / det;
        ft.a[2] = (c2 * ft.b[0] + c4 * ft.b[1] + c5 * ft.b[2]) / det;
        ft.ok = true;
    }
    /* How flat each patch really is: the worst relative miss of its fit. */
    for (uint32_t i = 0; i < f.nprims; i++) {
        const ScenePrim &p = f.prims[i];
        if (p.kind != SCENE_PRIM_POLY || !partial[i] || p.semi_trans) continue;
        Fit &ft = fits[root(i)];
        for (uint32_t k = 0; ft.ok && k < p.nverts; k++) {
            const Corner &q = corners[idx[i] + k];
            if (q.known) ft.off = std::max(ft.off, std::fabs((ft.a[0] * p.x[k] + ft.a[1] * p.y[k] + ft.a[2]) * q.view[2] - 1));
        }
    }

    /* A corner halved from two known ones is the middle of their edge, where
     * 1/z is their mean whatever the surface does elsewhere. Texture corners
     * halve with it and tell the right pair. Each round solves one level of
     * halving. */
    struct Spot { int x, y, u, v; double w; bool is_static; };
    std::unordered_map<uint32_t, std::unordered_map<uint32_t, std::vector<Spot>>> patches;
    auto xy_of = [](int x, int y) { return (uint32_t)(uint16_t)x | (uint32_t)(uint16_t)y << 16; };
    auto add_spot = [&](uint32_t patch, const Spot &n) {
        std::vector<Spot> &l = patches[patch][xy_of(n.x, n.y)];
        for (const Spot &e : l)
            if (e.u == n.u && e.v == n.v) return;
        l.push_back(n);
    };
    struct Open { uint32_t prim, k; };
    std::vector<Open> open, still;
    for (uint32_t i = 0; i < f.nprims; i++) {
        const ScenePrim &p = f.prims[i];
        if (p.kind != SCENE_PRIM_POLY || !partial[i] || p.semi_trans) continue;
        for (uint32_t k = 0; k < p.nverts; k++) {
            const Corner &q = corners[idx[i] + k];
            if (q.known) add_spot(root(i), {p.x[k], p.y[k], p.u[k], p.v[k], 1.0 / q.view[2], q.is_static});
            else open.push_back({i, k});
        }
    }
    corners_open = (uint32_t)open.size();
    for (int round = 0; round < 6 && !open.empty(); round++) {
        std::vector<std::pair<Open, Spot>> solved;
        still.clear();
        for (const Open &e : open) {
            const ScenePrim &p = f.prims[e.prim];
            auto patch = patches.find(root(e.prim));
            const int x = p.x[e.k], y = p.y[e.k], u = p.u[e.k], v = p.v[e.k];
            int best_d = 1 << 30;
            double w = 0;
            bool still_part = false;
            if (patch != patches.end())
                for (const auto &cell : patch->second)
                    for (const Spot &a : cell.second) {
                        const int dx = a.x - x, dy = a.y - y, d = dx * dx + dy * dy;
                        if (d >= best_d || (!dx && !dy)) continue;
                        for (int t = 0; t < 4; t++) {
                            const auto o = patch->second.find(xy_of(x - dx + (t & 1), y - dy + (t >> 1)));
                            if (o == patch->second.end()) continue;
                            for (const Spot &b : o->second) {
                                if (p.textured && (std::abs(a.u + b.u - 2 * u) > 2 || std::abs(a.v + b.v - 2 * v) > 2)) continue;
                                best_d = d;
                                w = (a.w + b.w) * 0.5;
                                still_part = a.is_static && b.is_static;
                            }
                        }
                    }
            if (best_d < 1 << 30) solved.push_back({e, {x, y, u, v, w, still_part}});
            else still.push_back(e);
        }
        if (solved.empty()) break;
        for (const auto &e : solved) {
            const ScenePrim &p = f.prims[e.first.prim];
            Corner &q = corners[idx[e.first.prim] + e.first.k];
            unproject((float)p.x[e.first.k], (float)p.y[e.first.k], (float)(1.0 / e.second.w), q.view);
            to_world(q.view, q.world);
            q.halved = true;
            q.is_static = e.second.is_static;
            add_spot(root(e.first.prim), e.second);
        }
        open.swap(still);
    }
    corners_halved = corners_open - (uint32_t)open.size();
    corners_plane = corners_guessed = corners_guessed_near = 0;

    std::unordered_map<uint64_t, std::vector<std::array<float, 12>>> now;
    size_t under = 0;
    for (uint32_t i = 0; i < f.nprims; i++) {
        const ScenePrim &p = f.prims[i];
        if (p.kind != SCENE_PRIM_POLY) { flat.push_back(p); continue; }
        Corner q[4];
        uint32_t known = 0;
        double mean = 0;
        for (uint32_t k = 0; k < p.nverts; k++) {
            q[k] = corners[idx[i] + k];
            if (q[k].known || q[k].halved) {
                known++;
                mean += 1.0 / q[k].view[2];
            }
        }
        const auto ft = partial[i] && !p.semi_trans ? fits.find(root(i)) : fits.end();
        const bool plane = ft != fits.end() && ft->second.ok && ft->second.off < 0.05;
        if (!plane && (!known || (p.nverts == 3 && known < 2))) {
            ScenePrim o = p;
            if (drawable(o)) flat.push_back(o);
            continue;
        }
        ScenePoly o{};
        o.prim = p;
        /* A glow the GPU would leave out would fill the picture. */
        if ((p.semi_trans || known < p.nverts) && !drawable(o.prim)) continue;
        o.prim = p;
        if (known) mean /= known;
        bool placed = true;
        for (uint32_t k = 0; k < p.nverts; k++) {
            if (q[k].halved) {
                o.source |= SCENE_SRC_ESTIMATED | (q[k].is_static ? SCENE_SRC_STATIC : SCENE_SRC_MOVING);
            } else if (!q[k].known) {
                double w = mean;
                bool fitted = false;
                if (ft != fits.end() && ft->second.ok) {
                    const double v = ft->second.a[0] * p.x[k] + ft->second.a[1] * p.y[k] + ft->second.a[2];
                    if (plane ? v > 1e-6 : v > mean * 0.4 && v < mean * 2.5) {
                        w = plane ? std::min(v, 4.0 / c.h) : v;
                        fitted = true;
                    }
                }
                /* No depth to put it at: the polygon stays flat. */
                if (!(w > 0) || !std::isfinite(w)) {
                    placed = false;
                    break;
                }
                if (fitted && plane) corners_plane++;
                else {
                    corners_guessed++;
                    if (w * c.h > 0.25) corners_guessed_near++;
                }
                unproject(p.x[k], p.y[k], (float)(1.0 / w), q[k].view);
                to_world(q[k].view, q[k].world);
                o.source |= SCENE_SRC_ESTIMATED | (plane && ft->second.is_static ? SCENE_SRC_STATIC : SCENE_SRC_MOVING);
            } else {
                o.source |= q[k].is_static ? SCENE_SRC_STATIC : SCENE_SRC_MOVING;
            }
            for (int j = 0; j < 3; j++) {
                o.pos[k][j] = q[k].world[j];
                placed = placed && std::isfinite(q[k].world[j]);
            }
        }
        if (!placed) {
            ScenePrim flat_one = p;
            if (drawable(flat_one)) flat.push_back(flat_one);
            continue;
        }
        o.last_seen = frame_;
        /* The same polygon a frame ago: same texture corners and the same
         * model corners, in the order the game draws such polygons. */
        std::memcpy(o.from, o.pos, sizeof o.pos);
        if (o.source & SCENE_SRC_MOVING) {
            uint64_t id = mix(mix(1469598103934665603ull, (uint64_t)p.texpage << 16 | p.clut), (uint64_t)p.nverts << 1 | p.semi_trans);
            for (uint32_t k = 0; k < p.nverts; k++) {
                id = mix(id, (uint64_t)p.u[k] << 8 | p.v[k]);
                const SceneVertex *v = find(f.vertices, f.nvertices, p.vertex[k]);
                if (v && !(o.source & SCENE_SRC_ESTIMATED))
                    id = mix(mix(mix(id, (uint16_t)v->v[0]), (uint16_t)v->v[1]), (uint16_t)v->v[2]);
            }
            std::vector<std::array<float, 12>> &list = now[id];
            const size_t nth = list.size();
            std::array<float, 12> place;
            std::memcpy(place.data(), o.pos, sizeof o.pos);
            list.push_back(place);
            const auto was = last_.find(id);
            if (was != last_.end() && nth < was->second.size()) {
                const std::array<float, 12> &w = was->second[nth];
                float off = 0;
                for (uint32_t k = 0; k < p.nverts * 3; k++) off = std::max(off, std::fabs(w[k] - place[k]));
                /* Further than this in one frame is a different object. */
                if (off < 300 * c.k) std::memcpy(o.from, w.data(), sizeof o.from);
            }
        }
        if (o.source == SCENE_SRC_STATIC) {
            /* Corner order varies with the game's own clipping; the position
             * set and the palette page identify the polygon. */
            uint64_t h[4] = {};
            for (uint32_t k = 0; k < p.nverts; k++) {
                h[k] = 1469598103934665603ull;
                for (int j = 0; j < 3; j++) h[k] = mix(h[k], (uint64_t)(int64_t)std::lround(q[k].world[j]));
            }
            std::sort(h, h + p.nverts);
            o.key = mix(mix(1469598103934665603ull, p.texpage), p.semi_trans);
            for (uint32_t k = 0; k < p.nverts; k++) o.key = mix(o.key, h[k]);
            ScenePoly &m = memory_[o.key];
            void *texture = m.texture;
            uint32_t seen = m.seen + (m.last_seen != frame_);
            std::memcpy(o.drawn, p.rgb, sizeof o.drawn);
            float z = 0;
            for (uint32_t k = 0; k < p.nverts; k++) z += q[k].view[2] / (float)p.nverts;
            float step = 0;
            for (int j = 0; j < 3; j++) {
                o.eye[j] = seen == 1 ? eye_of(c, j) : m.eye[j];
                step = std::max(step, std::fabs(eye_of(c, j) - o.eye[j]));
            }
            o.moved = m.moved || step > z * c.k * 0.02f;
            if (!o.moved) seen = std::min(seen, 3u);
            /* Compared with a little further away, step by step on the way there. */
            const bool again = seen == 1 || z * 1.6f < m.first_z;
            for (uint32_t k = 0; k < p.nverts; k++) {
                uint32_t from = k;
                for (uint32_t i = 0; i < p.nverts; i++)
                    if (std::fabs(m.pos[i][0] - o.pos[k][0]) + std::fabs(m.pos[i][1] - o.pos[k][1]) + std::fabs(m.pos[i][2] - o.pos[k][2]) < 2) from = i;
                const bool closer = seen == 1 || z < m.close_z * 1.05f;
                o.close[k] = closer ? p.rgb[k] : m.close[from];
                o.first[k] = again ? p.rgb[k] : m.first[from];
            }
            o.close_z = seen == 1 ? z : std::min(z, m.close_z);
            o.first_z = again ? z : m.first_z;
            m = o;
            m.texture = texture;
            m.seen = seen;
        }
        if (polys.empty()) under = flat.size();
        polys.push_back(o);
    }
    /* What the game paints over its old picture first lies behind the scene,
     * and what it copies from its own pictures (blur, tint) is not a surface. */
    if (areas_[0][0] != origin_x || areas_[0][1] != origin_y) {
        std::memcpy(areas_[1], areas_[0], sizeof areas_[0]);
        areas_[0][0] = origin_x;
        areas_[0][1] = origin_y;
    }
    auto copied = [&](const ScenePrim &p) {
        if (!p.textured || ((p.texpage >> 7) & 3) < 2) return false;
        const int x = (p.texpage & 15) * 64 + p.u[0], y = ((p.texpage >> 4) & 1) * 256 + p.v[0];
        for (const auto &a : areas_)
            if (x >= a[0] && x < a[0] + (int)f.display_w && y >= a[1] && y < a[1] + (int)f.display_h) return true;
        return false;
    };
    if (!polys.empty()) {
        size_t at = 0;
        flat.erase(std::remove_if(flat.begin(), flat.end(), [&](const ScenePrim &p) { return at++ < under && !p.textured; }),
                   flat.end());
        for (const ScenePrim &p : flat) flat_copy.push_back(copied(p) ? 1 : 0);
    } else {
        flat_copy.assign(flat.size(), 0);
    }
    last_.swap(now);
    whole();
    prune(f);
    undim();
}

/* Depths below 1, and ones that are not numbers, count as 1: a NaN would
 * become an index far outside the table. */
static float depth_at_least_1(float z) { return z >= 1.0f && z <= 3.0e38f ? z : (z > 1.0f ? 3.0e38f : 1.0f); }

static int step_of(float z) { return std::min(std::max((int)(std::log2(depth_at_least_1(z)) * 4) - 24, 0), 39); }

float SceneWorld::left(float z) const {
    const float at = std::min(std::max(std::log2(depth_at_least_1(z)) * 4 - 24.5f, 0.0f), 38.999f);
    const int i = (int)at;
    return dim_[i].left + (dim_[i + 1].left - dim_[i].left) * (at - (float)i);
}

/* Games darken what is far to hide where the level ends. How much is learnt
 * from polygons seen from two distances, and taken back. What is left black has
 * the colour its material is painted with close up. */
void SceneWorld::undim() {
    for (ScenePoly &q : polys)
        if (q.source != SCENE_SRC_STATIC || !q.close_z) std::memcpy(q.drawn, q.prim.rgb, sizeof q.drawn);
    for (ScenePoly &q : pieces) std::memcpy(q.drawn, q.prim.rgb, sizeof q.drawn);
    const SceneCamera &c = camera;
    if (!c.valid) return;
    auto depth = [&](const float *p) { return c.r[6] * p[0] + c.r[7] * p[1] + c.r[8] * p[2] + c.t[2]; };
    auto lum = [](uint32_t v) { return (float)std::max(v & 255, std::max((v >> 8) & 255, (v >> 16) & 255)); };
    auto material = [](const ScenePrim &p) { return (uint64_t)p.texpage << 32 | p.clut; };
    auto painted = [](const ScenePrim &p) { return p.textured && !p.semi_trans && !p.raw_texture; };
    float sum[40] = {}, n[40] = {};
    for (const ScenePoly &q : polys) {
        if (q.source != SCENE_SRC_STATIC || !painted(q.prim) || !q.close_z) continue;
        float z = 0;
        for (uint32_t k = 0; k < q.prim.nverts; k++) z += depth(q.pos[k]) / (float)q.prim.nverts;
        const bool first = q.first_z > z * 1.3f, close = z > q.close_z * 1.3f;
        for (uint32_t k = 0; k < q.prim.nverts; k++) {
            auto add = [&](float far_z, uint32_t far, float near_z, uint32_t near_) {
                if (lum(near_) < 24) return;
                const int i = step_of(far_z);
                sum[i] += std::min(lum(far) / lum(near_), 1.2f) * left(near_z);
                n[i]++;
            };
            if (first) add(q.first_z, q.first[k], z, q.drawn[k]);
            if (close) add(z, q.drawn[k], q.close_z, q.close[k]);
        }
        if (left(z) < 0.9f) continue;
        Paint &t = paint_[material(q.prim)];
        t.n = std::min(t.n + 1, 400.0f);
        for (int j = 0; j < 3; j++) {
            float v = 0;
            for (uint32_t k = 0; k < q.prim.nverts; k++) v += (float)((q.drawn[k] >> (8 * j)) & 255) / (float)q.prim.nverts;
            t.rgb[j] += (v - t.rgb[j]) / t.n;
        }
    }
    for (int i = 0; i < 40; i++) {
        if (n[i] < 4) continue;
        Dim &d = dim_[i];
        d.seen += (sum[i] / n[i] - d.seen) * std::max(1 / (d.n + 1), 0.02f);
        d.n++;
    }
    /* It only gets darker with distance, and stays so where nothing is known. */
    float least = 1;
    for (Dim &d : dim_) {
        if (d.n > 10) least = std::min(least, d.seen);
        d.left = least;
    }
    if (least > 0.7f) return;
    auto relight = [&](ScenePoly &q, bool known, const uint32_t *drawn, float at) {
        if (!painted(q.prim)) return;
        const auto t = paint_.find(material(q.prim));
        const float cl = known ? left(q.close_z) : 0;
        for (uint32_t k = 0; k < q.prim.nverts; k++) {
            const float l = left(at > 0 ? at : depth(q.pos[k])), w = std::min((1 - l) * 1.25f, 1.0f);
            uint32_t out = drawn[k] & 0xFF000000u;
            for (int j = 0; j < 3; j++) {
                const float now = (float)((drawn[k] >> (8 * j)) & 255) / std::max(l, 0.2f);
                float then = now;
                if (cl > 0.5f) then = (float)((q.close[k] >> (8 * j)) & 255) / cl;
                else if (t != paint_.end()) then = t->second.rgb[j];
                /* Half: what is far stays dim. */
                const float was = (float)((drawn[k] >> (8 * j)) & 255);
                out |= (uint32_t)std::min(std::max(was, was + (then * 0.5f - was) * w), 255.0f) << (8 * j);
            }
            q.prim.rgb[k] = out;
        }
    };
    for (ScenePoly &q : polys) {
        const bool known = q.source == SCENE_SRC_STATIC && q.close_z > 0;
        if (q.source & SCENE_SRC_STATIC) relight(q, known, q.drawn, 0);
    }
    for (ScenePoly &q : pieces) relight(q, false, q.drawn, 0);
    for (auto &m : memory_)
        if (m.second.last_seen != frame_) relight(m.second, true, m.second.close, m.second.close_z);
}

/* A remembered polygon is gone when the game shows something behind it, inside
 * the game's picture. */
void SceneWorld::prune(const SceneFrame &f) {
    const SceneCamera &c = camera;
    if (!c.valid) return;
    static const int kW = 64, kH = 40, kStep = 4;
    static float depth[kW * kH], front[kW * kH];
    float reach = 0, v[4][3];
    std::fill(depth, depth + kW * kH, 0.0f);
    const float fx = 0.95f * (float)f.display_w / (c.h * c.sx), fy = 0.95f * (float)f.display_h / (c.h * c.sy);
    auto project = [&](const ScenePoly &q) {
        for (uint32_t k = 0; k < q.prim.nverts; k++)
            for (int r = 0; r < 3; r++)
                v[k][r] = c.r[r * 3] * q.pos[k][0] + c.r[r * 3 + 1] * q.pos[k][1] + c.r[r * 3 + 2] * q.pos[k][2] + c.t[r];
    };
    auto cross = [](const float *a, const float *b, float *o) {
        o[0] = a[1] * b[2] - a[2] * b[1];
        o[1] = a[2] * b[0] - a[0] * b[2];
        o[2] = a[0] * b[1] - a[1] * b[0];
    };
    /* Calls hit(point, depth) for the grid points the polygon in v covers. */
    auto each = [&](uint32_t nverts, int step, auto hit) {
        static const uint8_t kTri[2][3] = {{0, 1, 2}, {1, 3, 2}};
        for (uint32_t t = 0; t + 2 < nverts; t++) {
            const float *a = v[kTri[t][0]], *b = v[kTri[t][1]], *d = v[kTri[t][2]];
            if (a[2] <= 0 && b[2] <= 0 && d[2] <= 0) continue;
            int x0 = 0, x1 = kW - 1, y0 = 0, y1 = kH - 1;
            if (a[2] > 1 && b[2] > 1 && d[2] > 1) {
                const float px[3] = {a[0] / a[2], b[0] / b[2], d[0] / d[2]}, py[3] = {a[1] / a[2], b[1] / b[2], d[1] / d[2]};
                auto col = [&](float q) { return (int)std::floor(std::min(std::max((q / fx + 0.5f) * kW - 0.5f, -1.0f), (float)kW)); };
                auto row = [&](float q) { return (int)std::floor(std::min(std::max((q / fy + 0.5f) * kH - 0.5f, -1.0f), (float)kH)); };
                x0 = std::max(x0, col(std::min({px[0], px[1], px[2]})));
                x1 = std::min(x1, col(std::max({px[0], px[1], px[2]})) + 1);
                y0 = std::max(y0, row(std::min({py[0], py[1], py[2]})));
                y1 = std::min(y1, row(std::max({py[0], py[1], py[2]})) + 1);
            }
            float x[3], y[3], z[3];
            cross(b, d, x);
            cross(d, a, y);
            cross(a, b, z);
            const float det = a[0] * x[0] + a[1] * x[1] + a[2] * x[2];
            for (int gy = (y0 + step - 1) / step * step; gy <= y1; gy += step)
                for (int gx = (x0 + step - 1) / step * step; gx <= x1; gx += step) {
                    const float lx = (((float)gx + 0.5f) / kW - 0.5f) * fx, ly = (((float)gy + 0.5f) / kH - 0.5f) * fy;
                    const float p = lx * x[0] + ly * x[1] + x[2], q = lx * y[0] + ly * y[1] + y[2], r = lx * z[0] + ly * z[1] + z[2];
                    if (!((p > 0 && q > 0 && r > 0) || (p < 0 && q < 0 && r < 0))) continue;
                    const float at = det / (p + q + r);
                    if (at > 1) hit(gy * kW + gx, at);
                }
        }
    };
    for (const ScenePoly &q : polys) {
        if (q.prim.semi_trans) continue;
        project(q);
        if (q.source == SCENE_SRC_STATIC) reach = std::max(reach, v[0][2]);
        each(q.prim.nverts, 1, [&](int i, float at) {
            if (depth[i] == 0 || at < depth[i]) depth[i] = at;
        });
    }
    /* Nothing there: as far as the game draws. */
    for (float &d : depth)
        if (d == 0) d = reach * 0.8f;
    /* The nearest around each point, so that edges do not count. */
    for (int y = 0; y < kH; y++)
        for (int x = 0; x < kW; x++) {
            float &m = front[y * kW + x];
            m = depth[y * kW + x];
            for (int dy = std::max(y - 1, 0); dy <= std::min(y + 1, kH - 1); dy++)
                for (int dx = std::max(x - 1, 0); dx <= std::min(x + 1, kW - 1); dx++) m = std::min(m, depth[dy * kW + dx]);
        }
    for (auto it = memory_.begin(); it != memory_.end();) {
        ScenePoly &q = it->second;
        if (q.last_seen == frame_ || (q.seen >= 4 && q.prim.semi_trans)) {
            ++it;
            continue;
        }
        if (q.seen < 4) {
            if (frame_ - q.last_seen > 60) it = memory_.erase(it);
            else ++it;
            continue;
        }
        project(q);
        /* Its side, by its plane: corners behind the camera do not matter. */
        float n[3];
        cross(v[1], v[2], n);
        const float now = v[0][0] * n[0] + v[0][1] * n[1] + v[0][2] * n[2];
        const float then = (float)(q.prim.x[1] - q.prim.x[0]) * (float)(q.prim.y[2] - q.prim.y[0]) -
                           (float)(q.prim.y[1] - q.prim.y[0]) * (float)(q.prim.x[2] - q.prim.x[0]);
        q.away = now * then <= 0;
        bool gone = false;
        if (!q.away) {
            /* Large ones by the grid, small ones by points of their own,
             * where one in plain sight that is not drawn is gone too. */
            each(q.prim.nverts, kStep, [&](int i, float at) { gone |= at < front[i] * 0.96f - 16; });
            for (uint32_t k = 0; !gone && k <= q.prim.nverts; k++) {
                float m[3] = {};
                for (uint32_t e = 0; e < q.prim.nverts; e++)
                    for (int j = 0; j < 3; j++) m[j] += v[e][j] / (float)q.prim.nverts * (k ? 0.5f : 1.0f) + (k && k - 1 == e ? v[e][j] * 0.5f : 0);
                if (m[2] <= 1) continue;
                const float x = (m[0] / m[2] / fx + 0.5f) * kW, y = (m[1] / m[2] / fy + 0.5f) * kH;
                if (x >= 0 && y >= 0 && x < kW && y < kH) gone = m[2] < front[(int)y * kW + (int)x] * 1.03f + 16;
            }
        }
        q.away |= gone;
        if (gone && ++q.misses > 3) it = memory_.erase(it);
        else ++it;
    }
}

/* A piece of a level polygon whose corners were estimated, when the polygon
 * itself is remembered from further away: that one is exact and has no seams,
 * so it is drawn in place of its pieces. */
void SceneWorld::whole() {
    auto material = [](const ScenePrim &p) { return (uint64_t)p.texpage << 32 | (uint64_t)p.clut << 8 | p.semi_trans; };
    auto is_piece = [](const ScenePoly &o) { return o.source == (SCENE_SRC_STATIC | SCENE_SRC_ESTIMATED) && o.prim.textured; };
    std::unordered_map<uint64_t, std::vector<uint64_t>> by;
    for (const ScenePoly &o : polys)
        if (is_piece(o)) by[material(o.prim)];
    if (by.empty() || !camera.valid) return;
    for (const auto &m : memory_) {
        if (m.second.seen < 4) continue;
        const auto l = by.find(material(m.second.prim));
        if (l != by.end()) l->second.push_back(m.first);
    }
    /* Where in triangle abc a point lies, and how far off its plane. */
    auto inside = [](const float *a, const float *b, const float *c, const float *x, float *off, float *s, float *t) {
        float e1[3], e2[3], d[3], n[3];
        for (int j = 0; j < 3; j++) { e1[j] = b[j] - a[j]; e2[j] = c[j] - a[j]; d[j] = x[j] - a[j]; }
        n[0] = e1[1] * e2[2] - e1[2] * e2[1];
        n[1] = e1[2] * e2[0] - e1[0] * e2[2];
        n[2] = e1[0] * e2[1] - e1[1] * e2[0];
        const float nn = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
        if (nn < 1e-6f) return false;
        *off = std::fabs(n[0] * d[0] + n[1] * d[1] + n[2] * d[2]) / std::sqrt(nn);
        auto triple = [&](const float *p, const float *q) {
            return (p[1] * q[2] - p[2] * q[1]) * n[0] + (p[2] * q[0] - p[0] * q[2]) * n[1] + (p[0] * q[1] - p[1] * q[0]) * n[2];
        };
        *s = triple(d, e2) / nn;
        *t = triple(e1, d) / nn;
        return *s > -0.04f && *t > -0.04f && *s + *t < 1.04f;
    };
    const float eye[3] = {eye_of(camera, 0), eye_of(camera, 1), eye_of(camera, 2)};
    auto through = [&](const ScenePoly &m, const uint8_t *q, const ScenePoly &o, uint32_t k) {
        const float *a = m.pos[q[0]], *b = m.pos[q[1]], *c = m.pos[q[2]];
        float e1[3], e2[3], n[3], top = 0, low = 0, x[3];
        for (int j = 0; j < 3; j++) { e1[j] = b[j] - a[j]; e2[j] = c[j] - a[j]; }
        n[0] = e1[1] * e2[2] - e1[2] * e2[1];
        n[1] = e1[2] * e2[0] - e1[0] * e2[2];
        n[2] = e1[0] * e2[1] - e1[1] * e2[0];
        for (int j = 0; j < 3; j++) { top += n[j] * (a[j] - eye[j]); low += n[j] * (o.pos[k][j] - eye[j]); }
        if (top * low <= 0 || std::fabs(top - low) > 0.2f * std::fabs(low)) return false;
        for (int j = 0; j < 3; j++) x[j] = eye[j] + (o.pos[k][j] - eye[j]) * top / low;
        float off, s, t;
        if (!inside(a, b, c, x, &off, &s, &t)) return true;
        const float u = m.prim.u[q[0]] + s * (m.prim.u[q[1]] - m.prim.u[q[0]]) + t * (m.prim.u[q[2]] - m.prim.u[q[0]]);
        const float v = m.prim.v[q[0]] + s * (m.prim.v[q[1]] - m.prim.v[q[0]]) + t * (m.prim.v[q[2]] - m.prim.v[q[0]]);
        return std::fabs(u - o.prim.u[k]) < 12 && std::fabs(v - o.prim.v[k]) < 12;
    };
    std::vector<ScenePoly> kept;
    std::vector<uint64_t> drawn;
    std::unordered_map<uint64_t, std::array<std::pair<float, uint32_t>, 4>> shade;
    for (const ScenePoly &o : polys) {
        bool found = false;
        if (is_piece(o)) {
            float x[3] = {}, u = 0, v = 0, z = camera.t[2];
            for (uint32_t k = 0; k < o.prim.nverts; k++) {
                for (int j = 0; j < 3; j++) x[j] += o.pos[k][j] / (float)o.prim.nverts;
                u += (float)o.prim.u[k] / (float)o.prim.nverts;
                v += (float)o.prim.v[k] / (float)o.prim.nverts;
            }
            for (int j = 0; j < 3; j++) z += camera.r[6 + j] * x[j];
            /* Corners sit on whole pixels, so depth errs with distance. */
            const float slack = 8 + std::fabs(z) * 0.03f;
            for (const uint64_t key : by[material(o.prim)]) {
                ScenePoly &m = memory_[key];
                static const uint8_t kTri[2][3] = {{0, 1, 2}, {1, 3, 2}};
                for (uint32_t i = 0; !found && i + 2 < m.prim.nverts; i++) {
                    float off, s, t;
                    const uint8_t *q = kTri[i];
                    if (!inside(m.pos[q[0]], m.pos[q[1]], m.pos[q[2]], x, &off, &s, &t) || off > slack) continue;
                    const float mu = m.prim.u[q[0]] + s * (m.prim.u[q[1]] - m.prim.u[q[0]]) + t * (m.prim.u[q[2]] - m.prim.u[q[0]]);
                    const float mv = m.prim.v[q[0]] + s * (m.prim.v[q[1]] - m.prim.v[q[0]]) + t * (m.prim.v[q[2]] - m.prim.v[q[0]]);
                    if (std::fabs(mu - u) > 6 || std::fabs(mv - v) > 6) continue;
                    /* Seen through the piece's own corners it must be at their
                     * depth and have their texture: one at a slant is another. */
                    bool same = true;
                    for (uint32_t k = 0; same && k < o.prim.nverts; k++) same = through(m, q, o, k);
                    if (!same) continue;
                    found = true;
                    if (m.last_seen != frame_) {
                        m.last_seen = frame_;
                        m.misses = 0;
                        drawn.push_back(key);
                        shade[key].fill({1e30f, 0});
                    }
                    /* It is lit as the piece nearest each corner is now. */
                    const auto now = shade.find(key);
                    for (uint32_t k = 0; now != shade.end() && k < m.prim.nverts; k++)
                        for (uint32_t n = 0; n < o.prim.nverts; n++) {
                            float d = 0;
                            for (int j = 0; j < 3; j++) d += (o.pos[n][j] - m.pos[k][j]) * (o.pos[n][j] - m.pos[k][j]);
                            if (d < now->second[k].first) now->second[k] = {d, o.prim.rgb[n]};
                        }
                }
                if (found) break;
            }
        }
        (found ? pieces : kept).push_back(o);
    }
    polys.swap(kept);
    restored = (uint32_t)drawn.size();
    for (const uint64_t key : drawn) {
        ScenePoly &m = memory_[key];
        for (uint32_t k = 0; k < m.prim.nverts; k++) m.prim.rgb[k] = (m.prim.rgb[k] & 0xFF000000u) | (shade[key][k].second & 0xFFFFFFu);
        polys.push_back(m);
        std::memcpy(polys.back().from, polys.back().pos, sizeof polys.back().pos);
    }
}

SceneCamera SceneWorld::between(float a) const {
    SceneCamera c = camera;
    if (!c.valid || a >= 1) return c;
    float eye[3];
    for (int j = 0; j < 3; j++) eye[j] = eye_of(previous, j) + (eye_of(camera, j) - eye_of(previous, j)) * a;
    for (int i = 0; i < 9; i++) c.r[i] = previous.r[i] + (camera.r[i] - previous.r[i]) * a;
    /* Back to a rotation: the depth row leads, the others follow square. */
    auto unit = [](float *v) {
        const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        for (int j = 0; j < 3; j++) v[j] /= l;
    };
    unit(c.r + 6);
    const float d = c.r[3] * c.r[6] + c.r[4] * c.r[7] + c.r[5] * c.r[8];
    for (int j = 0; j < 3; j++) c.r[3 + j] -= c.r[6 + j] * d;
    unit(c.r + 3);
    c.r[0] = c.r[4] * c.r[8] - c.r[5] * c.r[7];
    c.r[1] = c.r[5] * c.r[6] - c.r[3] * c.r[8];
    c.r[2] = c.r[3] * c.r[7] - c.r[4] * c.r[6];
    c.ofx = previous.ofx + (camera.ofx - previous.ofx) * a;
    c.ofy = previous.ofy + (camera.ofy - previous.ofy) * a;
    for (int r = 0; r < 3; r++) c.t[r] = -(c.r[r * 3] * eye[0] + c.r[r * 3 + 1] * eye[1] + c.r[r * 3 + 2] * eye[2]);
    return c;
}

void scene_copy_tint(const ScenePrim &p, float k[3], float stp, float drawn) {
    const uint32_t n = p.kind == SCENE_PRIM_POLY && p.gouraud ? std::max<uint32_t>(p.nverts, 1) : 1;
    stp = p.semi_trans ? std::min(std::max(stp, 0.0f), 1.0f) : 0.0f;
    drawn = p.textured ? std::min(std::max(drawn, 0.0f), 1.0f) : 1.0f;
    for (int j = 0; j < 3; j++) {
        float c = 0;
        for (uint32_t i = 0; i < n; i++) c += (float)((p.rgb[i] >> (8 * j)) & 255) / 128.0f / (float)n;
        if (p.raw_texture) c = 1;
        float blended;
        switch ((p.texpage >> 5) & 3) {
        case 0: blended = 0.5f + 0.5f * c; break;
        case 1: blended = 1 + c; break;
        case 2: blended = std::max(1 - c, 0.0f); break;
        default: blended = 1 + 0.25f * c; break;
        }
        k[j] = drawn * (stp * blended + (1 - stp) * c) + (1 - drawn);
    }
}

float scene_copy_stp(const ScenePrim &p, const uint16_t *vram, float *drawn) {
    if (drawn) *drawn = 1.0f;
    if (!vram || !p.textured || ((p.texpage >> 7) & 3) != 2) return 1.0f;
    int u0 = 255, u1 = 0, v0 = 255, v1 = 0;
    if (p.kind == SCENE_PRIM_RECT) {
        u0 = p.u[0];
        v0 = p.v[0];
        u1 = std::min(u0 + (int)p.w - 1, 255);
        v1 = std::min(v0 + (int)p.h - 1, 255);
    } else {
        for (uint32_t i = 0; i < p.nverts; i++) {
            u0 = std::min(u0, (int)p.u[i]);
            u1 = std::max(u1, (int)p.u[i]);
            v0 = std::min(v0, (int)p.v[i]);
            v1 = std::max(v1, (int)p.v[i]);
        }
    }
    if (u1 < u0 || v1 < v0) return 1.0f;
    const int bx = (p.texpage & 15) * 64, by = ((p.texpage >> 4) & 1) * 256;
    /* GP0(E2): (texel & ~(mask * 8)) | ((offset & mask) * 8). */
    const int mx = (int)(p.tex_window & 31) * 8, my = (int)((p.tex_window >> 5) & 31) * 8;
    const int ox = (int)((p.tex_window >> 10) & 31) * 8, oy = (int)((p.tex_window >> 15) & 31) * 8;
    uint32_t set = 0, all = 0;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++) {
            int u = u0 + (u1 - u0) * i / 15, v = v0 + (v1 - v0) * j / 15;
            u = (u & ~mx) | (ox & mx);
            v = (v & ~my) | (oy & my);
            const uint16_t t = vram[(size_t)((by + v) & 511) * 1024 + (size_t)((bx + u) & 1023)];
            if (!t) continue;   /* 0000 is transparent: not drawn at all */
            all++;
            set += t >> 15;
        }
    if (drawn) *drawn = (float)all / 256.0f;
    return all ? (float)set / (float)all : 1.0f;
}
