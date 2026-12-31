
#ifndef _3DSGPU_H_
#define _3DSGPU_H_

#include "stereo_fog.h"
#include "3dsmode7persp.h"
#include "flush_span.h"
#include <3ds.h>
#include <citro3d.h>
#include <tex3ds.h>
#include "gfx.h"
#include "3dslog.h"

#define BW_STENCIL      32
#define BW_TEX_BIND     5
#define BW_TARGET       4   // TARGET_COUNT is 8 (the glow target), TARGET_UNSET = 8
#define BW_ALPHA_BLEND  4
#define BW_TEX_ENV      4
#define BW_ALPHA_TEST   4
#define BW_TEX_OFFSET   2
#define BW_DEPTH_TEST   2
#define BW_SHADER       2

#define PACKED_MASK(width, offset) (((1ULL << (width)) - 1ULL) << (offset))

// The enum bit-fields below are byte-sized types (devkitARM's short
// enums), so a field must not straddle a byte: the layout keeps every
// byte's fields adding up to at most 8, with explicit padding.
//   byte 4: textureBind 5 + depthTest 2 + pad 1
//   byte 5: target 4 + alphaBlending 4
//   byte 6: textureEnv 4 + alphaTest 4
//   byte 7: textureOffset 2 + shader 2 + pad 4
#define OFF_STENCIL      0
#define OFF_TEX_BIND     (OFF_STENCIL + BW_STENCIL)
#define OFF_DEPTH_TEST   (OFF_TEX_BIND + BW_TEX_BIND)
#define OFF_TARGET       (OFF_DEPTH_TEST + BW_DEPTH_TEST + 1)
#define OFF_ALPHA_BLEND  (OFF_TARGET + BW_TARGET)
#define OFF_TEX_ENV      (OFF_ALPHA_BLEND + BW_ALPHA_BLEND)
#define OFF_ALPHA_TEST   (OFF_TEX_ENV + BW_TEX_ENV)
#define OFF_TEX_OFFSET   (OFF_ALPHA_TEST + BW_ALPHA_TEST)
#define OFF_SHADER       (OFF_TEX_OFFSET + BW_TEX_OFFSET)

#define PACKED_MASK_STENCIL      PACKED_MASK(BW_STENCIL,     OFF_STENCIL)
#define PACKED_MASK_TEX_BIND     PACKED_MASK(BW_TEX_BIND,    OFF_TEX_BIND)
#define PACKED_MASK_TARGET       PACKED_MASK(BW_TARGET,      OFF_TARGET)
#define PACKED_MASK_ALPHA_BLEND  PACKED_MASK(BW_ALPHA_BLEND, OFF_ALPHA_BLEND)
#define PACKED_MASK_TEX_ENV      PACKED_MASK(BW_TEX_ENV,     OFF_TEX_ENV)
#define PACKED_MASK_ALPHA_TEST   PACKED_MASK(BW_ALPHA_TEST,  OFF_ALPHA_TEST)
#define PACKED_MASK_TEX_OFFSET   PACKED_MASK(BW_TEX_OFFSET,  OFF_TEX_OFFSET)
#define PACKED_MASK_DEPTH_TEST   PACKED_MASK(BW_DEPTH_TEST,  OFF_DEPTH_TEST)
#define PACKED_MASK_SHADER       PACKED_MASK(BW_SHADER,      OFF_SHADER)


#define DISPLAY_TRANSFER_FMT GX_TRANSFER_FMT_RGB8

#define DISPLAY_TRANSFER_FLAGS \
	(GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
	GX_TRANSFER_IN_FORMAT(DISPLAY_TRANSFER_FMT) | GX_TRANSFER_OUT_FORMAT(DISPLAY_TRANSFER_FMT) | \
	GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

#define IOD_MAX_PIXELS 8.0f
// scales every layer's parallax (issue #22): stronger effect and more
// 1px slider steps per depth; edge crop and the pause overlay follow it
#define STEREO_PARALLAX_SCALE 1.0f

#define STENCIL_TEST_DISABLED 16
#define STENCIL_TEST_ENABLED_WINDOWING_DISABLED 1

#define SCREEN_TARGET_COUNT  3

typedef enum {
    SCREEN_TARGET_LEFT,
    SCREEN_TARGET_RIGHT,
    SCREEN_TARGET_BOTTOM
} SCREEN_TARGET;

typedef enum {
    EMUSTATE_EMULATE = 1,
    EMUSTATE_PAUSEMENU = 2,
    EMUSTATE_END = 3
} EMUSTATE;

typedef enum { 
    SPROGRAM_SCREEN, 
    SPROGRAM_TILES, 
    SPROGRAM_MODE7, 
    SPROGRAM_COUNT,
} SGPU_SHADER_PROGRAM;

typedef enum {
    ULOC_PROJECTION,
    ULOC_TEX_SCALE,
    ULOC_TEX_OFFSET,
    ULOC_UPDATE_FRAME,
    ULOC_STEREO_IOD,
    ULOC_STEREO_DIM,
    ULOC_STEREO_IOD2,
    ULOC_MODE7_PERSP,
    ULOC_GLOW_PAL,
    ULOC_STEREO_FOG,
    ULOC_STEREO_GHOST,
    ULOC_COUNT
} SGPU_SHADER_ULOC;

typedef enum
{
    TARGET_SNES_MAIN,
	TARGET_SNES_SUB,
	TARGET_SNES_DEPTH,
	TARGET_SNES_MODE7_FULL,
    TARGET_SNES_MODE7_TILE_0,
    TARGET_SNES_GLOW,           // quarter-res glow spread (issue #77), same index as SNES_GLOW
	TARGET_SCREEN_GAME,
    TARGET_SCREEN_SECOND,
    TARGET_COUNT,
} SGPU_TARGET_ID;

typedef enum
{
    // --- Ingame Textures ---
    SNES_MAIN,
    SNES_SUB,
	SNES_DEPTH,
	SNES_MODE7_FULL,
	SNES_MODE7_TILE_0,
	SNES_GLOW,                  // 128x64 RGBA8: the glow pass at quarter res, bilinear-magnified back (spread)
	SNES_MAIN_RIGHT,            // retained right-eye main screen (stereo)
	SNES_GLOW_RIGHT,            // the right eye's own glow target: Persistence decays per EYE, not per pass (optional, 16 KB)
	SNES_TILE_CACHE,
    SNES_MODE7_TILE_CACHE,
    
    // --- UI Textures ---
    UI_OVERLAY,
    UI_BG_GAME,
    UI_BG_SECOND,
    UI_SPLASH,
    UI_NOTIF_MSG,
    UI_NOTIF_FPS,
    UI_SCANLINE,

    // the layer scratch images (layer_scratch.h): no memory of its own, a
    // 512x256 window that slides over the Mode 7 texture's 2 MB
    SNES_SCRATCH,

    TEX_COUNT,
} SGPU_TEXTURE_ID;

typedef enum 
{
    TEX_ENV_REPLACE_COLOR,
    TEX_ENV_REPLACE_TEXTURE0,
    TEX_ENV_REPLACE_TEXTURE0_COLOR_ALPHA,
    TEX_ENV_REPLACE_TEXTURE0_VERTEX_ALPHA,
    TEX_ENV_BLEND_COLOR_TEXTURE0,
    TEX_ENV_MODULATE_COLOR,
    TEX_ENV_UNSET,
} SGPU_TEX_ENV;

typedef enum 
{
    ALPHA_TEST_DISABLED,
    ALPHA_TEST_NE_ZERO,
    ALPHA_TEST_GTE_0_5,
    ALPHA_TEST_GTE_1_0,
    ALPHA_TEST_UNSET,
} SGPU_ALPHA_TEST;

typedef enum 
{
    ALPHA_BLENDING_DISABLED,
    ALPHA_BLENDING_ENABLED,
    ALPHA_BLENDING_KEEP_DEST_ALPHA,
    ALPHA_BLENDING_ADD,
    ALPHA_BLENDING_ADD_DIV2,
    ALPHA_BLENDING_SUB,
    ALPHA_BLENDING_SUB_DIV2,
    // src-alpha blend on RGB but dest alpha untouched: the SNES_MAIN/SUB
    // alpha channel is the color-math mask, and clobbering it with the
    // ghosts' low alpha blacked out whole layers whenever a scene enabled
    // color math (dialog boxes) — DST_ALPHA-based blends read it back
    ALPHA_BLENDING_GHOST,
    ALPHA_BLENDING_UNSET,
} SGPU_ALPHA_BLENDINGMODE;

typedef enum {
    SGPU_STATE_DISABLED,
    SGPU_STATE_ENABLED,
    SGPU_STATE_UNSET,
} SGPU_STATE;

typedef enum {
    TOP_MODE_2D   = 0,
    TOP_MODE_3D   = 1,
    TOP_MODE_WIDE = 2,
} SGPU_TOP_MODE;

typedef enum
{
    VBO_SCENE_RECT,
    VBO_SCENE_TILE,
    VBO_SCENE_OBJ,
    VBO_SCENE_MODE7_LINE,
    VBO_MODE7_TILE,
    VBO_SCREEN,
    VBO_COUNT,
} SGPU_VBO_ID;

typedef enum
{
    PROFILING_OFF,
    PROFILING_CORE,
    PROFILING_ALL,
} SGPU_PROFILING_MODE;

typedef struct
{   
    u32                     param;
    SGPU_TEXTURE_ID         id;
    GPU_TEXCOLOR            fmt;
    u16                     width;
    u16                     height;
} SGPUTextureConfig;

typedef struct
{
	C3D_Mtx                 projection;
    C3D_Tex                 tex;
    C3D_RenderTarget        *target;
    SGPU_TEXTURE_ID         id;

    float                   scale[4];
} SGPUTexture;

typedef struct {
	DVLB_s 				*dvlb;
	shaderProgram_s 	shaderProgram;
} SGPUShader;

typedef struct
{
  GPU_FORMATS format;
  int count;
} AttrInfoFormat;

typedef struct
{
    SGPU_VBO_ID         id;
    int                 sizeInBytes;
    int                 vertexSize;
    int                 totalAttributes;
    AttrInfoFormat      attrFormat[4];
} SVertexListInfo;

typedef struct
{
    C3D_AttrInfo        attrInfo;

    void                *data;
    void                *data_base;
    
    u32                 sizeInBytes;
    u32                 vertexSize;
    int                 count;
    int                 from;
    
    GPU_Primitive_t     primitive;
    SGPU_VBO_ID         id;
    bool                flip;
    FlushSpan           flush;      // flush_span.h: what the list still owes the GPU
} SVertexList;

typedef union {
    struct {
        u32 stencilTest;
        // byte 4
        SGPU_TEXTURE_ID textureBind : BW_TEX_BIND; // max enum value = 31
        SGPU_STATE depthTest : BW_DEPTH_TEST;
        u8 _pad0 : 1;
        // byte 5
        SGPU_TARGET_ID target : BW_TARGET;         // TARGET_UNSET = 8 needs the 4th bit
        SGPU_ALPHA_BLENDINGMODE alphaBlending : BW_ALPHA_BLEND;
        // byte 6
        SGPU_TEX_ENV textureEnv : BW_TEX_ENV; // max enum value = 7
        SGPU_ALPHA_TEST alphaTest : BW_ALPHA_TEST;
        // byte 7
        SGPU_STATE textureOffset : BW_TEX_OFFSET;
        SGPU_SHADER_PROGRAM shader : BW_SHADER;
        u8 _pad1 : 4;
    };
    u64 packed;
} SGPURenderState;

_Static_assert(sizeof(SGPURenderState) == 8, "SGPURenderState is not 64-bits!");

typedef struct
{
    SGPUTexture                 textures[TEX_COUNT];
    SVertexList                 vertices[VBO_COUNT];
    SGPUShader                  shaders[SPROGRAM_COUNT];

    SGPURenderState             currentRenderState;
    SGPURenderState             appliedRenderState;

    C3D_Mtx                     projectionTopScreen;
    C3D_Mtx                     projectionBottomScreen;

    C3D_RenderTarget            *screenTargets[SCREEN_TARGET_COUNT];
    SGPU_VBO_ID                 currentVboId;

    u32                         currentRenderTargetDim;
    u32                         currentTextureDim;

    // stereo layer parallax (SNES px per depth plane) for the CURRENT eye's
    // layer pass; 0 when 3D is off. applied* mirrors what the tiles shader
    // uniform last received (re-sent on change or shader rebind).
    float                       stereoParallax;      // current P0 shift
    float                       stereoParallaxP1;    // current P1 shift
    float                       stereoParallaxBnd;   // current plane boundary
    float                       stereoParallaxApplied[4];   // the last (p0, p1, boundary, shadowY) sent; [0] = NaN sentinel after a reset
    float                       stereoPrioDimP0;
    float                       stereoPrioDimP1;
    float                       stereoPrioDimP2;
    float                       stereoPrioDimP3;
    float                       stereoPrioDimApplied;
    // upper depth tiers (issue #60: OBJ per-priority): shifts for tiers
    // 2/3 plus the 1/2 and 2/3 boundaries. BG layers park the boundaries
    // at STEREO_TIER_PARKED so only tiers 0/1 ever match.
    float                       stereoParallaxT2;
    float                       stereoParallaxT3;
    float                       stereoParallaxBnd12;
    float                       stereoParallaxBnd23;
    float                       stereoParallaxHiApplied;
    // Mode 7 perspective (issue #62): the profile's strength (0..1) and the
    // value the shader currently holds - set per layer draw, 0 off Mode 7
    float                       stereoMode7Persp;   // the profile's gauge 0..8
    float                       stereoMode7Fx;      // 1 = fade/haze/blur by distance on the plane
    int                         stereoShadowRows;   // drop shadow rows mask (issue #77)
    int                         stereoShadowX, stereoShadowY;
    int                         stereoShadowColor;  // palette index (stereo_shadow.h)
    int                         stereoShadowAlpha;  // opacity gauge 1..7 (eighths)
    int                         stereoShadowFade;   // 1 = lighter with the depth gap to the receiver
    int                         stereoShadowSoft;   // soft edge level 0..2
    int                         stereoShadowQuality; // 0 Full, 1 Auto, 2 Auto Off under load
    int                         stereoGlowRows, stereoGlowThresh, stereoGlowStrength, stereoGlowSoft, stereoGlowColor;   // glow per row (stereo_glow.h)
    int                         stereoGlowPal;      // sprite palettes that glow, 8-bit mask
    int                         stereoGlowSpread;   // 0..3 (stereo_glow.h)
    int                         stereoGlowSource;   // 0 marked rows, 1 whole screen
    int                         stereoGlowQuality;  // 0 Full, 1 Auto
    int                         stereoGlowRelative; // 0 absolute threshold, 1 relative to the palette bright
    int                         stereoGlowPersist;  // 0..3 quarters of the last glow kept
    float                       stereoShadowOffY;   // the y offset the stereoIOD uniform's w holds (0 outside the shadow phase)
    float                       glowPalSet[2];      // (mask, enable) the tile shader holds; (255, 0) = no-op (z = ghostPassFlag)
    float                       stereoFogSet[4];    // per-tier fade/haze amount the tile shader holds (stereo_fog.h); 0 = no-op
    float                       stereoGhostSet[4];  // per-tier blur ghost alpha the tile shader holds; read only in a ghost pass
    float                       ghostPassFlag;      // glowPal.z: 1 while a ghost pass draws
    float                       tierCascadeFlag;    // glowPal.w: 1 when the four stereo tiers differ (shift, dim, fog or ghost),
                                                    // 0 when tier 0 fits every vertex and the shader skips the cascade
    float                       mode7PerspApplied;  // composite key of mode7PerspSet
    float                       mode7PerspSet[4];   // (k, gain, fog, ghost) the shader holds
    // Partial end-of-frame flush (docs/perf-backlog.md B1): the CPU-written
    // range of the two linear tile caches this frame, in texels of the
    // atlas (lo > hi = clean). The GPU reads them through the data cache
    // only after a GSPGPU_FlushDataCache of what changed; citro3d's
    // default flushes the whole linear heap instead (31 MB, 0.3-1.1 ms).
    u32                         tileCacheDirtyLo, tileCacheDirtyHi;
    bool                        mode7CacheDirty;
    // true while the RIGHT eye's layer pass renders (into SNES_MAIN_RIGHT)
    bool                        stereoRightPass;
    // true while a layer scratch image is being built (layer_scratch.h):
    // draws aimed at the sub screen land on SNES_SCRATCH's current slot
    bool                        scratchBuild;
    bool                        stereoRightShared;   // right pass skipped this frame (flat profile, no shadows): composite reads SNES_MAIN for both eyes
    // false when the optional right-eye VRAM texture failed to allocate;
    // gates the whole stereo path off (gpu3dsGetIOD returns 0)
    bool                        stereoTexAvailable;
    bool                        glowRightAvailable; // SNES_GLOW_RIGHT allocated
    bool                        glowTexAvailable;   // SNES_GLOW allocated (Glow Spread); allocated last, optional
    // signed slider factor for the CURRENT eye's layer pass: +slider for
    // the left eye, -slider for the right (positive layer depth then pops
    // out of the screen), 0 with 3D off. Per-layer parallax =
    // stereoEyeIOD * stereoLayerDepth[LAYER_ID] (px, set between draws).
    float                       stereoEyeIOD;
    float                       stereoLayerDepth[8];
    // sprite priority 2/3 depths (issue #60: OBJ per-priority; priorities
    // 0/1 live in stereoLayerDepth/P1[LAYER_OBJ] like the BGs)
    float                       stereoLayerDepthOBJHi[2];
    // priority-1 depth per layer (issue #60); mirrors stereoLayerDepth
    // until the editor exposes separate gauges
    float                       stereoLayerDepthP1[8];
    // z boundary between a BG's priority planes (d0/d1 from gfxhw's
    // depth tables, in the shader's d/32 space - c_depth.x is 0.03125);
    // 0 = no split
    float                       stereoPrioZBoundary[8];
    // the depth plane each BG priority writes this mode (d0/d1 of the
    // same tables, row order bg*2+prio): the drop shadow's receiver test
    int                         stereoBgPlane[8];
    // atmospheric depth cues (0..8 each), anchored on the focus zone
    // [stereoFocusBack..stereoFocusFront]: layers inside are untouched.
    // Blur grows linearly with the distance to the NEAREST zone edge
    // (both directions); fade/haze grow with the distance behind the
    // zone's back edge only (distance cues). Relative model: the layer
    // farthest outside receives the full gauge strength
    // (stereoMaxExcess for blur, stereoMaxBackExcess for fade/haze).
    // float so profile switches can interpolate them (they lerp along
    // with the depths; only Edge Cleanup's mode snaps)
    float                       stereoFade;
    float                       stereoHaze;
    float                       stereoBlur;
    float                       stereoFocusBack;
    float                       stereoFocusFront;
    float                       stereoMaxExcess;
    float                       stereoMaxBackExcess;
    // composite helpers: highest configured pop-out (>=0, for placing the
    // pause overlay one layer in front of everything) and largest |depth|
    // (for cropping the parallax-corrupted columns off the texture edges)
    float                       stereoMaxPop;
    float                       stereoMaxAbs;
    int                         stereoEdgeMode;   // 0 Off, 1 Trim, 2 Zoom
    // true while a hazed layer's ghost (blur) passes are being drawn:
    // the tiled-layer draw helpers enable alpha blending for these
    bool                        stereoGhostPass;

    u32                         vramTotal;
    u32                         linearMemTotal;

    s8                          shaderULocs[ULOC_COUNT];

    EMUSTATE                    emulatorState;
    SGPU_PROFILING_MODE         profilingMode;

    bool                        isReal3DS;
    CFG_SystemModel             model;
    SGPU_TOP_MODE               topMode;
    gfx3dSide_t                 activeSide;
    bool                        gameScreenBufferDesync;
} SGPU3DS;

extern SGPU3DS GPU3DS;

// Explicitly naming these for context
static const SGPU_TEXTURE_ID UI_TEXTURE_START = UI_OVERLAY;
static const SGPU_TEXTURE_ID TEX_UNSET = TEX_COUNT;
static const SGPU_SHADER_PROGRAM SPROGRAM_UNSET = SPROGRAM_COUNT;
static const SGPU_TARGET_ID TARGET_UNSET = TARGET_COUNT;

bool gpu3dsInitialize();
void gpu3dsFinalize();
void gpu3dsPmuCensus(bool on, bool p3dByCallback);     // the test switch: 3dsgpu.cpp, gpu3dsP3DThread

bool gpu3dsAllocVertexList(SVertexListInfo *info);
void gpu3dsDeallocVertexList(SVertexList *list);

bool gpu3dsAllocVramTextureAndTarget(SGPUTexture *texture, const SGPUTextureConfig *config);
bool gpu3dsAllocLinearTexture(SGPUTexture *texture, const SGPUTextureConfig *config);

void gpu3dsClearTexture(SGPUTexture *texture, u32 color = 0);
void gpu3dsDestroyTexture(SGPUTexture *texture);

int gpu3dsGetPixelSize(GPU_TEXCOLOR pixelFormat);
size_t gpu3dsGetFmtSize(GPU_TEXCOLOR pixelFormat); 
u8 gpu3dsGetFrameBufferFmt(GPU_TEXCOLOR pixelFormat, bool isDepthBuffer = false);
s8 gpu3dsGetTransferFmt(GPU_TEXCOLOR pixelFormat);

u32 gpu3dsGetNextPowerOf2(u32 v);

void gpu3dsCopyVRAMTilesIntoMode7TileVertexes(uint8 *VRAM);
void gpu3dsIncrementMode7UpdateFrameCount();

void gpu3dsResetState();

bool gpu3dsInitializeShaderUniformLocations();

void gpu3dsLoadShader(SGPU_SHADER_PROGRAM shaderIndex, u32 *shaderBinary, int size, int geometryShaderStride);

void gpu3dsSetRenderTargetToFrameBuffer(SGPU_TARGET_ID targetId);
void gpu3dsSetRenderTargetToTexture(SGPU_TARGET_ID textureId);

void gpu3dsPrepareListForNextFrame(SVertexList *list, bool swap = false);
// Flushes the data cache over what the CPU wrote into the list's current
// half and a draw can read (flush_span.h: only the bytes no earlier call
// covered, nothing for a list no draw read): called before a half is left
// behind and before every submission, so the GPU reads every vertex.
void gpu3dsFlushListWrites(SVertexList *list);
// Every other CPU-written buffer the frame's draws read, where written
// since its last flush (layer index buffer, the glow and layer scratch
// lists, the tile caches' dirty rows): with the lists, the replacement
// for citro3d's whole-heap flush (3dsimpl_gpu.cpp).
void gpu3dsFlushFrameWrites();

void gpu3dsEnableAlphaTestNotEqualsZero();
void gpu3dsEnableAlphaTestGreaterThanEquals(uint8 alpha);
void gpu3dsDisableAlphaTest();

void gpu3dsEnableDepthTest();
void gpu3dsDisableDepthTest();

void gpu3dsEnableStencilTest(GPU_TESTFUNC func, u8 ref, u8 input_mask);
void gpu3dsDisableStencilTest();

void gpu3dsClearTextureEnv(u8 num);
void gpu3dsSetTextureEnvironmentReplaceColor();
void gpu3dsSetTextureEnvironmentReplaceTexture0();
void gpu3dsSetTextureEnvironmentReplaceTexture0WithColorAlpha();
void gpu3dsSetTextureEnvironmentReplaceTexture0WithVertexAlpha();
void gpu3dsSetTextureEnvironmentBlendColorOnTexture();
void gpu3dsSetTextureEnvironmentModulateColor();

void gpu3dsBindTexture(SGPU_TEXTURE_ID textureId);

void gpu3dsEnableAlphaBlending();
void gpu3dsEnableAdditiveBlending();
void gpu3dsEnableSubtractiveBlending();
void gpu3dsEnableAdditiveDiv2Blending();
void gpu3dsEnableSubtractiveDiv2Blending();
void gpu3dsDisableAlphaBlending();
void gpu3dsDisableAlphaBlendingKeepDestAlpha();
void gpu3dsEnableGhostBlending();

void gpu3dsSetDefaultRenderState(SGPU_SHADER_PROGRAM shader, bool isSecondScreen = false);
void gpu3dsSetFragmentOperations(SGPURenderState *state, u64 diff);
void gpu3dsSetShaderAndUniforms(SGPURenderState *state, u64 diff, bool targetUpdated, bool textureUpdated);



static inline void gpu3dsWaitForVBlank(gfxScreen_t screen) {
    if (screen == GFX_TOP)
        gspWaitForVBlank0();
    else
        gspWaitForVBlank1();
}

// 3D-tab editor preview highlight (issue #61); layer -1 = off,
// prio -1 = whole layer; 0/1 (BGs) or 0..3 (sprites) = that priority only
void gpu3dsSetStereoPreviewHighlight(int layerId, int prio);

// Push the stereo parallax uniform immediately (dedup'd). Must NOT rely on
// gpu3dsApplyRenderState: its `if (!diff) return` early-out skips uniform
// handling between consecutive layer draws with identical packed state,
// which left every BG after the first stuck on the first BG's parallax.
// citro3d queues the value and flushes it on the next draw.
// Per-priority parallax (issue #60): x = priority-0 shift, y =
// priority-1 shift, z = the layer's plane boundary. The tile shader
// picks x or y by comparing its decoded depth plane against z.
// w = the drop shadow's y offset (issue #77), 0 outside the shadow phase
void gpu3dsSyncTierCascade();
static inline void gpu3dsSetStereoParallax3(float p0, float p1, float boundary, float shadowY = 0.0f)
{
    GPU3DS.stereoParallax = p0;
    GPU3DS.stereoParallaxP1 = p1;
    GPU3DS.stereoParallaxBnd = boundary;
    GPU3DS.stereoShadowOffY = shadowY;
    // the four values compared as they are: a composite float key lost
    // precision once (Y offset), and Shadow Stretch takes Y up to 16
    float *ap = GPU3DS.stereoParallaxApplied;
    if (ap[0] == p0 && ap[1] == p1 && ap[2] == boundary && ap[3] == shadowY)
        return;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_IOD], p0, p1, boundary, shadowY);
    ap[0] = p0; ap[1] = p1; ap[2] = boundary; ap[3] = shadowY;
    gpu3dsSyncTierCascade();
}

// a boundary no decoded depth plane (max 16/32 = 0.5) can ever reach:
// parks the upper tiers so a layer behaves two-tier (BGs, flat draws)
#define STEREO_TIER_PARKED 99.0f

// tiers 2/3 of the parallax cascade (OBJ priorities 2/3) plus their
// boundaries. Same dedup/key discipline as gpu3dsSetStereoParallax3.
static inline void gpu3dsSetStereoParallaxHi(float t2, float t3,
    float bnd12, float bnd23)
{
    GPU3DS.stereoParallaxT2 = t2;
    GPU3DS.stereoParallaxT3 = t3;
    GPU3DS.stereoParallaxBnd12 = bnd12;
    GPU3DS.stereoParallaxBnd23 = bnd23;
    float key = t2 + t3 * 1024.0f + bnd12 * 1048576.0f + bnd23 * 8388608.0f;
    if (GPU3DS.stereoParallaxHiApplied == key)
        return;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_IOD2], t2, t3, bnd12, bnd23);
    GPU3DS.stereoParallaxHiApplied = key;
    gpu3dsSyncTierCascade();
}

// (k ramp, gain, fog amount, ghost offset) for the Mode 7 plane's draw;
// the shader takes fog and ghost negated (d = w/256 - 1 is <= 0)
static inline void gpu3dsSetMode7Persp(float k, float gain, float fog, float ghost)
{
    float key = k + gain * 8.0f + fog * 64.0f + ghost * 4096.0f;
    if (GPU3DS.mode7PerspApplied == key)
        return;
    // fog lands in colour.b, which the geometry shader scales by 1/248
    // like every per-vertex tint (stereo_fog.h): pre-multiplied here, or
    // Effects by Distance stays invisible (it did, from its first build)
    C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_MODE7_PERSP], k, gain, mode7FogUniform(fog), -ghost);
    GPU3DS.mode7PerspSet[0] = k; GPU3DS.mode7PerspSet[1] = gain;
    GPU3DS.mode7PerspSet[2] = fog; GPU3DS.mode7PerspSet[3] = ghost;
    GPU3DS.mode7PerspApplied = key;
}

// Drop shadows (issue #77): the silhouette pass lands only where the depth
// buffer holds the receiver's plane - depth func EQUAL at a constant z set
// through the depth map, colour blended, nothing written to depth (3dsgpu.cpp)
void gpu3dsShadowPassState(int receiverPlane);
void gpu3dsShadowPassEnd();
// Glow (issue #77): additive pass of the bright texels - alpha test by luminance
void gpu3dsGlowPassState(int alphaRef, int plane);   // plane >= 0: depth GEQUAL at that plane (covered by layers in front), -1: no depth test
void gpu3dsGlowPassEnd();
void gpu3dsSetGlowPalette(int mask, bool enable);   // sprite palettes that draw in the tile shader; (255, false) = no-op
void gpu3dsSyncTierCascade();                       // glowPal.w: recompute tierCascadeFlag from the per-tier sets (each setter calls it)
void gpu3dsSetGhostPass(bool on);                   // glowPal.z: the tile shader puts each tier's ghost alpha in colour.r
// Output colour grade (screen_grade.h) in the blit's TexEnv stages 1-5; no extra pass
struct ScreenGrade;
void gpu3dsSetScreenGrade(const ScreenGrade &g, bool vertexAlpha);
void gpu3dsScreenGradeEnd();

static inline void gpu3dsSetStereoParallax(float v)
{
    gpu3dsSetStereoParallax3(v, v, 0.0f);
    gpu3dsSetStereoParallaxHi(v, v, STEREO_TIER_PARKED, STEREO_TIER_PARKED);
}

// per-priority fade/haze tint amounts (stereo_fog.h), tier-selected by
// the tile shader like the parallax; pre-scaled for the geometry shader's
// 1/248 colour scale. All 0 outside the effects pass = exact no-op.
static inline void gpu3dsSetStereoFog4(float f0, float f1, float f2, float f3)
{
    if (GPU3DS.stereoFogSet[0] == f0 && GPU3DS.stereoFogSet[1] == f1 &&
        GPU3DS.stereoFogSet[2] == f2 && GPU3DS.stereoFogSet[3] == f3)
        return;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_FOG],
        f0 * STEREO_FOG_VERTEX_SCALE, f1 * STEREO_FOG_VERTEX_SCALE,
        f2 * STEREO_FOG_VERTEX_SCALE, f3 * STEREO_FOG_VERTEX_SCALE);
    GPU3DS.stereoFogSet[0] = f0; GPU3DS.stereoFogSet[1] = f1;
    GPU3DS.stereoFogSet[2] = f2; GPU3DS.stereoFogSet[3] = f3;
    gpu3dsSyncTierCascade();
}

// per-priority blur ghost alphas (stereo_fog.h): one ghost pass pair per
// layer whatever the tiers' depths; a tier with 0 draws no ghost (its
// quads are parked off-screen by the caller). Pre-scaled like the fog.
static inline void gpu3dsSetStereoGhost4(float g0, float g1, float g2, float g3)
{
    if (GPU3DS.stereoGhostSet[0] == g0 && GPU3DS.stereoGhostSet[1] == g1 &&
        GPU3DS.stereoGhostSet[2] == g2 && GPU3DS.stereoGhostSet[3] == g3)
        return;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_GHOST],
        g0 * STEREO_FOG_VERTEX_SCALE, g1 * STEREO_FOG_VERTEX_SCALE,
        g2 * STEREO_FOG_VERTEX_SCALE, g3 * STEREO_FOG_VERTEX_SCALE);
    GPU3DS.stereoGhostSet[0] = g0; GPU3DS.stereoGhostSet[1] = g1;
    GPU3DS.stereoGhostSet[2] = g2; GPU3DS.stereoGhostSet[3] = g3;
    gpu3dsSyncTierCascade();
}

// per-priority spotlight alphas for the editor (1.0 = visible, 0.0 =
// alpha-hidden); tier-selected by the tile shader like the parallax.
// Values are only ever 0 or 1, so the small key multipliers can't collide.
static inline void gpu3dsSetStereoPrioDim4(float d0, float d1, float d2, float d3)
{
    float key = d0 + d1 * 2.0f + d2 * 4.0f + d3 * 8.0f;
    if (GPU3DS.stereoPrioDimApplied == key)
        return;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_DIM], d0, d1, d2, d3);
    GPU3DS.stereoPrioDimApplied = key;
    GPU3DS.stereoPrioDimP0 = d0;
    GPU3DS.stereoPrioDimP1 = d1;
    GPU3DS.stereoPrioDimP2 = d2;
    GPU3DS.stereoPrioDimP3 = d3;
    gpu3dsSyncTierCascade();
}

static inline void gpu3dsSetStereoPrioDim(float dimP0, float dimP1)
{
    gpu3dsSetStereoPrioDim4(dimP0, dimP1, 1.0f, 1.0f);
}

// PROBE build (issue #69): forces the physical 3D slider fully open.
// Azahar's emulated slider never reaches osGet3DSliderState, so stereo
// paths can only be exercised there with this override.
// Build with: make 3dsx EXTRA_DEFINES=-DPROBE_FORCE_SLIDER
#ifdef PROBE_FORCE_SLIDER
#define osGet3DSliderState() 1.0f
#endif

static inline void gpu3dsApplyRenderState(SGPURenderState *state)
{
    u64 diff = GPU3DS.appliedRenderState.packed ^ state->packed;
    if (!diff) return;
    
    bool targetUpdated = diff & PACKED_MASK_TARGET;
    
    if (targetUpdated) {
        if (state->target == TARGET_SCREEN_GAME || state->target == TARGET_SCREEN_SECOND) {
            gpu3dsSetRenderTargetToFrameBuffer(state->target);
        } else {
            gpu3dsSetRenderTargetToTexture(state->target);
        }
    }

    // update texture + environment
    bool textureUpdated = diff & PACKED_MASK_TEX_BIND;

    if (textureUpdated) {
        gpu3dsBindTexture(state->textureBind);
    }

    if (diff & PACKED_MASK_TEX_ENV) {
        switch (state->textureEnv)
        {
            case TEX_ENV_REPLACE_TEXTURE0:
                gpu3dsSetTextureEnvironmentReplaceTexture0();
                break;
            case TEX_ENV_BLEND_COLOR_TEXTURE0:
                gpu3dsSetTextureEnvironmentBlendColorOnTexture();
                break;
            case TEX_ENV_REPLACE_TEXTURE0_COLOR_ALPHA:
                gpu3dsSetTextureEnvironmentReplaceTexture0WithColorAlpha();
                break;
            case TEX_ENV_REPLACE_TEXTURE0_VERTEX_ALPHA:
                gpu3dsSetTextureEnvironmentReplaceTexture0WithVertexAlpha();
                break;
            case TEX_ENV_MODULATE_COLOR:
                gpu3dsSetTextureEnvironmentModulateColor();
                break;
            default:
                gpu3dsSetTextureEnvironmentReplaceColor();
                break;
        }
    }

    gpu3dsSetFragmentOperations(state, diff);
    gpu3dsSetShaderAndUniforms(state, diff, targetUpdated, textureUpdated);

    GPU3DS.appliedRenderState = *state;
}

static inline void gpu3dsSetAttributeBuffers(SVertexList *list)
{
    if (GPU3DS.currentVboId != list->id)
    {
	    C3D_SetAttrInfo(&list->attrInfo);

	    C3D_BufInfo *bufInfo = C3D_GetBufInfo();
	    BufInfo_Init(bufInfo);
	    BufInfo_Add(bufInfo, list->data, list->vertexSize, list->attrInfo.attrCount, list->attrInfo.permutation);
	    GPU3DS.currentVboId = list->id;
    }
}

void gpu3dsDraw(SVertexList *list, const void* indices, int count, int from = -1);
void gpu3dsSetCutRect(int left, int top, int right, int bottom, int targetW, int targetH);   // cover_scissor.h: no draw fills inside it, of a targetW x targetH framebuffer
void gpu3dsClearCutRect();
void gpu3dsFrameSplit();   // flushes what the draws so far read, then C3D_FrameSplit; stamps the frame's first submission (gpu=)
bool gpu3dsFrameBegin(u8 flags = 0, bool ingame = false, bool isSecondScreen = false);
void gpu3dsFrameEnd(u8 flags = 0);
bool gpu3dsClearScreen(gfxScreen_t screen, bool isTopStereo = false);

float gpu3dsGetIOD();
float gpu3dsGetIODBase();

// the 3D slider is an analogue read that jitters on the console: compared
// raw it re-rendered the game screen on most menu frames (Jorge: the menu
// is slow). A move under `step` is noise; crossing zero always counts (it
// toggles the right-eye pass); prev < 0 means never sampled.
static inline bool gpu3dsSliderMoved(float prev, float now, float step)
{
    if (prev < 0.0f)
        return true;
    if ((prev == 0.0f) != (now == 0.0f))
        return true;
    float d = now - prev;
    if (d < 0.0f)
        d = -d;
    return d > step;
}
bool gpu3dsIs3DAvailable();
bool gpu3dsIsWideAvailable();
bool gpu3dsSetTopMode(); // Returns true if the applied gfx state changed


#endif
