/* Flat cartoon face renderer: pure C, no LVGL, no platform code.
   Everything is a filled vector shape on black: two dome eyes (or closed arcs, or > <), pupils, cheeks, a cloud-shaped
   nose and the little signs around the face (Zzz, tears, sparks...). Lengths in "units": FACE_U screen px each. */
#pragma once
#include <stdint.h>

#define FACE_U 1.78f
#define FACE_ACC_S 2.5f /* the signs move this long after they appear, then hold still (the battery's sake) */

enum { EYE_DOME, EYE_ARC_UP, EYE_ARC_DOWN, EYE_CHEVRON };
enum { CHEEK_OVAL, CHEEK_SLASH, CHEEK_NONE };
enum { ACC_NONE, ACC_RAYS, ACC_HEART, ACC_LAUGH, ACC_ANGER, ACC_FEAR, ACC_ZZZ, ACC_CUTLERY, ACC_QUESTION, ACC_DOTS,
       ACC_SPARKS, ACC_THERMO };

typedef struct {
    float x, y;       /* the eye's anchor on screen, px */
    float w, h;       /* size fully open, px */
    float k;          /* scale of everything drawn with this eye: the far one is a touch smaller */
    float roll;       /* rad, + clockwise */
    float open;       /* 1 open .. 0 shut */
    float lid;        /* upper lid closure, 0..1 of the height */
    float tilt;       /* lid slope, + lower toward +x */
    float droop;      /* 0 dome .. 1 the sad shape, outer corner hanging */
    float paw;        /* the calm eye's soft outer corner, 0..1 */
    float look_x, look_y; /* pupil offset, units */
    float pw, ph;     /* pupil half size, units */
    float heart, spark, spiral; /* what the pupil turns into, 0..1 */
    float veins, wet; /* red veins, tears welling up */
    float glint;      /* catchlight, 0..1 */
    uint8_t style;    /* EYE_* */
} eye_t;

typedef struct { int x1, y1, x2, y2; } face_rect_t; /* inclusive; empty when x2 < x1 */

#define FACE_RECTS 7 /* eyes, cheeks, nose, signs left and right */

typedef struct {
    eye_t eye[2];
    uint16_t color, pupil_color, heart_color; /* RGB565 */
    uint16_t cheek_color, nose_color, water_color, sign_color, star_color, hot_color, vein_color;
    float cheek;      /* cheek size, 1 = as designed; 0 hides cheeks and nose */
    uint8_t cheeks;   /* CHEEK_* */
    float nose_x, nose_y, roll; /* the nose's anchor, px, and the head's roll */
    float cx, cy;     /* the face's centre, px: the signs hang around it */
    float tongue, tears; /* 0..1 */
    uint8_t acc;      /* ACC_* */
    float acc_t;      /* s since the sign appeared; it holds still from FACE_ACC_S */
    uint8_t swapped;  /* buf holds byte-swapped RGB565 (the panel's order); colours above stay plain */
    face_rect_t drawn[FACE_RECTS]; /* render state: boxes painted last frame */
} face_t;

/* Clears last frame's shapes and paints the new ones into a w*h RGB565 buffer on black.
   Returns the area that changed. */
face_rect_t face_draw(face_t *f, uint16_t *buf, int w, int h);

/* Optional: run job(ctx, y0, y1) over rows y0..y1-1 split between cores and return when all is done.
   Bands can be any split of the range; the result is the same. NULL = one core. */
/* Optional (firmware): draw a frame in the background. face_start returns at once with face_busy set; it drops to 0
   when the frame is in buf. The caller must not touch f or buf meanwhile. NULL = draw in place, synchronously. */
extern void (*face_start)(face_t *f, uint16_t *buf, int w, int h);
extern volatile int face_busy;

extern void (*face_parallel)(void (*job)(void *ctx, int y0, int y1), void *ctx, int y0, int y1);
