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

TEST_CASE("cover_scissor: the columns follow the cover's shift, exact for whole shifts") {
    int x0, x1;
    CHECK(cover_columns(0.0f, 0.0f, 256, &x0, &x1));
    CHECK(x0 == 0); CHECK(x1 == 256);
    // the two priorities shift apart: only where both still paint
    CHECK(cover_columns(0.0f, 2.0f, 256, &x0, &x1));
    CHECK(x0 == 2); CHECK(x1 == 256);
    CHECK(cover_columns(-3.0f, 0.0f, 256, &x0, &x1));
    CHECK(x0 == 0); CHECK(x1 == 253);
    CHECK(cover_columns(-3.0f, 2.0f, 256, &x0, &x1));
    CHECK(x0 == 2); CHECK(x1 == 253);
    CHECK_FALSE(cover_columns(200.0f, -200.0f, 256, &x0, &x1));
}

TEST_CASE("cover_scissor: a fractional shift keeps a pixel in from each end") {
    int x0, x1;
    CHECK(cover_columns(1.5f, 1.5f, 256, &x0, &x1));
    CHECK(x0 == 3); CHECK(x1 == 256);
    CHECK(cover_columns(-0.5f, -0.5f, 256, &x0, &x1));
    CHECK(x0 == 1); CHECK(x1 == 254);
    // one whole, one not: still the careful span
    CHECK(cover_columns(0.0f, 0.25f, 256, &x0, &x1));
    CHECK(x0 == 2); CHECK(x1 == 255);
}

namespace {
// every pixel of a w x h target lies in the cut or in exactly one kept rectangle
bool tiles(const CoverRect *cut, int w, int h, const CoverRect *keep, int n)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int hits = (x >= cut->x0 && x < cut->x1 && y >= cut->y0 && y < cut->y1) ? 1 : 0;
            for (int k = 0; k < n; k++)
                if (x >= keep[k].x0 && x < keep[k].x1 && y >= keep[k].y0 && y < keep[k].y1) hits++;
            if (hits != 1) return false;
        }
    for (int k = 0; k < n; k++)
        if (keep[k].x0 < 0 || keep[k].y0 < 0 || keep[k].x1 > w || keep[k].y1 > h ||
            keep[k].x1 <= keep[k].x0 || keep[k].y1 <= keep[k].y0) return false;
    return true;
}
}

TEST_CASE("cover_scissor: what a cut leaves is up to four rectangles that tile the rest") {
    CoverRect keep[COVER_KEEP_MAX];
    // MMX3 ZP's dam: the water from row 192 down, three columns short on the left
    const CoverRect dam = { 3, 192, 256, 224 };
    int n = cover_complement(&dam, 256, 224, keep);
    CHECK(n == 2);
    CHECK(tiles(&dam, 256, 224, keep, n));
    // in the middle: all four
    const CoverRect mid = { 40, 30, 200, 180 };
    n = cover_complement(&mid, 256, 224, keep);
    CHECK(n == 4);
    CHECK(tiles(&mid, 256, 224, keep, n));
    // the whole screen but a strip: one
    const CoverRect strip = { 0, 0, 252, 224 };
    n = cover_complement(&strip, 256, 224, keep);
    CHECK(n == 1);
    CHECK(keep[0].x0 == 252); CHECK(keep[0].x1 == 256); CHECK(keep[0].y0 == 0); CHECK(keep[0].y1 == 224);
    // the game window on the turned top screen: the wallpaper's two sides
    const CoverRect win = { 8, 72, 232, 328 };
    n = cover_complement(&win, 240, 400, keep);
    CHECK(n == 4);
    CHECK(tiles(&win, 240, 400, keep, n));
}

TEST_CASE("cover_scissor: a cut over the whole target leaves nothing, one that misses leaves it all") {
    CoverRect keep[COVER_KEEP_MAX];
    const CoverRect all = { 0, 0, 256, 224 };
    CHECK(cover_complement(&all, 256, 224, keep) == 0);
    const CoverRect over = { -4, -4, 300, 240 };
    CHECK(cover_complement(&over, 256, 224, keep) == 0);
    const CoverRect off = { 300, 0, 400, 224 };
    int n = cover_complement(&off, 256, 224, keep);
    CHECK(n == 1);
    CHECK(keep[0].x0 == 0); CHECK(keep[0].y0 == 0); CHECK(keep[0].x1 == 256); CHECK(keep[0].y1 == 224);
    const CoverRect empty = { 10, 10, 10, 50 };
    CHECK(cover_complement(&empty, 256, 224, keep) == 1);
    // a cut reaching past the target is clipped to it
    const CoverRect past = { 100, 100, 300, 300 };
    n = cover_complement(&past, 256, 224, keep);
    CHECK(n == 2);
    const CoverRect clipped = { 100, 100, 256, 224 };
    CHECK(tiles(&clipped, 256, 224, keep, n));
    CHECK(cover_complement(&all, 0, 224, keep) == 0);
}

TEST_CASE("cover_scissor: a tile list is repeated for one kept rectangle only, a box for any") {
    CHECK(cover_use_keep(1914, 0));     // nothing kept: the draw is not made
    CHECK(cover_use_keep(1914, 1));
    CHECK_FALSE(cover_use_keep(288, 2));
    CHECK_FALSE(cover_use_keep(122, 4));
    CHECK(cover_use_keep(2, 4));        // a scratch box
    CHECK(cover_use_keep(6, 4));        // the wallpaper
    CHECK(cover_use_keep(48, 2));
    CHECK_FALSE(cover_use_keep(50, 2));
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
