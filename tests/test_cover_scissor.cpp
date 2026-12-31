#include "doctest.h"
#include "cover_scissor.h"

namespace {
struct V { short x, y, z, u, v; };   // the tile vertex's first five words

OcclWindowMap mapFor(unsigned st, const OcclWindow *w, int n)
{
    OcclWindowMap m;
    occl_window_map_build(&m, st, w, n);
    return m;
}

// EQUAL, ref 0x20, mask 0x20: draws inside window 1 (MMX3 ZP's BG3)
const unsigned ST_IN_W1 = 1u | (2u << 4) | (0x20u << 16) | (0x20u << 24);
}

TEST_CASE("cover_scissor: the lowest plane is read from the tiles, not from the BG's nominal pair") {
    V v[6] = {};
    v[0].y = (short)(13 << 8 | 10); v[2].y = (short)(13 << 8 | 18); v[4].y = (short)(13 << 8 | 26);
    CHECK(cover_min_plane(&v[0].x, sizeof(V), 6) == 13);
    v[2].y = (short)(2 << 8 | 18);
    CHECK(cover_min_plane(&v[0].x, sizeof(V), 6) == 2);
    // the alpha bits above the plane do not leak into it
    v[2].y = (short)(0x4000 | 13 << 8 | 18);
    CHECK(cover_min_plane(&v[0].x, sizeof(V), 6) == 13);
    CHECK(cover_min_plane(&v[0].x, sizeof(V), 0) == -1);
    CHECK(cover_min_plane(&v[0].x, sizeof(V), 1) == -1);
}

TEST_CASE("cover_scissor: a cover with no window fills its whole segment") {
    int y0 = -1, y1 = -1;
    CHECK(cover_rows(0, 0, 223, &y0, &y1));
    CHECK(y0 == 0); CHECK(y1 == 224);
    CHECK(cover_rows(0, 100, 150, &y0, &y1));
    CHECK(y0 == 100); CHECK(y1 == 151);
}

TEST_CASE("cover_scissor: a windowed cover fills the rows where its window spans the screen") {
    // the water line at row 60: above it window 1 is empty, below it whole
    const OcclWindow w[2] = { { 0, 59, 1, 0, 1, 0 }, { 60, 223, 0, 255, 1, 0 } };
    const OcclWindowMap m = mapFor(ST_IN_W1, w, 2);
    int y0 = -1, y1 = -1;
    CHECK(cover_rows(&m, 0, 223, &y0, &y1));
    CHECK(y0 == 60); CHECK(y1 == 224);
    // the cover's own segment limits the run
    CHECK(cover_rows(&m, 0, 100, &y0, &y1));
    CHECK(y0 == 60); CHECK(y1 == 101);
    CHECK_FALSE(cover_rows(&m, 0, 59, &y0, &y1));
}

TEST_CASE("cover_scissor: a window short of an edge does not count, and the longest run wins") {
    // rows 0-39 whole, 40-49 one column short, 50-223 whole
    const OcclWindow w[3] = { { 0, 39, 0, 255, 1, 0 }, { 40, 49, 1, 255, 1, 0 }, { 50, 223, 0, 255, 1, 0 } };
    const OcclWindowMap m = mapFor(ST_IN_W1, w, 3);
    int y0 = -1, y1 = -1;
    CHECK(cover_rows(&m, 0, 223, &y0, &y1));
    CHECK(y0 == 50); CHECK(y1 == 224);
    CHECK(cover_rows(&m, 0, 60, &y0, &y1));
    CHECK(y0 == 0); CHECK(y1 == 40);
}

TEST_CASE("cover_scissor: rows no window section drew are left alone") {
    const OcclWindow w[1] = { { 100, 223, 0, 255, 1, 0 } };
    const OcclWindowMap m = mapFor(ST_IN_W1, w, 1);
    int y0 = -1, y1 = -1;
    CHECK(cover_rows(&m, 0, 223, &y0, &y1));
    CHECK(y0 == 100); CHECK(y1 == 224);
    const OcclWindowMap none = mapFor(ST_IN_W1, w, 0);
    CHECK_FALSE(cover_rows(&none, 0, 223, &y0, &y1));
}

TEST_CASE("cover_scissor: the columns follow the cover's shift, a pixel in from each end") {
    int x0 = -1, x1 = -1;
    CHECK(cover_columns(0.0f, 0.0f, 256, &x0, &x1));
    CHECK(x0 == 1); CHECK(x1 == 255);
    // shifted right by 2 in one priority: the left 2 columns may be bare
    CHECK(cover_columns(0.0f, 2.0f, 256, &x0, &x1));
    CHECK(x0 == 3); CHECK(x1 == 255);
    CHECK(cover_columns(-3.0f, 0.0f, 256, &x0, &x1));
    CHECK(x0 == 1); CHECK(x1 == 252);
    // a fractional shift rounds inwards
    CHECK(cover_columns(1.5f, 1.5f, 256, &x0, &x1));
    CHECK(x0 == 3); CHECK(x1 == 256);
    CHECK_FALSE(cover_columns(200.0f, -200.0f, 256, &x0, &x1));
}

TEST_CASE("cover_scissor: only layers wholly below the cover are hidden") {
    CHECK(cover_hides(13, COVER_SCISSOR_OBJ_PLANE_MAX));
    CHECK(cover_hides(13, 10));
    CHECK_FALSE(cover_hides(13, 13));
    CHECK_FALSE(cover_hides(10, COVER_SCISSOR_OBJ_PLANE_MAX));
    CHECK_FALSE(cover_hides(-1, 0));
    // a layer whose planes nobody recorded (Mode 7 lines) is never hidden
    CHECK_FALSE(cover_hides(13, COVER_SCISSOR_PLANE_UNKNOWN));
    CHECK_FALSE(cover_hides(15, COVER_SCISSOR_PLANE_UNKNOWN));
}

TEST_CASE("cover_scissor: small rectangles are not worth it") {
    const CoverRect big = { 1, 60, 255, 224 }, thin = { 1, 60, 255, 64 }, empty = { 10, 60, 10, 224 };
    CHECK(cover_rect_worth(&big));
    CHECK_FALSE(cover_rect_worth(&thin));
    CHECK_FALSE(cover_rect_worth(&empty));
}

TEST_CASE("cover_scissor: screen pixels land on the turned framebuffer") {
    CoverRect fb;
    // a 256x224 game window centred on the 400x240 top screen
    cover_screen_to_fb(72, 8, 328, 232, 400, 240, &fb);
    CHECK(fb.x0 == 8); CHECK(fb.x1 == 232);
    CHECK(fb.y0 == 72); CHECK(fb.y1 == 328);
    // off centre: the screen's left edge is the framebuffer's far end
    cover_screen_to_fb(0, 0, 100, 50, 400, 240, &fb);
    CHECK(fb.x0 == 190); CHECK(fb.x1 == 240);
    CHECK(fb.y0 == 300); CHECK(fb.y1 == 400);
    // clamped to the screen
    cover_screen_to_fb(-10, -5, 500, 300, 320, 240, &fb);
    CHECK(fb.x0 == 0); CHECK(fb.x1 == 240);
    CHECK(fb.y0 == 0); CHECK(fb.y1 == 320);
}
