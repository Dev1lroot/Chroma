#include "bgremove.h"
#include "parallel.h"

#include <QHash>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

namespace {

// ============================================================ colour

const float *srgbToLinear()
{
    static float lut[256];
    static bool init = [] {
        for (int i = 0; i < 256; ++i) {
            const double c = i / 255.0;
            lut[i] = float(c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4));
        }
        return true;
    }();
    (void)init;
    return lut;
}

inline float labF(float t) { return t > 0.008856f ? std::cbrt(t) : 7.787f * t + 16.0f / 116.0f; }

inline void rgbToLab(int r8, int g8, int b8, float *out)
{
    const float *lin = srgbToLinear();
    const float r = lin[r8], g = lin[g8], b = lin[b8];
    const float x = (0.4124f * r + 0.3576f * g + 0.1805f * b) / 0.95047f;
    const float y = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    const float z = (0.0193f * r + 0.1192f * g + 0.9505f * b) / 1.08883f;
    const float fx = labF(x), fy = labF(y), fz = labF(z);
    out[0] = 116.0f * fy - 16.0f;
    out[1] = 500.0f * (fx - fy);
    out[2] = 200.0f * (fy - fz);
}

// ============================================================ max-flow (Boykov-Kolmogorov)
// Grid-graph min-cut solver: two search trees grown from the terminals, augmenting paths found where they meet,
// trees repaired (orphan adoption) instead of rebuilt. Source = subject, sink = background.

class MaxFlow
{
public:
    explicit MaxFlow(int nodes, size_t arcHint = 0) : m_node(size_t(nodes))
    {
        m_arc.reserve(arcHint);
    }
    void addTerminal(int i, float toSource, float toSink) { m_node[size_t(i)].tr += toSource - toSink; }
    void addEdge(int i, int j, float cap, float rev)
    {
        const int a = int(m_arc.size());
        m_arc.push_back({j, m_node[size_t(i)].first, cap});
        m_node[size_t(i)].first = a;
        m_arc.push_back({i, m_node[size_t(j)].first, rev});
        m_node[size_t(j)].first = a + 1;
    }
    void solve();
    bool isSource(int i) const
    {
        const Node &n = m_node[size_t(i)];
        return n.parent == NONE ? true : !n.sink;
    }

private:
    enum : int { NONE = -1, TERMINAL = -2, ORPHAN = -3 };
    static constexpr int INF_D = 1 << 30;
    struct Arc {
        int head, next;
        float r;
    };
    struct Node {
        int first = -1, parent = NONE, ts = 0, dist = 0;
        float tr = 0;
        bool sink = false, active = false;
    };
    void setActive(int i)
    {
        if (!m_node[size_t(i)].active) {
            m_node[size_t(i)].active = true;
            m_queue.push_back(i);
        }
    }
    int nextActive()
    {
        while (!m_queue.empty()) {
            const int i = m_queue.front();
            m_queue.pop_front();
            m_node[size_t(i)].active = false;
            if (m_node[size_t(i)].parent != NONE)
                return i;
        }
        return -1;
    }
    void orphanFront(int i)
    {
        m_node[size_t(i)].parent = ORPHAN;
        m_orphans.push_front(i);
    }
    void orphanRear(int i)
    {
        m_node[size_t(i)].parent = ORPHAN;
        m_orphans.push_back(i);
    }
    void augment(int mid);
    void adopt(int i);

    std::vector<Node> m_node;
    std::vector<Arc> m_arc;
    std::deque<int> m_queue, m_orphans;
    int m_time = 0;
};

void MaxFlow::solve()
{
    for (size_t i = 0; i < m_node.size(); ++i) {
        Node &n = m_node[i];
        if (n.tr > 0 || n.tr < 0) {
            n.sink = n.tr < 0;
            n.parent = TERMINAL;
            n.ts = 0;
            n.dist = 1;
            setActive(int(i));
        } else {
            n.parent = NONE;
        }
    }
    int current = -1;
    for (;;) {
        int i = -1;
        if (current >= 0) {
            m_node[size_t(current)].active = false;
            if (m_node[size_t(current)].parent != NONE)
                i = current;
            current = -1;
        }
        if (i < 0 && (i = nextActive()) < 0)
            break;
        int mid = -1;
        Node &ni = m_node[size_t(i)];
        if (!ni.sink) {
            for (int a = ni.first; a >= 0; a = m_arc[size_t(a)].next) {
                if (m_arc[size_t(a)].r <= 0)
                    continue;
                const int j = m_arc[size_t(a)].head;
                Node &nj = m_node[size_t(j)];
                if (nj.parent == NONE) {
                    nj.sink = false;
                    nj.parent = a ^ 1;
                    nj.ts = ni.ts;
                    nj.dist = ni.dist + 1;
                    setActive(j);
                } else if (nj.sink) {
                    mid = a;
                    break;
                } else if (nj.ts <= ni.ts && nj.dist > ni.dist) {
                    nj.parent = a ^ 1;
                    nj.ts = ni.ts;
                    nj.dist = ni.dist + 1;
                }
            }
        } else {
            for (int a = ni.first; a >= 0; a = m_arc[size_t(a)].next) {
                if (m_arc[size_t(a ^ 1)].r <= 0)
                    continue;
                const int j = m_arc[size_t(a)].head;
                Node &nj = m_node[size_t(j)];
                if (nj.parent == NONE) {
                    nj.sink = true;
                    nj.parent = a ^ 1;
                    nj.ts = ni.ts;
                    nj.dist = ni.dist + 1;
                    setActive(j);
                } else if (!nj.sink) {
                    mid = a ^ 1;
                    break;
                } else if (nj.ts <= ni.ts && nj.dist > ni.dist) {
                    nj.parent = a ^ 1;
                    nj.ts = ni.ts;
                    nj.dist = ni.dist + 1;
                }
            }
        }
        ++m_time;
        if (mid >= 0) {
            m_node[size_t(i)].active = true; // stays current: grown again before the queue moves on
            current = i;
            augment(mid);
            while (!m_orphans.empty()) {
                const int o = m_orphans.front();
                m_orphans.pop_front();
                adopt(o);
            }
        }
    }
}

void MaxFlow::augment(int mid)
{
    float b = m_arc[size_t(mid)].r;
    int i = m_arc[size_t(mid ^ 1)].head;
    for (int a; (a = m_node[size_t(i)].parent) != TERMINAL; i = m_arc[size_t(a)].head)
        b = std::min(b, m_arc[size_t(a ^ 1)].r);
    b = std::min(b, m_node[size_t(i)].tr);
    i = m_arc[size_t(mid)].head;
    for (int a; (a = m_node[size_t(i)].parent) != TERMINAL; i = m_arc[size_t(a)].head)
        b = std::min(b, m_arc[size_t(a)].r);
    b = std::min(b, -m_node[size_t(i)].tr);

    m_arc[size_t(mid ^ 1)].r += b;
    m_arc[size_t(mid)].r -= b;
    i = m_arc[size_t(mid ^ 1)].head;
    for (int a; (a = m_node[size_t(i)].parent) != TERMINAL;) {
        m_arc[size_t(a)].r += b;
        m_arc[size_t(a ^ 1)].r -= b;
        const int up = m_arc[size_t(a)].head;
        if (m_arc[size_t(a ^ 1)].r <= 0)
            orphanFront(i);
        i = up;
    }
    m_node[size_t(i)].tr -= b;
    if (m_node[size_t(i)].tr <= 0)
        orphanFront(i);
    i = m_arc[size_t(mid)].head;
    for (int a; (a = m_node[size_t(i)].parent) != TERMINAL;) {
        m_arc[size_t(a ^ 1)].r += b;
        m_arc[size_t(a)].r -= b;
        const int up = m_arc[size_t(a)].head;
        if (m_arc[size_t(a)].r <= 0)
            orphanFront(i);
        i = up;
    }
    m_node[size_t(i)].tr += b;
    if (m_node[size_t(i)].tr >= 0)
        orphanFront(i);
}

void MaxFlow::adopt(int i)
{
    Node &ni = m_node[size_t(i)];
    const bool sink = ni.sink;
    int aMin = NONE, dMin = INF_D;
    for (int a0 = ni.first; a0 >= 0; a0 = m_arc[size_t(a0)].next) {
        // a source-tree node needs flow from the new parent into it, a sink-tree node towards it
        if ((sink ? m_arc[size_t(a0)].r : m_arc[size_t(a0 ^ 1)].r) <= 0)
            continue;
        int j = m_arc[size_t(a0)].head;
        if (m_node[size_t(j)].sink != sink || m_node[size_t(j)].parent == NONE)
            continue;
        int d = 0;
        for (;;) {
            Node &nj = m_node[size_t(j)];
            if (nj.ts == m_time) {
                d += nj.dist;
                break;
            }
            const int a = nj.parent;
            ++d;
            if (a == TERMINAL) {
                nj.ts = m_time;
                nj.dist = 1;
                break;
            }
            if (a == ORPHAN) {
                d = INF_D;
                break;
            }
            j = m_arc[size_t(a)].head;
        }
        if (d < INF_D) {
            if (d < dMin) {
                aMin = a0;
                dMin = d;
            }
            for (j = m_arc[size_t(a0)].head; m_node[size_t(j)].ts != m_time; j = m_arc[size_t(m_node[size_t(j)].parent)].head) {
                m_node[size_t(j)].ts = m_time;
                m_node[size_t(j)].dist = d--;
            }
        }
    }
    ni.parent = aMin;
    if (aMin != NONE) {
        ni.ts = m_time;
        ni.dist = dMin + 1;
        return;
    }
    for (int a0 = ni.first; a0 >= 0; a0 = m_arc[size_t(a0)].next) {
        const int j = m_arc[size_t(a0)].head;
        Node &nj = m_node[size_t(j)];
        if (nj.sink != sink || nj.parent == NONE)
            continue;
        if ((sink ? m_arc[size_t(a0)].r : m_arc[size_t(a0 ^ 1)].r) > 0)
            setActive(j);
        if (nj.parent != TERMINAL && nj.parent != ORPHAN && m_arc[size_t(nj.parent)].head == i)
            orphanRear(j);
    }
}

// ============================================================ colour model

struct Gmm {
    static constexpr int K = 10;
    double w[K] = {}, m[K][3] = {}, inv[K][3][3] = {}, lnorm[K] = {};
    bool used[K] = {};

    double compLog(int k, const float *x) const
    {
        const double d0 = x[0] - m[k][0], d1 = x[1] - m[k][1], d2 = x[2] - m[k][2];
        const double q = d0 * (inv[k][0][0] * d0 + inv[k][0][1] * d1 + inv[k][0][2] * d2) +
                         d1 * (inv[k][1][0] * d0 + inv[k][1][1] * d1 + inv[k][1][2] * d2) +
                         d2 * (inv[k][2][0] * d0 + inv[k][2][1] * d1 + inv[k][2][2] * d2);
        return lnorm[k] - 0.5 * q;
    }
    // -log p(x), clamped so one impossible colour cannot dominate the smoothness term
    float cost(const float *x) const
    {
        double l[K], mx = -1e300;
        for (int k = 0; k < K; ++k)
            if (used[k])
                mx = std::max(mx, l[k] = compLog(k, x));
        if (mx <= -1e299)
            return 30.0f;
        double s = 0;
        for (int k = 0; k < K; ++k)
            if (used[k])
                s += std::exp(l[k] - mx);
        return float(std::clamp(-(mx + std::log(s)), -30.0, 30.0));
    }
    int best(const float *x) const
    {
        int bk = 0;
        double bl = -1e300;
        for (int k = 0; k < K; ++k)
            if (used[k]) {
                const double l = compLog(k, x);
                if (l > bl)
                    bl = l, bk = k;
            }
        return bk;
    }
    // fit each component to the samples assigned to it
    void learn(const std::vector<float> &feat, const std::vector<int> &idx, const std::vector<uint8_t> &comp)
    {
        double n[K] = {}, s[K][3] = {}, ss[K][3][3] = {};
        for (size_t t = 0; t < idx.size(); ++t) {
            const float *x = &feat[size_t(idx[t]) * 3];
            const int k = comp[t];
            n[k] += 1;
            for (int a = 0; a < 3; ++a) {
                s[k][a] += x[a];
                for (int b = a; b < 3; ++b)
                    ss[k][a][b] += double(x[a]) * x[b];
            }
        }
        const double total = std::max<double>(1, double(idx.size()));
        for (int k = 0; k < K; ++k) {
            used[k] = n[k] >= 8;
            if (!used[k])
                continue;
            double c[3][3];
            for (int a = 0; a < 3; ++a)
                m[k][a] = s[k][a] / n[k];
            for (int a = 0; a < 3; ++a)
                for (int b = a; b < 3; ++b)
                    c[a][b] = c[b][a] = ss[k][a][b] / n[k] - m[k][a] * m[k][b];
            // regularised: flat-shaded art would otherwise give near-singular, wildly over-confident components
            for (int a = 0; a < 3; ++a)
                c[a][a] += 3.0;
            const double det = c[0][0] * (c[1][1] * c[2][2] - c[1][2] * c[2][1]) - c[0][1] * (c[1][0] * c[2][2] - c[1][2] * c[2][0]) +
                               c[0][2] * (c[1][0] * c[2][1] - c[1][1] * c[2][0]);
            inv[k][0][0] = (c[1][1] * c[2][2] - c[1][2] * c[2][1]) / det;
            inv[k][0][1] = (c[0][2] * c[2][1] - c[0][1] * c[2][2]) / det;
            inv[k][0][2] = (c[0][1] * c[1][2] - c[0][2] * c[1][1]) / det;
            inv[k][1][0] = inv[k][0][1];
            inv[k][1][1] = (c[0][0] * c[2][2] - c[0][2] * c[2][0]) / det;
            inv[k][1][2] = (c[0][2] * c[1][0] - c[0][0] * c[1][2]) / det;
            inv[k][2][0] = inv[k][0][2];
            inv[k][2][1] = inv[k][1][2];
            inv[k][2][2] = (c[0][0] * c[1][1] - c[0][1] * c[1][0]) / det;
            w[k] = n[k] / total;
            lnorm[k] = std::log(w[k]) - 0.5 * std::log(det) - 1.5 * std::log(2 * M_PI);
        }
    }
    // k-means++ (deterministic) initialisation, then one fit
    void init(const std::vector<float> &feat, const std::vector<int> &idx)
    {
        if (idx.empty()) {
            std::fill(used, used + K, false);
            return;
        }
        const size_t stride = std::max<size_t>(1, idx.size() / 20000);
        std::vector<int> sub;
        for (size_t t = 0; t < idx.size(); t += stride)
            sub.push_back(idx[t]);
        auto dist2 = [&](int p, const double *c) {
            const float *x = &feat[size_t(p) * 3];
            return (x[0] - c[0]) * (x[0] - c[0]) + (x[1] - c[1]) * (x[1] - c[1]) + (x[2] - c[2]) * (x[2] - c[2]);
        };
        double cen[K][3];
        for (int a = 0; a < 3; ++a)
            cen[0][a] = feat[size_t(sub[sub.size() / 2]) * 3 + a];
        std::vector<double> dmin(sub.size(), 1e300);
        for (int k = 1; k < K; ++k) {
            // farthest-point flavoured k-means++: take the sample with the largest distance to the chosen centres
            size_t far = 0;
            for (size_t t = 0; t < sub.size(); ++t) {
                dmin[t] = std::min(dmin[t], dist2(sub[t], cen[k - 1]));
                if (dmin[t] > dmin[far])
                    far = t;
            }
            for (int a = 0; a < 3; ++a)
                cen[k][a] = feat[size_t(sub[far]) * 3 + a];
        }
        for (int iter = 0; iter < 10; ++iter) {
            double acc[K][4] = {};
            for (int p : sub) {
                int bk = 0;
                double bd = 1e300;
                for (int k = 0; k < K; ++k) {
                    const double d = dist2(p, cen[k]);
                    if (d < bd)
                        bd = d, bk = k;
                }
                const float *x = &feat[size_t(p) * 3];
                acc[bk][0] += x[0], acc[bk][1] += x[1], acc[bk][2] += x[2], acc[bk][3] += 1;
            }
            for (int k = 0; k < K; ++k)
                if (acc[k][3] > 0)
                    for (int a = 0; a < 3; ++a)
                        cen[k][a] = acc[k][a] / acc[k][3];
        }
        std::vector<uint8_t> comp(idx.size());
        for (size_t t = 0; t < idx.size(); ++t) {
            int bk = 0;
            double bd = 1e300;
            for (int k = 0; k < K; ++k) {
                const double d = dist2(idx[t], cen[k]);
                if (d < bd)
                    bd = d, bk = k;
            }
            comp[t] = uint8_t(bk);
        }
        learn(feat, idx, comp);
    }
    // one hard-EM step: reassign every sample to its most likely component, refit
    void refine(const std::vector<float> &feat, const std::vector<int> &idx)
    {
        std::vector<uint8_t> comp(idx.size());
        parallelRows(0, int(idx.size() / 4096), [&](int blk) {
            const size_t e = std::min(idx.size(), size_t(blk + 1) * 4096);
            for (size_t t = size_t(blk) * 4096; t < e; ++t)
                comp[t] = uint8_t(best(&feat[size_t(idx[t]) * 3]));
        });
        learn(feat, idx, comp);
    }
};

// ============================================================ analysis (cached between previews)

struct Analysis {
    quint64 key = 0;
    int W = 0, H = 0, w = 0, h = 0;
    std::vector<float> lab;         // working-resolution Lab, 3 per pixel
    std::vector<float> rgb;         // working-resolution RGB 0..1, 3 per pixel (edge colour estimates)
    std::vector<uint8_t> seedBg;    // 1 = certainly background (outside the hint, transparent, trusted border)
    std::vector<float> dfg, dbg;    // -log likelihood of each pixel under the subject / background colour models
    std::vector<float> wE, wS, wSE, wSW; // smoothness weights to the east, south, south-east, south-west neighbour
    std::vector<float> localBg;     // background cost from the anchors' interpolated colour field (empty: no anchors)
};

constexpr int kWorkSize = 640;
constexpr float kSmooth = 50.0f;

quint64 hashBytes(quint64 h, const uchar *p, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// Border pixels the subject runs into (a portrait cut by the bottom edge, an object leaning on a side) must not
// seed the background. Auto: every side is tested against a colour model of the other three; a border pixel that
// model cannot explain (beyond what it leaves unexplained of its own training pixels) is not trusted, and the
// decisions are smoothed along the border so a texture speck neither breaks nor makes a run.
void trustedBorder(const std::vector<float> &lab, int w, int h, int band, int mode, std::vector<uint8_t> &seed)
{
    // perimeter walk: top (l->r), right (t->b), bottom (r->l), left (b->t); side 0..3
    std::vector<QPoint> per;
    std::vector<uint8_t> side;
    for (int x = 0; x < w; ++x) per.push_back({x, 0}), side.push_back(0);
    for (int y = 1; y < h; ++y) per.push_back({w - 1, y}), side.push_back(1);
    for (int x = w - 2; x >= 0; --x) per.push_back({x, h - 1}), side.push_back(2);
    for (int y = h - 2; y > 0; --y) per.push_back({0, y}), side.push_back(3);
    const int n = int(per.size());
    // the pixels of the band behind a perimeter point
    auto bandPixels = [&](int t, auto fn) {
        const QPoint p = per[size_t(t)];
        const int dx = side[size_t(t)] == 1 ? -1 : side[size_t(t)] == 3 ? 1 : 0;
        const int dy = side[size_t(t)] == 0 ? 1 : side[size_t(t)] == 2 ? -1 : 0;
        for (int k = 0; k < band; ++k) {
            const int x = p.x() + dx * k, y = p.y() + dy * k;
            if (x >= 0 && y >= 0 && x < w && y < h)
                fn(y * w + x);
        }
    };
    std::vector<uint8_t> keep(size_t(n), 1);
    if (mode == BgRemoveOptions::EdgesNotBottom) {
        for (int t = 0; t < n; ++t)
            keep[size_t(t)] = side[size_t(t)] != 2;
    } else if (mode == BgRemoveOptions::EdgesAuto) {
        std::vector<float> score(size_t(n), 0);
        for (int s = 0; s < 4; ++s) {
            std::vector<int> train;
            for (int t = 0; t < n; ++t)
                if (side[size_t(t)] != s)
                    bandPixels(t, [&](int i) { train.push_back(i); });
            Gmm g;
            g.init(lab, train);
            g.refine(lab, train);
            std::vector<float> c(train.size());
            for (size_t k = 0; k < train.size(); ++k)
                c[k] = g.cost(&lab[size_t(train[k]) * 3]);
            std::nth_element(c.begin(), c.begin() + long(c.size() * 97 / 100), c.end());
            const float tau = c[c.size() * 97 / 100] + 1.5f;
            for (int t = 0; t < n; ++t) {
                if (side[size_t(t)] != s)
                    continue;
                // the whole band must fit, not just its outermost pixel
                int bad = 0, all = 0;
                bandPixels(t, [&](int i) { ++all, bad += g.cost(&lab[size_t(i) * 3]) > tau; });
                score[size_t(t)] = float(bad) / std::max(1, all);
            }
        }
        // majority over a window along the perimeter; only long unexplained runs are released
        const int win = std::max(3, n / 100);
        for (int t = 0; t < n; ++t) {
            double acc = 0;
            for (int k = -win; k <= win; ++k)
                acc += score[size_t((t + k + n) % n)];
            keep[size_t(t)] = acc / (2 * win + 1) < 0.5;
        }
        // the window blurs where a released stretch ends: grow it back out over pixels that are unexplained on
        // their own (hysteresis), then pad it a little, since a wrong background seed costs far more than a missing one
        for (int pass = 0; pass < 2; ++pass)
            for (int t0 = 0; t0 < n; ++t0) {
                const int t = pass ? n - 1 - t0 : t0;
                const int prev = pass ? (t + 1) % n : (t - 1 + n) % n;
                if (keep[size_t(t)] && !keep[size_t(prev)] && score[size_t(t)] > 0.25f)
                    keep[size_t(t)] = 0;
            }
        {
            std::vector<uint8_t> padded = keep;
            const int pad = std::max(2, win / 2);
            for (int t = 0; t < n; ++t)
                if (!keep[size_t(t)])
                    for (int k = -pad; k <= pad; ++k)
                        padded[size_t((t + k + n) % n)] = 0;
            keep.swap(padded);
        }
        // a body cut by the edge is one piece: short trusted gaps between released stretches of the same side are
        // subject pixels that happened to match the backdrop (a shadowed fold), and seeding them would cut it apart
        for (int s = 0; s < 4; ++s) {
            int first = -1, last = -1, len = 0;
            for (int t = 0; t < n; ++t)
                if (side[size_t(t)] == s) {
                    ++len;
                    if (!keep[size_t(t)]) {
                        if (first < 0) first = t;
                        last = t;
                    }
                }
            if (first < 0)
                continue;
            for (int t = first; t <= last;) {
                if (!keep[size_t(t)]) {
                    ++t;
                    continue;
                }
                int e = t;
                while (e <= last && keep[size_t(e)]) ++e;
                if (e - t < len / 4)
                    for (int k = t; k < e; ++k) keep[size_t(k)] = 0;
                t = e;
            }
        }
        // keep at least half of the border as background, or the colour model has nothing to learn from
        int kept = 0;
        for (uint8_t k : keep) kept += k;
        if (kept < n / 2)
            std::fill(keep.begin(), keep.end(), 1);
    }
    for (int t = 0; t < n; ++t)
        if (keep[size_t(t)])
            bandPixels(t, [&](int i) { seed[size_t(i)] = 1; });
}

void boxMean(const float *in, float *out, int w, int h, int r);

// Background anchors. Each one floods the region it sits in (stopping at edges and where the colour drifts too
// far from the anchor's) and seeds it as background, which is what removes a pocket of backdrop the subject
// encloses. Together they define a background colour field (inverse-distance interpolation of their colours) whose
// fit is offered as an alternative background cost near them, so a glow, shadow or gradient the image border
// never showed is still recognised as background there, and nowhere else.
void applyAnchors(Analysis &an, const QVector<QPointF> &anchors)
{
    const int w = an.w, h = an.h;
    const size_t N = size_t(w) * h;
    if (anchors.isEmpty())
        return;
    // flood on a lightly smoothed copy, with tolerances scaled to the image's own pixel noise
    std::vector<float> lab(N * 3);
    for (int k = 0; k < 3; ++k) {
        std::vector<float> ch(N);
        for (size_t i = 0; i < N; ++i) ch[i] = an.lab[i * 3 + k];
        boxMean(ch.data(), ch.data(), w, h, 1);
        for (size_t i = 0; i < N; ++i) lab[i * 3 + k] = ch[i];
    }
    auto d2 = [&](const float *a, const float *b) {
        return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]);
    };
    std::vector<float> steps;
    for (int y = 0; y < h; y += 2)
        for (int x = 0; x + 1 < w; x += 2)
            steps.push_back(d2(&lab[(size_t(y) * w + x) * 3], &lab[(size_t(y) * w + x + 1) * 3]));
    float noise = 0;
    if (!steps.empty()) {
        std::nth_element(steps.begin(), steps.begin() + long(steps.size() / 2), steps.end());
        noise = std::sqrt(steps[steps.size() / 2]);
    }
    const float stepTol = std::max(3.0f, 2.0f * noise), driftTol = std::max(12.0f, 4.0f * noise);
    // an anchor acts around itself: its flood stays within this radius
    const int floodReach = std::max(8, std::max(w, h) / 4);

    // the colour field is interpolated between the anchors and the trusted background around the image, so the
    // in-between of a bright anchor and a dark border reads as the gradient it is
    struct P { float x, y, c[3]; };
    std::vector<P> pts;
    const int grid = std::max(4, std::max(w, h) / 40);
    for (int y = 0; y < h; y += grid)
        for (int x = 0; x < w; x += grid)
            if (an.seedBg[size_t(y) * w + x]) {
                const float *c = &lab[(size_t(y) * w + x) * 3];
                pts.push_back({float(x), float(y), {c[0], c[1], c[2]}});
            }
    std::vector<QPoint> user;
    std::vector<uint8_t> seen(N, 0);
    std::vector<int> stack;
    for (const QPointF &pt : anchors) {
        const int ax = int(pt.x() * w / an.W), ay = int(pt.y() * h / an.H);
        if (ax < 0 || ay < 0 || ax >= w || ay >= h)
            continue;
        user.push_back({ax, ay});
        const size_t s0 = size_t(ay) * w + ax;
        const float *ac = &lab[s0 * 3];
        pts.push_back({float(ax), float(ay), {ac[0], ac[1], ac[2]}});
        // flood: small steps between neighbours (no crossing an edge), bounded drift from the anchor's colour
        std::fill(seen.begin(), seen.end(), 0);
        seen[s0] = 1;
        stack.assign(1, int(s0));
        int x0 = ax, x1 = ax, y0 = ay, y1 = ay;
        while (!stack.empty()) {
            const int p = stack.back();
            stack.pop_back();
            const int px = p % w, py = p / w;
            x0 = std::min(x0, px), x1 = std::max(x1, px), y0 = std::min(y0, py), y1 = std::max(y1, py);
            const int nb[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
            for (const auto &d : nb) {
                const int qx = px + d[0], qy = py + d[1];
                if (qx < 0 || qy < 0 || qx >= w || qy >= h)
                    continue;
                const size_t q = size_t(qy) * w + qx;
                if (seen[q] || (qx - ax) * (qx - ax) + (qy - ay) * (qy - ay) > floodReach * floodReach)
                    continue;
                const float *cq = &lab[q * 3];
                if (d2(cq, &lab[size_t(p) * 3]) < stepTol * stepTol && d2(cq, ac) < driftTol * driftTol) {
                    seen[q] = 1;
                    stack.push_back(int(q));
                }
            }
        }
        // seed the flood minus a 2 px rim: where it meets the subject the edge is soft, and the cut (not the flood)
        // must decide which side those pixels fall on
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                if (!seen[size_t(y) * w + x])
                    continue;
                bool inner = true;
                for (int dy = -2; dy <= 2 && inner; ++dy)
                    for (int dx = -2; dx <= 2 && inner; ++dx) {
                        const int qx = x + dx, qy = y + dy;
                        inner = qx < 0 || qy < 0 || qx >= w || qy >= h || seen[size_t(qy) * w + qx];
                    }
                if (inner)
                    an.seedBg[size_t(y) * w + x] = 1;
            }
        // the anchor itself is certain even on texture the flood cannot cross
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx) {
                const int x = ax + dx, y = ay + dy;
                if (x >= 0 && y >= 0 && x < w && y < h && dx * dx + dy * dy <= 5)
                    an.seedBg[size_t(y) * w + x] = 1;
            }
    }
    if (user.empty())
        return;
    an.localBg.resize(N);
    const float reach = 0.18f * float(std::max(w, h)), sigma2 = std::max(6.0f, 2.0f * noise) * std::max(6.0f, 2.0f * noise);
    const float norm = 1.5f * std::log(2.0f * float(M_PI) * sigma2);
    parallelRows(0, h - 1, [&](int y) {
        for (int x = 0; x < w; ++x) {
            double ws = 0, c[3] = {0, 0, 0};
            for (const P &a : pts) {
                const double dd = (x - a.x) * (x - a.x) + (y - a.y) * (y - a.y) + 1.0;
                const double wt = 1.0 / (dd * std::sqrt(dd)); // 1/d^3: local
                ws += wt;
                for (int k = 0; k < 3; ++k) c[k] += wt * a.c[k];
            }
            double dmin = 1e30;
            for (const QPoint &u : user)
                dmin = std::min(dmin, double((x - u.x()) * (x - u.x()) + (y - u.y()) * (y - u.y())));
            const size_t i = size_t(y) * w + x;
            float e = 0;
            for (int k = 0; k < 3; ++k) {
                const float dk = an.lab[i * 3 + k] - float(c[k] / ws);
                e += dk * dk;
            }
            // trusted near the user's anchors, fading out with distance from them
            const float fade = std::clamp(1.0f - float(std::sqrt(dmin)) / reach, 0.0f, 1.0f);
            an.localBg[i] = 0.5f * e / sigma2 + norm + (1.0f - fade) * 25.0f;
        }
    });
}

void analyse(Analysis &an, const QImage &src, const QImage &hint, int edges, const QVector<QPointF> &anchors)
{
    const int W = src.width(), H = src.height();
    const double s = std::min(1.0, double(kWorkSize) / std::max(W, H));
    const int w = std::max(1, int(std::lround(W * s))), h = std::max(1, int(std::lround(H * s)));
    const QImage small = src.convertToFormat(QImage::Format_ARGB32_Premultiplied)
                             .scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                             .convertToFormat(QImage::Format_ARGB32);
    QImage hintSmall;
    if (!hint.isNull()) {
        // the mask's bytes are its coverage: read them as grey (a format conversion of Alpha8 would give black)
        const QImage a8 = hint.format() == QImage::Format_Alpha8 || hint.format() == QImage::Format_Grayscale8
                              ? hint
                              : hint.convertToFormat(QImage::Format_Alpha8);
        QImage grey(a8.size(), QImage::Format_Grayscale8);
        for (int y = 0; y < a8.height(); ++y)
            std::memcpy(grey.scanLine(y), a8.constScanLine(y), size_t(a8.width()));
        hintSmall = grey.scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }

    quint64 key = 1469598103934665603ull;
    for (int y = 0; y < h; ++y)
        key = hashBytes(key, small.constScanLine(y), size_t(w) * 4);
    for (int y = 0; !hintSmall.isNull() && y < h; ++y)
        key = hashBytes(key, hintSmall.constScanLine(y), size_t(w));
    key = hashBytes(key, reinterpret_cast<const uchar *>(&edges), sizeof edges);
    for (const QPointF &pt : anchors) {
        const double xy[2] = {pt.x(), pt.y()};
        key = hashBytes(key, reinterpret_cast<const uchar *>(xy), sizeof xy);
    }
    key ^= quint64(W) << 40 ^ quint64(H) << 20;
    if (key == an.key && an.w == w && an.h == h)
        return;

    an = Analysis();
    an.key = key;
    an.W = W, an.H = H, an.w = w, an.h = h;
    const size_t N = size_t(w) * h;
    an.lab.resize(N * 3);
    an.rgb.resize(N * 3);
    an.seedBg.assign(N, 0);
    parallelRows(0, h - 1, [&](int y) {
        const QRgb *row = reinterpret_cast<const QRgb *>(small.constScanLine(y));
        for (int x = 0; x < w; ++x) {
            float *c = &an.rgb[(size_t(y) * w + x) * 3];
            c[0] = qRed(row[x]) / 255.0f, c[1] = qGreen(row[x]) / 255.0f, c[2] = qBlue(row[x]) / 255.0f;
            rgbToLab(qRed(row[x]), qGreen(row[x]), qBlue(row[x]), &an.lab[(size_t(y) * w + x) * 3]);
            if (qAlpha(row[x]) < 128)
                an.seedBg[size_t(y) * w + x] = 1;
        }
    });
    const int band = std::max(2, int(std::lround(std::max(w, h) * 0.008)));
    if (!hintSmall.isNull()) {
        for (int y = 0; y < h; ++y) {
            const uchar *m = hintSmall.constScanLine(y);
            for (int x = 0; x < w; ++x)
                if (m[x] < 128)
                    an.seedBg[size_t(y) * w + x] = 1;
        }
    } else {
        trustedBorder(an.lab, w, h, band, edges, an.seedBg);
    }
    applyAnchors(an, anchors);

    // smoothness: contrast-sensitive Potts weights (GrabCut), beta from the mean neighbour contrast
    auto diff2 = [&](size_t i, size_t j) {
        const float *a = &an.lab[i * 3], *b = &an.lab[j * 3];
        return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]);
    };
    double sum = 0;
    size_t cnt = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * w + x;
            if (x + 1 < w) sum += diff2(i, i + 1), ++cnt;
            if (y + 1 < h) sum += diff2(i, i + w), ++cnt;
        }
    const double beta = cnt && sum > 0 ? 1.0 / (2.0 * sum / cnt) : 0;
    an.wE.assign(N, 0), an.wS.assign(N, 0), an.wSE.assign(N, 0), an.wSW.assign(N, 0);
    const float diag = kSmooth / float(M_SQRT2);
    parallelRows(0, h - 1, [&](int y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * w + x;
            if (x + 1 < w) an.wE[i] = kSmooth * float(std::exp(-beta * diff2(i, i + 1)));
            if (y + 1 < h) an.wS[i] = kSmooth * float(std::exp(-beta * diff2(i, i + w)));
            if (x + 1 < w && y + 1 < h) an.wSE[i] = diag * float(std::exp(-beta * diff2(i, i + w + 1)));
            if (x > 0 && y + 1 < h) an.wSW[i] = diag * float(std::exp(-beta * diff2(i, i + w - 1)));
        }
    });

    // iterated graph cut: start with "everything not seeded is subject", refit both colour models to the cut
    std::vector<uint8_t> fg(N);
    for (size_t i = 0; i < N; ++i)
        fg[i] = !an.seedBg[i];
    Gmm gf, gb;
    an.dfg.assign(N, 0), an.dbg.assign(N, 0);
    for (int iter = 0; iter < 5; ++iter) {
        std::vector<int> fi, bi;
        fi.reserve(N), bi.reserve(N);
        for (size_t i = 0; i < N; ++i)
            (fg[i] ? fi : bi).push_back(int(i));
        if (iter == 0) {
            gf.init(an.lab, fi);
            gb.init(an.lab, bi);
        } else {
            gf.refine(an.lab, fi);
            gb.refine(an.lab, bi);
        }
        parallelRows(0, h - 1, [&](int y) {
            for (int x = 0; x < w; ++x) {
                const size_t i = size_t(y) * w + x;
                an.dfg[i] = gf.cost(&an.lab[i * 3]);
                an.dbg[i] = gb.cost(&an.lab[i * 3]);
                if (!an.localBg.empty())
                    an.dbg[i] = std::min(an.dbg[i], an.localBg[i]);
            }
        });
        if (iter == 4)
            break;
        MaxFlow g(int(N), N * 8);
        for (size_t i = 0; i < N; ++i) {
            if (an.seedBg[i])
                g.addTerminal(int(i), 0, 1e9f);
            else
                g.addTerminal(int(i), an.dbg[i], an.dfg[i]);
        }
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const int i = y * w + x;
                if (an.wE[size_t(i)] > 0) g.addEdge(i, i + 1, an.wE[size_t(i)], an.wE[size_t(i)]);
                if (an.wS[size_t(i)] > 0) g.addEdge(i, i + w, an.wS[size_t(i)], an.wS[size_t(i)]);
                if (an.wSE[size_t(i)] > 0) g.addEdge(i, i + w + 1, an.wSE[size_t(i)], an.wSE[size_t(i)]);
                if (an.wSW[size_t(i)] > 0) g.addEdge(i, i + w - 1, an.wSW[size_t(i)], an.wSW[size_t(i)]);
            }
        g.solve();
        size_t changed = 0;
        for (size_t i = 0; i < N; ++i) {
            const uint8_t v = an.seedBg[i] ? 0 : uint8_t(g.isSource(int(i)));
            changed += v != fg[i];
            fg[i] = v;
        }
        if (changed < N / 2000)
            iter = 3; // converged: one more model fit, then stop
    }
}

// final cut at the user's threshold, cleaned of specks and pinholes
std::vector<uint8_t> cutAtThreshold(const Analysis &an, const BgRemoveOptions &o)
{
    const int w = an.w, h = an.h;
    const size_t N = size_t(w) * h;
    // threshold 50 is the neutral cut; each side shifts the likelihood ratio by up to 8 nats per pixel
    const float bias = float((o.threshold - 50.0) / 50.0 * 8.0);
    MaxFlow g(int(N), N * 8);
    for (size_t i = 0; i < N; ++i) {
        if (an.seedBg[i])
            g.addTerminal(int(i), 0, 1e9f);
        else
            g.addTerminal(int(i), an.dbg[i], an.dfg[i] + bias);
    }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int i = y * w + x;
            if (an.wE[size_t(i)] > 0) g.addEdge(i, i + 1, an.wE[size_t(i)], an.wE[size_t(i)]);
            if (an.wS[size_t(i)] > 0) g.addEdge(i, i + w, an.wS[size_t(i)], an.wS[size_t(i)]);
            if (an.wSE[size_t(i)] > 0) g.addEdge(i, i + w + 1, an.wSE[size_t(i)], an.wSE[size_t(i)]);
            if (an.wSW[size_t(i)] > 0) g.addEdge(i, i + w - 1, an.wSW[size_t(i)], an.wSW[size_t(i)]);
        }
    g.solve();
    std::vector<uint8_t> fg(N);
    for (size_t i = 0; i < N; ++i)
        fg[i] = !an.seedBg[i] && g.isSource(int(i));

    // connected components (8-neighbourhood) of one label
    auto components = [&](uint8_t label, std::vector<int> &id, std::vector<int> &area) {
        id.assign(N, -1);
        area.clear();
        std::vector<int> stack;
        for (size_t s = 0; s < N; ++s) {
            if (fg[s] != label || id[s] >= 0)
                continue;
            const int c = int(area.size());
            area.push_back(0);
            stack.push_back(int(s));
            id[s] = c;
            while (!stack.empty()) {
                const int p = stack.back();
                stack.pop_back();
                ++area[size_t(c)];
                const int px = p % w, py = p / w;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int qx = px + dx, qy = py + dy;
                        if ((dx || dy) && qx >= 0 && qy >= 0 && qx < w && qy < h) {
                            const size_t q = size_t(qy) * w + qx;
                            if (fg[q] == label && id[q] < 0) {
                                id[q] = c;
                                stack.push_back(int(q));
                            }
                        }
                    }
            }
        }
    };
    std::vector<int> id, area;
    // holes first: small background islands enclosed by the subject (dark line art, pupils, shadows) are part of
    // it; a real gap (between an arm and the body) is larger and stays open. Filling them before the speck pass
    // also keeps features that line art fences in (eye whites) attached to the subject.
    components(0, id, area);
    const int hole = std::max(4, int(N * 3 / 1000));
    std::vector<uint8_t> seeded(area.size(), 0);
    for (size_t i = 0; i < N; ++i)
        if (!fg[i] && an.seedBg[i])
            seeded[size_t(id[i])] = 1;
    for (size_t i = 0; i < N; ++i)
        if (!fg[i] && !seeded[size_t(id[i])] && area[size_t(id[i])] < hole)
            fg[i] = 1;
    if (o.specks > 0) {
        components(1, id, area);
        const int largest = area.empty() ? 0 : *std::max_element(area.begin(), area.end());
        const double minArea = largest * o.specks / 100.0;
        for (size_t i = 0; i < N; ++i)
            if (fg[i] && area[size_t(id[i])] < minArea)
                fg[i] = 0;
    }
    return fg;
}

// mean over a (2r+1)^2 window, truncated at the image edges
void boxMean(const float *in, float *out, int w, int h, int r)
{
    std::vector<float> tmp(size_t(w) * h);
    parallelRows(0, h - 1, [&](int y) {
        const float *s = in + size_t(y) * w;
        float *o = &tmp[size_t(y) * w];
        double acc = 0;
        int lo = 0, hi = -1;
        for (int x = 0; x < w; ++x) {
            while (hi < std::min(w - 1, x + r)) acc += s[++hi];
            while (lo < x - r) acc -= s[lo++];
            o[x] = float(acc / (hi - lo + 1));
        }
    });
    parallelRows(0, w - 1, [&](int x) {
        double acc = 0;
        int lo = 0, hi = -1;
        for (int y = 0; y < h; ++y) {
            while (hi < std::min(h - 1, y + r)) acc += tmp[size_t(++hi) * w + x];
            while (lo < y - r) acc -= tmp[size_t(lo++) * w + x];
            out[size_t(y) * w + x] = float(acc / (hi - lo + 1));
        }
    });
}

// He et al. colour guided filter: p filtered so its edges follow the edges of the RGB guide
std::vector<float> guidedFilter(const std::vector<float> &I, const std::vector<float> &p, int w, int h, int r, float eps)
{
    const size_t N = size_t(w) * h;
    std::vector<float> ch[13];
    for (auto &c : ch) c.resize(N);
    // inputs: R G B, p, RR RG RB GG GB BB, Rp Gp Bp
    parallelRows(0, h - 1, [&](int y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * w + x;
            const float R = I[i * 3], G = I[i * 3 + 1], B = I[i * 3 + 2], P = p[i];
            ch[0][i] = R, ch[1][i] = G, ch[2][i] = B, ch[3][i] = P;
            ch[4][i] = R * R, ch[5][i] = R * G, ch[6][i] = R * B, ch[7][i] = G * G, ch[8][i] = G * B, ch[9][i] = B * B;
            ch[10][i] = R * P, ch[11][i] = G * P, ch[12][i] = B * P;
        }
    });
    for (auto &c : ch) boxMean(c.data(), c.data(), w, h, r);
    std::vector<float> A[4];
    for (auto &c : A) c.resize(N);
    parallelRows(0, h - 1, [&](int y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * w + x;
            const double mR = ch[0][i], mG = ch[1][i], mB = ch[2][i], mP = ch[3][i];
            const double rr = ch[4][i] - mR * mR + eps, rg = ch[5][i] - mR * mG, rb = ch[6][i] - mR * mB;
            const double gg = ch[7][i] - mG * mG + eps, gb = ch[8][i] - mG * mB, bb = ch[9][i] - mB * mB + eps;
            const double cR = ch[10][i] - mR * mP, cG = ch[11][i] - mG * mP, cB = ch[12][i] - mB * mP;
            const double i00 = gg * bb - gb * gb, i01 = gb * rb - rg * bb, i02 = rg * gb - gg * rb;
            const double i11 = rr * bb - rb * rb, i12 = rb * rg - rr * gb, i22 = rr * gg - rg * rg;
            const double det = rr * i00 + rg * i01 + rb * i02;
            const double aR = (i00 * cR + i01 * cG + i02 * cB) / det;
            const double aG = (i01 * cR + i11 * cG + i12 * cB) / det;
            const double aB = (i02 * cR + i12 * cG + i22 * cB) / det;
            A[0][i] = float(aR), A[1][i] = float(aG), A[2][i] = float(aB);
            A[3][i] = float(mP - aR * mR - aG * mG - aB * mB);
        }
    });
    for (auto &c : A) boxMean(c.data(), c.data(), w, h, r);
    std::vector<float> q(N);
    parallelRows(0, h - 1, [&](int y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * w + x;
            q[i] = A[0][i] * I[i * 3] + A[1][i] * I[i * 3 + 1] + A[2][i] * I[i * 3 + 2] + A[3][i];
        }
    });
    return q;
}


std::mutex g_cacheMutex;
Analysis g_cache;

// what the full-resolution stage needs from the working-resolution cut
struct Cut {
    int w = 0, h = 0;
    std::vector<uint8_t> fg;
    std::vector<float> bgCol, fgCol; // local background / subject colour (RGB 0..1, 3 per pixel)
};

// bilinear sample of a working-resolution field at the centre of full-resolution pixel (x, y)
struct Upsampler {
    int w, h;
    double sx, sy;
    Upsampler(int w, int h, int W, int H) : w(w), h(h), sx(double(w) / W), sy(double(h) / H) {}
    template <typename T>
    void sample(const T *f, int ch, int x, int y, float *out) const
    {
        const double fx = std::clamp((x + 0.5) * sx - 0.5, 0.0, double(w - 1));
        const double fy = std::clamp((y + 0.5) * sy - 0.5, 0.0, double(h - 1));
        const int x0 = int(fx), y0 = int(fy), x1 = std::min(w - 1, x0 + 1), y1 = std::min(h - 1, y0 + 1);
        const double tx = fx - x0, ty = fy - y0;
        for (int c = 0; c < ch; ++c) {
            const double v = (f[(size_t(y0) * w + x0) * ch + c] * (1 - tx) + f[(size_t(y0) * w + x1) * ch + c] * tx) * (1 - ty) +
                             (f[(size_t(y1) * w + x0) * ch + c] * (1 - tx) + f[(size_t(y1) * w + x1) * ch + c] * tx) * ty;
            out[c] = float(v);
        }
    }
};

// mean colour of the nearby pixels that are surely `label` (their whole 3x3 neighbourhood agrees), with a wider
// fallback where none are close
std::vector<float> localColour(const Analysis &an, const std::vector<uint8_t> &fg, uint8_t label, int r)
{
    const int w = an.w, h = an.h;
    const size_t N = size_t(w) * h;
    std::vector<float> wt(N), c[3], wideW, wide[3];
    for (auto &v : c) v.resize(N);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            bool sure = true;
            for (int dy = -1; dy <= 1 && sure; ++dy)
                for (int dx = -1; dx <= 1 && sure; ++dx) {
                    const int qx = std::clamp(x + dx, 0, w - 1), qy = std::clamp(y + dy, 0, h - 1);
                    sure = fg[size_t(qy) * w + qx] == label;
                }
            const size_t i = size_t(y) * w + x;
            wt[i] = sure ? 1.0f : 0.0f;
            for (int k = 0; k < 3; ++k) c[k][i] = an.rgb[i * 3 + k] * wt[i];
        }
    wideW = wt;
    for (int k = 0; k < 3; ++k) wide[k] = c[k];
    boxMean(wt.data(), wt.data(), w, h, r);
    boxMean(wideW.data(), wideW.data(), w, h, r * 5);
    for (int k = 0; k < 3; ++k) {
        boxMean(c[k].data(), c[k].data(), w, h, r);
        boxMean(wide[k].data(), wide[k].data(), w, h, r * 5);
    }
    std::vector<float> out(N * 3);
    for (size_t i = 0; i < N; ++i)
        for (int k = 0; k < 3; ++k)
            out[i * 3 + k] = wt[i] > 1e-4f ? c[k][i] / wt[i] : wideW[i] > 1e-4f ? wide[k][i] / wideW[i] : an.rgb[i * 3 + k];
    return out;
}

// full-resolution soft alpha (0..1): the working-resolution cut, upsampled, with its edge snapped to the colour
// edges of the full-resolution image by a guided filter. Done in horizontal strips (with enough overlap to be exact)
// so a large photo never needs more than a few full-width float planes; strips without an edge are skipped.
std::vector<float> softAlpha(const std::vector<uint8_t> &fg, int w, int h, const QImage &src, const BgRemoveOptions &o)
{
    const int W = src.width(), H = src.height();
    std::vector<float> alpha(size_t(W) * H);
    const Upsampler up(w, h, W, H);
    const int r = int(std::ceil(double(W) / w)) + o.softness;
    // softness 0 keeps a crisp (still antialiased) edge, larger values let the filtered ramp through
    const float contrast = 1.0f + 4.0f / float(o.softness + 1);
    auto finish = [&](float v) {
        v = std::clamp((v - 0.5f) * contrast + 0.5f, 0.0f, 1.0f);
        return v < 0.02f ? 0.0f : v > 0.98f ? 1.0f : v;
    };
    const int margin = 2 * r + 2;
    const int strip = std::max(32, 512 * 1024 / std::max(1, W));
    for (int y0 = 0; y0 < H; y0 += strip) {
        const int y1 = std::min(H, y0 + strip), e0 = std::max(0, y0 - margin), e1 = std::min(H, y1 + margin), sh = e1 - e0;
        std::vector<float> p(size_t(W) * sh);
        parallelRows(0, sh - 1, [&](int yy) {
            for (int x = 0; x < W; ++x)
                up.sample(fg.data(), 1, x, e0 + yy, &p[size_t(yy) * W + x]);
        });
        const auto mm = std::minmax_element(p.begin(), p.end());
        if (*mm.first >= 1.0f || *mm.second <= 0.0f) {
            std::fill(alpha.begin() + long(size_t(y0) * W), alpha.begin() + long(size_t(y1) * W), *mm.first >= 1.0f ? 1.0f : 0.0f);
            continue;
        }
        std::vector<float> I(size_t(W) * sh * 3);
        parallelRows(0, sh - 1, [&](int yy) {
            const QRgb *row = reinterpret_cast<const QRgb *>(src.constScanLine(e0 + yy));
            for (int x = 0; x < W; ++x) {
                float *c = &I[(size_t(yy) * W + x) * 3];
                c[0] = qRed(row[x]) / 255.0f, c[1] = qGreen(row[x]) / 255.0f, c[2] = qBlue(row[x]) / 255.0f;
            }
        });
        const std::vector<float> q = guidedFilter(I, p, W, sh, r, 1e-3f);
        for (int y = y0; y < y1; ++y)
            for (int x = 0; x < W; ++x)
                alpha[size_t(y) * W + x] = finish(q[size_t(y - e0) * W + x]);
    }
    return alpha;
}

void computeAlpha(const QImage &src, const QImage &hint, const BgRemoveOptions &o, std::vector<float> &alpha, Cut &cut)
{
    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        analyse(g_cache, src, hint, o.edges, o.anchors);
        cut.fg = cutAtThreshold(g_cache, o);
        cut.w = g_cache.w, cut.h = g_cache.h;
        if (o.decontaminate && o.view == BgRemoveOptions::Result) {
            const int rw = 2 + int(o.softness * double(cut.w) / std::max(1, src.width()));
            cut.bgCol = localColour(g_cache, cut.fg, 0, rw);
            cut.fgCol = localColour(g_cache, cut.fg, 1, rw);
        }
    }
    alpha = softAlpha(cut.fg, cut.w, cut.h, src, o);
    const int W = src.width();
    parallelRows(0, src.height() - 1, [&](int y) {
        const QRgb *row = reinterpret_cast<const QRgb *>(src.constScanLine(y));
        for (int x = 0; x < W; ++x)
            alpha[size_t(y) * W + x] *= qAlpha(row[x]) / 255.0f;
    });
}

} // namespace

QImage backgroundRemovalAlpha(const QImage &src0, const QImage &hint, const BgRemoveOptions &o)
{
    const QImage src = src0.convertToFormat(QImage::Format_ARGB32);
    QImage out(src.size(), QImage::Format_Alpha8);
    if (src.isNull())
        return out;
    std::vector<float> alpha;
    Cut cut;
    BgRemoveOptions mo = o;
    mo.view = BgRemoveOptions::Mask; // no colour work needed
    computeAlpha(src, hint, mo, alpha, cut);
    for (int y = 0; y < src.height(); ++y) {
        uchar *d = out.scanLine(y);
        for (int x = 0; x < src.width(); ++x)
            d[x] = uchar(std::lround(alpha[size_t(y) * src.width() + x] * 255));
    }
    return out;
}

void removeBackground(const QImage &src0, QImage &dst, const QImage &hint, const BgRemoveOptions &o)
{
    const QImage src = src0.convertToFormat(QImage::Format_ARGB32);
    const int W = src.width(), H = src.height();
    if (W == 0 || H == 0)
        return;
    std::vector<float> alpha;
    Cut cut;
    computeAlpha(src, hint, o, alpha, cut);
    if (dst.size() != src.size() || dst.format() != QImage::Format_ARGB32)
        dst = QImage(src.size(), QImage::Format_ARGB32);

    if (o.view == BgRemoveOptions::Mask) {
        parallelRows(0, H - 1, [&](int y) {
            QRgb *d = reinterpret_cast<QRgb *>(dst.scanLine(y));
            for (int x = 0; x < W; ++x) {
                const int v = int(std::lround(alpha[size_t(y) * W + x] * 255));
                d[x] = qRgb(v, v, v);
            }
        });
        return;
    }
    if (o.view == BgRemoveOptions::Overlay) {
        // the part that will be removed is dimmed and washed in blue, the kept subject is untouched
        parallelRows(0, H - 1, [&](int y) {
            const QRgb *s = reinterpret_cast<const QRgb *>(src.constScanLine(y));
            QRgb *d = reinterpret_cast<QRgb *>(dst.scanLine(y));
            for (int x = 0; x < W; ++x) {
                if (qAlpha(s[x]) == 0) {
                    d[x] = s[x];
                    continue;
                }
                const float a = qAlpha(s[x]) ? std::min(1.0f, alpha[size_t(y) * W + x] * 255.0f / qAlpha(s[x])) : 0.0f;
                const float t = 1.0f - a, r = qRed(s[x]), g = qGreen(s[x]), b = qBlue(s[x]);
                const float lum = 0.3f * r + 0.59f * g + 0.11f * b;
                auto mix = [&](float c, float tint) { return int(std::lround(c * a + (lum * 0.4f + tint * 0.6f) * t)); };
                d[x] = qRgba(mix(r, 40), mix(g, 110), mix(b, 255), qAlpha(s[x]));
            }
        });
        return;
    }

    const bool decon = o.decontaminate && !cut.bgCol.empty();
    const Upsampler up(cut.w, cut.h, W, H);
    parallelRows(0, H - 1, [&](int y) {
        const QRgb *s = reinterpret_cast<const QRgb *>(src.constScanLine(y));
        QRgb *d = reinterpret_cast<QRgb *>(dst.scanLine(y));
        for (int x = 0; x < W; ++x) {
            const float a = alpha[size_t(y) * W + x];
            const int a8 = int(std::lround(a * 255));
            if (a8 == 0) {
                d[x] = qRgba(0, 0, 0, 0);
                continue;
            }
            const float sa = qAlpha(s[x]) / 255.0f;
            if (!decon || a >= sa) { // fully kept (as far as the source alpha goes): colour untouched
                d[x] = qRgba(qRed(s[x]), qGreen(s[x]), qBlue(s[x]), a8);
                continue;
            }
            // a soft edge pixel mixes subject F and background B: I = a F + (1 - a) B. Solve for F with the local
            // background colour; where a is small that solution is noise, so lean on the nearby subject colour.
            const float k = a / std::max(sa, 1e-3f);
            float B[3], Fl[3];
            up.sample(cut.bgCol.data(), 3, x, y, B);
            up.sample(cut.fgCol.data(), 3, x, y, Fl);
            const float I[3] = {qRed(s[x]) / 255.0f, qGreen(s[x]) / 255.0f, qBlue(s[x]) / 255.0f};
            const float trust = std::clamp((k - 0.1f) / 0.4f, 0.0f, 1.0f);
            int out[3];
            for (int c = 0; c < 3; ++c) {
                const float solved = std::clamp((I[c] - (1 - k) * B[c]) / k, 0.0f, 1.0f);
                out[c] = int(std::lround((solved * trust + Fl[c] * (1 - trust)) * 255));
            }
            d[x] = qRgba(out[0], out[1], out[2], a8);
        }
    });
}
