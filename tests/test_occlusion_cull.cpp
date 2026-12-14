#include "doctest.h"
#include "occlusion_cull.h"

TEST_CASE("occlusion_cull: a coverer must be full-opaque, unwindowed, above, and on the same segment") {
    CHECK(occl_section_covers(true, true, 7, 2, 0, 223, 0, 223));
    CHECK_FALSE(occl_section_covers(false, true, 7, 2, 0, 223, 0, 223));   // a transparent texel somewhere
    CHECK_FALSE(occl_section_covers(true, false, 7, 2, 0, 223, 0, 223));   // windowed: holes
    CHECK_FALSE(occl_section_covers(true, true, 7, 7, 0, 223, 0, 223));    // equal planes never cover
    CHECK_FALSE(occl_section_covers(true, true, 7, 8, 0, 223, 0, 223));    // the other BG is in front
    CHECK_FALSE(occl_section_covers(true, true, 7, 2, 0, 100, 0, 223));    // another segment
    // the plane rides in the vertex y: screenY + plane * 256 + alpha bits
    CHECK(occl_vertex_plane(100 + 2 * 256 + 16384) == 2);
    CHECK(occl_vertex_plane(7 + 13 * 256 + 8192) == 13);
}

TEST_CASE("occlusion_cull: the covered span follows the coverer's shifts") {
    float L, R;
    occl_cover_span(0.0f, 0.0f, 256, &L, &R);
    CHECK(L == 0.0f); CHECK(R == 256.0f);
    occl_cover_span(3.0f, 3.0f, 256, &L, &R);      // the layer moved right: the left 3 px are bare
    CHECK(L == 3.0f); CHECK(R == 259.0f);
    occl_cover_span(-2.0f, 1.0f, 256, &L, &R);     // mixed priorities: only the intersection is sure
    CHECK(L == 1.0f); CHECK(R == 254.0f);
}

TEST_CASE("occlusion_cull: in 2D every tile hides, in 3D the edge strip stays") {
    float L, R;
    occl_cover_span(0.0f, 0.0f, 256, &L, &R);
    CHECK(occl_tile_hidden(8, 16, 2, 7, 0.0f, 0.0f, L, R));
    CHECK_FALSE(occl_tile_hidden(0, 8, 2, 7, 0.0f, 0.0f, L, R));      // touches the margin at x = 0
    CHECK_FALSE(occl_tile_hidden(248, 256, 2, 7, 0.0f, 0.0f, L, R));  // ...and at x = 256
    CHECK(occl_tile_hidden(240, 248, 2, 7, 0.0f, 0.0f, L, R));
    // the coverer moved right by 3, the covered layer by 1: the strip [0,3) is bare
    occl_cover_span(3.0f, 3.0f, 256, &L, &R);
    CHECK_FALSE(occl_tile_hidden(0, 8, 2, 7, 1.0f, 1.0f, L, R));
    CHECK(occl_tile_hidden(8, 16, 2, 7, 1.0f, 1.0f, L, R));           // 9 >= 4, 17 <= 258
    CHECK(occl_tile_hidden(248, 256, 2, 7, 1.0f, 1.0f, L, R));        // 257 <= 258: the coverer reaches 259
    CHECK_FALSE(occl_tile_hidden(256, 264, 2, 7, 1.0f, 1.0f, L, R));  // 265 > 258: past the coverer's edge
    // a tile partly off the left edge, nothing shifted: its -4 is outside the span
    CHECK_FALSE(occl_tile_hidden(-4, 4, 2, 7, 0.0f, 0.0f, 0.0f, 256.0f));
    // BG3 priority bit: a priority-1 tile on plane 13 stays above a plane-7 coverer
    CHECK_FALSE(occl_tile_hidden(8, 16, 13, 7, 0.0f, 0.0f, 0.0f, 256.0f));
    CHECK(occl_tile_hidden(8, 16, 5, 7, 0.0f, 0.0f, 0.0f, 256.0f));
}

TEST_CASE("occlusion_cull: the window stencil byte and the section test") {
    // inside window 1 only: bit 0 and the xor bit, shifted up by 5
    CHECK(occl_window_mask(10, 0, 20, 100, 120) == ((1 | 4) << 5));
    CHECK(occl_window_mask(110, 0, 20, 100, 120) == ((2 | 4) << 5));
    CHECK(occl_window_mask(50, 0, 20, 100, 120) == 0);
    CHECK(occl_window_mask(10, 0, 20, 0, 20) == (3 << 5));           // both: no xor
    CHECK(occl_window_mask(10, 30, 20, 100, 120) == 0);              // an empty window (left > right)
    // EQUAL ref 0x20 mask 0x20 (window 1, not inverted): passes inside only
    const unsigned eq1 = 1u | (2u << 4) | (0x20u << 16) | (0x20u << 24);
    CHECK(occl_stencil_cullable(eq1));
    CHECK(occl_stencil_pass(eq1, (1 | 4) << 5));
    CHECK_FALSE(occl_stencil_pass(eq1, 0));
    CHECK_FALSE(occl_stencil_cullable(16));                          // STENCIL_TEST_DISABLED
    CHECK_FALSE(occl_stencil_cullable(1u | (1u << 4)));              // ALWAYS: nothing to cull
    CHECK_FALSE(occl_stencil_cullable(1u));                          // NEVER: left alone
    // NOTEQUAL ref 0 mask 0x20: passes inside too, fails outside
    const unsigned ne = 1u | (3u << 4) | (0u << 16) | (0x20u << 24);
    CHECK(occl_stencil_pass(ne, 1 << 5));
    CHECK_FALSE(occl_stencil_pass(ne, 0));
}

TEST_CASE("occlusion_cull: a tile is windowed out only when every row is covered and no pixel passes") {
    const unsigned eq1 = 1u | (2u << 4) | (0x20u << 16) | (0x20u << 24);   // show inside window 1
    // window 1 = x 64..191 on rows 0..119, the whole screen on rows 120..223
    const OcclWindow w[2] = { { 0, 119, 64, 191, 300, 0 }, { 120, 223, 0, 255, 300, 0 } };
    CHECK(occl_tile_windowed_out(eq1, 8, 16, 0, 8, w, 2));        // top-left corner: outside window 1
    CHECK_FALSE(occl_tile_windowed_out(eq1, 8, 16, 60, 68, w, 2)); // straddles the left edge: 64..67 pass
    CHECK_FALSE(occl_tile_windowed_out(eq1, 8, 16, 100, 108, w, 2));
    CHECK_FALSE(occl_tile_windowed_out(eq1, 116, 124, 0, 8, w, 2)); // crosses into the full-screen rows
    CHECK(occl_tile_windowed_out(eq1, 112, 120, 200, 208, w, 2));   // rows 112..119, right of the window
    CHECK_FALSE(occl_tile_windowed_out(eq1, 220, 228, 0, 8, w, 2)); // rows past 223: no section -> unknown
    CHECK_FALSE(occl_tile_windowed_out(eq1, 8, 16, 0, 8, w, 0));    // no window sections drawn
    // a gap between sections leaves the stencil unknown
    const OcclWindow g[2] = { { 0, 99, 64, 191, 300, 0 }, { 120, 223, 0, 255, 300, 0 } };
    CHECK_FALSE(occl_tile_windowed_out(eq1, 96, 104, 0, 8, g, 2));
    // off-screen x is clipped anyway
    CHECK(occl_tile_windowed_out(eq1, 8, 16, -16, -8, w, 2));
}

TEST_CASE("occlusion_cull: the whole-number hidden test agrees with the float one") {
    const float shifts[] = { 0.0f, 3.0f, -3.0f, 7.0f, -12.0f, 2.25f, -5.75f, 0.5f };
    const int n = (int)(sizeof(shifts) / sizeof(shifts[0]));
    int hiddenSeen = 0;
    for (int w = 256; w <= 512; w += 256)
    for (int c0 = 0; c0 < n; c0++) for (int c1 = 0; c1 < n; c1 += 3)
    for (int v0 = 0; v0 < n; v0++) for (int v1 = 0; v1 < n; v1 += 2) {
        float L, R; occl_cover_span(shifts[c0], shifts[c1], w, &L, &R);
        int x0Min, x1Max; occl_hidden_bounds(shifts[v0], shifts[v1], L, R, &x0Min, &x1Max);
        for (int x0 = -40; x0 < w + 40; x0 += 3) {
            const int x1 = x0 + (w == 512 ? 16 : 8);
            for (int plane = 1; plane <= 3; plane++) {
                const bool ref = occl_tile_hidden(x0, x1, plane, 2, shifts[v0], shifts[v1], L, R);
                CHECK(occl_tile_hidden_int(x0, x1, plane, 2, x0Min, x1Max) == ref);
                if (ref) hiddenSeen++;
            }
        }
    }
    CHECK(hiddenSeen > 1000);
}

TEST_CASE("occlusion_cull: floor and ceil of a shift") {
    CHECK(occl_floor_int(2.0f) == 2);   CHECK(occl_ceil_int(2.0f) == 2);
    CHECK(occl_floor_int(2.25f) == 2);  CHECK(occl_ceil_int(2.25f) == 3);
    CHECK(occl_floor_int(-2.25f) == -3); CHECK(occl_ceil_int(-2.25f) == -2);
    CHECK(occl_floor_int(-3.0f) == -3); CHECK(occl_ceil_int(-3.0f) == -3);
    CHECK(occl_floor_int(4096.0f) == 4096);
}

TEST_CASE("occlusion_cull: the window map holds the spans where the test passes") {
    const unsigned eq1 = 1u | (2u << 4) | (0x20u << 16) | (0x20u << 24);   // show inside window 1
    const unsigned ne1 = 1u | (3u << 4) | (0x20u << 16) | (0x20u << 24);   // show outside window 1
    const OcclWindow w[2] = { { 0, 119, 64, 191, 300, 0 }, { 120, 223, 0, 255, 300, 0 } };
    OcclWindowMap m;
    occl_window_map_build(&m, eq1, w, 2);
    CHECK(m.spans[0] == 1); CHECK(m.spanA[0][0] == 64); CHECK(m.spanB[0][0] == 192);
    CHECK(m.spans[1] == 1); CHECK(m.spanA[1][0] == 0);  CHECK(m.spanB[1][0] == 256);
    CHECK(m.rowSec[0] == 0); CHECK(m.rowSec[119] == 0); CHECK(m.rowSec[120] == 1); CHECK(m.rowSec[223] == 1);
    CHECK(m.rowSec[224] == OCCL_NO_SECTION);
    occl_window_map_build(&m, ne1, w, 2);
    CHECK(m.spans[0] == 2);    // left of the window and right of it
    CHECK(m.spanA[0][0] == 0); CHECK(m.spanB[0][0] == 64);
    CHECK(m.spanA[0][1] == 192); CHECK(m.spanB[0][1] == 256);
    CHECK(m.spans[1] == 0);    // the window is the whole row: nothing outside
    // the cases of the walk above, through the map
    occl_window_map_build(&m, eq1, w, 2);
    CHECK(occl_window_map_out(&m, 8, 16, 0, 8));
    CHECK_FALSE(occl_window_map_out(&m, 8, 16, 60, 68));
    CHECK_FALSE(occl_window_map_out(&m, 116, 124, 0, 8));
    CHECK(occl_window_map_out(&m, 112, 120, 200, 208));
    CHECK_FALSE(occl_window_map_out(&m, 220, 228, 0, 8));
    CHECK(occl_window_map_out(&m, 8, 16, -16, -8));
    occl_window_map_build(&m, eq1, w, 0);
    CHECK_FALSE(occl_window_map_out(&m, 8, 16, 0, 8));
}

TEST_CASE("occlusion_cull: the window map answers as the walk does, whatever the sections") {
    unsigned seed = 12345u;
    auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return (int)((seed >> 8) % (unsigned)n); };
    int outSeen = 0, keptSeen = 0;
    for (int round = 0; round < 300; round++) {
        // sections in ascending rows, some with a gap before them, edges anywhere (empty and off-screen too)
        OcclWindow w[OCCL_WINDOW_MAX];
        const int want_n = 1 + rnd(round % 3 == 0 ? OCCL_WINDOW_MAX : 6);
        int n = 0;
        int y = rnd(4) == 0 ? rnd(20) : 0;
        for (int i = 0; i < want_n && y < 240; i++, n++) {   // rows of the screen only
            if (rnd(8) == 0) y += 1 + rnd(6);
            w[i].startY = y; y += rnd(round % 3 == 0 ? 4 : 60); if (y > 239) y = 239; w[i].endY = y; y++;
            w[i].w1L = rnd(300) - 20; w[i].w1R = rnd(300) - 20;
            w[i].w2L = rnd(300) - 20; w[i].w2R = rnd(300) - 20;
        }
        const unsigned masks[4] = { 0x20u, 0x40u, 0x80u, 0x60u };
        const unsigned mask = masks[rnd(4)];
        const unsigned ref = rnd(2) ? mask : (rnd(2) ? 0u : (mask & 0x20u));
        const unsigned st = 1u | ((unsigned)(2 + rnd(2)) << 4) | (ref << 16) | (mask << 24);
        OcclWindowMap m;
        occl_window_map_build(&m, st, w, n);
        for (int t = 0; t < 400; t++) {
            const int row0 = rnd(256), row1 = row0 + (rnd(10) == 0 ? 0 : 1 + rnd(64));
            const int xa = rnd(320) - 40, xb = xa + rnd(70) - 2;
            const bool want = occl_tile_windowed_out(st, row0, row1, xa, xb, w, n);
            CHECK(occl_window_map_out(&m, row0, row1, xa, xb) == want);
            if (want) outSeen++; else keptSeen++;
        }
    }
    CHECK(outSeen > 2000);
    CHECK(keptSeen > 2000);
}
