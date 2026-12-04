/* Renderer checks that pictures can't catch reliably: nothing is left behind or painted outside the boxes.
   Run by sim/check.py. */
#include "face.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* not assert(): the build is Release, NDEBUG would compile it away */
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); exit(1); } } while (0)

#define S 466
static uint16_t a[S * S], b[S * S];

static face_t face(int style, int acc, float t)
{
    eye_t e = {.x = 135, .y = 201, .w = 132, .h = 100, .k = 1, .open = 1, .pw = 16, .ph = 20, .glint = 1, .paw = 1, .style = (uint8_t)style};
    face_t f = {.eye = {e, e}, .color = 0xE71C, .heart_color = 0xF314, .cheek_color = 0xDB93, .nose_color = 0xED38,
                .water_color = 0x8E9E, .sign_color = 0xD53F, .star_color = 0xFEA7, .hot_color = 0xF314, .vein_color = 0xD9A7,
                .cheek = 1, .nose_x = 233, .nose_y = 267, .cx = 233, .cy = 233, .acc = (uint8_t)acc, .acc_t = t};
    f.eye[1].x = 331;
    return f;
}

static int inside(const face_t *f, int x, int y)
{
    for (int i = 0; i < FACE_RECTS; i++)
        if (x >= f->drawn[i].x1 && x <= f->drawn[i].x2 && y >= f->drawn[i].y1 && y <= f->drawn[i].y2) return 1;
    return 0;
}

int main(void)
{
    /* every style and sign, moving: all it paints is inside its boxes, and the next frame wipes it clean */
    for (int acc = ACC_NONE; acc <= ACC_THERMO; acc++)
        for (float t = 0; t <= 3; t += 0.23f) {
            face_t f = face(acc % 4, acc, t);
            f.tears = acc & 1, f.tongue = !(acc & 1), f.eye[0].droop = f.eye[1].droop = acc % 3 * 0.5f;
            f.eye[0].lid = acc % 5 * 0.12f, f.eye[1].veins = f.eye[1].wet = 1;
            memset(a, 0, sizeof a);
            face_draw(&f, a, S, S);
            for (int y = 0; y < S; y++)
                for (int x = 0; x < S; x++) CHECK(!a[y * S + x] || inside(&f, x, y), "painted outside its boxes");
            face_t gone = f;
            gone.cheek = 0, gone.tears = 0, gone.acc = ACC_NONE;
            gone.eye[0].x = gone.eye[1].x = 5000;
            face_draw(&gone, a, S, S);
            for (int i = 0; i < S * S; i++) CHECK(!a[i], "something left behind");
        }

    /* partly and wholly off the screen: no stray writes (run under ASan too) */
    for (int x = -300; x < 800; x += 97) {
        face_t f = face(EYE_DOME, ACC_CUTLERY, 1);
        f.eye[0].x = x, f.eye[1].y = x, f.nose_x = x, f.cx = x;
        face_draw(&f, a, S, S);
    }

    /* the signs hold still after their time: the same picture */
    face_t p = face(EYE_DOME, ACC_ZZZ, FACE_ACC_S), q = face(EYE_DOME, ACC_ZZZ, FACE_ACC_S + 7);
    memset(a, 0, sizeof a), memset(b, 0, sizeof b);
    face_draw(&p, a, S, S), face_draw(&q, b, S, S);
    CHECK(!memcmp(a, b, sizeof a), "a sign still moves after its time");

    /* drawn in the panel's byte order it is the same picture, every pixel byte-swapped (the blends read back) */
    p = face(EYE_DOME, ACC_HEART, 1), q = p, q.swapped = 1;
    for (int i = 0; i < S * S; i++) a[i] = (uint16_t)(i * 2654435761u >> 16), b[i] = (uint16_t)(a[i] << 8 | a[i] >> 8);
    face_draw(&p, a, S, S), face_draw(&q, b, S, S);
    for (int i = 0; i < S * S; i++) CHECK(b[i] == (uint16_t)(a[i] << 8 | a[i] >> 8), "byte-swapped drawing differs");
    puts("face_test ok");
    return 0;
}
