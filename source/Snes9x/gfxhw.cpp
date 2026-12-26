#include "../layer_defer.h"
// palette stamp of a decoded (tile, palette): one entry with its atlas position
#define TILE_STAMP(tileAddrDiv8, pal)   GPU3DSExt.tileCache[COMPOSE_HASH((tileAddrDiv8), (pal))].stamp
#include "../m7map_index.h"
#include "copyright.h"


#include "snes9x.h"
#ifdef PROBE_INIDISP_LOG
#include "../3dslog.h"
extern int g_probeFrames;
#endif

#include "memmap.h"
#include "ppu.h"
#include "cpuexec.h"
#include "gfx.h"
#include "apu.h"
#include "msu1.h"
#include "cheats.h"
#include "cliphw.h"

#include <3ds.h>
#include "3dstimer.h"
#include "3dsgpu.h"
#include "3dsimpl_tilecache.h"
#include "3dsimpl_gpu.h"
#include "3dssettings.h"
#include "probecore.h"


extern uint8 Depths[8][4];
extern uint8 BGSizes [2];
extern struct SBG BG;

extern struct SLineData LineData[240];
extern struct SLineMatrixData LineMatrixData [240];

bool WindowingEnabled[241];

#define ON_MAIN(N) \
(GFX.r212c & (1 << (N)) && \
 !(PPU.BG_Forced & (1 << (N))))

#define SUB_OR_ADD(N) \
(GFX.r2131 & (1 << (N)))

#define ON_SUB(N) \
((GFX.r2130 & 0x30) != 0x30 && \
 (GFX.r2130 & 2) && \
 (GFX.r212d & (1 << N)) && \
 !(PPU.BG_Forced & (1 << (N))))

#define ON_SUB_PSEUDO(N) \
 ((GFX.r212d & (1 << N)))

#define ON_SUB_HIRES(N) \
((GFX.r212d & (1 << N)) && \
 !(PPU.BG_Forced & (1 << (N))))

#define ANYTHING_ON_SUB \
((GFX.r2130 & 0x30) != 0x30 && \
 (GFX.r2130 & 2) && \
 (GFX.r212d & 0x1f))

#define ADD_OR_SUB_ON_ANYTHING \
(GFX.r2131 & 0x3f)

#define ALPHA_ZERO 					0x6000 
#define ALPHA_0_5 					0x2000 
#define ALPHA_1_0 					0x4000

#define M7 19

#define CLIP_10_BIT_SIGNED(a) \
	((a) & ((1 << 10) - 1)) + (((((a) & (1 << 13)) ^ (1 << 13)) - (1 << 13)) >> 3)

// 1.0f / 256.0f
#define INV_M7_SCALE 0.00390625

int16 layerVerticesCount[5];

// M7-line VBO count at the start of the current section. The sub->main
// vertex reuse below may only redraw vertices built by THIS section;
// reusing an earlier section's lines redraws them with stale matrix data.
static int32 m7SectionVertexBase = 0;

// used to build up section state that gets stored for later via gpu3dsCommitLayerSection
SGPURenderState renderState;

DrawableVerticalSection drawableVerticalSections[4][241];
u16 drawableSectionCount[4] = { 0, 0, 0, 0 };


#define HDMA_PALETTE_VARIANT_CACHE_PROBES 16

typedef struct
{
	uint32 tilePalKey;
	uint32 paletteFrame;
	uint16 texturePos;
	uint16 generation;
} SHDMAPaletteVariantCacheEntry;

// In-frame BG palette variant cache for HDMA CGRAM updates.
// This handles per-scanline palette changes without 2-slot collisions.
static SHDMAPaletteVariantCacheEntry hdmaPaletteVariantCache[HDMA_PALETTE_VARIANT_CACHE_SIZE];

static uint32 hdmaPaletteVariantCacheFrameId = 0xffffffff;
static uint16 hdmaPaletteVariantTexturePos = MAX_TEXTURE_HASH_POSITIONS;
static uint16 hdmaPaletteVariantCacheGeneration = 1;

inline void __attribute__((always_inline)) S9xResetHdmaPaletteVariantCache()
{
	if (hdmaPaletteVariantCacheFrameId == ICPU.Frame)
		return;

	hdmaPaletteVariantCacheGeneration++;
	if (hdmaPaletteVariantCacheGeneration == 0)
	{
		// uint16 wrapped (~65k frames): memset once so gen 0 entries don't alias gen 1.
		memset(hdmaPaletteVariantCache, 0, sizeof(hdmaPaletteVariantCache));
		hdmaPaletteVariantCacheGeneration = 1;
	}
	hdmaPaletteVariantTexturePos = MAX_TEXTURE_HASH_POSITIONS;
	hdmaPaletteVariantCacheFrameId = ICPU.Frame;
}

inline uint16 __attribute__((always_inline)) S9xGetNextHdmaPaletteVariantTexturePos()
{
	uint16 texturePos = hdmaPaletteVariantTexturePos;
	hdmaPaletteVariantTexturePos++;
	if (hdmaPaletteVariantTexturePos >= MAX_TEXTURE_POSITIONS)
		hdmaPaletteVariantTexturePos = MAX_TEXTURE_HASH_POSITIONS;
	return texturePos;
}

// BG-level precheck: 
// check if the variant gate can possibly fire for ANY tile in this BG draw call
inline bool __attribute__((always_inline)) S9xVariantPossibleForBg(bool directColourMode, int paletteShift, int paletteMask, int startPalette)
{
	if (SNESGameFixes.PaletteCommitLine != -2 || directColourMode || !IPPU.HDMAAnyCGRAMTouched)
		return false;

	if (paletteShift == 2)
	{
		const int paletteBank = (startPalette >> 5) & 0x3;
		// Conservative BG-level precheck: any HDMA-touched sub-palette in this bank runs the path.
		// S9xUseHdmaPaletteVariantPath then checks the tile's actual sub-palette
		return IPPU.HDMAPalette4BGMask[paletteBank] != 0;
	}

	if (paletteShift == 4)
	{
		// pal ranges 0..15 so palette16Index covers all 16 windows;
		// any non-zero HDMA mask means some tile could trigger.
		return IPPU.HDMAPalette16Mask != 0;
	}

	return paletteShift == 0;
}


inline bool __attribute__((always_inline)) S9xUseHdmaPaletteVariantPath(int paletteShift, int startPalette, uint8 pal)
{
	if (paletteShift == 2)
	{
		const int paletteBank = (startPalette >> 5) & 0x3;
		return (IPPU.HDMAPalette4BGMask[paletteBank] & (1 << (pal & 0xF))) != 0;
	}

	if (paletteShift == 4)
	{
		const int palette16Index = ((startPalette >> 4) + (pal & 0xF)) & 0xF;
		return (IPPU.HDMAPalette16Mask & (1 << palette16Index)) != 0;
	}

	return true;
}

inline uint8 __attribute__((always_inline)) S9xGetHdmaPaletteVariantKey(int paletteShift, int startPalette, uint8 pal)
{
	if (paletteShift == 2)
		return (((startPalette >> 5) & 0x3) << 4) | (pal & 0xF);
	if (paletteShift == 4)
		return 0x40 | (pal & 0xF);
	return 0x50;
}

inline int __attribute__((always_inline)) S9xGetHdmaPaletteVariantTexturePos(
	uint32 tileAddrDiv8,
	uint8 tilePalVariantKey,
	int paletteShift,
	uint32 paletteFrameValue,
	uint8 *pCache,
	uint16 *screenColors)
{
	S9xResetHdmaPaletteVariantCache();

	// tile + palette -> palette state -> bucket number
	//
	// tile's address into the upper bits (13 bits), palette-variant key into the low 7 bits;
	// XOR id with palette content stamp;
	// shift-XOR, multiply by an odd constant, shift-XOR again
	const uint32 tilePalKey = ((tileAddrDiv8 & 0x1FFF) << 7) | (tilePalVariantKey & 0x7F);
	uint32 hash = tilePalKey ^ paletteFrameValue;
	hash ^= hash >> 16;
	hash *= 0x7feb352d;
	hash ^= hash >> 15;

	// Linear probing: start at the hashed bucket and walk forward,
	// looking for our entry or the first free slot. 
	// The 16-probe cap is a heuristic tuned against HDMA-heavy test games, where most exit in ~1 probe
	int insertIndex = -1;
	for (int probe = 0; probe < HDMA_PALETTE_VARIANT_CACHE_PROBES; probe++)
	{
		const int idx = (hash + probe) & (HDMA_PALETTE_VARIANT_CACHE_SIZE - 1);
		SHDMAPaletteVariantCacheEntry *entry = &hdmaPaletteVariantCache[idx];

		// slot is empty -> decode
		if (entry->generation != hdmaPaletteVariantCacheGeneration)
		{
			insertIndex = idx;
			break;
		}

		// cache hit
		if (entry->tilePalKey == tilePalKey && entry->paletteFrame == paletteFrameValue)
			return entry->texturePos;
	}

	uint16 texturePos = S9xGetNextHdmaPaletteVariantTexturePos();
	cache3dsCacheSnesTileToTexturePosition(pCache, screenColors, texturePos);

	if (insertIndex >= 0)
	{
		SHDMAPaletteVariantCacheEntry *entry = &hdmaPaletteVariantCache[insertIndex];
		entry->tilePalKey = tilePalKey;
		entry->paletteFrame = paletteFrameValue;
		entry->texturePos = texturePos;
		entry->generation = hdmaPaletteVariantCacheGeneration;
	}

	return texturePos;
}

inline void __attribute__((always_inline)) S9xAddVerticalSection(VERTICAL_SECTION_ID id, u16 idx, u16 y0, u16 y1, DrawableSectionValue value, DrawableSectionRenderState state) {
	DrawableVerticalSection *section = &drawableVerticalSections[id][idx];

	section->startY = y0;
	section->endY = y1;
	section->value = value;
	section->state = state;
}

//-----------------------------------------------------------
// Update and commit the sub/main backdrop
// minor performance improvement by merging sections with same color to reduce draw calls
//-----------------------------------------------------------

inline void S9xUpdateBackdropSections(bool fixedColor, bool onSub, int depth) {
	VerticalSections *verticalSections = fixedColor ? &IPPU.FixedColorSections : &IPPU.BackdropColorSections;

	if (!verticalSections->Count)
		return;

	VERTICAL_SECTION_ID id = onSub ? VS_BACKDROP_SUB : VS_BACKDROP_MAIN;

	u16 count = drawableSectionCount[id];

	DrawableVerticalSection *prevSection = count > 0
		? &drawableVerticalSections[id][count - 1]
		: NULL;

	bool skipBackdropValue = !fixedColor && (GFX.r2130 & 0xc0) == 0xc0;

	DrawableSectionValue value;
	DrawableSectionRenderState state;

	value.v2 = (u32)depth;
	state.alphaBlending = ALPHA_BLENDING_DISABLED;
	state.textureEnv = TEX_ENV_REPLACE_COLOR;

	for (int i = 0; i < verticalSections->Count; i++)
	{
		VerticalSection *section = &verticalSections->Section[i];

		if (!fixedColor)
		{
			// BackdropColorSections: RGB5551 -> RGBA8
			u32 raw = !skipBackdropValue ? section->Value : 0;
			value.color = raw ?
				((raw & (0x1F << 11)) << 16) |
				((raw & (0x1F << 6)) << 13) |
				((raw & (0x1F << 1)) << 10) | 0xFF : 0xFF;
		}
		else
		{
			// FixedColorSections: already RGBA8
			// Transparent fix: clear subscreen backdrop when fixed color is default black.
			// Prevents ugly dark tint with div/2 blending.
			// (Chrono Trigger Leene Square, Secret of Mana grass)
			if (section->Value == 0xff)
			{
				value.color = 0;
				value.v2 = depth & 0xfff;
			}
			else
			{
				value.color = section->Value;
				value.v2 = (u32)depth;
			}
		}

		if (prevSection && value.packed == prevSection->value.packed) {
			prevSection->endY = section->EndY;
		} else
		{
			S9xAddVerticalSection(id, drawableSectionCount[id]++,  section->StartY, section->EndY, value, state);
			prevSection = &drawableVerticalSections[id][drawableSectionCount[id] - 1];
		}
	}
}

void S9xCommitBackdropSections() {
	// when the backdrop layer is toggled off, repaint the whole target black.
	// A full-screen fill guarantees no stale pixels remain.
	if (!settings3DS.LayerEnabled[LAYER_BACKDROP]) {
		for (int i = VS_BACKDROP_SUB; i <= VS_BACKDROP_MAIN; i++) {
			bool sub = i == VS_BACKDROP_SUB;
			gpu3dsAddRectangleVertexes(0, 0, GPU3DSExt.renderWidth, PPU.ScreenHeight, 0xFF);
			gpu3dsCommitLayerSection(VBO_SCENE_RECT, LAYER_BACKDROP, &renderState, sub);
			drawableSectionCount[i] = 0;
		}
		return;
	}

	for (int i = VS_BACKDROP_SUB; i <= VS_BACKDROP_MAIN; i++) {
		if (!drawableSectionCount[i])
			continue;

		bool sub = i == VS_BACKDROP_SUB;

		for (int j = 0; j < drawableSectionCount[i]; j++)
		{
			DrawableVerticalSection *section = &drawableVerticalSections[i][j];

			gpu3dsAddRectangleVertexes(0, section->startY + (int)section->value.v2, GPU3DSExt.renderWidth, section->endY + 1 + (int)section->value.v2, section->value.color);
		}

		gpu3dsCommitLayerSection(VBO_SCENE_RECT, LAYER_BACKDROP, &renderState, sub);

		drawableSectionCount[i] = 0;
	}
}


//-------------------------------------------------------------------
// Convert tile to 8-bit.
//-------------------------------------------------------------------
uint8 S9xConvertTileTo8Bit (uint8 *pCache, uint32 TileAddr)
{
    // Issue #79 item 6: the bitplane tables (gfx.cpp S9xInitTileRenderer)
    // map nibble 0 to 0, so the "if (pix)" guard before every lookup only
    // saved a table read at the cost of a data-dependent branch per byte -
    // 16 of them per line at 8 bpp. Straight-line lookups produce the same
    // pixels (Azahar byte-exact against the pre-change golden).
    uint8 *tp = &Memory.VRAM[TileAddr];
    uint32 *p = (uint32 *) pCache;
    uint32 non_zero = 0;
    uint32 any_zero = 0;   // a zero byte in a word: (w - 0x01010101) & ~w & 0x80808080
    uint8 line;

#define TILE_PLANE_PAIR(plane, off) \
    pix = tp[(off)];      p1 |= odd_high[plane][pix >> 4];  p2 |= odd_low[plane][pix & 0xf]; \
    pix = tp[(off) + 1];  p1 |= even_high[plane][pix >> 4]; p2 |= even_low[plane][pix & 0xf];

    switch (BG.BitShift)
    {
    case 8:
		for (line = 8; line != 0; line--, tp += 2)
		{
			uint32 p1 = 0, p2 = 0;
			uint8 pix;
			TILE_PLANE_PAIR(0, 0)
			TILE_PLANE_PAIR(1, 16)
			TILE_PLANE_PAIR(2, 32)
			TILE_PLANE_PAIR(3, 48)
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
			any_zero |= ((p1 - 0x01010101u) & ~p1) | ((p2 - 0x01010101u) & ~p2);
		}
		break;

    case 4:
		for (line = 8; line != 0; line--, tp += 2)
		{
			uint32 p1 = 0, p2 = 0;
			uint8 pix;
			TILE_PLANE_PAIR(0, 0)
			TILE_PLANE_PAIR(1, 16)
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
			any_zero |= ((p1 - 0x01010101u) & ~p1) | ((p2 - 0x01010101u) & ~p2);
		}
		break;

    case 2:
		for (line = 8; line != 0; line--, tp += 2)
		{
			uint32 p1 = 0, p2 = 0;
			uint8 pix;
			TILE_PLANE_PAIR(0, 0)
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
			any_zero |= ((p1 - 0x01010101u) & ~p1) | ((p2 - 0x01010101u) & ~p2);
		}
		break;
    }
#undef TILE_PLANE_PAIR
    if (!non_zero) return BLANK_TILE;
    return (any_zero & 0x80808080u) ? TRUE : OPAQUE_TILE;
}



uint8 stencilFunc[128][4]
{
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:0 | Logic = OR   (idx: 0)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:0 | Logic = AND  (idx: 1)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:0 | Logic = XOR  (idx: 2)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:0 | Logic = XNOR (idx: 3)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:0 | Logic = OR   (idx: 4)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:0 | Logic = AND  (idx: 5)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:0 | Logic = XOR  (idx: 6)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:0 | Logic = XNOR (idx: 7)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:0 | Logic = OR   (idx: 8)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:0 | Logic = AND  (idx: 9)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:0 | Logic = XOR  (idx: 10)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:0 | Logic = XNOR (idx: 11)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:0 | Logic = OR   (idx: 12)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:0 | Logic = AND  (idx: 13)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:0 | Logic = XOR  (idx: 14)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:0 | Logic = XNOR (idx: 15)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:0 | Logic = OR   (idx: 16)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:0 | Logic = AND  (idx: 17)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:0 | Logic = XOR  (idx: 18)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:0 | Logic = XNOR (idx: 19)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:0 | Logic = OR   (idx: 20)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:0 | Logic = AND  (idx: 21)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:0 | Logic = XOR  (idx: 22)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:0 | Logic = XNOR (idx: 23)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:0 | Logic = OR   (idx: 24)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:0 | Logic = AND  (idx: 25)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:0 | Logic = XOR  (idx: 26)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:0 | Logic = XNOR (idx: 27)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:0 | Logic = OR   (idx: 28)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:0 | Logic = AND  (idx: 29)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:0 | Logic = XOR  (idx: 30)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:0 | Logic = XNOR (idx: 31)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:1 | Logic = OR   (idx: 32)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:1 | Logic = AND  (idx: 33)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:1 | Logic = XOR  (idx: 34)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:1 | Logic = XNOR (idx: 35)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:1 | Logic = OR   (idx: 36)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:1 | Logic = AND  (idx: 37)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:1 | Logic = XOR  (idx: 38)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:1 | Logic = XNOR (idx: 39)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:1 | Logic = OR   (idx: 40)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:1 | Logic = AND  (idx: 41)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:1 | Logic = XOR  (idx: 42)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:1 | Logic = XNOR (idx: 43)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:1 | Logic = OR   (idx: 44)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:1 | Logic = AND  (idx: 45)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:1 | Logic = XOR  (idx: 46)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:1 | Logic = XNOR (idx: 47)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:1 | Logic = OR   (idx: 48)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:1 | Logic = AND  (idx: 49)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:1 | Logic = XOR  (idx: 50)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:1 | Logic = XNOR (idx: 51)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:1 | Logic = OR   (idx: 52)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:1 | Logic = AND  (idx: 53)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:1 | Logic = XOR  (idx: 54)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:1 | Logic = XNOR (idx: 55)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:1 | Logic = OR   (idx: 56)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:1 | Logic = AND  (idx: 57)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:1 | Logic = XOR  (idx: 58)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:1 | Logic = XNOR (idx: 59)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:1 | Logic = OR   (idx: 60)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:1 | Logic = AND  (idx: 61)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:1 | Logic = XOR  (idx: 62)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:0 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:1 | Logic = XNOR (idx: 63)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:0 | Logic = OR   (idx: 64)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:0 | Logic = AND  (idx: 65)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:0 | Logic = XOR  (idx: 66)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:0 | Logic = XNOR (idx: 67)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:0 | Logic = OR   (idx: 68)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:0 | Logic = AND  (idx: 69)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:0 | Logic = XOR  (idx: 70)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:0 | Logic = XNOR (idx: 71)
    { GPU_EQUAL,    0x00, 0x01 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:0 | Logic = OR   (idx: 72)
    { GPU_EQUAL,    0x00, 0x01 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:0 | Logic = AND  (idx: 73)
    { GPU_EQUAL,    0x00, 0x01 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:0 | Logic = XOR  (idx: 74)
    { GPU_EQUAL,    0x00, 0x01 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:0 | Logic = XNOR (idx: 75)
    { GPU_EQUAL,    0x01, 0x01 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:0 | Logic = OR   (idx: 76)
    { GPU_EQUAL,    0x01, 0x01 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:0 | Logic = AND  (idx: 77)
    { GPU_EQUAL,    0x01, 0x01 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:0 | Logic = XOR  (idx: 78)
    { GPU_EQUAL,    0x01, 0x01 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:0 | Logic = XNOR (idx: 79)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:0 | Logic = OR   (idx: 80)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:0 | Logic = AND  (idx: 81)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:0 | Logic = XOR  (idx: 82)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:0 | Logic = XNOR (idx: 83)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:0 | Logic = OR   (idx: 84)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:0 | Logic = AND  (idx: 85)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:0 | Logic = XOR  (idx: 86)
    { GPU_ALWAYS,   0x00, 0x00 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:0 | Logic = XNOR (idx: 87)
    { GPU_EQUAL,    0x00, 0x01 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:0 | Logic = OR   (idx: 88)
    { GPU_EQUAL,    0x00, 0x01 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:0 | Logic = AND  (idx: 89)
    { GPU_EQUAL,    0x00, 0x01 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:0 | Logic = XOR  (idx: 90)
    { GPU_EQUAL,    0x00, 0x01 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:0 | Logic = XNOR (idx: 91)
    { GPU_EQUAL,    0x01, 0x01 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:0 | Logic = OR   (idx: 92)
    { GPU_EQUAL,    0x01, 0x01 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:0 | Logic = AND  (idx: 93)
    { GPU_EQUAL,    0x01, 0x01 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:0 | Logic = XOR  (idx: 94)
    { GPU_EQUAL,    0x01, 0x01 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:0 | Logic = XNOR (idx: 95)
    { GPU_EQUAL,    0x00, 0x02 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:1 | Logic = OR   (idx: 96)
    { GPU_EQUAL,    0x00, 0x02 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:1 | Logic = AND  (idx: 97)
    { GPU_EQUAL,    0x00, 0x02 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:1 | Logic = XOR  (idx: 98)
    { GPU_EQUAL,    0x00, 0x02 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:0 Ena:1 | Logic = XNOR (idx: 99)
    { GPU_EQUAL,    0x00, 0x02 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:1 | Logic = OR   (idx: 100)
    { GPU_EQUAL,    0x00, 0x02 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:1 | Logic = AND  (idx: 101)
    { GPU_EQUAL,    0x00, 0x02 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:1 | Logic = XOR  (idx: 102)
    { GPU_EQUAL,    0x00, 0x02 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:0 Ena:1 | Logic = XNOR (idx: 103)
    { GPU_EQUAL,    0x00, 0x03 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:1 | Logic = OR   (idx: 104)
    { GPU_NOTEQUAL, 0x03, 0x03 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:1 | Logic = AND  (idx: 105)
    { GPU_NOTEQUAL, 0x04, 0x04 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:1 | Logic = XOR  (idx: 106)
    { GPU_NOTEQUAL, 0x00, 0x04 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:0 Ena:1 | Logic = XNOR (idx: 107)
    { GPU_EQUAL,    0x01, 0x03 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:1 | Logic = OR   (idx: 108)
    { GPU_NOTEQUAL, 0x02, 0x03 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:1 | Logic = AND  (idx: 109)
    { GPU_NOTEQUAL, 0x00, 0x04 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:1 | Logic = XOR  (idx: 110)
    { GPU_NOTEQUAL, 0x04, 0x04 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:0 Ena:1 | Logic = XNOR (idx: 111)
    { GPU_EQUAL,    0x02, 0x02 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:1 | Logic = OR   (idx: 112)
    { GPU_EQUAL,    0x02, 0x02 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:1 | Logic = AND  (idx: 113)
    { GPU_EQUAL,    0x02, 0x02 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:1 | Logic = XOR  (idx: 114)
    { GPU_EQUAL,    0x02, 0x02 },    // 212e/f:1 | W1 Inv:0 Ena:0 | W2 Inv:1 Ena:1 | Logic = XNOR (idx: 115)
    { GPU_EQUAL,    0x02, 0x02 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:1 | Logic = OR   (idx: 116)
    { GPU_EQUAL,    0x02, 0x02 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:1 | Logic = AND  (idx: 117)
    { GPU_EQUAL,    0x02, 0x02 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:1 | Logic = XOR  (idx: 118)
    { GPU_EQUAL,    0x02, 0x02 },    // 212e/f:1 | W1 Inv:1 Ena:0 | W2 Inv:1 Ena:1 | Logic = XNOR (idx: 119)
    { GPU_EQUAL,    0x02, 0x03 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:1 | Logic = OR   (idx: 120)
    { GPU_NOTEQUAL, 0x01, 0x03 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:1 | Logic = AND  (idx: 121)
    { GPU_NOTEQUAL, 0x00, 0x04 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:1 | Logic = XOR  (idx: 122)
    { GPU_NOTEQUAL, 0x04, 0x04 },    // 212e/f:1 | W1 Inv:0 Ena:1 | W2 Inv:1 Ena:1 | Logic = XNOR (idx: 123)
    { GPU_EQUAL,    0x03, 0x03 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:1 | Logic = OR   (idx: 124)
    { GPU_NOTEQUAL, 0x00, 0x03 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:1 | Logic = AND  (idx: 125)
    { GPU_NOTEQUAL, 0x04, 0x04 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:1 | Logic = XOR  (idx: 126)
    { GPU_NOTEQUAL, 0x00, 0x04 },    // 212e/f:1 | W1 Inv:1 Ena:1 | W2 Inv:1 Ena:1 | Logic = XNOR (idx: 127)

};


// Based on the original enumeration:
//    GPU_NEVER    - 0
//    GPU_ALWAYS   - 1
//    GPU_EQUAL    - 2
//    GPU_NOTEQUAL - 3
//
GPU_TESTFUNC inverseFunction[] = { GPU_ALWAYS, GPU_NEVER, GPU_NOTEQUAL, GPU_EQUAL };
const char *funcName[] = { "NVR", "ALW", "EQ ", "NEQ" };

inline u32 S9xComputeAndEnableStencilFunction(int layer, int subscreen)
{
	if (!IPPU.WindowingEnabled)
	{
		if (layer != LAYER_BACKDROP || PPU.BGMode == 5 || PPU.BGMode == 6)
			return (u32)STENCIL_TEST_DISABLED;
		
		if (subscreen == 0 && ((GFX.r2130 & 0xc0) == 0x80 || (GFX.r2130 & 0xc0) == 00))
			return (u32)STENCIL_TEST_ENABLED_WINDOWING_DISABLED;
		
		if (subscreen == 1 && ((GFX.r2130 & 0x30) == 0x10 || (GFX.r2130 & 0x30) == 0x30))
			return (u32)STENCIL_TEST_ENABLED_WINDOWING_DISABLED;
			
		return (u32)STENCIL_TEST_DISABLED;
	}
	
	uint8 windowMaskEnableFlag = (layer == LAYER_BACKDROP) ? 1 : ((Memory.FillRAM[0x212e + subscreen] >> layer) & 1);
	uint32 windowLogic = (uint32)Memory.FillRAM[0x212a] + ((uint32)Memory.FillRAM[0x212b] << 8); 
	windowLogic = (windowLogic >> (layer * 2)) & 0x3;

	uint32 windowEnableInv = (uint32)Memory.FillRAM[0x2123] + ((uint32)Memory.FillRAM[0x2124] << 8) + ((uint32)Memory.FillRAM[0x2125] << 16);
	windowEnableInv = (windowEnableInv >> (layer * 4)) & 0xF;

	int idx = windowMaskEnableFlag << 6 | windowEnableInv << 2 | windowLogic;
	GPU_TESTFUNC func = (GPU_TESTFUNC)stencilFunc[idx][0];

	if (layer == LAYER_BACKDROP)
	{
		if (subscreen == 1)
		{
			switch (GFX.r2130 & 0x30)
			{
				case 0x00:  // never prevent color math 
					func = GPU_ALWAYS;
					break;
				case 0x10:  // prevent color math outside window
					func = inverseFunction[func];
					break;
				case 0x20:  // prevent color math inside window (no change to the original mask)
					break;
				case 0x30: // always prevent color math
					func = GPU_NEVER;
					break;
			}
		}
		else 
		{
			// clip to black
			//
			switch (GFX.r2130 & 0xc0)
			{
				case 0x00:  // never clear to black
					func = GPU_NEVER;
					break;
				case 0x40:  // clear to black outside window (no change to the original mask)
					break;
				case 0x80:  // clear to black inside window 
					func = inverseFunction[func];
					break;
				case 0xc0: // always clear to black
					func = GPU_ALWAYS;
					break;
			}
		}
	}

	if (func == GPU_ALWAYS)
		return (u32)STENCIL_TEST_DISABLED;
		
	u8 ref = stencilFunc[idx][1] << 5;
	u8 inputMask = stencilFunc[idx][2] << 5;
	u8 writeMask = 0;

	return (true | ((func & 7) << 4) | (writeMask << 8) | (ref << 16) | (inputMask << 24));
}


inline void __attribute__((always_inline)) S9xCommitLayerSection(bool reuseVertices, int layer, bool sub) {
	renderState.textureBind = SNES_TILE_CACHE;
	renderState.stencilTest = S9xComputeAndEnableStencilFunction(layer, sub);
	renderState.alphaTest = ALPHA_TEST_NE_ZERO;

	// the section's occlusion attributes (occlusion_cull.h) from this walk:
	// full-screen opaque only in the plain tile modes (0, 1, 3: no
	// offset-per-tile, no hires; mosaic and Mode 7 walk elsewhere and count 0)
	bool s_secFullOpaque = false; int s_secPlane0 = 0, s_secPlane1 = 0; u16 s_secSegY0 = 0, s_secSegY1 = 0;
	if (!reuseVertices) {
		const bool plainMode = PPU.BGMode == 0 || PPU.BGMode == 1 || PPU.BGMode == 3;
		// what the occlusion cull sees of this walk: the probe's dump frame,
		// and every 300 frames in the Azahar fbdump build (no probe there)
		const bool walkLog = GPU3DSExt.probeDumpDraws;
		if (walkLog)
			log3dsWrite("[probe][walk] bg=%d sub=%d mode=%d bg3prio=%d tiles=%u opaque=%u blank=%u sliced=%u planes=%d/%d seg=%d-%d stencil=%u w1=%d..%d w2=%d..%d tm=%02x ts=%02x",
				layer, sub ? 1 : 0, (int)PPU.BGMode, PPU.BG3Priority ? 1 : 0, GPU3DSExt.bgWalkTiles, GPU3DSExt.bgWalkOpaque, GPU3DSExt.bgWalkBlank, GPU3DSExt.bgWalkSliced,
				(int)GPU3DS.stereoBgPlane[layer * 2], (int)GPU3DS.stereoBgPlane[layer * 2 + 1], (int)GFX.StartY, (int)GFX.EndY, (unsigned)renderState.stencilTest,
				(int)PPU.Window1Left, (int)PPU.Window1Right, (int)PPU.Window2Left, (int)PPU.Window2Right, (unsigned)Memory.FillRAM[0x212c], (unsigned)Memory.FillRAM[0x212d]);
		s_secFullOpaque = plainMode && GPU3DSExt.bgWalkTiles > 0 && GPU3DSExt.bgWalkBlank == 0 &&
			GPU3DSExt.bgWalkSliced == 0 && GPU3DSExt.bgWalkOpaque == GPU3DSExt.bgWalkTiles;
		s_secPlane0 = (int)GPU3DS.stereoBgPlane[layer * 2]; s_secPlane1 = (int)GPU3DS.stereoBgPlane[layer * 2 + 1];
		s_secSegY0 = (u16)GFX.StartY; s_secSegY1 = (u16)GFX.EndY;
		GPU3DSExt.bgTiles[layer & 3] += GPU3DSExt.bgWalkTiles;
		GPU3DSExt.bgOpaque[layer & 3] += GPU3DSExt.bgWalkOpaque;
#ifdef PROBE_PPU_WALK
		{
			extern uint32 g_probeWalkHash, g_probeWalkSliced;
			const uint32 pc[4] = { GPU3DSExt.bgWalkTiles, GPU3DSExt.bgWalkOpaque, GPU3DSExt.bgWalkBlank, GPU3DSExt.bgWalkSliced };
			for (int i = 0; i < 4; i++) g_probeWalkHash = (g_probeWalkHash ^ pc[i]) * 16777619u;
			g_probeWalkSliced += GPU3DSExt.bgWalkSliced;
		}
#endif
		GPU3DSExt.walkSlices += GPU3DSExt.bgWalkSliced;
		GPU3DSExt.bgWalkTiles = GPU3DSExt.bgWalkOpaque = GPU3DSExt.bgWalkBlank = GPU3DSExt.bgWalkSliced = 0;
	}
#ifdef PROBE_PPU_WALK
	if (!reuseVertices) {
		// what this walk left: its vertices, into the running hash
		extern uint32 g_probeWalkHash;
		const SVertexList *pl = &GPU3DS.vertices[VBO_SCENE_TILE];
		const uint8 *pb = (const uint8 *) pl->data + pl->from * pl->vertexSize;
		uint32 h = g_probeWalkHash;
		for (int i = 0, n = pl->count * (int) pl->vertexSize; i < n; i++) h = (h ^ pb[i]) * 16777619u;
		const uint32 pc[6] = { (uint32) layer, (uint32) pl->count, s_secFullOpaque ? 1u : 0u, (uint32) s_secPlane0, (uint32) s_secPlane1, (uint32) sub };
		for (int i = 0; i < 6; i++) h = (h ^ pc[i]) * 16777619u;
		g_probeWalkHash = h;
	}
#endif
	gpu3dsCommitLayerSection(VBO_SCENE_TILE, (LAYER_ID)layer, &renderState, sub, reuseVertices);
	if (!reuseVertices) {
		SLayer *ly = &GPU3DSExt.layerList.layers[layer];
		if (ly->sectionsTotal > 0 && !GPU3DSExt.layerList.hasSkippedSections) {
			SLayerSection *sec = &GPU3DSExt.layerList.sections[ly->sectionsOffset + ly->sectionsTotal - 1];
			sec->fullOpaque = s_secFullOpaque;
			sec->planeMin = (s8)(s_secPlane0 < s_secPlane1 ? s_secPlane0 : s_secPlane1);
			sec->planeMax = (s8)(s_secPlane0 > s_secPlane1 ? s_secPlane0 : s_secPlane1);
			sec->segY0 = s_secSegY0; sec->segY1 = s_secSegY1;
		}
	}
}

inline void __attribute__((always_inline)) S9xCommitObjLayerSection(bool reuseVertices, bool sub) {
	renderState.textureBind = SNES_TILE_CACHE;
	renderState.stencilTest = S9xComputeAndEnableStencilFunction(LAYER_OBJ, sub);
	renderState.alphaTest = ALPHA_TEST_NE_ZERO;

	gpu3dsCommitLayerSection(VBO_SCENE_OBJ, LAYER_OBJ, &renderState, sub, reuseVertices);
}

inline void __attribute__((always_inline)) S9xCommitMode7LayerSection(bool reuseVertices, int layer, bool sub, SGPU_TEXTURE_ID texture, SGPU_ALPHA_TEST alphaTest) {
	renderState.textureBind = texture;
	renderState.stencilTest = S9xComputeAndEnableStencilFunction(layer, sub);
	renderState.alphaTest = alphaTest;

	gpu3dsCommitLayerSection(VBO_SCENE_MODE7_LINE, (LAYER_ID)layer, &renderState, sub, reuseVertices);
}

// layer/priority usage of the frame being drawn (3dslayeruse.h). The BG
// dispatch macros name the BG before walking it; the tile inlines mark
// its priority; sprites and Mode 7 mark themselves.
#include "3dslayeruse.h"
#include "3dsbgfill.h"
static LayerUse s_layerUse;
static int s_layerUseBg = 0;

// ---- Mode 7 perspective (issue #62, 3dsmode7persp.h) -----------------
// Scanlines are queued instead of emitted so the frame's nearest span is
// known before any w is encoded; the flush emits them in order. Two
// callers (the plain plane and the repeat-tile0 pass) each flush their own
// run. s_m7Drawn* latch "a Mode 7 plane drew this frame" for the editor.
#include "3dsmode7persp.h"
struct M7QueuedLine { s16 x0, y, x1; float tx0, ty0, tx1, ty1; };
static M7QueuedLine s_m7Queue[512];
static int  s_m7QueueCount = 0;
static bool s_m7DrawnAcc = false, s_m7DrawnLast = false;

static inline void m7QueueLine(s16 x0, s16 y, s16 x1, float tx0, float ty0, float tx1, float ty1)
{
    if (s_m7QueueCount >= (int)(sizeof(s_m7Queue) / sizeof(s_m7Queue[0]))) return;
    M7QueuedLine &q = s_m7Queue[s_m7QueueCount++];
    q.x0 = x0; q.y = y; q.x1 = x1; q.tx0 = tx0; q.ty0 = ty0; q.tx1 = tx1; q.ty1 = ty1;
}

static void m7FlushLines(void)
{
    if (s_m7QueueCount == 0) return;
    float spanRefSquared = 0.0f;
    for (int i = 0; i < s_m7QueueCount; i++) {
        const M7QueuedLine &q = s_m7Queue[i];
        float dx = q.tx1 - q.tx0, dy = q.ty1 - q.ty0;
        spanRefSquared = mode7MinPositiveSquared(spanRefSquared, dx * dx + dy * dy);
    }
    const float spanRef = spanRefSquared > 0.0f ? sqrtf(spanRefSquared) : 0.0f;
    for (int i = 0; i < s_m7QueueCount; i++) {
        const M7QueuedLine &q = s_m7Queue[i];
        float dx = q.tx1 - q.tx0, dy = q.ty1 - q.ty0;
        s16 w = mode7PerspEncode(sqrtf(dx * dx + dy * dy), spanRef);
        // the right vertex: the geometry shader's Mode 7 marker + the row's depth
        gpu3dsAddMode7LineVertexes(q.x0, q.y, q.x1, mode7RightVertexY(q.y), w, q.tx0, q.ty0, q.tx1, q.ty1);
    }
#ifdef PROBE_DRAW_STATS
    // probe: the encoder's ramp for this run of rows (a race: 256 at the
    // bottom row falling towards the horizon; a top-down map: flat 256)
    static u32 s_m7ProbeFrames = 0;
    if ((++s_m7ProbeFrames % 120) == 0) {
        int wmin = 1000, wmax = -1, wfirst = -1, wlast = -1;
        for (int i = 0; i < s_m7QueueCount; i++) {
            const M7QueuedLine &q = s_m7Queue[i];
            float dx = q.tx1 - q.tx0, dy = q.ty1 - q.ty0;
            int w = mode7PerspEncode(sqrtf(dx * dx + dy * dy), spanRef);
            if (i == 0) wfirst = w;
            wlast = w;
            if (w < wmin) wmin = w;
            if (w > wmax) wmax = w;
        }
        log3dsWrite("[m7persp] rows=%d spanRef=%.3f w top=%d bottom=%d min=%d max=%d",
                    s_m7QueueCount, spanRef, wfirst, wlast, wmin, wmax);
    }
#endif
    s_m7DrawnAcc = true;
    s_m7QueueCount = 0;
}

// -DPROBE_PPU_WALK: where the tile walks spend their time, by layer, and a
// running hash of what they leave (vertices, counts, layer-use rows). Two
// builds that walk the same frames log the same hash.
#ifdef PROBE_PPU_WALK
uint32 g_probeWalkHash = 2166136261u, g_probeWalkSliced = 0;
struct ProbeWalk { u64 tkWalk[5], tkCommit[5], tkReuse[5]; uint32 nWalk[5], nReuse[5], strips[5], calls[5], blank[5], conv, recache, variant, verts[5], frames, subWalk[5], lean[5], kind[5]; };
static ProbeWalk s_pw;
#define PW(x) x
#else
#define PW(x)
#endif
void S9xLayerUseFrameStart()
{
    layerUseFrameStart(&s_layerUse); s_m7DrawnAcc = false;
}
static unsigned s_objPalAcc = 0, s_objPalLast = 0;   // sprite palettes drawn this / last frame (glow by palette)
static unsigned short s_objPalCountAcc[8], s_objPalCountLast[8];   // sprites per palette
void S9xLayerUseFrameEnd()
{
    layerUseFrameEnd(&s_layerUse); s_m7DrawnLast = s_m7DrawnAcc;
    s_objPalLast = s_objPalAcc; s_objPalAcc = 0;
    for (int p = 0; p < 8; p++) { s_objPalCountLast[p] = s_objPalCountAcc[p]; s_objPalCountAcc[p] = 0; }
#ifdef PROBE_PPU_WALK
    if (++s_pw.frames >= 300) {
        const unsigned f = s_pw.frames;
        for (int i = 0; i < 5; i++)
            log3dsWrite("[probe][ppuwalk] L%d per frame: walk=%u us (n=%u.%u onSub=%u lean=%u) commit=%u us reuse=%u us (n=%u.%u) | strips=%u tiles=%u blank=%u verts=%u | tile=%u bits=%u direct=%u hi=%u variantBg=%u",
                i, (unsigned)(s_pw.tkWalk[i] * 1000000 / SYSCLOCK_ARM11 / f), s_pw.nWalk[i] / f, (s_pw.nWalk[i] * 10 / f) % 10, s_pw.subWalk[i] / f, s_pw.lean[i] / f,
                (unsigned)(s_pw.tkCommit[i] * 1000000 / SYSCLOCK_ARM11 / f), (unsigned)(s_pw.tkReuse[i] * 1000000 / SYSCLOCK_ARM11 / f), s_pw.nReuse[i] / f, (s_pw.nReuse[i] * 10 / f) % 10,
                s_pw.strips[i] / f, s_pw.calls[i] / f, s_pw.blank[i] / f, s_pw.verts[i] / f,
                s_pw.kind[i] & 0xff, (s_pw.kind[i] >> 8) & 0xff, (s_pw.kind[i] >> 16) & 1, (s_pw.kind[i] >> 17) & 1, s_pw.kind[i] >> 18);
        log3dsWrite("[probe][ppuwalk] per frame: converts=%u.%02u recache=%u.%02u variant=%u.%02u", s_pw.conv / f, (s_pw.conv * 100 / f) % 100, s_pw.recache / f, (s_pw.recache * 100 / f) % 100, s_pw.variant / f, (s_pw.variant * 100 / f) % 100);
        // the layer-use rows of this frame go into the hash too
        for (int l = 0; l < LAYER_USE_LAYERS; l++) for (int q = 0; q < LAYER_USE_PRIOS; q++) g_probeWalkHash = (g_probeWalkHash ^ s_layerUse.last[l][q]) * 16777619u;
        log3dsWrite("[probe][ppuwalk] hash=%08x sliced=%u.%02u a frame", (unsigned)g_probeWalkHash, g_probeWalkSliced / f, (g_probeWalkSliced * 100 / f) % 100);
        g_probeWalkSliced = 0;
        memset(&s_pw, 0, sizeof(s_pw));
    }
#endif
}
unsigned S9xObjPalettesUsedLastFrame() { return s_objPalLast; }
int S9xObjPaletteCountLastFrame(int pal) { return s_objPalCountLast[pal & 7]; }
bool S9xMode7DrawnLastFrame() { return s_m7DrawnLast; }
bool S9xLayerUsedLastFrame(int layer, int prio) { return layerUseUsed(&s_layerUse, layer, prio); }
bool S9xLayerUsedLastFrameAny(int layer)        { return layerUseLayerUsed(&s_layerUse, layer); }

//-------------------------------------------------------------------
// The atlas position of a BG tile that is not blank, decoding it first
// when its palette changed since the last decode, or through the HDMA
// palette variants when its palette changes down the frame.
//-------------------------------------------------------------------
inline int __attribute__((always_inline)) S9xResolveBGTileTexture (
	uint32 tileAddrDiv8, int32 snesTile, uint8 *pCache,
	int paletteShift, int paletteMask, int startPalette, bool directColourMode,
	bool variantPossible)
{
	uint8 pal = (snesTile >> 10) & paletteMask;
	int texturePos = cache3dsGetTexturePositionFast(tileAddrDiv8, pal);

    uint32 *paletteFrame;
    uint16 *screenColors;

    if (directColourMode)
    {
        if (IPPU.DirectColourMapsNeedRebuild)
            S9xBuildDirectColourMaps ();
				
		paletteFrame = GFX.PaletteFrame;
		screenColors = DirectColourMaps[pal];	
    }
	else 
	{
		if (paletteShift == 2)
        {
            paletteFrame = GFX.PaletteFrame4BG[startPalette >> 5];
        }
        else if (paletteShift == 0)
        {
            paletteFrame = GFX.PaletteFrame256;
            pal = 0;
        }
        else
        {
            paletteFrame = GFX.PaletteFrame;
        }

		screenColors = &IPPU.ScreenColors[(pal << paletteShift) + startPalette];
	}

	if (variantPossible && S9xUseHdmaPaletteVariantPath(paletteShift, startPalette, pal))
    {
		texturePos = S9xGetHdmaPaletteVariantTexturePos(
			tileAddrDiv8,
			S9xGetHdmaPaletteVariantKey(paletteShift, startPalette, pal),
			paletteShift,
			paletteFrame[pal],
			pCache,
			screenColors);
		PW(s_pw.variant++);
    }
    else if (TILE_STAMP(tileAddrDiv8, pal) != paletteFrame[pal])
    {
        texturePos = cacheGetSwapTexturePositionForAltFrameFast(tileAddrDiv8, pal);
        TILE_STAMP(tileAddrDiv8, pal) = paletteFrame[pal];
        cache3dsCacheSnesTileToTexturePosition(pCache, screenColors, texturePos);
		PW(s_pw.recache++);
    }

	return texturePos;
}


//-------------------------------------------------------------------
// Draw a full tile 8xh tile using 3D hardware
//-------------------------------------------------------------------
inline void __attribute__((always_inline)) S9xDrawBGFullTileHardwareInline (
    int tileSize, int tileShift, int paletteShift, int paletteMask, int startPalette, bool directColourMode,
	bool variantPossible,
	int prio, int depth0, int depth1,
	int32 snesTile, int32 screenX, int32 screenY,
	int32 startLine, int32 height, bool stretchedTy,
	// horizontal slice of the 8px tile (issue #70's priority-gap fill
	// draws partial extensions); the defaults keep every other caller
	// emitting the full tile exactly as before
	int32 sliceX0 = 0, int32 sliceX1 = 8)
{
	layerUseMark(&s_layerUse, s_layerUseBg, prio);
	GPU3DSExt.walkOtherTiles++;
	PW(s_pw.calls[s_layerUseBg & 3]++);
    uint32 TileAddr = BG.TileAddress + ((snesTile & 0x3ff) << tileShift);

	// Bug fix: overflow in Dragon Ball Budoten 3
	// (this was accidentally removed while optimizing for this 3DS port)
	TileAddr &= 0xff00ffff;		// hope the compiler generates a BIC instruction.

    uint32 TileNumber = TileAddr >> tileShift;
	uint32 tileAddrDiv8 = TileAddr >> 3;
    uint8 *pCache = &BG.Buffer[TileNumber << 6];
	
    if (!BG.Buffered [TileNumber])
    {
	    BG.Buffered[TileNumber] = S9xConvertTileTo8Bit (pCache, TileAddr);
		PW(s_pw.conv++);
        if (BG.Buffered [TileNumber] == BLANK_TILE)
        {
            GPU3DSExt.bgWalkBlank++;
            return;
        }

		TILE_STAMP(tileAddrDiv8, 0) = 0;
		TILE_STAMP(tileAddrDiv8, 1) = 0;
		TILE_STAMP(tileAddrDiv8, 2) = 0;
		TILE_STAMP(tileAddrDiv8, 3) = 0;
		TILE_STAMP(tileAddrDiv8, 4) = 0;
		TILE_STAMP(tileAddrDiv8, 5) = 0;
		TILE_STAMP(tileAddrDiv8, 6) = 0;
		TILE_STAMP(tileAddrDiv8, 7) = 0;
    }

    if (BG.Buffered [TileNumber] == BLANK_TILE)
    {
        GPU3DSExt.bgWalkBlank++;
		PW(s_pw.blank[s_layerUseBg & 3]++);
	    return;
    }

	// this BG walk's tiles: how many are fully opaque, blank, or a slice
	// (the occlusion cull needs the walk to have covered its segment with
	// opaque tiles only; the probe logs the per-frame totals)
	GPU3DSExt.bgWalkTiles++;
	if (BG.Buffered [TileNumber] == OPAQUE_TILE)
		GPU3DSExt.bgWalkOpaque++;
	if (sliceX0 != 0 || sliceX1 != 8)
		GPU3DSExt.bgWalkSliced++;

	const int texturePos = S9xResolveBGTileTexture(
		tileAddrDiv8, snesTile, pCache,
		paletteShift, paletteMask, startPalette, directColourMode, variantPossible);


	// Render tile
	//
	int hiShift = GPU3DSExt.render2x.enabled ? 1 : 0;
	int x0 = (screenX + sliceX0) << hiShift;
	int y0 = screenY + (prio == 0 ? depth0 : depth1);
	int x1 = (screenX + sliceX1) << hiShift;
	int y1 = y0 + height;

	int tx0 = sliceX0;
	int ty0 = startLine >> 3;
	int tx1 = sliceX1;
	int ty1 = stretchedTy ? (ty0 + 1) : (ty0 + height); // // +1: nearest-neighbour floors all rows to ty0

	gpu3dsAddTileVertexes(
		x0, y0, x1, y1,
		tx0, ty0,
		tx1, ty1, (snesTile & (H_FLIP | V_FLIP)) + texturePos);
}


//-------------------------------------------------------------------
// A BG walk, one row of tiles at a time, in a function of its own.
//
// S9xDrawBGFullTileHardwareInline above is expanded inside the walk of
// the whole layer, where the tile competes for registers with the walk's
// own state and with paths a frame almost never takes (the first decode
// of a tile, the atlas position of a new tile, a palette change, the
// HDMA palette variants, the priority-gap slices). It came to about 140
// instructions a tile, most of them loads and stores of the vertex
// cursor, the walk counters and the layer-use row, and a frame walks
// some 2,800 tiles.
//
// S9xBgWalkRow does a row with everything it needs in registers: the
// tile that is already decoded with its current palette goes straight to
// its two vertices, anything else leaves through S9xBgWalkConvert or
// S9xBgWalkTexture, which run the generic code. The vertices, the cache
// calls and their order, and the totals the walk leaves are the generic
// path's: -DBG_WALK_GENERIC compiles the walk the old way and
// -DPROBE_PPU_WALK logs a hash of what a walk leaves, to compare the two.
//
// A walk with priority-gap slices (fillWidth: the BG's two priorities at
// different depths) takes a third copy of the row, which also keeps the
// run of tiles the slices depend on; a slice itself is rare and leaves
// through S9xBgWalkSlice.
//-------------------------------------------------------------------
struct SBgRow
{
	// the walk: the same for every row
	uint32		tileAddress;
	uint8		*buffer;		// decoded tiles, 64 bytes each
	uint8		*buffered;		// their state: 0 not decoded, blank, opaque...
	uint32		*paletteFrame;	// palette stamps the atlas entries are compared with
	uint32		variantPals;	// bit p: tiles of palette p take the HDMA variant path
	int			startPalette;
	int			hiShift;		// 1 when the screen is 512 wide
	int			fillWidth;		// priority-gap fill (issue #70): pixels to close, 0 = none
	int			fillPrio;		// ...and the priority whose tiles are extended
	bool		variantPossible;

	// the row
	uint16		*t;				// the first tile of the row in the tilemap
	uint16		*b1, *b2;		// the two screens the row wraps between
	uint32		quot;			// tilemap column of the first tile
	uint32		t1, t2;			// 16x16: which half of the tile this row is
	int			sX;				// screen x of the first tile
	int			tiles;			// tiles in the row
	int			y0P0, y0P1;		// vertex y of the row by tile priority (carries the depth)
	int			lines;			// lines the row is tall
	int			ty0, ty1;		// texture rows

	// what the walk leaves
	STileVertex	*v;				// next vertex of the tile list
	uint32		walked;			// tiles seen, blank or not
	uint32		walkedP1;		// ...of them, priority 1
	uint32		blank;			// tiles skipped as blank
	uint32		opaque;			// tiles emitted with no transparent pixel
	uint32		sliceCalls;		// gap slices asked for, blank or not (counted in walked too)
	uint32		sliced;			// ...of them, emitted narrower than a tile
};

typedef void (*SBgRowFn)(SBgRow *row);

// S9xBgWalkRowBody stores a tile's two vertices as five words, wherever
// in the list they fall
static_assert(sizeof(STileVertex) == 10, "a tile vertex is five 16-bit values");
typedef uint32 __attribute__((may_alias, aligned(1))) SBgWalkWord;

// first use of a tile: decode it (the generic path's steps)
static __attribute__((noinline)) uint32 S9xBgWalkConvert(uint8 *buffered, uint32 TileNumber, uint8 *pCache, uint32 TileAddr)
{
	const uint32 tileAddrDiv8 = TileAddr >> 3;
	const uint32 state = S9xConvertTileTo8Bit (pCache, TileAddr);
	buffered[TileNumber] = state;
	PW(s_pw.conv++);
	if (state != BLANK_TILE)
	{
		TILE_STAMP(tileAddrDiv8, 0) = 0;
		TILE_STAMP(tileAddrDiv8, 1) = 0;
		TILE_STAMP(tileAddrDiv8, 2) = 0;
		TILE_STAMP(tileAddrDiv8, 3) = 0;
		TILE_STAMP(tileAddrDiv8, 4) = 0;
		TILE_STAMP(tileAddrDiv8, 5) = 0;
		TILE_STAMP(tileAddrDiv8, 6) = 0;
		TILE_STAMP(tileAddrDiv8, 7) = 0;
	}
	return state;
}

// a tile whose atlas entry is not ready to use as it is
static __attribute__((noinline)) int S9xBgWalkTexture(
	uint32 tileAddrDiv8, int32 snesTile, uint8 *pCache,
	int paletteShift, int paletteMask, int startPalette, bool directColourMode,
	bool variantPossible)
{
	return S9xResolveBGTileTexture(
		tileAddrDiv8, snesTile, pCache,
		paletteShift, paletteMask, startPalette, directColourMode, variantPossible);
}

// A priority-gap slice (issue #70): columns sliceX0..sliceX1 of a tile of
// the fill priority, drawn at x (already scaled for a 512-wide screen)
// over a neighbour of the other priority. The generic path's steps for a
// slice, with the row's values; returns the next vertex.
static __attribute__((noinline)) SBgWalkWord *S9xBgWalkSlice(
	SBgRow *row, SBgWalkWord *v, int32 modifiedTile, uint32 x, int32 sliceX0, int32 sliceX1,
	int tileShift, int paletteShift, int paletteMask, bool directColourMode)
{
	row->sliceCalls++;

	uint32 TileAddr = row->tileAddress + ((modifiedTile & 0x3ff) << tileShift);
	TileAddr &= 0xff00ffff;
	const uint32 TileNumber = TileAddr >> tileShift;
	const uint32 tileAddrDiv8 = TileAddr >> 3;
	uint8 *pCache = &row->buffer[TileNumber << 6];

	uint32 state = row->buffered[TileNumber];
	if (state == 0)
		state = S9xBgWalkConvert(row->buffered, TileNumber, pCache, TileAddr);
	if (state == BLANK_TILE)
		return v;

	// a full-width extension is a whole tile to the walk's totals, as in
	// the generic path
	if (sliceX0 != 0 || sliceX1 != 8)
		row->sliced++;
	if (state == OPAQUE_TILE)
		row->opaque++;

	const uint32 texturePos = (uint32)S9xResolveBGTileTexture(
		tileAddrDiv8, modifiedTile, pCache,
		paletteShift, paletteMask, row->startPalette, directColourMode, row->variantPossible);
	const uint32 z = ((modifiedTile & (H_FLIP | V_FLIP)) + texturePos) & 0xffff;

	const uint32 y0 = (uint32)(row->fillPrio == 0 ? row->y0P0 : row->y0P1);
	const uint32 x0 = x + ((uint32)sliceX0 << row->hiShift);
	const uint32 x1 = x + ((uint32)sliceX1 << row->hiShift);

	v[0] = (x0 & 0xffff) | (y0 << 16);								// x0, y0
	v[1] = z | ((uint32)sliceX0 << 16);								// z, tx0
	v[2] = ((uint32)row->ty0 & 0xffff) | (x1 << 16);				// ty0, x1
	v[3] = ((y0 + (uint32)row->lines) & 0xffff) | (z << 16);		// y1, z
	v[4] = (uint32)sliceX1 | ((uint32)row->ty1 << 16);				// tx1, ty1
	return v + 5;
}

// One row. anyVariantPal is whether the walk has a palette that HDMA
// changes down the frame (row->variantPals), fill whether it closes
// priority gaps (row->fillWidth): constants in each of the copies
// S9xBgWalkRow chooses between, so the usual copy tests for neither on
// every tile.
//
// A tile is two 10-byte vertices, (x0, y0, z, 0, ty0) and (x1, y1, z, 8,
// ty1), all 16 bits: stored here as five 32-bit words, of which the parts
// that only depend on the row are made before the loop.
template <int tileSize, int tileShift, int paletteShift, int paletteMask, bool directColourMode>
static inline __attribute__((always_inline)) void S9xBgWalkRowBody(SBgRow *row, const bool anyVariantPal, const bool fill)
{
	const uint32 tileAddress = row->tileAddress;
	uint8 *const buffered = row->buffered;
	const uint32 *const paletteFrame = row->paletteFrame;
	const uint32 variantPals = row->variantPals;
	uint16 *const b1 = row->b1;
	uint16 *const b2 = row->b2;

	// by tile priority: y0 in the high half of the first word, y1 in the
	// low half of the fourth (y carries the depth and is never negative)
	const uint32 y0High[2] = { (uint32)row->y0P0 << 16, (uint32)row->y0P1 << 16 };
	const uint32 y1Low[2] = { (uint32)(row->y0P0 + row->lines) & 0xffff, (uint32)(row->y0P1 + row->lines) & 0xffff };
	const uint32 ty0Low = (uint32)row->ty0 & 0xffff;
	const uint32 lastWord = 8u | ((uint32)row->ty1 << 16);
	const uint32 xStep = 8u << row->hiShift;

	uint16 *t = row->t;
	uint32 Quot = row->quot;
	uint32 x = (uint32)row->sX << row->hiShift;		// screen x of the tile, may be negative
	SBgWalkWord *v = (SBgWalkWord *)row->v;

	// the row's counts in one register (a row is 33 tiles at most):
	// priority-1 tiles in bits 0-7, opaque tiles in bits 8-15. The blank
	// ones are those that left no vertices.
	uint32 counts = 0;

	// priority-gap fill, as the generic path keeps it along a row: the
	// last tile of the fill priority, the cells it may still extend into
	// ahead of it, and the run of other-priority cells since
	const uint32 fillPrio = fill ? (uint32)row->fillPrio : 0;
	const int fillWidth = fill ? row->fillWidth : 0;
	const uint32 sliceCalls0 = fill ? row->sliceCalls : 0;
	int32 fillTile = 0;
	int fillForward = 0;
	int otherRun = 0;

	// the entry is usable as it is when it has a position, its palette is
	// not one HDMA changes down the frame and it was decoded with the
	// palette's current colours. Direct colour always asks the generic
	// path (it may have its colour maps to rebuild), and so would a
	// 256-colour layer with palette bits, which there is none of.
	const bool fastEntries = !directColourMode && (paletteShift != 0 || paletteMask == 0);

	for (int tno = row->tiles; tno > 0; tno--, x += xStep, Quot++)
	{
		const uint32 Tile = READ_2BYTES(t);
		const uint32 tpriority = (Tile & 0x2000) >> 13;
		counts += tpriority;

		int32 modifiedTile;
		if (tileSize == 8) {
			modifiedTile = Tile;
		} else {
			if (Tile & H_FLIP) {
				modifiedTile = (Tile & V_FLIP)
					? Tile + row->t2 + 1 - (Quot & 1)
					: Tile + row->t1 + 1 - (Quot & 1);
			} else {
				modifiedTile = (Tile & V_FLIP)
					? Tile + row->t2 + (Quot & 1)
					: Tile + row->t1 + (Quot & 1);
			}
		}

		uint32 TileAddr = tileAddress + ((modifiedTile & 0x3ff) << tileShift);

		// Bug fix: overflow in Dragon Ball Budoten 3
		TileAddr &= 0xff00ffff;

		const uint32 TileNumber = TileAddr >> tileShift;
		const uint32 tileAddrDiv8 = TileAddr >> 3;

		uint32 state = buffered[TileNumber];
		if (__builtin_expect(state == 0, 0))
			state = S9xBgWalkConvert(buffered, TileNumber, &row->buffer[TileNumber << 6], TileAddr);

		if (state != BLANK_TILE)
		{
			if (state == OPAQUE_TILE)
				counts += 0x100;

			const uint32 pal = (modifiedTile >> 10) & paletteMask;
			const STileCacheEntry *entry = &GPU3DSExt.tileCache[COMPOSE_HASH(tileAddrDiv8, pal)];
			uint32 texturePos = entry->pos;

			if (__builtin_expect(!fastEntries || texturePos == 0 || (anyVariantPal && ((variantPals >> pal) & 1)) || entry->stamp != paletteFrame[pal], 0))
				texturePos = (uint32)S9xBgWalkTexture(
					tileAddrDiv8, modifiedTile, &row->buffer[TileNumber << 6],
					paletteShift, paletteMask, row->startPalette, directColourMode, row->variantPossible);

			// the flips are the two top bits and a position stays under them
			const uint32 z = ((modifiedTile & (H_FLIP | V_FLIP)) + texturePos) & 0xffff;

			v[0] = (x & 0xffff) | y0High[tpriority];		// x0, y0
			v[1] = z;										// z, tx0 = 0
			v[2] = ty0Low | ((x + xStep) << 16);			// ty0, x1
			v[3] = y1Low[tpriority] | (z << 16);			// y1, z
			v[4] = lastWord;								// tx1 = 8, ty1
			v += 5;
		}

		if (fill)
		{
			if (tpriority == fillPrio)
			{
				// extend back over the other-priority cells just passed
				if (__builtin_expect(otherRun != 0, 0))
					for (int back = 1; back <= otherRun; back++)
					{
						const int width = bgFillBackWidth(fillWidth, back);
						if (width == 0)
							break;
						v = S9xBgWalkSlice(row, v, modifiedTile, x - (uint32)back * xStep, 8 - width, 8,
							tileShift, paletteShift, paletteMask, directColourMode);
					}

				fillTile = modifiedTile;
				fillForward = bgFillCells(fillWidth);
				otherRun = 0;
			}
			else
			{
				// extend the last fill-priority tile forward into this run
				// (fillForward is only ever set along with fillTile)
				if (__builtin_expect(fillForward > 0, 0))
				{
					const int width = bgFillForwardWidth(fillWidth, otherRun);
					v = S9xBgWalkSlice(row, v, fillTile, x, 0, width,
						tileShift, paletteShift, paletteMask, directColourMode);
					fillForward--;
				}

				otherRun++;
			}
		}

		if (tileSize == 8)
		{
			t++;
			if (Quot == 31)
				t = b2;
			else
				if (Quot == 63)
					t = b1;
		}
		else
		{
			t += Quot & 1;
			if (Quot == 63)
				t = b2;
			else
				if (Quot == 127)
					t = b1;
		}
	}

	// a slice counts as one more tile walked, of the fill priority
	const uint32 emitted = (uint32)(v - (SBgWalkWord *)row->v) / 5;
	const uint32 walked = (uint32)row->tiles + (fill ? row->sliceCalls - sliceCalls0 : 0);

	row->v = (STileVertex *)v;
	row->walked += walked;
	row->walkedP1 += (counts & 0xff) + (fillPrio ? walked - (uint32)row->tiles : 0);
	row->blank += walked - emitted;
	row->opaque += counts >> 8;
}

template <int tileSize, int tileShift, int paletteShift, int paletteMask, bool directColourMode>
static __attribute__((noinline)) void S9xBgWalkRow(SBgRow *row)
{
	// (the gap-fill copy is one for both kinds of palette: it tests the
	// HDMA variant bit on every tile)
	if (row->fillWidth != 0)
		S9xBgWalkRowBody<tileSize, tileShift, paletteShift, paletteMask, directColourMode>(row, true, true);
	else if (__builtin_expect(row->variantPals != 0, 0))
		S9xBgWalkRowBody<tileSize, tileShift, paletteShift, paletteMask, directColourMode>(row, true, false);
	else
		S9xBgWalkRowBody<tileSize, tileShift, paletteShift, paletteMask, directColourMode>(row, false, false);
}

// the walk's constants and zeroed totals
static inline __attribute__((always_inline)) void S9xBgWalkBegin(
	SBgRow *row, int paletteShift, int paletteMask, int startPalette, bool directColourMode, bool variantPossible,
	int fillWidth, int fillPrio)
{
	const SVertexList *list = &GPU3DS.vertices[VBO_SCENE_TILE];

	row->fillWidth = fillWidth;
	row->fillPrio = fillPrio;

	row->tileAddress = BG.TileAddress;
	row->buffer = BG.Buffer;
	row->buffered = BG.Buffered;
	row->startPalette = startPalette;
	row->hiShift = GPU3DSExt.render2x.enabled ? 1 : 0;
	row->variantPossible = variantPossible;

	// the stamps S9xResolveBGTileTexture compares an entry with
	if (directColourMode)
		row->paletteFrame = GFX.PaletteFrame;
	else if (paletteShift == 2)
		row->paletteFrame = GFX.PaletteFrame4BG[startPalette >> 5];
	else if (paletteShift == 0)
		row->paletteFrame = GFX.PaletteFrame256;
	else
		row->paletteFrame = GFX.PaletteFrame;

	// ...and the palettes it sends through the HDMA variants
	row->variantPals = 0;
	if (variantPossible)
		for (int pal = 0; pal <= paletteMask; pal++)
			if (S9xUseHdmaPaletteVariantPath(paletteShift, startPalette, paletteShift == 0 ? 0 : pal))
				row->variantPals |= 1u << pal;

	row->v = (STileVertex *) list->data + list->from + list->count;
	row->walked = row->walkedP1 = row->blank = row->opaque = 0;
	row->sliceCalls = row->sliced = 0;
}

// the totals out: the vertex list's count, the walk counters, the layer-use rows
static inline __attribute__((always_inline)) void S9xBgWalkEnd(SBgRow *row)
{
	SVertexList *list = &GPU3DS.vertices[VBO_SCENE_TILE];

	list->count = (int)(row->v - ((STileVertex *) list->data + list->from));
	GPU3DSExt.bgWalkTiles += row->walked - row->blank;
	GPU3DSExt.bgWalkOpaque += row->opaque;
	GPU3DSExt.bgWalkBlank += row->blank;
	GPU3DSExt.bgWalkSliced += row->sliced;
	GPU3DSExt.walkRowTiles += row->walked;
	if (row->fillWidth != 0)
		GPU3DSExt.walkFillTiles += row->walked;
	layerUseMarkN(&s_layerUse, s_layerUseBg, 0, row->walked - row->walkedP1);
	layerUseMarkN(&s_layerUse, s_layerUseBg, 1, row->walkedP1);
	PW(s_pw.calls[s_layerUseBg & 3] += row->walked; s_pw.blank[s_layerUseBg & 3] += row->blank; s_pw.lean[s_layerUseBg & 3]++);
}


//-------------------------------------------------------------------
// Draw a hi-res full tile 8xh tile using 3D hardware
//-------------------------------------------------------------------
inline void __attribute__((always_inline)) S9xDrawHiresBGFullTileHardwareInline (
    int tileSize, int tileShift, int paletteShift, int paletteMask, int startPalette, bool directColourMode,
	bool variantPossible,
	int prio, int depth0, int depth1,
	int32 snesTile, int32 screenX, int32 screenY,
	int32 startLine, int32 height, bool stretchedTy,
	// horizontal slice of the 8px tile (issue #70's priority-gap fill)
	int32 sliceX0 = 0, int32 sliceX1 = 8)
{
	layerUseMark(&s_layerUse, s_layerUseBg, prio);
	GPU3DSExt.walkOtherTiles++;
    uint32 TileAddr = BG.TileAddress + ((snesTile & 0x3ff) << tileShift);

	// Bug fix: overflow in Dragon Ball Budoten 3 
	// (this was accidentally removed while optimizing for this 3DS port)
	TileAddr &= 0xff00ffff;		// hope the compiler generates a BIC instruction.

    uint32 TileNumber = TileAddr >> tileShift;
	uint32 tileAddrDiv8 = TileAddr >> 3;
    uint8 *pCache = &BG.Buffer[TileNumber << 6];

    if (!BG.Buffered [TileNumber])
    {
	    BG.Buffered[TileNumber] = S9xConvertTileTo8Bit (pCache, TileAddr);
        if (BG.Buffered [TileNumber] == BLANK_TILE)
        {
            GPU3DSExt.bgWalkBlank++;
            return;
        }

		TILE_STAMP(tileAddrDiv8, 0) = 0;
		TILE_STAMP(tileAddrDiv8, 1) = 0;
		TILE_STAMP(tileAddrDiv8, 2) = 0;
		TILE_STAMP(tileAddrDiv8, 3) = 0;
		TILE_STAMP(tileAddrDiv8, 4) = 0;
		TILE_STAMP(tileAddrDiv8, 5) = 0;
		TILE_STAMP(tileAddrDiv8, 6) = 0;
		TILE_STAMP(tileAddrDiv8, 7) = 0;
    }

    if (BG.Buffered [TileNumber] == BLANK_TILE)
	    return;
		
	uint8 pal = (snesTile >> 10) & paletteMask;
	int texturePos = cache3dsGetTexturePositionFast(tileAddrDiv8, pal);
    
    uint32 *paletteFrame;
    uint16 *screenColors;
	
	if (directColourMode)
    {
        if (IPPU.DirectColourMapsNeedRebuild)
            S9xBuildDirectColourMaps ();
			
		// GFX.ScreenColors = DirectColourMaps [pal];
        screenColors = DirectColourMaps[pal];
        paletteFrame = GFX.PaletteFrame;
	}
	else 
	{
		if (paletteShift == 2)
        {
            paletteFrame = GFX.PaletteFrame4BG[startPalette >> 5];
        }
        else if (paletteShift == 0)
        {
            paletteFrame = GFX.PaletteFrame256;
            pal = 0;
        }
        else
        {
            paletteFrame = GFX.PaletteFrame;
        }

		screenColors = &IPPU.ScreenColors[(pal << paletteShift) + startPalette];
	}

	if (variantPossible && S9xUseHdmaPaletteVariantPath(paletteShift, startPalette, pal))
    {
		texturePos = S9xGetHdmaPaletteVariantTexturePos(
			tileAddrDiv8,
			S9xGetHdmaPaletteVariantKey(paletteShift, startPalette, pal),
			paletteShift,
			paletteFrame[pal],
			pCache,
			screenColors);
    }
    else if (TILE_STAMP(tileAddrDiv8, pal) != paletteFrame[pal])
    {
        texturePos = cacheGetSwapTexturePositionForAltFrameFast(tileAddrDiv8, pal);
        TILE_STAMP(tileAddrDiv8, pal) = paletteFrame[pal];
        cache3dsCacheSnesTileToTexturePosition(pCache, screenColors, texturePos);
    }

	bool fullWidth = GPU3DSExt.render2x.enabled;
	int x0 = fullWidth ? (screenX + sliceX0) : ((screenX + sliceX0) >> 1);
	int y0 = screenY + (prio == 0 ? depth0 : depth1);

	int x1 = fullWidth ? (screenX + sliceX1) : ((screenX + sliceX1) >> 1);
	int y1 = y0 + height;

	int tx0 = sliceX0;
	int ty0 = startLine >> 3;
	int tx1 = (fullWidth || sliceX1 != 8) ? sliceX1 : 7;
	int ty1 = stretchedTy ? (ty0 + 1) : (ty0 + height);

	if (IPPU.Interlace && !stretchedTy)
		ty1 = ty1 + height - 1;

	gpu3dsAddTileVertexes(
		x0, y0, x1, y1,
		tx0, ty0,
		tx1, ty1, (snesTile & (H_FLIP | V_FLIP)) + texturePos);	
}



//-------------------------------------------------------------------
// Draw offset-per-tile background.
//-------------------------------------------------------------------

inline void __attribute__((always_inline)) S9xDrawOffsetBackgroundHardwarePriority0Inline (
    int tileSize, int tileShift, int bitShift, int paletteShift, int paletteMask, int startPalette, bool directColourMode,
	uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    const bool variantPossible = S9xVariantPossibleForBg(directColourMode, paletteShift, paletteMask, startPalette);
    uint32 Tile;
    uint16 *SC0;
    uint16 *SC1;
    uint16 *SC2;
    uint16 *SC3;
    uint16 *BPS0;
    uint16 *BPS1;
    uint16 *BPS2;
    uint16 *BPS3;
    //uint32 Width;
    int VOffsetOffset = BGMode == 4 ? 0 : 32;

	// Note: We draw subscreens first, then the main screen.
	// So if the subscreen has already been drawn, and we are drawing the main screen,
	// we simply just redraw the same vertices that we have saved.
	//
	if (layerVerticesCount[bg] > 0)
	{
		S9xCommitLayerSection(true, bg, sub);

		return;
	}

    GFX.PixSize = 1;

    BG.TileSize = tileSize;
    BG.BitShift = bitShift;
    BG.TileShift = tileShift;
    BG.TileAddress = PPU.BG[bg].NameBase << 1;
    BG.NameSelect = 0;
    BG.Buffer = IPPU.TileCache [Depths [BGMode][bg]];
    BG.Buffered = IPPU.TileCached [Depths [BGMode][bg]];
    BG.PaletteShift = paletteShift;
    BG.PaletteMask = paletteMask;
    BG.DirectColourMode = directColourMode;
	//BG.Depth = depth;
	//printf ("mode:%d depth: %d\n", PPU.BGMode, BG.Depth);
	
	//BG.DrawTileCount[bg] = 0;
	
    BPS0 = (uint16 *) &Memory.VRAM[PPU.BG[2].SCBase << 1];
	
    if (PPU.BG[2].SCSize & 1)
		BPS1 = BPS0 + 1024;
    else
		BPS1 = BPS0;
	
    if (PPU.BG[2].SCSize & 2)
		BPS2 = BPS1 + 1024;
    else
		BPS2 = BPS0;
	
    if (PPU.BG[2].SCSize & 1)
		BPS3 = BPS2 + 1024;
    else
		BPS3 = BPS2;
    
    SC0 = (uint16 *) &Memory.VRAM[PPU.BG[bg].SCBase << 1];
	
    if (PPU.BG[bg].SCSize & 1)
		SC1 = SC0 + 1024;
    else
		SC1 = SC0;
	
	if(((uint8*)SC1-Memory.VRAM)>=0x10000)
		SC1-=0x08000;


    if (PPU.BG[bg].SCSize & 2)
		SC2 = SC1 + 1024;
    else
		SC2 = SC0;

	if(((uint8*)SC2-Memory.VRAM)>=0x10000)
		SC2-=0x08000;


    if (PPU.BG[bg].SCSize & 1)
		SC3 = SC2 + 1024;
    else
		SC3 = SC2;
	
	if(((uint8*)SC3-Memory.VRAM)>=0x10000)
		SC3-=0x08000;


    
    int OffsetMask;
    int OffsetShift;
    int OffsetEnableMask = 1 << (bg + 13);
	
    if (tileSize == 16)
    {
		OffsetMask = 0x3ff;
		OffsetShift = 4;
    }
    else
    {
		OffsetMask = 0x1ff;
		OffsetShift = 3;
    }

	// Optimized version of the offset per tile renderer
	//
	for (uint32 OY = LayerRender.startY[bg]; OY <= GFX.EndY; )
    {
		// Do a check to find out how many scanlines
		// that the BGnVOFS, BGnHOFS, BG2VOFS, BG2HOS
		// remains constant
		//
		int TotalLines = 1;
		for (; TotalLines < PPU.ScreenHeight - 1; TotalLines++)
		{
			uint32 y = OY + (uint32)TotalLines - 1;
			if (y >= GFX.EndY)
				break;
			if (!(LineData [y].BG[bg].VOffset == LineData [y + 1].BG[bg].VOffset &&
				LineData [y].BG[bg].HOffset == LineData [y + 1].BG[bg].HOffset &&
				LineData [y].BG[2].VOffset == LineData [y + 1].BG[2].VOffset && 
				LineData [y].BG[2].HOffset == LineData [y + 1].BG[2].HOffset))
				break;
		}
		
		// For those lines, draw the tiles column by column 
		// (from the left to the right of the screen)
		//
			for (int Left = 0; Left <= 256; Left += 8)	// Bug fix: It should be Left <= 256 instead of Left < 256
			{
				for (uint32 Y = OY; Y < OY + (uint32)TotalLines; )
				{
				uint32 VOff = LineData [Y].BG[2].VOffset - 1;
		//		uint32 VOff = LineData [Y].BG[2].VOffset;
				uint32 HOff = LineData [Y].BG[2].HOffset;

				int VirtAlign;
				int ScreenLine = VOff >> 3;
				int t1;
				int t2;
				uint16 *s0;
				uint16 *s1;
				uint16 *s2;
				
				if (ScreenLine & 0x20)
					s1 = BPS2, s2 = BPS3;
				else
					s1 = BPS0, s2 = BPS1;
				
				
				s1 += (ScreenLine & 0x1f) << 5;
				s2 += (ScreenLine & 0x1f) << 5;
				
				if(BGMode != 4)
				{
					if((ScreenLine & 0x1f) == 0x1f)
					{
						if(ScreenLine & 0x20)
							VOffsetOffset = BPS0 - BPS2 - 0x1f*32;
						else
							VOffsetOffset = BPS2 - BPS0 - 0x1f*32;
					}
					else
					{
						VOffsetOffset = 32;
					}
				}
				
				//for (int clip = 0; clip < clipcount; clip++)
			
				uint32 VOffset;
				uint32 HOffset;
				//added:
				uint32 LineHOffset=LineData [Y].BG[bg].HOffset;
				
				uint32 Offset;
				uint32 HPos;
				uint32 Quot;
				uint16 *t;
				uint32 Quot2;
				uint32 VCellOffset;
				uint32 HCellOffset;
				uint16 *b1;
				uint16 *b2;
				uint32 Lines;
				
				//int sX = Left;
				bool8 left_hand_edge = (Left == 0);
				//Width = Right - Left;
				
				//while (Left < Right) 
				{
					if (left_hand_edge)
					{
						// The SNES offset-per-tile background mode has a
						// hardware limitation that the offsets cannot be set
						// for the tile at the left-hand edge of the screen.
						VOffset = LineData [Y].BG[bg].VOffset;

						//MKendora; use temp var to reduce memory accesses
						//HOffset = LineData [Y].BG[bg].HOffset;

						HOffset = LineHOffset;
						//End MK

						left_hand_edge = FALSE;
					}
					else
					{
						// All subsequent offset tile data is shifted left by one,
						// hence the - 1 below.

						Quot2 = ((HOff + Left - 1) & OffsetMask) >> 3;
						
						if (Quot2 > 31)
							s0 = s2 + (Quot2 & 0x1f);
						else
							s0 = s1 + Quot2;
						
						HCellOffset = READ_2BYTES (s0);
						
						if (BGMode == 4)
						{
							VOffset = LineData [Y].BG[bg].VOffset;
							
							//MKendora another mem access hack
							//HOffset = LineData [Y].BG[bg].HOffset;
							HOffset=LineHOffset;
							//end MK

							if ((HCellOffset & OffsetEnableMask))
							{
								if (HCellOffset & 0x8000)
									VOffset = HCellOffset + 1;
								else
									HOffset = HCellOffset;
							}
						}
						else
						{
							VCellOffset = READ_2BYTES (s0 + VOffsetOffset);
							if ((VCellOffset & OffsetEnableMask))
								VOffset = VCellOffset + 1;
							else
								VOffset = LineData [Y].BG[bg].VOffset;

							//MKendora Strike Gunner fix
							if ((HCellOffset & OffsetEnableMask))
							{
								//HOffset= HCellOffset;
								
								HOffset = (HCellOffset & ~7)|(LineHOffset&7);
								//HOffset |= LineData [Y].BG[bg].HOffset&7;
							}
							else
								HOffset=LineHOffset;
								//HOffset = LineData [Y].BG[bg].HOffset - 
								//Settings.StrikeGunnerOffsetHack;
							//HOffset &= (~7);
							//end MK
						}
					}
					VirtAlign = ((Y + VOffset) & 7) << 3;
					Lines = 8 - (VirtAlign >> 3);
					//printf ("    L=%d\n", Lines);
					if (Y + Lines >= OY + TotalLines)
						Lines = OY + TotalLines - Y;
					ScreenLine = (VOffset + Y) >> OffsetShift;
					
					if (((VOffset + Y) & 15) > 7)
					{
						t1 = 16;
						t2 = 0;
					}
					else
					{
						t1 = 0;
						t2 = 16;
					}
					
					if (ScreenLine & 0x20)
						b1 = SC2, b2 = SC3;
					else
						b1 = SC0, b2 = SC1;
					
					b1 += (ScreenLine & 0x1f) << 5;
					b2 += (ScreenLine & 0x1f) << 5;
					
					HPos = (HOffset + Left) & OffsetMask;
					
					Quot = HPos >> 3;
					
					if (tileSize == 8)
					{
						if (Quot > 31)
							t = b2 + (Quot & 0x1f);
						else
							t = b1 + Quot;
					}
					else
					{
						if (Quot > 63)
							t = b2 + ((Quot >> 1) & 0x1f);
						else
							t = b1 + (Quot >> 1);
					}
					
					Offset = HPos & 7;
					
					int sX = Left - Offset;

					// Don't display anything beyond the right edge.
					if (sX >= 256)
						break;

					Tile = READ_2BYTES(t);

					int tpriority = (Tile & 0x2000) >> 13;
					
					int32 modifiedTile;

					if (tileSize == 8) {
						modifiedTile = Tile;
					} else {
						if (!(Tile & (V_FLIP | H_FLIP))) {
							modifiedTile = Tile + t1 + (Quot & 1);
						} else if (Tile & H_FLIP) {
							modifiedTile = (Tile & V_FLIP) 
								? Tile + t2 + 1 - (Quot & 1)
								: Tile + t1 + 1 - (Quot & 1);
						} else {
							modifiedTile = Tile + t2 + (Quot & 1);
						}
					}

					S9xDrawBGFullTileHardwareInline(
						tileSize, tileShift, paletteShift, paletteMask, startPalette, directColourMode,
						variantPossible,
						tpriority, depth0, depth1,
						modifiedTile, sX, Y,
						VirtAlign, Lines, false);
				}

				// Proceed to the tile below, in the same column.
				//
				Y += Lines;
			}
		}
		OY += TotalLines;
    }

	layerVerticesCount[bg] = GPU3DS.vertices[VBO_SCENE_TILE].count;

	if (layerVerticesCount[bg] > 0)
		S9xCommitLayerSection(false, bg, sub);
}


//-------------------------------------------------------------------
// 4-color offset-per tile BGs, priority 0
//-------------------------------------------------------------------

void S9xDrawOffsetBackgroundHardwarePriority0Inline_4Color_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawOffsetBackgroundHardwarePriority0Inline(
        8,              // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawOffsetBackgroundHardwarePriority0Inline_4Color_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawOffsetBackgroundHardwarePriority0Inline(
        16,             // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawOffsetBackgroundHardwarePriority0Inline_4Color
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    if (BGSizes [PPU.BG[bg].BGSize] == 8)
    {
        S9xDrawOffsetBackgroundHardwarePriority0Inline_4Color_8x8(
            BGMode, bg, sub, depth0, depth1);
    }
    else
    {
        S9xDrawOffsetBackgroundHardwarePriority0Inline_4Color_16x16(
            BGMode, bg, sub, depth0, depth1);
    }
}

//-------------------------------------------------------------------
// 16-color offset-per tile BGs, priority 0
//-------------------------------------------------------------------

void S9xDrawOffsetBackgroundHardwarePriority0Inline_16Color_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawOffsetBackgroundHardwarePriority0Inline(
        8,              // tileSize
        5,              // tileShift
		4,				// bitShift
        4,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawOffsetBackgroundHardwarePriority0Inline_16Color_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawOffsetBackgroundHardwarePriority0Inline(
        16,             // tileSize
        5,              // tileShift
		4,				// bitShift
        4,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawOffsetBackgroundHardwarePriority0Inline_16Color
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    if (BGSizes [PPU.BG[bg].BGSize] == 8)
    {
        S9xDrawOffsetBackgroundHardwarePriority0Inline_16Color_8x8(
            BGMode, bg, sub, depth0, depth1);
    }
    else
    {
        S9xDrawOffsetBackgroundHardwarePriority0Inline_16Color_16x16(
            BGMode, bg, sub, depth0, depth1);
    }
}


//-------------------------------------------------------------------
// 256-color offset-per tile BGs, priority 0
//-------------------------------------------------------------------

void S9xDrawOffsetBackgroundHardwarePriority0Inline_256NormalColor_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawOffsetBackgroundHardwarePriority0Inline(
        8,              // tileSize
        6,              // tileShift
		8,				// bitShift
        0,              // paletteShift
        0,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawOffsetBackgroundHardwarePriority0Inline_256NormalColor_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawOffsetBackgroundHardwarePriority0Inline(
        16,             // tileSize
        6,              // tileShift
		8,				// bitShift
        0,              // paletteShift
        0,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawOffsetBackgroundHardwarePriority0Inline_256DirectColor_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawOffsetBackgroundHardwarePriority0Inline(
        8,              // tileSize
        6,              // tileShift
		8,				// bitShift
        0,              // paletteShift
        0,              // paletteMask
        0,              // startPalette
        TRUE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawOffsetBackgroundHardwarePriority0Inline_256DirectColor_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawOffsetBackgroundHardwarePriority0Inline(
        16,             // tileSize
        6,              // tileShift
		8,				// bitShift
        0,              // paletteShift
        0,              // paletteMask
        0,              // startPalette
        TRUE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawOffsetBackgroundHardwarePriority0Inline_256Color
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    if (BGSizes [PPU.BG[bg].BGSize] == 8)
    {
        if (!(GFX.r2130 & 1))
            S9xDrawOffsetBackgroundHardwarePriority0Inline_256NormalColor_8x8(
                BGMode, bg, sub, depth0, depth1);
        else
            S9xDrawOffsetBackgroundHardwarePriority0Inline_256DirectColor_8x8(
                BGMode, bg, sub, depth0, depth1);
    }
    else
    {
        if (!(GFX.r2130 & 1))
            S9xDrawOffsetBackgroundHardwarePriority0Inline_256NormalColor_16x16(
                BGMode, bg, sub, depth0, depth1);
        else
            S9xDrawOffsetBackgroundHardwarePriority0Inline_256DirectColor_16x16(
                BGMode, bg, sub, depth0, depth1);
    }
}

// Exclude offset-per-tile modes because hardware offset-mosaic is not implemented yet
#define MOSAIC_GATE(bg) \
    (PPU.Mosaic > 1 && PPU.BGMosaic[bg] \
     && PPU.BGMode != 2 && PPU.BGMode != 4 && PPU.BGMode != 6)

#define MOSAIC_GATE_HIRES(bg) \
    (PPU.Mosaic > 1 && PPU.BGMosaic[bg])
	 
void S9xDrawBackgroundMosaicHardware(
    int tileSize, int tileShift, int bitShift,
    int paletteShift, int paletteMask, int startPalette,
    bool directColourMode, bool hires, bool interlace,
    uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1);


//-------------------------------------------------------------------
// Draw non-offset-per-tile backgrounds
//-------------------------------------------------------------------

//-------------------------------------------------------------------
// Priority-gap fill width (issue #70): how far the FARTHER priority's
// tiles extend across each P0/P1 boundary. Computed once per walker
// call - a DBZ Super Butoden split screen walks dozens of raster rows
// per layer per frame, and the per-row slider read added up (#71).
// hires: tiles span 4 output pixels at native width, so the walk-space
// width doubles there.
//-------------------------------------------------------------------
static inline void S9xComputePriorityFillWidth(int bg, bool hires,
	int *outWidth, int *outPrio)
{
	*outWidth = 0;
	*outPrio = 0;
	float dP0 = GPU3DS.stereoLayerDepth[bg];
	float dP1 = GPU3DS.stereoLayerDepthP1[bg];
	if (!settings3DS.StereoFillGaps || dP0 == dP1)
		return;
	float slider = gpu3dsGetIOD() != 0.0f ? osGet3DSliderState() : 0.0f;
	int w = (int)ceilf(slider * (dP0 < dP1 ? dP1 - dP0 : dP0 - dP1));
	if (hires && !GPU3DSExt.render2x.enabled) w *= 2;
	if (w > 16) w = 16;
	*outWidth = w;
	*outPrio = dP0 < dP1 ? 0 : 1;
}

inline void __attribute__((always_inline)) S9xDrawBackgroundHardwarePriority0Inline (
    SBgRowFn walkRow,
    int tileSize, int tileShift, int bitShift, int paletteShift, int paletteMask, int startPalette, bool directColourMode,
    uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    const bool variantPossible = S9xVariantPossibleForBg(directColourMode, paletteShift, paletteMask, startPalette);
    GFX.PixSize = 1;

    int fillWidth, fillPrio;
    S9xComputePriorityFillWidth(bg, false, &fillWidth, &fillPrio);

	//printf ("BG%d Y=%d-%d W1:%d-%d W2:%d-%d\n", bg, GFX.StartY, GFX.EndY, PPU.Window1Left, PPU.Window1Right, PPU.Window2Left, PPU.Window2Right);

	// Note: We draw subscreens first, then the main screen.
	// So if the subscreen has already been drawn, and we are drawing the main screen,
	// we simply just redraw the same vertices that we have saved.
	//
	PW(const u64 pwT0 = svcGetSystemTick());
	if (layerVerticesCount[bg] > 0)
	{
		S9xCommitLayerSection(true, bg, sub);
		PW(s_pw.tkReuse[bg] += svcGetSystemTick() - pwT0; s_pw.nReuse[bg]++);

		return;
	}

    if (MOSAIC_GATE(bg)) {
        S9xDrawBackgroundMosaicHardware(
            tileSize, tileShift, bitShift, paletteShift, paletteMask, startPalette, directColourMode, false, false,
            BGMode, bg, sub, depth0, depth1);
        return;
    }

    BG.TileSize = tileSize;
    BG.BitShift = bitShift;
    BG.TileShift = tileShift;
    BG.TileAddress = PPU.BG[bg].NameBase << 1;
    BG.NameSelect = 0;
    BG.Buffer = IPPU.TileCache [Depths [BGMode][bg]];
    BG.Buffered = IPPU.TileCached [Depths [BGMode][bg]];
    BG.PaletteShift = paletteShift;
    BG.PaletteMask = paletteMask;
    BG.DirectColourMode = directColourMode;
	//BG.Depth = depth;

	//BG.DrawTileCount[bg] = 0;


    uint32 Tile;
    uint16 *SC0;
    uint16 *SC1;
    uint16 *SC2;
    uint16 *SC3;

    if (BGMode == 0)
		BG.StartPalette = startPalette;
    else BG.StartPalette = 0;

    SC0 = (uint16 *) &Memory.VRAM[PPU.BG[bg].SCBase << 1];

	
    if (PPU.BG[bg].SCSize & 1)
		SC1 = SC0 + 1024;
    else
		SC1 = SC0;

	if(SC1>=(unsigned short*)(Memory.VRAM+0x10000))
		SC1=(uint16*)&Memory.VRAM[((uint8*)SC1-&Memory.VRAM[0])%0x10000];

    if (PPU.BG[bg].SCSize & 2)
		SC2 = SC1 + 1024;
    else
		SC2 = SC0;

	if(((uint8*)SC2-Memory.VRAM)>=0x10000)
		SC2-=0x08000;

    if (PPU.BG[bg].SCSize & 1)
		SC3 = SC2 + 1024;
    else
		SC3 = SC2;

	if(((uint8*)SC3-Memory.VRAM)>=0x10000)
		SC3-=0x08000;

    int Lines;
    int OffsetMask;
    int OffsetShift;

    if (tileSize == 16)
    {
		OffsetMask = 0x3ff;
		OffsetShift = 4;
    }
    else
    {
		OffsetMask = 0x1ff;
		OffsetShift = 3;
    }

	// the walk goes row by row through walkRow (S9xBgWalkRow); with
	// -DBG_WALK_GENERIC, tile by tile below
#ifndef BG_WALK_GENERIC
	const bool rowWalk = true;
#else
	const bool rowWalk = false;
#endif
	SBgRow row;
	if (rowWalk)
		S9xBgWalkBegin(&row, paletteShift, paletteMask, startPalette, directColourMode, variantPossible, fillWidth, fillPrio);

    for (uint32 Y = LayerRender.startY[bg]; Y <= GFX.EndY; Y += Lines)
    {
		PW(s_pw.strips[bg]++);
		uint32 VOffset = LineData [Y].BG[bg].VOffset;
		uint32 HOffset = LineData [Y].BG[bg].HOffset;

		int VirtAlign = (Y + VOffset) & 7;

		// scroll-cancellation case: VOffset varies per scanline but (VOffset+Y) stays constant,
		// so every row shows the same source tile-row. Draw that row once stretched down the
		// run (stretchedTy=true) and lift the 8-line cap so the whole run can be one tile.
		bool stretchedTy = false;
		for (Lines = 1; ; Lines++)
		{
			if (Y + Lines > GFX.EndY) break;
			if (!stretchedTy && Lines >= 8 - VirtAlign) break;
			uint32 nextV = LineData [Y + Lines].BG[bg].VOffset;
			uint32 nextH = LineData [Y + Lines].BG[bg].HOffset;
			if (HOffset != nextH) break;
			if (VOffset == nextV) {
				if (stretchedTy) break;
				continue;
			}
			if (VOffset + Y != nextV + (Y + Lines)) break;
			if (Lines > 1 && !stretchedTy) break;
			stretchedTy = true;
		}

		if (Y + Lines > GFX.EndY)
			Lines = GFX.EndY + 1 - Y;

		//if (GFX.EndY - GFX.StartY < 10)
		//printf ("bg:%d Y/L:%3d/%3d OFS:%d,%d\n", bg, Y, Lines, HOffset, VOffset);

		VirtAlign <<= 3;

		uint32 ScreenLine = (VOffset + Y) >> OffsetShift;
		uint32 t1;
		uint32 t2;
		if (((VOffset + Y) & 15) > 7)
		{
			t1 = 16;
			t2 = 0;
		}
		else
		{
			t1 = 0;
			t2 = 16;
		}
		uint16 *b1;
		uint16 *b2;

		if (ScreenLine & 0x20)
			b1 = SC2, b2 = SC3;
		else
			b1 = SC0, b2 = SC1;

		b1 += (ScreenLine & 0x1f) << 5;
		b2 += (ScreenLine & 0x1f) << 5;

		//int clipcount = GFX.pCurrentClip->Count [bg];
		//if (!clipcount)
		//	clipcount = 1;
		//for (int clip = 0; clip < clipcount; clip++)
			{
				uint32 Left;

			//if (!GFX.pCurrentClip->Count [bg])
				{
					Left = 0;
				}


			uint32 HPos = (HOffset + Left) & OffsetMask;

			uint32 Quot = HPos >> 3;

			uint16 *t;
			if (tileSize == 8)
			{
				if (Quot > 31)
					t = b2 + (Quot & 0x1f);
				else
					t = b1 + Quot;
			}
			else
			{
				if (Quot > 63)
					t = b2 + ((Quot >> 1) & 0x1f);
				else
					t = b1 + (Quot >> 1);
			}

			// screen coordinates of the tile.
			int sX = 0 - (HPos & 7);
			int sY = Y;


			int tilesToDraw = sX == 0 ? 32 : 33;

			if (rowWalk)
			{
				row.t = t;
				row.b1 = b1;
				row.b2 = b2;
				row.quot = Quot;
				row.t1 = t1;
				row.t2 = t2;
				row.sX = sX;
				row.tiles = tilesToDraw;
				row.y0P0 = sY + depth0;
				row.y0P1 = sY + depth1;
				row.lines = Lines;
				row.ty0 = VirtAlign >> 3;
				row.ty1 = stretchedTy ? (row.ty0 + 1) : (row.ty0 + Lines);	// +1: nearest-neighbour floors all rows to ty0
				walkRow(&row);
				continue;
			}

			int32 fillTile = 0;
			bool haveFillTile = false;
			int fillForward = 0;    // cells still to extend into after a filler-priority run
			int otherRun = 0;       // consecutive other-priority cells seen so far

			// Middle, unclipped tiles
			//Count = Width - Count;
			//int Middle = Count >> 3;
			//Count &= 7;

			//for (int C = Middle; C > 0; s += 8 * GFX.PixSize, Quot++, C--)
			for (int tno = 0; tno < tilesToDraw; tno++, sX += 8, Quot++)
			{
				Tile = READ_2BYTES(t);

				int tpriority = (Tile & 0x2000) >> 13;
				//if (tpriority == priority)
				{
					int32 modifiedTile;

					if (tileSize == 8) {
						modifiedTile = Tile;
					} else {
						if (Tile & H_FLIP) {
							modifiedTile = (Tile & V_FLIP)
								? Tile + t2 + 1 - (Quot & 1)
								: Tile + t1 + 1 - (Quot & 1);
						} else {
							modifiedTile = (Tile & V_FLIP)
								? Tile + t2 + (Quot & 1)
								: Tile + t1 + (Quot & 1);
						}
					}

					S9xDrawBGFullTileHardwareInline(
						tileSize, tileShift, paletteShift, paletteMask, startPalette, directColourMode,
						variantPossible,
						tpriority, depth0, depth1,
						modifiedTile, sX, sY, VirtAlign, Lines, stretchedTy);

					if (fillWidth)
					{
						if (tpriority == fillPrio)
						{
							// Extend back over the other-priority cells just passed.
							for (int back = 1; back * 8 - 8 < fillWidth && back <= otherRun; back++)
							{
								int32 width = fillWidth - (back - 1) * 8;
								if (width > 8) width = 8;

								S9xDrawBGFullTileHardwareInline(
									tileSize, tileShift, paletteShift, paletteMask, startPalette, directColourMode,
									variantPossible,
									fillPrio, depth0, depth1,
									modifiedTile, sX - back * 8, sY, VirtAlign, Lines, stretchedTy,
									8 - width, 8);
							}

							fillTile = modifiedTile;
							haveFillTile = true;
							fillForward = (fillWidth + 7) >> 3;
							otherRun = 0;
						}
						else
						{
							// Extend the last filler-priority tile forward into this run.
							if (fillForward > 0 && haveFillTile)
							{
								int32 width = fillWidth - otherRun * 8;
								if (width > 8) width = 8;

								S9xDrawBGFullTileHardwareInline(
									tileSize, tileShift, paletteShift, paletteMask, startPalette, directColourMode,
									variantPossible,
									fillPrio, depth0, depth1,
									fillTile, sX, sY, VirtAlign, Lines, stretchedTy,
									0, width);

								fillForward--;
							}

							otherRun++;
						}
					}
				}

				if (tileSize == 8)
				{
					t++;
					if (Quot == 31)
						t = b2;
					else
						if (Quot == 63)
							t = b1;
				}
				else
				{
					t += Quot & 1;
					if (Quot == 63)
						t = b2;
					else
						if (Quot == 127)
							t = b1;
				}
			}

		}
    }

	if (rowWalk)
		S9xBgWalkEnd(&row);

	layerVerticesCount[bg] = GPU3DS.vertices[VBO_SCENE_TILE].count;
	PW(s_pw.kind[bg] = (s_pw.kind[bg] & ~0x3ffffu) | (uint32)tileSize | ((uint32)bitShift << 8) | (directColourMode ? 0x10000u : 0) | (GPU3DSExt.render2x.enabled ? 0x20000u : 0); s_pw.kind[bg] += variantPossible ? 0x40000u : 0);
	PW(const u64 pwT1 = svcGetSystemTick(); s_pw.tkWalk[bg] += pwT1 - pwT0; s_pw.nWalk[bg]++; s_pw.subWalk[bg] += sub ? 1 : 0; s_pw.verts[bg] += layerVerticesCount[bg] > 0 ? layerVerticesCount[bg] : 0);
	
	if (layerVerticesCount[bg] > 0)
		S9xCommitLayerSection(false, bg, sub);
	PW(s_pw.tkCommit[bg] += svcGetSystemTick() - pwT1);
}


//-------------------------------------------------------------------
// 4-color BGs, priority 0
//-------------------------------------------------------------------

void S9xDrawBackgroundHardwarePriority0Inline_4Color_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<8, 4, 2, 7, false>,
        8,              // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawBackgroundHardwarePriority0Inline_4Color_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<16, 4, 2, 7, false>,
        16,             // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawBackgroundHardwarePriority0Inline_Mode0_4Color_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<8, 4, 2, 7, false>,
        8,              // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        bg << 5,        // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawBackgroundHardwarePriority0Inline_Mode0_4Color_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<16, 4, 2, 7, false>,
        16,             // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        bg << 5,        // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}


void S9xDrawBackgroundHardwarePriority0Inline_4Color
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    if (BGMode != 0)
    {
        if (BGSizes [PPU.BG[bg].BGSize] == 8)
            S9xDrawBackgroundHardwarePriority0Inline_4Color_8x8(
                BGMode, bg, sub, depth0, depth1);
        else
            S9xDrawBackgroundHardwarePriority0Inline_4Color_16x16(
                BGMode, bg, sub, depth0, depth1);
    }
    else
    {
        if (BGSizes [PPU.BG[bg].BGSize] == 8)
            S9xDrawBackgroundHardwarePriority0Inline_Mode0_4Color_8x8(
                BGMode, bg, sub, depth0, depth1);
        else
            S9xDrawBackgroundHardwarePriority0Inline_Mode0_4Color_16x16(
                BGMode, bg, sub, depth0, depth1);
    }
}



//-------------------------------------------------------------------
// 16-color BGs, priority 0
//-------------------------------------------------------------------

void S9xDrawBackgroundHardwarePriority0Inline_16Color_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<8, 5, 4, 7, false>,
        8,              // tileSize
        5,              // tileShift
		4,				// bitShift
        4,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawBackgroundHardwarePriority0Inline_16Color_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<16, 5, 4, 7, false>,
        16,             // tileSize
        5,              // tileShift
		4,				// bitShift
        4,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawBackgroundHardwarePriority0Inline_16Color
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    if (BGSizes [PPU.BG[bg].BGSize] == 8)
    {
        S9xDrawBackgroundHardwarePriority0Inline_16Color_8x8(
            BGMode, bg, sub, depth0, depth1);
    }
    else
    {
        S9xDrawBackgroundHardwarePriority0Inline_16Color_16x16(
            BGMode, bg, sub, depth0, depth1);
    }
}



//-------------------------------------------------------------------
// 256-color BGs, priority 0
//-------------------------------------------------------------------

void S9xDrawBackgroundHardwarePriority0Inline_256NormalColor_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<8, 6, 0, 0, false>,
        8,              // tileSize
        6,              // tileShift
		8,				// bitShift
        0,              // paletteShift
        0,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawBackgroundHardwarePriority0Inline_256NormalColor_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<16, 6, 0, 0, false>,
        16,             // tileSize
        6,              // tileShift
		8,				// bitShift
        0,              // paletteShift
        0,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawBackgroundHardwarePriority0Inline_256DirectColor_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<8, 6, 0, 0, true>,
        8,              // tileSize
        6,              // tileShift
		8,				// bitShift
        0,              // paletteShift
        0,              // paletteMask
        0,              // startPalette
        TRUE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawBackgroundHardwarePriority0Inline_256DirectColor_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawBackgroundHardwarePriority0Inline(
        S9xBgWalkRow<16, 6, 0, 0, true>,
        16,             // tileSize
        6,              // tileShift
		8,				// bitShift
        0,              // paletteShift
        0,              // paletteMask
        0,              // startPalette
        TRUE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawBackgroundHardwarePriority0Inline_256Color
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    if (BGSizes [PPU.BG[bg].BGSize] == 8)
    {
        if (!(GFX.r2130 & 1))
            S9xDrawBackgroundHardwarePriority0Inline_256NormalColor_8x8(
                BGMode, bg, sub, depth0, depth1);
        else
            S9xDrawBackgroundHardwarePriority0Inline_256DirectColor_8x8(
                BGMode, bg, sub, depth0, depth1);
    }
    else
    {
        if (!(GFX.r2130 & 1))
            S9xDrawBackgroundHardwarePriority0Inline_256NormalColor_16x16(
                BGMode, bg, sub, depth0, depth1);
        else
            S9xDrawBackgroundHardwarePriority0Inline_256DirectColor_16x16(
                BGMode, bg, sub, depth0, depth1);
    }
}


// Called via MOSAIC_GATE / MOSAIC_GATE_HIRES.
// Active for Modes 0/1/3 (regular) and Mode 5 (hires).
// Offset-per-tile modes (2/4/6) and Mode 7 ignored for now.
//
// One quad per S×S block with a single-texel UV span.
// GPU texture sampler replicates the source pixel across the block.
//-------------------------------------------------------------------
void S9xDrawBackgroundMosaicHardware(
    int tileSize, int tileShift, int bitShift,
    int paletteShift, int paletteMask, int startPalette,
    bool directColourMode, bool hires, bool interlace,
    uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    int S = PPU.Mosaic;

    BG.TileSize = tileSize;
    BG.BitShift = bitShift;
    BG.TileShift = tileShift;
    BG.TileAddress = PPU.BG[bg].NameBase << 1;
    BG.NameSelect = 0;
    BG.Buffer = IPPU.TileCache [Depths [BGMode][bg]];
    BG.Buffered = IPPU.TileCached [Depths [BGMode][bg]];
    BG.PaletteShift = paletteShift;
    BG.PaletteMask = paletteMask;
    BG.DirectColourMode = directColourMode;
    BG.StartPalette = startPalette;

    uint16 *SC0 = (uint16 *) &Memory.VRAM[PPU.BG[bg].SCBase << 1];
    uint16 *SC1 = (PPU.BG[bg].SCSize & 1) ? SC0 + 1024 : SC0;
    if (((uint8 *)SC1 - Memory.VRAM) >= 0x10000) SC1 -= 0x08000;
    uint16 *SC2 = (PPU.BG[bg].SCSize & 2) ? SC1 + 1024 : SC0;
    if (((uint8 *)SC2 - Memory.VRAM) >= 0x10000) SC2 -= 0x08000;
    uint16 *SC3 = (PPU.BG[bg].SCSize & 1) ? SC2 + 1024 : SC2;
    if (((uint8 *)SC3 - Memory.VRAM) >= 0x10000) SC3 -= 0x08000;

    bool hiresInterlace = interlace && hires;

	int OffsetMask  = (hires || tileSize == 16) ? 0x3ff : 0x1ff;
    int OffsetShift = (tileSize == 16) ? 4 : 3;
    int QuotSplit   = (hires || tileSize == 16) ? 63 : 31;

    int YStart = (int)LayerRender.startY[bg];
    int YEnd   = (int)GFX.EndY + 1;
    int MosaicOffset = YStart % S;
    int FirstBlockH = S - MosaicOffset;
	int hiShift = GPU3DSExt.render2x.enabled ? 1 : 0;

    for (int Y = YStart; Y < YEnd; )
    {
        bool firstBlock = Y == YStart;
        int blockH = firstBlock ? FirstBlockH : S;
        if (Y + blockH > YEnd)
            blockH = YEnd - Y;

        uint32 VOffset = LineData [Y].BG[bg].VOffset + (hiresInterlace ? 1 : 0);
        uint32 HOffset = LineData [Y].BG[bg].HOffset;
        int MosaicBaseY = firstBlock ? (Y - MosaicOffset) : Y;

        uint32 MosaicLine = VOffset + (hiresInterlace
            ? ((uint32)MosaicBaseY << 1)
            : (uint32)MosaicBaseY);
        uint32 ScreenLine = MosaicLine >> OffsetShift;
        uint32 Rem16      = MosaicLine & 15;

        uint16 *b1 = (ScreenLine & 0x20) ? SC2 : SC0;
        uint16 *b2 = (ScreenLine & 0x20) ? SC3 : SC1;
        b1 += (ScreenLine & 0x1f) << 5;
        b2 += (ScreenLine & 0x1f) << 5;

        int outBlockW = S;
        for (int X = 0; X < 256; X += outBlockW)
        {
            // In hires mode we render to 256-wide output while sampling from
            // 512-wide source coordinates.
            int sourceX = hires ? (X << 1) : X;
            uint32 HPos = (HOffset + sourceX) & OffsetMask;
            uint32 Quot = HPos >> 3;

            uint16 *t;
            if (tileSize == 8 && !hires) {
                // Non-hires 8x8: direct tile column lookup.
                t = (Quot > 31) ? b2 + (Quot & 0x1f) : b1 + Quot;
            } else {
                // 16x16 or hires 8x8: two SNES tiles per tilemap entry.
                t = (Quot > (uint32)QuotSplit) ? b2 + ((Quot >> 1) & 0x1f)
                                               : b1 + (Quot >> 1);
            }
            uint32 Tile = READ_2BYTES(t);
            int tpriority = (Tile & 0x2000) >> 13;

            uint32 modifiedTile;
            if (tileSize == 16) {
                // 16x16 sub-tile selection
                int t1 = (Rem16 > 7) ? 16 : 0;
                int t2 = (Rem16 > 7) ?  0 : 16;
                if (Tile & H_FLIP)
                    modifiedTile = Tile + ((Tile & V_FLIP) ? t2 : t1) + 1 - (Quot & 1);
                else
                    modifiedTile = Tile + ((Tile & V_FLIP) ? t2 : t1) + (Quot & 1);
            } else if (hires) {
                // Hires 8x8: even/odd half via adjacent tile index.
                if (Tile & H_FLIP)
                    modifiedTile = Tile + (1 - (Quot & 1));
                else
                    modifiedTile = Tile + (Quot & 1);
            } else {
                // Non-hires 8x8: single tile, no sub-selection.
                modifiedTile = Tile;
            }

            uint32 TileAddr = BG.TileAddress + ((modifiedTile & 0x3ff) << tileShift);
            TileAddr &= 0xff00ffff;

            uint32 TileNumber = TileAddr >> tileShift;
            uint32 tileAddrDiv8 = TileAddr >> 3;
            uint8 *pCache = &BG.Buffer[TileNumber << 6];

            if (!BG.Buffered[TileNumber])
            {
                BG.Buffered[TileNumber] = S9xConvertTileTo8Bit(pCache, TileAddr);
                if (BG.Buffered[TileNumber] == BLANK_TILE)
                    continue;
                TILE_STAMP(tileAddrDiv8, 0) = 0;
                TILE_STAMP(tileAddrDiv8, 1) = 0;
                TILE_STAMP(tileAddrDiv8, 2) = 0;
                TILE_STAMP(tileAddrDiv8, 3) = 0;
                TILE_STAMP(tileAddrDiv8, 4) = 0;
                TILE_STAMP(tileAddrDiv8, 5) = 0;
                TILE_STAMP(tileAddrDiv8, 6) = 0;
                TILE_STAMP(tileAddrDiv8, 7) = 0;
            }

            if (BG.Buffered[TileNumber] == BLANK_TILE)
                continue;

            uint8 pal = (modifiedTile >> 10) & paletteMask;
            int texturePos = cache3dsGetTexturePositionFast(tileAddrDiv8, pal);

            uint32 *paletteFrame;
            uint16 *screenColors;
            if (directColourMode)
            {
                if (IPPU.DirectColourMapsNeedRebuild)
                    S9xBuildDirectColourMaps();
                paletteFrame = GFX.PaletteFrame;
                screenColors = DirectColourMaps[pal];
            }
            else
            {
                if (paletteShift == 2)
                    paletteFrame = GFX.PaletteFrame4BG[startPalette >> 5];
                else if (paletteShift == 0) {
                    paletteFrame = GFX.PaletteFrame256;
                    pal = 0;
                }
                else
                    paletteFrame = GFX.PaletteFrame;
                screenColors = &IPPU.ScreenColors[(pal << paletteShift) + startPalette];
            }

            if (TILE_STAMP(tileAddrDiv8, pal) != paletteFrame[pal])
            {
                texturePos = cacheGetSwapTexturePositionForAltFrameFast(tileAddrDiv8, pal);
                TILE_STAMP(tileAddrDiv8, pal) = paletteFrame[pal];
                cache3dsCacheSnesTileToTexturePosition(pCache, screenColors, texturePos);
            }

            // Single-texel UV span: tx in [0..7] within the tile, ty likewise.
            int tx = HPos & 7;
            int ty = MosaicLine & 7;

            int blockW = (X + outBlockW > 256) ? (256 - X) : outBlockW;

            int yDepth = (tpriority == 0 ? depth0 : depth1);
            layerUseMark(&s_layerUse, bg, tpriority ? 1 : 0);   // mosaic quads bypass the tile inlines
            int x0 = X << hiShift;
            int y0 = Y + yDepth;
            int x1 = (X + blockW) << hiShift;
            int y1 = Y + blockH + yDepth;

            gpu3dsAddTileVertexes(
                x0, y0, x1, y1,
                tx, ty,
                tx + 1, ty + 1,
                (modifiedTile & (H_FLIP | V_FLIP)) + texturePos);
        }

        Y += blockH;
    }

    layerVerticesCount[bg] = GPU3DS.vertices[VBO_SCENE_TILE].count;

    if (layerVerticesCount[bg] > 0)
        S9xCommitLayerSection(false, bg, sub);
}


//-------------------------------------------------------------------
// Draw hires backgrounds
//-------------------------------------------------------------------
inline void __attribute__((always_inline)) S9xDrawHiresBackgroundHardwarePriority0Inline (
    int tileSize, int tileShift, int bitShift, int paletteShift, int paletteMask, int startPalette, bool directColourMode,
    uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    const bool variantPossible = S9xVariantPossibleForBg(directColourMode, paletteShift, paletteMask, startPalette);
    GFX.PixSize = 1;

    int fillWidth, fillPrio;
    S9xComputePriorityFillWidth(bg, true, &fillWidth, &fillPrio);

 	// Note: We draw subscreens first, then the main screen.
	// So if the subscreen has already been drawn, and we are drawing the main screen,
	// we simply just redraw the same vertices that we have saved.
	//
	if (layerVerticesCount[bg] > 0)
	{
		S9xCommitLayerSection(true, bg, sub);

		return;
	}

    if (MOSAIC_GATE_HIRES(bg)) {
        S9xDrawBackgroundMosaicHardware(
            tileSize, tileShift, bitShift, paletteShift, paletteMask, startPalette, directColourMode, true, IPPU.Interlace,
            BGMode, bg, sub, depth0, depth1);
        return;
    }

	//printf ("BG%d Y=%d-%d W1:%d-%d W2:%d-%d\n", bg, GFX.StartY, GFX.EndY, PPU.Window1Left, PPU.Window1Right, PPU.Window2Left, PPU.Window2Right);

    BG.TileSize = tileSize;
    BG.BitShift = bitShift;
    BG.TileShift = tileShift;
    BG.TileAddress = PPU.BG[bg].NameBase << 1;
    BG.NameSelect = 0;
    BG.Buffer = IPPU.TileCache [Depths [BGMode][bg]];
    BG.Buffered = IPPU.TileCached [Depths [BGMode][bg]];
    BG.PaletteShift = paletteShift;
    BG.PaletteMask = paletteMask;
    BG.DirectColourMode = directColourMode;
	//BG.Depth = depth;

	//BG.DrawTileCount[bg] = 0;

    uint32 Tile;
    uint16 *SC0;
    uint16 *SC1;
    uint16 *SC2;
    uint16 *SC3;
    //uint8 depths [2] = {Z1, Z2};

    BG.StartPalette = 0;
	
    SC0 = (uint16 *) &Memory.VRAM[PPU.BG[bg].SCBase << 1];
	
    if ((PPU.BG[bg].SCSize & 1))
		SC1 = SC0 + 1024;
    else
		SC1 = SC0;
	
	if((SC1-(unsigned short*)Memory.VRAM)>0x10000)
		SC1=(uint16*)&Memory.VRAM[(((uint8*)SC1)-Memory.VRAM)%0x10000];
	
    if ((PPU.BG[bg].SCSize & 2))
		SC2 = SC1 + 1024;
    else SC2 = SC0;
	
	if(((uint8*)SC2-Memory.VRAM)>=0x10000)
		SC2-=0x08000;

    if ((PPU.BG[bg].SCSize & 1))
		SC3 = SC2 + 1024;
    else
		SC3 = SC2;
    
	if(((uint8*)SC3-Memory.VRAM)>=0x10000)
		SC3-=0x08000;

	
	
    int Lines;
    int VOffsetShift;
	
    if (tileSize == 16)
    {
		VOffsetShift = 4;
    }
    else
    {
		VOffsetShift = 3;
    }

    int endy = IPPU.Interlace ? 1 + (GFX.EndY << 1) : GFX.EndY;
	
    for (int Y = IPPU.Interlace ? LayerRender.startY[bg] << 1 : LayerRender.startY[bg]; Y <= endy; Y += Lines)
    {
		int y = IPPU.Interlace ? (Y >> 1) : Y;
		uint32 VOffset = LineData [y].BG[bg].VOffset;
		uint32 HOffset = LineData [y].BG[bg].HOffset;
		int VirtAlign = (Y + VOffset) & 7;

		// Scroll-cancellation extension is gated off in interlace mode.
		// Each logical scanline serves two screen-Y values there, 
		// so the per-screen-pixel pattern can't map to a single source row.
		bool stretchedTy = false;
		for (Lines = 1; ; Lines++)
		{
			if (Y + Lines > endy) break;
			if (!stretchedTy && Lines >= 8 - VirtAlign) break;
			uint32 nextV = LineData [y + Lines].BG[bg].VOffset;
			uint32 nextH = LineData [y + Lines].BG[bg].HOffset;
			if (HOffset != nextH) break;
			if (VOffset == nextV) {
				if (stretchedTy) break;
				continue;
			}
			if (IPPU.Interlace) break;
			if (VOffset + y != nextV + (y + Lines)) break;
			if (Lines > 1 && !stretchedTy) break;
			stretchedTy = true;
		}

		HOffset <<= 1;
		if (Y + Lines > endy)
			Lines = endy + 1 - Y;
		VirtAlign <<= 3;
		
		int ScreenLine = (VOffset + Y) >> VOffsetShift;
		int t1;
		int t2;
		if (((VOffset + Y) & 15) > 7)
		{
			t1 = 16;
			t2 = 0;
		}
		else
		{
			t1 = 0;
			t2 = 16;
		}
		uint16 *b1;
		uint16 *b2;
		
		if (ScreenLine & 0x20)
			b1 = SC2, b2 = SC3;
		else
			b1 = SC0, b2 = SC1;
		
		b1 += (ScreenLine & 0x1f) << 5;
		b2 += (ScreenLine & 0x1f) << 5;

		//int clipcount = GFX.pCurrentClip->Count [bg];
		//if (!clipcount)
		//	clipcount = 1;
		//for (int clip = 0; clip < clipcount; clip++)
			{
				uint32 Left;

			//if (!GFX.pCurrentClip->Count [bg])
				{
					Left = 0;
				}
			/*else
			{
				Left = GFX.pCurrentClip->Left [clip][bg];
				Right = GFX.pCurrentClip->Right [clip][bg];

				if (Right <= Left)
					continue;
			}*/

			uint32 HPos = (HOffset + Left * GFX.PixSize) & 0x3ff;
			
			uint32 Quot = HPos >> 3;
			
			uint16 *t;
			if (Quot > 63)
				t = b2 + ((Quot >> 1) & 0x1f);
			else
				t = b1 + (Quot >> 1);
				

			// screen coordinates of the tile.
			int sX = 0 - (HPos & 7);
			int sY = Y;
			int actualLines = Lines;
			if (IPPU.Interlace)
			{
				sY = sY >> 1;
				actualLines = (actualLines + 1) >> 1;
			}

			int tilesToDraw = sX == 0 ? 64 : 66;

			int32 fillTile = 0;
			bool haveFillTile = false;
			int fillForward = 0;
			int otherRun = 0;

			for (int tno = 0; tno < tilesToDraw; tno++, sX += 8, Quot++)
			{
				Tile = READ_2BYTES(t);

				int tpriority = (Tile & 0x2000) >> 13;
				int32 modifiedTile;

				if (tileSize == 8) {
					modifiedTile = Tile + ((Tile & H_FLIP) 
						? (1 - (Quot & 1)) 
						: (Quot & 1));
				} else {				
					if (!(Tile & (V_FLIP | H_FLIP))) {
						modifiedTile = Tile + t1 + (Quot & 1);
					} else if (Tile & H_FLIP) {
						modifiedTile = (Tile & V_FLIP)
							? Tile + t2 + 1 - (Quot & 1)
							: Tile + t1 + 1 - (Quot & 1);
					} else {
						modifiedTile = Tile + t2 + (Quot & 1);
					}
				}

				S9xDrawHiresBGFullTileHardwareInline(
					tileSize, tileShift, paletteShift, paletteMask, startPalette, directColourMode,
					variantPossible,
					tpriority, depth0, depth1,
					modifiedTile, sX, sY, VirtAlign, actualLines, stretchedTy);

				if (fillWidth)
				{
					if (tpriority == fillPrio)
					{
						for (int back = 1; back * 8 - 8 < fillWidth && back <= otherRun; back++)
						{
							int32 width = fillWidth - (back - 1) * 8;
							if (width > 8) width = 8;

							S9xDrawHiresBGFullTileHardwareInline(
								tileSize, tileShift, paletteShift, paletteMask, startPalette, directColourMode,
								variantPossible,
								fillPrio, depth0, depth1,
								modifiedTile, sX - back * 8, sY, VirtAlign, actualLines, stretchedTy,
								8 - width, 8);
						}

						fillTile = modifiedTile;
						haveFillTile = true;
						fillForward = (fillWidth + 7) >> 3;
						otherRun = 0;
					}
					else
					{
						if (fillForward > 0 && haveFillTile)
						{
							int32 width = fillWidth - otherRun * 8;
							if (width > 8) width = 8;

							S9xDrawHiresBGFullTileHardwareInline(
								tileSize, tileShift, paletteShift, paletteMask, startPalette, directColourMode,
								variantPossible,
								fillPrio, depth0, depth1,
								fillTile, sX, sY, VirtAlign, actualLines, stretchedTy,
								0, width);

							fillForward--;
						}

						otherRun++;
					}
				}
				
				t += Quot & 1;
				if (Quot == 63)
					t = b2;
				else
					if (Quot == 127)
						t = b1;
			}
		}
    }

	layerVerticesCount[bg] = GPU3DS.vertices[VBO_SCENE_TILE].count;

	if (layerVerticesCount[bg] > 0)
		S9xCommitLayerSection(false, bg, sub);
}




//-------------------------------------------------------------------
// 4-color BGs, priority 0
//-------------------------------------------------------------------

void S9xDrawHiresBackgroundHardwarePriority0Inline_4Color_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawHiresBackgroundHardwarePriority0Inline(
        8,              // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawHiresBackgroundHardwarePriority0Inline_4Color_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawHiresBackgroundHardwarePriority0Inline(
        16,             // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawHiresBackgroundHardwarePriority0Inline_Mode0_4Color_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawHiresBackgroundHardwarePriority0Inline(
        8,              // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        bg << 5,        // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawHiresBackgroundHardwarePriority0Inline_Mode0_4Color_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawHiresBackgroundHardwarePriority0Inline(
        16,             // tileSize
        4,              // tileShift
		2,				// bitShift
        2,              // paletteShift
        7,              // paletteMask
        bg << 5,        // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}


void S9xDrawHiresBackgroundHardwarePriority0Inline_4Color
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    if (BGMode != 0)
    {
        if (BGSizes [PPU.BG[bg].BGSize] == 8)
            S9xDrawHiresBackgroundHardwarePriority0Inline_4Color_8x8(
                BGMode, bg, sub, depth0, depth1);
        else
            S9xDrawHiresBackgroundHardwarePriority0Inline_4Color_16x16(
                BGMode, bg, sub, depth0, depth1);
    }
    else
    {
        if (BGSizes [PPU.BG[bg].BGSize] == 8)
            S9xDrawHiresBackgroundHardwarePriority0Inline_Mode0_4Color_8x8(
                BGMode, bg, sub, depth0, depth1);
        else
            S9xDrawHiresBackgroundHardwarePriority0Inline_Mode0_4Color_16x16(
                BGMode, bg, sub, depth0, depth1);
    }
}


//-------------------------------------------------------------------
// 16-color Hires BGs, priority 0
//-------------------------------------------------------------------

void S9xDrawHiresBackgroundHardwarePriority0Inline_16Color_8x8
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawHiresBackgroundHardwarePriority0Inline(
        8,              // tileSize
        5,              // tileShift
		4,				// bitShift
        4,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawHiresBackgroundHardwarePriority0Inline_16Color_16x16
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    S9xDrawHiresBackgroundHardwarePriority0Inline(
        16,             // tileSize
        5,              // tileShift
		4,				// bitShift
        4,              // paletteShift
        7,              // paletteMask
        0,              // startPalette
        FALSE,          // directColourMode
        BGMode, bg, sub, depth0, depth1);
}

void S9xDrawHiresBackgroundHardwarePriority0Inline_16Color
    (uint32 BGMode, uint32 bg, bool sub, int depth0, int depth1)
{
    if (BGSizes [PPU.BG[bg].BGSize] == 8)
    {
        S9xDrawHiresBackgroundHardwarePriority0Inline_16Color_8x8(
            BGMode, bg, sub, depth0, depth1);
    }
    else
    {
        S9xDrawHiresBackgroundHardwarePriority0Inline_16Color_16x16(
            BGMode, bg, sub, depth0, depth1);
    }
}




inline void __attribute__((always_inline)) S9xDrawOBJTileHardware2 (
	bool sub, int depth, 
	uint32 snesTile,
	int screenX, int screenY, uint32 textureYOffset, int height)
{
    uint32 TileAddr = BG.TileAddress + ((snesTile & 0x1ff) << 5);

	// OBJ tiles can be name-selected.
	if ((snesTile & 0x1ff) >= 256)
		TileAddr += BG.NameSelect;
	TileAddr &= 0xffff;

    uint32 TileNumber = TileAddr >> 5;
	uint32 tileAddrDiv8 = TileAddr >> 3;
    uint8 *pCache = &BG.Buffer[TileNumber << 6];

    if (!BG.Buffered [TileNumber])
    {
	    BG.Buffered[TileNumber] = S9xConvertTileTo8Bit (pCache, TileAddr);
        if (BG.Buffered [TileNumber] == BLANK_TILE)
        {
            GPU3DSExt.bgWalkBlank++;
            return;
        }

        TILE_STAMP(tileAddrDiv8, 8) = 0;
        TILE_STAMP(tileAddrDiv8, 9) = 0;
        TILE_STAMP(tileAddrDiv8, 10) = 0;
        TILE_STAMP(tileAddrDiv8, 11) = 0;
        TILE_STAMP(tileAddrDiv8, 12) = 0;
        TILE_STAMP(tileAddrDiv8, 13) = 0;
        TILE_STAMP(tileAddrDiv8, 14) = 0;
        TILE_STAMP(tileAddrDiv8, 15) = 0;
    }

    if (BG.Buffered [TileNumber] == BLANK_TILE)
	    return;

    uint8 pal = (snesTile >> 10) & 7;
    int texturePos = cache3dsGetTexturePositionFast(tileAddrDiv8, pal + 8);

	if (TILE_STAMP(tileAddrDiv8, pal + 8) != GFX.PaletteFrame[pal + 8])
    {
        texturePos = cacheGetSwapTexturePositionForAltFrameFast(tileAddrDiv8, pal + 8);
        TILE_STAMP(tileAddrDiv8, pal + 8) = GFX.PaletteFrame[pal + 8];

        uint16 *screenColors = &IPPU.ScreenColors[(pal << 4) + 128];
        cache3dsCacheSnesTileToTexturePosition(pCache, screenColors, texturePos);
    }

	// Render tile
	//
	// Remove the test for sub screen (fixed Mickey mouse transparency problem when Mickey's
	// talking to the wizard)
	//
	if (pal < 4)
		depth = depth & 0xfff;		// remove the alpha.

	// at full 512px, texels are stretched 1->2px via nearest
	int hiShift = GPU3DSExt.render2x.enabled ? 1 : 0;
	int x0 = screenX << hiShift;
	int y0 = screenY + depth;

	int x1 = x0 + (8 << hiShift);
	int y1 = y0 + height;

	int tx0 = 0;
	int ty0 = textureYOffset;
	int tx1 = tx0 + 8;
	int ty1 = ty0 + height;

	gpu3dsAddObjTileVertexes(
		x0, y0, x1, y1,
		tx0, ty0,
		tx1, ty1, (snesTile & (V_FLIP | H_FLIP)) + texturePos);
}


typedef struct 
{
	int		Height;
	int		Y;
	int		StartLine;
} SOBJList;

SOBJList OBJList[128];


//-------------------------------------------------------------------
// Draw the OBJ layers using 3D hardware.
//-------------------------------------------------------------------
void S9xDrawOBJSHardware (bool8 sub, int depth = 0, int priority = 0)
{
	// Note: We draw subscreens first, then the main screen.
	// So if the subscreen has already been drawn, and we are drawing the main screen,
	// we simply just redraw the same vertices that we have saved.
	//
	PW(const u64 pwT0 = svcGetSystemTick());
	if (layerVerticesCount[LAYER_OBJ] > 0)
	{
		S9xCommitObjLayerSection(true, sub);
		PW(s_pw.tkReuse[4] += svcGetSystemTick() - pwT0; s_pw.nReuse[4]++);

		return;
	}
	
#ifdef MK_DEBUG_RTO
	if(Settings.BGLayering) fprintf(stderr, "Entering DrawOBJS() for %d-%d\n", GFX.StartY, GFX.EndY);
#endif
	CHECK_SOUND();

	//printf ("--------------------\n");

	BG.BitShift = 4;
	BG.TileShift = 5;
	BG.TileAddress = PPU.OBJNameBase;
	BG.StartPalette = 128;
	BG.PaletteShift = 4;
	BG.PaletteMask = 7;
	BG.Buffer = IPPU.TileCache [TILE_4BIT];
	BG.Buffered = IPPU.TileCached [TILE_4BIT];
	BG.NameSelect = PPU.OBJNameSelect;
	BG.DirectColourMode = FALSE;
	BG.Depth = depth;

	GFX.PixSize = 1;

	// Wonder what is the best value for this to get the optimal performance? 
	// whole-sprite path from 4 lines up (was 16): below that every sprite
	// column became an 8x1 quad per line, 8x the vertices and tile lookups
	if (PPU.PriorityDrawFromSprite >= 0 && GFX.EndY - LayerRender.startY[LAYER_OBJ] >= 4)
	{
		//printf ("Fast OBJ draw %d\n", PPU.PriorityDrawFromSprite);
		// Clear all heights
		for (int i = 0; i < 128;)
		{
			OBJList[i++].Height = 0;
			OBJList[i++].Height = 0;
			OBJList[i++].Height = 0;
			OBJList[i++].Height = 0;
			OBJList[i++].Height = 0;
			OBJList[i++].Height = 0;
			OBJList[i++].Height = 0;
			OBJList[i++].Height = 0;
		}
		for(uint32 Y=LayerRender.startY[LAYER_OBJ]; Y<=GFX.EndY; Y++)
		{
			for (int I = GFX.OBJLines[Y].OBJCount - 1; I >= 0; I --)
			{
				int S = GFX.OBJLines[Y].OBJ[I].Sprite;
				if (S < 0) continue;

				if (OBJList[S].Height == 0)
				{
					OBJList[S].Y = Y;
					OBJList[S].StartLine = GFX.OBJLines[Y].OBJ[I].Line;
				}
				OBJList[S].Height ++;
			}
		}

		int FirstSprite = PPU.PriorityDrawFromSprite;
		int StartDrawingSprite = (FirstSprite - 1) & 0x7F;
		int S = StartDrawingSprite;
		do {
			if (OBJList[S].Height)
			{
				int Height = OBJList[S].Height;
				int Y = OBJList[S].Y;
				int StartLine = OBJList[S].StartLine;
				
				int priorityOffset = (PPU.OBJ[S].Priority + 1) * 3 * 256 + depth;
				layerUseMark(&s_layerUse, 4, PPU.OBJ[S].Priority & 3);
				s_objPalAcc |= 1u << (PPU.OBJ[S].Palette & 7);
				s_objPalCountAcc[PPU.OBJ[S].Palette & 7]++;
				bool isVFlipped = PPU.OBJ[S].VFlip;
				bool isHFlipped = PPU.OBJ[S].HFlip;
				int objWidth = GFX.OBJWidths[S];

				while (Height > 0)
				{
					int BaseTile = (((StartLine<<1) + (PPU.OBJ[S].Name&0xf0))&0xf0) | (PPU.OBJ[S].Name&0x100) | (PPU.OBJ[S].Palette << 10);
					int TileX = PPU.OBJ[S].Name & 0x0f;
					int TileLine = (StartLine&7);
					int TileInc = 1;
					int TileHeight = 8 - TileLine;
					if (isVFlipped)
					{
						TileHeight = TileLine + 1;
						TileLine = 7 - TileLine;
						BaseTile |= V_FLIP;
					}
					
					if (TileHeight > Height)
						TileHeight = Height;

					if (isHFlipped)
					{
						TileX = (TileX + (objWidth >> 3) - 1) & 0x0f;
						BaseTile |= H_FLIP;
						TileInc = -1;
					}

					int X=PPU.OBJ[S].HPos;
					X = (X == -256) ? 256 : X;

					//if (!clipcount)
					{
						// No clipping at all.
						//
						for (; X<=256 && X<PPU.OBJ[S].HPos+objWidth; X += 8)
						{
							S9xDrawOBJTileHardware2 (sub, priorityOffset, BaseTile|TileX, X, Y, TileLine, TileHeight);
							TileX=(TileX+TileInc) & 0x0f;

						}
					}
					Height -= TileHeight;
					Y += TileHeight;

					if (isVFlipped)
					{
						StartLine -= TileHeight;
						if (StartLine < 0)
							StartLine += objWidth;
					}
					else
						StartLine += TileHeight;
				}
			}

			S = (S-1) & 0x7F;
		} while (S != StartDrawingSprite);
	}
	else
	{
		int priorityDepthOffset = depth + 768; // Pre-calculate (1 * 3 * 256 + depth)

		for(uint32 Y=LayerRender.startY[LAYER_OBJ]; Y<=GFX.EndY; Y++)
		{
			const auto& objLine = GFX.OBJLines[Y];

				for (int I = objLine.OBJCount - 1; I >= 0; I --)
			{
				const auto& obj = GFX.OBJLines[Y].OBJ[I];

				int S = obj.Sprite;
				if (S < 0) continue;

				SOBJ ppuObj = PPU.OBJ[S];
				int BaseTile = (((obj.Line<<1) + (ppuObj.Name&0xf0))&0xf0) | (ppuObj.Name&0x100) | (ppuObj.Palette << 10);
				int TileX = ppuObj.Name & 0x0f;
				int TileLine = obj.Line & 7;
				bool isHFlipped = ppuObj.HFlip;
				int TileInc = isHFlipped ? -1 : 1;
				if (isHFlipped)
				{
					TileX = (TileX + (GFX.OBJWidths[S] >> 3) - 1) & 0x0f;
					BaseTile |= H_FLIP;
				}
		
				int X = (ppuObj.HPos == -256) ? 256 : ppuObj.HPos;
				int endX = X + GFX.OBJWidths[S];
				while (X <= 256 && X < endX)
				{
					S9xDrawOBJTileHardware2(sub, 
						priorityDepthOffset + ppuObj.Priority * 768, 
						BaseTile | TileX, X, Y, TileLine, 1);
		
					TileX = (TileX + TileInc) & 0x0f;
					X += 8;
				}
			}
		}
	}

	layerVerticesCount[LAYER_OBJ] = GPU3DS.vertices[VBO_SCENE_OBJ].count;
	PW(const u64 pwT1 = svcGetSystemTick(); s_pw.tkWalk[4] += pwT1 - pwT0; s_pw.nWalk[4]++; s_pw.subWalk[4] += sub ? 1 : 0; s_pw.verts[4] += layerVerticesCount[LAYER_OBJ] > 0 ? layerVerticesCount[LAYER_OBJ] : 0);

	if (layerVerticesCount[LAYER_OBJ] > 0)
		S9xCommitObjLayerSection(false, sub);
	PW(s_pw.tkCommit[4] += svcGetSystemTick() - pwT1);
}


//---------------------------------------------------------------------------
// Update one of the 256 mode 7 tiles with the latest texture.
// (uses a 256 color palette)
//---------------------------------------------------------------------------
void S9xPrepareMode7UpdateCharTile(int tileNumber)
{
	uint8 *charMap = &Memory.VRAM[1];	
	cache3dsCacheSnesTileToMode7TexturePosition( 
		&charMap[tileNumber * 128], GFX.ScreenColors, tileNumber, &IPPU.Mode7CharPaletteMask[tileNumber]); 
}


//---------------------------------------------------------------------------
// Update one of the 256 mode 7 tiles with the latest texture.
// (uses a 128 color palette)
//---------------------------------------------------------------------------
void S9xPrepareMode7ExtBGUpdateCharTile(int tileNumber)
{
	uint8 *charMap = &Memory.VRAM[1];	
	cache3dsCacheSnesTileToMode7TexturePosition( \
		&charMap[tileNumber * 128], GFX.ScreenColors128, tileNumber, &IPPU.Mode7CharPaletteMask[tileNumber]); \
}

//---------------------------------------------------------------------------
// Check to see if it is necessary to update the tile to the
// full texture.
//---------------------------------------------------------------------------

// Char-used gate: which tile numbers the tilemap references, 
// so the palette-dirty pass can skip the 16384-cell scan 
// when only off-plane chars changed (e.g. SMK static track)
void S9xPrepareMode7CheckAndMarkPaletteChangedTiles()
{
	for (int c = 0; c < 256; c++)
	{
		if (IPPU.Mode7PaletteDirtyFlag & IPPU.Mode7CharPaletteMask[c])
		{
			IPPU.Mode7CharDirtyFlag[c] = 2;

			// Always dirty, but scan now only if the char is on the map.
			// Off-map chars re-cache later via REGISTER_2118. 
			// Repeat tile 0 is drawn outside the tilemap, so force it in Mode7Repeat 3.
			bool used = IPPU.Mode7CharUsed[c] || (c == 0 && PPU.Mode7Repeat == 3);
			if (!IPPU.Mode7CharUsedValid || used)
				IPPU.Mode7CharDirtyFlagCount = 1;
		}
	}
}

static Mode7MapIndex s_m7map;   // 64 KiB, see m7map_index.h

void S9xMode7MapRelink (int pos, uint8 oldChar, uint8 newChar)
{
	if (!s_m7map.valid) return;
	s_m7map.relink (pos, oldChar, newChar);
	IPPU.Mode7CharUsed[oldChar] = s_m7map.used (oldChar);
	IPPU.Mode7CharUsed[newChar] = true;
}

void S9xMode7MapInvalidate ()
{
	s_m7map.invalidate ();
	IPPU.Mode7CharUsedValid = false;
}

static void S9xMode7MapRebuild ()
{
	s_m7map.rebuild (Memory.VRAM);
	for (int c = 0; c < 256; c++)
		IPPU.Mode7CharUsed[c] = s_m7map.used (c);
	IPPU.Mode7CharUsedValid = true;
}

// Re-cache the chars whose pixels or palette changed and mark every map
// position that shows them for the re-blit into the plane texture. Only
// chars on the map are converted; off-map dirty chars keep their flag
// and are converted when a tilemap write brings them in (REGISTER_2118
// raises Mode7CharDirtyFlagCount for a char still marked 2).
void S9xPrepareMode7CheckAndUpdateCharTiles()
{
	uint8 *charDirtyFlag = IPPU.Mode7CharDirtyFlag;

	if (!s_m7map.valid)
		S9xMode7MapRebuild ();

	const bool extbg = IPPU.Mode7EXTBGFlag != 0;
	if (extbg)
	{
		for (int i = 0; i < 128; i++)
			GFX.ScreenColors128[i] = GFX.ScreenRGB555toRGBA4[GFX.ScreenColors[i]] & 0xfffe;
		for (int i = 0; i < 128; i++)
			GFX.ScreenColors128[i + 128] = GFX.ScreenRGB555toRGBA4[GFX.ScreenColors[i]];
	}

	// Repeat tile 0 is drawn outside the tilemap, so it is cached even off-map.
	if (PPU.Mode7Repeat == 3 && charDirtyFlag[0] == 2)
	{
		if (extbg) S9xPrepareMode7ExtBGUpdateCharTile(0); else S9xPrepareMode7UpdateCharTile(0);
		charDirtyFlag[0] = 1;
		GPU3DSExt.mode7TilesModified = true;
	}

	for (int c = 0; c < 256; c++)
	{
		const uint8 flag = charDirtyFlag[c];
		if (!flag || !s_m7map.used (c)) continue;
		if (flag == 2)
		{
			if (extbg) S9xPrepareMode7ExtBGUpdateCharTile(c); else S9xPrepareMode7UpdateCharTile(c);
			charDirtyFlag[c] = 1;
		}
		s_m7map.for_each_position (c, [c](int pos) { gpu3dsSetMode7TileModified(pos, (u8) c); });
	}
}


//---------------------------------------------------------------------------
// Prepare the Mode 7 texture. This will be done only once in a single
// frame.
//---------------------------------------------------------------------------
void S9xPrepareMode7()
{
	// Bug fix: Force mode 7 tiles to update.
	//
	if ((Memory.FillRAM [0x2133] & 0x40) != IPPU.Mode7EXTBGFlag)
	{
		IPPU.Mode7EXTBGFlag = (Memory.FillRAM [0x2133] & 0x40);
		IPPU.Mode7PaletteDirtyFlag = 0xffffffff;
	}

	// Prepare the palette
	//
    if (GFX.r2130 & 1) 
    { 
		if (IPPU.DirectColourMapsNeedRebuild)
		{ 
			S9xBuildDirectColourMaps ();
			IPPU.Mode7PaletteDirtyFlag = 0xffffffff;
		} 
		GFX.ScreenColors = DirectColourMaps [0]; 
    } 
    else 
	{
		GFX.ScreenColors = IPPU.ScreenColors;
	}

	// If any of the palette colours in a palette group have changed, 
	// then we must refresh all tiles having those colours in that group.
	//
	if (IPPU.Mode7PaletteDirtyFlag)
	{
		S9xPrepareMode7CheckAndMarkPaletteChangedTiles();
		IPPU.Mode7PaletteDirtyFlag = 0;
	}

	// If any of the characters are updated due to palette changes,
	// or due to change in the bitmaps, then cache the new characters and
	// update the entire map.
	//
	if (IPPU.Mode7CharDirtyFlagCount)
	{
#ifdef PROBE_SECTION_LOG
		{ static int frames = 0, dirty = 0, used = 0, calls = 0; calls++;
		  for (int c = 0; c < 256; c++) if (IPPU.Mode7CharDirtyFlag[c] == 2) { dirty++; if (IPPU.Mode7CharUsed[c]) used++; }
		  if (++frames >= 60) { log3dsWrite("[sect] mode7 char updates per 60 frames: calls=%d dirty=%d used=%d usedValid=%d", calls, dirty, used, (int)IPPU.Mode7CharUsedValid); frames = 0; dirty = 0; used = 0; calls = 0; } }
#endif
		S9xPrepareMode7CheckAndUpdateCharTiles();

		for (int i = 0; i < 256; )
		{
			uint8 f1, f2, f3, f4;
	
			// We are loading the flags this way to force GCC
			// to re-arrange instructions to avoid the 3-cycle latency.
			//
			#define UPDATE_CHAR_FLAG \
				f1 = IPPU.Mode7CharDirtyFlag[i];   \
				f2 = IPPU.Mode7CharDirtyFlag[i+1]; \
				f3 = IPPU.Mode7CharDirtyFlag[i+2]; \
				f4 = IPPU.Mode7CharDirtyFlag[i+3]; \
				if (f1 == 1) { IPPU.Mode7CharDirtyFlag[i] = 0; }   \
				if (f2 == 1) { IPPU.Mode7CharDirtyFlag[i+1] = 0; } \
				if (f3 == 1) { IPPU.Mode7CharDirtyFlag[i+2] = 0; } \
				if (f4 == 1) { IPPU.Mode7CharDirtyFlag[i+3] = 0; } \
				i += 4; 
	
			UPDATE_CHAR_FLAG
			UPDATE_CHAR_FLAG
			UPDATE_CHAR_FLAG
			UPDATE_CHAR_FLAG
	
		}
	
		IPPU.Mode7CharDirtyFlagCount = 0;
	}
}

//---------------------------------------------------------------------------
// Draws the Mode 7 background.
//---------------------------------------------------------------------------
void S9xDrawBackgroundMode7Hardware(int bg, bool8 sub, int depth, int alphaTestActive)
{
	SGPU_ALPHA_TEST alphaTest;
	if (alphaTestActive == 0)
		alphaTest = ALPHA_TEST_NE_ZERO;
	else
		alphaTest = GFX.r2131 & 0x40 ? ALPHA_TEST_GTE_0_5 : ALPHA_TEST_GTE_1_0;
	
	// The sub screen is drawn before the main screen. When this section's
	// sub-screen pass already built the Mode 7 line vertices, redraw those
	// same vertices instead of walking every scanline again (mirrors the
	// regular-BG reuse path). Guarded by the section base count so vertices
	// from an earlier section are never reused.
	if (layerVerticesCount[bg] > m7SectionVertexBase)
	{
		S9xCommitMode7LayerSection(true, bg, sub, SNES_MODE7_FULL, alphaTest);

		return;
	}

	int hiShift = GPU3DSExt.render2x.enabled ? 1 : 0;

	for (int Y = (int)LayerRender.startY[bg]; Y <= (int)GFX.EndY; Y++)
	{
		struct SLineMatrixData *p = &LineMatrixData [Y];

		int HOffset = ((int) LineData [Y].BG[0].HOffset << M7) >> M7; 
		int VOffset = ((int) LineData [Y].BG[0].VOffset << M7) >> M7; 
	
		int CentreX = ((int) p->CentreX << M7) >> M7; 
		int CentreY = ((int) p->CentreY << M7) >> M7; 

		int Left = 0;
		int Right = 256;
		int m7Left = Left;
		int m7Right = Right;

		// Bug fix: The mode 7 flipping problem.
		//
		int yy = Y;
		if (PPU.Mode7VFlip) 
			yy = 255 - Y; 
		if (PPU.Mode7HFlip) 
		{
			m7Left = 255 - m7Left;
			m7Right = 255 - m7Right;
		}

		// Bug fix: Used the original CLIP_10_BIT_SIGNED from Snes9x
		// This fixes the intro for Super Chase HQ.
		yy = yy + CLIP_10_BIT_SIGNED(VOffset - CentreY);
		int xx0 = m7Left + CLIP_10_BIT_SIGNED(HOffset - CentreX);
		int xx1 = m7Right + CLIP_10_BIT_SIGNED(HOffset - CentreX);

		int BB = p->MatrixB * yy + (CentreX << 8); 
		int DD = p->MatrixD * yy + (CentreY << 8); 

		int AA0 = p->MatrixA * xx0; 
		int CC0 = p->MatrixC * xx0; 
		int AA1 = p->MatrixA * xx1; 
		int CC1 = p->MatrixC * xx1;
		
    	float tx0 = (float)(AA0 + BB) * INV_M7_SCALE;
		float ty0 = (float)(CC0 + DD) * INV_M7_SCALE;
		float tx1 = (float)(AA1 + BB) * INV_M7_SCALE;
		float ty1 = (float)(CC1 + DD) * INV_M7_SCALE;

		// using -16384 for the geometry shader to detect mode 7
		m7QueueLine(Left << hiShift, Y+depth, Right << hiShift, tx0, ty0, tx1, ty1);
	}

	m7FlushLines();
	layerVerticesCount[bg] = GPU3DS.vertices[VBO_SCENE_MODE7_LINE].count;

	if (layerVerticesCount[bg] > 0)
		S9xCommitMode7LayerSection(false, bg, sub, SNES_MODE7_FULL, alphaTest);
}

//---------------------------------------------------------------------------
// Draws the Mode 7 background (with repeat tile0)
//---------------------------------------------------------------------------
void S9xDrawBackgroundMode7HardwareRepeatTile0(int bg, bool8 sub, int depth)
{
	bool verticesUpdated = false;
	int hiShift = GPU3DSExt.render2x.enabled ? 1 : 0;
	
	for (int Y = (int)LayerRender.startY[bg]; Y <= (int)GFX.EndY; Y++)
	{
		struct SLineMatrixData *p = &LineMatrixData [Y];

		int HOffset = ((int) LineData [Y].BG[0].HOffset << M7) >> M7; 
		int VOffset = ((int) LineData [Y].BG[0].VOffset << M7) >> M7; 
	
		int CentreX = ((int) p->CentreX << M7) >> M7; 
		int CentreY = ((int) p->CentreY << M7) >> M7; 
		
		uint32 Left = 0;
		uint32 Right = 256;
 
		int yy = Y;

		// Bug fix: Used the original CLIP_10_BIT_SIGNED from Snes9x
		// This fixes the intro for Super Chase HQ.
		yy = yy + CLIP_10_BIT_SIGNED(VOffset - CentreY);
		int xx0 = Left + CLIP_10_BIT_SIGNED(HOffset - CentreX);
		int xx1 = Right + CLIP_10_BIT_SIGNED(HOffset - CentreX);

		int BB = p->MatrixB * yy + (CentreX << 8); 
		int DD = p->MatrixD * yy + (CentreY << 8); 

		int AA0 = p->MatrixA * xx0; 
		int CC0 = p->MatrixC * xx0; 
		int AA1 = p->MatrixA * xx1; 
		int CC1 = p->MatrixC * xx1;

    	float tx0 = (float)(AA0 + BB) * INV_M7_SCALE;
		float ty0 = (float)(CC0 + DD) * INV_M7_SCALE;
		float tx1 = (float)(AA1 + BB) * INV_M7_SCALE;
		float ty1 = (float)(CC1 + DD) * INV_M7_SCALE;

		// This is used for repeating tile 0.
		// So the texture is completely within the 0-1024 boundary,
		// the tile 0 will not show up anyway, so we will skip drawing 
		// tile 0.
		//
		bool withinTexture = true;
		if (tx0 < 0 || tx0 > 1024) withinTexture = false;
		else if (ty0 < 0 || ty0 > 1024) withinTexture = false;
		else if (tx1 < 0 || tx1 > 1024) withinTexture = false;
		else if (ty1 < 0 || ty1 > 1024) withinTexture = false;

		if (!withinTexture)
		{
			// using -16384 for the geometry shader to detect mode 7
			m7QueueLine(Left << hiShift, Y+depth, Right << hiShift, tx0, ty0, tx1, ty1);

			verticesUpdated = true;
		}
	}

	// the queued rows must land in THIS section: flush before the commit
	// (flushing after it handed the sky/outside strip to the next draw -
	// the "missing layer" in Super Mario Kart's split screen on hardware)
	m7FlushLines();
	if (verticesUpdated)
		S9xCommitMode7LayerSection(false, bg, sub, SNES_MODE7_TILE_0, ALPHA_TEST_NE_ZERO);
}


//---------------------------------------------------------------------------
// Renders the screen from GFX.StartY to GFX.EndY
//---------------------------------------------------------------------------

void S9xRenderScreenHardware (bool8 sub)
{
	GFX.pCurrentClip = &IPPU.Clip[sub ? 1 : 0];

	bool8 bgEnabled[5];
	
	int bgAlpha[6]; // including backdrop alpha
	bool isMode5or6 = PPU.BGMode == 5 || PPU.BGMode == 6;

    if (!isMode5or6 && !GFX.Pseudo) {
        int alpha = (GFX.r2131 & 0x40) ? ALPHA_0_5 : ALPHA_1_0;
        
        for (int i = 0; i < 6; i++) {
            bgAlpha[i] = SUB_OR_ADD(i) ? alpha : ALPHA_ZERO;
        }
    } else {
        for (int i = 0; i < 6; i++) {
            bgAlpha[i] = ALPHA_0_5;
        }
    }
	
    if (!sub) {
        for (int i = 0; i < 5; i++) {
			// also set bgEnabled[i] to false if the previous subscreen call resulted in zero tiles
            bgEnabled[i] = ON_MAIN(i) && layerVerticesCount[i] != 0 && settings3DS.LayerEnabled[i];
        }
    } else {
        if (!isMode5or6) {
            for (int i = 0; i < 5; i++) {
                bgEnabled[i] = (GFX.Pseudo ? ON_SUB_PSEUDO(i) : ON_SUB(i)) && settings3DS.LayerEnabled[i];
            }
        } else {
            for (int i = 0; i < 5; i++) {
                bgEnabled[i] = ON_SUB_HIRES(i) && settings3DS.LayerEnabled[i];
            }
        }
    }

	#define DRAW_4COLOR_BG_INLINE(bg, p, d0, d1) \
		if (bgEnabled[bg] && LayerRender.shouldRenderThisSegment[bg]) \
		{ GPU3DS.stereoPrioZBoundary[bg] = ((d0) + (d1)) * 0.5f / 32.0f; s_layerUseBg = bg; \
		  GPU3DS.stereoBgPlane[(bg) * 2] = (d0); GPU3DS.stereoBgPlane[(bg) * 2 + 1] = (d1); \
			S9xDrawBackgroundHardwarePriority0Inline_4Color (PPU.BGMode, bg, sub, d0 * 256 + bgAlpha[bg], d1 * 256 + bgAlpha[bg]); } \

	#define DRAW_16COLOR_BG_INLINE(bg, p, d0, d1) \
		if (bgEnabled[bg] && LayerRender.shouldRenderThisSegment[bg]) \
		{ GPU3DS.stereoPrioZBoundary[bg] = ((d0) + (d1)) * 0.5f / 32.0f; s_layerUseBg = bg; \
		  GPU3DS.stereoBgPlane[(bg) * 2] = (d0); GPU3DS.stereoBgPlane[(bg) * 2 + 1] = (d1); \
			S9xDrawBackgroundHardwarePriority0Inline_16Color (PPU.BGMode, bg, sub, d0 * 256 + bgAlpha[bg], d1 * 256 + bgAlpha[bg]); } \

	#define DRAW_256COLOR_BG_INLINE(bg, p, d0, d1) \
		if (bgEnabled[bg] && LayerRender.shouldRenderThisSegment[bg]) \
		{ GPU3DS.stereoPrioZBoundary[bg] = ((d0) + (d1)) * 0.5f / 32.0f; s_layerUseBg = bg; \
		  GPU3DS.stereoBgPlane[(bg) * 2] = (d0); GPU3DS.stereoBgPlane[(bg) * 2 + 1] = (d1); \
			S9xDrawBackgroundHardwarePriority0Inline_256Color (PPU.BGMode, bg, sub, d0 * 256 + bgAlpha[bg], d1 * 256 + bgAlpha[bg]); } \

	#define DRAW_4COLOR_OFFSET_BG_INLINE(bg, p, d0, d1) \
		if (bgEnabled[bg] && LayerRender.shouldRenderThisSegment[bg]) \
		{ GPU3DS.stereoPrioZBoundary[bg] = ((d0) + (d1)) * 0.5f / 32.0f; s_layerUseBg = bg; \
		  GPU3DS.stereoBgPlane[(bg) * 2] = (d0); GPU3DS.stereoBgPlane[(bg) * 2 + 1] = (d1); \
			S9xDrawOffsetBackgroundHardwarePriority0Inline_4Color (PPU.BGMode, bg, sub, d0 * 256 + bgAlpha[bg], d1 * 256 + bgAlpha[bg]); } \

	#define DRAW_16COLOR_OFFSET_BG_INLINE(bg, p, d0, d1) \
		if (bgEnabled[bg] && LayerRender.shouldRenderThisSegment[bg]) \
		{ GPU3DS.stereoPrioZBoundary[bg] = ((d0) + (d1)) * 0.5f / 32.0f; s_layerUseBg = bg; \
		  GPU3DS.stereoBgPlane[(bg) * 2] = (d0); GPU3DS.stereoBgPlane[(bg) * 2 + 1] = (d1); \
			S9xDrawOffsetBackgroundHardwarePriority0Inline_16Color (PPU.BGMode, bg, sub, d0 * 256 + bgAlpha[bg], d1 * 256 + bgAlpha[bg]); } \

	#define DRAW_256COLOR_OFFSET_BG_INLINE(bg, p, d0, d1) \
		if (bgEnabled[bg] && LayerRender.shouldRenderThisSegment[bg]) \
		{ GPU3DS.stereoPrioZBoundary[bg] = ((d0) + (d1)) * 0.5f / 32.0f; s_layerUseBg = bg; \
		  GPU3DS.stereoBgPlane[(bg) * 2] = (d0); GPU3DS.stereoBgPlane[(bg) * 2 + 1] = (d1); \
			S9xDrawOffsetBackgroundHardwarePriority0Inline_256Color (PPU.BGMode, bg, sub, d0 * 256 + bgAlpha[bg], d1 * 256 + bgAlpha[bg]); } \

	#define DRAW_4COLOR_HIRES_BG_INLINE(bg, p, d0, d1) \
		if (bgEnabled[bg] && LayerRender.shouldRenderThisSegment[bg]) \
		{ GPU3DS.stereoPrioZBoundary[bg] = ((d0) + (d1)) * 0.5f / 32.0f; s_layerUseBg = bg; \
		  GPU3DS.stereoBgPlane[(bg) * 2] = (d0); GPU3DS.stereoBgPlane[(bg) * 2 + 1] = (d1); \
			S9xDrawHiresBackgroundHardwarePriority0Inline_4Color (PPU.BGMode, bg, sub, d0 * 256 + bgAlpha[bg], d1 * 256 + bgAlpha[bg]); } \

	#define DRAW_16COLOR_HIRES_BG_INLINE(bg, p, d0, d1) \
		if (bgEnabled[bg] && LayerRender.shouldRenderThisSegment[bg]) \
		{ GPU3DS.stereoPrioZBoundary[bg] = ((d0) + (d1)) * 0.5f / 32.0f; s_layerUseBg = bg; \
		  GPU3DS.stereoBgPlane[(bg) * 2] = (d0); GPU3DS.stereoBgPlane[(bg) * 2 + 1] = (d1); \
			S9xDrawHiresBackgroundHardwarePriority0Inline_16Color (PPU.BGMode, bg, sub, d0 * 256 + bgAlpha[bg], d1 * 256 + bgAlpha[bg]); } \

	if (settings3DS.LayerEnabled[LAYER_BACKDROP])
		S9xUpdateBackdropSections(!isMode5or6 && sub, sub, bgAlpha[LAYER_BACKDROP]);
	renderState.textureEnv = TEX_ENV_REPLACE_TEXTURE0_COLOR_ALPHA;

	if (bgEnabled[LAYER_OBJ] && LayerRender.shouldRenderThisSegment[LAYER_OBJ]) {
		S9xDrawOBJSHardware(sub, bgAlpha[LAYER_OBJ], 0);
	}

    switch (PPU.BGMode) {
        case 0:
			DRAW_4COLOR_BG_INLINE(0, 0, 8, 11);
			DRAW_4COLOR_BG_INLINE(1, 0, 7, 10);
			DRAW_4COLOR_BG_INLINE(2, 0, 2, 5);
			DRAW_4COLOR_BG_INLINE(3, 0, 1, 4);

            break;
		case 1:
			DRAW_16COLOR_BG_INLINE(0, 0, 8, 11);
			DRAW_16COLOR_BG_INLINE(1, 0, 7, 10);
			DRAW_4COLOR_BG_INLINE(2, 0, 2, (PPU.BG3Priority ? 13 : 5));

			break;
        case 2:
			DRAW_16COLOR_OFFSET_BG_INLINE(0, 0, 5, 11);
			DRAW_16COLOR_OFFSET_BG_INLINE(1, 0, 2, 8);
            break;
        case 3:
			DRAW_256COLOR_BG_INLINE(0, 0, 5, 11);
			DRAW_16COLOR_BG_INLINE(1, 0, 2, 8);
            break;
        case 4:
			DRAW_256COLOR_OFFSET_BG_INLINE(0, 0, 5, 11);
			DRAW_4COLOR_OFFSET_BG_INLINE(1, 0, 2, 8);
            break;
        case 5:
		{
			bool hiresMosaicActive = MOSAIC_GATE_HIRES(0) || MOSAIC_GATE_HIRES(1);

			// renderState.textureOffset = 1 interleaves main/sub into a 512->256 box downsample;
			// at full 512px it instead samples into the next tile (black striping),
			// so we disable it for render2x.enabled too.
			renderState.textureOffset = (!sub && !hiresMosaicActive && !GPU3DSExt.render2x.enabled)
				? SGPU_STATE_ENABLED
				: SGPU_STATE_DISABLED;
			DRAW_16COLOR_HIRES_BG_INLINE(0, 0, 5, 11);
			DRAW_4COLOR_HIRES_BG_INLINE(1, 0, 2, 8);
            break;
		}
        case 6:
			renderState.textureOffset = sub ? SGPU_STATE_DISABLED : SGPU_STATE_ENABLED;
			DRAW_16COLOR_OFFSET_BG_INLINE(0, 0, 5, 11);
            break;

        case 7:
			#define DRAW_M7BG(bg, d, alphaTestActive, tile0) \
				if (bgEnabled[bg] && LayerRender.shouldRenderThisSegment[bg]) \
				{ \
					int depth = bgAlpha[bg] + d*256; \
					layerUseMark(&s_layerUse, bg, (d) >= 8 ? 1 : 0); \
					/* the tile macros set the BG's priority boundary every frame; the */ \
					/* Mode 7 draws never did, so the EXTBG's high pass (BG2, depth 8) */ \
					/* landed in tier 0 and answered to the BG2 Prio 0 gauge (Jorge). */ \
					/* BG2: boundary between its two passes (2 and 8); BG1: parked.  */ \
					GPU3DS.stereoPrioZBoundary[bg] = (bg == 1) ? ((2 + 8) * 0.5f / 32.0f) : STEREO_TIER_PARKED; \
					GPU3DS.stereoBgPlane[(bg) * 2 + ((d) >= 8 ? 1 : 0)] = (d); \
					if (tile0) \
						S9xDrawBackgroundMode7HardwareRepeatTile0(bg, sub, depth); \
					S9xDrawBackgroundMode7Hardware(bg, sub, depth, alphaTestActive); \
				} \

			bool isTile0 = PPU.Mode7Repeat == 3;
            if (IPPU.Mode7EXTBGFlag) {
                // BG2's low pass is BG1's pixels under BG1: skipped when
                // BG1 covers it (3dsmode7persp.h) - one plane fill less
                bool lowRedundant = mode7ExtbgLowPassRedundant(
                    bgEnabled[0], LayerRender.shouldRenderThisSegment[0], bgEnabled[1],
                    S9xComputeAndEnableStencilFunction(0, sub), S9xComputeAndEnableStencilFunction(1, sub));
                static bool s_extbgLogged = false;
                if (!s_extbgLogged) {
                    s_extbgLogged = true;
                    log3dsWrite("[m7] extbg: BG2 low pass %s (bg1=%d seg1=%d bg2=%d st1=%u st2=%u sub=%d)",
                        lowRedundant ? "skipped (covered by BG1)" : "drawn",
                        bgEnabled[0] ? 1 : 0, LayerRender.shouldRenderThisSegment[0] ? 1 : 0, bgEnabled[1] ? 1 : 0,
                        (unsigned)S9xComputeAndEnableStencilFunction(0, sub), (unsigned)S9xComputeAndEnableStencilFunction(1, sub), sub ? 1 : 0);
                }
                if (!lowRedundant) {
                    DRAW_M7BG(1, 2, 0, isTile0);
                }
                DRAW_M7BG(1, 8, 1, isTile0);
            }

			DRAW_M7BG(0, 5, 0, isTile0);
        
			break;
    }
}

// ********************************************************************************************

//-----------------------------------------------------------
// Update and commit color math sections
// minor performance improvement by merging sections with same value and render state to reduce draw calls
//-----------------------------------------------------------

// Clip to main screen to black before color math
inline void S9xUpdateClipToBlackSections() {
	if ((GFX.r2130 & 0xc0) == 0) 
		return;

	u32 stencilValue = S9xComputeAndEnableStencilFunction(LAYER_BACKDROP, 0);

	if (!IPPU.WindowingEnabled && stencilValue == STENCIL_TEST_ENABLED_WINDOWING_DISABLED)
		return;

	DrawableSectionRenderState state;
	DrawableSectionValue value;

	value.color = 0xff;
	value.v2 = stencilValue;
	
	state.alphaBlending = ALPHA_BLENDING_KEEP_DEST_ALPHA;
	state.textureEnv = TEX_ENV_REPLACE_COLOR;
		
	VERTICAL_SECTION_ID id = VS_CLIP_TO_BLACK;
	u16 count = drawableSectionCount[id];
	
	DrawableVerticalSection *prevSection = count > 0
		? &drawableVerticalSections[id][count - 1]
		: NULL;

	bool extendSection = prevSection && prevSection->value.v2 == stencilValue;

	if (extendSection) 
		prevSection->endY = GFX.EndY;
	else
		S9xAddVerticalSection(id, drawableSectionCount[id]++, GFX.StartY, GFX.EndY, value, state);
}

inline void S9xUpdateColorMathSections()
{
	if ((GFX.r2130 & 0x30) == 0x30 && PPU.BGMode != 5 && PPU.BGMode != 6 && !GFX.Pseudo)
		return;

	u32 stencilValue = S9xComputeAndEnableStencilFunction(LAYER_BACKDROP, 1);

	if (!IPPU.WindowingEnabled && stencilValue == STENCIL_TEST_ENABLED_WINDOWING_DISABLED)
		return;

	bool modeHiRes = PPU.BGMode == 5 || PPU.BGMode == 6 || GFX.Pseudo;
	bool modeSub = (GFX.r2130 & 2) && (ANYTHING_ON_SUB || ADD_OR_SUB_ON_ANYTHING);
	int fixedColorFrom = 0;

	DrawableSectionValue value;
	DrawableSectionRenderState state;

	value.v2 = stencilValue;

	if (modeHiRes || modeSub)
	{
		state.textureEnv = TEX_ENV_REPLACE_TEXTURE0;
		value.color = 0;
	}
	else
	{
		// Check if any fixed color section has actual color math
		bool colorMathEnabled = false;
		for (int i = fixedColorFrom; i < IPPU.FixedColorSections.Count; i++)
		{
			u32 color = IPPU.FixedColorSections.Section[i].Value;

			if (color != 0xff) {
				colorMathEnabled = true;
				fixedColorFrom = i;
				value.color = color;
				break;
			}
		}
		if (!colorMathEnabled)
			return;

		state.textureEnv = TEX_ENV_REPLACE_COLOR;
	}
	
	// set blending mode
	//
	// For hi-res modes, we will always do add / 2 blending
	// NOTE: This is not the SNES doing any blending, but
	// we are actually emulating the TV doing the blending 
	// of both main/sub screens!
	if (modeHiRes)
		state.alphaBlending = ALPHA_BLENDING_ADD_DIV2;
	else if (GFX.r2131 & 0x80) 
	{
		// We have to render the subscreen as long either of the
		// 212D and 2131 registers are set for any BGs.
		// This fixes Zelda's prologue's where the room is supposed to
		// be dark.
		if (GFX.r2131 & 0x40)
			state.alphaBlending = ALPHA_BLENDING_SUB_DIV2;
		else
			state.alphaBlending = ALPHA_BLENDING_SUB;
	} 
	else 
	{
		if (GFX.r2131 & 0x40)
			state.alphaBlending = ALPHA_BLENDING_ADD_DIV2;			
		else
			state.alphaBlending = ALPHA_BLENDING_ADD;
	}

	VERTICAL_SECTION_ID id = VS_COLOR_MATH;
	u16 count = drawableSectionCount[id];

	DrawableVerticalSection *prevSection = count > 0
		? &drawableVerticalSections[id][count - 1]
		: NULL;

	bool extendSection = prevSection 
		&& prevSection->value.packed == value.packed 
		&& prevSection->state.packed == state.packed;
			
	// hires/sub color math
	if (state.textureEnv == TEX_ENV_REPLACE_TEXTURE0) {

		if (extendSection)
			prevSection->endY = GFX.EndY;
		else
			S9xAddVerticalSection(id, drawableSectionCount[id]++, GFX.StartY, GFX.EndY, value, state);
	}
	else
	{
		for (int i = fixedColorFrom; i < IPPU.FixedColorSections.Count; i++)
		{
			VerticalSection *section = &IPPU.FixedColorSections.Section[i];

			uint32 color = section->Value;

			if (color == 0xff) {
				extendSection = false;
				prevSection = NULL;

				continue;
			}

			// we only need to compare color value for upcoming sections
			if (i != fixedColorFrom) {
				extendSection = prevSection != NULL && color == prevSection->value.color;
			}

			if (extendSection) {
				prevSection->endY = section->EndY;
			} else {
				value.color = color;
				S9xAddVerticalSection(id, drawableSectionCount[id]++, section->StartY, section->EndY, value, state);
				prevSection = &drawableVerticalSections[id][drawableSectionCount[id] - 1];				
			}
		}
	}
}

void S9xCommitClipToBlackAndColorMathSections() {
	u32 batchStencilTest;
	SGPU_ALPHA_BLENDINGMODE batchAlphaBlending;
	int renderWidth = GPU3DSExt.renderWidth;

	for (int i = VS_CLIP_TO_BLACK; i <= VS_COLOR_MATH; i++) {
		if (!drawableSectionCount[i])
			continue;
		
		renderState.alphaTest = i == VS_CLIP_TO_BLACK ? ALPHA_TEST_DISABLED : ALPHA_TEST_NE_ZERO;

		for (int j = 0; j < drawableSectionCount[i]; j++) {
			DrawableVerticalSection *section = &drawableVerticalSections[i][j];

			renderState.textureEnv = (SGPU_TEX_ENV)section->state.textureEnv;
			
			// hires/sub color math
			if (renderState.textureEnv == TEX_ENV_REPLACE_TEXTURE0) {
				gpu3dsAddTileVertexes(0, section->startY, renderWidth, section->endY + 1,
					0, section->startY, renderWidth, section->endY + 1, 0);

				renderState.textureBind = SNES_SUB;
				renderState.stencilTest = section->value.v2;
				renderState.alphaBlending = (SGPU_ALPHA_BLENDINGMODE)section->state.alphaBlending;
				gpu3dsCommitLayerSection(VBO_SCENE_TILE, LAYER_COLOR_MATH, &renderState);
			}
			else
			{				
				// Batching for VS_CLIP_TO_BLACK is redundant but harmless since S9xUpdateClipToBlackLayerSections()
				// already ensures minimal sections. Kept for code uniformity.
				// for VS_COLOR_MATH we still can batch sections with different color but same render state properties
				bool startBatching = j == 0 || section->value.v2 != batchStencilTest 
					|| section->state.alphaBlending != batchAlphaBlending;

				if (startBatching) {
					// commit previous batch
					if (j != 0) {
						renderState.stencilTest = batchStencilTest;
						renderState.alphaBlending = batchAlphaBlending;
						gpu3dsCommitLayerSection(VBO_SCENE_RECT, LAYER_COLOR_MATH, &renderState);
					}
					
					// start new batch
					batchStencilTest = section->value.v2;
					batchAlphaBlending = (SGPU_ALPHA_BLENDINGMODE)section->state.alphaBlending;
				}
			
				gpu3dsAddRectangleVertexes(0, section->startY, GPU3DSExt.renderWidth, section->endY + 1, section->value.color);

				// commit last batch
				bool isLastBatch = j >= drawableSectionCount[i] - 1
					|| drawableVerticalSections[i][j + 1].state.textureEnv == TEX_ENV_REPLACE_TEXTURE0;
				
				if (isLastBatch) {
					renderState.stencilTest = batchStencilTest;
					renderState.alphaBlending = batchAlphaBlending;

					gpu3dsCommitLayerSection(VBO_SCENE_RECT, LAYER_COLOR_MATH, &renderState);
				}
			}
		}

		drawableSectionCount[i] = 0;
	}
}

//-----------------------------------------------------------
// Render brightness / forced blanking.
// Improves performance slightly.
//-----------------------------------------------------------
void S9xCommitBrightnessSection(VerticalSections *verticalSections)
{
	if (!verticalSections->Count || !settings3DS.LayerEnabled[LAYER_BRIGHTNESS])
		return;
	
	bool hasVertexes = false;
	for (int i = 0; i < verticalSections->Count; i++)
	{
		if (verticalSections->Section[i].Value == 0xF)
			continue;

		int32 alpha = 0xF - verticalSections->Section[i].Value;
		alpha |= alpha << 4;

		gpu3dsAddRectangleVertexes(
			0, verticalSections->Section[i].StartY,
			GPU3DSExt.renderWidth, verticalSections->Section[i].EndY + 1, alpha);
		hasVertexes = true;
	}

	if (hasVertexes) {
		renderState.alphaBlending = ALPHA_BLENDING_ENABLED;
		gpu3dsCommitLayerSection(VBO_SCENE_RECT, LAYER_BRIGHTNESS, &renderState);
	}
}

//-----------------------------------------------------------
// Draws the windows on the stencils.
//-----------------------------------------------------------
void S9xCommitWindowLRSection(VerticalSections *verticalSections)
{
	GPU3DSExt.winSecCount = 0;   // the window cull (occlusion_cull.h) sees only what is drawn below
	GPU3DSExt.winSecGen++;
	if (!verticalSections->Count) 
		return;

	int stencilEndX[10];
	int stencilMask[10];

	bool windowingEverEnabled = false;
	int hiShift = GPU3DSExt.render2x.enabled ? 1 : 0;
	
	for (int i = 0; i < verticalSections->Count; i++)
	{
		int startY = verticalSections->Section[i].StartY;

		if (!WindowingEnabled[startY])
			continue;

		WindowingEnabled[startY] = false;
		windowingEverEnabled = true;

		int endY = verticalSections->Section[i].EndY;

		int w1Left = verticalSections->Section[i].V1;
		int w1Right = verticalSections->Section[i].V2;
		int w2Left = verticalSections->Section[i].V3;
		int w2Right = verticalSections->Section[i].V4;

		ComputeClipWindowsForStenciling (w1Left, w1Right, w2Left, w2Right, stencilEndX, stencilMask);

		if (GPU3DSExt.winSecCount >= 0) {
			if (GPU3DSExt.winSecCount < 64) {
				OcclWindow *ow = &GPU3DSExt.winSec[GPU3DSExt.winSecCount++];
				ow->startY = startY; ow->endY = endY;
				ow->w1L = w1Left; ow->w1R = w1Right; ow->w2L = w2Left; ow->w2R = w2Right;
			} else {
				GPU3DSExt.winSecCount = -1;
			}
		}

		int startX = 0;
		for (int s = 0; s < 10; s++)
		{
			int endX = stencilEndX[s];
			int mask = stencilMask[s];
			gpu3dsAddRectangleVertexes(startX << hiShift, startY, endX << hiShift, endY + 1, (mask << 29));

			startX = endX;
			if (startX >= 256)
				break;
		}
	}

	if (windowingEverEnabled)
		gpu3dsCommitLayerSection(VBO_SCENE_RECT, LAYER_WINDOW_LR, &renderState);
}

// Checks if the current scanline range (GFX.StartY..GFX.EndY) is fully or partially covered by brightness=0 sections
// Returns false if the entire range is black (skip rendering)
// Trims GFX.StartY/EndY if black sections cover only the leading or trailing edge
bool S9xTrimBlackScanlines(VerticalSections *brightnessSections)
{
	for (int i = 0; i < brightnessSections->Count; i++)
	{
		VerticalSection *section = &brightnessSections->Section[i];

		if (section->Value != 0)
			continue;
		if (section->EndY < (int16)GFX.StartY)
			continue;
		if (section->StartY > (int16)GFX.EndY)
			break;

		// full coverage → skip entire section
		if (section->StartY <= (int16)GFX.StartY && section->EndY >= (int16)GFX.EndY)
			return false;

		// trim leading black scanlines
		if (section->StartY <= (int16)GFX.StartY)
			GFX.StartY = section->EndY + 1;
		// trim trailing black scanlines
		else if (section->EndY >= (int16)GFX.EndY)
			GFX.EndY = section->StartY - 1;

		// gap in the middle: don't optimize, just render all
		break;
	}

	return true;
}


// Computes the conservative static palette-16 footprint for a BG:
// all windows the BG's dispatch params can address.
static uint16 S9xComputeBgPalette16UsedMask(int bg)
{
    int paletteShift;
    int paletteMask = 7;
    int startPalette = 0;
    bool directColour = false;

    switch (PPU.BGMode)
    {
        case 0:
            paletteShift = 2;
            startPalette = bg << 5;
            break;
        case 1:
            if (bg == 2) { paletteShift = 2; }
            else if (bg < 2) { paletteShift = 4; }
            else return 0;
            break;
        case 2:
            if (bg < 2) { paletteShift = 4; }
            else return 0;
            break;
        case 3:
            if (bg == 0) {
                paletteShift = 0;
                directColour = (GFX.r2130 & 1) != 0;
            } else if (bg == 1) {
                paletteShift = 4;
            } else return 0;
            break;
        case 4:
            if (bg == 0) {
                paletteShift = 0;
                directColour = (GFX.r2130 & 1) != 0;
            } else if (bg == 1) {
                paletteShift = 2;
            } else return 0;
            break;
        case 5:
            if (bg == 0) { paletteShift = 4; }
            else if (bg == 1) { paletteShift = 2; }
            else return 0;
            break;
        case 6:
            if (bg == 0) { paletteShift = 4; }
            else return 0;
            break;
        case 7:
        default:
            // Mode 7 / unknown: conservative — always render.
            return 0xFFFFu;
    }

    if (directColour || paletteShift == 0)
        return 0xFFFFu;

    uint16 mask = 0;
    if (paletteShift == 4)
    {
        const int base = (startPalette >> 4) & 0xF;
        for (int p = 0; p <= paletteMask; p++)
            mask |= (uint16)(1u << ((base + p) & 0xF));
    }
    else // paletteShift == 2
    {
        for (int p = 0; p <= paletteMask; p++)
            mask |= (uint16)(1u << (((startPalette + (p << 2)) >> 4) & 0xF));
    }
    return mask;
}


//-----------------------------------------------------------
// Updates the screen using the 3D hardware.
//-----------------------------------------------------------

#ifdef PROBE_DMA_PERF
uint32 g_probeRenderCalls[3];   // 0 = all S9xUpdateScreenHardware, 1 = with an empty section, 2 = entered from the deferred drain
#endif
void S9xFlushDeferredLayers ()
{
    if (layer_any_deferred(LayerRender.startY, (uint32)IPPU.CurrentLine)) {
#ifdef PROBE_DMA_PERF
        g_probeRenderCalls[2]++;
#endif
        S9xUpdateScreenHardware();
    }
}

void S9xUpdateScreenHardware ()
{	
	t3dsStartTimer(TIMER_S9X_UPDATE_SCREEN);
	const u64 ppuTick0 = svcGetSystemTick();
	// `last` and `on` serve the sampled core profile (core_profile.h): the
	// call's time in four parts, cut at CORE_PPU_MARK; what follows the last
	// mark, or the whole call when nothing is rendered, is the tail
	struct PpuTicks {
		u64 t0, last; bool on;
		~PpuTicks() {
			const u64 t = svcGetSystemTick();
			GPU3DSExt.ppuTicks += t - t0;
#ifdef PROBE_CORE
			g_probeCore.ppuTicks += t - t0;
#endif
			if (on) core_profile_add(&g_coreProf, CORE_PH_PPU_TAIL, t - last);
		}
	} ppuTicks{ ppuTick0, ppuTick0, g_coreProf.on };
#define CORE_PPU_MARK(ph) do { if (ppuTicks.on) { const u64 t_ = svcGetSystemTick(); core_profile_add(&g_coreProf, ph, t_ - ppuTicks.last); ppuTicks.last = t_; g_coreProf.curReads++; } } while (0)

    GFX.S = GFX.Screen;
    GFX.r2131 = Memory.FillRAM [0x2131];
    GFX.r212c = Memory.FillRAM [0x212c];
    GFX.r212d = Memory.FillRAM [0x212d];
    GFX.r2130 = Memory.FillRAM [0x2130];
	
    GFX.Pseudo = (Memory.FillRAM [0x2133] & 8);

	GPU3DSExt.renderWidth = GPU3DSExt.render2x.enabled ? 512 : 256;

	GFX.StartY = IPPU.PreviousLine;
	GFX.EndY = IPPU.CurrentLine - 1;
	IPPU.PreviousLine = IPPU.CurrentLine;
#ifdef PROBE_SECTION_LOG
	extern int g_probeFlushAddr; extern int g_probeFrames;
	const int probeReason = CPU.InDMA ? (IPPU.InHDMA ? 0x3000 : (g_probeFlushAddr == 0x1000 || g_probeFlushAddr == 0x2104 || g_probeFlushAddr == 0x2122 ? g_probeFlushAddr : 0x2000)) : g_probeFlushAddr;
	const int probeSubReason = g_probeFlushAddr;
	const uint32 probeS = GFX.StartY, probeE = GFX.EndY;
	u64 probeT0 = svcGetSystemTick();
	struct ProbeEnd { int r, sr; uint32 s, e; u64 t0; ~ProbeEnd() {
		u64 dt = svcGetSystemTick() - t0;
		static uint32 cnt[64]; static u64 tk[64]; static int keys[64]; static int nk = 0; static int frames = 0; static int lastFrame = -1;
		int key = (r << 16) | sr; int k = 0; for (; k < nk; k++) if (keys[k] == key) break;
		if (k == nk && nk < 64) { keys[nk++] = key; }
		if (k < 64) { cnt[k]++; tk[k] += dt; }
		if (g_probeFrames >= 300 && g_probeFrames < 303)
			log3dsWrite("[sect] frame=%d lines %u-%u reason=%04X reg=%04X us=%llu", g_probeFrames, (unsigned)s, (unsigned)e, r, sr, (unsigned long long)(dt * 1000000 / SYSCLOCK_ARM11));
		if (g_probeFrames != lastFrame) { lastFrame = g_probeFrames; if (++frames >= 60) {
			frames = 0; char line[400]; int n = snprintf(line, sizeof(line), "[sect] 60 frames:");
			for (int i = 0; i < nk && n < 380; i++) n += snprintf(line + n, sizeof(line) - n, " %04X/%04X n=%u us=%llu", keys[i] >> 16, keys[i] & 0xFFFF, (unsigned)cnt[i], (unsigned long long)(tk[i] * 1000000 / SYSCLOCK_ARM11));
			log3dsWrite("%s", line); for (int i = 0; i < nk; i++) { cnt[i] = 0; tk[i] = 0; } } }
	} } probeEnd = { probeReason, probeSubReason, probeS, probeE, probeT0 };
	static u64 s_phaseTk[2][8]; static uint32 s_phaseN = 0; static const char *s_phaseNames[8] = { "setupOBJ", "prepM7", "commitsA", "renderSub", "renderMain", "clipMath", "commitsB", "rest" };
	u64 probePh = svcGetSystemTick();
	const int probeSmall = (probeReason == 0x3000) ? 1 : 0;
#define PROBE_PHASE(i) do { u64 _t = svcGetSystemTick(); s_phaseTk[0][i] += _t - probePh; if (probeSmall) s_phaseTk[1][i] += _t - probePh; probePh = _t; } while (0)
	if (++s_phaseN == 470) {
		char line[400]; int n = snprintf(line, sizeof(line), "[sect] phases per %u sections, all/hdma2105 us:", (unsigned)s_phaseN);
		for (int i = 0; i < 8; i++) n += snprintf(line + n, sizeof(line) - n, " %s=%llu/%llu", s_phaseNames[i], (unsigned long long)(s_phaseTk[0][i] * 1000000 / SYSCLOCK_ARM11), (unsigned long long)(s_phaseTk[1][i] * 1000000 / SYSCLOCK_ARM11));
		log3dsWrite("%s", line); s_phaseN = 0; for (int i = 0; i < 8; i++) { s_phaseTk[0][i] = 0; s_phaseTk[1][i] = 0; }
	}
#else
#define PROBE_PHASE(i)
#endif
#ifdef PROBE_DMA_PERF
	g_probeRenderCalls[0]++;
	if ((int)GFX.EndY < (int)GFX.StartY) g_probeRenderCalls[1]++;
#endif

	layerVerticesCount[LAYER_BG0] = -1;
	layerVerticesCount[LAYER_BG1] = -1;
	layerVerticesCount[LAYER_BG2] = -1;
	layerVerticesCount[LAYER_BG3] = -1;
	layerVerticesCount[LAYER_OBJ] = -1;
	m7SectionVertexBase = GPU3DS.vertices[VBO_SCENE_MODE7_LINE].count;

	bool isLastSection = GFX.EndY >= (uint32)(PPU.ScreenHeight - 1);
    if (isLastSection)
		GFX.EndY = PPU.ScreenHeight - 1;

	const uint32 preTrimStartY = GFX.StartY;
	const uint32 preTrimEndY = GFX.EndY;

	// Per-frame reset of layer cursors
	if (LayerRender.resetFrame != ICPU.Frame) {
		for (int i = 0; i < 5; i++)
			LayerRender.startY[i] = 0;
		LayerRender.resetFrame = ICPU.Frame;
	}

	// Per-layer deferral gate. REGISTER_2122 (palette) and the OAM/OBSEL
	// writes (FLUSH_REDRAW_OBJ) set allowDefer; every other flush
	// force-renders all layers -- deferred ranges catch up before
	// non-palette PPU state (e.g. BG scroll $210D..$2114) takes effect.
	const bool forceAllLayers = !LayerRender.allowDefer || isLastSection;
	const uint16 changedMask = LayerRender.changedPalette16Mask;
	const bool changedOBJ = LayerRender.changedOBJ;
	bool anyLayerDeferred = false;
	for (int i = 0; i < 5; i++) {
		if (forceAllLayers) {
			LayerRender.shouldRenderThisSegment[i] = true;
		} else {
			const uint16 used = (i == LAYER_OBJ) ? 0xff00u : S9xComputeBgPalette16UsedMask(i);
			LayerRender.shouldRenderThisSegment[i] = (changedMask & used) != 0
				|| (i == LAYER_OBJ && changedOBJ);

			// The used-mask is a conservative over-estimate: it keeps rendering a
			// BG segment for CGRAM entries the layer never actually samples, so the
			// draw cannot be deferred. Detecting per-BG which segments are genuinely
			// safe to defer has not proven cheap and reliable enough to use here, so
			// this is a manual per-game override of the deferral gate.
			if (settings3DS.PaletteDeferBgMask & (1 << i))
				LayerRender.shouldRenderThisSegment[i] = false;
		}

    	if (LayerRender.startY[i] < preTrimStartY)
        	anyLayerDeferred = true;
	}
	LayerRender.changedPalette16Mask = 0;
	LayerRender.changedOBJ = false;

	// Sprite line lists on demand (obj_lines.h): a change rebuilds from
	// this section's first line, later sections extend the valid range as
	// they reach it. The FirstSprite+Y rotation keeps the full build.
	if (PPU.OAMPriorityRotation && (PPU.OAMFlip & PPU.OAMAddr & 1))
	{
		if (IPPU.OBJChanged)
			S9xSetupOBJ ();
	}
	else
	{
		int ranges[2][2];
		const int n = IPPU.OBJLinesValid.plan ((int) GFX.StartY, (int) GFX.EndY, IPPU.OBJChanged != 0, ranges);
		for (int i = 0; i < n; i++)
			S9xSetupOBJRange (ranges[i][0], ranges[i][1]);
		IPPU.OBJChanged = FALSE;
	}
	PROBE_PHASE(0);

	S9xCommitVerticalSection(&IPPU.BrightnessSections);

	// XXX: Check ForceBlank? Or anything else?
	PPU.RangeTimeOver |= GFX.OBJLines[GFX.EndY].RTOFlags;


	// anyLayerDeferred forces a render even if S9xTrimBlackScanlines would
	// veto this segment, so trim-skipped ranges still flush deferred catch-up.
	bool RenderThisSection = anyLayerDeferred ? true : S9xTrimBlackScanlines(&IPPU.BrightnessSections);
#ifdef PROBE_INIDISP_LOG
	if (g_probeFrames >= 170 && g_probeFrames <= 245) {
		char bs[96]; int bl = 0;
		for (int i = 0; i < IPPU.BrightnessSections.Count && bl < 80; i++)
			bl += snprintf(bs + bl, sizeof(bs) - bl, " %d-%d=%X", (int)IPPU.BrightnessSections.Section[i].StartY, (int)IPPU.BrightnessSections.Section[i].EndY, (int)IPPU.BrightnessSections.Section[i].Value);
		log3dsWrite("[inidisp] frame=%u seg %u-%u (pre %u-%u) render=%d deferred=%d last=%d bright:%s",
			(unsigned)g_probeFrames, (unsigned)GFX.StartY, (unsigned)GFX.EndY, (unsigned)preTrimStartY, (unsigned)preTrimEndY,
			(int)RenderThisSection, (int)anyLayerDeferred, (int)isLastSection, bs);
		if (isLastSection) {
			const uint8 *r = Memory.FillRAM;
			log3dsWrite("[inidisp] frame=%u win: 2123=%02X 2124=%02X 2125=%02X WH0-3=%02X %02X %02X %02X 212A=%02X 212B=%02X TMW=%02X TSW=%02X 2130=%02X 2131=%02X TM=%02X TS=%02X W1=%d-%d W2=%d-%d lrSections=%d",
				(unsigned)g_probeFrames, r[0x2123], r[0x2124], r[0x2125], r[0x2126], r[0x2127], r[0x2128], r[0x2129], r[0x212A], r[0x212B], r[0x212E], r[0x212F], r[0x2130], r[0x2131], r[0x212C], r[0x212D],
				(int)PPU.Window1Left, (int)PPU.Window1Right, (int)PPU.Window2Left, (int)PPU.Window2Right, (int)IPPU.WindowLRSections.Count);
			int nz = 0; for (int c = 0; c < 256; c++) if (PPU.CGDATA[c] & 0x7FFF) nz++;
			log3dsWrite("[inidisp] frame=%u cgram: nonzero=%d c0=%04X c1=%04X c17=%04X c33=%04X | windowingEnabled=%d clipSections=%d colorMathSections=%d mosaic=%02X",
				(unsigned)g_probeFrames, nz, PPU.CGDATA[0], PPU.CGDATA[1], PPU.CGDATA[17], PPU.CGDATA[33],
				(int)IPPU.WindowingEnabled, (int)drawableSectionCount[VS_CLIP_TO_BLACK], (int)drawableSectionCount[VS_COLOR_MATH], r[0x2106]);
		}
	}
#endif

	// MSU-1 FMV: an all-black frame mid-video is almost always the upload
	// blank crossing the whole frame — flag it so the platform holds the
	// previous image (bounded to 2 holds, so real fades still land).
	if (!RenderThisSection && Settings.MSU1) {
#ifdef PROBE_INIDISP_LOG
		log3dsWrite("[inidisp] frame=%u black section %d-%d -> torn", (unsigned)g_probeFrames, (int)GFX.StartY, (int)GFX.EndY);
#endif
#ifndef PROBE_NO_MSU_BLANK_HACK
		msu1_mark_frame_torn();
#endif
	}

	// set render state to default
	renderState = GPU3DS.currentRenderState;
	renderState.textureEnv = TEX_ENV_REPLACE_COLOR;
	renderState.stencilTest = STENCIL_TEST_DISABLED;
	renderState.alphaTest = ALPHA_TEST_DISABLED;
	renderState.alphaBlending = ALPHA_BLENDING_DISABLED;
	renderState.textureOffset = SGPU_STATE_DISABLED;
	
	PROBE_PHASE(7);
	if (PPU.BGMode == 7 && !IPPU.Mode7Prepared)
	{
		S9xPrepareMode7();
		IPPU.Mode7Prepared = 1;
	}
	
	// Vertical sections
	// We commit the current values to create a new section up
	// till the current rendered line - 1.
	//
	PROBE_PHASE(1);
	S9xCommitVerticalSection(&IPPU.BackdropColorSections);
	S9xCommitVerticalSection(&IPPU.FixedColorSections);
	S9xCommitVerticalSection(&IPPU.WindowLRSections);

	uint8 windowEnableMask = Memory.FillRAM[0x212e] | Memory.FillRAM[0x212f] | 0x20;

	IPPU.WindowingEnabled = false;

	for (int layer = 0; layer < 6; layer++)
	{

		if ((PPU.ClipWindow1Enable[layer] || PPU.ClipWindow2Enable[layer]) &&
			((windowEnableMask >> layer) & 1) )
		{
			IPPU.WindowingEnabled = true;

			break;
		}
	}

	PROBE_PHASE(2);
	if (RenderThisSection)
	{
		VerticalSections *windowLRSections = &IPPU.WindowLRSections;
		// Tag all overlapping WindowLR sections for the current scanline range.
		// We do this only when the range will actually be rendered.
		// Black-trimmed sections don't need window stencil setup and can skip those draw calls.
		for (int i = 0; i < windowLRSections->Count; i++) {
			VerticalSection *section = &windowLRSections->Section[i];

			if (section->EndY < (int16)preTrimStartY)
				continue;
			if (section->StartY > (int16)preTrimEndY)
				break;

			WindowingEnabled[section->StartY] = IPPU.WindowingEnabled;
		}

		CORE_PPU_MARK(CORE_PH_PPU_SETUP);
		if (ANYTHING_ON_SUB || (GFX.r2130 & 2) || PPU.BGMode == 5 || PPU.BGMode == 6 || GFX.Pseudo)
		{
			S9xRenderScreenHardware (TRUE);	
			PROBE_PHASE(3);
			CORE_PPU_MARK(CORE_PH_PPU_SUB);
		}
		
		// Render the main screen.
		//
		S9xRenderScreenHardware (FALSE);
		PROBE_PHASE(4);
		CORE_PPU_MARK(CORE_PH_PPU_MAIN);

		if (settings3DS.LayerEnabled[LAYER_COLOR_MATH]) {
			S9xUpdateClipToBlackSections();
			S9xUpdateColorMathSections();
		}
	}

	PROBE_PHASE(5);
	S9xResetVerticalSection(&IPPU.BackdropColorSections);
	S9xResetVerticalSection(&IPPU.FixedColorSections);

	if (isLastSection) {
		// default state
		renderState.textureEnv = TEX_ENV_REPLACE_COLOR;
		renderState.stencilTest = STENCIL_TEST_DISABLED;
		renderState.alphaTest = ALPHA_TEST_DISABLED;
		renderState.alphaBlending = ALPHA_BLENDING_DISABLED;
		
		S9xCommitWindowLRSection(&IPPU.WindowLRSections);
		S9xCommitBackdropSections();
		S9xCommitBrightnessSection(&IPPU.BrightnessSections);

		S9xCommitClipToBlackAndColorMathSections();
	}

	PROBE_PHASE(6);
	for (int i = 0; i < 5; i++) {
		if (LayerRender.shouldRenderThisSegment[i])
			LayerRender.startY[i] = preTrimEndY + 1;
	}
	LayerRender.anyDeferred = layer_any_deferred(LayerRender.startY, preTrimEndY + 1);

	t3dsStopTimer(TIMER_S9X_UPDATE_SCREEN);
#undef CORE_PPU_MARK
}
