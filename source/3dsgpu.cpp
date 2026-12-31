#include <3ds.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <vector>
#include <string.h>
#include <stdio.h>

#include "snes9x.h"
#include "memmap.h"
#include "3dsgpu.h"
#include "screen_grade.h"
#include "3dsfiles.h"
#include "3dsimpl.h"
#include "3dssettings.h"
#include "3dslog.h"
#include "gpu_probe.h"
#include "cover_scissor.h"
#include "3dslcd.h"
#include "3dspmu.h"

SGPU3DS GPU3DS;

static const u8 colorFmtSizes[] = {2,1,0,0,0}; // from citro3d framebuffer.c

static bool isReal3DS() {
    // Ask for emulator info via GetSystemInfo type 0x20000, sub-type 0.
    // Citra and its fork Azahar reply with a non-zero id (1 = Citra, 2 = Azahar).
    // A real 3DS does not support this query, so the call fails there.
    s64 emulatorId = 0;
    if (R_SUCCEEDED(svcGetSystemInfo(&emulatorId, 0x20000, 0)) && emulatorId != 0)
        return false;
    
    return true;
}

static SGPU_TOP_MODE gpu3dsGetTopMode()
{
    if (settings3DS.GameScreen != GFX_TOP)
        return TOP_MODE_2D;

    if (settings3DS.EnhancedResolution == Setting::EnhancedResolution::Wide && gpu3dsIsWideAvailable())
        return TOP_MODE_WIDE;

    // the physical slider is the only 3D control: 0 = exact 2D. The legacy
    // Disable3DSlider/Intensity3D settings are ignored (no menu items now).
    if (gpu3dsIs3DAvailable())
        return TOP_MODE_3D;

    return TOP_MODE_2D;
}


//---------------------------------------------------------
// Returns the inter-ocular distance in pixels based on
// the 3D slider position. Returns 0 when slider is off.
//---------------------------------------------------------
float gpu3dsGetIOD()
{
    if (GPU3DS.topMode != TOP_MODE_3D || !GPU3DS.stereoTexAvailable)
        return 0.0f;
    if (g_gpuProbeMask.flat2D)   // GPU cost probe step "3D off"
        return 0.0f;

    return osGet3DSliderState() * gpu3dsGetIODBase();
}

float gpu3dsGetIODBase()
{
    // the old Standard default: game layers never use this base (their
    // parallax is slider x depth directly), but the splash, menu and
    // pause overlay do - 8px there reads far too strong (hardware verdict)
    return 3.0f;
}

bool gpu3dsIs3DAvailable()
{
    return GPU3DS.model != CFG_MODEL_2DS
        && GPU3DS.model != CFG_MODEL_N2DSXL;
}

bool gpu3dsIsWideAvailable()
{
    return GPU3DS.isReal3DS && GPU3DS.model != CFG_MODEL_2DS;
}

void gpu3dsEnableDepthTest()
{
    C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);
}

void gpu3dsDisableDepthTest()
{
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_ALL);
}


void gpu3dsEnableStencilTest(GPU_TESTFUNC func, u8 ref, u8 input_mask)
{
    C3D_StencilTest(true, func, ref, input_mask, 0);
}

void gpu3dsDisableStencilTest()
{
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
}

// Drop shadows (issue #77): the silhouette pass sits at the receiver's
// depth plane and draws only where the depth buffer holds exactly that
// plane (the receiver is the visible surface there). Set AFTER the packed
// state applied; gpu3dsShadowPassEnd restores the depth map and poisons
// the applied state so the next draw restores its own blend and mask.
void gpu3dsShadowPassState(int receiverPlane)
{
    // z = 0 * vertex z + plane/32: the depth map's scale/offset make the
    // whole silhouette sit at the receiver's exact plane (the BG and OBJ
    // passes write plane/32 the same way, scale -1 on clip z = -plane/32)
    C3D_DepthMap(true, 0.0f, (float)receiverPlane / 32.0f);
    C3D_DepthTest(true, GPU_EQUAL, GPU_WRITE_COLOR);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_ZERO, GPU_ONE);
    GPU3DS.currentRenderState.depthTest = SGPU_STATE_DISABLED;
    GPU3DS.appliedRenderState.depthTest = SGPU_STATE_DISABLED;
}
void gpu3dsGlowPassState(int alphaRef, int plane)
{
    // colour = texel x tint x gain (x luminance through SRC_ALPHA) added to
    // the frame; destination alpha untouched (colour math reads it). With a
    // plane, the pass is depth-tested GEQUAL at that constant: a layer in
    // front (larger plane) covers the glow - nothing glows through a wall
    if (plane >= 0) {
        C3D_DepthMap(true, 0.0f, (float)plane / 32.0f);
        C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_COLOR);
    } else {
        C3D_DepthMap(true, -1.0f, 0.0f);
        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    }
    C3D_AlphaTest(true, GPU_GEQUAL, alphaRef);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE, GPU_ZERO, GPU_ONE);
    GPU3DS.currentRenderState.depthTest = SGPU_STATE_DISABLED;
    GPU3DS.appliedRenderState.depthTest = SGPU_STATE_DISABLED;
    // the applied alpha test stays "NE_ZERO" on purpose: a poison here would
    // make the draw's own apply put NE_ZERO back over the luminance test
}
void gpu3dsSetGlowPalette(int mask, bool enable)
{
    const float m = (float)(mask & 0xFF), e = enable ? 1.0f : 0.0f;
    if (GPU3DS.glowPalSet[0] == m && GPU3DS.glowPalSet[1] == e) return;
    GPU3DS.glowPalSet[0] = m; GPU3DS.glowPalSet[1] = e;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_GLOW_PAL], m, e, GPU3DS.ghostPassFlag, GPU3DS.tierCascadeFlag);
}
void gpu3dsSetGhostPass(bool on)
{
    const float f = on ? 1.0f : 0.0f;
    if (GPU3DS.ghostPassFlag == f) return;
    GPU3DS.ghostPassFlag = f;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_GLOW_PAL], GPU3DS.glowPalSet[0], GPU3DS.glowPalSet[1], f, GPU3DS.tierCascadeFlag);
}
// The tile shader's tier cascade (3 compares, 12 moves) only matters
// when the tiers hold different values; in 2D, and for any layer with a
// single depth, tier 0 fits every vertex and glowPal.w = 0 skips it.
void gpu3dsSyncTierCascade()
{
    const float s0 = GPU3DS.stereoParallax, d0 = GPU3DS.stereoPrioDimP0, f0 = GPU3DS.stereoFogSet[0], g0 = GPU3DS.stereoGhostSet[0];
    const bool same =
        GPU3DS.stereoParallaxP1 == s0 && GPU3DS.stereoParallaxT2 == s0 && GPU3DS.stereoParallaxT3 == s0 &&
        GPU3DS.stereoPrioDimP1 == d0 && GPU3DS.stereoPrioDimP2 == d0 && GPU3DS.stereoPrioDimP3 == d0 &&
        GPU3DS.stereoFogSet[1] == f0 && GPU3DS.stereoFogSet[2] == f0 && GPU3DS.stereoFogSet[3] == f0 &&
        GPU3DS.stereoGhostSet[1] == g0 && GPU3DS.stereoGhostSet[2] == g0 && GPU3DS.stereoGhostSet[3] == g0;
    const float flag = same ? 0.0f : 1.0f;
    if (GPU3DS.tierCascadeFlag == flag) return;
    GPU3DS.tierCascadeFlag = flag;
    C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_GLOW_PAL], GPU3DS.glowPalSet[0], GPU3DS.glowPalSet[1], GPU3DS.ghostPassFlag, flag);
}
void gpu3dsGlowPassEnd()
{
    gpu3dsSetGlowPalette(255, false);
    C3D_DepthMap(true, -1.0f, 0.0f);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_ALL);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    gpu3dsDisableAlphaBlending();
    GPU3DS.appliedRenderState.depthTest = SGPU_STATE_UNSET;
    GPU3DS.appliedRenderState.alphaTest = (SGPU_ALPHA_TEST)(ALPHA_TEST_NE_ZERO + 1);
    GPU3DS.appliedRenderState.alphaBlending = (SGPU_ALPHA_BLENDINGMODE)(ALPHA_BLENDING_GHOST + 1);
}
void gpu3dsSetScreenGrade(const ScreenGrade &g, bool vertexAlpha)
{
    C3D_TexEnv *e1 = C3D_GetTexEnv(1), *e2 = C3D_GetTexEnv(2), *e3 = C3D_GetTexEnv(3), *e4 = C3D_GetTexEnv(4), *e5 = C3D_GetTexEnv(5);
    C3D_TexEnvInit(e1); C3D_TexEnvInit(e2); C3D_TexEnvInit(e3); C3D_TexEnvInit(e4); C3D_TexEnvInit(e5);
    if (!g.active) return;
    const u32 grey1 = ((u32)g.c1 << 16) | ((u32)g.c1 << 8) | (u32)g.c1;
    const u32 grey2 = ((u32)g.c2 << 16) | ((u32)g.c2 << 8) | (u32)g.c2;
    // stage 1: contrast step 1; alpha = tex.r x 76/255
    C3D_TexEnvColor(e1, ((u32)SCREEN_GRADE_LUMA_R_OP_WEIGHT << 24) | grey1);
    C3D_TexEnvSrc(e1, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT);
    C3D_TexEnvFunc(e1, C3D_RGB, g.c2x2 ? GPU_ADD_SIGNED : GPU_MODULATE);
    C3D_TexEnvSrc(e1, C3D_Alpha, GPU_TEXTURE0, GPU_CONSTANT);
    C3D_TexEnvOpAlpha(e1, GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_ALPHA);
    C3D_TexEnvFunc(e1, C3D_Alpha, GPU_MODULATE);
    // stage 2: contrast step 2 (+ brightness); alpha += tex.g x 150/255
    C3D_TexEnvColor(e2, ((u32)SCREEN_GRADE_LUMA_G_OP_WEIGHT << 24) | grey2);
    C3D_TexEnvSrc(e2, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT);
    C3D_TexEnvFunc(e2, C3D_RGB, g.c2x2 ? GPU_MODULATE : GPU_ADD_SIGNED);
    if (g.c2x2) C3D_TexEnvScale(e2, C3D_RGB, GPU_TEVSCALE_2);
    C3D_TexEnvSrc(e2, C3D_Alpha, GPU_TEXTURE0, GPU_CONSTANT, GPU_PREVIOUS);
    C3D_TexEnvOpAlpha(e2, GPU_TEVOP_A_SRC_G, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA);
    C3D_TexEnvFunc(e2, C3D_Alpha, GPU_MULTIPLY_ADD);
    // stage 3: rgb through (and into the combiner buffer for stage 5); alpha += tex.b x 29/255 = luma
    C3D_TexEnvColor(e3, (u32)SCREEN_GRADE_LUMA_B_OP_WEIGHT << 24);
    C3D_TexEnvSrc(e3, C3D_RGB, GPU_PREVIOUS);
    C3D_TexEnvFunc(e3, C3D_RGB, GPU_REPLACE);
    C3D_TexEnvSrc(e3, C3D_Alpha, GPU_TEXTURE0, GPU_CONSTANT, GPU_PREVIOUS);
    C3D_TexEnvOpAlpha(e3, GPU_TEVOP_A_SRC_B, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA);
    C3D_TexEnvFunc(e3, C3D_Alpha, GPU_MULTIPLY_ADD);
    C3D_TexEnvBufUpdate(C3D_RGB, 1 << 3);
    if (g.sat <= 1.0f) {
        // stage 4: rgb = rgb x s + luma x (1 - s); stage 5: through
        C3D_TexEnvColor(e4, ((u32)g.c4 << 24) | ((u32)g.c4 << 16) | ((u32)g.c4 << 8) | (u32)g.c4);
        C3D_TexEnvSrc(e4, C3D_RGB, GPU_PREVIOUS, GPU_PREVIOUS, GPU_CONSTANT);
        C3D_TexEnvOpRgb(e4, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR);
        C3D_TexEnvFunc(e4, C3D_RGB, GPU_INTERPOLATE);
        // stage 5: + brightness (ADD_SIGNED adds c - 0.5)
        C3D_TexEnvColor(e5, ((u32)g.c5 << 16) | ((u32)g.c5 << 8) | (u32)g.c5);
        C3D_TexEnvSrc(e5, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT);
        C3D_TexEnvFunc(e5, C3D_RGB, GPU_ADD_SIGNED);
    } else {
        // stage 4: max(rgb - luma, 0); stage 5: rgb(buffer) + (s - 1) x that
        C3D_TexEnvSrc(e4, C3D_RGB, GPU_PREVIOUS, GPU_PREVIOUS);
        C3D_TexEnvOpRgb(e4, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA);
        C3D_TexEnvFunc(e4, C3D_RGB, GPU_SUBTRACT);
        C3D_TexEnvColor(e5, ((u32)g.c5 << 16) | ((u32)g.c5 << 8) | (u32)g.c5);
        C3D_TexEnvSrc(e5, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, GPU_PREVIOUS_BUFFER);
        C3D_TexEnvFunc(e5, C3D_RGB, GPU_MULTIPLY_ADD);
    }
    // alpha chain carried luma through stages 1-4: stage 4 passes it, stage 5 restores the blit's own alpha
    C3D_TexEnvSrc(e4, C3D_Alpha, GPU_PREVIOUS);
    C3D_TexEnvFunc(e4, C3D_Alpha, GPU_REPLACE);
    C3D_TexEnvSrc(e5, C3D_Alpha, vertexAlpha ? GPU_PRIMARY_COLOR : GPU_TEXTURE0);
    C3D_TexEnvFunc(e5, C3D_Alpha, GPU_REPLACE);
}
void gpu3dsScreenGradeEnd()
{
    for (int i = 1; i <= 5; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
    C3D_TexEnvBufUpdate(C3D_RGB, 0);
}
void gpu3dsShadowPassEnd()
{
    C3D_DepthMap(true, -1.0f, 0.0f);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_ALL);
    gpu3dsDisableAlphaBlending();
    GPU3DS.appliedRenderState.depthTest = SGPU_STATE_UNSET;
    GPU3DS.appliedRenderState.alphaBlending = (SGPU_ALPHA_BLENDINGMODE)(ALPHA_BLENDING_GHOST + 1);
}


void gpu3dsClearTextureEnv(u8 num)
{
	C3D_TexEnvInit(C3D_GetTexEnv(num));
}

void gpu3dsSetTextureEnvironmentReplaceColor()
{
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);

	gpu3dsClearTextureEnv(1);
}

// render solid UI shapes and textured text in a single GPU draw call
void gpu3dsSetTextureEnvironmentModulateColor() {
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);

    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR);
    C3D_TexEnvOpAlpha(env, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA);
    C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);

    gpu3dsClearTextureEnv(1);
}

void gpu3dsSetTextureEnvironmentBlendColorOnTexture() {
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA);
    C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0);
    C3D_TexEnvFunc(env, C3D_RGB, GPU_INTERPOLATE);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0);
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);

	gpu3dsClearTextureEnv(1);
}

void gpu3dsSetTextureEnvironmentReplaceTexture0()
{
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_TEXTURE0, GPU_TEXTURE0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);

	gpu3dsClearTextureEnv(1);
}

void gpu3dsSetTextureEnvironmentReplaceTexture0WithColorAlpha()
{
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_TEXTURE0, GPU_TEXTURE0);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0);
	C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
	C3D_TexEnvFunc(env, C3D_Alpha, GPU_MODULATE);

	gpu3dsClearTextureEnv(1);
}

void gpu3dsSetTextureEnvironmentReplaceTexture0WithVertexAlpha()
{
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);

	gpu3dsClearTextureEnv(1);
}


bool gpu3dsAllocVertexList(SVertexListInfo *info)
{
    SVertexList *list = &GPU3DS.vertices[info->id];

    if (list == NULL)
        return false;

    list->id = info->id;
    list->primitive = list->id != VBO_SCREEN ? GPU_GEOMETRY_PRIM : GPU_TRIANGLES;
    
    AttrInfo_Init(&list->attrInfo);
    
    for (int i = 0; i < info->totalAttributes; i++) {
        AttrInfo_AddLoader(&list->attrInfo, i, info->attrFormat[i].format, info->attrFormat[i].count);
    }
    
    list->data_base = linearAlloc(info->sizeInBytes);
    list->data = list->data_base;
    list->vertexSize = info->vertexSize;
    list->sizeInBytes = info->sizeInBytes;
    list->count = 0;
    list->from = 0;
    list->flip = 1;
    flush_span_reset(&list->flush);

    return true;
}

void gpu3dsDeallocVertexList(SVertexList *list)
{
    if (list == nullptr)
        return;

    linearFree(list->data_base);
}

#ifdef PROBE_FLUSH_TRACE
bool g_flushTrace = false;
#endif
void gpu3dsFlushListWrites(SVertexList *list)
{
    const u32 written = ((u32)list->from + (u32)list->count) * list->vertexSize;
    if (list->data == NULL)
        return;
    if (list->id == VBO_MODE7_TILE) {
        // written in place, not front to back: whole, at every call
        if (written > 0)
            gpu3dsFlushCache(list->data, written);
        return;
    }
    unsigned int from, bytes;
    if (flush_span_take(&list->flush, written, &from, &bytes))
        gpu3dsFlushCache((u8 *)list->data + from, bytes);
}

void gpu3dsPrepareListForNextFrame(SVertexList *list, bool swap)
{
    if (swap) {
        gpu3dsFlushListWrites(list);   // the half we leave is complete: the GPU reads it this frame
        if (list->flip)
            list->data = (void *)((u32)(list->data_base) + list->sizeInBytes / 2);
        else
            list->data = list->data_base;
            
        list->flip = 1 - list->flip;
    }

    list->count = 0;
    list->from = 0;
    flush_span_reset(&list->flush);
}

void gpu3dsSetDefaultRenderState(SGPU_SHADER_PROGRAM shader, bool isSecondScreen) {
	GPU3DS.currentRenderState.shader = shader;
	GPU3DS.currentRenderState.depthTest = SGPU_STATE_DISABLED;
	GPU3DS.currentRenderState.stencilTest = STENCIL_TEST_DISABLED;
	GPU3DS.currentRenderState.alphaTest = ALPHA_TEST_DISABLED;
	GPU3DS.currentRenderState.alphaBlending = ALPHA_BLENDING_DISABLED;

	if (shader == SPROGRAM_TILES) {
		GPU3DS.currentRenderState.target = TARGET_SNES_MAIN;
		GPU3DS.currentRenderState.textureEnv = TEX_ENV_REPLACE_COLOR;
	} else {
		GPU3DS.currentRenderState.target = isSecondScreen ? TARGET_SCREEN_SECOND : TARGET_SCREEN_GAME;
		GPU3DS.currentRenderState.textureEnv = TEX_ENV_REPLACE_TEXTURE0;
	}
}

void gpu3dsSetFragmentOperations(SGPURenderState *state, u64 diff) {
    // stencil test
    //
    if (diff & PACKED_MASK_STENCIL) {
        switch (state->stencilTest)
        {
            case STENCIL_TEST_DISABLED:
                gpu3dsDisableStencilTest();
                break;
            case STENCIL_TEST_ENABLED_WINDOWING_DISABLED:
                gpu3dsEnableStencilTest(GPU_NEVER, 0, 0);
                break;
            default:
                GPU_TESTFUNC func = (GPU_TESTFUNC)((state->stencilTest >> 4) & 7);
                int ref = (state->stencilTest >> 16) & 0xFF;
                int inputMask = (state->stencilTest >> 24) & 0xFF;
                gpu3dsEnableStencilTest(func, ref, inputMask);
                break;
        }
    }

    // depth test
    //
    if (diff & PACKED_MASK_DEPTH_TEST) {
        if (state->depthTest)
            gpu3dsEnableDepthTest();
        else
            gpu3dsDisableDepthTest();
    }

    // alpha test
    //
    if (diff & PACKED_MASK_ALPHA_TEST) {
        switch (state->alphaTest)
        {
            case ALPHA_TEST_DISABLED:
                gpu3dsDisableAlphaTest();
                break;
            case ALPHA_TEST_NE_ZERO:
                gpu3dsEnableAlphaTestNotEqualsZero();
                break;
            default:
                gpu3dsEnableAlphaTestGreaterThanEquals(state->alphaTest == ALPHA_TEST_GTE_0_5 ? 0x7f : 0x0f);
                break;
        }
    }

    // alpha blending
    //
    if (diff & PACKED_MASK_ALPHA_BLEND) {
        switch (state->alphaBlending)
        {
            case ALPHA_BLENDING_ENABLED:
                gpu3dsEnableAlphaBlending();
                break;
            case ALPHA_BLENDING_KEEP_DEST_ALPHA:
                gpu3dsDisableAlphaBlendingKeepDestAlpha();
                break;
            case ALPHA_BLENDING_ADD:
                gpu3dsEnableAdditiveBlending();
                break;
            case ALPHA_BLENDING_ADD_DIV2:
                gpu3dsEnableAdditiveDiv2Blending();
                break;
            case ALPHA_BLENDING_SUB:
                gpu3dsEnableSubtractiveBlending();
                break;
            case ALPHA_BLENDING_SUB_DIV2:
                gpu3dsEnableSubtractiveDiv2Blending();
                break;
            case ALPHA_BLENDING_GHOST:
                gpu3dsEnableGhostBlending();
                break;
            default:
                gpu3dsDisableAlphaBlending();
                break;
        }
    }
}

// GPU Cost Probe, step "tiles vertex shader only": the tile program
// without its geometry shader (same vertex DVLE; its outputs already carry
// the position / texcoord / colour semantics). Bound only for the tile and
// sprite lists while that step runs; nothing it draws is meant to be seen.
static shaderProgram_s s_tilesVsOnlyProgram;
static bool s_vsOnlyWanted = false, s_vsOnlyBound = false, s_probeScissorOn = false;

// The cut rectangle (cover_scissor.h): while set, no draw fills inside it,
// in the bound target's own framebuffer coordinates. A draw runs once per
// rectangle the cut leaves of the target (s_keep), each under the plain
// scissor test, and not at all when it leaves none; a long list that
// would run more than once draws under the inverted test instead.
// Whoever sets it clears it.
static bool s_cutOn = false;
static int s_cut[4];
static CoverRect s_keep[COVER_KEEP_MAX];
static int s_keepN = 0;

void gpu3dsSetCutRect(int left, int top, int right, int bottom, int targetW, int targetH)
{
    s_cutOn = left >= 0 && top >= 0 && right > left && bottom > top;
    s_cut[0] = left; s_cut[1] = top; s_cut[2] = right; s_cut[3] = bottom;
    if (s_cutOn) {
        const CoverRect cut = { left, top, right, bottom };
        s_keepN = cover_complement(&cut, targetW, targetH, s_keep);
    }
}

void gpu3dsClearCutRect()
{
    s_cutOn = false;
}

void gpu3dsSetShaderAndUniforms(SGPURenderState *state, u64 diff, bool targetUpdated, bool textureUpdated) {
    bool shaderUpdated = diff & PACKED_MASK_SHADER;

    if (shaderUpdated) {
        s_vsOnlyBound = s_vsOnlyWanted && state->shader == SPROGRAM_TILES;
        C3D_BindProgram(s_vsOnlyBound ? &s_tilesVsOnlyProgram : &GPU3DS.shaders[state->shader].shaderProgram);
        GPU3DS.currentRenderTargetDim = 0;
        GPU3DS.currentTextureDim = 0;
        GPU3DS.currentVboId = VBO_COUNT;
    }

    // set projection
    if (targetUpdated || shaderUpdated)
    {
        if (state->target == TARGET_SCREEN_GAME || state->target == TARGET_SCREEN_SECOND) {
            gfxScreen_t screen = state->target == TARGET_SCREEN_GAME ? settings3DS.GameScreen : settings3DS.SecondScreen;
            C3D_Mtx projection = (screen == GFX_TOP) ? GPU3DS.projectionTopScreen : GPU3DS.projectionBottomScreen;
            C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_PROJECTION], &projection);
        } else {
            SGPUTexture *targetFromTex = &GPU3DS.textures[(SGPU_TEXTURE_ID)state->target];

            if (targetFromTex->tex.dim != GPU3DS.currentRenderTargetDim) {
                C3D_FVUnifMtx4x4(GPU_GEOMETRY_SHADER, GPU3DS.shaderULocs[ULOC_PROJECTION], &targetFromTex->projection);
                GPU3DS.currentRenderTargetDim = targetFromTex->tex.dim;
            }
        }
    }

    // set textureScale
    if (textureUpdated)
    {
        SGPUTexture *texture = &GPU3DS.textures[state->textureBind];
        GPU_SHADER_TYPE shaderType = state->shader != SPROGRAM_SCREEN ? GPU_GEOMETRY_SHADER : GPU_VERTEX_SHADER;

        if (GPU3DS.currentTextureDim != texture->tex.dim) {
            C3D_FVUnifSet(shaderType, GPU3DS.shaderULocs[ULOC_TEX_SCALE], texture->scale[3], texture->scale[2], texture->scale[1], texture->scale[0]);
            GPU3DS.currentTextureDim = texture->tex.dim;
        }
    }

    if (state->shader == SPROGRAM_TILES && (diff & PACKED_MASK_TEX_OFFSET)) {
        float textureOffset[4] = {0.0f, 0.0f, 0.0f, state->textureOffset == SGPU_STATE_ENABLED ? 1.0f : 0.0f}; // wzyx
        C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_TEX_OFFSET], textureOffset[3], textureOffset[2], textureOffset[1], textureOffset[0]);
    }

    if (state->shader == SPROGRAM_TILES &&
        shaderUpdated) {
        // resync after a shader bind: same triple and same composite key
        // as gpu3dsSetStereoParallax3 - a second writer with the old
        // single-float semantics zeroed P1/boundary and killed the 3D
        C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_IOD],
            GPU3DS.stereoParallax, GPU3DS.stereoParallaxP1,
            GPU3DS.stereoParallaxBnd, GPU3DS.stereoShadowOffY);
        GPU3DS.stereoParallaxApplied[0] = GPU3DS.stereoParallax;
        GPU3DS.stereoParallaxApplied[1] = GPU3DS.stereoParallaxP1;
        GPU3DS.stereoParallaxApplied[2] = GPU3DS.stereoParallaxBnd;
        GPU3DS.stereoParallaxApplied[3] = GPU3DS.stereoShadowOffY;
        C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_IOD2],
            GPU3DS.stereoParallaxT2, GPU3DS.stereoParallaxT3,
            GPU3DS.stereoParallaxBnd12, GPU3DS.stereoParallaxBnd23);
        GPU3DS.stereoParallaxHiApplied = GPU3DS.stereoParallaxT2 +
            GPU3DS.stereoParallaxT3 * 1024.0f +
            GPU3DS.stereoParallaxBnd12 * 1048576.0f +
            GPU3DS.stereoParallaxBnd23 * 8388608.0f;
        // 0.0 is a legitimate dim here (the editor's alpha-hide), so the
        // fields are seeded to 1.0 at init instead of special-cased
        C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_DIM],
            GPU3DS.stereoPrioDimP0, GPU3DS.stereoPrioDimP1,
            GPU3DS.stereoPrioDimP2, GPU3DS.stereoPrioDimP3);
        GPU3DS.stereoPrioDimApplied = GPU3DS.stereoPrioDimP0 +
            GPU3DS.stereoPrioDimP1 * 2.0f +
            GPU3DS.stereoPrioDimP2 * 4.0f +
            GPU3DS.stereoPrioDimP3 * 8.0f;
        // Mode 7 perspective strength: re-send whatever the last draw set
        C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_MODE7_PERSP],
            GPU3DS.mode7PerspSet[0], GPU3DS.mode7PerspSet[1],
            -GPU3DS.mode7PerspSet[2], -GPU3DS.mode7PerspSet[3]);
        C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_GLOW_PAL],
            GPU3DS.glowPalSet[0], GPU3DS.glowPalSet[1], GPU3DS.ghostPassFlag, GPU3DS.tierCascadeFlag);
        C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_GHOST],
            GPU3DS.stereoGhostSet[0] * STEREO_FOG_VERTEX_SCALE, GPU3DS.stereoGhostSet[1] * STEREO_FOG_VERTEX_SCALE,
            GPU3DS.stereoGhostSet[2] * STEREO_FOG_VERTEX_SCALE, GPU3DS.stereoGhostSet[3] * STEREO_FOG_VERTEX_SCALE);
        C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_STEREO_FOG],
            GPU3DS.stereoFogSet[0] * STEREO_FOG_VERTEX_SCALE, GPU3DS.stereoFogSet[1] * STEREO_FOG_VERTEX_SCALE,
            GPU3DS.stereoFogSet[2] * STEREO_FOG_VERTEX_SCALE, GPU3DS.stereoFogSet[3] * STEREO_FOG_VERTEX_SCALE);
    }

    if (shaderUpdated && state->shader == SPROGRAM_MODE7) {
        float updateFrame[4] = {(float)GPU3DSExt.mode7FrameCount, 0.0f, 0.0f, 0.0f}; // wzyx
        C3D_FVUnifSet(GPU_VERTEX_SHADER, GPU3DS.shaderULocs[ULOC_UPDATE_FRAME], updateFrame[3], updateFrame[2], updateFrame[1], updateFrame[0]);
    }
}


// draw calls and vertices this frame (perf line draws=/verts=, GPU Cost
// Probe): with the PICA vertex-bound on a plain 2D frame these say
// whether a change moved the work or only the shader
static u32 s_frameDraws, s_frameVerts;

void gpu3dsDraw(SVertexList *list, const void* indices, int count, int from) {
    t3dsStartTimer(TIMER_DRAW);
    const bool prof = GPU3DSExt.eyeProf.on;   // eye_profile.h: one drawn frame in eight
    const u64 profT0 = prof ? svcGetSystemTick() : 0;
    s_frameDraws++;
    const u32 n = (u32)(indices != NULL || from >= 0 ? count : list->count);
    s_frameVerts += n;
    flush_span_drawn(&list->flush);
    if (GPU3DSExt.probeDumpDraws) {
        const SGPURenderState *rs = &GPU3DS.currentRenderState;
        log3dsWrite("[probe][draw] #%u vbo=%d n=%u shader=%d target=%d tex=%d env=%d blend=%d atest=%d depth=%d stencil=%u ghost=%d",
            s_frameDraws, (int)list->id, n, (int)rs->shader, (int)rs->target, (int)rs->textureBind, (int)rs->textureEnv,
            (int)rs->alphaBlending, (int)rs->alphaTest, (int)rs->depthTest, (unsigned)rs->stencilTest, GPU3DS.stereoGhostPass ? 1 : 0);
    }
    // GPU Cost Probe steps 10-11 (gpu_probe.h): the tile and sprite lists
    // lose their fragments (a one-pixel scissor) and then their geometry
    // shader too. Idle, both tests are false and nothing here runs.
    const bool probeTiles = (list->id == VBO_SCENE_TILE || list->id == VBO_SCENE_OBJ) && GPU3DS.currentRenderState.shader == SPROGRAM_TILES;
    const bool vsOnly = g_gpuProbeMask.vsOnly && probeTiles;
    if (vsOnly != s_vsOnlyBound) {
        s_vsOnlyWanted = vsOnly;
        GPU3DS.appliedRenderState.shader = SPROGRAM_UNSET;   // rebind: the other tile program
    }
    gpu3dsApplyRenderState(&GPU3DS.currentRenderState);
    gpu3dsSetAttributeBuffers(list);
    const u64 profT1 = prof ? svcGetSystemTick() : 0;

    // the scissor is set for every draw: a target change resets it
    const bool probeCut = g_gpuProbeMask.noFill && probeTiles;
    int passes = 1;         // under a cut: one per kept rectangle, none when nothing is kept
    bool keep = false;
    if (probeCut) C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, 0, 1, 1);
    else if (s_cutOn) {
        GPU3DSExt.cutDraws++;
        GPU3DSExt.cutPx += (u32)((s_cut[2] - s_cut[0]) * (s_cut[3] - s_cut[1]));
        // GPU Cost Probe step 15: the inverted test for every cut draw, as until 2026-12-31
        keep = !g_gpuProbeMask.cutInvert && cover_use_keep((int)n, s_keepN);
        if (!keep) C3D_SetScissor(GPU_SCISSOR_INVERT, (u32)s_cut[0], (u32)s_cut[1], (u32)s_cut[2], (u32)s_cut[3]);
        else {
            passes = s_keepN;
            if (passes == 0) { GPU3DSExt.cutSkips++; s_frameDraws--; s_frameVerts -= n; }
            else { s_frameDraws += (u32)(passes - 1); s_frameVerts += n * (u32)(passes - 1); }
        }
    }
    else if (s_probeScissorOn) C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    s_probeScissorOn = probeCut || s_cutOn;

    for (int p = 0; p < passes; p++) {
        if (keep) C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)s_keep[p].x0, (u32)s_keep[p].y0, (u32)s_keep[p].x1, (u32)s_keep[p].y1);
        if (vsOnly) {
            // two vertices a tile, read as triangles: the same vertex shader
            // runs, in whole triangles
            const int n3 = (indices != NULL || from >= 0 ? count : list->count) / 3 * 3;
            if (n3 > 0) {
                if (indices != NULL) C3D_DrawElements(GPU_TRIANGLES, n3, C3D_UNSIGNED_SHORT, indices);
                else C3D_DrawArrays(GPU_TRIANGLES, from >= 0 ? from : list->from, n3);
            }
        } else if (indices != NULL) {
            C3D_DrawElements(list->primitive, count, C3D_UNSIGNED_SHORT, indices);
        } else if (from >= 0) {
            C3D_DrawArrays(list->primitive, from, count);
        } else {
            C3D_DrawArrays(list->primitive, list->from, list->count);
        }
    }
    // a list drawn from its own cursor moves on, drawn or not
    if (indices == NULL && from < 0) {
        list->from += list->count;
        list->count = 0;
    }

    if (prof) eye_profile_draw(&GPU3DSExt.eyeProf, profT0, profT1, svcGetSystemTick());
    t3dsStopTimer(TIMER_DRAW);
}

// GPU busy time: the tick of each P3D event (command list processed).
// libctru's GSP thread wakes on the main thread's core for that interrupt
// anyway and runs a callback of ours, which stamps the tick with no thread
// of ours waking. citro3d itself waits on its GX queue callback, not on
// this slot, so nothing is taken from it.
//
// Until 2026-12-31 a thread of ours waited for the event and stamped: one
// more switch away from the main thread at every P3D interrupt. On the
// console (afdf6c9, five alternations of 30 s) the callback took 1% off
// the core's window, drawn and skipped frames alike. The thread stays,
// parked, as the test switch's other half (pmu_profile.h, PMU_P3D_*);
// with the switch off the callback stamps.
static volatile bool s_p3dByCallback = true;
static LightEvent    s_p3dThreadPark;

static inline void gpu3dsP3DStamp()
{
    GPU3DSExt.gpuDoneTick = svcGetSystemTick();
    pmu3dsNoteWake(PMU_WAKER_P3D);     // the test switch's census
}

static void gpu3dsP3DThread(void *)
{
    bool parked = false;
    for (;;) {
        if (s_p3dByCallback) { LightEvent_Wait(&s_p3dThreadPark); parked = true; continue; }
        gspWaitForEvent(GSPGPU_EVENT_P3D, parked);     // back from the park: not the interrupts that came meanwhile
        parked = false;
        if (!s_p3dByCallback) gpu3dsP3DStamp();
    }
}

static void gpu3dsP3DCallback(void *)
{
    if (s_p3dByCallback) gpu3dsP3DStamp();
}

// the GSP interrupts nothing of ours waits for: libctru's GSP thread still
// wakes for each on the main thread's core
static void gpu3dsGspOtherCallback(void *)
{
    pmu3dsNoteWake(PMU_WAKER_GSP);
}

static void gpu3dsStartP3DThread()
{
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    LightEvent_Init(&s_p3dThreadPark, RESET_ONESHOT);
    threadCreate(gpu3dsP3DThread, NULL, 0x800, prio - 2, -2, true);   // above the main thread: stamps before it resumes (parks at once: the callback stamps)
    gspSetEventCallback(GSPGPU_EVENT_P3D, gpu3dsP3DCallback, NULL, false);
}

// The test switch's census of the GSP interrupts, and who stamps the P3D
// one. Off: only the P3D callback is left with libctru, and it stamps.
void gpu3dsPmuCensus(bool on, bool p3dByCallback)
{
    static const GSPGPU_Event other[] = { GSPGPU_EVENT_PSC0, GSPGPU_EVENT_PSC1, GSPGPU_EVENT_PPF, GSPGPU_EVENT_DMA };
    for (unsigned i = 0; i < sizeof(other) / sizeof(other[0]); i++)
        gspSetEventCallback(other[i], on ? gpu3dsGspOtherCallback : NULL, NULL, false);
    const bool byCallback = !on || p3dByCallback;
    if (byCallback) {
        gspSetEventCallback(GSPGPU_EVENT_P3D, gpu3dsP3DCallback, NULL, false);
        s_p3dByCallback = true;         // the thread parks at its next wake
    } else {
        s_p3dByCallback = false;
        LightEvent_Signal(&s_p3dThreadPark);
        gspSetEventCallback(GSPGPU_EVENT_P3D, NULL, NULL, false);
    }
}

// Before a submission: everything the CPU wrote that the draws recorded
// so far read leaves the CPU cache, each byte once (flush_span.h and the
// written-since marks in gpu3dsFlushFrameWrites). A frame with no draw
// reads nothing: its lists and tile cache rows wait for one that does.
static void gpu3dsFlushDrawnWrites()
{
    if (s_frameDraws == 0)
        return;
    for (int i = 0; i < VBO_COUNT; i++)
        gpu3dsFlushListWrites(&GPU3DS.vertices[i]);
    gpu3dsFlushFrameWrites();
}

// our FrameSplit: stamps the frame's first submission (gpu=)
void gpu3dsFrameSplit()
{
    const u64 t0 = svcGetSystemTick();
    if (GPU3DSExt.gpuSubmitTick == 0) GPU3DSExt.gpuSubmitTick = t0;
    // the piece submitted here runs at once: the vertices, indices and
    // texels its draws read must be in RAM, as at the frame's end
    gpu3dsFlushDrawnWrites();
    // GX_CMDLIST_FLUSH: the GX flushes this piece of the command list from
    // the CPU cache. citro3d does not (only C3D_FrameEnd flushes, the whole
    // heap, and the partial end-of-frame flush below turned that off), so
    // without the bit the GPU ran whatever the RAM still held for these
    // bytes: last frame's list most of the time, a list that never ends
    // when the frame's shape had just changed (the console froze in the
    // next C3D_FrameBegin, 2026-11-11)
    const u64 t1 = svcGetSystemTick();
#ifdef PROBE_FLUSH_TRACE
    if (g_flushTrace) log3dsWrite("[probe][flush] -- split, %d draws so far", s_frameDraws);
#endif
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    const u64 t2 = svcGetSystemTick();
    GPU3DSExt.splitGxTicks += t2 - t1;
    GPU3DSExt.splitTicks += t2 - t0;
}

bool gpu3dsFrameBegin(u8 flags, bool ingame, bool isSecondScreen)
{
    t3dsStartTimer(TIMER_GPU_WAIT);
    const u64 waitTick0 = svcGetSystemTick();
    const bool began = C3D_FrameBegin(flags);
    GPU3DSExt.gpuWaitLast = svcGetSystemTick() - waitTick0;
    GPU3DSExt.gpuWaitTicks += GPU3DSExt.gpuWaitLast;
    t3dsStopTimer(TIMER_GPU_WAIT);
    if (!began)
        return false;
    // the previous frame's GPU is done here (C3D_FrameBegin waited for it):
    // its busy span is submit -> the P3D thread's last stamp
    if (GPU3DSExt.gpuSubmitTick != 0) {
        const u64 done = GPU3DSExt.gpuDoneTick;
        GPU3DSExt.gpuBusyLast = done > GPU3DSExt.gpuSubmitTick ? done - GPU3DSExt.gpuSubmitTick : 0;
        GPU3DSExt.gpuBusyTicks += GPU3DSExt.gpuBusyLast;
        GPU3DSExt.gpuBusyFrames++;
        GPU3DSExt.gpuSubmitTick = 0;
    }

    // invalidate so next gpu3dsApplyRenderState re-applies the target
    GPU3DS.appliedRenderState.target = TARGET_UNSET;
    GPU3DS.currentVboId = VBO_COUNT;
    
	gpu3dsPrepareListForNextFrame(&GPU3DS.vertices[VBO_SCREEN]);
	gpu3dsSetDefaultRenderState(ingame ? SPROGRAM_TILES : SPROGRAM_SCREEN, isSecondScreen);

    return true;
}

void gpu3dsFrameEnd(u8 flags)
{
    t3dsStartTimer(TIMER_FLUSH);
    const u64 flushTick0 = svcGetSystemTick();
    if (GPU3DSExt.gpuSubmitTick == 0) GPU3DSExt.gpuSubmitTick = flushTick0;
#ifdef GPU_FULL_FLUSH
    // diagnostic fallback: citro3d flushes the whole linear heap
    C3D_FrameEnd(flags);
#else
    // flush only what this frame wrote (docs/perf-backlog.md B1); the
    // GX_CMDLIST_FLUSH bit keeps citro3d from the whole-heap flush and
    // has the GX flush the command list itself
    gpu3dsFlushDrawnWrites();
#ifdef PROBE_FLUSH_TRACE
    if (g_flushTrace) {
        log3dsWrite("[probe][flush] -- end, %d draws", s_frameDraws);
        for (int i = 0; i < VBO_COUNT; i++)
            log3dsWrite("[probe][flush] vbo %d at %p..%p vsize %d", i, GPU3DS.vertices[i].data_base, (u8 *)GPU3DS.vertices[i].data_base + GPU3DS.vertices[i].sizeInBytes, (int)GPU3DS.vertices[i].vertexSize);
        log3dsWrite("[probe][flush] ibo %p atlas %p", GPU3DSExt.layerList.ibo, GPU3DS.textures[SNES_TILE_CACHE].tex.data);
    }
#endif
    C3D_FrameEnd(flags | GX_CMDLIST_FLUSH);
#endif
    GPU3DSExt.layerList.iboCursor = 0;   // ibo_cursor.h: the frame's index ranges are submitted
    GPU3DSExt.flushTicks += svcGetSystemTick() - flushTick0;
    t3dsStopTimer(TIMER_FLUSH);
    GPU3DSExt.drawCallsLast = s_frameDraws; GPU3DSExt.drawVertsLast = s_frameVerts;
    GPU3DSExt.drawCalls += s_frameDraws;    GPU3DSExt.drawVerts += s_frameVerts;
    s_frameDraws = s_frameVerts = 0;
    for (int b = 0; b < 4; b++) {
        GPU3DSExt.bgTilesLast[b] = GPU3DSExt.bgTiles[b]; GPU3DSExt.bgOpaqueLast[b] = GPU3DSExt.bgOpaque[b];
        GPU3DSExt.bgTiles[b] = GPU3DSExt.bgOpaque[b] = 0;
    }
    GPU3DSExt.culledTilesLast = GPU3DSExt.culledTiles; GPU3DSExt.culledTilesWin += GPU3DSExt.culledTiles; GPU3DSExt.culledTiles = 0;
    GPU3DSExt.probeDumpDraws = false;
#ifdef PROBE_FBDUMP
    // the Azahar build has no probe menu: dump one frame in every 300
    static u32 s_dumpEvery = 0;
    if ((++s_dumpEvery % 300) == 0) GPU3DSExt.probeDumpDraws = true;
#endif
}

bool gpu3dsSetTopMode()
{
    bool fromWide = gfxIsWide();
    bool from3D = gfxIs3D();

    GPU3DS.topMode = gpu3dsGetTopMode();
    bool changed = false;

    bool toWide = (GPU3DS.topMode == TOP_MODE_WIDE);
    if (gfxIsWide() != toWide) {
        gfxSetWide(toWide);
        GPU3DS.screenTargets[SCREEN_TARGET_LEFT]->frameBuf.height = toWide ? SCREEN_TOP_WIDTH * 2 : SCREEN_TOP_WIDTH;
        changed = true;
    }

    if (!toWide) {
        bool to3D = (GPU3DS.topMode == TOP_MODE_3D);
        if (gfxIs3D() != to3D) {
            gfxSet3D(to3D);
            changed = true;
        }
    }

    // Clear the old frame so it can't flash under the new mode.
    // Only needed when leaving wide, or going 3D -> 2D
    if (changed && ((fromWide && !toWide) || (from3D && GPU3DS.topMode == TOP_MODE_2D))) {
        impl3dsClearTopFramebuffers();
    }

    return changed;
}

bool gpu3dsClearScreen(gfxScreen_t screen, bool isTopStereo) {
	SCREEN_TARGET targetId = screen == GFX_TOP ? SCREEN_TARGET_LEFT : SCREEN_TARGET_BOTTOM;

	if (!C3D_FrameDrawOn(GPU3DS.screenTargets[targetId])) {
		return false;
	}

	C3D_RenderTargetClear(GPU3DS.screenTargets[targetId], C3D_CLEAR_COLOR, 0, 0);

	if (isTopStereo && screen != GFX_BOTTOM) {
		C3D_RenderTargetClear(GPU3DS.screenTargets[SCREEN_TARGET_RIGHT], C3D_CLEAR_COLOR, 0, 0);
		C3D_FrameDrawOn(GPU3DS.screenTargets[SCREEN_TARGET_RIGHT]); // sets target->used flag
	}

    // invalidate so next gpu3dsApplyRenderState re-applies the target
    GPU3DS.appliedRenderState.target = TARGET_UNSET;

	return true;
}

bool gpu3dsInitialize()
{
    memset(&GPU3DS, 0, sizeof(GPU3DS)); // wipe everything to 0/NULL/false

    // spotlight dims are multiplicative: their neutral value is 1, not 0
    // (0 is a real value - it alpha-hides a priority in the 3D editor)
    GPU3DS.stereoPrioDimP0 = 1.0f;
    GPU3DS.stereoMode7Persp = 0.0f;
    GPU3DS.stereoMode7Fx = 0.0f;
    GPU3DS.stereoShadowRows = 0; GPU3DS.stereoShadowX = 2; GPU3DS.stereoShadowY = 2; GPU3DS.stereoShadowColor = 0; GPU3DS.stereoShadowAlpha = 4; GPU3DS.stereoShadowFade = 0; GPU3DS.stereoShadowSoft = 0; GPU3DS.stereoShadowQuality = 1;
    GPU3DS.stereoGlowRows = 0; GPU3DS.stereoGlowThresh = 8; GPU3DS.stereoGlowStrength = 4; GPU3DS.stereoGlowSoft = 1; GPU3DS.stereoGlowColor = 0; GPU3DS.stereoGlowPal = 255; GPU3DS.stereoGlowSpread = 0; GPU3DS.stereoGlowSource = 0; GPU3DS.stereoGlowPersist = 0; GPU3DS.stereoGlowQuality = 1; GPU3DS.stereoGlowRelative = 0;
    GPU3DSExt.shadowSoftLevel = 0; GPU3DSExt.shadowAlphaMul = 1.0f;   // until the frame loop steps the controller
    GPU3DS.stereoShadowOffY = 0.0f;
    GPU3DS.glowPalSet[0] = 255.0f; GPU3DS.glowPalSet[1] = 0.0f;
    GPU3DS.tierCascadeFlag = 0.0f;
    GPU3DS.mode7PerspApplied = -1.0f;
    GPU3DS.mode7PerspSet[0] = GPU3DS.mode7PerspSet[2] = GPU3DS.mode7PerspSet[3] = 0.0f;
    GPU3DS.mode7PerspSet[1] = 1.0f;
    GPU3DS.stereoPrioDimP1 = 1.0f;
    GPU3DS.stereoPrioDimP2 = 1.0f;
    GPU3DS.stereoPrioDimP3 = 1.0f;
    GPU3DS.stereoPrioDimApplied = 1.0f + 2.0f + 4.0f + 8.0f;
    // upper parallax tiers start parked (two-tier behaviour)
    GPU3DS.stereoParallaxBnd12 = STEREO_TIER_PARKED;
    GPU3DS.stereoParallaxBnd23 = STEREO_TIER_PARKED;
    GPU3DS.stereoParallaxHiApplied = STEREO_TIER_PARKED * 1048576.0f +
        STEREO_TIER_PARKED * 8388608.0f;

	vramFree(vramAlloc(0)); // vramInit()
    GPU3DS.vramTotal = vramSpaceFree();
    GPU3DS.linearMemTotal = linearSpaceFree();
	log3dsWrite("linear memory total: %dkb vram total: %dkb,", GPU3DS.linearMemTotal / 1024, GPU3DS.vramTotal / 1024);


    // Increased buffer size to 1MB for screens with heavy effects (multiple wavy backgrounds and line-by-line windows).
    // 8x: the stereo dual layer pass doubles per-frame GPU commands; at 4x
    // heavy scenes overflowed mid-frame on hardware (right eye lost draws)
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 8);
    C3D_CullFace(GPU_CULL_NONE);

    log3dsWrite("C3D_Init v");
    gpu3dsStartP3DThread();

    GPU_COLORBUF colorBufFmt = (GPU_COLORBUF)gpu3dsGetTransferFmt((GPU_TEXCOLOR)DISPLAY_TRANSFER_FMT);

    // no depth buffer needed for screen targets
    // Allocate the top-left target at the full 800px wide-mode height
    GPU3DS.screenTargets[SCREEN_TARGET_LEFT] = C3D_RenderTargetCreate(SCREEN_HEIGHT, SCREEN_TOP_WIDTH * 2, colorBufFmt, -1);
    // initial viewport height is 400 (non-wide)
    GPU3DS.screenTargets[SCREEN_TARGET_LEFT]->frameBuf.height = SCREEN_TOP_WIDTH;
    C3D_RenderTargetSetOutput(GPU3DS.screenTargets[SCREEN_TARGET_LEFT], GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);

    GPU3DS.screenTargets[SCREEN_TARGET_RIGHT] = C3D_RenderTargetCreate(SCREEN_HEIGHT, SCREEN_TOP_WIDTH, colorBufFmt, -1);
    // Save ~281KB of VRAM (240x400 RGB8):
    // 3D mode and wide mode never run together, so the right eye can reuse the second half
    // of LEFT's 800px buffer (which only wide mode uses) instead of getting its own.
    // Free RIGHT's buffer and clear ownsColor so it isn't freed twice on delete
    {
        C3D_RenderTarget *right = GPU3DS.screenTargets[SCREEN_TARGET_RIGHT];
        if (right->ownsColor && right->frameBuf.colorBuf) {
            vramFree(right->frameBuf.colorBuf);
        }
        right->ownsColor = false;
        u32 offset = C3D_CalcColorBufSize(SCREEN_HEIGHT, SCREEN_TOP_WIDTH, colorBufFmt);
        right->frameBuf.colorBuf = (u8 *)GPU3DS.screenTargets[SCREEN_TARGET_LEFT]->frameBuf.colorBuf + offset;
    }
    C3D_RenderTargetSetOutput(GPU3DS.screenTargets[SCREEN_TARGET_RIGHT], GFX_TOP, GFX_RIGHT, DISPLAY_TRANSFER_FLAGS);

    GPU3DS.screenTargets[SCREEN_TARGET_BOTTOM] = C3D_RenderTargetCreate(SCREEN_HEIGHT, SCREEN_BOTTOM_WIDTH, colorBufFmt, -1);
    C3D_RenderTargetSetOutput(GPU3DS.screenTargets[SCREEN_TARGET_BOTTOM], GFX_BOTTOM, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);

    log3dsWrite("C3D_RenderTargetSetOutput v");
    
    GPU3DS.isReal3DS = isReal3DS();
    log3dsWrite("Real 3DS: %s", GPU3DS.isReal3DS ? "v" : "x");

    u8 model = 0;
    cfguInit();
    CFGU_GetSystemModel(&model);
    cfguExit();
    GPU3DS.model = (CFG_SystemModel)model;
    log3dsWrite("Model: %d", GPU3DS.model);

    // Initialize the projection matrix for the top / bottom
    // screens
    //
    Mtx_OrthoTilt(&GPU3DS.projectionTopScreen, 0.0f, 400.0f, 240.0f, 0.0f, 0.0f, 1.0f, true);
    Mtx_OrthoTilt(&GPU3DS.projectionBottomScreen, 0.0f, 320.0f, 240.0f, 0.0f, 0.0f, 1.0f, true);

    // Initialize all shaders to empty
    //
    for (int i = 0; i < SPROGRAM_COUNT; i++)
    {
        GPU3DS.shaders[i].dvlb = NULL;
    }

    return true;
}


void gpu3dsFinalize()
{
	log3dsWrite("Free up all shaders' DVLB");
    for (int i = 0; i < SPROGRAM_COUNT; i++)
    {
        if (GPU3DS.shaders[i].dvlb)
            DVLB_Free(GPU3DS.shaders[i].dvlb);
    }

	log3dsWrite("delete the render targets");
    
    for (int i = 0; i < SCREEN_TARGET_COUNT; i++)
    {
   	    C3D_RenderTargetDelete(GPU3DS.screenTargets[i]);
    }

	log3dsWrite("C3D_Fini");
	C3D_Fini();

	log3dsWrite("gfxExit");
	gfxExit();
}

void gpu3dsEnableAlphaTestNotEqualsZero()
{
    C3D_AlphaTest(true, GPU_NOTEQUAL, 0x00);
}

void gpu3dsEnableAlphaTestGreaterThanEquals(uint8 alpha)
{
    C3D_AlphaTest(true, GPU_GEQUAL, alpha);
}

void gpu3dsDisableAlphaTest()
{
    C3D_AlphaTest(false, GPU_NOTEQUAL, 0x00);
}

u32 gpu3dsGetNextPowerOf2(u32 v) {
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;

    v++;

    const u32 min = 8;

    return (!v || v >= min ? v : min);
}

int gpu3dsGetPixelSize(GPU_TEXCOLOR pixelFormat)
{
    if (pixelFormat == GPU_RGBA8)
        return 4;
    if (pixelFormat == GPU_RGB8)
        return 3;
    if (pixelFormat == GPU_RGBA5551)
        return 2;
    if (pixelFormat == GPU_RGB565)
        return 2;
    if (pixelFormat == GPU_RGBA4)
        return 2;
    return 0;
}

// Return bits per pixel
size_t gpu3dsGetFmtSize(GPU_TEXCOLOR fmt)
{
	switch (fmt)
	{
		case GPU_RGBA8:
			return 32;
		case GPU_RGB8:
			return 24;
		case GPU_RGBA5551:
		case GPU_RGB565:
		case GPU_RGBA4:
		case GPU_LA8:
		case GPU_HILO8:
			return 16;
		case GPU_L8:
		case GPU_A8:
		case GPU_LA4:
		case GPU_ETC1A4:
			return 8;
		case GPU_L4:
		case GPU_A4:
		case GPU_ETC1:
			return 4;
		default:
			return 0;
	}
}

s8 gpu3dsGetTransferFmt(GPU_TEXCOLOR fmt)
{
    switch (fmt)
    {
        case GPU_RGBA8:
            return GX_TRANSFER_FMT_RGBA8;

        case GPU_RGB8:
            return GX_TRANSFER_FMT_RGB8;

        case GPU_RGBA5551:
            return GX_TRANSFER_FMT_RGB5A1;

        case GPU_RGB565:
            return GX_TRANSFER_FMT_RGB565;

        case GPU_RGBA4:
            return GX_TRANSFER_FMT_RGBA4;

        // unsupported Formats
        // ETC1, L8, A8, etc. cannot be used in hardware transfers
        default:
            return -1;
    }
}

u8 gpu3dsGetFrameBufferFmt(GPU_TEXCOLOR fmt, bool isDepthBuffer)
{
    size_t bitsPerPixel = gpu3dsGetFmtSize(fmt);

    if (isDepthBuffer)
    {
        GPU_DEPTHBUF depthFmt;

        switch (bitsPerPixel)
        {
            case 16:
                depthFmt = GPU_RB_DEPTH16;
                break;
            case 24:
                depthFmt = GPU_RB_DEPTH24;
                break;
            default:
                depthFmt = GPU_RB_DEPTH24_STENCIL8;
        }

        return (u8)depthFmt;
    }

    GPU_COLORBUF colorFmt;

    if (bitsPerPixel == 16)
    {
        switch (fmt)
        {
            case GPU_RGBA5551:
                colorFmt = GPU_RB_RGBA5551;
                break;
            case GPU_RGB565:
                colorFmt = GPU_RB_RGB565;
                break;
            default:
                colorFmt = GPU_RB_RGBA4;
        }
    } 
    else if (bitsPerPixel == 24)
        colorFmt = GPU_RB_RGB8;
    else 
        colorFmt = GPU_RB_RGBA8;
    
    return (u8)colorFmt;
}

bool gpu3dsAllocVramTextureAndTarget(SGPUTexture *texture, const SGPUTextureConfig *config)
{
    texture->id = config->id;
    u32 w_pow2 = gpu3dsGetNextPowerOf2(config->width);
    u32 h_pow2 = gpu3dsGetNextPowerOf2(config->height);

    if (!C3D_TexInitVRAM(&texture->tex, w_pow2, h_pow2, config->fmt)) {
        return false;
    }

    texture->tex.param = config->param;

    texture->scale[3] = 1.0f / config->width;  // x
    texture->scale[2] = 1.0f / config->height; // y
    texture->scale[1] = 0; // z
    texture->scale[0] = 0; // w

    // (citra only?) fixes broken mode7 texture on f-zero start screen 
    // (and probably other games)
    gpu3dsClearTexture(texture, 0);

    // 3DS does not allow rendering to a viewport whose width > 512.
    const u32 maxViewportWidth = 512;
    
    u32 vpWidth = w_pow2 > maxViewportWidth ? maxViewportWidth : w_pow2;
    u32 vpHeight = h_pow2 > maxViewportWidth ? maxViewportWidth : h_pow2;

	// bubble2k's orthographic implementation had some adjustments for 0xA and 0xB (see 3dsmatrix.cpp in older versions)
    // which seem required for the shader logic in shader_tiles and shader_mode7
	// We do this here as well to match the projection matrix
    float near = 0.0f;
    float far = 1.0f;
    Mtx_Ortho(&texture->projection, 0.0f, vpWidth, 0.0f, vpHeight, near, far, true);
    texture->projection.m[8] = near / (far - near);
    texture->projection.m[9] = 1 / (near - far);

    bool createTargetFromTex = w_pow2 <= maxViewportWidth && h_pow2 <= maxViewportWidth;

    if (createTargetFromTex) {       
        texture->target = C3D_RenderTargetCreateFromTex(&texture->tex, GPU_TEXFACE_2D, 0, -1);
    }
    else {
        // for our 1024x1024 texture we need to temporarily shrink dimensions to force 512 stride configuration
        // we could also create a custom render target via C3D_RenderTargetCreate but we rather save vram here
        u16 textureWidth = texture->tex.width;
        u16 textureHeight = texture->tex.height;

        texture->tex.width = vpWidth;
        texture->tex.height = vpHeight;

        texture->target = C3D_RenderTargetCreateFromTex(&texture->tex, GPU_TEXFACE_2D, 0, -1);

        texture->tex.width = textureWidth;
        texture->tex.height = textureHeight;
    }

    return texture->target != NULL;
}

bool gpu3dsAllocLinearTexture(SGPUTexture *texture, const SGPUTextureConfig *config)
{
    texture->id = config->id;
    u32 w_pow2 = gpu3dsGetNextPowerOf2(config->width);
    u32 h_pow2 = gpu3dsGetNextPowerOf2(config->height);

    if (!C3D_TexInit(&texture->tex, w_pow2, h_pow2, config->fmt)) {
        return false;
    }

    texture->tex.param = config->param;

    texture->scale[3] = 1.0f / config->width;  // x
    texture->scale[2] = 1.0f / config->height; // y
    texture->scale[1] = 0; // z
    texture->scale[0] = 0; // w

    memset(C3D_Tex2DGetImagePtr(&texture->tex, 0, NULL), 0, texture->tex.size);
    GSPGPU_FlushDataCache(C3D_Tex2DGetImagePtr(&texture->tex, 0, NULL), texture->tex.size);

    return true;
}

void gpu3dsClearTexture(SGPUTexture *texture, u32 color) {
    if (texture == nullptr)
        return;

    void *texImage = C3D_Tex2DGetImagePtr(&texture->tex, 0, NULL);

    C3D_SyncMemoryFill(
        (u32 *)texImage, color, (u32 *)((u8 *)texImage + texture->tex.size), 
        BIT(0) | (colorFmtSizes[texture->tex.fmt] << 8), NULL, 0, NULL, 0);
}

void gpu3dsDestroyTexture(SGPUTexture *texture)
{
    if (texture == NULL) {
        return;
    }

    if (texture->target != NULL) {
   	    C3D_RenderTargetDelete(texture->target);
    }
    // the layer scratch texture borrows the Mode 7 texture's memory
    if (texture->id == SNES_SCRATCH) texture->tex.data = NULL;
    
    if (texture->tex.data != NULL) {
        C3D_TexDelete(&texture->tex);
    }
}
bool gpu3dsInitializeShaderUniformLocations()
{


     // used by shader_screen (v), shader_tiles (g), shader_mode7 (g)
    GPU3DS.shaderULocs[ULOC_PROJECTION] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_SCREEN].shaderProgram.vertexShader, "projection");
    GPU3DS.shaderULocs[ULOC_TEX_SCALE] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_SCREEN].shaderProgram.vertexShader, "textureScale");
    
     // used by shader_tiles (v)
    GPU3DS.shaderULocs[ULOC_TEX_OFFSET] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_TILES].shaderProgram.vertexShader, "textureOffset");
    
     // used by shader_mode7 (v)
    GPU3DS.shaderULocs[ULOC_UPDATE_FRAME] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_MODE7].shaderProgram.vertexShader, "updateFrame");
    
     // used by shader_tiles (v) and shader_mode7 (v) for stereo parallax
    GPU3DS.shaderULocs[ULOC_STEREO_IOD] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_TILES].shaderProgram.vertexShader, "stereoIOD");
    GPU3DS.shaderULocs[ULOC_STEREO_DIM] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_TILES].shaderProgram.vertexShader, "stereoDim");
    GPU3DS.shaderULocs[ULOC_STEREO_IOD2] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_TILES].shaderProgram.vertexShader, "stereoIOD2");
    GPU3DS.shaderULocs[ULOC_MODE7_PERSP] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_TILES].shaderProgram.vertexShader, "mode7Persp");
    GPU3DS.shaderULocs[ULOC_GLOW_PAL] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_TILES].shaderProgram.vertexShader, "glowPal");
    GPU3DS.shaderULocs[ULOC_STEREO_FOG] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_TILES].shaderProgram.vertexShader, "stereoFog");
    GPU3DS.shaderULocs[ULOC_STEREO_GHOST] = shaderInstanceGetUniformLocation(GPU3DS.shaders[SPROGRAM_TILES].shaderProgram.vertexShader, "stereoGhost");

	bool uLocsInvalid = false;

    for (int i = 0; i < ULOC_COUNT; i++) {
        if (GPU3DS.shaderULocs[i] == -1) {
            uLocsInvalid = true;
            break;
        }
    }
    
    return !uLocsInvalid;
}

void gpu3dsLoadShader(SGPU_SHADER_PROGRAM shaderIndex, u32 *shaderBinary,
    int size, int geometryShaderStride)
{
	GPU3DS.shaders[shaderIndex].dvlb = DVLB_ParseFile((u32 *)shaderBinary, size);

	shaderProgramInit(&GPU3DS.shaders[shaderIndex].shaderProgram);
	shaderProgramSetVsh(&GPU3DS.shaders[shaderIndex].shaderProgram,
        &GPU3DS.shaders[shaderIndex].dvlb->DVLE[0]);

	if (geometryShaderStride)
    {
		shaderProgramSetGsh(&GPU3DS.shaders[shaderIndex].shaderProgram,
			&GPU3DS.shaders[shaderIndex].dvlb->DVLE[1], geometryShaderStride);
    }

    if (shaderIndex == SPROGRAM_TILES) {
        shaderProgramInit(&s_tilesVsOnlyProgram);
        shaderProgramSetVsh(&s_tilesVsOnlyProgram, &GPU3DS.shaders[shaderIndex].dvlb->DVLE[0]);
    }
}

void gpu3dsEnableAlphaBlending()
{
    C3D_AlphaBlend(
        GPU_BLEND_ADD,
        GPU_BLEND_ADD,
        GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
        GPU_ONE, GPU_ZERO
    );
}

void gpu3dsDisableAlphaBlending()
{
    C3D_AlphaBlend(
        GPU_BLEND_ADD,
        GPU_BLEND_ADD,
        GPU_ONE, GPU_ZERO,
        GPU_ONE, GPU_ZERO
    );
}

// Ghost passes: src-alpha blend on RGB, dest alpha preserved. The render
// texture's alpha is the color-math mask (DST_ALPHA blends read it), so the
// ghosts' low alpha must never be written into it.
void gpu3dsEnableGhostBlending()
{
    C3D_AlphaBlend(
        GPU_BLEND_ADD,
        GPU_BLEND_ADD,
        GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
        GPU_ZERO, GPU_ONE
    );
}

void gpu3dsDisableAlphaBlendingKeepDestAlpha()
{
    C3D_AlphaBlend(
        GPU_BLEND_ADD,
        GPU_BLEND_ADD,
        GPU_ONE, GPU_ZERO,
        GPU_ZERO, GPU_ONE
    );
}

void gpu3dsEnableAdditiveBlending()
{
    C3D_AlphaBlend(
        GPU_BLEND_ADD,
        GPU_BLEND_ADD,
        GPU_DST_ALPHA, GPU_ONE,
        GPU_ONE, GPU_ZERO
    );
}

void gpu3dsEnableSubtractiveBlending()
{
	C3D_AlphaBlend(
        GPU_BLEND_REVERSE_SUBTRACT,
        GPU_BLEND_ADD,
        GPU_DST_ALPHA, GPU_ONE,
        GPU_ONE, GPU_ZERO
    );
}

void gpu3dsEnableAdditiveDiv2Blending()
{
    C3D_BlendingColor(0xFF000000);
    C3D_AlphaBlend(
        GPU_BLEND_ADD,
        GPU_BLEND_ADD,
        GPU_DST_ALPHA, GPU_ONE_MINUS_DST_ALPHA,
        GPU_ONE, GPU_ZERO
    );
}

void gpu3dsEnableSubtractiveDiv2Blending()
{
    C3D_BlendingColor(0xFF000000);
    C3D_AlphaBlend(
        GPU_BLEND_REVERSE_SUBTRACT,
        GPU_BLEND_ADD,
        GPU_DST_ALPHA, GPU_ONE_MINUS_DST_ALPHA,
        GPU_ONE, GPU_ZERO
    );
}

void gpu3dsResetState()
{
    gpu3dsResetLayerSectionLimits(&GPU3DSExt.layerList);

    GPU3DS.currentRenderTargetDim = 0;
    GPU3DS.currentTextureDim = 0;
    GPU3DS.currentVboId = VBO_COUNT;

    // Set current to known defaults
    GPU3DS.currentRenderState.packed = 0;
    GPU3DS.currentRenderState.textureBind = TEX_UNSET;
    GPU3DS.currentRenderState.textureEnv = TEX_ENV_UNSET;
    GPU3DS.currentRenderState.alphaTest = ALPHA_TEST_UNSET;
    GPU3DS.currentRenderState.alphaBlending = ALPHA_BLENDING_UNSET;
    GPU3DS.currentRenderState.shader = SPROGRAM_UNSET;
    GPU3DS.currentRenderState.target = TARGET_UNSET;
    GPU3DS.currentRenderState.depthTest = SGPU_STATE_UNSET;
    GPU3DS.currentRenderState.textureOffset = SGPU_STATE_UNSET;
    
    // Set applied to same values so no spurious diffs occur before first frame
    GPU3DS.appliedRenderState = GPU3DS.currentRenderState;

	gpu3dsClearTextureEnv(1);
	gpu3dsClearTextureEnv(2);
	gpu3dsClearTextureEnv(3);
	gpu3dsClearTextureEnv(4);
	gpu3dsClearTextureEnv(5);
}

void gpu3dsSetRenderTargetToFrameBuffer(SGPU_TARGET_ID targetId)
{
    gfxScreen_t screen = targetId == TARGET_SCREEN_GAME ? settings3DS.GameScreen : settings3DS.SecondScreen;
    SCREEN_TARGET screenTarget;

    if (screen == GFX_TOP)
#ifdef PROBE_SBS
        screenTarget = SCREEN_TARGET_LEFT;   // both eyes composite side by side on one framebuffer
#else
        screenTarget = GPU3DS.activeSide == GFX_RIGHT ? SCREEN_TARGET_RIGHT : SCREEN_TARGET_LEFT;
#endif
    else
        screenTarget = SCREEN_TARGET_BOTTOM;

    C3D_FrameDrawOn(GPU3DS.screenTargets[screenTarget]);
}

void gpu3dsSetRenderTargetToTexture(SGPU_TARGET_ID target)
{
    // right-eye frames render the main screen into the retained right-eye
    // texture. Redirected here (not via a new SGPU_TARGET_ID) so the packed
    // render state keeps its 3-bit target field; same 512x256 dims = same
    // projection, so the state diffing stays correct.
    // a layer scratch image under construction (layer_scratch.h): the same
    // 512x256 dims as the sub screen, so its projection applies
    if (target == TARGET_SNES_SUB && GPU3DS.scratchBuild) {
        C3D_FrameDrawOn(GPU3DS.textures[SNES_SCRATCH].target);
        return;
    }
    if (target == TARGET_SNES_MAIN && GPU3DS.stereoRightPass) {
        C3D_FrameDrawOn(GPU3DS.textures[SNES_MAIN_RIGHT].target);
        return;
    }
    if (target == TARGET_SNES_GLOW && GPU3DS.stereoRightPass && GPU3DS.glowRightAvailable) {
        C3D_FrameDrawOn(GPU3DS.textures[SNES_GLOW_RIGHT].target);   // same dims and projection as SNES_GLOW
        return;
    }

    SGPUTexture *texture = &GPU3DS.textures[target];

    C3D_FrameDrawOn(texture->target);
}

void gpu3dsBindTexture(SGPU_TEXTURE_ID textureId)
{
    SGPUTexture *texture = &GPU3DS.textures[textureId];
    
    // texture params are dynamic for main and mode7 texture
    // (SNES_MAIN_RIGHT is the stereo right-eye copy of SNES_MAIN and must
    // follow the same screen filter, or the right eye stays unfiltered)
    if (textureId == SNES_MAIN || textureId == SNES_MAIN_RIGHT)
    {
        GPU_TEXTURE_FILTER_PARAM filter;
        if (screenshot.dirty) {
            filter = screenshot.scale != 1.0f ? GPU_LINEAR : GPU_NEAREST;
        } else {
            bool imageScaled =
                settings3DS.ScreenStretch != Setting::ScreenStretch::None || settings3DS.Overscan;
            filter = (imageScaled && settings3DS.ScreenFilter == Setting::ScreenFilter::Smooth)
                ? GPU_LINEAR : GPU_NEAREST;
        }

	    C3D_TexSetFilter(&texture->tex, filter, filter);
    }
    else if  (textureId == SNES_MODE7_FULL)
    {
        GPU_TEXTURE_WRAP_PARAM wrap = PPU.Mode7Repeat == 0 ? GPU_REPEAT : GPU_CLAMP_TO_BORDER;
        C3D_TexSetWrap(&texture->tex, wrap, wrap);

        GPU_TEXTURE_FILTER_PARAM m7filter =
            (!screenshot.dirty && settings3DS.Mode7BilinearFilter)
            ? GPU_LINEAR
            : GPU_NEAREST;

        C3D_TexSetFilter(&texture->tex, m7filter, m7filter);
    }

    C3D_TexBind(0, &texture->tex);
}
