
#ifndef _3DSIMPL_GPU_H_
#define _3DSIMPL_GPU_H_

#include "3dsgpu.h"
#include "occlusion_cull.h"
#include "ibo_cursor.h"
#include "ibo_identity.h"
#include "eye_profile.h"

#define COMPOSE_HASH(vramAddr, pal)   ((vramAddr) << 4) + ((pal) & 0xf)

#define MAX_VERTICES                65534

// backdrop * 2, window_lr, brightness, color math
#define MAX_VERTICES_RECT           (241 * 2 + 241 + 241 + 241)
#define MAX_VERTICES_MODE7_LINE     8192
#define MAX_VERTICES_OBJ            16384   // 128 sprites x up to 64 tiles x 2
#define MAX_VERTICES_MODE7_TILE     16388

#define MAX_VERTICES_QUAD           256

#define LAYERS_COUNT 9

#define MAX_TEXTURE_POSITIONS		16383
#define MAX_HASH					(65536 * 16 / 8)

#define HDMA_PALETTE_VARIANT_CACHE_SIZE 4096

// Boundary between normal tile cache and HDMA variant pool.
// Variant pool size must be >= hash size to avoid collision.
// Boundary must be even (normal cache pairs slot p with alt-frame p^1).
#define MAX_TEXTURE_HASH_POSITIONS ((MAX_TEXTURE_POSITIONS - HDMA_PALETTE_VARIANT_CACHE_SIZE) & ~1)

typedef struct {
    s16 x, y;
} SVector2i;

typedef struct {
    s16 x, y, z;
} SVector3i;

typedef struct {
    s16 x, y, z, w;
} SVector4i;

typedef struct {
	s16 u, v;
} STexCoord2i;

typedef struct {
    float u, v;
} STexCoord2f;

typedef struct {
    float x, y, z, w;
} SVector4f;

typedef struct {
    SVector4f    Position;
	STexCoord2f  TexCoord;
	u32          Color;
	u32          Flags;
} SQuadVertex;

typedef struct {
    SVector3i    Position;
	STexCoord2i  TexCoord;
} STileVertex;

typedef struct {
    SVector2i   Position;
	u32         Color;
} SRectVertex;

// One Mode 7 scanline: z is 0, w carries the row's perspective factor
// (3dsmode7persp.h) that scales its stereo shift; the right-hand vertex's
// y is -16384 so the shader knows the pair is a scanline.
typedef struct {
    SVector4i    Position;
	STexCoord2f  TexCoord;
} SMode7LineVertex;

typedef struct {
    SVector4i	Position;
} SMode7TileVertex;

typedef enum 
{
    LAYER_BG0,
    LAYER_BG1,
    LAYER_BG2,
    LAYER_BG3,
    LAYER_OBJ,
    LAYER_BACKDROP,
    LAYER_COLOR_MATH, // main target
    LAYER_BRIGHTNESS, // main target
    LAYER_WINDOW_LR, // depth target
} LAYER_ID; // keep this order!

typedef enum
{
    VS_BACKDROP_SUB,    
	VS_BACKDROP_MAIN,
	VS_CLIP_TO_BLACK,
	VS_COLOR_MATH,
} VERTICAL_SECTION_ID;

typedef union {
    u64 packed;
    struct {
        u32 color;
        u32 v2; // depth for backdrop, stencil for color math
    };
} DrawableSectionValue;

typedef union {
    u16 packed;
    struct {
        u8 alphaBlending;
        u8 textureEnv;
    };
} DrawableSectionRenderState;

typedef struct 
{
	DrawableSectionValue value;
	DrawableSectionRenderState state;

    u16 	startY;
    u16 	endY;
} DrawableVerticalSection;


typedef struct 
{
    SGPURenderState     state;

    u16                 from;
    u16                 count;

    SGPU_VBO_ID         vboId;
    bool                onSub;
    // BG occlusion cull (occlusion_cull.h): set for a BG tile section
    bool                fullOpaque;     // every tile the walk emitted was opaque, none blank or sliced
    s8                  planeMin, planeMax;   // the BG's two priority planes (gfxhw depth tables)
    u16                 segY0, segY1;   // the vertical segment the walk covered
} SLayerSection;

typedef struct 
{
    u32             bufferOffset;

    u16             sectionsByTarget[2];
    u16             verticesByTarget[2];
    u16             sectionsTotal;
    u16             sectionsMax;
    u16             sectionsOffset;
    u16             sectionsSkipped;

    LAYER_ID        id;
    bool            m7Tile0;
} SLayer;

typedef struct
{
    SLayer          layers[LAYERS_COUNT];
    LAYER_ID        layersByTarget[2][LAYERS_COUNT];

    SLayerSection   *sections;
    void            *ibo;
    u32             iboUsed;        // index entries the frame's tiled layers may write (partial flush)
    bool            iboDirty;       // indices written since the buffer was last flushed
    unsigned int    iboCursor;      // ibo_cursor.h: the next free entry past the fixed ranges, back to 0 at the frame's end

    u32             sizeInBytes;

    u16             verticesTotal;
    u16             sectionsSizeInBytes;
    u16             sectionsMax;

    u8              layersTotalByTarget[2];

    bool            anythingOnSub;
    bool            hasSkippedSections;

    // true when obj and bg0-bg3 can skip indexed batching in the tiled pass
    bool            useDrawArraysForTiledLayers;
} SLayerList;

typedef struct
{
    bool            enabled;
    bool            dirty;
} SRender2xState;

typedef struct
{
    u32             stamp;      // GFX.PaletteFrame* value at decode time (0 = never decoded)
    u16             pos;        // atlas texture position (0 = unassigned)
    u16             _pad;
} STileCacheEntry;

typedef struct
{
    // one entry per (VRAM tile, palette): the atlas position the tile was
    // decoded into and the palette stamp it was decoded with. They used to
    // be two tables (u16 positions here, u32 stamps in GFX.VRAMPaletteFrame)
    // and every tile lookup touched a cache line in each; now it is one
    // 8-byte entry, one line. 1 MB.
    STileCacheEntry tileCache[MAX_HASH + 1];
    int             vramCacheTexturePositionToHash[MAX_TEXTURE_HASH_POSITIONS]; // 4*MAX_TEXTURE_HASH_POSITIONS bytes

    SLayerList      layerList;

    u32             newCacheTexturePosition;

    u16             mode7FrameCount;

    GPU_TEXCOLOR    mode7TextureFormat;
    bool            mode7SectionsModified[4];
    bool            mode7TilesModified;

    unsigned        shadowDraws;     // drop shadow draw calls since the last [perf][frame] line (both eyes)
    int             shadowLoadTier;  // the Blur Auto load tier the shadow/glow controller saw (0 Full, 1 Light, 2 Off)
    unsigned        glowDraws;       // glow draw calls since the last [perf][frame] line
    u64             fxTicks;         // CPU ticks spent submitting the shadow/glow phase since the last [perf][frame] line
    u64             coreTicks;       // ...in the SNES core (S9xMainLoop)
    u64             ppuTicks;        // ...of which the PPU layer walk (S9xUpdateScreenHardware: tiles to vertices)
    u64             flushTicks;      // ...inside C3D_FrameEnd (the linear-heap cache flush, perf line flush=)
    u64             gpuWaitLast;     // the last C3D_FrameBegin's wait alone (gpu_pressure.h)
    u64             gpuWaitTicks;    // ...inside C3D_FrameBegin waiting for the previous frame's GPU work (gpuwait=)
    // GPU busy time (gpu=): from the frame's first command-list submission
    // (a FrameSplit or the FrameEnd) to the last P3D event, timestamped by a
    // small thread waiting on it - the wait above only shows what spills
    // past the CPU's frame, this is the PICA's actual duration
    u64             gpuSubmitTick;   // this frame's first submission (0 = none yet)
    volatile u64    gpuDoneTick;     // the latest P3D event's tick (the P3D thread writes it)
    u64             gpuBusyLast;     // the previous frame's busy span
    u64             gpuBusyTicks;    // summed over the drawn frames of the perf window
    u32             gpuBusyFrames;   // ...and how many
    u32             drawCallsLast;   // the last frame's draw calls (gpu3dsDraw) and vertices submitted
    u32             drawVertsLast;
    u32             drawCalls;       // ...summed over the perf window (draws=/verts= per frame)
    u32             drawVerts;
    u32             bgTiles[4];      // BG tiles the PPU walk emitted this frame (the 8x8 full-tile path)...
    u32             bgOpaque[4];     // ...and how many of them had no transparent pixel
    u32             bgTilesLast[4], bgOpaqueLast[4];   // the last frame's, for the probe step line
    u32             bgWalkTiles, bgWalkOpaque, bgWalkBlank, bgWalkSliced;   // one BG walk's counts (reset at its commit)
    u32             walkRowTiles, walkOtherTiles, walkSlices;   // the perf window's BG tiles by walk (row at a time / tile by tile) and its gap slices
    u32             walkFillTiles;   // ...of the row walk's, those of a BG that closes priority gaps
    u32             culledTiles, culledTilesLast, culledTilesWin;
    OcclWindow      winSec[64];      // the window sections drawn into the stencil this frame (window cull)
    int             winSecCount;     // ...how many, -1 when more than fit (no window cull then)
    unsigned int    winSecGen;       // ...and a count that moves each time they are recorded again (the window maps' key)
      // BG tiles the occlusion cull skipped this / last frame (every pass, both eyes)
    u64             drawTicks;       // ...submitting the eyes' layer passes (gpu3dsDrawSnesScreen, both eyes)
    u64             drawRightTicks;  // ...of which the right eye's pass (perf line drawR=)
    u64             scratchTicks;    // ...of which deciding and building the layer scratch images (scratch=)
    u64             splitTicks;      // ...inside the mid-frame command list splits (split=)
    u32             flushCalls;      // GSP cache flush calls for the frame's buffers, the whole window (fcalls=)
    u64             flushCallTicks;  // ...the time inside those calls (fus=) and the bytes they covered (fkb=)
    u64             flushBytes;
    u64             atlasFlushTicks; // ...of which the tile atlas's dirty range (atlas=us/kb)
    u64             atlasFlushBytes;
    u64             splitGxTicks;    // inside C3D_FrameSplit itself, the splits' flushes left out (splitgx=)
    u32             flushSvcFails;   // direct kernel flushes that failed and went through the GSP service (svcfail=)
    u32             cutDraws;        // draws that ran under a cut rectangle (cover_scissor.h), the whole window (cut draws=)
    u64             cutPx;           // ...and the pixels of those rectangles, summed (cut kpx=)
    u32             cutSkips;        // ...of those draws, the ones not made: the cut left nothing of the target (cut skip=)
    EyeProfile      eyeProf;         // where an eye's pass spends its time, sampled (perf line [perf][eye])
    bool            probeDumpDraws;  // GPU Cost Probe: log every gpu3dsDraw of this frame (cleared at FrameEnd)
    bool            stereoOnLastFrame; // the 3D slider was up on the last drawn frame
    int             shadowSoftLevel; // Shadow Quality (shadow_auto.h): the Soft Edge level this frame
    float           shadowAlphaMul;  // ...and the fade multiplier on the shadow's alpha (1 = as set)
    int             glowLoadDrop;    // Glow Quality (glow_auto.h): levels taken off the Halo/Spread this frame
    float           glowGainMul;     // ...and the crossfade multiplier on the glow's gain (1 = as set)
    int             glowRelRef;      // Threshold Relative (glow_relative.h): this frame's alpha-test reference
    float           glowRelGain;     // ...and its gain multiplier (1 in a bright scene)
    int             glowRelBright;   // the tracked scene bright, for the perf line
    bool            blurAutoOff;    // Blur Quality "Auto, Off under load": the ghost passes are skipped
    bool            blurAutoLight;  // Blur Quality Auto verdict (issue #71): true while
                                    // the frame loop reports load - fed per emulated
                                    // frame from 3dsblurauto.h, read by the ghost passes
    SRender2xState  render2x;       // 512px internal SNES render path:
                                    // true hires for Mode 5, finer Mode 7 sampling, doubled geometry elsewhere
    int             renderWidth;    // 512 when render2x.enabled, else 256
} SGPU3DSExtended;

extern SGPU3DSExtended GPU3DSExt;

// the frame's cache flushes go through here and the perf line counts them
// (fcalls=, [perf][flush]). On the console the kernel call is made directly:
// GSPGPU_FlushDataCache is a round trip to the GSP service that ends in this
// same call, and the round trip measured about 115 us each in Old mode
// whatever the size, 1.5 ms of a drawn frame at 13 calls (console log of
// 2026-11-15). Emulators keep the service call: Citra has no
// FlushProcessDataCache and fills its log (same rule as 3dssound.cpp)
#ifdef PROBE_FLUSH_TRACE
extern bool g_flushTrace;
extern void log3dsWrite(const char *fmt, ...);
#endif
static inline void gpu3dsFlushCache(const void *data, u32 bytes)
{
#ifdef PROBE_FLUSH_TRACE
    if (g_flushTrace) log3dsWrite("[probe][flush] %p %u bytes", data, (unsigned)bytes);
#endif
    const u64 t0 = svcGetSystemTick();
    if (!GPU3DS.isReal3DS)
        GSPGPU_FlushDataCache(data, bytes);
    else if (R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)data, bytes))) {
        // never seen; the service call keeps the frame right and svcfail=
        // in the perf line tells
        GSPGPU_FlushDataCache(data, bytes);
        GPU3DSExt.flushSvcFails++;
    }
    GPU3DSExt.flushCalls++;
    GPU3DSExt.flushCallTicks += svcGetSystemTick() - t0;
    GPU3DSExt.flushBytes += bytes;
}

void gpu3dsDeallocLayers();
void gpu3dsResetLayerSectionLimits(SLayerList *list);
void gpu3dsInitLayers();
void gpu3dsPrepareSnesScreenForNextFrame();
void gpu3dsDrawSnesScreen();
void gpu3dsCommitLayerSection(SGPU_VBO_ID vboId, LAYER_ID id, SGPURenderState *state, bool sub = false, bool reuseVertices = false);

void gpu3dsSetMode7TexturesPixelFormat(GPU_TEXCOLOR fmt);

void gpu3dsInitializeMode7Vertexes();

void gpu3dsAddQuadRect(float x0, float y0, float x1, float y1, u16 wx, u16 wy, int z, u32 fillColor, u32 borderColor = 0, u8 borderSize = 0);

inline u16 __attribute__((always_inline)) gpu3dsGetValueWithinLimit(u16 value, u32 from, u32 max) {
    return (from + value > max) ? (max - from) : value;
}

inline void __attribute__((always_inline)) gpu3dsAddQuadVertexes(
    float x0, float y0, float x1, float y1,
    STexCoord2f tl, STexCoord2f tr, STexCoord2f bl, STexCoord2f br,
    float z, int color = 0)
{
    SVertexList *list = &GPU3DS.vertices[VBO_SCREEN];
    SQuadVertex *vertices = &((SQuadVertex *) list->data)[list->from + list->count];

	vertices[0].Position = {x0, y0, z, 1};
	vertices[1].Position = {x1, y0, z, 1};
	vertices[2].Position = {x0, y1, z, 1};

	vertices[3].Position = {x1, y1, z, 1};
	vertices[4].Position = {x0, y1, z, 1};
	vertices[5].Position = {x1, y0, z, 1};

	vertices[0].TexCoord = tl;
	vertices[1].TexCoord = tr;
	vertices[2].TexCoord = bl;

	vertices[3].TexCoord = br;
	vertices[4].TexCoord = bl;
	vertices[5].TexCoord = tr;

	u32 colorSwapped = __builtin_bswap32(color);

    vertices[0].Color = colorSwapped;
    vertices[1].Color = colorSwapped;
    vertices[2].Color = colorSwapped;

    vertices[3].Color = colorSwapped;
    vertices[4].Color = colorSwapped;
    vertices[5].Color = colorSwapped;

    list->count += 6;
}

inline void __attribute__((always_inline)) gpu3dAddSubTextureQuadVertexes(
    float x0, float y0, float x1, float y1,
    const Tex3DS_SubTexture* subTex, int origWidth, int origHeight, int textureWidth, int textureHeight,
    float z, u32 color)
{
    if (!Tex3DS_SubTextureRotated(subTex)) {
        float top_u, top_v, bot_u, bot_v;
        Tex3DS_SubTextureTopLeft(subTex, &top_u, &top_v);
        Tex3DS_SubTextureBottomLeft(subTex, &bot_u, &bot_v);

        float tx0 = top_u * textureWidth;
        float ty0 = top_v * textureHeight;

        // If Top > Bottom, we are traversing memory backwards (common in 3DS)
        float dirY = (bot_v * textureHeight > ty0) ? 1.0f : -1.0f;
        float tx1 = tx0 + origWidth;
        float ty1 = ty0 + (origHeight * dirY);

        STexCoord2f tl = { tx0, ty0 };
        STexCoord2f tr = { tx1, ty0 };
        STexCoord2f bl = { tx0, ty1 };
        STexCoord2f br = { tx1, ty1 };

        gpu3dsAddQuadVertexes(x0, y0, x1, y1, tl, tr, bl, br, z, color);
    }
    else {
        float tl_u, tl_v, tr_u, tr_v, bl_u, bl_v, br_u, br_v;
        Tex3DS_SubTextureTopLeft(subTex, &tl_u, &tl_v);
        Tex3DS_SubTextureTopRight(subTex, &tr_u, &tr_v);
        Tex3DS_SubTextureBottomLeft(subTex, &bl_u, &bl_v);
        Tex3DS_SubTextureBottomRight(subTex, &br_u, &br_v);

        STexCoord2f tl = { tl_u * textureWidth, tl_v * textureHeight };
        STexCoord2f tr = { tr_u * textureWidth, tr_v * textureHeight };
        STexCoord2f bl = { bl_u * textureWidth, bl_v * textureHeight };
        STexCoord2f br = { br_u * textureWidth, br_v * textureHeight };

        gpu3dsAddQuadVertexes(x0, y0, x1, y1, tl, tr, bl, br, z, color);
    }
}

inline void __attribute__((always_inline)) gpu3dsAddSimpleQuadVertexes(
    float x0, float y0, float x1, float y1,
    float tx0, float ty0, float tx1, float ty1,
    float z, int color = 0)
{
    STexCoord2f tl = {tx0, ty0};
    STexCoord2f tr = {tx1, ty0};
    STexCoord2f bl = {tx0, ty1};
    STexCoord2f br = {tx1, ty1};

    gpu3dsAddQuadVertexes(x0, y0, x1, y1, tl, tr, bl, br, z, color);
}

inline void __attribute__((always_inline)) gpu3dsAddRectangleVertexes(s16 x0, s16 y0, s16 x1, s16 y1, u32 color)
{
    SVertexList *list = &GPU3DS.vertices[VBO_SCENE_RECT];
    SRectVertex *vertices = &((SRectVertex *) list->data)[list->from + list->count];

    // using -1 for non-tile detection in shader
    vertices[0].Position = (SVector2i){x0, y0};
    vertices[1].Position = (SVector2i){x1, y1};

    u32 swappedColor = __builtin_bswap32(color);
    vertices[0].Color = swappedColor;
    vertices[1].Color = swappedColor;

    list->count += 2;
}


inline void __attribute__((always_inline)) gpu3dsAddTileVertexes(
    s16 x0, s16 y0, s16 x1, s16 y1,
    s16 tx0, s16 ty0, s16 tx1, s16 ty1,
    s16 z)
{
    SVertexList *list = &GPU3DS.vertices[VBO_SCENE_TILE];
    STileVertex *vertices = &((STileVertex *) list->data)[list->from + list->count];

    vertices[0].Position = (SVector3i){x0, y0, z};
    vertices[1].Position = (SVector3i){x1, y1, z};

    vertices[0].TexCoord = (STexCoord2i){tx0, ty0};
    vertices[1].TexCoord = (STexCoord2i){tx1, ty1};

    list->count += 2;
}

inline void __attribute__((always_inline)) gpu3dsAddObjTileVertexes(
    s16 x0, s16 y0, s16 x1, s16 y1,
    s16 tx0, s16 ty0, s16 tx1, s16 ty1,
    s16 z)
{
    SVertexList *list = &GPU3DS.vertices[VBO_SCENE_OBJ];
    STileVertex *vertices = &((STileVertex *) list->data)[list->from + list->count];

    vertices[0].Position = (SVector3i){x0, y0, z};
    vertices[1].Position = (SVector3i){x1, y1, z};

    vertices[0].TexCoord = (STexCoord2i){tx0, ty0};
    vertices[1].TexCoord = (STexCoord2i){tx1, ty1};

    list->count += 2;
}

inline void __attribute__((always_inline)) gpu3dsAddMode7LineVertexes(
    s16 x0, s16 y0, s16 x1, s16 y1, s16 perspW,
    float tx0, float ty0, float tx1, float ty1)
{
    SVertexList *list = &GPU3DS.vertices[VBO_SCENE_MODE7_LINE];
    SMode7LineVertex *vertices = (SMode7LineVertex *) list->data + list->from + list->count;

    vertices[0].Position = (SVector4i){x0, y0, 0, perspW};
    vertices[1].Position = (SVector4i){x1, y1, 0, perspW};

    vertices[0].TexCoord = {tx0, ty0};
    vertices[1].TexCoord = {tx1, ty1};

    list->count += 2;
}


inline void __attribute__((always_inline)) gpu3dsSetMode7TileModified(int idx, u8 data)
{
    SMode7TileVertex *m7vertices = &((SMode7TileVertex *)GPU3DS.vertices[VBO_MODE7_TILE].data) [idx];

    m7vertices[0].Position.w = GPU3DSExt.mode7FrameCount;
    m7vertices[0].Position.z = data;

    GPU3DSExt.mode7TilesModified = true;
    GPU3DSExt.mode7SectionsModified[idx >> 12] = true;
}

#endif
