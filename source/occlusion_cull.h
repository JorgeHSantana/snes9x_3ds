#ifndef OCCLUSION_CULL_H
#define OCCLUSION_CULL_H

// BG occlusion cull (Jorge's GPU Cost Probe, 2026-11-07): the PICA spends
// a flat 0.8 us per vertex on this pipeline, and MMX3 ZP's heavy phase
// hands it two full 957-quad BGs of which the back one is entirely
// hidden behind the front one - every tile of the front BG is opaque
// (no transparent texel), it has no window, and both its priorities sit
// above both of the back BG's. Those hidden tiles are skipped at draw
// time. In 3D the two layers shift by different amounts, so a strip up to
// the shift difference wide at one screen edge stays uncovered: tiles
// touching it are kept. Pure logic, host-tested; the render reads the
// vertex x of each tile and the layers' shifts.

// Can section C (a candidate coverer) hide tiles of section V? Both on
// the same target and the same vertical segment; C full-screen opaque, no
// window; C's lowest priority plane above at least V's lowest (a V tile
// is then hidden per tile, by its own plane: in Mode 1 with the BG3
// priority bit a BG3 priority-1 tile sits above everything and stays).
static inline bool occl_section_covers(bool cFullOpaque, bool cStencilDisabled,
    int cPlaneMin, int vPlaneMin, int cSegY0, int cSegY1, int vSegY0, int vSegY1)
{
    return cFullOpaque && cStencilDisabled && cPlaneMin > vPlaneMin &&
           cSegY0 == vSegY0 && cSegY1 == vSegY1;
}

// A tile vertex's y carries its depth plane in bits 8-11 (gfxhw: y =
// screenY + plane * 256 + the alpha bits above).
static inline int occl_vertex_plane(int y) { return (y >> 8) & 0xF; }

// The x span [L, R] the coverer is guaranteed to fill this eye, in vertex
// units: its tiles shift by sc0 (priority 0) or sc1 (priority 1), so the
// screen [0, width] is covered where both shifted copies would be.
static inline void occl_cover_span(float sc0, float sc1, int width, float *L, float *R)
{
    *L = sc0 > sc1 ? sc0 : sc1;
    *R = (float)width + (sc0 < sc1 ? sc0 : sc1);
}

// A covered tile [x0, x1] on plane `plane`, shifted by sv0 or sv1 (both
// are tried), is hidden when its plane is below the coverer's lowest and
// it lies strictly inside [L, R] with a 1 px margin for fractional
// (Continuous) shifts.
static inline bool occl_tile_hidden(int x0, int x1, int plane, int cPlaneMin, float sv0, float sv1, float L, float R)
{
    if (plane >= cPlaneMin) return false;
    const float svMin = sv0 < sv1 ? sv0 : sv1, svMax = sv0 > sv1 ? sv0 : sv1;
    return (float)x0 + svMin >= L + 1.0f && (float)x1 + svMax <= R - 1.0f;
}

// The same test with the shifts taken out of the loop: for whole x0 and x1
// the two float compares above are x0 >= *x0Min and x1 <= *x1Max. The tile
// loop runs for every tile of a covered section in every pass of both eyes
// (console, 2026-11-16: 1.4 us a tile in Old 3DS mode), so it compares
// whole numbers only.
static inline void occl_hidden_bounds(float sv0, float sv1, float L, float R, int *x0Min, int *x1Max)
{
    const float svMin = sv0 < sv1 ? sv0 : sv1, svMax = sv0 > sv1 ? sv0 : sv1;
    const float lo = L + 1.0f - svMin, hi = R - 1.0f - svMax;
    int a = (int)lo; if ((float)a < lo) a++;      // ceil
    int b = (int)hi; if ((float)b > hi) b--;      // floor
    *x0Min = a; *x1Max = b;
}

static inline bool occl_tile_hidden_int(int x0, int x1, int plane, int cPlaneMin, int x0Min, int x1Max)
{
    return plane < cPlaneMin && x0 >= x0Min && x1 <= x1Max;
}

// floor and ceil of a shift, for the window cull's x span: with a whole x,
// floor(x + s) is x + floor(s) and ceil(x + s) is x + ceil(s)
static inline int occl_floor_int(float v) { int i = (int)v; return (float)i > v ? i - 1 : i; }
static inline int occl_ceil_int(float v)  { int i = (int)v; return (float)i < v ? i + 1 : i; }


// ---- window cull -------------------------------------------------------
// The SNES windows reach the GPU as a stencil (gfxhw S9xCommitWindowLRSection
// draws, per vertical section of constant window edges, rects whose stencil
// byte is (in1 | in2 << 1 | (in1 ^ in2) << 2) << 5, in1/in2 = inside window
// 1/2, left..right inclusive - cliphw ComputeClipWindowsForStenciling), and
// a windowed BG section tests (stencil & inputMask) func ref. A tile whose
// every pixel fails that test draws nothing: skip it. MMX3 ZP's dam keeps a
// full-screen BG3 on the high priority, windowed down to the water: half its
// 928 tiles are stenciled away in every pass of both eyes.

typedef struct {
    int startY, endY;           // rows, inclusive
    int w1L, w1R, w2L, w2R;     // window edges, inclusive (left > right = empty)
} OcclWindow;

static inline int occl_window_mask(int x, int w1L, int w1R, int w2L, int w2R)
{
    const int in1 = (x >= w1L && x <= w1R) ? 1 : 0;
    const int in2 = (x >= w2L && x <= w2R) ? 1 : 0;
    return (in1 | (in2 << 1) | ((in1 ^ in2) << 2)) << 5;
}

// the packed stencil state (gfxhw S9xComputeAndEnableStencilFunction):
// bit 0 enabled, bits 4-6 func (0 NEVER, 1 ALWAYS, 2 EQUAL, 3 NOTEQUAL),
// bits 16-23 ref, bits 24-31 input mask. Only EQUAL / NOTEQUAL are culled.
static inline bool occl_stencil_cullable(unsigned st)
{
    const unsigned func = (st >> 4) & 7u;
    return (st & 1u) && (func == 2u || func == 3u);
}

static inline bool occl_stencil_pass(unsigned st, int stencilByte)
{
    const unsigned func = (st >> 4) & 7u, ref = (st >> 16) & 0xFFu, mask = (st >> 24) & 0xFFu;
    const unsigned v = (unsigned)stencilByte & mask;
    if (func == 2u) return v == ref;
    if (func == 3u) return v != ref;
    return func != 0u;
}

// does any pixel of x in [xa, xb) pass the test under window section w?
// The mask is piecewise constant between the window edges, so only xa and
// the edges inside the span are tried. x outside 0..255 is off-screen.
static inline bool occl_window_span_passes(unsigned st, const OcclWindow *w, int xa, int xb)
{
    if (xa < 0) xa = 0;
    if (xb > 256) xb = 256;
    if (xb <= xa) return false;
    const int edges[5] = { xa, w->w1L, w->w1R + 1, w->w2L, w->w2R + 1 };
    for (int i = 0; i < 5; i++) {
        const int x = edges[i];
        if (x < xa || x >= xb) continue;
        if (occl_stencil_pass(st, occl_window_mask(x, w->w1L, w->w1R, w->w2L, w->w2R))) return true;
    }
    return false;
}

// a tile covering rows [row0, row1) and x [xa, xb) is windowed out when
// every row lies in a drawn window section (ascending, contiguous as
// committed) and no pixel passes; a row no section covers holds whatever
// the stencil held before -> not culled
static inline bool occl_tile_windowed_out(unsigned st, int row0, int row1, int xa, int xb, const OcclWindow *w, int n)
{
    if (row1 <= row0) return false;
    int next = row0;
    for (int i = 0; i < n; i++) {
        if (w[i].endY < next) continue;
        if (w[i].startY > next) return false;
        if (occl_window_span_passes(st, &w[i], xa, xb)) return false;
        next = w[i].endY + 1;
        if (next >= row1) return true;
    }
    return false;
}

// ---- the window cull, one frame's sections prepared for one stencil state
//
// occl_tile_windowed_out walks the sections from the first for every tile
// and tries five edges in each. The sections and the stencil state are the
// same for every tile of a pass, so the map holds, per section, the x
// spans where the test passes (three at most: the mask changes at four
// edges) and, per screen row, the section that covers it. A tile then
// reads its first row's section and compares spans. Same answer as
// occl_tile_windowed_out for sections in ascending rows, as committed.

#define OCCL_WINDOW_MAX 64
#define OCCL_NO_SECTION 0xFF

typedef struct {
    unsigned       st;                          // the stencil state the spans answer for
    int            n;
    unsigned char  rowSec[256];                 // the section covering each row, OCCL_NO_SECTION for none
    short          nextRow[OCCL_WINDOW_MAX];    // the row after the section's last
    unsigned char  spans[OCCL_WINDOW_MAX];      // how many passing spans, 0..3
    short          spanA[OCCL_WINDOW_MAX][3];   // [a, b) inside 0..256
    short          spanB[OCCL_WINDOW_MAX][3];
} OcclWindowMap;

static inline int occl_clamp_x(int x) { return x < 0 ? 0 : (x > 256 ? 256 : x); }

static inline void occl_window_map_build(OcclWindowMap *m, unsigned st, const OcclWindow *w, int n)
{
    if (n > OCCL_WINDOW_MAX) n = OCCL_WINDOW_MAX;
    if (n < 0) n = 0;
    m->st = st;
    m->n = n;
    for (int r = 0; r < 256; r++) m->rowSec[r] = OCCL_NO_SECTION;
    for (int i = 0; i < n; i++) {
        // the pieces of constant mask: between the four edges, in order
        int e[6] = { 0, occl_clamp_x(w[i].w1L), occl_clamp_x(w[i].w1R + 1), occl_clamp_x(w[i].w2L), occl_clamp_x(w[i].w2R + 1), 256 };
        for (int a = 2; a < 5; a++) {
            const int v = e[a]; int b = a - 1;
            while (b >= 1 && e[b] > v) { e[b + 1] = e[b]; b--; }
            e[b + 1] = v;
        }
        int count = 0;
        for (int k = 0; k < 5; k++) {
            const int a = e[k], b = e[k + 1];
            if (b <= a) continue;
            if (!occl_stencil_pass(st, occl_window_mask(a, w[i].w1L, w[i].w1R, w[i].w2L, w[i].w2R))) continue;
            if (count > 0 && m->spanB[i][count - 1] == a) m->spanB[i][count - 1] = (short)b;   // joins the span before
            else { m->spanA[i][count] = (short)a; m->spanB[i][count] = (short)b; count++; }
        }
        m->spans[i] = (unsigned char)count;
        m->nextRow[i] = (short)(w[i].endY + 1);
        int r0 = w[i].startY < 0 ? 0 : w[i].startY, r1 = w[i].endY > 255 ? 255 : w[i].endY;
        for (int r = r0; r <= r1; r++)
            if (m->rowSec[r] == OCCL_NO_SECTION) m->rowSec[r] = (unsigned char)i;
    }
}

// a tile covering rows [row0, row1) and x [xa, xb): windowed out?
static inline bool occl_window_map_out(const OcclWindowMap *m, int row0, int row1, int xa, int xb)
{
    if (row1 <= row0) return false;
    if (xb <= xa) xb = xa = -1;   // an empty x span meets no pixel
    int next = row0;
    for (;;) {
        if ((unsigned)next > 255u) return false;
        const int i = m->rowSec[next];
        if (i == OCCL_NO_SECTION) return false;
        for (int k = 0; k < m->spans[i]; k++)
            if (xa < m->spanB[i][k] && xb > m->spanA[i][k]) return false;
        next = m->nextRow[i];
        if (next >= row1) return true;
    }
}

#endif
