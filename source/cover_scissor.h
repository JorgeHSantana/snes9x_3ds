#ifndef COVER_SCISSOR_H
#define COVER_SCISSOR_H

#include "occlusion_cull.h"

// Cover scissor (perf-backlog F). MMX3 ZP's dam keeps BG3 on the high
// priority, every tile opaque, windowed down to the water; under it the
// main screen still drew the sprites, BG1 and the whole of BG2's scratch
// image, and BG3 then painted over all of it. The PICA has no early depth
// test: a fragment that loses is paid in full.
//
// While a layer draws that the cover hides, nothing of it is filled inside
// the rectangle the cover is sure to paint. The draw is not made when the
// cut is the whole target, runs under the plain scissor test when the cut
// leaves one rectangle, and under the inverted test otherwise
// (cover_use_keep below). The image is the same: the cover's opaque texels
// pass GEQUAL over whatever lies there and write their own colour and
// depth.
//
// What it is worth, measured on the console (three logs, 2026-12-31): 0.2
// to 0.3 ms of a 13.5 ms frame at the dam, by either scissor test. Hidden
// screen-sized boxes are cheap there; the estimate of 10 ns a pixel that
// started this was wrong for them.
//
// Pure logic, host-tested: the cover's lowest plane, the rows it fills
// from edge to edge, the rectangle, who it hides, and what the cut leaves.

// rectangles below this are not worth the state change
#define COVER_SCISSOR_MIN_PX 2048

// the sprites' highest plane: (priority + 1) * 3 (S9xDrawOBJSHardware)
#define COVER_SCISSOR_OBJ_PLANE_MAX 12

// a layer whose planes are not known: above any cover, never hidden
#define COVER_SCISSOR_PLANE_UNKNOWN 99

typedef struct {
    int x0, y0, x1, y1;     // [x0, x1) x [y0, y1), SNES pixels and rows
} CoverRect;

// The lowest depth plane among a section's tiles (two vertices a tile, xy
// at the first vertex's x, y pair of 16-bit values, strideBytes apart).
// The section's planeMin is the BG's nominal low priority; a BG3 held on
// the high priority has every tile on the upper plane. -1 with no tile.
static inline int cover_min_plane(const short *xy, int strideBytes, int count)
{
    if (count < 2) return -1;
    int lo = 16;
    for (int i = 0; i + 1 < count; i += 2) {
        const short *a = (const short *)((const char *)xy + (long)i * strideBytes);
        const int p = occl_vertex_plane(a[1]);
        if (p < lo) lo = p;
    }
    return lo;
}

// The longest run of rows inside the cover's segment [segY0, segY1]
// (inclusive) on which its stencil test passes at every x of the screen:
// [*y0, *y1). m NULL: the cover has no window, every row of the segment.
// A row no window section covers holds whatever the stencil held before:
// not counted.
static inline bool cover_rows(const OcclWindowMap *m, int segY0, int segY1, int *y0, int *y1)
{
    if (segY0 < 0) segY0 = 0;
    if (segY1 > 255) segY1 = 255;
    int best0 = 0, best1 = 0, run0 = -1;
    for (int r = segY0; r <= segY1 + 1; r++) {
        bool full = false;
        if (r <= segY1) {
            if (m == 0) full = true;
            else {
                const int i = m->rowSec[r];
                full = i != OCCL_NO_SECTION && m->spans[i] == 1 && m->spanA[i][0] == 0 && m->spanB[i][0] == 256;
            }
        }
        if (full) {
            if (run0 < 0) run0 = r;
        } else if (run0 >= 0) {
            if (r - run0 > best1 - best0) { best0 = run0; best1 = r; }
            run0 = -1;
        }
    }
    *y0 = best0; *y1 = best1;
    return best1 > best0;
}

// The columns the cover fills this eye: occl_cover_span for its two shifts.
// A fractional (Continuous) shift lands its edge between two pixels: one
// pixel in from each end. Whole shifts (Stepped) put the edges on pixel
// borders and the span is exact.
static inline bool cover_columns(float sc0, float sc1, int width, int *x0, int *x1)
{
    float L, R;
    occl_cover_span(sc0, sc1, width, &L, &R);
    const bool whole = sc0 == (float)(int)sc0 && sc1 == (float)(int)sc1;
    int a = occl_ceil_int(L) + (whole ? 0 : 1), b = occl_floor_int(R) - (whole ? 0 : 1);
    if (a < 0) a = 0;
    if (b > width) b = width;
    *x0 = a; *x1 = b;
    return b > a;
}

static inline bool cover_rect_worth(const CoverRect *r)
{
    return r->x1 > r->x0 && r->y1 > r->y0 && (r->x1 - r->x0) * (r->y1 - r->y0) >= COVER_SCISSOR_MIN_PX;
}

// Is a layer whose highest plane is layerPlaneMax hidden inside the
// cover's rectangle? Strictly below: on the same plane the later draw wins.
static inline bool cover_hides(int coverPlane, int layerPlaneMax)
{
    return coverPlane >= 0 && layerPlaneMax < coverPlane;
}

// What the cut leaves of a w x h target: up to four rectangles that do not
// overlap and, with the cut, make up the whole target - the bands above
// and below it across the whole width, the strips left and right over its
// own rows. Returns how many (0: the cut is the whole target). A cut that
// misses the target leaves all of it.
//
// Console, 2026-12-31 (25b7809, GPU Cost Probe): the inverted scissor test
// took nothing measurable off ten full-screen draws a frame, where the
// plain test on one pixel had taken 4.7 ms off the tile lists. So a cut
// draw runs once per kept rectangle under the plain test, and not at all
// when nothing is kept.
#define COVER_KEEP_MAX 4
static inline int cover_complement(const CoverRect *cut, int w, int h, CoverRect out[COVER_KEEP_MAX])
{
    int x0 = cut->x0 < 0 ? 0 : cut->x0, y0 = cut->y0 < 0 ? 0 : cut->y0;
    int x1 = cut->x1 > w ? w : cut->x1, y1 = cut->y1 > h ? h : cut->y1;
    int n = 0;
    if (w <= 0 || h <= 0) return 0;
    if (x1 <= x0 || y1 <= y0) {
        out[0].x0 = 0; out[0].y0 = 0; out[0].x1 = w; out[0].y1 = h;
        return 1;
    }
    if (y0 > 0) { out[n].x0 = 0;  out[n].y0 = 0;  out[n].x1 = w;  out[n].y1 = y0; n++; }
    if (y1 < h) { out[n].x0 = 0;  out[n].y0 = y1; out[n].x1 = w;  out[n].y1 = h;  n++; }
    if (x0 > 0) { out[n].x0 = 0;  out[n].y0 = y0; out[n].x1 = x0; out[n].y1 = y1; n++; }
    if (x1 < w) { out[n].x0 = x1; out[n].y0 = y0; out[n].x1 = w;  out[n].y1 = y1; n++; }
    return n;
}

// One pass per kept rectangle, or one pass under the inverted test? Only
// when at most one rectangle is kept: none (the draw is not made) or one
// (one pass under the plain test). Two passes were measured on the console
// (Jorge's log of caf0fb4, 2026-12-31, MMX3 ZP dam, 3D on, Old mode): the
// wallpaper drawn once per side strip left the frame about 1 ms of GPU
// dearer than the same cut under the inverted test (14.49 against 13.34 ms,
// and 13.45 with the wallpaper not cut at all), with two draws more per
// frame and the same pixels filled. Why is not known; a second pass of a
// screen-sized primitive is not free on the PICA, scissored or not.
static inline bool cover_use_keep(int nRects)
{
    return nRects <= 1;
}

// Screen pixels to the framebuffer's (the LCD is the framebuffer turned a
// quarter: Mtx_OrthoTilt(0, screenW, 240, 0) puts screen (x, y) at
// framebuffer (240 - y, screenW - x)). C3D_SetScissor takes left, top,
// right, bottom with left < right and top < bottom in that space.
static inline void cover_screen_to_fb(int sx0, int sy0, int sx1, int sy1, int screenW, int screenH, CoverRect *fb)
{
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx1 > screenW) sx1 = screenW;
    if (sy1 > screenH) sy1 = screenH;
    fb->x0 = screenH - sy1; fb->x1 = screenH - sy0;
    fb->y0 = screenW - sx1; fb->y1 = screenW - sx0;
}

#endif
