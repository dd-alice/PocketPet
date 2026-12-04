#include "face.h"
#include <math.h>
#include <stdbool.h>
#include <string.h>

/* Two passes. face_draw() turns the face into a list of polygons (once a frame, all the trigonometry there);
   frame_rows() fills them row by row, on one core or two. A shape is any number of contours wound the same way, so
   overlapping ones simply merge; an op may be clipped by another shape (a pupil by its eye). */

#define MAX_W 512
#ifndef FACE_HOT
#define FACE_HOT /* the firmware puts the per-pixel code in internal RAM (IRAM) */
#endif
#define MAX_EDGES 4000
#define MAX_OPS 96
#define MAX_HITS 64
#define SUB 4 /* sample lines per pixel row */

typedef struct { float y0, y1, x0, k; int dir; } edge_t; /* crosses rows y0..y1; x = x0 + k * (y - y0) */
typedef struct { int e0, e1; face_rect_t r; } shape_t;
typedef struct { shape_t s; int clip; uint16_t color; } op_t; /* clip: the op whose shape bounds this one, -1 none */

static struct {
    edge_t edge[MAX_EDGES];
    op_t op[MAX_OPS];
    int edges, ops, w, h;
} L;

/* ---------- building shapes ---------- */

typedef struct { float x, y; } pt;
typedef struct { float ox, oy, c, s, kx, ky; } pen_t; /* local units -> screen: scale, rotate, move */
static pen_t pen(float ox, float oy, float roll, float kx, float ky) { return (pen_t){ox, oy, cosf(roll), sinf(roll), kx, ky}; }
static pt tr(const pen_t *p, float x, float y)
{
    x *= p->kx, y *= p->ky;
    return (pt){p->ox + x * p->c - y * p->s, p->oy + x * p->s + y * p->c};
}

#define MAX_PTS 128
static struct { pt p[MAX_PTS]; int n; } C; /* the contour being drawn, screen px */
static void add(const pen_t *p, float x, float y) { if (C.n < MAX_PTS) C.p[C.n++] = tr(p, x, y); }

static int begin(uint16_t color, int clip)
{
    if (L.ops >= MAX_OPS) return -1;
    L.op[L.ops] = (op_t){{L.edges, L.edges, {10000, 10000, -10000, -10000}}, clip, color};
    return L.ops++;
}

static void close_contour(int op)
{
    int n = C.n;
    C.n = 0;
    if (op < 0 || n < 3) return;
    float area = 0;
    for (int i = 0; i < n; i++) area += C.p[i].x * C.p[(i + 1) % n].y - C.p[(i + 1) % n].x * C.p[i].y;
    shape_t *s = &L.op[op].s;
    for (int i = 0; i < n; i++) {
        pt a = C.p[i], b = C.p[(i + 1) % n];
        s->r.x1 = (int)fminf((float)s->r.x1, floorf(a.x)), s->r.x2 = (int)fmaxf((float)s->r.x2, ceilf(a.x));
        s->r.y1 = (int)fminf((float)s->r.y1, floorf(a.y)), s->r.y2 = (int)fmaxf((float)s->r.y2, ceilf(a.y));
        if (a.y == b.y || L.edges >= MAX_EDGES) continue;
        int dir = (b.y > a.y) == (area > 0) ? 1 : -1; /* every contour winds the same way */
        if (a.y > b.y) { pt t = a; a = b, b = t; }
        L.edge[L.edges++] = (edge_t){a.y, b.y, a.x, (b.x - a.x) / (b.y - a.y), dir};
    }
    s->e1 = L.edges;
}

static void ellipse(int op, const pen_t *p, float x, float y, float rx, float ry)
{
    int n = (int)fminf(48, 12 + fmaxf(rx, ry) * fmaxf(p->kx, p->ky) * 0.4f);
    for (int i = 0; i < n; i++) {
        float a = i * 6.2831853f / n;
        add(p, x + rx * cosf(a), y + ry * sinf(a));
    }
    close_contour(op);
}

static void polygon(int op, const pen_t *p, const float (*q)[2], int n)
{
    for (int i = 0; i < n; i++) add(p, q[i][0], q[i][1]);
    close_contour(op);
}

/* a line of width wd through the points, round at the ends and the joints */
static void stroke(int op, const pen_t *p, const float (*q)[2], int n, float wd)
{
    for (int i = 0; i + 1 < n; i++) {
        float dx = q[i + 1][0] - q[i][0], dy = q[i + 1][1] - q[i][1], l = sqrtf(dx * dx + dy * dy);
        if (l < 1e-3f) continue;
        float nx = -dy / l * wd * 0.5f, ny = dx / l * wd * 0.5f;
        add(p, q[i][0] + nx, q[i][1] + ny), add(p, q[i + 1][0] + nx, q[i + 1][1] + ny);
        add(p, q[i + 1][0] - nx, q[i + 1][1] - ny), add(p, q[i][0] - nx, q[i][1] - ny);
        close_contour(op);
    }
    for (int i = 0; i < n; i++) ellipse(op, p, q[i][0], q[i][1], wd * 0.5f, wd * 0.5f);
}

static void line(int op, const pen_t *p, float x0, float y0, float x1, float y1, float wd)
{
    float q[2][2] = {{x0, y0}, {x1, y1}};
    stroke(op, p, q, 2, wd);
}

static void arc(int op, const pen_t *p, float cx, float cy, float rx, float ry, float a0, float a1, float wd)
{
    float q[13][2];
    for (int i = 0; i <= 12; i++) {
        float a = (a0 + (a1 - a0) * i / 12) * 0.01745329f;
        q[i][0] = cx + rx * cosf(a), q[i][1] = cy + ry * sinf(a);
    }
    stroke(op, p, q, 13, wd);
}

#define BEZ_N 10
typedef struct { float v[4][2]; } bez_t;
static void bez(float (*out)[2], int *n, const bez_t *b) /* the curve without its last point: the next one starts there */
{
    for (int i = 0; i < BEZ_N; i++) {
        float t = (float)i / BEZ_N, u = 1 - t, k0 = u * u * u, k1 = 3 * u * u * t, k2 = 3 * u * t * t, k3 = t * t * t;
        for (int j = 0; j < 2; j++) out[*n][j] = k0 * b->v[0][j] + k1 * b->v[1][j] + k2 * b->v[2][j] + k3 * b->v[3][j];
        ++*n;
    }
}

static void heart(int op, const pen_t *p, float x, float y, float s)
{
    for (int i = 0; i < 40; i++) {
        float t = i * 6.2831853f / 40, st = sinf(t);
        add(p, x + s * st * st * st, y - s * (13 * cosf(t) - 5 * cosf(2 * t) - 2 * cosf(3 * t) - cosf(4 * t)) / 16);
    }
    close_contour(op);
}

static void spark(int op, const pen_t *p, float x, float y, float r) /* a four-pointed star */
{
    for (int i = 0; i < 4; i++) {
        float a = 1.5707963f * i - 1.5707963f, b = a + 1.5707963f, m = a + 0.7853982f;
        float x0 = x + r * cosf(a), y0 = y + r * sinf(a), x1 = x + r * cosf(b), y1 = y + r * sinf(b);
        float mx = x + r * 0.22f * cosf(m), my = y + r * 0.22f * sinf(m);
        bez_t c = {{{x0, y0}, {mx, my}, {mx, my}, {x1, y1}}};
        float q[BEZ_N][2];
        int n = 0;
        bez(q, &n, &c);
        for (int j = 0; j < n; j++) add(p, q[j][0], q[j][1]);
    }
    close_contour(op);
}

/* ---------- the eye ---------- */

#define EYE_FOOT 25.0f /* units from the anchor down to the eye's bottom */

/* the outline: a dome with a soft flat foot, morphing into the drooping sad shape; s = -1 left, 1 right */
static int outline(float (*q)[2], const eye_t *e, float s, float w, float h)
{
    float b = EYE_FOOT, hw = w * 0.5f, top = b - h, d = e->droop;
    const bez_t dome[4] = {
        {{{-hw, b - 12}, {-hw, top + h * 0.12f}, {-hw * 0.6f, top}, {0, top}}},
        {{{0, top}, {hw * 0.6f, top}, {hw, top + h * 0.12f}, {hw, b - 12}}},
        {{{hw, b - 12}, {hw, b + 3}, {hw * 0.7f, b + 1}, {hw * 0.55f, b}}},
        {{{-hw * 0.55f, b}, {-hw * 0.7f, b + 1}, {-hw, b + 3}, {-hw, b - 12}}},
    };
    const bez_t sad[4] = { /* x here: + outward */
        {{{-32, 12}, {-40, -14}, {-26, -h * 0.62f}, {-8, -h * 0.6f}}},
        {{{-8, -h * 0.6f}, {14, -h * 0.56f}, {26, -14}, {43, 4}}},
        {{{43, 4}, {40, 20}, {30, 22}, {20, 22}}},
        {{{-18, 26}, {-24, 26}, {-30, 22}, {-32, 12}}},
    };
    int n = 0;
    for (int k = 0; k < 4; k++) {
        /* seen from the right eye outward is +x; the left one runs the same curves mirrored, from the other end */
        const bez_t *a = &dome[k];
        bez_t m = *a;
        if (d > 0) {
            for (int i = 0; i < 4; i++) {
                float sx, sy;
                if (s > 0) sx = sad[k].v[i][0], sy = sad[k].v[i][1];
                else {
                    int kk = k == 0 ? 1 : k == 1 ? 0 : k == 2 ? 3 : 2;
                    sx = -sad[kk].v[3 - i][0], sy = sad[kk].v[3 - i][1];
                }
                m.v[i][0] += (sx * w / 74 - m.v[i][0]) * d, m.v[i][1] += (sy - m.v[i][1]) * d;
            }
        }
        bez(q, &n, &m);
        if (k == 2) { q[n][0] = m.v[3][0], q[n][1] = m.v[3][1], n++; } /* the straight foot starts here */
    }
    return n;
}

/* keep what is under the lid line v = y0 + k u */
static int lid_cut(float (*out)[2], const float (*in)[2], int n, float y0, float k)
{
    int m = 0;
    for (int i = 0; i < n; i++) {
        const float *a = in[i], *b = in[(i + 1) % n];
        float da = a[1] - (y0 + k * a[0]), db = b[1] - (y0 + k * b[0]);
        if (da >= 0) out[m][0] = a[0], out[m][1] = a[1], m++;
        if ((da >= 0) != (db >= 0)) {
            float t = da / (da - db);
            out[m][0] = a[0] + (b[0] - a[0]) * t, out[m][1] = a[1] + (b[1] - a[1]) * t, m++;
        }
    }
    return m;
}

static void eye_shapes(const face_t *f, const eye_t *e, int i)
{
    float s = i ? 1.0f : -1.0f, U = FACE_U * e->k;
    pen_t p = pen(e->x, e->y, e->roll, U, U);
    uint8_t style = e->style;
    float open = e->open;
    if (style == EYE_DOME && open < 0.2f) style = EYE_ARC_DOWN;
    if (style == EYE_ARC_UP) {
        arc(begin(f->color, -1), &p, 0, 18, 31, 14 + 10 * (open < 1 ? open : 1), 205, 335, 10);
        return;
    }
    if (style == EYE_ARC_DOWN) {
        arc(begin(f->color, -1), &p, 0, -8, 31, 22, 28, 152, 10);
        return;
    }
    if (style == EYE_CHEVRON) {
        float q[3][2] = {{22 * s, -20}, {-18 * s, 0}, {22 * s, 20}};
        stroke(begin(f->color, -1), &p, q, 3, 11);
        return;
    }
    /* closing, the eye sinks onto its foot */
    pen_t sq = pen(0, EYE_FOOT * (1 - open), 0, 1, open);
    float q[64][2], cut[72][2];
    float w = e->w / FACE_U, h = e->h / FACE_U;
    int n = outline(q, e, s, w, h);
    for (int j = 0; j < n; j++) {
        pt t = tr(&sq, q[j][0], q[j][1]);
        q[j][0] = t.x, q[j][1] = t.y;
    }
    float top = EYE_FOOT - h * open;
    bool lidded = e->lid > 0.04f || fabsf(e->tilt) > 0.08f;
    float lid_y = top + (e->lid > 0 ? e->lid : 0) * h * open;
    if (lidded) n = lid_cut(cut, (const float (*)[2])q, n, lid_y, e->tilt);
    int eye = begin(f->color, -1);
    polygon(eye, &p, lidded ? (const float (*)[2])cut : (const float (*)[2])q, n);
    if (e->paw > 0.05f && !lidded) ellipse(eye, &p, s * 22 * w / 70, EYE_FOOT - 8 * open, 15 * e->paw, 9 * e->paw * open);
    if (eye < 0) return;

    float px = e->look_x, py = EYE_FOOT - (EYE_FOOT - (7 + e->look_y)) * open, ph = e->ph * (0.4f + 0.6f * open);
    if (e->spark > 0.5f) spark(begin(f->star_color, eye), &p, px * 0.4f, py - 9, 18 * e->spark);
    else if (e->heart > 0.5f) heart(begin(f->heart_color, eye), &p, px * 0.4f, py - 10, 20 * e->heart);
    else if (e->spiral > 0.5f) {
        int o = begin(f->pupil_color, eye);
        float c[40][2];
        for (int j = 0; j < 40; j++) {
            float a = j * 0.45f + s * f->acc_t * 6, r = 2 + j * 0.55f;
            c[j][0] = r * cosf(a), c[j][1] = -2 + r * sinf(a);
        }
        stroke(o, &p, (const float (*)[2])c, 40, 4.5f);
    } else {
        ellipse(begin(f->pupil_color, eye), &p, px, py, e->pw, ph);
        if (e->glint > 0.05f) {
            ellipse(begin(f->color, eye), &p, px - e->pw * 0.28f, py - ph * 0.38f, e->pw * 0.3f * e->glint, e->pw * 0.3f * e->glint);
        }
    }
    if (e->veins > 0.3f) {
        int o = begin(f->vein_color, eye);
        for (int j = -1; j <= 1; j += 2) {
            line(o, &p, j * w * 0.5f, 8, j * w * 0.27f, 3, 1.8f * e->veins);
            line(o, &p, j * w * 0.4f, 6, j * w * 0.33f, 12, 1.4f * e->veins);
            line(o, &p, j * w * 0.38f, -h * 0.3f, j * w * 0.22f, -h * 0.17f, 1.6f * e->veins);
        }
    }
    if (e->wet > 0.2f) ellipse(begin(f->water_color, eye), &p, 0, EYE_FOOT + 7 - 6 * e->wet, w * 0.62f, 11 * e->wet);
}

/* ---------- cheeks, nose, tears ---------- */

static float moving(const face_t *f) { return f->acc_t < FACE_ACC_S ? f->acc_t : FACE_ACC_S; } /* the signs' clock stops */

static void cheek_shapes(const face_t *f, int i)
{
    const eye_t *e = &f->eye[i];
    float s = i ? 1.0f : -1.0f, U = FACE_U * e->k;
    pen_t p = pen(e->x, e->y, f->roll, U, U);
    if (f->cheek > 0.05f && f->cheeks == CHEEK_OVAL) ellipse(begin(f->cheek_color, -1), &p, s * 13, 46, 28 * f->cheek, 16 * f->cheek);
    if (f->cheek > 0.05f && f->cheeks == CHEEK_SLASH) {
        int o = begin(f->hot_color, -1);
        for (int j = -1; j <= 1; j++) line(o, &p, s * 13 + j * 15 - 7, 56, s * 13 + j * 15 + 7, 36, 6);
    }
    if (f->tears > 0.05f) {
        float t = moving(f), fall = t < FACE_ACC_S ? fmodf(t + i * 0.3f, 0.8f) * 14 : 6, k = f->tears;
        float x = s * 15, y = 22 + fall;
        const bez_t c[4] = {{{{x, y}, {x - 6, y + 16}, {x - 17, y + 20}, {x - 16, y + 30}}},
                            {{{x - 16, y + 30}, {x - 14, y + 50}, {x + 14, y + 50}, {x + 16, y + 30}}},
                            {{{x + 16, y + 30}, {x + 17, y + 20}, {x + 6, y + 16}, {x, y}}}};
        float q[3 * BEZ_N][2];
        int n = 0;
        for (int j = 0; j < 3; j++) bez(q, &n, &c[j]);
        for (int j = 0; j < n; j++) q[j][0] = x + (q[j][0] - x) * k, q[j][1] = y + (q[j][1] - y) * k;
        polygon(begin(f->water_color, -1), &p, (const float (*)[2])q, n);
        ellipse(begin(f->color, -1), &p, x + 7 * k, y + 34 * k, 3 * k, 6 * k);
    }
}

static void nose_shapes(const face_t *f)
{
    if (f->cheek <= 0.05f) return;
    pen_t p = pen(f->nose_x, f->nose_y, f->roll, FACE_U, FACE_U);
    if (f->tongue > 0.05f) {
        ellipse(begin(f->hot_color, -1), &p, 16, 9 + 15 * f->tongue, 11, 13 * f->tongue);
        line(begin(f->vein_color, -1), &p, 16, 14, 16, 14 + 10 * f->tongue, 2.5f);
    }
    int o = begin(f->nose_color, -1);
    ellipse(o, &p, 0, 0, 11, 11), ellipse(o, &p, -12, 10, 10, 10), ellipse(o, &p, 12, 10, 10, 10), ellipse(o, &p, 0, 10, 11, 11);
}

/* ---------- the signs around the face ---------- */

static void rays(int o, const pen_t *p, float x, float y, float a0, float step, float grow)
{
    for (int i = 0; i < 3; i++) {
        float a = (a0 + step * i) * 0.01745329f, c = cosf(a), s = sinf(a);
        line(o, p, x + c * 6, y + s * 6, x + c * (6 + 16 * grow), y + s * (6 + 16 * grow), 6);
    }
}

/* side: 0 the signs left of the face, 1 right of it: two boxes, so the middle is not redrawn for them */
static void sign_shapes(const face_t *f, int side)
{
    pen_t p = pen(f->cx, f->cy, f->roll * 0.3f, FACE_U, FACE_U);
    float t = moving(f), live = 1 - t / FACE_ACC_S;            /* 1 just appeared .. 0 at rest */
    float wob = sinf(t * 7.5398f) * live, pop = fminf(1, t / 0.25f); /* the wobble dies down to nothing */
    switch (f->acc) {
    case ACC_RAYS:
        if (side) rays(begin(f->star_color, -1), &p, 70, -50, -95, 35, pop * (1 + 0.25f * wob));
        break;
    case ACC_LAUGH:
        rays(begin(f->star_color, -1), &p, side ? 90 : -90, -2, side ? -22 : 158, 22, pop * (0.8f + 0.35f * fabsf(wob)));
        break;
    case ACC_HEART:
        if (side) {
            heart(begin(f->heart_color, -1), &p, 54, -53, 15 * pop * (1 + 0.2f * fabsf(wob)));
            int o = begin(f->heart_color, -1);
            line(o, &p, 42, -71, 33, -83, 5), line(o, &p, 55, -74, 56, -88, 5), line(o, &p, 67, -70, 76, -80, 5);
        }
        break;
    case ACC_ANGER:
        if (side) {
            int o = begin(f->hot_color, -1);
            float k = pop * (1 + 0.25f * fabsf(wob));
            for (int a = -1; a <= 1; a += 2)
                for (int b = -1; b <= 1; b += 2) {
                    float q[3][2] = {{76 + a * 4 * k, -66 + b * 14 * k}, {76 + a * 4 * k, -66 + b * 4 * k}, {76 + a * 14 * k, -66 + b * 4 * k}};
                    stroke(o, &p, (const float (*)[2])q, 3, 5);
                }
        }
        break;
    case ACC_FEAR:
        if (side) {
            int o = begin(f->sign_color, -1);
            for (int i = 0; i < 3; i++) line(o, &p, 62 + i * 11, -86, 62 + i * 11, -86 + (26 + 6 * i) * pop + 3 * wob * (i - 1), 5);
        }
        break;
    case ACC_ZZZ:
        if (side) {
            static const float z[3][3] = {{38, -58, 13}, {56, -69, 7}, {62, -92, 17}};
            int o = begin(f->sign_color, -1);
            for (int i = 0; i < 3; i++) {
                float x = z[i][0], y = z[i][1] - 7 * wob * (i + 1) / 3, d = z[i][2] * fminf(1, fmaxf(0, t * 3 - i));
                if (d < 2) continue;
                float q[4][2] = {{x, y}, {x + d, y}, {x, y + d}, {x + d, y + d}};
                stroke(o, &p, (const float (*)[2])q, 4, d * 0.24f);
            }
        }
        break;
    case ACC_CUTLERY: {
        int o = begin(f->sign_color, -1);
        float d = 6 * wob + 20; /* up beside the eyes, clear of the cheeks */
        if (!side) { /* the fork */
            for (int dx = -8; dx <= 8; dx += 8) line(o, &p, -101 + dx, -6 - d, -101 + dx, 10 - d, 4.5f);
            float q[3][2] = {{-109, 10 - d}, {-101, 16 - d}, {-93, 10 - d}};
            stroke(o, &p, (const float (*)[2])q, 3, 4.5f);
            line(o, &p, -101, 16 - d, -96, 40 - d, 7);
        } else { /* the knife */
            const bez_t c = {{{105, -10 - d}, {87, -4 - d}, {88, 16 - d}, {95, 20 - d}}};
            float q[BEZ_N + 2][2];
            int n = 0;
            bez(q, &n, &c);
            q[n][0] = 101, q[n][1] = 21 - d, n++;
            q[n][0] = 105, q[n][1] = -10 - d, n++;
            polygon(o, &p, (const float (*)[2])q, n);
            line(o, &p, 98, 18 - d, 92, 40 - d, 7);
        }
        break;
    }
    case ACC_QUESTION:
        if (side) {
            int o = begin(f->sign_color, -1);
            float x = 62 + 5 * wob, y = -75;
            arc(o, &p, x, y, 12 * pop, 11 * pop, 180, 405, 7);
            float q[3][2] = {{x + 8.5f, y + 8}, {x, y + 16}, {x, y + 22}};
            stroke(o, &p, (const float (*)[2])q, 3, 7);
            ellipse(o, &p, x, y + 35, 4.5f, 4.5f);
        }
        break;
    case ACC_DOTS:
        if (side) {
            int o = begin(f->sign_color, -1);
            for (int i = 0; i < 3; i++)
                if (t > i * 0.35f) ellipse(o, &p, 36 + 20 * i, -72 - 6 * fmaxf(0, sinf((t - i * 0.35f) * 7)) * live, 5.5f, 5.5f);
        }
        break;
    case ACC_SPARKS: {
        float k = pop * (1 + 0.3f * wob * (side ? 1 : -1));
        spark(begin(f->star_color, -1), &p, side ? 64 : -104, side ? -71 : -30, (side ? 17 : 15) * k);
        break;
    }
    case ACC_THERMO:
        if (side) {
            float d = 3 * wob;
            int o = begin(f->color, -1);
            line(o, &p, 74 + d, -57, 85 + d, -88, 15), ellipse(o, &p, 72 + d, -51, 13, 13);
            o = begin(f->hot_color, -1);
            ellipse(o, &p, 72 + d, -51, 8.5f, 8.5f), line(o, &p, 74 + d, -56, 82 + d, -79, 6);
        }
        break;
    }
}

/* ---------- filling ---------- */

/* the canvas may keep its pixels byte-swapped, the panel's order, so LVGL copies it to the screen as it is */
static inline uint16_t swap_if(uint16_t c, bool sw) { return sw ? (uint16_t)(c << 8 | c >> 8) : c; }

/* adds one sample line's coverage (64 per full pixel) of the shape at height y */
FACE_HOT static void sample(const shape_t *s, float y, int x1, int x2, uint16_t *cov)
{
    float hx[MAX_HITS];
    int8_t hd[MAX_HITS];
    int n = 0;
    for (int i = s->e0; i < s->e1; i++) {
        const edge_t *e = &L.edge[i];
        if (y < e->y0 || y >= e->y1 || n >= MAX_HITS) continue;
        float x = e->x0 + e->k * (y - e->y0);
        int j = n++;
        for (; j > 0 && hx[j - 1] > x; j--) hx[j] = hx[j - 1], hd[j] = hd[j - 1];
        hx[j] = x, hd[j] = (int8_t)e->dir;
    }
    int wind = 0;
    float from = 0;
    for (int i = 0; i < n; i++) {
        int was = wind;
        wind += hd[i];
        if (!was && wind) from = hx[i];
        else if (was && !wind) {
            float a = from, b = hx[i];
            if (a < (float)x1) a = (float)x1;
            if (b > (float)(x2 + 1)) b = (float)(x2 + 1);
            if (b <= a) continue;
            int pa = (int)a, pb = (int)b;
            if (pa == pb) { cov[pa - x1] += (uint16_t)((b - a) * 64); continue; }
            cov[pa - x1] += (uint16_t)((pa + 1 - a) * 64);
            for (int p = pa + 1; p < pb; p++) cov[p - x1] += 64;
            if (pb <= x2) cov[pb - x1] += (uint16_t)((b - pb) * 64);
        }
    }
}

typedef struct { uint16_t a[MAX_W], b[MAX_W]; } band_t;

FACE_HOT static void fill_row(const op_t *o, int y, uint16_t *row, bool sw, band_t *band)
{
    face_rect_t r = o->s.r;
    const op_t *c = o->clip >= 0 ? &L.op[o->clip] : NULL;
    if (c) {
        if (c->s.r.x1 > r.x1) r.x1 = c->s.r.x1;
        if (c->s.r.x2 < r.x2) r.x2 = c->s.r.x2;
        if (y < c->s.r.y1 || y > c->s.r.y2) return;
    }
    if (r.x1 < 0) r.x1 = 0;
    if (r.x2 > L.w - 1) r.x2 = L.w - 1;
    int n = r.x2 - r.x1 + 1;
    if (n <= 0 || n > MAX_W) return;
    memset(band->a, 0, (size_t)n * 2);
    for (int k = 0; k < SUB; k++) sample(&o->s, y + (k + 0.5f) / SUB, r.x1, r.x2, band->a);
    if (c) {
        memset(band->b, 0, (size_t)n * 2);
        for (int k = 0; k < SUB; k++) sample(&c->s, y + (k + 0.5f) / SUB, r.x1, r.x2, band->b);
    }
    uint16_t ink = swap_if(o->color, sw);
    int cr = o->color >> 11, cg = (o->color >> 5) & 63, cb = o->color & 31;
    for (int i = 0; i < n; i++) {
        int a = band->a[i];
        if (c) a = a * band->b[i] >> 8;
        if (!a) continue;
        if (a >= 252) { row[r.x1 + i] = ink; continue; }
        uint16_t d = swap_if(row[r.x1 + i], sw);
        int dr = d >> 11, dg = (d >> 5) & 63, db = d & 31;
        dr += ((cr - dr) * a + 128) >> 8, dg += ((cg - dg) * a + 128) >> 8, db += ((cb - db) * a + 128) >> 8;
        row[r.x1 + i] = swap_if((uint16_t)(dr << 11 | dg << 5 | db), sw);
    }
}

/* one frame: what to clear, then the ops in order; shared by the bands */
typedef struct {
    uint16_t *buf;
    int w, y_start;
    bool swapped;
    face_rect_t clear[FACE_RECTS];
} frame_t;

FACE_HOT static void frame_rows(void *ctx, int y0, int y1)
{
    static band_t bands[2]; /* the band that starts the frame gets the first */
    frame_t *fr = ctx;
    band_t *band = &bands[y0 == fr->y_start ? 0 : 1];
    for (int i = 0; i < FACE_RECTS; i++) { /* last frame's shapes go first */
        face_rect_t r = fr->clear[i];
        for (int y = r.y1 > y0 ? r.y1 : y0; r.x2 >= r.x1 && y <= r.y2 && y < y1; y++) memset(&fr->buf[y * fr->w + r.x1], 0, (size_t)(r.x2 - r.x1 + 1) * 2);
    }
    for (int n = 0; n < L.ops; n++) {
        const op_t *o = &L.op[n];
        int a = o->s.r.y1 > y0 ? o->s.r.y1 : y0, b = o->s.r.y2 < y1 - 1 ? o->s.r.y2 : y1 - 1;
        for (int y = a; y <= b; y++) fill_row(o, y, &fr->buf[y * fr->w], fr->swapped, band);
    }
}

void (*face_parallel)(void (*job)(void *ctx, int y0, int y1), void *ctx, int y0, int y1);
void (*face_start)(face_t *f, uint16_t *buf, int w, int h);
volatile int face_busy;

static face_rect_t rect_union(face_rect_t a, face_rect_t b)
{
    if (a.x2 < a.x1) return b;
    if (b.x2 < b.x1) return a;
    return (face_rect_t){a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1, a.x2 > b.x2 ? a.x2 : b.x2, a.y2 > b.y2 ? a.y2 : b.y2};
}

/* the box of the ops from..L.ops-1, on screen */
static face_rect_t box_of(int from, int w, int h)
{
    face_rect_t r = {0, 0, -1, -1};
    for (int i = from; i < L.ops; i++)
        if (L.op[i].s.e1 > L.op[i].s.e0) r = rect_union(r, L.op[i].s.r);
    if (r.x2 < r.x1) return r;
    if (r.x1 < 0) r.x1 = 0;
    if (r.y1 < 0) r.y1 = 0;
    if (r.x2 > w - 1) r.x2 = w - 1;
    if (r.y2 > h - 1) r.y2 = h - 1;
    if (r.x2 < r.x1 || r.y2 < r.y1) return (face_rect_t){0, 0, -1, -1};
    return r;
}

face_rect_t face_draw(face_t *f, uint16_t *buf, int w, int h)
{
    static frame_t fr; /* one frame at a time */
    face_rect_t dirty = {0, 0, -1, -1};
    fr.buf = buf, fr.w = w, fr.swapped = f->swapped;
    for (int i = 0; i < FACE_RECTS; i++) fr.clear[i] = f->drawn[i], dirty = rect_union(dirty, f->drawn[i]);
    L.edges = L.ops = 0, L.w = w, L.h = h, C.n = 0;
    /* cheeks first, the eyes over them, then the nose and the signs */
    int from;
    for (int i = 0; i < 2; i++) from = L.ops, cheek_shapes(f, i), f->drawn[2 + i] = box_of(from, w, h);
    for (int i = 0; i < 2; i++) from = L.ops, eye_shapes(f, &f->eye[i], i), f->drawn[i] = box_of(from, w, h);
    from = L.ops, nose_shapes(f), f->drawn[4] = box_of(from, w, h);
    for (int i = 0; i < 2; i++) from = L.ops, sign_shapes(f, i), f->drawn[5 + i] = box_of(from, w, h);
    for (int i = 0; i < FACE_RECTS; i++) dirty = rect_union(dirty, f->drawn[i]);
    if (dirty.x2 < dirty.x1) return dirty;
    fr.y_start = dirty.y1;
    if (face_parallel) face_parallel(frame_rows, &fr, dirty.y1, dirty.y2 + 1);
    else frame_rows(&fr, dirty.y1, dirty.y2 + 1);
    return dirty;
}
