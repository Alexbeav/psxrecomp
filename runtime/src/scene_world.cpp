/* World reconstruction from scene capture. Contract: include/scene_world.h. */

#include "scene_world.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace {

template <class T> const T *find(const T *p, uint32_t n, uint32_t id) {
    const T *e = p + n;
    const T *it = std::lower_bound(p, e, id, [](const T &a, uint32_t b) { return a.id < b; });
    return it != e && it->id == id ? it : nullptr;
}

uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ull; }

struct MatrixKey {
    int32_t v[15];
    bool operator<(const MatrixKey &o) const { return std::memcmp(v, o.v, sizeof v) < 0; }
};

MatrixKey matrix_key(const SceneTransform &t) {
    MatrixKey k;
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

struct Corner { float view[3]; float world[3]; bool known, is_static; };

}  // namespace

void SceneWorld::update(const SceneFrame &f) {
    frame_++;
    polys.clear();
    flat.clear();

    /* Camera: the transform most vertices share. */
    std::map<MatrixKey, std::pair<uint32_t, const SceneTransform *>> votes;
    uint32_t total = 0;
    for (uint32_t i = 0; i < f.nvertices; i++) {
        const SceneTransform *t = find(f.transforms, f.ntransforms, f.vertices[i].transform);
        if (!t) continue;
        auto &v = votes[matrix_key(*t)];
        v.first++;
        v.second = t;
        total++;
    }
    const SceneTransform *best = nullptr;
    uint32_t n = 0;
    for (auto &v : votes)
        if (v.second.first > n) {
            n = v.second.first;
            best = v.second.second;
        }
    SceneCamera c{};
    c.k = 1;
    c.sx = c.sy = 1;
    c.r[0] = c.r[4] = c.r[8] = 1;
    c.h = 320;
    float len[3] = {1, 1, 1};
    MatrixKey main{};
    if (best) {
        main = matrix_key(*best);
        c.h = best->h;
        c.ofx = best->ofx / 65536.0f;
        c.ofy = best->ofy / 65536.0f;
        for (int r = 0; r < 3; r++) {
            const float a = best->rt[r * 3] / 4096.0f, b = best->rt[r * 3 + 1] / 4096.0f, d = best->rt[r * 3 + 2] / 4096.0f;
            len[r] = std::sqrt(a * a + b * b + d * d);
        }
        c.valid = len[0] > 0.01f && len[1] > 0.01f && len[2] > 0.01f && n >= 12 && n * 3 >= total;
    }
    if (c.valid) {
        /* A level keeps one world scale: lock it so positions stay equal. */
        if (k_ <= 0 || std::fabs(len[2] / k_ - 1) > 0.05f) {
            if (k_ > 0) memory_.clear();
            k_ = len[2];
        }
        c.k = k_;
        c.sx = len[0] / len[2];
        c.sy = len[1] / len[2];
        for (int r = 0; r < 3; r++) {
            for (int j = 0; j < 3; j++) c.r[r * 3 + j] = best->rt[r * 3 + j] / 4096.0f / len[r];
            c.t[r] = best->tr[r] / (len[r] / len[2]);
        }
    }
    /* A cut is a turn or a jump no moving camera makes in one frame. */
    previous = frame_ > 1 ? camera : c;
    float turn = 0, jump = 0;
    for (int i = 0; i < 9; i++) turn += previous.r[i] * c.r[i];
    for (int i = 0; i < 3; i++) jump = std::max(jump, std::fabs(eye_of(previous, i) - eye_of(c, i)));
    if (!previous.valid || !c.valid || previous.k != c.k || previous.h != c.h || turn < 2.75f || jump > c.h * 2 * c.k) previous = c;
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
                q.is_static = c.valid && !std::memcmp(matrix_key(*t).v, main.v, sizeof main.v);
                if (q.is_static)
                    for (int j = 0; j < 3; j++) q.world[j] = v->v[j] * c.k;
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
    struct Fit { double m[6] = {}, b[3] = {}; uint32_t n = 0; double a[3] = {}; bool ok = false; double off = 0; };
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

    std::unordered_map<uint64_t, std::vector<std::array<float, 12>>> now;
    for (uint32_t i = 0; i < f.nprims; i++) {
        const ScenePrim &p = f.prims[i];
        if (p.kind != SCENE_PRIM_POLY) { flat.push_back(p); continue; }
        Corner q[4];
        uint32_t known = 0;
        double mean = 0;
        for (uint32_t k = 0; k < p.nverts; k++) {
            q[k] = corners[idx[i] + k];
            if (q[k].known) {
                known++;
                mean += 1.0 / q[k].view[2];
            }
        }
        const auto ft = partial[i] && !p.semi_trans ? fits.find(root(i)) : fits.end();
        const bool plane = ft != fits.end() && ft->second.ok && ft->second.off < 0.05;
        if (!plane && (!known || (p.nverts == 3 && known < 2))) { flat.push_back(p); continue; }
        ScenePoly o{};
        o.prim = p;
        if (known) mean /= known;
        for (uint32_t k = 0; k < p.nverts; k++) {
            if (!q[k].known) {
                double w = mean;
                if (ft != fits.end() && ft->second.ok) {
                    const double v = ft->second.a[0] * p.x[k] + ft->second.a[1] * p.y[k] + ft->second.a[2];
                    if (plane ? v > 1e-6 : v > mean * 0.4 && v < mean * 2.5) w = plane ? std::min(v, 4.0 / c.h) : v;
                }
                unproject(p.x[k], p.y[k], (float)(1.0 / w), q[k].view);
                to_world(q[k].view, q[k].world);
                o.source |= SCENE_SRC_ESTIMATED;
            } else {
                o.source |= q[k].is_static ? SCENE_SRC_STATIC : SCENE_SRC_MOVING;
            }
            for (int j = 0; j < 3; j++) o.pos[k][j] = q[k].world[j];
        }
        o.last_seen = frame_;
        /* The same polygon a frame ago: same texture corners and the same
         * model corners, in the order the game draws such polygons. */
        std::memcpy(o.from, o.pos, sizeof o.pos);
        if (o.source != SCENE_SRC_STATIC) {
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
            const uint32_t seen = m.seen + (m.last_seen != frame_);
            m = o;
            m.texture = texture;
            m.seen = seen;
        }
        polys.push_back(o);
    }
    last_.swap(now);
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
