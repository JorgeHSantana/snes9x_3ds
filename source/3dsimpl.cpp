//=============================================================================
// Contains all the hooks and interfaces between the emulator interface
// and the main emulator core.
//=============================================================================

#include <array>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <dirent.h>

#include "memmap.h"
#include "apu.h"
#include "gfx.h"
#include "snapshot.h"
#include "cheats.h"
#include "soundux.h"
#include "srtc.h"

#include "3dsutils.h"
#include "3dsgithub.h"
#include "3dslog.h"
#include "3dsstall.h"
#include "3dsfiles.h"
#include "3dsgpu.h"
#include "3dssound.h"
#include "3dsmsu.h"
#include "3dsmenu.h"
#include "3dsui.h"
#include "3dsui_notif.h"
#include "3dsui_img.h"
#include "3dsinput.h"
#include "3dsimpl.h"
#include "3dsrewind.h"
#include "3dsimpl_tilecache.h"
#include "3dsimpl_gpu.h"
#include "3dsblurauto.h"
#include "shadow_auto.h"
#include "glow_auto.h"
#include "gpu_pressure.h"
#include "gpu_probe.h"
#include "cover_scissor.h"
#include "glow_relative.h"
#include "screen_grade.h"
#include "sram_save.h"
#include "3dssram.h"
#include "perf_stats.h"
#include "3dspmu.h"
#include "probecore.h"

// Compiled shaders
#include "shader_tiles_shbin.h"
#include "shader_mode7_shbin.h"
#include "shader_screen_shbin.h"

bool slotHasSavestate[SAVESLOTS_MAX];

S9xScreenshot screenshot = {0};
bool skipNextFpsUpdate = false;

extern SCheatData Cheat;

static void impl3dsGetStateScreenshotDir(char* out, size_t bufferSize)
{
    char basename[NAME_MAX + 1];
    utils3dsGetBasename(Memory.ROMFilename, basename, sizeof(basename), false);
    snprintf(out, bufferSize, "%s/savestates/screenshots/%s", settings3DS.RootDir, basename);
}

static void impl3dsGetStateScreenshotPath(int slotNumber, char* out, size_t bufferSize)
{
    char dir[PATH_MAX];
    impl3dsGetStateScreenshotDir(dir, sizeof(dir));
    snprintf(out, bufferSize, "%s/%d.png", dir, slotNumber);
}

static bool impl3dsSlotHasSavestate(int slotNumber)
{
    char path[PATH_MAX], ext[16];
    snprintf(ext, sizeof(ext), ".%d.frz", slotNumber);
    file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ext, "savestates");
    return IsFileExists(path);
}

void impl3dsGetScreenshotPath(ScreenshotType type, int slotNumber, char* out, size_t bufferSize)
{
    if (type == SCREENSHOT_SAVESTATE) {
        impl3dsGetStateScreenshotPath(slotNumber, out, bufferSize);
        return;
    }

    time_t rawtime = time(NULL);
    struct tm* t = localtime(&rawtime);
    char suffix[64];
    strftime(suffix, sizeof(suffix), ".%Y%m%d_%H%M%S.png", t);
    file3dsGetRelatedPath(Memory.ROMFilename, out, bufferSize, suffix, "screenshots");
}

void impl3dsEnsureStateScreenshotDir()
{
    char dir[PATH_MAX];
    impl3dsGetStateScreenshotDir(dir, sizeof(dir));
    mkdir(dir, 0777);
}

void impl3dsDeleteStateScreenshots()
{
    char dir[PATH_MAX];
    impl3dsGetStateScreenshotDir(dir, sizeof(dir));

    DIR* d = opendir(dir);
    if (d) {
        struct dirent* entry;

        while ((entry = readdir(d)) != NULL) {
            if (entry->d_name[0] == '.')
                continue;

            char path[PATH_MAX];
            size_t dirLen = strlen(dir);
            size_t nameLen = strlen(entry->d_name);
            if (dirLen + 1 + nameLen >= sizeof(path))
                continue;

            memcpy(path, dir, dirLen);
            path[dirLen] = '/';
            memcpy(path + dirLen + 1, entry->d_name, nameLen + 1);
            remove(path);
        }

        closedir(d);
        rmdir(dir);
    }

    img3dsInvalidateStateScreenshot();
}

static void impl3dsResetScreenshotTarget()
{
    screenshot.type = SCREENSHOT_DEFAULT;
    screenshot.slot = 0;
}

typedef Result (*GSP_CacheCallback)(const void* addr, u32 size);

typedef struct {
    int sx0;
    int sy0;
    int sx1;
    int sy1;
    int sWidth;
    int sHeight;	// (stretched-)height before crop
    int cHeight;	// cropped (stretched-)height
    float tx0;
    float ty0;
    float tx1;
    float ty1;
} GameScreenViewport;

void setDepthBufferByTex(C3D_RenderTarget* target, C3D_Tex* depthTex)
{
    if (!target || !depthTex) return;

	C3D_FrameBufDepth(&target->frameBuf, depthTex->data, GPU_RB_DEPTH24_STENCIL8);
	target->ownsDepth = true;
}

bool impl3dsInitialize()
{
	log3dsWrite("load up and initialize shaders");
    gpu3dsLoadShader(SPROGRAM_SCREEN, (u32 *)shader_screen_shbin, shader_screen_shbin_size, 0);
	gpu3dsLoadShader(SPROGRAM_TILES, (u32 *)shader_tiles_shbin, shader_tiles_shbin_size, 6);
	gpu3dsLoadShader(SPROGRAM_MODE7, (u32 *)shader_mode7_shbin, shader_mode7_shbin_size, 3);

	if (!gpu3dsInitializeShaderUniformLocations()) {
		return false;
	}
	
    // Create all the necessary ingame textures
    //
	// Main screen requires 8-bit alpha, otherwise alpha blending will not work well
	// Mode7 texture requires 16x16 as a minimum
	//
	log3dsWrite("allocate textures:");

	u32 defaultTextureParams = GPU_TEXTURE_MAG_FILTER(GPU_NEAREST) | GPU_TEXTURE_MIN_FILTER(GPU_NEAREST) | GPU_TEXTURE_WRAP_S(GPU_CLAMP_TO_BORDER) | GPU_TEXTURE_WRAP_T(GPU_CLAMP_TO_BORDER);
	u32 mode7Tile0TextureParams = GPU_TEXTURE_MAG_FILTER(GPU_NEAREST) | GPU_TEXTURE_MIN_FILTER(GPU_NEAREST) | GPU_TEXTURE_WRAP_S(GPU_REPEAT) | GPU_TEXTURE_WRAP_T(GPU_REPEAT);
	
	// Reorder with care (see libctru's vramAlloc bank load-balancing)
	const SGPUTextureConfig vramTexConfig[] = {
		{ defaultTextureParams, SNES_DEPTH, GPU_RGBA8, 512, 256 },
		{ mode7Tile0TextureParams, SNES_MODE7_TILE_0, GPU_RGBA5551, 16, 16 },
		{ defaultTextureParams, SNES_MODE7_FULL, GPU_RGBA5551, 1024, 1024 },
		{ defaultTextureParams, SNES_MAIN, GPU_RGBA8, 512, 256 },
		{ defaultTextureParams, SNES_SUB, GPU_RGBA8, 512, 256 }
	};

    const int totalVramTextures = static_cast<int>(sizeof(vramTexConfig) / sizeof(vramTexConfig[0]));

	for (int i = 0; i < totalVramTextures; i++) 
	{
		SGPU_TEXTURE_ID id = vramTexConfig[i].id;
		SGPUTexture *texture = &GPU3DS.textures[id];

		if (!gpu3dsAllocVramTextureAndTarget(&GPU3DS.textures[id], &vramTexConfig[i])) {
        	log3dsWrite("Unable to allocate vram texture %s", utils3dsTextureIDToString(id));

        	return false;
		}

		log3dsWrite("ingame vram texture \"%s\" dim: %dx%d, size:%.2fkb, format: %s",
			utils3dsTextureIDToString(texture->id),
			texture->tex.width, texture->tex.height,
			(float)texture->tex.size / 1024,
			utils3dsTexColorToString(texture->tex.fmt)
		);
	}

	// Share one depth/stencil buffer across the main + sub screen targets.
	// Improves performance in games like Axelay and F-Zero
	setDepthBufferByTex(GPU3DS.textures[SNES_MAIN].target, &GPU3DS.textures[SNES_DEPTH].tex);
	setDepthBufferByTex(GPU3DS.textures[SNES_SUB].target, &GPU3DS.textures[SNES_DEPTH].tex);

	// Retained right-eye main screen for alternate-eye stereo: each eye's
	// layer pass writes its own texture (on its own frame), and BOTH eyes
	// composite every frame from the retained textures. Optional: on
	// allocation failure stereo is disabled instead of failing the boot.
	// 2DS consoles never allocate it.
	GPU3DS.stereoTexAvailable = false;
	if (gpu3dsIs3DAvailable()) {
		const SGPUTextureConfig stereoTexConfig =
			{ defaultTextureParams, SNES_MAIN_RIGHT, GPU_RGBA8, 512, 256 };
		if (gpu3dsAllocVramTextureAndTarget(&GPU3DS.textures[SNES_MAIN_RIGHT], &stereoTexConfig)) {
			setDepthBufferByTex(GPU3DS.textures[SNES_MAIN_RIGHT].target, &GPU3DS.textures[SNES_DEPTH].tex);
			GPU3DS.stereoTexAvailable = true;
			log3dsWrite("stereo right-eye vram texture allocated (512.00kb)");
		} else {
			log3dsWrite("stereo right-eye vram texture UNAVAILABLE - 3D disabled");
		}
	}

	// Layer scratch images (layer_scratch.h): a 512x256 RGBA5551 texture and
	// target with no memory of their own. They slide over the Mode 7
	// texture's 2 MB, idle outside Mode 7 - there is no VRAM left for more
	// (about 186 KB free). Only where 3D exists: the trade pays when a
	// layer is drawn several times a frame.
	{
		SGPUTexture *m7 = &GPU3DS.textures[SNES_MODE7_FULL];
		SGPUTexture *sc = &GPU3DS.textures[SNES_SCRATCH];
		memset(&sc->tex, 0, sizeof(sc->tex));
		sc->target = NULL;
		sc->id = SNES_SCRATCH;
		if (GPU3DS.stereoTexAvailable && m7->tex.data != NULL) {
			sc->tex.data = m7->tex.data;
			sc->tex.fmt = GPU_RGBA5551;
			sc->tex.size = 512 * 256 * 2;
			sc->tex.width = 512;
			sc->tex.height = 256;
			sc->tex.param = defaultTextureParams;
			sc->scale[3] = 1.0f / 512.0f;
			sc->scale[2] = 1.0f / 256.0f;
			sc->scale[1] = 0;
			sc->scale[0] = 0;
			sc->target = C3D_RenderTargetCreateFromTex(&sc->tex, GPU_TEXFACE_2D, 0, -1);
			if (sc->target == NULL) sc->tex.data = NULL;
			log3dsWrite("layer scratch images: %s", sc->target != NULL ? "8 x 512x256 over the mode 7 texture" : "UNAVAILABLE");
		}
	}

	const SGPUTextureConfig lramTexConfig[] = {
		{ defaultTextureParams, SNES_TILE_CACHE, GPU_RGBA5551, 1024, 1024 },
		{ defaultTextureParams, SNES_MODE7_TILE_CACHE, GPU_RGBA5551, 128, 128 }
	};

	const int totalLramTextures = static_cast<int>(sizeof(lramTexConfig) / sizeof(lramTexConfig[0]));

	for (int i = 0; i < totalLramTextures; i++) 
	{
		SGPU_TEXTURE_ID id = lramTexConfig[i].id;
		SGPUTexture *texture = &GPU3DS.textures[id];

		if (!gpu3dsAllocLinearTexture(&GPU3DS.textures[id], &lramTexConfig[i])) {
        	log3dsWrite("Unable to allocate linear ram texture %s", utils3dsTextureIDToString(id));

        	return false;
		}

		log3dsWrite("ingame linear ram texture \"%s\" dim: %dx%d, size:%.2fkb, format: %s",
			utils3dsTextureIDToString(texture->id),
			texture->tex.width, texture->tex.height,
			(float)texture->tex.size / 1024,
			utils3dsTexColorToString(texture->tex.fmt)
		);
	}

	log3dsWrite("allocate vbos:");

	// windowLR, backdrop, fixed color color math, brightness
	int vbo_scene_rect_size = (int)gpu3dsGetNextPowerOf2(sizeof(SRectVertex) * MAX_VERTICES_RECT * 2);

	//  bg0-bg3, obj, sub screen color math
	int vbo_scene_tile_size = (int)gpu3dsGetNextPowerOf2(sizeof(STileVertex) * MAX_VERTICES * 2);

	// bg0-bg1
	int vbo_scene_mode7_line_size = (int)gpu3dsGetNextPowerOf2(sizeof(SMode7LineVertex) * MAX_VERTICES_MODE7_LINE * 2);

	// sprites (issue #76: their own VBO so the 4th position short costs the BGs nothing)
	int vbo_scene_obj_size = (int)gpu3dsGetNextPowerOf2(sizeof(STileVertex) * MAX_VERTICES_OBJ * 2);

	// mode 7 full texture + tile0 = MAX_VERTICES_MODE7_TILE
	int vbo_mode7_tile_size = (int)gpu3dsGetNextPowerOf2(sizeof(SMode7TileVertex) * MAX_VERTICES_MODE7_TILE * 2);

	// background, cover, bezel, ingame, splash, etc.
	int vbo_screen_size = (int)gpu3dsGetNextPowerOf2(sizeof(SQuadVertex) * MAX_VERTICES_QUAD * 2);
	
	SVertexListInfo listInfos[] = {
		{ VBO_SCENE_RECT, vbo_scene_rect_size, sizeof(SRectVertex), 2, { {GPU_SHORT, 2}, {GPU_UNSIGNED_BYTE, 4} } },
		{ VBO_SCENE_TILE, vbo_scene_tile_size, sizeof(STileVertex), 2, { {GPU_SHORT, 3}, {GPU_SHORT, 2} } },
		{ VBO_SCENE_OBJ, vbo_scene_obj_size, sizeof(STileVertex), 2, { {GPU_SHORT, 3}, {GPU_SHORT, 2} } },
		{ VBO_SCENE_MODE7_LINE, vbo_scene_mode7_line_size, sizeof(SMode7LineVertex), 2, { {GPU_SHORT, 4}, {GPU_FLOAT, 2} } },
		{ VBO_MODE7_TILE, vbo_mode7_tile_size, sizeof(SMode7TileVertex), 1, { {GPU_SHORT, 4} } },
		{ VBO_SCREEN, vbo_screen_size, sizeof(SQuadVertex), 4, { {GPU_FLOAT, 4}, {GPU_FLOAT, 2}, {GPU_UNSIGNED_BYTE, 4}, {GPU_UNSIGNED_BYTE, 4} } },
	};

	bool listAllocated;
	
	for (int i = 0; i < VBO_COUNT; i++) 
	{
		listAllocated = gpu3dsAllocVertexList(&listInfos[i]);

		if (settings3DS.LogFileEnabled) {
			SGPU_VBO_ID id = listInfos[i].id;

			int stride = 0;
				for (int j = 0; j < listInfos[i].totalAttributes; j++) {
				int bytes = listInfos[i].attrFormat[j].format == GPU_FLOAT || listInfos[i].attrFormat[j].format == GPU_BYTE 
				? listInfos[i].attrFormat[j].format + 1 
				: listInfos[i].attrFormat[j].format;

				stride += bytes * listInfos[i].attrFormat[j].count;
			}
			
			log3dsWrite("[%s] size: %.2fkb, vertex size: %dbytes, stride: %d, total attributes: %d",
				utils3dsVboIDToString(id),
				(float)listInfos[i].sizeInBytes / 1024,
				listInfos[i].vertexSize,
				stride,
				GPU3DS.vertices[id].attrInfo.attrCount
			);
		}

		if (!listAllocated)
			break;
	}

	// if any list has been failed to initialize
    if (!listAllocated)
    {
        log3dsWrite("Unable to allocate all vbos");

        return false;
    }

	log3dsWrite("allocate ibo and layer sections");

	gpu3dsResetState();
	gpu3dsInitLayers();
	
	log3dsWrite("-- initialize SNES core --");

	Settings = SSettings{}; 

	Settings.Paused = false;
    Settings.BGLayering = TRUE;
    Settings.SoundBufferSize = 0;
    Settings.CyclesPercentage = 100;
    Settings.APUEnabled = Settings.NextAPUEnabled = TRUE;
    Settings.H_Max = SNES_CYCLES_PER_SCANLINE;
    Settings.SkipFrames = 0;
    Settings.ShutdownMaster = TRUE;
    Settings.FrameTimePAL = 20000;
    Settings.FrameTimeNTSC = 16667;
    Settings.FrameTime = Settings.FrameTimeNTSC;
    Settings.DisableSampleCaching = FALSE;
    Settings.DisableMasterVolume = FALSE;
    Settings.Mouse = FALSE;
    Settings.SuperScope = FALSE;
    Settings.MultiPlayer5 = FALSE;
    Settings.ControllerOption = SNES_JOYPAD;
    Settings.SupportHiRes = FALSE;
    Settings.NetPlay = FALSE;
	Settings.NoPatch = TRUE;
    Settings.ServerName [0] = 0;
    Settings.ThreadSound = FALSE;
    Settings.AutoSaveDelay = 3600;       // SRAM auto-save delay in frames (~60 seconds at 60fps)
#ifdef _NETPLAY_SUPPORT
    Settings.Port = NP_DEFAULT_PORT;
#endif
    Settings.ApplyCheats = TRUE;
    Settings.TurboMode = FALSE;
    Settings.TurboSkipFrames = 15;

    Settings.Transparency = FALSE;
    Settings.SixteenBit = TRUE;
    Settings.HBlankStart = (256 * Settings.H_Max) / SNES_HCOUNTER_MAX;

    // Sound related settings.
    Settings.DisableSoundEcho = FALSE;
    Settings.SixteenBitSound = TRUE;
    Settings.SoundPlaybackRate = SND3DS_SAMPLE_RATE;
    Settings.Stereo = TRUE;
    Settings.SoundBufferSize = 0;
    Settings.APUEnabled = Settings.NextAPUEnabled = TRUE;
    Settings.InterpolatedSound = TRUE;
    Settings.AltSampleDecode = 0;
    Settings.SoundEnvelopeHeightReading = 1;

    if(!Memory.Init())
    {
        log3dsWrite("Unable to initialize memory");
        
		return false;
    }

	log3dsWrite("Memory initialized");

    if(!S9xInitAPU())
    {
        log3dsWrite("Unable to initialize APU");

        return false;
    }

	log3dsWrite("APU initialized");

    if(!S9xGraphicsInit())
    {
        log3dsWrite("Unable to initialize graphics");

        return false;
    }

	log3dsWrite("S9xGraphics initialized");

    if(!S9xInitSound (7, Settings.Stereo, Settings.SoundBufferSize))
    {
        log3dsWrite("Unable to initialize sound");

        return false;
    }

	log3dsWrite("S9xSound initialized");

    so.playback_rate = Settings.SoundPlaybackRate;
    so.stereo = Settings.Stereo;
    so.sixteen_bit = Settings.SixteenBitSound;
    so.buffer_size = 32768;
    so.encoded = FALSE;

    return true;
}

//---------------------------------------------------------
// Finalizes and frees up any resources.
//---------------------------------------------------------
void impl3dsFinalize()
{
	log3dsWrite("dealloc vbos");
    for (int i = 0; i < VBO_COUNT; i++) {
        gpu3dsDeallocVertexList(&GPU3DS.vertices[i]);
    }

	log3dsWrite("dealloc ibo");
	gpu3dsDeallocLayers();

	log3dsWrite("destroy textures");
    for (int i = 0; i < TEX_COUNT; i++) {
        gpu3dsDestroyTexture(&GPU3DS.textures[i]);
    }

	log3dsWrite("S9xGraphicsDeinit");
    S9xGraphicsDeinit();

	log3dsWrite("S9xDeinitAPU");
    S9xDeinitAPU();
    
	log3dsWrite("Memory.Deinit");
    Memory.Deinit();
}


//---------------------------------------------------------
// Mix sound samples into a temporary buffer.
//
// This gives time for the sound generation to execute
// from the 2nd core before copying it to the actual
// output buffer.
//---------------------------------------------------------
void impl3dsGenerateSoundSamples()
{
	S9xSetAPUDSPReplay ();
	S9xMixSamplesIntoTempBuffer(SND3DS_SAMPLES_PER_LOOP * 2);
}


//---------------------------------------------------------
// Mix sound samples into a temporary buffer.
//
// This gives time for the sound generation to execute
// from the 2nd core before copying it to the actual
// output buffer.
//---------------------------------------------------------
void impl3dsOutputSoundSamples(short *leftSamples, short *rightSamples)
{
	S9xApplyMasterVolumeOnTempBufferIntoLeftRightBuffers(
		leftSamples, rightSamples, SND3DS_SAMPLES_PER_LOOP * 2);

}

// stereo interleaved straight into the NDSP wavebuf (one pass, no staging)
void impl3dsOutputSoundSamplesInterleaved(short *stereoSamples)
{
	S9xApplyMasterVolumeOnTempBufferIntoLeftRightBuffers(
		stereoSamples, stereoSamples, SND3DS_SAMPLES_PER_LOOP * 2, true);
}

void impl3dsUpdateUiAssets() {
    const struct UiAssetConfig {
        SGPU_TEXTURE_ID id;
        int settingValue;
        const char* folderName;
    } assets[] = {
        { UI_OVERLAY,   static_cast<int>(settings3DS.GameOverlay),      "overlays" },
        { UI_BG_GAME,   static_cast<int>(settings3DS.GameScreenBg),     "backgrounds/game_screen" },
        { UI_BG_SECOND, static_cast<int>(settings3DS.SecondScreenBg),   "backgrounds/second_screen"  }
    };

    char fileName[PATH_MAX];

    for (const auto& asset : assets) {
        Setting::AssetMode mode = static_cast<Setting::AssetMode>(asset.settingValue);
        bool externalAssetActive = false;

        if (mode == Setting::AssetMode::Adaptive || mode == Setting::AssetMode::CustomOnly) {
            file3dsGetRelatedPath(Memory.ROMFilename, fileName, sizeof(fileName), ".png", asset.folderName, true);    
			
			// load custom asset
            externalAssetActive = img3dsLoadAsset(asset.id, fileName);
        }

        if (!externalAssetActive) {
            // load default asset
            img3dsLoadAsset(asset.id);
        }
    }
}

//---------------------------------------------------------
// This is called when a ROM needs to be loaded and the
// emulator engine initialized.
//---------------------------------------------------------
bool impl3dsLoadROM(char *romFilePath)
{
    bool loaded = Memory.LoadROM(romFilePath);

    if(loaded) {
        log3dsWrite("ROM loaded: %s", romFilePath);

        char path[PATH_MAX];
        file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ".srm", "saves");

        if (path[0] != '\0') {
            Memory.LoadSRAM (path);
        }

        // ensure controller is always set to player 1 when rom has loaded
        Settings.SwapJoypads = 0;
        cache3dsInit();
        gpu3dsInitializeMode7Vertexes();
    }
    
    return loaded;
}


//---------------------------------------------------------
// This is called when the user chooses to reset the
// console
//---------------------------------------------------------
void impl3dsResetConsole()
{
	snd3dsDrainMixing();
	// Inside the drain window (the mixer queues nothing under drain), before
	// S9xReset so the MSU chip regs/files are back at power-on state before
	// the CPU starts executing the reset vector.
	msu3dsOnEvent(Msu1Event::ConsoleReset);
	S9xReset();
	gpu3dsInitializeMode7Vertexes();
	snd3dsResumeMixing();
}

// Based on broken savestate samples: 
// SPC left IPL, DSP still in reset shape, 
// no keyed channels -> loads with broken audio.
bool impl3dsHasBrokenAudioStateSignature()
{
    if (APU.ShowROM)
        return false;

    if (APU.DSP[APU_FLG] != (APU_MUTE | APU_ECHO_DISABLED))
        return false;

    if (APU.KeyedChannels != 0)
        return false;

    for (int i = 0; i < 0x80; i++) {
        if (i == APU_FLG)
            continue;
        if (APU.DSP[i] != 0) return false;
    }

    return true;
}

// Logs APU/CPU state when a save or load hits the broken-audio signature.
// `tag` is the call site, e.g. "save-menu slot=3" or "load-auto".
void impl3dsLogBrokenAudioSignatureContext(const char *tag, const char *savestatePath)
{
	if (!savestatePath || savestatePath[0] == '\0') {
		return;
	}

	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s.broken-audio.log", savestatePath);

	FILE *fp = file3dsOpen(path, "a");
	if (!fp) {
		log3dsWrite("[APU-WARN %s] failed to open file: %s", tag, path);
		return;
	}

	int nonZeroDspCount = 0;
	for (int i = 0; i < 0x80; i++) {
		if (APU.DSP[i] != 0) {
			nonZeroDspCount++;
		}
	}

	fprintf(fp, "[APU-WARN %s] state matches broken-audio signature\n", tag);
	fprintf(fp, "  APU: PC=%04X Cycles=%ld KeyedChannels=%02X ShowROM=%d\n",
	        (unsigned)(IAPU.PC - IAPU.RAM),
	        (long)APU.Cycles,
	        (unsigned)APU.KeyedChannels,
	        (int)APU.ShowROM);
	fprintf(fp, "  DSP[FLG]=%02X DSP[KON]=%02X DSP[KOFF]=%02X DSP[ENDX]=%02X\n",
	        (unsigned)APU.DSP[APU_FLG],
	        (unsigned)APU.DSP[APU_KON],
	        (unsigned)APU.DSP[APU_KOFF],
	        (unsigned)APU.DSP[APU_ENDX]);
	fprintf(fp, "  DSP[EON]=%02X DSP[NON]=%02X DSP[PMON]=%02X NonZeroDSP=%d\n",
	        (unsigned)APU.DSP[APU_EON],
	        (unsigned)APU.DSP[APU_NON],
	        (unsigned)APU.DSP[APU_PMON],
	        nonZeroDspCount);
	fprintf(fp, "  SPC RAM[$F0..F3]=%02X %02X %02X %02X\n",
	        (unsigned)IAPU.RAM[0xF0], (unsigned)IAPU.RAM[0xF1],
	        (unsigned)IAPU.RAM[0xF2], (unsigned)IAPU.RAM[0xF3]);
	fprintf(fp, "  $2140..$2143=%02X %02X %02X %02X\n",
	        (unsigned)Memory.FillRAM[0x2140], (unsigned)Memory.FillRAM[0x2141],
	        (unsigned)Memory.FillRAM[0x2142], (unsigned)Memory.FillRAM[0x2143]);
	fprintf(fp, "\n");
	file3dsClose(fp);
}

static void impl3dsReportBrokenAudioQuick(bool saveMode, int slot)
{
	char tag[32];
	char path[PATH_MAX], ext[16];

	snprintf(tag, sizeof(tag), "%s-hotkey slot=%d", saveMode ? "save" : "load", slot);
	snprintf(ext, sizeof(ext), ".%d.frz", slot);
	file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ext, "savestates");
	impl3dsLogBrokenAudioSignatureContext(tag, path);

	if (saveMode) {
		char message[128];
		snprintf(message, sizeof(message), "Unable to save into Slot #%d! Possible SPC audio issue detected. Try again", slot);
		notif3dsTrigger(Notif::Misc, Notif::Type::Error, settings3DS.GameScreen,
		                NOTIF_DEFAULT_DURATION, message);
	} else {
		notif3dsTrigger(Notif::BrokenAudioLoad, Notif::Type::Warning, settings3DS.GameScreen);
	}
}

// applies the provided cache operation (flush or invalidate) to the correct memory.
static void impl3dsApplyCacheOp(gfxScreen_t screen, bool isStereo, bool isWide, GSP_CacheCallback cacheOp)
{
    u16 w, h;
    u8* fb = gfxGetFramebuffer(screen, GFX_LEFT, &w, &h);
    
    if (!fb) return;

    u32 bpp = 0;
    switch (gfxGetScreenFormat(screen)) 
    {
        case GSP_RGBA8_OES:   bpp = 4; break;
        case GSP_BGR8_OES:    bpp = 3; break;
        default:              bpp = 2; break;
    }

    u32 dataSize = w * h * bpp;

    if (screen == GFX_TOP && isWide) {
        dataSize *= 2; 
    }

    cacheOp(fb, dataSize);

    if (screen == GFX_TOP && isStereo && !isWide) {
        u8* fbRight = gfxGetFramebuffer(screen, GFX_RIGHT, &w, &h);
        if (fbRight) {
            cacheOp(fbRight, dataSize);
        }
    }
}

void impl3dsFlushScreen(gfxScreen_t screen, bool isTopStereo, bool isWide) 
{
    impl3dsApplyCacheOp(screen, isTopStereo, isWide, GSPGPU_FlushDataCache);
}

void impl3dsInvalidateScreen(gfxScreen_t screen, bool isTopStereo, bool isWide)
{
    impl3dsApplyCacheOp(screen, isTopStereo, isWide, GSPGPU_InvalidateDataCache);
}

// Fill both top-screen framebuffers with black.
// Clears the full 800px on wide/3D-capable models.
void impl3dsClearTopFramebuffers()
{
    u32 bpp = 0;
    switch (gfxGetScreenFormat(GFX_TOP))
    {
        case GSP_RGBA8_OES:   bpp = 4; break;
        case GSP_BGR8_OES:    bpp = 3; break;
        default:              bpp = 2; break;
    }

    // O2DS has no wide/3D, so only 400px is used
    bool hasSecondHalf = gpu3dsIsWideAvailable() || gpu3dsIs3DAvailable();
    u32 height = hasSecondHalf ? (SCREEN_TOP_WIDTH * 2) : SCREEN_TOP_WIDTH;
    u32 dataSize = SCREEN_HEIGHT * height * bpp;

    // clear both double-buffered pages
    for (int page = 0; page < 2; page++) {
        u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
        if (fb) {
            memset(fb, 0, dataSize);
            GSPGPU_FlushDataCache(fb, dataSize);
        }
        gfxScreenSwapBuffers(GFX_TOP, false);
    }
}

static void impl3dsSceneRenderEye(bool firstFrame, bool paused, SVertexList *list,
	const GameScreenViewport &gameScreenViewport, bool drawBackground, bool balancedFilterEnabled, float xOffset,
	SGPU_TEXTURE_ID mainTex = SNES_MAIN) {

	gpu3dsSetDefaultRenderState(SPROGRAM_SCREEN, false);

	// draw the area behind the game screen. Pinned to depth 0 (the screen
	// plane): no per-eye offset, so the wallpaper stays neutral while the
	// game layers pop in/out around it (issue #7).
	if (drawBackground) {
		// the game window drawn next is opaque: the wallpaper's pixels
		// under it are never seen, so they are not filled (cover_scissor.h)
#ifdef COVER_SCISSOR_OFF
		const bool wallCut = false;
#else
		// top screen at its plain width only: the rectangle below is in
		// framebuffer pixels, and neither the 800-pixel Wide framebuffer
		// nor the bottom screen's can be checked in the emulator harness
		const bool wallCut = !g_gpuProbeMask.noWallCut &&
			settings3DS.GameScreen == GFX_TOP && GPU3DS.topMode != TOP_MODE_WIDE;
#endif
		if (wallCut) {
			CoverRect fb;
			cover_screen_to_fb(gameScreenViewport.sx0, gameScreenViewport.sy0, gameScreenViewport.sx1, gameScreenViewport.sy1,
				settings3DS.GameScreenWidth, SCREEN_HEIGHT, &fb);
			gpu3dsSetCutRect(fb.x0, fb.y0, fb.x1, fb.y1, SCREEN_HEIGHT, settings3DS.GameScreenWidth);
		}
		img3dsDrawBackground(UI_BG_GAME, paused, 0.0f);
		gpu3dsClearCutRect();
	}

	gpu3dsAddSimpleQuadVertexes(
		gameScreenViewport.sx0, gameScreenViewport.sy0, gameScreenViewport.sx1, gameScreenViewport.sy1,
		gameScreenViewport.tx0, gameScreenViewport.ty0,
		gameScreenViewport.tx1, gameScreenViewport.ty1, 0);

	GPU3DS.currentRenderState.textureEnv = TEX_ENV_REPLACE_TEXTURE0;
	GPU3DS.currentRenderState.textureBind = mainTex;

	// output colour grade (issue #77): stages 1-5 of this very blit, set
	// after the state applied (the apply only touches stage 0) and
	// cleared right after the draw so nothing else inherits them
	ScreenGrade grade = screen_grade_compute(settings3DS.ColorSat, settings3DS.ColorCon, settings3DS.ColorBri);
	if (g_gpuProbeMask.noGrade) grade.active = false;   // GPU cost probe
	gpu3dsApplyRenderState(&GPU3DS.currentRenderState);
	if (grade.active) gpu3dsSetScreenGrade(grade, false);
	gpu3dsDraw(list, NULL, list->count);
	if (grade.active) gpu3dsScreenGradeEnd();

	if (balancedFilterEnabled) {
		gpu3dsAddSimpleQuadVertexes(
			gameScreenViewport.sx0, gameScreenViewport.sy0, gameScreenViewport.sx1, gameScreenViewport.sy1,
			gameScreenViewport.tx0, gameScreenViewport.ty0, gameScreenViewport.tx1, gameScreenViewport.ty1, 0, 0xFFFFFF88);

		// Temporarily switch to linear sampling for the blend pass.
		C3D_TexSetFilter(&GPU3DS.textures[mainTex].tex, GPU_LINEAR, GPU_LINEAR);
		C3D_TexBind(0, &GPU3DS.textures[mainTex].tex);

		GPU3DS.currentRenderState.textureEnv = TEX_ENV_REPLACE_TEXTURE0_VERTEX_ALPHA;
		GPU3DS.currentRenderState.textureBind = mainTex;
		GPU3DS.currentRenderState.alphaBlending = ALPHA_BLENDING_ENABLED;

		gpu3dsApplyRenderState(&GPU3DS.currentRenderState);
		if (grade.active) gpu3dsSetScreenGrade(grade, true);
		gpu3dsDraw(list, NULL, list->count);
		if (grade.active) gpu3dsScreenGradeEnd();

		// Restore nearest sampling for subsequent draws in balanced mode.
		C3D_TexSetFilter(&GPU3DS.textures[mainTex].tex, GPU_NEAREST, GPU_NEAREST);
		C3D_TexBind(0, &GPU3DS.textures[mainTex].tex);
		GPU3DS.currentRenderState.alphaBlending = ALPHA_BLENDING_DISABLED;
		GPU3DS.currentRenderState.textureEnv = TEX_ENV_REPLACE_TEXTURE0;
	}

	if (gameScreenViewport.cHeight == SNES_HEIGHT_EXTENDED) {
		// mask the bottom pixel row for games with extended height by drawing a 1px black bar
    	// without this, game background would be visible below the 239px game screen
		gpu3dsAddQuadRect(gameScreenViewport.sx0, 239, gameScreenViewport.sx1, 240, 0, 0, 0, 0xff);
		GPU3DS.currentRenderState.textureEnv = TEX_ENV_REPLACE_COLOR;
		gpu3dsDraw(list, NULL, list->count);
	}

	if (!screenshot.dirty) {
		img3dsDrawScanlines(
			gameScreenViewport.sx0, gameScreenViewport.sy0,
			gameScreenViewport.sx1, gameScreenViewport.sy1,
			gameScreenViewport.sWidth, gameScreenViewport.cHeight);

		img3dsDrawGameOverlay(UI_OVERLAY, gameScreenViewport.sWidth, gameScreenViewport.cHeight);

		if (paused) {
			// dim overlay + pause notification, placed ONE layer in front
			// of the highest configured pop-out (full eye offset = depth 8
			// was too far forward to read comfortably)
			float msgDepth = (GPU3DS.stereoMaxPop + 1.0f) * STEREO_PARALLAX_SCALE;
			if (msgDepth > IOD_MAX_PIXELS) msgDepth = IOD_MAX_PIXELS;
			SGPUTexture *notifTexture = &GPU3DS.textures[UI_NOTIF_MSG];
			int wx = notifTexture->tex.width - 1;
			int wy = notifTexture->tex.height - 1;
			gpu3dsAddQuadRect(0, 0, settings3DS.GameScreenWidth, SCREEN_HEIGHT, wx, wy, 0, 0xaa);
			notif3dsDraw(UI_NOTIF_MSG, settings3DS.GameScreen, -xOffset * (msgDepth / gpu3dsGetIODBase()));
		} else {
			// in-game notifications sit one layer in front of the highest
			// pop-out, same rule as the pause overlay
			float msgDepth = GPU3DS.stereoMaxPop + 1.0f;
			if (msgDepth > IOD_MAX_PIXELS) msgDepth = IOD_MAX_PIXELS;
			notif3dsDraw(UI_NOTIF_MSG, settings3DS.GameScreen, -xOffset * (msgDepth / gpu3dsGetIODBase()));
			notif3dsDraw(UI_NOTIF_FPS, settings3DS.GameScreen);
		}
	}
}

void impl3dsSceneRender(bool firstFrame, bool paused) {
	SVertexList *list = &GPU3DS.vertices[VBO_SCREEN];
    GameScreenViewport gameScreenViewport = {0};

    if (screenshot.dirty) {
		gameScreenViewport.sWidth = screenshot.width;
		gameScreenViewport.sHeight = screenshot.height;
		gameScreenViewport.cHeight = screenshot.height;
		gameScreenViewport.sx0 = screenshot.x;
	 	gameScreenViewport.sy0 = screenshot.y;
        gameScreenViewport.sx1 = gameScreenViewport.sx0 + gameScreenViewport.sWidth;
        gameScreenViewport.sy1 = gameScreenViewport.sy0 + gameScreenViewport.cHeight;
        gameScreenViewport.tx0 = 0.0f;
        gameScreenViewport.ty0 = 0.0f;
        gameScreenViewport.tx1 = static_cast<float>(GPU3DSExt.renderWidth);
        gameScreenViewport.ty1 = static_cast<float>(PPU.ScreenHeight);

        GPU3DS.activeSide = GFX_LEFT;
        impl3dsSceneRenderEye(firstFrame, paused, list, gameScreenViewport, false, false, 0.0f);
		
        return;
    }

	gameScreenViewport.sWidth = settings3DS.StretchWidth;
	gameScreenViewport.sHeight = settings3DS.StretchHeight == -1 ? PPU.ScreenHeight : settings3DS.StretchHeight;

	// avoid vertical 239->240 stretch for games with SNES_HEIGHT_EXTENDED
	if (PPU.ScreenHeight >= SNES_HEIGHT_EXTENDED) {
		switch (settings3DS.ScreenStretch) {
			case Setting::ScreenStretch::Fit_8_7:
				gameScreenViewport.sWidth = SNES_WIDTH;
				gameScreenViewport.sHeight = SNES_HEIGHT_EXTENDED;
				break;
			case Setting::ScreenStretch::Fit_4_3:
			case Setting::ScreenStretch::Full:
				gameScreenViewport.sHeight = SNES_HEIGHT_EXTENDED;
				break;
			default:
				break;
		}
	}

	int cropTopSource = settings3DS.CropTop;
	int cropBottomSource = settings3DS.CropBottom;
    int cropTopPx, cropBottomPx;
    
	if (gameScreenViewport.sHeight != PPU.ScreenHeight) {
		// in stretched-height mode, quantize source scanlines to output pixels to keep top/bottom rounding consistent
		int topEdgePx = (cropTopSource * gameScreenViewport.sHeight + PPU.ScreenHeight / 2) / PPU.ScreenHeight;
        int bottomEdgePx = ((PPU.ScreenHeight - cropBottomSource) * gameScreenViewport.sHeight + PPU.ScreenHeight / 2) / PPU.ScreenHeight;
        cropTopPx = topEdgePx;
        cropBottomPx = gameScreenViewport.sHeight - bottomEdgePx;
    } else {
    	cropTopPx = cropTopSource;
    	cropBottomPx = cropBottomSource;
	}

	int cHeight = gameScreenViewport.sHeight - cropTopPx - cropBottomPx;
	bool overscanActive = settings3DS.Overscan && (cHeight < SCREEN_HEIGHT);
	if (overscanActive) {
		if (gameScreenViewport.sWidth < settings3DS.GameScreenWidth) {
			int sWidth = (gameScreenViewport.sWidth * SCREEN_HEIGHT + cHeight / 2) / cHeight;
			gameScreenViewport.sWidth = sWidth;
		}
		gameScreenViewport.cHeight = SCREEN_HEIGHT;
	} else {
    	gameScreenViewport.cHeight = cHeight;
	}

    gameScreenViewport.sx0 = (settings3DS.GameScreenWidth - gameScreenViewport.sWidth) / 2;
    gameScreenViewport.sy0 = (SCREEN_HEIGHT - gameScreenViewport.cHeight) / 2;
    gameScreenViewport.sx1 = gameScreenViewport.sx0 + gameScreenViewport.sWidth;
    gameScreenViewport.sy1 = gameScreenViewport.sy0 + gameScreenViewport.cHeight;

	float iod = gpu3dsGetIOD();

	// Edge Cleanup: source columns to hide per side (Trim and Zoom)
	float edgeCropSrc = 0.0f;
	if (GPU3DS.stereoEdgeMode >= 1 && iod != 0.0f && GPU3DS.stereoMaxAbs > 0.0f)
	{
		// crop always mirrors the shift mode (issue #65): rounding is
		// monotonic, so in discrete mode it covers every displacement
		edgeCropSrc = GPU3DS.stereoMaxAbs * (iod / gpu3dsGetIODBase()) * STEREO_PARALLAX_SCALE;
		if (settings3DS.StereoShiftMode == 0)
			edgeCropSrc = roundf(edgeCropSrc);
	}

	// "Trim": physically narrow the game window by the corrupted columns.
	// The window shrink is an integer, and the source crop is derived BACK
	// from it, so the stretch mode's scale factor stays exactly intact
	// (the wallpaper shows at the sides).
	if (GPU3DS.stereoEdgeMode == 1 && edgeCropSrc > 0.0f) {
		float scale = (float)gameScreenViewport.sWidth / 256.0f;
		int cropScreen = (int)(edgeCropSrc * scale + 0.999f);
		gameScreenViewport.sx0 += cropScreen;
		gameScreenViewport.sx1 -= cropScreen;
		gameScreenViewport.sWidth -= 2 * cropScreen;
		edgeCropSrc = (float)cropScreen / scale;
	}
	
    // Start half a pixel in from the edges so linear filtering can't leave a thin line
    gameScreenViewport.tx0 = 0.5f;
    gameScreenViewport.tx1 = static_cast<float>(GPU3DSExt.renderWidth) - 0.5f;
    gameScreenViewport.ty0 = static_cast<float>(cropTopSource) + (cropTopSource == 0 ? 0.5f : 0.0f);
    gameScreenViewport.ty1 = static_cast<float>(PPU.ScreenHeight - cropBottomSource) - (cropBottomSource == 0 ? 0.5f : 0.0f);

	bool isFullScreen = gameScreenViewport.sWidth >= settings3DS.GameScreenWidth && gameScreenViewport.cHeight >= SCREEN_HEIGHT;
	bool drawBackground = !isFullScreen;

	// Edge Cleanup source crop (issue #11): per-layer parallax corrupts up
	// to max|depth| x slider columns at each edge of the retained textures
	// (layers missing/duplicating columns there). Trim and Zoom both stop
	// sampling those columns; Trim narrowed the window above (scale kept)
	// while Zoom keeps the window and lets the stretch absorb the crop.
	// Zero cost with 3D off or all depths 0.
	if (edgeCropSrc > 0.0f) {
		float edgeCrop = edgeCropSrc * ((float)GPU3DSExt.renderWidth / 256.0f);
		gameScreenViewport.tx0 += edgeCrop;
		gameScreenViewport.tx1 -= edgeCrop;
	}

	// Alternate-eye stereo: each drawn frame renders the layer pass ONCE
	// (this frame's eye, chosen in impl3dsRunOneFrame, into that eye's
	// retained texture) but BOTH eyes composite every frame from the
	// retained textures — so the LCD never shows a stale back buffer.
	// Costs one layer pass + two cheap composites per frame; the full
	// per-frame dual pass broke on real hardware (mid-frame texture
	// rewrite hazards) and doubled GPU time.
	bool stereoActive = iod != 0.0f;

	bool balancedFilterEnabled =
		settings3DS.ScreenFilter == Setting::ScreenFilter::Balanced && !screenshot.dirty &&
		(settings3DS.ScreenStretch != Setting::ScreenStretch::None || settings3DS.Overscan);

	if (drawBackground) {
		gpu3dsClearScreen(settings3DS.GameScreen, stereoActive);
	}

#ifdef PROBE_SBS
	// harness probe: both eyes side by side on the LEFT framebuffer (left
	// half = left eye, right half = right eye) so one Azahar capture
	// carries the per-row disparity. gpu3dsSetRenderTargetToScreen keeps
	// the left target for both passes under this define.
	GameScreenViewport vpL = gameScreenViewport, vpR = gameScreenViewport;
	int midx = (gameScreenViewport.sx0 + gameScreenViewport.sx1) / 2;
	vpL.sx1 = midx;
	vpR.sx0 = midx;
	GPU3DS.activeSide = GFX_LEFT;
	impl3dsSceneRenderEye(firstFrame, paused, list, stereoActive ? vpL : gameScreenViewport, drawBackground, balancedFilterEnabled, -iod);
	if (stereoActive) {
		GPU3DS.activeSide = GFX_RIGHT;
		GPU3DS.appliedRenderState.target = TARGET_UNSET;
		impl3dsSceneRenderEye(firstFrame, paused, list, vpR, false, balancedFilterEnabled, iod,
			GPU3DS.stereoRightShared ? SNES_MAIN : SNES_MAIN_RIGHT);
		GPU3DS.activeSide = GFX_LEFT;
	}
#else
	GPU3DS.activeSide = GFX_LEFT;
	impl3dsSceneRenderEye(firstFrame, paused, list, gameScreenViewport, drawBackground, balancedFilterEnabled, -iod);

	if (stereoActive) {
		GPU3DS.activeSide = GFX_RIGHT;
		GPU3DS.appliedRenderState.target = TARGET_UNSET;

		impl3dsSceneRenderEye(firstFrame, paused, list, gameScreenViewport, drawBackground, balancedFilterEnabled, iod,
			GPU3DS.stereoRightShared ? SNES_MAIN : SNES_MAIN_RIGHT);

		GPU3DS.activeSide = GFX_LEFT;
	}
#endif
}

//---------------------------------------------------------
// Executes one frame.
//---------------------------------------------------------

static BlurAutoState s_blurAuto;   // zero-init == blurAutoReset
static ShadowAutoState s_shadowAuto;   // Shadow Quality (shadow_auto.h)
static GlowAutoState s_glowAuto;       // Glow Quality (glow_auto.h)
static GlowRelState s_glowRel;         // Glow Threshold Relative (glow_relative.h)

#ifdef PROBE_FBDUMP
int g_probeFrames = 0;   // frames since the ROM loaded (the probes above/below read it)
#endif

void impl3dsRunOneFrame(bool firstFrame, bool skipDrawingFrame, bool presentDimmed)
{
	sram3dsPoll();   // a finished async SRAM write: failure re-marks dirty
	// Blur Quality Auto (issue #71): the LOAD-driven frameskip decides -
	// sampled here, before the MSU-1 FMV pacing below also flips
	// skipDrawingFrame for reasons that are not load
	{
		if (firstFrame)
			blurAutoReset(&s_blurAuto);   // warm-up: a load's first frames skip for non-load reasons
		int wasTier = GPU3DSExt.blurAutoOff ? 2 : (GPU3DSExt.blurAutoLight ? 1 : 0);
		// a GPU-bound frame (the previous frame's render still running when
		// this one wanted to start) counts as a skip: the tiers shed GPU work
		const bool gpuBound = gpu_pressure(GPU3DSExt.gpuWaitLast, (u64)settings3DS.TicksPerFrame);
		blurAutoStep(&s_blurAuto, skipDrawingFrame || gpuBound);
		int tier = blurAutoTier(&s_blurAuto, settings3DS.StereoBlurQuality == 3);
		GPU3DSExt.blurAutoLight = tier >= 1;
		GPU3DSExt.blurAutoOff = tier == 2;
		if (tier != wasTier && !g_gpuProbeMask.on)
			log3dsWrite("[blur] auto -> %s%s", tier == 2 ? "off" : (tier == 1 ? "light" : "full"), gpuBound ? " (gpu)" : "");
		// Shadow Quality (issue #77): the same verdict, Off tier included
		// whatever Blur Quality is, drives the Soft Edge level and the fade
		if (firstFrame)
			shadowAutoReset(&s_shadowAuto, GPU3DS.stereoShadowSoft);
		const int wasLevel = s_shadowAuto.level;
		GPU3DSExt.shadowLoadTier = blurAutoTier(&s_blurAuto, true);
		shadowAutoStep(&s_shadowAuto, GPU3DS.stereoShadowQuality, GPU3DSExt.shadowLoadTier, GPU3DS.stereoShadowSoft);
		GPU3DSExt.shadowSoftLevel = s_shadowAuto.level;
		GPU3DSExt.shadowAlphaMul = s_shadowAuto.alphaMul;
		if (s_shadowAuto.level != wasLevel && GPU3DS.stereoShadowRows != 0 && !g_gpuProbeMask.on)
			log3dsWrite("[shadow] auto soft edge -> %d", s_shadowAuto.level);
		// Glow Quality: the same tier drops the Halo/Spread, crossfaded
		if (firstFrame) glowAutoReset(&s_glowAuto);
		const int wasDrop = s_glowAuto.drop;
		glowAutoStep(&s_glowAuto, GPU3DS.stereoGlowQuality, GPU3DSExt.shadowLoadTier);
		GPU3DSExt.glowLoadDrop = s_glowAuto.drop;
		GPU3DSExt.glowGainMul = s_glowAuto.gainMul;
		if (s_glowAuto.drop != wasDrop && !g_gpuProbeMask.on)
			log3dsWrite("[glow] auto drop -> %d", s_glowAuto.drop);
		// Threshold Relative: the palette's bright, tracked
		if (firstFrame) glowRelReset(&s_glowRel);
		glowRelStep(&s_glowRel, glow_rel_bright(PPU.CGDATA, 256));
		GPU3DSExt.glowRelBright = (int)s_glowRel.bright;
		GPU3DSExt.glowRelRef = glow_rel_ref(GPU3DS.stereoGlowThresh, s_glowRel.bright);
		GPU3DSExt.glowRelGain = glow_rel_gain(s_glowRel.bright);
		// GPU cost probe: every Auto tier held at Full, so a step measures the
		// piece it removed and not the controllers' reaction to the load
		if (g_gpuProbeMask.on) {
			GPU3DSExt.blurAutoLight = GPU3DSExt.blurAutoOff = false;
			GPU3DSExt.shadowSoftLevel = GPU3DS.stereoShadowSoft; GPU3DSExt.shadowAlphaMul = 1.0f;
			GPU3DSExt.glowLoadDrop = 0; GPU3DSExt.glowGainMul = 1.0f;
		}
	}

	// per-scene 3D profiles (issue #23): match the PPU scene signature and
	// swap the stereo config with hysteresis + lerp
	settings3dsStereoFrameTick();

	notif3dsTick();
	notif3dsSync();

	// MSU-1 FMV presentation cap ("MSU-1 Video FPS" in the menu). Paced-out
	// frames skip the whole SNES render, so lower caps also lighten the
	// load. Engages only while FMV activity (torn frames) was seen
	// recently, so MSU-1 games with normal graphics keep full rate.
	static const uint32_t msu1FpsTable[6] = { 0, 40, 30, 20, 15, 10 };
	static int msu1FmvActiveFrames = 0;   // decays; >0 = FMV in progress
	static uint32_t msu1PaceAcc = 0;
	uint32_t msu1TargetFps = msu1FpsTable[(settings3DS.Msu1VideoFps >= 0 && settings3DS.Msu1VideoFps <= 5) ? settings3DS.Msu1VideoFps : 0];
	if (Settings.MSU1 && msu1TargetFps > 0 && msu1FmvActiveFrames > 0
		&& !msu1_pace_step(&msu1PaceAcc, msu1TargetFps, Settings.PAL ? 50 : 60)) {
		skipDrawingFrame = true;
	}

	IPPU.RenderThisFrame = !skipDrawingFrame;

	if (firstFrame)
		Memory.ApplySpeedHackPatches();

	gpu3dsPrepareSnesScreenForNextFrame();

	stall3dsStage(STALL_T_MAIN, "frame: SNES core");
	t3dsStartTimer(TIMER_S9X_MAIN_LOOP);
	// the core's sampled profile is only read from the log's perf lines
	if (log3dsIsReady())
		core_profile_begin_frame(&g_coreProf, !skipDrawingFrame);
	// the processor's counters around the core (pmu_profile.h): only with
	// the menu's test switch on, and not on a frame the timers sample
	// (their two thousand trips into the kernel would be what is counted)
	const bool pmuFrame = g_pmuTestOn && log3dsIsReady() && !g_coreProf.on;
	// every eighth frame, the same counters first around a loop of ours
	// with nothing to miss (pmu_profile.h, spin): 1.3 ms of that frame in
	// Old 3DS mode, test switch only
	if (pmuFrame && pmu_spin_due(&g_pmuProf)) {
		const int event = pmu_profile_begin(&g_pmuProf, PMU_KIND_SPIN);
		u32 cycles = 0, instr = 0, count = 0;
		unsigned wakes[PMU_WAKERS];
		pmu3dsStart(PMU_EVENT_INSTR, pmuEvents[event].number);
		pmu3dsSpin8(PMU_SPIN_TURNS);
		pmu3dsRead(&cycles, &instr, &count);
		pmu3dsWakes(wakes);
		pmu_profile_end(&g_pmuProf, cycles, instr, count, wakes);
	}
	if (pmuFrame) {
		const int event = pmu_profile_begin(&g_pmuProf, skipDrawingFrame ? PMU_KIND_SKIPPED : PMU_KIND_DRAWN);
		pmu3dsStart(PMU_EVENT_INSTR, pmuEvents[event].number);
	}
	const u64 coreTick0 = svcGetSystemTick();
	if (!Settings.SA1)
		S9xMainLoop();
	else
		S9xMainLoopWithSA1();
	const u64 coreTicks = svcGetSystemTick() - coreTick0;
	if (pmuFrame) {
		u32 cycles = 0, instr = 0, count = 0;
		unsigned wakes[PMU_WAKERS];
		pmu3dsRead(&cycles, &instr, &count);
		pmu3dsWakes(wakes);
		pmu_profile_end(&g_pmuProf, cycles, instr, count, wakes);
	}
	GPU3DSExt.coreTicks += coreTicks;
	core_profile_end_frame(&g_coreProf, coreTicks);
	t3dsStopTimer(TIMER_S9X_MAIN_LOOP);

	// MSU-1 FMV: a frame marked torn (a large VRAM upload landed inside the
	// visible area mid-emulation) would present a half-drawn video frame —
	// the source of FMV blinking and placeholder tiles. Hold the previous
	// presented image instead, at most one hold in a row so a game tearing
	// every frame still presents at half rate.
	{
		static int msuTornHolds = 0;
		bool torn = false;
		if (Settings.MSU1) {
			bool dmaTorn = msu1_consume_frame_torn();
			uint32_t cpuWrites = msu1_take_visible_vram_writes();
			torn = dmaTorn || cpuWrites > 512;
		}
		if (torn) {
			msu1FmvActiveFrames = 600;   // stay warm across scene gaps (~10s)
		} else if (msu1FmvActiveFrames > 0) {
			msu1FmvActiveFrames--;
		}
		// A large data-track seek is the exact signature of an FMV branch cut
		// (video start, steering in Road Blaster): shield the next ~12 frames
		// so the burst upload never reaches the screen. The cooldown keeps a
		// seek-happy game from freezing the picture.
		static int msuBranchShield = 0;
		static int msuShieldCooldown = 0;
		if (Settings.MSU1 && msu1_take_data_branch_seeks() > 0
			&& msuBranchShield == 0 && msuShieldCooldown == 0) {
			msuBranchShield = 12;
			msuShieldCooldown = 42;
		}
		if (msuShieldCooldown > 0)
			msuShieldCooldown--;
		if (msuBranchShield > 0) {
			msuBranchShield--;
			skipDrawingFrame = true;
		}
#ifdef PROBE_INIDISP_LOG
		if (torn || msuBranchShield > 0)
			log3dsWrite("[inidisp] frame=%u torn=%d holds=%d shield=%d -> %s", (unsigned)g_probeFrames,
				(int)torn, msuTornHolds, msuBranchShield, (torn && !skipDrawingFrame && msuTornHolds < 2) ? "HOLD" : "present");
#endif
		if (torn && !skipDrawingFrame && msuTornHolds < 2) {
			msuTornHolds++;
			skipDrawingFrame = true;
		} else if (!torn) {
			msuTornHolds = 0;
		}
	}

	// C3D_FRAME_SYNCDRAW only when needed for screenshots (drains previous display transfer).
#ifdef PROBE_INIDISP_LOG
	if (g_probeFrames >= 170 && g_probeFrames <= 245)
		log3dsWrite("[inidisp] frame=%u present: skipDrawing=%d renderThisFrame=%d", (unsigned)g_probeFrames, (int)skipDrawingFrame, (int)IPPU.RenderThisFrame);
#endif
	stall3dsStage(STALL_T_MAIN, "frame: gpu frame begin (waits for the GPU)");
#ifdef PROBE_SYNCDRAW
	// harness probe: every frame's GPU work ends before the next frame's
	// emulation starts. Without it the tail of frame N runs while the core
	// writes frame N+1 (tile cache texels), and an A/B of two builds with
	// different CPU timing differs by a few levels where the glow keeps
	// history (Persistence), in Azahar too
	gpu3dsFrameBegin(C3D_FRAME_SYNCDRAW, !skipDrawingFrame);
#else
	gpu3dsFrameBegin(screenshot.dirty ? C3D_FRAME_SYNCDRAW : 0, !skipDrawingFrame);
#endif
	stall3dsStage(STALL_T_MAIN, "frame: draw and present");
		if (!firstFrame && !skipDrawingFrame) {
			t3dsStartTimer(TIMER_DRAW_SNES_SCREEN);
			// Render both eyes' layer passes into their retained textures.
			// Each layer shifts by stereoEyeIOD * its configured depth
			// (Stereoscopic 3D menu): left eye +slider, right -slider, so
			// positive depths pop out of the screen. 0 with the slider off
			// (2D parity), and the right pass is skipped entirely then.
			float slider = gpu3dsGetIOD() != 0.0f ? osGet3DSliderState() : 0.0f;
			GPU3DSExt.stereoOnLastFrame = slider != 0.0f;
			eye_profile_begin_frame(&GPU3DSExt.eyeProf);
			const u64 drawTick0 = svcGetSystemTick();
			// GPU cost probe: fade / haze / depth blur off for this frame's passes
			const float probeFade = GPU3DS.stereoFade, probeHaze = GPU3DS.stereoHaze, probeBlur = GPU3DS.stereoBlur;
			if (g_gpuProbeMask.noFog) GPU3DS.stereoFade = GPU3DS.stereoHaze = 0.0f;
			if (g_gpuProbeMask.noBlur) GPU3DS.stereoBlur = 0.0f;
			GPU3DS.stereoRightPass = false;
			GPU3DS.stereoEyeIOD = slider;
    		gpu3dsDrawSnesScreen();
			eye_profile_pass(&GPU3DSExt.eyeProf, 0, svcGetSystemTick() - drawTick0);
			// every layer at depth 0 and no shadows (the only per-eye
			// effect, its light side flips): the right eye would be a
			// pixel-identical redraw, so the composite reads the left
			// texture twice instead
			const bool rightNeeded = slider != 0.0f
				&& (GPU3DS.stereoMaxAbs > 0.0f || settings3DS.ShadowsMode != 0)
				&& !g_gpuProbeMask.sharedRight;   // GPU cost probe: the right pass's cost
			GPU3DS.stereoRightShared = slider != 0.0f && !rightNeeded;
			if (rightNeeded) {
				GPU3DS.stereoRightPass = true;
				GPU3DS.stereoEyeIOD = -slider;
				GPU3DS.appliedRenderState.target = TARGET_UNSET;
				GPU3DSExt.eyeProf.eye = 1;
				const u64 rightTick0 = svcGetSystemTick();
				gpu3dsDrawSnesScreen();
				const u64 rightTicks = svcGetSystemTick() - rightTick0;
				GPU3DSExt.drawRightTicks += rightTicks;
				eye_profile_pass(&GPU3DSExt.eyeProf, 1, rightTicks);
				GPU3DS.stereoRightPass = false;
			}
			if (g_gpuProbeMask.noFog || g_gpuProbeMask.noBlur) { GPU3DS.stereoFade = probeFade; GPU3DS.stereoHaze = probeHaze; GPU3DS.stereoBlur = probeBlur; }
			GPU3DSExt.drawTicks += svcGetSystemTick() - drawTick0;
			GPU3DSExt.eyeProf.on = false;   // the scene's draws that follow are not an eye's
			t3dsStopTimer(TIMER_DRAW_SNES_SCREEN);
		}

		if (firstFrame || !skipDrawingFrame) {
			t3dsStartTimer(TIMER_DRAW_SCENE);
    		impl3dsSceneRender(firstFrame, presentDimmed);
			t3dsStopTimer(TIMER_DRAW_SCENE);
		}
	gpu3dsFrameEnd();

#ifdef PROBE_MENU_HELP
    // Enter the menu after autoboot; expose conditional palette controls.
    static unsigned menu_probe_frames = 0;
    ++menu_probe_frames;
#ifdef PROBE_LAYER_TOGGLE
    settings3DS.StereoHideUnused = 1;
    if (menu_probe_frames == 120 || menu_probe_frames == 240) {
#else
    if (menu_probe_frames == 120) {
#endif
        settings3DS.PaletteFix = 1;
        settings3DS.AutoSaveLoad = false;
        settings3DS.AutoSavestate = false;
        GPU3DS.emulatorState = EMUSTATE_PAUSEMENU;
    }
#endif
#ifdef PROBE_STALL_AT
    // harness probe: hold the main thread 5 s at this frame, so the stall
    // watchdog (3dsstall.cpp) has something to report
    if (g_probeFrames == (PROBE_STALL_AT)) {
        stall3dsStage(STALL_T_MAIN, "probe: held on purpose");
        svcSleepThread(5000000000LL);
    }
#endif
#ifdef PROBE_MENU_AT
    // harness probe: open the menu at this frame and stay (the menu loop's
    // PROBE_FBDUMP dump then shows what the paused top screen presents)
    if (g_probeFrames == (PROBE_MENU_AT)) {
        settings3DS.AutoSaveLoad = false;
        settings3DS.AutoSavestate = false;
        GPU3DS.emulatorState = EMUSTATE_PAUSEMENU;
    }
#endif
#ifdef PROBE_DMA_PERF
	{ extern void dma3dsProbeFrame(); dma3dsProbeFrame(); }
#endif
#ifdef PROBE_GITHUB_SEND
	// harness probe (issue #80): post the log at frame 300 without the
	// menu; github.env on the SD points at a local HTTP server
	{
		static int frames = 0;
		if (++frames == 300) {
			char detail[256];
			const char* err = github3dsSend(false, detail, sizeof(detail));
			log3dsWrite("[probe] github send: %s (%s)", err ? err : "ok", detail);
		}
		if (frames == 360) {
			char detail[256];
			const char* err = github3dsSend(true, detail, sizeof(detail));
			log3dsWrite("[probe] github send dump: %s (%s)", err ? err : "ok", detail);
		}
		if (frames == 420) {
			char detail[256];
			const char* err = github3dsCaptureScreens(detail, sizeof(detail)) ? github3dsSendScreens(detail, sizeof(detail)) : "capture failed";
			log3dsWrite("[probe] github send screens: %s (%s)", err ? err : "ok", detail);
		}
	}
#endif
#ifdef PROBE_FBDUMP
	// harness probe (tools/azahar-validate --fbdump): the presented top
	// screen saved to the SD at fixed frames after the ROM loaded, so a
	// capture never touches the Mac's screen (the display lock blocked
	// whole sessions of measurements). Same dance as a screenshot.
	{
		static int s_probeFrames = 0;
		settings3DS.MaxFrameSkips = 0; // Deterministic capture cadence, probe only.
		if (firstFrame) s_probeFrames = 0;
		s_probeFrames++;
		g_probeFrames = s_probeFrames;
#ifdef PROBE_IO_TIMING
		if (!skipDrawingFrame && s_probeFrames == 900) {
			S9xAutoSaveSRAM();
		}
#endif
#ifdef PROBE_FBDUMP_EVERY
		const bool dumpNow = s_probeFrames >= 120 && s_probeFrames <= 720 && (s_probeFrames % PROBE_FBDUMP_EVERY) == 0;
#else
		const bool dumpNow = s_probeFrames == 600 || s_probeFrames == 1200 || s_probeFrames == 3600;
#endif
		if (!skipDrawingFrame && dumpNow) {
			gspWaitForEvent(GSPGPU_EVENT_PPF, GPU3DS.isReal3DS);
			gfxScreenSwapBuffers(GFX_TOP, false);
			impl3dsInvalidateScreen(GFX_TOP, false, gfxIsWide());
			char probePath[PATH_MAX];
			snprintf(probePath, sizeof(probePath), "sdmc:/3ds/snes9x_3ds/probe_top_%d.png", s_probeFrames);
			bool ok = img3dsSaveScreenRegion(probePath, 400, 240, 0, 0, GFX_TOP, false);
			log3dsWrite("[probe] top screen dump %s: %s", probePath, ok ? "v" : "x");
			if (s_probeFrames == 600) {
				// the rewind ring's raw-field freeze must round-trip exactly
				static uint8_t probeA[512 * 1024], probeB[512 * 1024];
				uint32 lenA = 0, lenB = 0;
				LightLock_Lock(&snd3DS.snesAccessLock);
				bool okA = S9xFreezeGameMem(probeA, sizeof(probeA), &lenA);
				bool okU = okA && S9xUnfreezeGameMem(probeA, lenA);
				bool okB = okU && S9xFreezeGameMem(probeB, sizeof(probeB), &lenB);
				LightLock_Unlock(&snd3DS.snesAccessLock);
				bool same = okB && lenA == lenB && memcmp(probeA, probeB, lenA) == 0;
				log3dsWrite("[probe] ring roundtrip: %s (%u bytes)", same ? "ok" : "FAILED", (unsigned)lenA);
				snprintf(probePath, sizeof(probePath), "sdmc:/3ds/snes9x_3ds/probe_state_600.frz");
				LightLock_Lock(&snd3DS.snesAccessLock);
				const bool saved = S9xFreezeGame(probePath);
				const bool loaded = saved && S9xUnfreezeGame(probePath);
				LightLock_Unlock(&snd3DS.snesAccessLock);
				log3dsWrite("[probe] state roundtrip: %s", loaded ? "ok" : "FAILED");
			}
		}
	}
#endif

	if (screenshot.dirty && !skipDrawingFrame) {
		char path[PATH_MAX];

		bool success = impl3dsTakeScreenshot(path, sizeof(path), false);

		if (screenshot.type != SCREENSHOT_SAVESTATE) {
			if (success) {
				notif3dsTrigger(Notif::Screenshot, Notif::Type::Success, settings3DS.GameScreen);
			} else {
				notif3dsTrigger(Notif::Misc, Notif::Type::Error, settings3DS.GameScreen, NOTIF_DEFAULT_DURATION, "Failed to save screenshot!");
			}
		}
	}
}


// Re-renders the paused frame from the retained vertex lists with the
// CURRENT stereo values (issue #61's live editor) - the same replay the
// right-eye pass does every frame - optionally spotlighting one layer.
// Presents to the game screen; the menu keeps owning the bottom one.
void impl3dsStereoPreviewFrame(int highlightLayer, int highlightPrio,
                               bool pausedLook)
{
    if (!settings3DS.isRomLoaded)
        return;
    if (pausedLook) {
        // same trigger/sync/hide dance the menu's own pause render does:
        // the caption texture only draws while the Paused notif is armed
        notif3dsTrigger(Notif::Event::Paused, Notif::Type::Default, settings3DS.GameScreen);
        notif3dsSync();
    }
    gpu3dsSetStereoPreviewHighlight(highlightLayer, highlightPrio);
    // the editor previews the shadow as set, not as the load controller left it
    GPU3DSExt.shadowSoftLevel = GPU3DS.stereoShadowSoft;
    GPU3DSExt.shadowAlphaMul = 1.0f;
    GPU3DSExt.shadowLoadTier = 0;
    GPU3DSExt.glowLoadDrop = 0; GPU3DSExt.glowGainMul = 1.0f;   // and the glow as set
    const unsigned drawsBefore = GPU3DSExt.shadowDraws, glowBefore = GPU3DSExt.glowDraws;   // the preview's draws are not the game's
    // two passes fill BOTH framebuffers of the double-buffered game
    // screen - a single one shows only on the right swap parity, which
    // read as "sometimes it works" in the field
    // the scene (both eyes, shadows, glow) is drawn into the SNES_MAIN
    // textures once; the second pass only composites those again - it
    // used to redraw everything twice per cursor move
    for (int buf = 0; buf < 2; buf++) {
        gpu3dsFrameBegin(0, true);
        float slider = gpu3dsGetIOD() != 0.0f ? osGet3DSliderState() : 0.0f;
        if (buf == 0) {
            GPU3DS.stereoRightShared = false;
            GPU3DS.stereoRightPass = false;
            GPU3DS.stereoEyeIOD = slider;
            GPU3DS.appliedRenderState.target = TARGET_UNSET;
            gpu3dsDrawSnesScreen();
            if (slider != 0.0f) {
                GPU3DS.stereoRightPass = true;
                GPU3DS.stereoEyeIOD = -slider;
                GPU3DS.appliedRenderState.target = TARGET_UNSET;
                gpu3dsDrawSnesScreen();
                GPU3DS.stereoRightPass = false;
            }
        }
        // pausedLook routes through the same presentation the pause
        // uses - dim and "Press START to resume" - so leaving the
        // editor restores the exact stage it found (no notif involved)
        impl3dsSceneRender(false, pausedLook);
        gpu3dsFrameEnd();
    }
    gpu3dsSetStereoPreviewHighlight(-1, -1);
    GPU3DSExt.shadowDraws = drawsBefore; GPU3DSExt.glowDraws = glowBefore;
    if (pausedLook)
        notif3dsHide();
    // both buffers now hold this frame: the menu's own redraw is one pass,
    // so tell it to run two, or the next setting change (Edge Cleanup
    // Trim -> Zoom) lands on one buffer and the screen alternates
    GPU3DS.gameScreenBufferDesync = true;
    GPU3DS.appliedRenderState.target = TARGET_UNSET;   // menu re-applies its own
}

//---------------------------------------------------------
// This is called when the user chooses to save the state.
// This function should save the state into a file whose
// name contains the slot number. This will return
// true if the state is saved successfully.
//---------------------------------------------------------
bool impl3dsSaveStateSlot(int slotNumber)
{
    char path[PATH_MAX], ext[16];
    snprintf(ext, sizeof(ext), ".%d.frz", slotNumber);
    file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ext, "savestates");

    if (impl3dsSaveState(path)) {
        log3dsWrite("saving to slot %d succeeded", slotNumber);

        impl3dsUpdateSlotState(slotNumber);
        return true;
    }
    
    log3dsWrite("saving to slot %d failed", slotNumber);
    return false;
}

bool impl3dsAutoSaveActive()
{
    return settings3DS.AutoSaveLoad || settings3DS.AutoSavestate;
}

bool impl3dsSaveStateAutoFor(const char *reason)
{
    if (!settings3DS.isRomLoaded || !impl3dsAutoSaveActive())
        return true;

    char path[PATH_MAX];
    file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ".auto.frz", "savestates");

    // Do not override previous .auto.frz here - a state whose APU looks
    // dead would come back mute. (Azahar without DSP firmware trips this
    // on every save: the harness cannot prove auto save, hardware can.)
    if (impl3dsHasBrokenAudioStateSignature()) {
        impl3dsLogBrokenAudioSignatureContext("save-auto", path);
        log3dsWrite("[autosave] %s: skipped (broken-audio signature, previous file kept)", reason);
        return true;
    }

    const u64 t0 = svcGetSystemTick();
    bool ok = impl3dsSaveState(path);
    log3dsWrite("[autosave] %s: %s (%u ms)", reason, ok ? "saved" : "FAILED", (unsigned)((svcGetSystemTick() - t0) / 268123u));
    log3dsFlush();   // HOME / lid / power-off follow this line
    return ok;
}

bool impl3dsSaveStateAuto()
{
    return impl3dsSaveStateAutoFor("exit");
}

bool impl3dsSaveState(const char* filename)
{
    if (filename == nullptr || filename[0] == '\0') {
        return false;
    }

	return Snapshot(filename);
}

//---------------------------------------------------------
// This is called when the user chooses to load the state.
// This function should save the state into a file whose
// name contains the slot number. This will return
// true if the state is loaded successfully.
//---------------------------------------------------------
bool impl3dsLoadStateSlot(int slotNumber)
{
    char path[PATH_MAX], ext[16];
    snprintf(ext, sizeof(ext), ".%d.frz", slotNumber);
    file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ext, "savestates");

    bool success = impl3dsLoadState(path);
    
    if (success) {
        log3dsWrite("loading slot %d succeeded", slotNumber);
    } else {
        log3dsWrite("loading slot %d failed", slotNumber);
    }
    
    return success;
}

bool impl3dsLoadStateAuto()
{
    char path[PATH_MAX];
    file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ".auto.frz", "savestates");

    bool success = impl3dsLoadState(path);
    if (success && impl3dsHasBrokenAudioStateSignature()) {
        impl3dsLogBrokenAudioSignatureContext("load-auto", path);
        notif3dsTrigger(Notif::BrokenAudioLoad, Notif::Type::Warning, settings3DS.GameScreen);
    }

    return success;
}

bool impl3dsLoadState(const char* filename)
{
    if (filename == nullptr || filename[0] == '\0') {
        return false;
    }

	bool success = S9xLoadSnapshot(filename);
	if (success)
	{
		gpu3dsInitializeMode7Vertexes();
		msu3dsOnEvent(Msu1Event::SavestateLoaded);
		rewind3dsReset();   // spec: any savestate load restarts the history
	}
	return success;
}

void impl3dsQuickSaveLoad(bool saveMode) {
    // quick load during AutoSaveSRAM may cause data abort exception
    // so we use snd3DS.generateSilence as flag here
    if (snd3DS.generateSilence) return;

    if (settings3DS.CurrentSaveSlot <= 0) {
        settings3DS.CurrentSaveSlot = 1;
    }

    snd3dsDrainMixing();

	if (saveMode && impl3dsHasBrokenAudioStateSignature()) {
		impl3dsReportBrokenAudioQuick(true, settings3DS.CurrentSaveSlot);
		snd3dsResumeMixing();
		return;
	}

	// Saving can take a few seconds and freezes the main loop,
	// so show an in-progress notification first
	if (saveMode) {
		notif3dsTrigger(Notif::SavingState, Notif::Type::Success, settings3DS.GameScreen);
		notif3dsSync();
		gpu3dsFrameBegin(0, true);
		impl3dsSceneRender(true, false);
		gpu3dsFrameEnd();
	}

    bool success = saveMode ? impl3dsSaveStateSlot(settings3DS.CurrentSaveSlot) : impl3dsLoadStateSlot(settings3DS.CurrentSaveSlot);

	snd3dsResumeMixing();

	if (saveMode && success && settings3DS.SaveStateScreenshots) {
		char screenshotPath[PATH_MAX];
		screenshot.type = SCREENSHOT_SAVESTATE;
		screenshot.slot = settings3DS.CurrentSaveSlot;
		impl3dsTakeScreenshot(screenshotPath, sizeof(screenshotPath), true);
	}

	// result notification last, so the save + screenshot time doesn't eat its duration
	if (success) {
		if (!saveMode && impl3dsHasBrokenAudioStateSignature()) {
			impl3dsReportBrokenAudioQuick(false, settings3DS.CurrentSaveSlot);
		} else {
			Notif::Event event = saveMode ? Notif::SaveState : Notif::LoadState;
			notif3dsTrigger(event, Notif::Type::Success, settings3DS.GameScreen);
		}
	} else {
		char message[64];
		const char* action = saveMode ? "save into" : "load from";

		snprintf(message, sizeof(message), "Unable to %s Slot #%d!", action, settings3DS.CurrentSaveSlot);
		notif3dsTrigger(Notif::Misc, Notif::Type::Error, settings3DS.GameScreen, NOTIF_DEFAULT_DURATION, message);
	}

    skipNextFpsUpdate = true;
}

void impl3dsSaveCheats()
{
    if (!settings3DS.cheatsDirty || !settings3DS.isRomLoaded || Cheat.num_cheats == 0) return;

    char path[PATH_MAX];
    
    // try .chx first
    file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ".chx", "cheats", true);
    if (!S9xSaveCheatTextFile(path)) {
        // fallback to .cht
        file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ".cht", "cheats", true);
        S9xSaveCheatFile(path);
    }

    settings3DS.cheatsDirty = false;
}

bool impl3dsSlotHasState(int slotNumber) {
	return slotHasSavestate[slotNumber - 1];
}

void impl3dsUpdateSlotState(int slotNumber) {
    slotHasSavestate[slotNumber - 1] = impl3dsSlotHasSavestate(slotNumber);
    menu3dsMarkTabDirty(TAB_EMULATOR);
}

void impl3dsSelectSaveSlot(int direction) {
	if (direction == 1)
		settings3DS.CurrentSaveSlot = settings3DS.CurrentSaveSlot % SAVESLOTS_MAX + 1;
	else
		settings3DS.CurrentSaveSlot = settings3DS.CurrentSaveSlot <= 1 ? SAVESLOTS_MAX : settings3DS.CurrentSaveSlot - 1;

	menu3dsMarkTabDirty(TAB_EMULATOR);
	notif3dsTrigger(Notif::SlotChanged, Notif::Type::Info, settings3DS.GameScreen);
}

void impl3dsSwapJoypads() {
    Settings.SwapJoypads = Settings.SwapJoypads ? false : true;
    notif3dsTrigger(Notif::ControllerSwapped, Notif::Type::Info, settings3DS.GameScreen);
}

void impl3dsPrepareScreenshot(float scale, bool centered) {
	if (screenshot.dirty) return;

	screenshot.dirty = true;
	screenshot.scale = scale;
	screenshot.width = SNES_WIDTH * scale;
	screenshot.height = PPU.ScreenHeight * scale;

	if (centered) {
        screenshot.x = (settings3DS.GameScreenWidth - screenshot.width) / 2;
		screenshot.y = (SCREEN_HEIGHT - screenshot.height) / 2;
	} else {
        screenshot.x = settings3DS.GameScreenWidth - screenshot.width;
		screenshot.y = SCREEN_HEIGHT - screenshot.height;
	}

}

bool impl3dsTakeScreenshot(char *path, size_t bufferSize, bool renderFrame) {
	if (snd3DS.generateSilence) {
		// don't leave a savestate target sticky for the next (manual) screenshot
		impl3dsResetScreenshotTarget();
		return false;
	}

	snd3dsDrainMixing();

	// savestate screenshots are captured at half size (128x112 from 256x224)
	bool isSavestate = screenshot.type == SCREENSHOT_SAVESTATE;

	if (renderFrame) {
		impl3dsPrepareScreenshot(isSavestate ? 0.5f : 1.0f);
    	gpu3dsFrameBegin(0, true);

		if (settings3DS.Mode7BilinearFilter) {
			// screenshots are always mono and must land in SNES_MAIN
			GPU3DS.stereoEyeIOD = 0.0f;
			GPU3DS.stereoRightPass = false;
			gpu3dsDrawSnesScreen();
		}

    	impl3dsSceneRender(true, false);
		gpu3dsFrameEnd();
	}

	impl3dsGetScreenshotPath(screenshot.type, screenshot.slot, path, bufferSize);

    // Wait for the display transfer (PPF) event that C3D_FrameEnd queued.
    // Callers must ensure a frame was actually rendered before this point —
    // if no display transfer is pending, gspWaitForEvent will block forever.
    gspWaitForEvent(GSPGPU_EVENT_PPF, GPU3DS.isReal3DS);

    // Undo the buffer swap that C3D_FrameEnd performed internally
    // so gfxGetFramebuffer returns the buffer the GPU just wrote to.
    gfxScreenSwapBuffers(settings3DS.GameScreen, false);

    bool isWide = gfxIsWide();
    impl3dsInvalidateScreen(settings3DS.GameScreen, false, isWide);

    bool success = img3dsSaveScreenRegion(path, screenshot.width, screenshot.height, screenshot.x, screenshot.y, settings3DS.GameScreen, isWide);
	log3dsWrite("screenshot saved %s: %s", path, success ? "v" : "x");

	if (success && isSavestate) {
		img3dsInvalidateStateScreenshot();
	}

	screenshot.dirty = false;
	impl3dsResetScreenshotTarget();
	snd3dsResumeMixing();

	if (renderFrame) {
		GPU3DS.gameScreenBufferDesync = true;
		menu3dsSetScreenDirty();
	}

    skipNextFpsUpdate = true;

	return success;
}

//=============================================================================
// Snes9x related functions
//=============================================================================
void _splitpath (const char *path, char *drive, char *dir, char *fname, char *ext)
{
	*drive = 0;

	const char	*slash = strrchr(path, SLASH_CHAR),
				*dot   = strrchr(path, '.');

	if (dot && slash && dot < slash)
		dot = NULL;

	if (!slash)
	{
		*dir = 0;

		strcpy(fname, path);

		if (dot)
		{
			fname[dot - path] = 0;
			strcpy(ext, dot + 1);
		}
		else
			*ext = 0;
	}
	else
	{
		strcpy(dir, path);
		dir[slash - path] = 0;

		strcpy(fname, slash + 1);

		if (dot)
		{
			fname[dot - slash - 1] = 0;
			strcpy(ext, dot + 1);
		}
		else
			*ext = 0;
	}
}

void _makepath (char *path, const char *, const char *dir, const char *fname, const char *ext)
{
	if (dir && *dir)
	{
		strcpy(path, dir);
		strcat(path, SLASH_STR);
	}
	else
		*path = 0;

	strcat(path, fname);

	if (ext && *ext)
	{
		strcat(path, ".");
		strcat(path, ext);
	}
}

void S9xMessage (int type, int number, const char *message)
{
	//printf("%s\n", message);
}

bool8 S9xInitUpdate (void)
{
	return (TRUE);
}

bool8 S9xDeinitUpdate (int width, int height, bool8 sixteen_bit)
{
	return (TRUE);
}



// Synchronous save: the game is about to pause, sleep, unload or exit,
// so the freeze does not matter and the file must exist before we go on.
void S9xSaveSRAMNow (void)
{
    sram3dsDrain();   // an async write of an older copy must land first
    const u64 start = svcGetSystemTick();
    char path[PATH_MAX] = {};
    file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ".srm", "saves");
    const u64 path_done = svcGetSystemTick();
    const size_t save_size = sram_save_size_bytes(
        Memory.SRAMSize, Settings.SRTC ? SRTC_SRAM_PAD : 0);
    const u64 write_start = svcGetSystemTick();
    const bool saved = attempt_sram_save(CPU.SRAMModified, snd3DS.generateSilence, [&path]() {
        return path[0] != '\0' && Memory.SaveSRAM(path);
    });
    const u64 finished = svcGetSystemTick();
    log3dsWrite("[perf][sram] sync total=%lluus path=%lluus write=%lluus bytes=%u result=%s",
        (unsigned long long)ticks_to_microseconds(finished - start, SYSCLOCK_ARM11),
        (unsigned long long)ticks_to_microseconds(path_done - start, SYSCLOCK_ARM11),
        (unsigned long long)ticks_to_microseconds(finished - write_start, SYSCLOCK_ARM11),
        (unsigned)save_size, saved ? "ok" : "FAILED; retry pending");
}

// The periodic autosave (core timer, mid-gameplay): copy the SRAM and let
// the writer thread do the SD work (issue #59: the synchronous write
// froze the Old 3DS for 225-259 ms). If a write is still in flight the
// SRAM stays dirty and the core's timer simply fires again later.
void S9xAutoSaveSRAM (void)
{
    const u64 start = svcGetSystemTick();
    char path[PATH_MAX] = {};
    file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ".srm", "saves");
    const size_t size = Memory.PrepareSRAMSave();
    if (size == 0) {                 // nothing to save for this cart
        CPU.SRAMModified = 0;
        return;
    }
    if (path[0] == '\0' || !sram3dsRequestAsync(path, ::SRAM, size)) {
        // no writer, or one still busy: keep dirty, the timer retries
        if (!sram3dsBusy())
            S9xSaveSRAMNow();         // no thread at all: the old synchronous path
        return;
    }
    Memory.FinishSRAMSave();
    CPU.SRAMModified = 0;
    log3dsWrite("[perf][sram] queued copy=%lluus bytes=%u",
        (unsigned long long)ticks_to_microseconds(svcGetSystemTick() - start, SYSCLOCK_ARM11),
        (unsigned)size);
}

void S9xGenerateSound ()
{
}


void S9xExit (void)
{

}

void S9xSetPalette (void)
{
	return;
}


bool8 S9xOpenSoundDevice(int mode, bool8 stereo, int buffer_size)
{
	return (TRUE);
}

const char * S9xGetFilenameInc (const char *ex)
{
	static char	s[PATH_MAX + 1];
	char		drive[_MAX_DRIVE + 1], dir[_MAX_DIR + 1], fname[_MAX_FNAME + 1], ext[_MAX_EXT + 1];

	unsigned int	i = 0;
	struct stat		buf;

	_splitpath(Memory.ROMFilename, drive, dir, fname, ext);

	do {
		const char *suffix = ex ? ex : "";
		#pragma GCC diagnostic push
		#pragma GCC diagnostic ignored "-Wformat-truncation"
		int written = snprintf(s, sizeof(s), "%s/%s.%03u%s", dir, fname, i++, suffix);
		#pragma GCC diagnostic pop
		if (written < 0 || (size_t) written >= sizeof(s)) {
			s[0] = '\0';
			break;
		}
	}
	while (stat(s, &buf) == 0 && i < 1000);

	return (s);
}


bool8 S9xReadMousePosition (int which1_0_to_1, int &x, int &y, uint32 &buttons)
{
	return FALSE;
}

bool8 S9xReadSuperScopePosition (int &x, int &y, uint32 &buttons)
{
	return FALSE;
}

bool JustifierOffscreen()
{
	return 0;
}

void JustifierButtons(uint32& justifiers)
{

}

char * osd_GetPackDir(void)
{

    return NULL;
}

const char *S9xBasename (const char *f)
{
    const char *p;
    if ((p = strrchr (f, '/')) != NULL || (p = strrchr (f, '\\')) != NULL)
	return (p + 1);

    if ((p = strrchr (f, SLASH_CHAR)))
        return (p + 1);

    return (f);
}


bool8 S9xOpenSnapshotFile (const char *filename, bool8 read_only, STREAM *file)
{
    char s[PATH_MAX + 1];
    snprintf(s, PATH_MAX + 1, "%s", filename);

    if ((*file = file3dsOpen(s, read_only ? "rb" : "wb")))
    {
        return (TRUE);
    }

    return (FALSE);
}

void S9xCloseSnapshotFile (STREAM file)
{
	file3dsClose(file);
}

void S9xParseArg (char **argv, int &index, int argc)
{

}

void S9xExtraUsage ()
{

}

void S9xGraphicsMode ()
{

}
void S9xTextMode ()
{

}
void S9xSyncSpeed (void)
{
}

uint32 prevConsoleJoyPad = 0;
u32 prevConsoleButtonPressed[10];
u32 buttons3dsPressed[10];

uint32 S9xReadJoypad (int which1_0_to_4)
{
    if (which1_0_to_4 != 0) {
        return 0;
    }

    // the timeline browses frozen states; pad input must not leak into
    // the single frames it renders
    if (rewind3dsTimelineActive()) {
        return 0x80000000;
    }

	u32 keysHeld3ds = input3dsGetCurrentKeysHeld();
#ifdef PROBE_HOLD_DOWN
	// harness probe: DOWN held from frame 120 to 600 after the ROM loaded
	// (a screen transition from a parked savestate, Jorge's Zelda report)
	extern int g_probeFrames;
	if (g_probeFrames >= 120 && g_probeFrames < 600) keysHeld3ds |= KEY_DDOWN;
#endif
#ifdef PROBE_HOLD_KEY
	// harness probe: any key mask held from frame 120 to 600 (e.g. KEY_DRIGHT
	// to walk a character and look for trails in the glow spread)
	extern int g_probeFrames;
	if (g_probeFrames >= 120 && g_probeFrames < 600) keysHeld3ds |= (PROBE_HOLD_KEY);
#endif
    u32 consoleJoyPad = 0;

    if (keysHeld3ds & (settings3DS.BindCirclePad == 1 ? KEY_UP : KEY_DUP)) consoleJoyPad |= SNES_UP_MASK;
    if (keysHeld3ds & (settings3DS.BindCirclePad == 1 ? KEY_DOWN : KEY_DDOWN)) consoleJoyPad |= SNES_DOWN_MASK;
    if (keysHeld3ds & (settings3DS.BindCirclePad == 1 ? KEY_LEFT : KEY_DLEFT)) consoleJoyPad |= SNES_LEFT_MASK;
    if (keysHeld3ds & (settings3DS.BindCirclePad == 1 ? KEY_RIGHT : KEY_DRIGHT)) consoleJoyPad |= SNES_RIGHT_MASK;

	#define SET_CONSOLE_JOYPAD(i, mask, buttonMapping) 				\
		buttons3dsPressed[i] = (keysHeld3ds & mask);				\
		if (keysHeld3ds & mask) 									\
			consoleJoyPad |= 										\
				buttonMapping[i][0] |								\
				buttonMapping[i][1] |								\
				buttonMapping[i][2] |								\
				buttonMapping[i][3];								\

	if (settings3DS.UseGlobalButtonMappings)
	{
		SET_CONSOLE_JOYPAD(BTN3DS_L, KEY_L, settings3DS.GlobalButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_R, KEY_R, settings3DS.GlobalButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_A, KEY_A, settings3DS.GlobalButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_B, KEY_B, settings3DS.GlobalButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_X, KEY_X, settings3DS.GlobalButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_Y, KEY_Y, settings3DS.GlobalButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_SELECT, KEY_SELECT, settings3DS.GlobalButtonMapping);
		SET_CONSOLE_JOYPAD(BTN3DS_START, KEY_START, settings3DS.GlobalButtonMapping);
		SET_CONSOLE_JOYPAD(BTN3DS_ZL, KEY_ZL, settings3DS.GlobalButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_ZR, KEY_ZR, settings3DS.GlobalButtonMapping)
	}
	else
	{
		SET_CONSOLE_JOYPAD(BTN3DS_L, KEY_L, settings3DS.ButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_R, KEY_R, settings3DS.ButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_A, KEY_A, settings3DS.ButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_B, KEY_B, settings3DS.ButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_X, KEY_X, settings3DS.ButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_Y, KEY_Y, settings3DS.ButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_SELECT, KEY_SELECT, settings3DS.ButtonMapping);
		SET_CONSOLE_JOYPAD(BTN3DS_START, KEY_START, settings3DS.ButtonMapping);
		SET_CONSOLE_JOYPAD(BTN3DS_ZL, KEY_ZL, settings3DS.ButtonMapping)
		SET_CONSOLE_JOYPAD(BTN3DS_ZR, KEY_ZR, settings3DS.ButtonMapping)
	}


    // Handle turbo / rapid fire buttons.
    //
    std::array<int, 8> turbo = settings3DS.Turbo;
    if (settings3DS.UseGlobalTurbo)
        turbo = settings3DS.GlobalTurbo;

    #define HANDLE_TURBO(i, buttonMapping) 										\
		if (settings3DS.Turbo[i] && buttons3dsPressed[i]) { 		\
			if (!prevConsoleButtonPressed[i]) 						\
			{ 														\
				prevConsoleButtonPressed[i] = 11 - turbo[i]; 		\
			} 														\
			else 													\
			{ 														\
				prevConsoleButtonPressed[i]--; 						\
				consoleJoyPad &= ~(									\
				buttonMapping[i][0] |								\
				buttonMapping[i][1] |								\
				buttonMapping[i][2] |								\
				buttonMapping[i][3]									\
				); \
			} \
		} \


	if (settings3DS.UseGlobalButtonMappings)
	{
		HANDLE_TURBO(BTN3DS_A, settings3DS.GlobalButtonMapping);
		HANDLE_TURBO(BTN3DS_B, settings3DS.GlobalButtonMapping);
		HANDLE_TURBO(BTN3DS_X, settings3DS.GlobalButtonMapping);
		HANDLE_TURBO(BTN3DS_Y, settings3DS.GlobalButtonMapping);
		HANDLE_TURBO(BTN3DS_L, settings3DS.GlobalButtonMapping);
		HANDLE_TURBO(BTN3DS_R, settings3DS.GlobalButtonMapping);
		HANDLE_TURBO(BTN3DS_ZL, settings3DS.GlobalButtonMapping);
		HANDLE_TURBO(BTN3DS_ZR, settings3DS.GlobalButtonMapping);
	}
	else
	{
		HANDLE_TURBO(BTN3DS_A, settings3DS.ButtonMapping);
		HANDLE_TURBO(BTN3DS_B, settings3DS.ButtonMapping);
		HANDLE_TURBO(BTN3DS_X, settings3DS.ButtonMapping);
		HANDLE_TURBO(BTN3DS_Y, settings3DS.ButtonMapping);
		HANDLE_TURBO(BTN3DS_L, settings3DS.ButtonMapping);
		HANDLE_TURBO(BTN3DS_R, settings3DS.ButtonMapping);
		HANDLE_TURBO(BTN3DS_ZL, settings3DS.ButtonMapping);
		HANDLE_TURBO(BTN3DS_ZR, settings3DS.ButtonMapping);
	}

    prevConsoleJoyPad = consoleJoyPad;

    return consoleJoyPad;
}


// Glow Spread (issue #77): the glow pass drawn at a quarter of the
// resolution into this 128x64 target and magnified back with bilinear
// filtering - the 4x magnification is the blur. Allocated LAST and
// optional: VRAM is nearly full once the UI textures are in (the 2D
// render path keeps every other texture), so a short VRAM only costs the
// Spread gauge, not the boot. Its projection maps the full 512x256 SNES
// space onto the small target (bubble2k's m[8]/m[9] form kept).
void impl3dsAllocGlowTexture()
{
	GPU3DS.glowTexAvailable = false;
	const SGPUTextureConfig cfg = {
		// clamp to EDGE, not border: the composite's bilinear samples cross
		// the texture's edge by half a texel, and on the console the border
		// colour lit the first two screen rows of one eye (Jorge's shots)
		GPU_TEXTURE_MAG_FILTER(GPU_LINEAR) | GPU_TEXTURE_MIN_FILTER(GPU_LINEAR) | GPU_TEXTURE_WRAP_S(GPU_CLAMP_TO_EDGE) | GPU_TEXTURE_WRAP_T(GPU_CLAMP_TO_EDGE),
		SNES_GLOW, GPU_RGB565, 128, 64 };
	SGPUTexture *glow = &GPU3DS.textures[SNES_GLOW];
	if (!gpu3dsAllocVramTextureAndTarget(glow, &cfg)) {
		log3dsWrite("glow spread vram texture (16.00kb) not allocated: Glow Spread unavailable");
		return;
	}
	// 2 px to the left: the composite's integer texcoords sample texel
	// centres half a texel (2 screen px) late, which read as a glow leaning
	// right on the console (Jorge's screenshots: +5 px vs the life bar)
	Mtx_Ortho(&glow->projection, 2.0f, 514.0f, 0.0f, 256.0f, 0.0f, 1.0f, true);
	glow->tex.border = 0;   // and black if a border is ever read
	glow->projection.m[8] = 0.0f;
	glow->projection.m[9] = -1.0f;
	GPU3DS.glowTexAvailable = true;
	log3dsWrite("glow spread vram texture allocated (16.00kb, 128x64 RGB565)");
	// the right eye's own target (Jorge: "Persistence makes little
	// difference" - with ONE target the decay ran per pass, so each eye
	// kept a quarter of the OTHER eye's glow and the trail faded twice
	// per frame); optional, the shared target is the fallback
	GPU3DS.glowRightAvailable = false;
	SGPUTextureConfig cfgR = cfg; cfgR.id = SNES_GLOW_RIGHT;
	SGPUTexture *glowR = &GPU3DS.textures[SNES_GLOW_RIGHT];
	if (gpu3dsAllocVramTextureAndTarget(glowR, &cfgR)) {
		glowR->projection = glow->projection;
		glowR->tex.border = 0;
		GPU3DS.glowRightAvailable = true;
		log3dsWrite("glow right-eye vram texture allocated (16.00kb)");
	} else
		log3dsWrite("glow right-eye vram texture not allocated: Persistence shared between the eyes");
}
