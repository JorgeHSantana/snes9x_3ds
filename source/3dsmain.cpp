#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <vector>
#include <sys/stat.h>

#include <unistd.h>
#include <dirent.h>

#include <3ds.h>

#include "snes9x.h"
#include "cheats.h"
#include "memmap.h"
#include "gfxhw.h"

#include "3dsutils.h"
#include "3dssettings.h"
#include "3dslayeruse.h"
#include "3dsstereokey.h"
#include "3dslog.h"
#include "3dsstall.h"
#include "3dssram.h"
#include "3dstimer.h"
#include "3dsexit.h"
#include "3dsconfig.h"
#include "3dsfiles.h"
#include "3dsinput.h"
#include "3dssound.h"
#include "3dsmsu.h"
#include "perf_stats.h"
#include "3dsrewind.h"
#include "stereo_shadow.h"
#include "stereo_glow.h"
#include "screen_grade.h"
#include "3dsgithub.h"
#include "3dsupdater.h"
#include "3dsupdatenet.h"
#include "3dsmsu_ndsp.h"
#include "3dsgpu.h"
#include "3dsimpl.h"
extern uint32 g_idleSkips;   // cpuexec.cpp: idle-loop skips (idle_skip.h)
extern uint32 g_idleSkipCycles;   // cpuexec.cpp: SNES cycles those skips jumped over
extern uint32 g_apuSkips;    // apu.cpp: SPC700 idle skips
extern uint32 g_apuSleeps;   // apu.cpp: SPC700 sleeps on a proven fixed point
#include "3dsui.h"
#include "3dsui_notif.h"
#include "gpu_probe.h"
#include "effects_quality.h"
#include "cpu_mode.h"
#include "3dspmu.h"

// -DPROBE_GPU_STEP=N holds step N's mask from boot (Azahar: that the step
// draws and survives, not what it costs)
#ifdef PROBE_GPU_STEP
GpuProbeMask g_gpuProbeMask = gpu_probe_mask(PROBE_GPU_STEP);
#else
GpuProbeMask g_gpuProbeMask = { false, false, false, false, false, false, false, false, false, false, false, false, false, false, false, false };
#endif
static GpuProbeState s_gpuProbe = { false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0 };
#include "3dslcd.h"
#include "3dsui_img.h"
#include "3dsmenu.h"
#include "probecore.h"

inline std::string operator "" _s(const char* s, size_t length) {
    return std::string(s, length);
}

char romFileName[NAME_MAX + 1];
// Dev probe (armed by sdmc:/menuprobe.txt next to autoboot.txt): while the
// file exists, the emulator does an automatic menu round-trip every ~10s —
// the full pause/resume path (settings3dsUpdate included) with no input —
// to reproduce the "layers break after touching settings" bug.
// A first line "loadslot N" makes the round-trip load savestate slot N
// the way the Load Slot item does (one shot), to reproduce the MSU-1
// music going silent after a menu state load (Jorge, 2026-11-07).
static int  g_menuProbeCountdown = 0;
static bool g_menuProbeActive = false;
static bool g_menuProbeArmed = false;
static int  g_menuProbeLoadSlot = 0;

bool slotLoaded = false;

const char* hotkeysData[HOTKEYS_COUNT][3];

static bool cfgFileAvailable[2]; // global config, game config
static u32 lastLoadedRomCRC = 0;
static const DirectoryEntry* selectedEntry = nullptr;

// static globals to prevent heap fragmentation and speed up menu access.
// note: not thread-safe, but safe here due to sequential menu/emulator execution
static std::vector<SMenuTab> menuTabs;
static std::vector<DirectoryEntry> entries;

// file menu scroll offset per directory level: pushed on the way down, restored on the way back up
static std::vector<int> fileMenuScrollStack;

static const int hotkeyDisplayOrder[HOTKEYS_COUNT] = {
    HOTKEY_OPEN_MENU,
    HOTKEY_FAST_FORWARD_TOGGLE,
    HOTKEY_FAST_FORWARD_HOLD,
    HOTKEY_REWIND_HOLD,
    HOTKEY_SWAP_CONTROLLERS,
    HOTKEY_SCREENSHOT,
    HOTKEY_QUICK_SAVE,
    HOTKEY_QUICK_LOAD,
    HOTKEY_SAVE_SLOT_NEXT,
    HOTKEY_SAVE_SLOT_PREV
};

extern SCheatData Cheat;

bool ResetHotkeyIfNecessary(int index, bool cpadBindingEnabled) {
    if (!cpadBindingEnabled)
        return false;

    ::ButtonMapping<1>& val = settings3DS.UseGlobalEmuControlKeys ? settings3DS.GlobalButtonHotkeys[index] : settings3DS.ButtonHotkeys[index];
    if (val.MappingBitmasks[0] == static_cast<int>(KEY_CPAD_UP) ||
        val.MappingBitmasks[0] == static_cast<int>(KEY_CPAD_DOWN) ||
        val.MappingBitmasks[0] == static_cast<int>(KEY_CPAD_LEFT) ||
        val.MappingBitmasks[0] == static_cast<int>(KEY_CPAD_RIGHT)) {
        val.SetSingleMapping(0);
        return true;
    }
    return false;
}

//----------------------------------------------------------------------
// Menu options
//----------------------------------------------------------------------

namespace {
    template <typename T>
    bool CheckAndUpdate( T& oldValue, const T& newValue ) {
        if (oldValue != newValue) {
            settings3DS.isDirty = true;
            oldValue = newValue;
            return true;
        }
        return false;
    }

    bool CheckAndUpdateToggle( bool& oldValue, const int& newValue ) {
        return CheckAndUpdate(oldValue, static_cast<bool>(newValue));
    }

    void AddMenuDialogOption(std::vector<SMenuItem>& items, int value, const std::string& text, const std::string& description = ""_s) {
        items.emplace_back(nullptr, MenuItemType::Action, text, description, value);
    }

    void AddMenuDisabledOption(std::vector<SMenuItem>& items, const std::string& text, int value = -1) {
        items.emplace_back(nullptr, MenuItemType::Disabled, text, ""_s, value);
    }

    void AddMenuHeader1(std::vector<SMenuItem>& items, const std::string& text) {
        items.emplace_back(nullptr, MenuItemType::Header1, text, ""_s);
    }

    void AddMenuHeader2(std::vector<SMenuItem>& items, const std::string& text) {
        // breathing room before every section header, unless the previous
        // item already provides it (a manual blank line or another header)
        if (!items.empty()) {
            const SMenuItem& prev = items.back();
            bool alreadySpaced =
                (prev.Type == MenuItemType::Disabled && prev.Text.empty()) ||
                prev.Type == MenuItemType::Header1;
            if (!alreadySpaced)
                items.emplace_back(nullptr, MenuItemType::Disabled, ""_s, ""_s);
        }
        items.emplace_back(nullptr, MenuItemType::Header2, text, ""_s);
    }

    void AddMenuCheckbox(std::vector<SMenuItem>& items, const std::string& text, int value, std::function<void(int)> callback) {
        items.emplace_back(callback, MenuItemType::Checkbox, text, ""_s, value);
    }

    void AddMenuRadio(std::vector<SMenuItem>& items, const std::string& text, int value, std::function<void(int)> callback) {
        items.emplace_back(callback, MenuItemType::Radio, text, ""_s, value);
    }

    // focusZoneCue: depth gauges dim their value when it leaves the stereo
    // focus zone (the layer will receive Depth Blur)
    void AddMenuGauge(std::vector<SMenuItem>& items, const std::string& text, int min, int max, int value, std::function<void(int)> callback, bool showValue = false, bool focusZoneCue = false) {
        items.emplace_back(callback, MenuItemType::Gauge, text, focusZoneCue ? "2"_s : (showValue ? "1"_s : ""_s), value, min, max);
    }

    void AddMenuPicker(std::vector<SMenuItem>& items, const std::string& text, const std::string& description, const std::vector<SMenuItem>& options, int value, int dialogType, bool showSelectedOptionInMenu, std::function<void(int)> callback) {
        items.emplace_back(callback, MenuItemType::Picker, text, ""_s, value, showSelectedOptionInMenu ? 1 : 0, 0, description, options, dialogType);
    }
}

// the two Auto modes side by side; the stored values (0 Auto, 1 Full,
// 2 Light, 3 Auto with Off) stay as they are in settings.cfg
static std::vector<SMenuItem> makeBlurQualityOptions() {
    std::vector<SMenuItem> items;
    AddMenuDialogOption(items, 0, "Auto (Full, Light under load)"_s, ""_s);
    AddMenuDialogOption(items, 3, "Auto (Full, Light, Off under load)"_s, ""_s);
    AddMenuDialogOption(items, 1, "Full (two ghosts)"_s, ""_s);
    AddMenuDialogOption(items, 2, "Light (one, faster)"_s, ""_s);
    return items;
}

std::vector<SMenuItem> makePickerOptions(const std::vector<std::string>& options) {
    std::vector<SMenuItem> items;
    items.reserve(options.size());

    for (size_t i = 0; i < options.size(); i++) {
        AddMenuDialogOption(items, static_cast<int>(i), options[i], ""_s);
    }

    return items;
}

std::vector<SMenuItem> makeOptionsForResetConfig() {
    std::vector<SMenuItem> items;
    items.reserve(4);

    AddMenuDialogOption(items, 0, "None"_s, ""_s);

    if (cfgFileAvailable[0]) {
        AddMenuDialogOption(items, 1, "Global"_s, "settings.cfg"_s);
    }
     
    if (cfgFileAvailable[1]) {
        char gameConfigFilename[128];
        char basename[NAME_MAX + 1];
        utils3dsGetBasename(Memory.ROMFilename, basename, sizeof(basename), false);

        if (strlen(basename) > 38) {
            snprintf(gameConfigFilename, sizeof(gameConfigFilename), "%.38s..%s", basename, ".cfg");
        } else {
            snprintf(gameConfigFilename, sizeof(gameConfigFilename), "%s%s", basename, ".cfg");
        }

        AddMenuDialogOption(items, 2, "Game"_s, gameConfigFilename);
    }

    if (cfgFileAvailable[0] && cfgFileAvailable[1]) {
        AddMenuDialogOption(items, 3, "Both"_s, ""_s);
    }
    
    return items;
}

const std::vector<SMenuItem>& makeOptionsForOk() {
    static std::vector<SMenuItem> items;

    if (items.empty()) {
        items.reserve(1);
        const char* options[] = { "OK" };
        AddMenuDialogOption(items, 0, options[0], ""_s);
    }

    return items;
}

const std::vector<SMenuItem>& makeOptionsForGameThumbnail() {
    static std::vector<SMenuItem> items;

    if (items.empty()) {
        const char* options[] = { "None", "Boxart", "Title", "Gameplay" };
        int count = MAX_THUMB_TYPES + 1;
        items.reserve(count);
        
        AddMenuDialogOption(items, 0, options[0], "");
        
        for (int i = 1; i < count; i++) {
            char typeName[32];
            snprintf(typeName, sizeof(typeName), "%s", options[i]);
            typeName[0] = (char)(tolower(typeName[0]));

            if (file3dsThumbnailsAvailableByType(typeName)) {
                AddMenuDialogOption(items, i, options[i], "");
            } else {
                AddMenuDisabledOption(items, options[i]);
            }
        }
    }

    return items;
}

std::vector<SMenuItem> makeOptionsForFileMenu(std::vector<FileMenuOption>& options, const char* selectedFileName) {
    std::vector<SMenuItem> items;
    options.clear();

    // set default Directory
    if (strcmp(settings3DS.defaultDir, file3dsGetCurrentDir()) != 0) {
        AddMenuDialogOption(items, options.size(), "Set current directory as default", "");
        options.push_back(FileMenuOption::SetDefaultDir);
    }

    // reset default Directory
    if (settings3DS.defaultDir[0]) {
        char label[64];
        char dirStr[PATH_MAX];
        snprintf(dirStr, sizeof(dirStr), "%s", settings3DS.defaultDir);
        
        size_t len = strlen(dirStr);
        if (len > 28) {
            snprintf(label, sizeof(label), "...%s", dirStr + (len - 28));
        } else {
            snprintf(label, sizeof(label), "%s", dirStr);
        }

        AddMenuDialogOption(items, options.size(), "Reset default directory", label);
        options.push_back(FileMenuOption::ResetDefaultDir);
    }

    // rebuild cache
    char cachePath[PATH_MAX];
    file3dsGetCurrentDirCacheName(cachePath, sizeof(cachePath));
    
    if (IsFileExists(cachePath)) {
        char optionTitle[128];
        const char* dateStr = file3dsGetCurrentDirCacheDate();

        if (dateStr && dateStr[0]) {
            snprintf(optionTitle, sizeof(optionTitle), "Refresh ROM List (cached: %s)", dateStr);
        } else {
            snprintf(optionTitle, sizeof(optionTitle), "Refresh ROM List");
        }
        
        AddMenuDialogOption(items, options.size(), optionTitle, "");
        options.push_back(FileMenuOption::RescanDir);
    }

    // random game
    if (file3dsGetCurrentDirRomCount() > 1) {
        AddMenuDialogOption(items, options.size(), "Select random game in current directory", "");
        options.push_back(FileMenuOption::RandomGame);
    }

    // delete Game
    if (selectedFileName && selectedFileName[0] != '\0') {
        AddMenuDialogOption(items, options.size(), "Delete selected game", "");
        options.push_back(FileMenuOption::DeleteGame);
    }

    return items;
}

bool confirmDialog(SMenuTab& dialogTab, bool& isDialog, int& currentMenuTab, std::vector<SMenuTab>& menuTabs, const std::string& title, const std::string& message, bool fade, bool hideAfter, int textLines = -1) {
    int result = menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, title, message, Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn, makePickerOptions({ "Yes", "No" }), 1, fade, textLines);

    if (hideAfter) {
        menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs, fade);
    }

    return result == 0;
}

// 3DS Mode (issue #16): New = 804 MHz + L2 cache, Old = 268 MHz without,
// and two test modes with one switch each (cpu_mode.h). PTMSYSM drives both
// bits explicitly; osSetSpeedupEnable is the fallback, and since it cannot
// split them the setting is rewritten to the mode that is really in force.
static void apply3dsMode(int mode)
{
    if (!settings3DS.isNew3DS) return;
    mode = cpu_mode_clamp(mode);
    bool exact = false;
    if (R_SUCCEEDED(ptmSysmInit())) {
        exact = R_SUCCEEDED(PTMSYSM_ConfigureNew3DSCPU(cpu_mode_ptm_bits(mode)));
        ptmSysmExit();
    }
    if (!exact) {
        mode = cpu_mode_fallback(mode);
        osSetSpeedupEnable(mode == CPU_MODE_NEW);
    }
    settings3DS.Overclock = mode;
    log3dsWrite("[cpu] %s%s", cpu_mode_label(mode), exact ? "" : " (ptm:sysm unavailable)");
}

static void menuCheckForUpdates(std::vector<SMenuTab>& menuTabs, int& currentMenuTab);
static void menuSendToGithub(std::vector<SMenuTab>& menuTabs, int& currentMenuTab, int kind);

void makeEmulatorMenu(std::vector<SMenuItem>& items, std::vector<SMenuTab>& menuTabs, int& currentMenuTab) {
    items.clear();

    if (settings3DS.isRomLoaded) {
        AddMenuHeader1(items, "CURRENT GAME"_s);
        items.emplace_back([](int val) {        
            GPU3DS.emulatorState = EMUSTATE_EMULATE;
        }, MenuItemType::Action, "  Resume"_s, ""_s);


        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab;
            bool isDialog = false;
            bool confirmed = confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Reset Console", "This will restart the game. Are you sure?", true, true);

            if (confirmed) {
                impl3dsResetConsole();
                GPU3DS.emulatorState = EMUSTATE_EMULATE;
            }
        }, MenuItemType::Action, "  Reset"_s, ""_s);

        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab;
            bool isDialog = false;
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "ROM Info", menu3dsGetRomInfo(), Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, makeOptionsForOk(), -1, true, 10);
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        }, MenuItemType::Action, "  ROM Info"_s, ""_s);

        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab;
            bool isDialog = false;
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Screenshot", "Saving screenshot...", Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, std::vector<SMenuItem>());

            char path[PATH_MAX];

            if (impl3dsTakeScreenshot(path, sizeof(path), true))
            {
                char message[PATH_MAX];
                const size_t maxPathLen = sizeof(message) - strlen("Screenshot saved to ") - 1;
                snprintf(message, sizeof(message), "Screenshot saved to %.*s", (int)maxPathLen, path);
                menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Screenshot", message, Themes[static_cast<int>(settings3DS.Theme)].dialogColorSuccess, makeOptionsForOk(), -1, false);
            }
            else
                menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Screenshot", "Failed to save screenshot!", Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn, makeOptionsForOk(), -1, false);
                        
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);

        }, MenuItemType::Action, "  Take Screenshot"_s, ""_s);

        AddMenuHeader2(items, "Save and Load"_s);

        char slotInfo[32];

        for (int slot = 1; slot <= SAVESLOTS_MAX; ++slot) {
            bool hasState = impl3dsSlotHasState(slot);
            bool isCurrent = (slot == settings3DS.CurrentSaveSlot);
            RadioState state = hasState
                ? (isCurrent ? RADIO_ACTIVE_CHECKED : RADIO_ACTIVE)
                : (isCurrent ? RADIO_INACTIVE_CHECKED : RADIO_INACTIVE);
            snprintf(slotInfo, sizeof(slotInfo), "  Save Slot #%d", slot);

            AddMenuRadio(items, slotInfo, state,
                [slot, &menuTabs, &currentMenuTab](int) {
                    SMenuTab dialogTab;
                    bool isDialog = false;
                    bool result;

                    if (impl3dsHasBrokenAudioStateSignature()) {
                        char tag[32];
                        char path[PATH_MAX], ext[16];
                        snprintf(tag, sizeof(tag), "save-menu slot=%d", slot);
                        snprintf(ext, sizeof(ext), ".%d.frz", slot);
                        file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ext, "savestates");
                        impl3dsLogBrokenAudioSignatureContext(tag, path);

                        bool forceSave = confirmDialog(
                            dialogTab, isDialog, currentMenuTab, menuTabs,
                            "Savestates",
                            "Possible SPC audio issue detected. Resuming game briefly and trying again is recommended. Save anyway?",
                            true, false
                        );

                        if (!forceSave) {
                            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
                            return;
                        }
                    }

                    bool stateUsed = impl3dsSlotHasState(slot);

                    if (stateUsed) {
                        char confirmMessage[64];
                        snprintf(confirmMessage, sizeof(confirmMessage), "Are you sure to overwrite save slot #%d?", slot);
                        bool confirmed = confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Savestates", confirmMessage, true, false);

                        if (!confirmed) {
                            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);

                            return;
                        }
                    }
                    
                    char statusMessage[64];
                    snprintf(statusMessage, sizeof(statusMessage), "Saving into slot #%d", slot);

                    menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Savestates", statusMessage, Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, std::vector<SMenuItem>(), -1, !stateUsed);
                    result = impl3dsSaveStateSlot(slot);

                    if (!result) {
                        snprintf(statusMessage, sizeof(statusMessage), "Saving into slot #%d failed.", slot);
                        menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Savestates", statusMessage, Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn, makeOptionsForOk(), -1, false);
                        menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
                    }
                    else
                    {
                        if (settings3DS.SaveStateScreenshots) {
                            char screenshotPath[PATH_MAX];
                            screenshot.type = SCREENSHOT_SAVESTATE;
                            screenshot.slot = slot;
                            impl3dsTakeScreenshot(screenshotPath, sizeof(screenshotPath), true);
                        }

                        snprintf(statusMessage, sizeof(statusMessage), "Saving into slot #%d completed.", slot);
                        menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Savestates", statusMessage, Themes[static_cast<int>(settings3DS.Theme)].dialogColorSuccess, makeOptionsForOk(), -1, false);
                        menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
                        CheckAndUpdate( settings3DS.CurrentSaveSlot, slot );
                    }
                }
            );
        }
        AddMenuDisabledOption(items, ""_s);

        for (int slot = 1; slot <= SAVESLOTS_MAX; ++slot) {
            bool hasState = impl3dsSlotHasState(slot);
            snprintf(slotInfo, sizeof(slotInfo), "  Load Slot #%d", slot);

            items.emplace_back([slot, &menuTabs, &currentMenuTab](int val) {
                // Fence the mixer out while msu1_restore closes/reopens files
                // (same fence impl3dsQuickSaveLoad uses). Safe here: menu entry
                // already resumed mixing, so no drain is active to nest with.
                snd3dsDrainMixing();
                bool result = impl3dsLoadStateSlot(slot);
                snd3dsResumeMixing();
                if (!result) {
                    SMenuTab dialogTab;
                    bool isDialog = false;
                    
                    char errorMessage[64];
                    snprintf(errorMessage, sizeof(errorMessage), "Unable to load slot #%d!", slot);

                    menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Savestate failure", errorMessage, Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn, makeOptionsForOk());
                    menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
                } else {
                    // current slot changed -> rebuild so the checkmark moves on reopen
                    if (CheckAndUpdate( settings3DS.CurrentSaveSlot, slot ))
                        menu3dsMarkTabDirty(TAB_EMULATOR);
                    slotLoaded = true;
                    GPU3DS.emulatorState = EMUSTATE_EMULATE;
                }
            }, hasState ? MenuItemType::Action : MenuItemType::Disabled, slotInfo, ""_s);
        }
        AddMenuDisabledOption(items, ""_s);

    }

    AddMenuHeader1(items, "APPEARANCE"_s);

    const char* gameThumbnailMessage = 
        "Thumbnail type. Download latest *.cache files from\n"
        "github.com/matbo87/snes9x_3ds-assets and place\n"
        "them into 3ds/snes9x_3ds/thumbnails on your SD card.";

    AddMenuPicker(items, "  Game Thumbnail"_s, gameThumbnailMessage, makeOptionsForGameThumbnail(), static_cast<int>(settings3DS.GameThumbnailType), DIALOG_TYPE_INFO, true,
        []( int val ) { 
            if (!CheckAndUpdate(settings3DS.GameThumbnailType, static_cast<Setting::ThumbnailMode>(val))) {
                return;
            }
            
            img3dsSetThumbMode();
        });

    std::vector<std::string>themeNames;

    for (int i = 0; i < TOTALTHEMECOUNT; i++) {
        themeNames.emplace_back(std::string(Themes[i].Name));
    }

    AddMenuPicker(items, "  Theme"_s, "The theme used for the user interface."_s, makePickerOptions(themeNames), static_cast<int>(settings3DS.Theme), DIALOG_TYPE_INFO, true,
        []( int val ) { CheckAndUpdate(settings3DS.Theme, static_cast<Setting::Theme>(val)); });


    AddMenuPicker(items, "  Font"_s, "The font used for the user interface."_s, makePickerOptions({"Tempesta", "Ronda", "Arial"}), static_cast<int>(settings3DS.Font), DIALOG_TYPE_INFO, true,
        []( int val ) { if ( CheckAndUpdate( settings3DS.Font, static_cast<Setting::Font>(val) ) ) { ui3dsSetFont(); } });

    AddMenuPicker(items, "  Game Screen"_s, "Play your games on top or bottom screen"_s, makePickerOptions({"Top", "Bottom"}), settings3DS.GameScreen, DIALOG_TYPE_INFO, true,
        [&menuTabs, &currentMenuTab]( int val ) { 
            if (!CheckAndUpdate(settings3DS.GameScreen, (gfxScreen_t)val)) {
                return;
            }

            SMenuTab dialogTab;
            bool isDialog = false;
            
            menu3dsHideMenu(dialogTab, isDialog, currentMenuTab, menuTabs);
            
            // screen swap requires framebuffer format update on both screens
            menu3dsSetScreenDirty(true, true);
            ui3dsSetScreenLayout();
            menu3dsMarkTabDirty(TAB_EMULATOR);
            if (settings3DS.isRomLoaded) {
                menu3dsMarkTabDirty(TAB_SETTINGS);
            }

            log3dsWrite("screen swapped");
        });

    // 3D on/off and intensity are the physical slider's job: 0 = exact 2D,
    // anything above scales the effect analogically up to the full range.

    // 3DS Mode (issue #16): one switch for clock + L2 cache. Old 3DS/2DS
    // hardware has nothing to configure, so the option only shows on New.
    if (settings3DS.isNew3DS) {
        AddMenuPicker(items, "  3DS Mode"_s,
            "New: 804 MHz CPU + L2 cache - full speed\n(recommended). Old: 268 MHz, no L2 - useful\nto preview how a game runs on an Old 3DS.\nTest: one switch each, for performance logs."_s,
            makePickerOptions({"Old 3DS (268 MHz)", "New 3DS (804 MHz + L2)", "Test: 268 MHz + L2", "Test: 804 MHz, no L2"}), settings3DS.Overclock, DIALOG_TYPE_INFO, true,
            []( int val ) {
                if (CheckAndUpdate(settings3DS.Overclock, val))
                    apply3dsMode(val);
            });
    }

    AddMenuDisabledOption(items, ""_s);
    // global save preferences live outside the CURRENT GAME block (Jorge's
    // report): Auto Load must be switchable BEFORE a game is opened
    AddMenuHeader1(items, "SAVESTATES"_s);
    AddMenuCheckbox(items, "  Auto Save / Auto Load"_s, settings3DS.AutoSaveLoad,
        []( int val ) { CheckAndUpdateToggle( settings3DS.AutoSaveLoad, val ); });
    items.back().PickerDescription = "Saves the game when the menu opens, on HOME,\nlid close and exit; loads that save when the\ngame starts. This is the global switch.";
    AddMenuCheckbox(items, "  Create screenshot when saving"_s, settings3DS.SaveStateScreenshots,
        []( int val ) {
            bool wasEnabled = settings3DS.SaveStateScreenshots;
            if (CheckAndUpdateToggle( settings3DS.SaveStateScreenshots, val )) {
                if (settings3DS.SaveStateScreenshots) {
                    impl3dsEnsureStateScreenshotDir();
                } else if (wasEnabled) {
                    impl3dsDeleteStateScreenshots();
                }
            }
        });
    items.back().PickerDescription = "Creates a screenshot alongside each savestate.\nDisabling this removes existing savestate\nscreenshots, but does not delete the savestates.";

    AddMenuDisabledOption(items, ""_s);
    AddMenuHeader1(items, "REWIND"_s);

    AddMenuPicker(items, "  Recording"_s,
        "Records gameplay in the background so the timeline\ncan jump back to any recent moment. Disable to\nreclaim the memory and skip the captures."_s,
        makePickerOptions({"Disabled", "Enabled"}), settings3DS.RewindEnabled, DIALOG_TYPE_INFO, true,
        []( int val ) {
            if (CheckAndUpdate(settings3DS.RewindEnabled, val) && !settings3DS.RewindEnabled)
                rewind3dsFinalize();   // the tooltip's "reclaim the memory"
        });

    AddMenuPicker(items, "  Max History"_s,
        "How far back the timeline reaches. Maximum depends\non the console and the game: up to ~1.5 min on\nNew 3DS (0.5s steps), ~1 min on Old 3DS (2s steps)."_s,
        makePickerOptions({"30 seconds", "1 minute", "Maximum"}), settings3DS.RewindMaxWindow, DIALOG_TYPE_INFO, true,
        []( int val ) { CheckAndUpdate(settings3DS.RewindMaxWindow, val); });

    AddMenuPicker(items, "  Capture Patience"_s,
        "How long a due capture may wait for an idle frame.\nThe idleness bar lowers as the wait grows, and at\nthe limit the capture happens regardless. Idle frames\nonly: never forced - no capture hiccup in a heavy\nstretch, at the cost of a thinner history there."_s,
        makePickerOptions({"1 second", "2 seconds", "4 seconds", "8 seconds", "Idle frames only"}), settings3DS.RewindMaxWait, DIALOG_TYPE_INFO, true,
        []( int val ) { CheckAndUpdate(settings3DS.RewindMaxWait, val); });

    AddMenuPicker(items, "  Resume Countdown"_s,
        "The 3..2..1 shown before play resumes from a rewound\nmoment, so your hands can get back to the controller."_s,
        makePickerOptions({"Off", "250 ms steps", "500 ms steps", "1 s steps"}), settings3DS.RewindCountdown, DIALOG_TYPE_INFO, true,
        []( int val ) { CheckAndUpdate(settings3DS.RewindCountdown, val); });

    if (settings3DS.isRomLoaded) {
        // B inside the timeline returns here (docs/rewind-v2-spec.md)
        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            if (rewind3dsCount() == 0) {
                SMenuTab dialogTab;
                bool isDialog = false;
                menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Rewind",
                    settings3DS.RewindEnabled
                        ? "No rewind history yet. Play for a moment\nand try again."
                        : "Rewind is disabled. Enable it in this tab\nto record gameplay.",
                    Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, makeOptionsForOk(), -1, false);
                menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
                return;
            }
            rewind3dsRequestTimelineFromMenu();
            GPU3DS.emulatorState = EMUSTATE_EMULATE;
        }, MenuItemType::Action, "  Open Timeline"_s, ""_s);
    }

    AddMenuDisabledOption(items, ""_s);

    AddMenuHeader1(items, "UPDATES"_s);
    {
        char buildLine[80];
        snprintf(buildLine, sizeof(buildLine), "%s%s, %s)",
                 settings3dsGetAppVersion("  This build: v", " ("),
                 updater3dsRunningSha(), updater3dsIsCia() ? "CIA" : "3DSX");
        items.emplace_back(nullptr, MenuItemType::Textarea, std::string(buildLine), ""_s);
    }
    AddMenuCheckbox(items, "  Check on Startup"_s, settings3DS.UpdateAutoCheck,
        []( int val ) { CheckAndUpdateToggle( settings3DS.UpdateAutoCheck, val ); });
    items.emplace_back([&menuTabs, &currentMenuTab](int val) {
        menuCheckForUpdates(menuTabs, currentMenuTab);
    }, MenuItemType::Action, "  Check for Updates Now"_s, ""_s);

    AddMenuDisabledOption(items, ""_s);

    AddMenuHeader1(items, "OTHERS"_s);

    AddMenuCheckbox(items, "  Enable Logging (use when issues occur)"_s, settings3DS.LogFileEnabled,
        []( int val ) { CheckAndUpdateToggle( settings3DS.LogFileEnabled, val ); });
    items.back().PickerDescription = "Creates a session log in 3ds/snes9x_3ds\nfor troubleshooting. Restart the emulator\nafter changing this setting.";
    // Test switch for performance logs (pmu_profile.h): reads the ARM11's
    // cache and TLB counters around the SNES core, which takes a routine
    // run in supervisor mode through Luma3DS. Only offered where Luma3DS
    // answers, and never saved: off at every start.
    {
        u32 lumaVersion = 0;
        if (pmu3dsAvailable(&lumaVersion)) {
            AddMenuCheckbox(items, "  Test: CPU cache counters in the log"_s, g_pmuTestOn,
                [lumaVersion]( int val ) {
                    if (!CheckAndUpdateToggle( g_pmuTestOn, val )) return;
                    pmu_profile_reset(&g_pmuProf);
                    pmu3dsCensusRestart();
                    gpu3dsPmuCensus(g_pmuTestOn, pmu_profile_p3d_mode(&g_pmuProf) == PMU_P3D_CALLBACK);
                    if (g_pmuTestOn) {
                        log3dsWrite("[pmu] counters on (Luma3DS %u.%u.%u)", (unsigned)(lumaVersion >> 24), (unsigned)((lumaVersion >> 16) & 0xff), (unsigned)((lumaVersion >> 8) & 0xff));
                        u32 cacheType = 0, control = 0, auxControl = 0;
                        pmu3dsConfig(&cacheType, &control, &auxControl);
                        log3dsWrite("[pmu] cache type register %08x, control %08x, auxiliary control %08x",
                            (unsigned)cacheType, (unsigned)control, (unsigned)auxControl);
                    } else {
                        pmu3dsStop();
                        log3dsWrite("[pmu] counters off");
                    }
                });
            items.back().PickerDescription = "For performance logs. Reads the processor's\ncache and TLB counters each frame, with a\nroutine that runs in kernel mode (Luma3DS).\nNeeds logging on. Off again at every start.";
        }
    }
    // issue #80: only with sd:/3ds/snes9x_3ds/github.env (token + issue URL)
    if (github3dsAvailable()) {
        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            menuSendToGithub(menuTabs, currentMenuTab, 0);
        }, MenuItemType::Action, "  Send Log to GitHub"_s, ""_s);
        items.back().PickerDescription = "Posts the end of the current session log\nas a comment on the issue named in\ngithub.env.";
        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            menuSendToGithub(menuTabs, currentMenuTab, 1);
        }, MenuItemType::Action, "  Send Crash Dump to GitHub"_s, ""_s);
        items.back().PickerDescription = "Posts the newest Luma crash dump\n(sd:/luma/dumps/arm11) as a comment on\nthe issue named in github.env.";
        if (settings3DS.isRomLoaded) {
            items.emplace_back([&menuTabs, &currentMenuTab](int val) {
                menuSendToGithub(menuTabs, currentMenuTab, 2);
            }, MenuItemType::Action, "  Send Screenshot to GitHub"_s, ""_s);
            items.back().PickerDescription = "Posts the paused top screen, left and\nright eye, as PNG (base64) comments on\nthe issue named in github.env.";
        }
    }
    AddMenuDisabledOption(items, ""_s);

    if (cfgFileAvailable[0] || cfgFileAvailable[1]) {
        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            char resetConfigDescription[NAME_MAX + 1];
            snprintf(
                resetConfigDescription, sizeof(resetConfigDescription), 
                "Restore default settings%s.", 
                (cfgFileAvailable[1] ? " and/or remove current game config" : "")
            );
            
            SMenuTab dialogTab;
            bool isDialog = false;
            int option = menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Reset config"_s, resetConfigDescription, Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn, makeOptionsForResetConfig());
            
            // "None" selected or B pressed
            if (option <= 0) {
                menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);

                return;
            }

            // 1=Global, 2=Game, 3=Both
            bool resetGlobal = (option == 1 || option == 3);
            bool resetGame   = (option == 2 || option == 3);

            if (resetGlobal) {
                settings3dsResetGlobalDefaults();
                cfgFileAvailable[0] = false;

                // config reset may change GameScreen — both screens need framebuffer format update
                menu3dsHideMenu(dialogTab, isDialog, currentMenuTab, menuTabs);
                menu3dsSetScreenDirty(true, true);
                ui3dsSetFont(); 
                ui3dsSetScreenLayout();
            }

            if (resetGame) {
                settings3dsResetGameDefaults();
                cfgFileAvailable[1] = false;
            }

            settings3dsUpdate(resetGame);
            settings3DS.isDirty = true;

            // mark all tabs dirty
            for (int i = 0; i < TAB_DIRTY_COUNT; i++)
                settings3DS.menuTabDirty[i] = true;                
        }, MenuItemType::Action, "  Reset Config"_s, ""_s);
    }

    AddMenuPicker(items, "  Quit Emulator"_s, "Are you sure you want to quit?", makePickerOptions({ "Yes", "No" }), 1, DIALOG_TYPE_WARN, false,
        []( int val ) { if ( val == 0 ) { GPU3DS.emulatorState = EMUSTATE_END; } });

    AddMenuDisabledOption(items, ""_s);
    std::string info = std::string(settings3dsGetAppVersion("  Snes9x for 3DS v")) + " \x0b7 github.com/JorgeHSantana/snes9x_3ds";
    AddMenuDisabledOption(items, info);
}

const std::vector<SMenuItem>& makeOptionsForOnScreenDisplay() {
    static std::vector<SMenuItem> items;

    if (items.empty()) {
        items.reserve(4);
        AddMenuDialogOption(items, static_cast<int>(Setting::AssetMode::None), "None"_s,              ""_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::AssetMode::Default), "Standard"_s,          "Uses _default.png, falls back to built-in"_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::AssetMode::Adaptive), "Adaptive"_s,         "Uses <game>.png, falls back to Standard"_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::AssetMode::CustomOnly), "Custom Only"_s,    "Uses <game>.png only, no fallback"_s);
    }
    
    return items;
}

std::vector<SMenuItem> makeOptionsForStretch() {
    std::vector<SMenuItem> items;
    items.reserve(6);

    AddMenuDialogOption(items, static_cast<int>(Setting::ScreenStretch::None), "No Stretch"_s,                   "Pixel Perfect (256x224)"_s);
    AddMenuDialogOption(items, static_cast<int>(Setting::ScreenStretch::Aspect_4_3), "4:3 Aspect"_s,             "Stretch width only to 298"_s);
    AddMenuDialogOption(items, static_cast<int>(Setting::ScreenStretch::CrtAspect), "CRT Aspect"_s,              "Stretch width only to 292 (8:7 PAR)"_s);
    AddMenuDialogOption(items, static_cast<int>(Setting::ScreenStretch::Fit_4_3), "4:3 Fit"_s,                   "Stretch to 320x240"_s);
    AddMenuDialogOption(items, static_cast<int>(Setting::ScreenStretch::Fit_8_7), "8:7 Fit"_s,                   "Stretch to 274x240"_s);

    if (settings3DS.GameScreen == GFX_TOP) {
        AddMenuDialogOption(items, static_cast<int>(Setting::ScreenStretch::Full), "Fullscreen"_s,               "Stretch to 400x240");
    }

    return items;
}

std::vector<SMenuItem> makeOptionsForEnhancedResolution() {
    std::vector<SMenuItem> items;
    items.reserve(3);

    // "2x Screen" (wide 800px panel) only exists on a wide-capable device's top screen.
    if (gpu3dsIsWideAvailable() && settings3DS.GameScreen == GFX_TOP) {
        AddMenuDialogOption(items, static_cast<int>(Setting::EnhancedResolution::Off),        "Off"_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::EnhancedResolution::Standard),   "Standard"_s,   "Slightly sharper, keeps 3D"_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::EnhancedResolution::Wide), "2x Screen"_s,  "Most detail, disables 3D"_s);
    } else {
        AddMenuDialogOption(items, static_cast<int>(Setting::EnhancedResolution::Off),      "Off"_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::EnhancedResolution::Standard), "On"_s);
    }

    return items;
}


const std::vector<SMenuItem>& makeOptionsForButtonMapping() {
    static std::vector<SMenuItem> items;

    if (items.empty()) {
        items.reserve(9);
        
        AddMenuDialogOption(items, 0,                      "-"_s);
        AddMenuDialogOption(items, SNES_A_MASK,            "SNES A Button"_s);
        AddMenuDialogOption(items, SNES_B_MASK,            "SNES B Button"_s);
        AddMenuDialogOption(items, SNES_X_MASK,            "SNES X Button"_s);
        AddMenuDialogOption(items, SNES_Y_MASK,            "SNES Y Button"_s);
        AddMenuDialogOption(items, SNES_TL_MASK,           "SNES L Button"_s);
        AddMenuDialogOption(items, SNES_TR_MASK,           "SNES R Button"_s);
        AddMenuDialogOption(items, SNES_SELECT_MASK,       "SNES SELECT Button"_s);
        AddMenuDialogOption(items, SNES_START_MASK,        "SNES START Button"_s);
    }
    
    return items;
}

std::vector<SMenuItem> makeOptionsFor3DSButtonMapping() {
    std::vector<SMenuItem> items;
    items.reserve(17);

    AddMenuDialogOption(items, 0,                                   "-"_s);
    
	if(settings3DS.isNew3DS) {        
        AddMenuDialogOption(items, static_cast<int>(KEY_ZL),            "ZL Button"_s);
        AddMenuDialogOption(items, static_cast<int>(KEY_ZR),            "ZR Button"_s);
    }

    if ((!settings3DS.UseGlobalButtonMappings && !settings3DS.BindCirclePad) || (settings3DS.UseGlobalButtonMappings && !settings3DS.GlobalBindCirclePad)) {
        AddMenuDialogOption(items, static_cast<int>(KEY_CPAD_UP),            "Circle Pad Up"_s);
        AddMenuDialogOption(items, static_cast<int>(KEY_CPAD_DOWN),            "Circle Pad Down"_s);
        AddMenuDialogOption(items, static_cast<int>(KEY_CPAD_LEFT),            "Circle Pad Left"_s);
        AddMenuDialogOption(items, static_cast<int>(KEY_CPAD_RIGHT),            "Circle Pad Right"_s);
    }

	if(settings3DS.isNew3DS) {
        AddMenuDialogOption(items, static_cast<int>(KEY_CSTICK_UP),            "C-stick Up"_s);
        AddMenuDialogOption(items, static_cast<int>(KEY_CSTICK_DOWN),            "C-stick Down"_s);
        AddMenuDialogOption(items, static_cast<int>(KEY_CSTICK_LEFT),            "C-stick Left"_s);
        AddMenuDialogOption(items, static_cast<int>(KEY_CSTICK_RIGHT),            "C-stick Right"_s);
    }

    AddMenuDialogOption(items, static_cast<int>(KEY_A),             "3DS A Button"_s);
    AddMenuDialogOption(items, static_cast<int>(KEY_B),             "3DS B Button"_s);
    AddMenuDialogOption(items, static_cast<int>(KEY_X),             "3DS X Button"_s);
    AddMenuDialogOption(items, static_cast<int>(KEY_Y),             "3DS Y Button"_s);
    AddMenuDialogOption(items, static_cast<int>(KEY_L),             "3DS L Button"_s);
    AddMenuDialogOption(items, static_cast<int>(KEY_R),             "3DS R Button"_s);

    return items;
}

const std::vector<SMenuItem>& makeOptionsForFrameRate() {
    static std::vector<SMenuItem> items;
    if (items.empty()) {
        items.reserve(2);
        AddMenuDialogOption(items, static_cast<int>(Setting::Framerate::UseRomRegion), "Auto (Game Default)"_s, ""_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::Framerate::ForceFps60),   "Force 60 FPS"_s, ""_s);
    }
    return items;
}

const std::vector<SMenuItem>& makeOptionsForFrameSync() {
    static std::vector<SMenuItem> items;
    if (items.empty()) {
        items.reserve(2);
        AddMenuDialogOption(items, static_cast<int>(Setting::FrameSync::VBlank), "VBlank Sync"_s, ""_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::FrameSync::Sleep),  "Sleep Sync"_s, ""_s);
    }
    return items;
}

const std::vector<SMenuItem>& makeOptionsForAutoSaveSRAMDelay() {
    static std::vector<SMenuItem> items;
    if (items.empty()) {
        items.reserve(4);
        AddMenuDialogOption(items, 1, "1 second"_s, ""_s);
        AddMenuDialogOption(items, 2, "10 seconds"_s, ""_s);
        AddMenuDialogOption(items, 3, "60 seconds"_s, ""_s);
        AddMenuDialogOption(items, 4, "Disabled"_s,   ""_s);
    }
    return items;
}

const std::vector<SMenuItem>& makeOptionsForInFramePaletteChanges() {
    static std::vector<SMenuItem> items;
    if (items.empty()) {
        items.reserve(3);
        AddMenuDialogOption(items, 1, "Enabled"_s,          "Best (slower)"_s);
        AddMenuDialogOption(items, 2, "Disabled Style 1"_s, "Faster than \"Enabled\" (start palette)"_s);
        AddMenuDialogOption(items, 3, "Disabled Style 2"_s, "Faster than \"Enabled\" (final palette)"_s);
    }
    return items;
}

const std::vector<SMenuItem>& makeOptionsForScreenFilter() {
    static std::vector<SMenuItem> items;
    if (items.empty()) {
        items.reserve(3);
        AddMenuDialogOption(items, static_cast<int>(Setting::ScreenFilter::Sharp), "Sharp"_s, "Crisp pixels"_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::ScreenFilter::Smooth), "Smooth"_s, "Soft edges"_s);
        AddMenuDialogOption(items, static_cast<int>(Setting::ScreenFilter::Balanced), "Balanced"_s, "Crisp + soft blend"_s);
    }
    return items;
}


// which profile the stereo gauges edit: -1 = Default (the flat fields)
static int s_stereoEditIdx = -1;
void settingsResetStereo3D();
void settingsLoadStereo3D();
void settingsSaveStereo3D();
void settingsSaveStereo3DDefault();

// tiny copy helper for the .3d <-> .3d.bak snapshots (files are a few KB)
static bool stereoCopyFile(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }

    char buf[1024];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    }
    if (ferror(in)) ok = false;

    fclose(in);
    return fclose(out) == 0 && ok;
}

// <RootDir>/<dir>/<key>.3d - key = the ROM's header title (shareable
// across filenames, see 3dsstereokey.h), falling back to the ROM filename
// when the header has nothing to key on
static void stereo3dGamePath(char *out, size_t n, const char *dir)
{
    char key[ROM_NAME_LEN + 1];
    if (stereo3dKeyFromRomName(Memory.ROMName, key, sizeof(key)) > 0)
        snprintf(out, n, "%s/%s/%s.3d", settings3DS.RootDir, dir, key);
    else
        file3dsGetRelatedPath(Memory.ROMFilename, out, n, ".3d", dir);
}

// the filename-keyed path older builds used; read for migration only
static void stereo3dLegacyPath(char *out, size_t n, const char *dir)
{
    file3dsGetRelatedPath(Memory.ROMFilename, out, n, ".3d", dir);
}

// true when the game's file exists at the current key, copying a
// filename-keyed file from older builds into place first if that is all
// there is (the legacy file stays untouched)
static bool stereo3dMigrateLegacy(const char *path, const char *dir)
{
    if (path[0] != '\0' && IsFileExists(path))
        return true;
    char legacy[PATH_MAX];
    stereo3dLegacyPath(legacy, sizeof(legacy), dir);
    if (legacy[0] == '\0' || strcmp(legacy, path) == 0 || !IsFileExists(legacy))
        return false;
    bool ok = stereoCopyFile(legacy, path);
    log3dsWrite("[stereo3d] migrated %s -> %s (%s)", legacy, path, ok ? "ok" : "FAILED");
    return ok;
}

static int *stereoEditDepthP1(int layer) {
    if (s_stereoEditIdx >= 0 && s_stereoEditIdx < settings3DS.StereoProfilesCount)
        return &settings3DS.StereoProfiles[s_stereoEditIdx].DepthP1[layer];
    return &settings3DS.StereoDepthP1[layer];
}

static int *stereoEditDepth(int layer) {
    if (s_stereoEditIdx >= 0 && s_stereoEditIdx < settings3DS.StereoProfilesCount)
        return &settings3DS.StereoProfiles[s_stereoEditIdx].Depth[layer];
    return &settings3DS.StereoDepth[layer];
}
// sprite priorities 2/3 (issue #60): 0/1 ride Depth/DepthP1[4] like the BGs
static int *stereoEditDepthOBJHi(int which) {
    if (s_stereoEditIdx >= 0 && s_stereoEditIdx < settings3DS.StereoProfilesCount)
        return &settings3DS.StereoProfiles[s_stereoEditIdx].DepthOBJHi[which];
    return &settings3DS.StereoDepthOBJHi[which];
}
static bool s_stereoPreviewDirty = false;   // the 3D tab's preview must re-render (a field changed)
static void stereo3dRestorePausedLook();
static int *stereoEditField(int which) {
    if (s_stereoEditIdx >= 0 && s_stereoEditIdx < settings3DS.StereoProfilesCount) {
        S9xSettings3DS::SStereoProfile *p = &settings3DS.StereoProfiles[s_stereoEditIdx];
        switch (which) {
            case 0: return &p->Fade;      case 1: return &p->Haze;
            case 2: return &p->Blur;      case 3: return &p->FocusBack;
            case 4: return &p->FocusFront; case 6: return &p->Mode7Persp;
            case 7: return &p->Mode7Fx;
            case 8: return &p->ShadowRows;  case 9: return &p->ShadowX;  case 10: return &p->ShadowY;  case 11: return &p->ShadowColor;  case 13: return &p->ShadowAlpha;  case 14: return &p->ShadowFade;  case 12: return &p->ShadowSoft;  case 15: return &p->ShadowQuality;
            case 16: return &p->GlowRows;  case 17: return &p->GlowThresh;  case 18: return &p->GlowStrength;  case 19: return &p->GlowSoft;  case 20: return &p->GlowColor;  case 21: return &p->GlowPal;  case 22: return &p->GlowSpread;  case 23: return &p->GlowSource;  case 24: return &p->GlowPersist;  case 26: return &p->GlowQuality;  case 27: return &p->GlowRelative;
            default: return &p->EdgeMode;
        }
    }
    switch (which) {
        case 0: return &settings3DS.StereoFade;      case 1: return &settings3DS.StereoHaze;
        case 2: return &settings3DS.StereoBlur;      case 3: return &settings3DS.StereoFocusBack;
        case 4: return &settings3DS.StereoFocusFront; case 6: return &settings3DS.StereoMode7Persp;
        case 7: return &settings3DS.StereoMode7Fx;
        case 8: return &settings3DS.StereoShadowRows;  case 9: return &settings3DS.StereoShadowX;  case 10: return &settings3DS.StereoShadowY;  case 11: return &settings3DS.StereoShadowColor;  case 13: return &settings3DS.StereoShadowAlpha;  case 14: return &settings3DS.StereoShadowFade;  case 12: return &settings3DS.StereoShadowSoft;  case 15: return &settings3DS.StereoShadowQuality;
        case 16: return &settings3DS.StereoGlowRows;  case 17: return &settings3DS.StereoGlowThresh;  case 18: return &settings3DS.StereoGlowStrength;  case 19: return &settings3DS.StereoGlowSoft;  case 20: return &settings3DS.StereoGlowColor;  case 21: return &settings3DS.StereoGlowPal;  case 22: return &settings3DS.StereoGlowSpread;  case 23: return &settings3DS.StereoGlowSource;  case 24: return &settings3DS.StereoGlowPersist;  case 26: return &settings3DS.StereoGlowQuality;  case 27: return &settings3DS.StereoGlowRelative;
        default: return &settings3DS.StereoEdgeMode;
    }
}

//----------------------------------------------------------------------
// Self-updater UI (issue #64). The check result from the boot-time auto
// check parks here until showMenu can put a dialog on screen.
//----------------------------------------------------------------------
static bool s_bootAutoCheckPending = false;

// Live download feedback: the transfer callback repaints the progress
// dialog every couple of percent.
// The network runs on a worker thread (issue #64, Jorge's report: the
// whole console froze during transfers); the main thread keeps drawing
// the dialog, reads B, and composes progress from these shared fields.
struct UpdateWorker
{
    // job
    bool                    applyMode;      // false = check
    bool                    autoRule;       // check: never cross channels
    int                     channel;
    Update3dsRelease        release;        // apply input
    // results
    Update3dsCheck          check;
    const char*             applyError;
    // live state (worker writes, ui reads; cancel goes the other way)
    volatile unsigned       done;
    volatile unsigned       total;
    volatile bool           cancel;
    volatile bool           finished;
};
static UpdateWorker s_updWorker;

static bool updWorkerKeepGoing()
{
    return !s_updWorker.cancel;
}

bool emulatorLoadRom();
static void emulatorUnloadRom();
static bool emulatorResumeParked(const char* romPath);

static bool updWorkerProgress(void*, unsigned done, unsigned total)
{
    s_updWorker.done = done;
    s_updWorker.total = total;
    return !s_updWorker.cancel;
}

static void updWorkerThreadFn(void*)
{
    u64 t0 = osGetTime();
    log3dsFlush();
    if (!update3dsNetInit())
    {
        snprintf(s_updWorker.check.error, sizeof(s_updWorker.check.error),
                 "network unavailable: %s", update3dsNetLastError());
        s_updWorker.applyError = "network unavailable";
        s_updWorker.finished = true;
        return;
    }
    log3dsWrite("[upd] net ready in %ums", (unsigned)(osGetTime() - t0));

    update3dsNetSetCancelPoll(updWorkerKeepGoing);
    if (s_updWorker.applyMode)
        s_updWorker.applyError =
            updater3dsApply(s_updWorker.release, updWorkerProgress, NULL);
    else if (s_updWorker.autoRule)
        updater3dsAutoCheck(s_updWorker.channel, s_updWorker.check);
    else
        updater3dsCheck(s_updWorker.channel, s_updWorker.check);
    update3dsNetSetCancelPoll(NULL);
    s_updWorker.finished = true;
}

// Spawns the worker and animates the dialog until it finishes. B sets
// the cancel flag; the transfer aborts on its next poll.
static void menuRunUpdateWorker(std::vector<SMenuTab>& menuTabs,
                                int& currentMenuTab, const char* title,
                                const char* checkText, bool withBar)
{
    SMenuTab dialogTab;
    bool isDialog = false;
    int infoColor = Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo;

    s_updWorker.done = s_updWorker.total = 0;
    s_updWorker.cancel = false;
    s_updWorker.finished = false;
    s_updWorker.applyError = NULL;
    memset(&s_updWorker.check, 0, sizeof(s_updWorker.check));

    menu3dsShowProgressDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
        title, checkText, infoColor, withBar ? 0 : -1);

    // 64KB stack: the mbedtls handshake alone wants a good chunk of it.
    // Priority sits one notch below the ACTUAL main thread, queried at
    // runtime - a hardcoded number risks starving the UI on hardware if
    // main's priority is not the assumed default.
    s32 mainPrio = 0x30;
    svcGetThreadPriority(&mainPrio, CUR_THREAD_HANDLE);
    Thread th = threadCreate(updWorkerThreadFn, NULL, 0x10000,
                             (int)mainPrio + 1, -2, false);
    u64 startMs = osGetTime();
    while (th != NULL && !s_updWorker.finished)
    {
        if (!aptMainLoop())
            break;
        hidScanInput();
        if (hidKeysDown() & KEY_B)
            s_updWorker.cancel = true;

        char line[96];
        int pct = -1;
        if (withBar)
        {
            unsigned done = s_updWorker.done, total = s_updWorker.total;
            pct = (total > 0)
                ? (int)((unsigned long long)done * 100u / total) : 0;
            u64 elapsedMs = osGetTime() - startMs;
            unsigned kbps = (elapsedMs > 0)
                ? (unsigned)(((unsigned long long)done * 1000u) / elapsedMs / 1024u)
                : 0;
            if (pct >= 100)
                // done downloading (verify/stage now) - a transfer speed
                // no longer means anything, hide it (Jorge's polish)
                snprintf(line, sizeof(line),
                         "Downloading the new build... %d%%\n%s",
                         pct,
                         s_updWorker.cancel ? "Cancelling..." : "Press B to cancel.");
            else
                snprintf(line, sizeof(line),
                         "Downloading the new build... %d%% (%u KB/s)\n%s",
                         pct, kbps,
                         s_updWorker.cancel ? "Cancelling..." : "Press B to cancel.");
        }
        else
        {
            snprintf(line, sizeof(line), "%s\n%s", checkText,
                     s_updWorker.cancel ? "Cancelling..." : "Press B to cancel.");
        }
        menu3dsShowProgressDialog(dialogTab, isDialog, currentMenuTab,
            menuTabs, title, line, infoColor, pct);
    }
    if (th != NULL)
    {
        while (!s_updWorker.finished)
            svcSleepThread(10000000LL);      // apt quit: let it wind down
        threadJoin(th, U64_MAX);
        threadFree(th);
    }
    menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
}

// Offers 'chk' (a completed, update-available check), then downloads and
// applies on consent. Runs inside the menu loop like any Action handler.
static void menuOfferUpdate(std::vector<SMenuTab>& menuTabs, int& currentMenuTab,
                            const Update3dsCheck& chk)
{
    SMenuTab dialogTab;
    bool isDialog = false;

    bool nightly = strcmp(chk.release.tag, "nightly-latest") == 0;
    char date[16];
    update3dsReleaseDate(chk.release, date, sizeof(date));
    char text[128];
    if (nightly)
        snprintf(text, sizeof(text),
                 "%s > %s%s%s%s\nDownload and install now?",
                 updater3dsRunningSha(), chk.release.sha,
                 date[0] != 0 ? " (" : "", date, date[0] != 0 ? ")" : "");
    else
    {
        // stable speaks version language; the running side answers in
        // kind (v2.0 > v2.1) unless it IS that version - then it is a
        // nightly of it, and the sha does the talking (88s23f > v2.1)
        char ver[16];
        update3dsReleaseVersion(chk.release, ver, sizeof(ver));
        const char* runningVer = settings3dsGetAppVersion("", "");
        if (ver[0] != 0 && strcmp(runningVer, ver) != 0)
            snprintf(text, sizeof(text),
                     "v%s > v%s%s%s%s\nDownload and install now?",
                     runningVer, ver,
                     date[0] != 0 ? " (" : "", date, date[0] != 0 ? ")" : "");
        else if (ver[0] != 0)
            snprintf(text, sizeof(text),
                     "%s > v%s%s%s%s\nDownload and install now?",
                     updater3dsRunningSha(), ver,
                     date[0] != 0 ? " (" : "", date, date[0] != 0 ? ")" : "");
        else
            snprintf(text, sizeof(text),
                     "%s > Stable %.24s\nDownload and install now?",
                     updater3dsRunningSha(),
                     date[0] != 0 ? date : chk.release.tag);
    }
    if (!confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
                       "Update Available", text, true, true, 3))
        return;

    // A loaded game made updates fail in the field (issue #66). Jorge's
    // flow: park the session in a savestate on SD, free the big buffers
    // so the download has the machine to itself, and let the NEXT launch
    // (the new build) resume the game right where it was.
    char resumeState[PATH_MAX] = {0};
    char resumeRom[PATH_MAX] = {0};
    bool  resumeArmed = false;
    if (settings3DS.isRomLoaded)
    {
        file3dsGetRelatedPath(Memory.ROMFilename, resumeState,
                              sizeof(resumeState), ".update.frz", "savestates");
        resumeArmed = resumeState[0] != 0 && impl3dsSaveState(resumeState);
        if (!resumeArmed)
            resumeState[0] = 0;
        snprintf(resumeRom, sizeof(resumeRom), "%s", Memory.ROMFilename);
        // Jorge's flow (issue #73): the game leaves entirely - sound and
        // MSU-1 threads, MSU buffers, rewind pools - so the download has
        // the heap and the SD to itself. It comes back from the parked
        // state right after, unless the user exits into the new build.
        if (resumeArmed)
            emulatorUnloadRom();
        else
            rewind3dsFinalize();   // could not park: at least free the pools
    }

    s_updWorker.applyMode = true;
    s_updWorker.release = chk.release;
    menuRunUpdateWorker(menuTabs, currentMenuTab, "Updating",
                        "Downloading the new build...", true);
    const char* err = s_updWorker.applyError;

    if (err != NULL)
    {
        if (resumeArmed)
            emulatorResumeParked(resumeRom);   // nothing changed: back to the game
        if (strcmp(err, "cancelled") == 0)
            return;                     // user pressed B - just leave
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "Update failed:\n%s\nNothing was changed.", err);
        menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
            "Update Failed", msg,
            Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn,
            makeOptionsForOk(), -1, true, 4);
        menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        return;
    }

    CheckAndUpdate(settings3DS.UpdateChannel,
                   (int)(strcmp(chk.release.tag, "nightly-latest") == 0
                       ? UPDATE3DS_CHANNEL_NIGHTLY : UPDATE3DS_CHANNEL_STABLE));

    if (confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
            "Update Installed",
            resumeArmed
                ? "Installed. It runs on the next launch and\nthis game resumes right where it is.\nExit now? (No: keep playing this version.)"
                : "The new version runs on the next launch.\nExit the emulator now?",
            true, true, -1))   // -1: sized to the wrapped text (the 3-line hint clipped the resume variant)
    {
        if (resumeArmed)
        {
            // one-shot marker: the next boot loads this ROM + its
            // .update.frz and the session continues seamlessly
            char markerPath[PATH_MAX];
            snprintf(markerPath, sizeof(markerPath), "%s/update-resume.txt",
                     settings3DS.RootDir);
            FILE* m = fopen(markerPath, "w");
            if (m != NULL)
            {
                fprintf(m, "%s\n", resumeRom);
                fclose(m);
            }
        }
        GPU3DS.emulatorState = EMUSTATE_END;
    }
    else if (resumeArmed)
    {
        // staying on this version: the game comes back right here (the
        // parked state is consumed, so a future launch cannot teleport
        // back in time)
        emulatorResumeParked(resumeRom);
    }
}

// Startup auto check (issue #64): same dialog as the manual path, but
// follows the running build's own channel and stays silent unless an
// update is actually there - a boot never nags.
static void menuAutoCheckForUpdates(std::vector<SMenuTab>& menuTabs, int& currentMenuTab)
{
    s_updWorker.applyMode = false;
    s_updWorker.autoRule = true;
    s_updWorker.channel = settings3DS.UpdateChannel;
    menuRunUpdateWorker(menuTabs, currentMenuTab, "Updates",
                        "Checking for updates...", false);
    if (s_updWorker.cancel)
        return;
    Update3dsCheck chk = s_updWorker.check;

    if (chk.ok && chk.updateAvailable)
        menuOfferUpdate(menuTabs, currentMenuTab, chk);
}

// "Check for Updates Now" - the interactive path.
static void menuCheckForUpdates(std::vector<SMenuTab>& menuTabs, int& currentMenuTab)
{
    SMenuTab dialogTab;
    bool isDialog = false;
    int infoColor = Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo;

    std::vector<SMenuItem> channelItems;
    AddMenuDialogOption(channelItems, UPDATE3DS_CHANNEL_STABLE,
                        "Stable (Recommended)"_s, "Tested releases"_s);
    AddMenuDialogOption(channelItems, UPDATE3DS_CHANNEL_NIGHTLY,
                        "Nightly"_s, "Newest build, may be unstable"_s);
    int channel = menu3dsShowDialog(dialogTab, isDialog, currentMenuTab,
        menuTabs, "Updates", "Update from which channel?", infoColor,
        channelItems, settings3DS.UpdateChannel, true, 2);
    menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
    if (channel < 0)
        return;
    CheckAndUpdate(settings3DS.UpdateChannel, channel);

    s_updWorker.applyMode = false;
    s_updWorker.autoRule = false;
    s_updWorker.channel = settings3DS.UpdateChannel;
    menuRunUpdateWorker(menuTabs, currentMenuTab, "Updates",
                        "Checking for updates...", false);
    if (s_updWorker.cancel)
        return;
    Update3dsCheck chk = s_updWorker.check;

    if (!chk.ok)
    {
        if (strstr(chk.error, "cancel") != NULL)
            return;                     // user pressed B - just leave
        char msg[160];
        snprintf(msg, sizeof(msg), "Could not check for updates:\n%s", chk.error);
        menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
            "Updates", msg,
            Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn,
            makeOptionsForOk(), -1, true, 3);
        menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        return;
    }

    if (!chk.updateAvailable)
    {
        char msg[160];
        if (settings3DS.UpdateChannel == UPDATE3DS_CHANNEL_NIGHTLY)
            snprintf(msg, sizeof(msg),
                     "You are on the latest nightly build (%s).",
                     updater3dsRunningSha());
        else
            snprintf(msg, sizeof(msg),
                     "You are on the latest stable build.");
        menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
            "Updates", msg, infoColor, makeOptionsForOk(), -1, true, 2);
        menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        return;
    }

    menuOfferUpdate(menuTabs, currentMenuTab, chk);
}

// Send log / crash dump (issue #80): the post runs on a worker thread
// like the updater's transfers; the main thread keeps the dialog alive.
struct GithubWorker { int kind; char detail[256]; const char* error; volatile bool finished; };   // kind: 0 log, 1 crash dump, 2 screenshot
static GithubWorker s_ghWorker;
static void ghWorkerThreadFn(void*)
{
    if (s_ghWorker.kind == 2) s_ghWorker.error = github3dsSendScreens(s_ghWorker.detail, sizeof(s_ghWorker.detail));
    else s_ghWorker.error = github3dsSend(s_ghWorker.kind == 1, s_ghWorker.detail, sizeof(s_ghWorker.detail));
    s_ghWorker.finished = true;
}

static void menuSendToGithub(std::vector<SMenuTab>& menuTabs, int& currentMenuTab, int kind)
{
    SMenuTab dialogTab;
    bool isDialog = false;
    int infoColor = Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo;
    const char* title = kind == 2 ? "Send Screenshot" : kind == 1 ? "Send Crash Dump" : "Send Log";
    const char* working = kind == 2 ? "Posting the top screen (both eyes) to GitHub..." : kind == 1 ? "Posting the newest crash dump to GitHub..." : "Posting the session log to GitHub...";

    if (kind == 2) {
        // the capture needs the GPU: main thread, before the worker
        char cerr[256];
        if (!github3dsCaptureScreens(cerr, sizeof(cerr))) {
            char msg[400]; snprintf(msg, sizeof(msg), "Not sent: %s", cerr);
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, title, msg,
                Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn, makeOptionsForOk(), -1, true, 2);
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
            return;
        }
    }
    s_ghWorker.kind = kind;
    s_ghWorker.detail[0] = '\0';
    s_ghWorker.error = NULL;
    s_ghWorker.finished = false;
    menu3dsShowProgressDialog(dialogTab, isDialog, currentMenuTab, menuTabs, title, working, infoColor, -1);
    s32 mainPrio = 0x30;
    svcGetThreadPriority(&mainPrio, CUR_THREAD_HANDLE);
    Thread th = threadCreate(ghWorkerThreadFn, NULL, 0x10000, (int)mainPrio + 1, -2, false);
    if (th == NULL) { s_ghWorker.error = "could not start the worker"; s_ghWorker.finished = true; }
    while (!s_ghWorker.finished)
    {
        if (!aptMainLoop()) break;
        hidScanInput();
        menu3dsShowProgressDialog(dialogTab, isDialog, currentMenuTab, menuTabs, title, working, infoColor, -1);
    }
    if (th != NULL)
    {
        while (!s_ghWorker.finished) svcSleepThread(10000000LL);
        threadJoin(th, U64_MAX);
        threadFree(th);
    }
    menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);

    char msg[400];
    if (s_ghWorker.error == NULL)
        snprintf(msg, sizeof(msg), "Posted.\n%s", s_ghWorker.detail);
    else if (s_ghWorker.detail[0])
        snprintf(msg, sizeof(msg), "Not sent: %s\n%s", s_ghWorker.error, s_ghWorker.detail);
    else
        snprintf(msg, sizeof(msg), "Not sent: %s", s_ghWorker.error);
    menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, title, msg,
        s_ghWorker.error == NULL ? infoColor : Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn,
        makeOptionsForOk(), -1, true, 3);
    menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
}

void makeOptionMenu(std::vector<SMenuItem>& items, std::vector<SMenuTab>& menuTabs, int& currentMenuTab) {
    items.clear();

    AddMenuHeader1(items, "GENERAL SETTINGS"_s);
    AddMenuHeader2(items, "Video"_s);
    AddMenuPicker(items, "  Scaling"_s, "Sets how the picture fills the screen. Stretched modes\npair well with Enhanced Resolution for a sharper look."_s, makeOptionsForStretch(), static_cast<int>(settings3DS.ScreenStretch), DIALOG_TYPE_INFO, true,
                  []( int val ) { 
                    if (CheckAndUpdate( settings3DS.ScreenStretch, static_cast<Setting::ScreenStretch>(val) )) { 
                        settings3dsApplyScreenStretch(); 
                        menu3dsSetScreenDirty(); 
                    } 
                });
    
    AddMenuPicker(items, "  Scale Filter"_s, "Applies when the game screen is stretched/zoomed in.\n\"Sharp\" may distort details,\n\"Balanced\" has minor performance impact."_s,
        makeOptionsForScreenFilter(), static_cast<int>(settings3DS.ScreenFilter), DIALOG_TYPE_INFO, true,
        []( int val ) {
            if (CheckAndUpdate(settings3DS.ScreenFilter, static_cast<Setting::ScreenFilter>(val))) {
                menu3dsSetScreenDirty();
            }
        });


    bool wideOptionAvailable = gpu3dsIsWideAvailable() && settings3DS.GameScreen == GFX_TOP;
    // preserve wide setting when switching game screen to bottom screen,
    // show it as Standard/On in picker
    int enhancedResolutionValue = static_cast<int>(settings3DS.EnhancedResolution);
    if (!wideOptionAvailable && settings3DS.EnhancedResolution == Setting::EnhancedResolution::Wide)
        enhancedResolutionValue = static_cast<int>(Setting::EnhancedResolution::Standard);

    AddMenuPicker(items, "  Enhanced Resolution"_s,
        wideOptionAvailable
            ? "Renders at higher resolution for a sharper, more\ndetailed picture. Recommended when stretched modes\nare used. 2x Screen has most performance impact."_s
            : "Sharpens the picture slightly, when stretched modes are used.\nLittle effect at \"No Stretch\"."_s,
        makeOptionsForEnhancedResolution(), enhancedResolutionValue, DIALOG_TYPE_INFO, true,
        []( int val ) {
            if (CheckAndUpdate( settings3DS.EnhancedResolution, static_cast<Setting::EnhancedResolution>(val) )) {
                GPU3DSExt.render2x.dirty = true;
                // 2x Screen takes over from 3D; rebuild so the 3D row shows/hides
                menu3dsMarkTabDirty(TAB_EMULATOR);
                menu3dsSetScreenDirty(true, true);
            }
        });

    AddMenuCheckbox(items, "  Crop & Overscan"_s, settings3DS.CropEnabled,
        []( int val ) {
            bool wasShown = settings3DS.CropEnabled;
            if (CheckAndUpdateToggle(settings3DS.CropEnabled, val)) {
                bool isShown = settings3DS.CropEnabled;
                if (isShown) {
                    settings3DS.CropTop = 8;
                    settings3DS.CropBottom = 8;
                    settings3DS.Overscan = true;
                } else {
                    settings3DS.CropTop = 0;
                    settings3DS.CropBottom = 0;
                    settings3DS.Overscan = false;
                }
                menu3dsSetScreenDirty();
                if (wasShown != isShown)
                    menu3dsMarkTabDirty(TAB_SETTINGS);
            }
        });

    if (settings3DS.CropEnabled) {
        AddMenuGauge(items, "  Crop Top Scanlines"_s, 0, 32, settings3DS.CropTop,
                        []( int val ) { if (CheckAndUpdate(settings3DS.CropTop, val)) menu3dsSetScreenDirty(); }, true);
        AddMenuGauge(items, "  Crop Bottom Scanlines"_s, 0, 32, settings3DS.CropBottom,
                        []( int val ) { if (CheckAndUpdate(settings3DS.CropBottom, val)) menu3dsSetScreenDirty(); }, true);
        AddMenuCheckbox(items, "  Overscan (zoom to fit height)"_s, settings3DS.Overscan,
            []( int val ) { if (CheckAndUpdateToggle(settings3DS.Overscan, val)) menu3dsSetScreenDirty(); });
    }

        
    AddMenuDisabledOption(items, ""_s);
    AddMenuHeader2(items, "On-Screen Display"_s);

    AddMenuGauge(items, "  Scanlines"_s, 0, SCANLINE_INTENSITY_MAX, settings3DS.ScanlineIntensity,
        []( int val ) {
            if (CheckAndUpdate(settings3DS.ScanlineIntensity, val)) {
                img3dsUpdateScanlineTexture();
                menu3dsSetScreenDirty();
            }
        });

    AddMenuPicker(items, "  Game Screen Overlay"_s, "506x256px recommended for Auto-Fit Bezel support.\npath = \"/3ds/snes9x3ds/overlays/\".\nTrimmed filename (e.g. Axelay.png) or _default.png."_s, 
        makeOptionsForOnScreenDisplay(), static_cast<int>(settings3DS.GameOverlay), DIALOG_TYPE_INFO, true,
                  []( int val ) {
                    bool wasShown = settings3DS.GameOverlay != Setting::AssetMode::None;
                    if (CheckAndUpdate( settings3DS.GameOverlay, static_cast<Setting::AssetMode>(val) )) {
                        impl3dsUpdateUiAssets();
                        menu3dsSetScreenDirty();
                        
                        bool isShown = settings3DS.GameOverlay != Setting::AssetMode::None;
                        if (wasShown != isShown)
                            menu3dsMarkTabDirty(TAB_SETTINGS);
                    }
                }
            );

    if (settings3DS.GameOverlay != Setting::AssetMode::None) {
        AddMenuCheckbox(items, "  Auto-Fit Bezel (based on \"Video Scaling\")", settings3DS.GameOverlayAutoFit,
            []( int val ) { if (CheckAndUpdateToggle( settings3DS.GameOverlayAutoFit, val )) menu3dsSetScreenDirty(); });
    }



    AddMenuPicker(items, "  Game Screen BG"_s, "Max 448x256px image behind game, shifted by 3D.\npath = \"/3ds/snes9x3ds/backgrounds/game_screen/\".\nTrimmed filename (e.g. Axelay.png) or _default.png."_s,
        makeOptionsForOnScreenDisplay(), static_cast<int>(settings3DS.GameScreenBg), DIALOG_TYPE_INFO, true,
                    []( int val ) {
                        bool wasShown = settings3DS.GameScreenBg != Setting::AssetMode::None;
                        if (CheckAndUpdate(settings3DS.GameScreenBg, static_cast<Setting::AssetMode>(val))) {
                            impl3dsUpdateUiAssets();
                            menu3dsSetScreenDirty();
                            
                            bool isShown = settings3DS.GameScreenBg != Setting::AssetMode::None;
                            if (wasShown != isShown)
                                menu3dsMarkTabDirty(TAB_SETTINGS);
                        }
                    }
                );

    if (settings3DS.GameScreenBg != Setting::AssetMode::None) {
        AddMenuGauge(items, "  Game Screen BG Opacity"_s, 1, OPACITY_STEPS, settings3DS.GameScreenBgOpacity,
                        []( int val ) { if (CheckAndUpdate( settings3DS.GameScreenBgOpacity, val )) menu3dsSetScreenDirty(); });
    }

    AddMenuPicker(items, "  Second Screen BG"_s, "Max 400x240px image shown on the second screen.\npath = \"/3ds/snes9x3ds/backgrounds/second_screen/\".\nTrimmed filename (e.g. Axelay.png) or _default.png."_s,
        makeOptionsForOnScreenDisplay(), static_cast<int>(settings3DS.SecondScreenBg), DIALOG_TYPE_INFO, true,
                    []( int val ) {
                        bool wasShown = settings3DS.SecondScreenBg != Setting::AssetMode::None;
                        if (CheckAndUpdate(settings3DS.SecondScreenBg, static_cast<Setting::AssetMode>(val))) {
                            
                            bool isShown = settings3DS.SecondScreenBg != Setting::AssetMode::None;
                            if (wasShown != isShown)
                                menu3dsMarkTabDirty(TAB_SETTINGS);
                        }
                    }
                );

    if (settings3DS.SecondScreenBg != Setting::AssetMode::None) {
        AddMenuGauge(items, "  Second Screen BG Opacity"_s, 1, OPACITY_STEPS, settings3DS.SecondScreenBgOpacity,
                        []( int val ) { CheckAndUpdate( settings3DS.SecondScreenBgOpacity, val ); });
    }

    AddMenuCheckbox(items, "  Show FPS", settings3DS.ShowFPS,
        []( int val ) { CheckAndUpdateToggle( settings3DS.ShowFPS, val ); });

    AddMenuDisabledOption(items, ""_s);

    AddMenuHeader1(items, "GAME-SPECIFIC SETTINGS"_s);
    // Performance (Jorge, 2026-11-07): everything that trades looks or
    // accuracy for frame time in one place - the frame pacing, the idle
    // skip, the three effect Auto controllers behind one picker, and the
    // GPU cost probe that says what each piece costs
    AddMenuHeader2(items, "Performance"_s);
    AddMenuPicker(items, "  Frameskip"_s, "Try changing this if the game runs slow. Skipping frames helps it run faster, but less smooth."_s, 
        makePickerOptions({"Disabled", "Enabled (max 1 frame)", "Enabled (max 2 frames)", "Enabled (max 3 frames)", "Enabled (max 4 frames)"}), settings3DS.MaxFrameSkips, DIALOG_TYPE_INFO, true,
                  []( int val ) { CheckAndUpdate( settings3DS.MaxFrameSkips, val ); });
    
    AddMenuPicker(items, "  Frame Sync"_s, "VBlank Sync is best for most games. If a game stutters\nor won't hold full speed, try Sleep Sync. On O3DS\nit helps demanding games like DKC2 run smoother."_s,
                  makeOptionsForFrameSync(), static_cast<int>(settings3DS.FrameSync), DIALOG_TYPE_INFO, true,
                  []( int val ) { CheckAndUpdate(settings3DS.FrameSync, static_cast<Setting::FrameSync>(val)); });

    AddMenuCheckbox(items, "  Skip Idle Loops"_s, settings3DS.IdleLoopSkip,
        []( int val ) { if (CheckAndUpdate( settings3DS.IdleLoopSkip, (u8)val )) settings3dsUpdate(true); });
    items.back().PickerDescription = "Jumps ahead while the game only waits for\nthe next frame. Faster. Disable if a game\nhangs, stutters or its music breaks.";

    {
        int shadowQ = *stereoEditField(15), glowQ = *stereoEditField(26);
        AddMenuPicker(items, "  Effects Quality"_s,
            "Sets the shadow, glow and blur Quality pickers\nof the 3D tab at once.\nFull: every effect as set, always.\nAuto: each drops a level while a frame is\nmissed, back to Full after clean seconds.\nAuto, Off under load: may switch an effect off.\nLight: one blur ghost, Auto elsewhere.\nMixed: the three differ (see the 3D tab)."_s,
            makePickerOptions({"Full", "Auto", "Auto, Off under load", "Light", "Mixed"}),
            effects_quality_preset(shadowQ, glowQ, settings3DS.StereoBlurQuality), DIALOG_TYPE_INFO, true,
            []( int val ) {
                int sq, gq, bq;
                if (!effects_quality_values(val, &sq, &gq, &bq)) return;   // Mixed: nothing to apply
                bool changed = CheckAndUpdate(*stereoEditField(15), sq);
                changed |= CheckAndUpdate(*stereoEditField(26), gq);
                changed |= CheckAndUpdate(settings3DS.StereoBlurQuality, bq);
                if (changed) { stereo3dRestorePausedLook(); s_stereoPreviewDirty = true; settings3DS.menuTabDirty[TAB_3D] = true; }
            });
    }
    if (settings3DS.isRomLoaded && settings3DS.LogFileEnabled && !s_gpuProbe.active) {
        items.emplace_back([](int val) {
            gpu_probe_start(&s_gpuProbe);
            g_gpuProbeMask = gpu_probe_current_mask(&s_gpuProbe);
            log3dsWrite("[probe][gpu] start: %d steps x %d frames (%d settle), 3d=%s shadows=%d glow=%d", GPU_PROBE_STEPS, GPU_PROBE_STEP_FRAMES, GPU_PROBE_SETTLE_FRAMES,
                GPU3DSExt.stereoOnLastFrame ? "on" : "off", settings3DS.ShadowsMode, settings3DS.GlowMode);
            notif3dsTrigger(Notif::Misc, Notif::Type::Info, settings3DS.GameScreen, 5000, "GPU cost probe: 85 s, stand still (10 s of it draw no tiles)");
            GPU3DS.emulatorState = EMUSTATE_EMULATE;
        }, MenuItemType::Action, "  GPU Cost Probe (85 s, to the log)"_s, ""_s);
        items.back().PickerDescription = "Measures what each part of the render costs the\nGPU: back in the game, switches one piece off\nevery 5 s (colour grade, glow, shadows, blur,\nfade/haze, the right eye, 3D) and logs each step.\nSend the log afterwards.";
    }
    AddMenuDisabledOption(items, ""_s);

    AddMenuHeader2(items, "Video"_s);
    AddMenuPicker(items, "  Framerate"_s, "PAL games run at 50 FPS by default.\nEnable 60 FPS override if needed."_s, makeOptionsForFrameRate(), static_cast<int>(settings3DS.Framerate), DIALOG_TYPE_INFO, true,
                  []( int val ) { CheckAndUpdate( settings3DS.Framerate, static_cast<Setting::Framerate>(val) ); });
    AddMenuPicker(items, "  In-Frame Palette Changes"_s, "Try changing this if some colors in the game look off."_s, makeOptionsForInFramePaletteChanges(), settings3DS.PaletteFix, DIALOG_TYPE_INFO, true,
                  []( int val ) {
                      // rebuild the tab: the ADVANCED SETTINGS section
                      // (Reduce Layer Draws) only exists while this is Enabled
                      if (CheckAndUpdate( settings3DS.PaletteFix, val ))
                          menu3dsMarkTabDirty(TAB_SETTINGS);
                  });

    AddMenuCheckbox(items, "  Mode 7 Smoothing"_s, settings3DS.Mode7BilinearFilter,
        []( int val ) { CheckAndUpdateToggle( settings3DS.Mode7BilinearFilter, val ); });

    if (Settings.MSU1)
    {
        AddMenuPicker(items, "  MSU-1 Video FPS"_s, "Caps how often MSU-1 FMV frames are shown.\nLower values lighten rendering and can hide flicker."_s, makePickerOptions({"Off", "40 FPS", "30 FPS", "20 FPS", "15 FPS", "10 FPS"}),
                    settings3DS.Msu1VideoFps, DIALOG_TYPE_INFO, true,
                    []( int val ) { CheckAndUpdate( settings3DS.Msu1VideoFps, val ); });
    }

    AddMenuDisabledOption(items, ""_s);
    
    AddMenuHeader2(items, "Audio"_s);
    // Gauges: 25% per step, midpoint (4) = 100%.
    AddMenuGauge(items, "  SNES Volume"_s, 0, SND3DS_VOLUME_MAX,
                settings3DS.UseGlobalVolume ? settings3DS.GlobalVolume : settings3DS.Volume,
                []( int val ) {
                    if (settings3DS.UseGlobalVolume)
                        CheckAndUpdate( settings3DS.GlobalVolume, val );
                    else
                        CheckAndUpdate( settings3DS.Volume, val );
                });
    if (Settings.MSU1)
    {
        AddMenuGauge(items, "  MSU-1 Volume"_s, 0, 8,
                    settings3DS.UseGlobalVolume ? settings3DS.GlobalMsu1Volume : settings3DS.Msu1Volume,
                    []( int val ) {
                        if (settings3DS.UseGlobalVolume)
                            CheckAndUpdate( settings3DS.GlobalMsu1Volume, val );
                        else
                            CheckAndUpdate( settings3DS.Msu1Volume, val );
                    });
    }
    AddMenuCheckbox(items, "  Apply volume to all games"_s, settings3DS.UseGlobalVolume,
                []( int val )
                {
                    CheckAndUpdateToggle( settings3DS.UseGlobalVolume, val );
                    if (settings3DS.UseGlobalVolume)
                    {
                        settings3DS.GlobalVolume = settings3DS.Volume;
                        // only an MSU-1 game may promote its MSU-1 volume to global
                        if (Settings.MSU1)
                            settings3DS.GlobalMsu1Volume = settings3DS.Msu1Volume;
                    }
                    else
                    {
                        settings3DS.Volume = settings3DS.GlobalVolume;
                        settings3DS.Msu1Volume = settings3DS.GlobalMsu1Volume;
                    }
                });

    AddMenuPicker(items, "  SNES Audio Buffer"_s, "Higher values can reduce audio crackling, especially on Old 3DS, at the cost of more audio latency."_s, makePickerOptions({"Low", "Normal", "High"}), settings3DS.AudioBuffer, DIALOG_TYPE_INFO, true,
                  []( int val ) { CheckAndUpdate( settings3DS.AudioBuffer, val ); });

    AddMenuDisabledOption(items, ""_s);

    AddMenuHeader2(items, "Save Data"_s);

    AddMenuCheckbox(items, "  Automatically save state on exit, load state on start"_s, settings3DS.AutoSavestate,
        []( int val ) { CheckAndUpdateToggle( settings3DS.AutoSavestate, val ); });
    items.back().PickerDescription = "Automatically saves and resumes this game's\nstate. This setting is for the current game;\nthe global switch is in the Emulator tab.";

    AddMenuPicker(items, "  SRAM Auto-Save Delay"_s, "Periodically writes SRAM to the SD card, on a\nbackground thread so the game does not freeze.\nDisabled still saves on pause, sleep and exit."_s, makeOptionsForAutoSaveSRAMDelay(), settings3DS.SRAMSaveInterval, DIALOG_TYPE_INFO, true,
                  []( int val ) { CheckAndUpdate( settings3DS.SRAMSaveInterval, val ); });
    AddMenuCheckbox(items, "  Force SRAM Write on Pause"_s, settings3DS.ForceSRAMWriteOnPause,
                    []( int val ) { CheckAndUpdateToggle( settings3DS.ForceSRAMWriteOnPause, val ); });

    items.back().PickerDescription = "Forces SRAM to be written when pausing.\nSome games, such as Yoshi's Island, require\nthis to save correctly.";

    AddMenuDisabledOption(items, ""_s);

    // Only meaningful while In-Frame Palette Changes is Enabled (the deferral path).
    if (settings3DS.PaletteFix == 1)
    {
        AddMenuHeader1(items, "ADVANCED SETTINGS"_s);

        AddMenuHeader2(items, "Reduce Layer Draws on Palette Changes"_s);

        static const char *deferBgNames[3] = { "  BG1", "  BG2", "  BG3" };
        for (int bg = LAYER_BG0; bg <= LAYER_BG2; bg++) {
            AddMenuCheckbox(items, deferBgNames[bg], (settings3DS.PaletteDeferBgMask >> bg) & 1,
                [bg]( int val ) {
                    u8 newMask = val
                        ? (settings3DS.PaletteDeferBgMask | (1 << bg))
                        : (settings3DS.PaletteDeferBgMask & ~(1 << bg));
                    CheckAndUpdate( settings3DS.PaletteDeferBgMask, newMask );
                });
            items.back().PickerDescription = "Reduces redraws of this layer when palettes\nchange mid-frame. Can speed up games such as\nTop Gear. Disable if colors render incorrectly.";
        }

        AddMenuDisabledOption(items, ""_s);
    }

    AddMenuDisabledOption(items, ""_s);
};

// ---- live 3D editor preview (issue #61) ----
static int  s_stereoGaugeFirst = -1;    // item index of the first depth gauge
static int  s_stereoGaugeCount = 0;     // gauges actually listed (Hide Unused filters)
static int  s_stereoShadowFirst = -1;   // item index of the first Shadows checkbox
static int  s_stereoShadowCount = 0;
static int  s_stereoShadowLayer[12], s_stereoShadowPrio[12];
static int  s_stereoGlowFirst = -1;      // item index of the first Glow checkbox
static int  s_stereoGlowCount = 0;
static int  s_stereoGlowLayer[12], s_stereoGlowPrio[12];
static int  s_stereoPalFirst = -1;       // item index of the first Glow palette checkbox
static int  s_stereoPalCount = 0;
static int  s_stereoPalIdx[8];
static int  s_stereoShadowFxFirst = -1;  // the Shadows block's gauges: full-scene preview like Focus/Effects
static int  s_stereoShadowFxLast = -1;
static int  s_stereoGaugeLayer[12];     // per listed gauge: layer (0..3 BG, 4 sprites)
static int  s_stereoGaugePrio[12];      // per listed gauge: priority

// the edited profile's depth field for a gauge row
static int *stereo3dGaugeValue(int layer, int prio)
{
    if (prio >= 2) return stereoEditDepthOBJHi(prio - 2);
    return prio == 1 ? stereoEditDepthP1(layer) : stereoEditDepth(layer);
}

// a row the paused screen did not draw: dim (darker than disabled text)
// or, with Hide Unused, absent. No ROM = every row counts as used.
static bool stereo3dRowUsed(int layer, int prio)
{
    if (!settings3DS.isRomLoaded) return true;
    return prio < 0 ? S9xLayerUsedLastFrameAny(layer) : S9xLayerUsedLastFrame(layer, prio);
}
static int stereo3dDimColor()
{
    uint32 c = Themes[static_cast<int>(settings3DS.Theme)].disabledItemTextColor;
    return (int)((((c >> 16) & 0xFF) * 6 / 10) << 16 | (((c >> 8) & 0xFF) * 6 / 10) << 8 | ((c & 0xFF) * 6 / 10));
}
static int  s_stereoFxFirst = -1;       // first item of the Focus/Effects zone
static int  s_stereoFxLast = -1;        // one past its last item
static int  s_stereoPlaneGaugeIdx = -1; // the plane's own gauge inside the Mode 7 block (BG1 P0)
static int  s_stereoExtbgGaugeIdx = -1; // EXTBG priority pixels (BG2 P1), when the game has them
static bool s_stereoPreviewShown = false;
static int  s_stereoPrevHighlight = -2;
static float s_stereoPrevSlider = -1.0f;

// leaving the editor: active profile's look re-rendered on the game
// screen, "Press START to resume" caption included
static void stereo3dRestorePausedLook()
{
    settings3dsStereoApplyDefault();
    impl3dsStereoPreviewFrame(-1, -1, true);
    menu3dsGameScreenPresented();
}

// menu (re)opened: forget what the last visit drew, so a gauge the cursor
// still sits on gets its spotlight again instead of the plain pause
static void stereo3dPreviewForget()
{
    s_stereoPreviewShown = false;
    s_stereoPrevHighlight = -2;
    s_stereoPrevSlider = -1.0f;
    s_stereoPreviewDirty = false;
}

// runs once per menu frame (idle): with the 3D tab focused on a depth
// gauge, the game screen re-renders live - edited layer spotlit, value
// changes moving it in real time; holding Y peeks at the plain scene.
// the help text SELECT shows for the last item added (issue #75: the
// tab lost its paragraphs; every control carries its own explanation)
static void stereoHelp(std::vector<SMenuItem>& items, const char *text)
{
    if (!items.empty()) items.back().PickerDescription = text;
}

static void stereo3dIdleTick()
{
    if (menuTabs.empty() || !settings3DS.isRomLoaded || !gpu3dsIs3DAvailable())
        return;
    int curTab = menu3dsGetCurrentTabIndex();
    if (curTab < 0 || curTab >= (int)menuTabs.size())
        return;
    const int tabId = menuTabs[curTab].TabId;
    if (tabId != TAB_3D && tabId != TAB_EFFECTS) {
        if (s_stereoPreviewShown) {
            stereo3dRestorePausedLook();
            s_stereoPreviewShown = false;
            s_stereoPrevHighlight = -2;
        }
        return;
    }

    int sel = menuTabs[curTab].SelectedItemIndex;
    // the item ranges below belong to one tab each: Depth / Mode 7 / Focus
    // to 3D Stereo, Shadows / Glow / palettes to Effects
    const bool on3d = tabId == TAB_3D, onFx = tabId == TAB_EFFECTS;
    int rel = (on3d && s_stereoGaugeFirst >= 0) ? sel - s_stereoGaugeFirst : -1;
    // the listed gauges (up to 4 BGs x 2 priorities + 4 sprite priorities;
    // Hide Unused can drop some, the map says which is which)
    bool inGauges = rel >= 0 && rel < s_stereoGaugeCount;
    int layer = !inGauges ? -1 : s_stereoGaugeLayer[rel];
    int prio  = !inGauges ? -1 : s_stereoGaugePrio[rel];
    // the plane's gauges sit inside the Mode 7 block but spotlight like
    // any depth row
    if (on3d && sel >= 0 && sel == s_stereoPlaneGaugeIdx) { inGauges = true; layer = 0; prio = 0; }
    if (on3d && sel >= 0 && sel == s_stereoExtbgGaugeIdx) { inGauges = true; layer = 1; prio = 1; }
    // a Shadows checkbox spotlights its row like the depth gauge does
    if (onFx && !inGauges && s_stereoShadowFirst >= 0 && sel >= s_stereoShadowFirst && sel < s_stereoShadowFirst + s_stereoShadowCount) {
        inGauges = true; layer = s_stereoShadowLayer[sel - s_stereoShadowFirst]; prio = s_stereoShadowPrio[sel - s_stereoShadowFirst];
    }
    if (onFx && !inGauges && s_stereoGlowFirst >= 0 && sel >= s_stereoGlowFirst && sel < s_stereoGlowFirst + s_stereoGlowCount) {
        inGauges = true; layer = s_stereoGlowLayer[sel - s_stereoGlowFirst]; prio = s_stereoGlowPrio[sel - s_stereoGlowFirst];
    }
    // a Glow palette row spotlights that palette's sprites (prio 8 + palette)
    if (onFx && !inGauges && s_stereoPalFirst >= 0 && sel >= s_stereoPalFirst && sel < s_stereoPalFirst + s_stereoPalCount) {
        inGauges = true; layer = LAYER_OBJ; prio = 8 + s_stereoPalIdx[sel - s_stereoPalFirst];
    }
    // Focus/Effects gauges: full-scene preview, effects applied live
    bool inFx = on3d && !inGauges && s_stereoFxFirst >= 0 &&
        sel >= s_stereoFxFirst && sel < s_stereoFxLast;
    // the Shadows block's gauges preview the whole scene too (Jorge: see
    // the change on the top screen while moving Shadow X/Y, Opacity...)
    if (onFx && !inGauges && s_stereoShadowFxFirst >= 0 && sel >= s_stereoShadowFxFirst && sel < s_stereoShadowFxLast)
        inFx = true;

    bool peek = (hidKeysHeld() & KEY_X) != 0;   // menu loop already scanned
                                                // (Y belongs to Y+Up/Down paging)
    int wantHighlight = (inGauges && !peek) ? layer : -1;
    int wantPrio = (inGauges && !peek) ? prio : -1;
    // a sprite row of the Mode 7 block spotlights that sprite (issue #76)
    int wantKey = inFx ? -2 : wantHighlight * 8 + wantPrio;
    float slider = osGet3DSliderState();

    if (!inGauges && !inFx) {
        if (s_stereoPreviewShown) {
            // left the gauges: paused look and its caption come back
            stereo3dRestorePausedLook();
            s_stereoPreviewShown = false;
            s_stereoPrevHighlight = -2;
        }
        return;
    }

    // the slider is an analogue read that jitters on the console: compared
    // raw it re-rendered the scene (two eyes, two framebuffers, shadows and
    // glow) on EVERY menu frame with the cursor on a row - "the menu is
    // slow" (Jorge, 2026-10-17). A move smaller than 1/32 of its travel is
    // noise, not a nudge.
    bool redraw = s_stereoPreviewDirty
        || wantKey != s_stereoPrevHighlight
        || gpu3dsSliderMoved(s_stereoPrevSlider, slider, 1.0f / 32.0f);
    if (!redraw)
        return;

    settings3dsStereoApplyProfile(s_stereoEditIdx);
    impl3dsStereoPreviewFrame(wantHighlight, wantPrio, false);
    settings3dsStereoMarkReapply();
    menu3dsGameScreenPresented();   // the slider redraw would paint the pause over it
    s_stereoPreviewShown = true;
    s_stereoPreviewDirty = false;
    s_stereoPrevHighlight = wantKey;
    s_stereoPrevSlider = slider;
}


// the 12 Depth-list rows (BG1 P0 ... Sprites P3), shared by the 3D tab's
// gauges and the Effects tab's Shadows / Glow checkboxes
struct GaugeRow { const char *name; int layer; int prio; };
static const GaugeRow *stereoRowTable()
{
    static const GaugeRow rows[12] = {
        { "  BG1 Prio 0", 0, 0 }, { "  BG1 Prio 1", 0, 1 },
        { "  BG2 Prio 0", 1, 0 }, { "  BG2 Prio 1", 1, 1 },
        { "  BG3 Prio 0", 2, 0 }, { "  BG3 Prio 1", 2, 1 },
        { "  BG4 Prio 0", 3, 0 }, { "  BG4 Prio 1", 3, 1 },
        { "  Sprites Prio 0", 4, 0 }, { "  Sprites Prio 1", 4, 1 },
        { "  Sprites Prio 2", 4, 2 }, { "  Sprites Prio 3", 4, 3 },
    };
    return rows;
}

// both tabs edit the same profile: a change on one rebuilds the other too
static void stereo3dMarkTabsDirty()
{
    menu3dsMarkTabDirty(TAB_3D);
    menu3dsMarkTabDirty(TAB_EFFECTS);
}

// Effects tab (Jorge: the "shines" apart from the depth work): Shadows and
// Glow per profile, output Color per game. Shadows need 3D; Glow and Color
// work on a 2DS too, so the tab exists on every console.
// The scene-profile block (Editing Profile with "+ New Profile", Rename,
// Delete, Capture/Release This Screen), shared by the 3D Stereo and the
// Effects tabs (Jorge: "where is the rest of the Profile options in Effects?")
static void addSceneProfileItems(std::vector<SMenuItem>& items, std::vector<SMenuTab>& menuTabs, int& currentMenuTab)
{
    if (true) {
        AddMenuHeader2(items, "Scene Profiles"_s);

        if (s_stereoEditIdx >= settings3DS.StereoProfilesCount)
            s_stereoEditIdx = -1;

        std::vector<std::string> profNames;
        profNames.push_back("Default");
        for (int i = 0; i < settings3DS.StereoProfilesCount; i++)
            profNames.push_back(settings3DS.StereoProfiles[i].Name);
        profNames.push_back("+ New Profile");

        AddMenuPicker(items, "  Editing Profile"_s,
            "The Depth/Focus/Effects gauges below edit the selected profile.\n'+ New Profile' creates a copy of the current selection."_s,
            makePickerOptions(profNames), s_stereoEditIdx + 1, DIALOG_TYPE_INFO, true,
            [&menuTabs, &currentMenuTab]( int val ) {
                int newCount = settings3DS.StereoProfilesCount;
                if (val == newCount + 1) {
                    // + New Profile: copy of the current selection
                    if (newCount < STEREO_PROFILES_MAX) {
                        S9xSettings3DS::SStereoProfile *p = &settings3DS.StereoProfiles[newCount];
                        if (s_stereoEditIdx >= 0) {
                            *p = settings3DS.StereoProfiles[s_stereoEditIdx];
                        } else {
                            for (int i = 0; i < 5; i++) p->Depth[i] = settings3DS.StereoDepth[i];
                            for (int i = 0; i < 5; i++) p->DepthP1[i] = settings3DS.StereoDepthP1[i];
                            for (int i = 0; i < 2; i++) p->DepthOBJHi[i] = settings3DS.StereoDepthOBJHi[i];
                            p->Fade = settings3DS.StereoFade; p->Haze = settings3DS.StereoHaze;
                            p->Blur = settings3DS.StereoBlur;
                            p->ShadowRows = settings3DS.StereoShadowRows; p->ShadowX = settings3DS.StereoShadowX; p->ShadowY = settings3DS.StereoShadowY; p->ShadowColor = settings3DS.StereoShadowColor; p->ShadowAlpha = settings3DS.StereoShadowAlpha; p->ShadowFade = settings3DS.StereoShadowFade; p->ShadowSoft = settings3DS.StereoShadowSoft; p->ShadowQuality = settings3DS.StereoShadowQuality;
                            p->GlowRows = settings3DS.StereoGlowRows; p->GlowThresh = settings3DS.StereoGlowThresh; p->GlowStrength = settings3DS.StereoGlowStrength; p->GlowSoft = settings3DS.StereoGlowSoft; p->GlowColor = settings3DS.StereoGlowColor; p->GlowPal = settings3DS.StereoGlowPal; p->GlowSpread = settings3DS.StereoGlowSpread; p->GlowSource = settings3DS.StereoGlowSource; p->GlowPersist = settings3DS.StereoGlowPersist; p->GlowQuality = settings3DS.StereoGlowQuality; p->GlowRelative = settings3DS.StereoGlowRelative;
                            p->FocusBack = settings3DS.StereoFocusBack;
                            p->FocusFront = settings3DS.StereoFocusFront;
                            p->EdgeMode = settings3DS.StereoEdgeMode;
                            p->Mode7Persp = settings3DS.StereoMode7Persp;
                            p->Mode7Fx = settings3DS.StereoMode7Fx;
                        }
                        snprintf(p->Name, sizeof(p->Name), "Profile %d", (newCount + 1) & 0xFF);
                        settings3DS.StereoProfilesCount++;
                        s_stereoEditIdx = newCount;
                        settings3DS.isDirty = true;

                        // go straight into naming the new profile
                        SwkbdState swkbd;
                        char buf[16];
                        swkbdInit(&swkbd, SWKBD_TYPE_QWERTY, 1, sizeof(buf) - 1);
                        swkbdSetInitialText(&swkbd, p->Name);
                        swkbdSetHintText(&swkbd, "Profile name");
                        if (swkbdInputText(&swkbd, buf, sizeof(buf)) == SWKBD_BUTTON_CONFIRM && buf[0] != '\0') {
                            snprintf(p->Name, sizeof(p->Name), "%s", buf);
                        }
                    }
                } else {
                    s_stereoEditIdx = val - 1;
                }
                stereo3dMarkTabsDirty();
            });

        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            if (s_stereoEditIdx < 0) return;
            S9xSettings3DS::SStereoProfile *p = &settings3DS.StereoProfiles[s_stereoEditIdx];
            SwkbdState swkbd;
            char buf[16];
            swkbdInit(&swkbd, SWKBD_TYPE_QWERTY, 1, sizeof(buf) - 1);
            swkbdSetInitialText(&swkbd, p->Name);
            swkbdSetHintText(&swkbd, "Profile name");
            if (swkbdInputText(&swkbd, buf, sizeof(buf)) == SWKBD_BUTTON_CONFIRM && buf[0] != '\0') {
                snprintf(p->Name, sizeof(p->Name), "%s", buf);
                settings3DS.isDirty = true;
                stereo3dMarkTabsDirty();
            }
        }, MenuItemType::Action, "  Rename Profile"_s, ""_s);
        stereoHelp(items, "Renames the profile being edited (keyboard).");
        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            if (s_stereoEditIdx < 0) return;
            SMenuTab dialogTab; bool isDialog = false;
            bool confirmed = confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
                "Delete Profile", "Remove this profile and its screen binds?", true, true);
            if (!confirmed) return;
            int del = s_stereoEditIdx;
            for (int i = settings3DS.StereoBindsCount - 1; i >= 0; i--) {
                if (settings3DS.StereoBinds[i].ProfileIdx == del) {
                    for (int j = i; j < settings3DS.StereoBindsCount - 1; j++)
                        settings3DS.StereoBinds[j] = settings3DS.StereoBinds[j + 1];
                    settings3DS.StereoBindsCount--;
                } else if (settings3DS.StereoBinds[i].ProfileIdx > del) {
                    settings3DS.StereoBinds[i].ProfileIdx--;
                }
            }
            for (int i = del; i < settings3DS.StereoProfilesCount - 1; i++)
                settings3DS.StereoProfiles[i] = settings3DS.StereoProfiles[i + 1];
            settings3DS.StereoProfilesCount--;
            s_stereoEditIdx = -1;
            settings3DS.isDirty = true;
            stereo3dMarkTabsDirty();
        }, MenuItemType::Action, "  Delete Profile"_s, ""_s);
        stereoHelp(items, "Deletes the profile being edited and the screens bound\nto it. Those screens use the Default profile again.");
        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab; bool isDialog = false;
            if (s_stereoEditIdx < 0) {
                menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Capture This Screen",
                    "Select or create a profile first - captures bind the\ncurrent screen to the profile being edited.",
                    Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, makeOptionsForOk(), -1, false);
                menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
                return;
            }
            settings3dsStereoArmCapture(s_stereoEditIdx);
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Capture This Screen",
                "After resuming, keep the game on this screen for ~5\nseconds. The screen will then switch to this profile\nautomatically whenever it appears.",
                Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, makeOptionsForOk(), -1, false);
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        }, MenuItemType::Action, "  Capture This Screen"_s, ""_s);
        stereoHelp(items, "Binds the screen you paused on to the profile being\nedited: whenever the game shows this screen again, this\nprofile applies on its own (PPU signature match).");
        items.emplace_back([&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab; bool isDialog = false;
            bool removed = settings3dsStereoReleaseScreen();
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Release This Screen",
                removed ? "This screen was unbound - it now uses the Default\nprofile again."
                        : "This screen has no profile bound to it.",
                Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, makeOptionsForOk(), -1, false);
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
            stereo3dMarkTabsDirty();
        }, MenuItemType::Action, "  Release This Screen"_s, ""_s);
        stereoHelp(items, "Unbinds the screen you paused on. It uses the Default\nprofile again.");
    }
}

void makeEffectsMenu(std::vector<SMenuItem>& items, std::vector<SMenuTab>& menuTabs, int& currentMenuTab) {
    items.clear();
    AddMenuHeader1(items, "EFFECTS"_s);
    AddMenuDisabledOption(items, ""_s);
    s_stereoShadowFirst = -1; s_stereoShadowCount = 0;
    s_stereoGlowFirst = -1; s_stereoGlowCount = 0;
    s_stereoPalFirst = -1; s_stereoPalCount = 0;
    s_stereoShadowFxFirst = -1; s_stereoShadowFxLast = -1;

    if (settings3DS.isRomLoaded) {
        if (s_stereoEditIdx >= settings3DS.StereoProfilesCount)
            s_stereoEditIdx = -1;
        addSceneProfileItems(items, menuTabs, currentMenuTab);
        AddMenuDisabledOption(items, ""_s);
    }

    const GaugeRow *rows = stereoRowTable();
    if (gpu3dsIs3DAvailable() && settings3DS.isRomLoaded) {
        // Drop shadows (issue #77): one checkbox per used row, one light
        AddMenuHeader2(items, "Shadows"_s);
        AddMenuPicker(items, "  Enabled"_s, "Off: no shadows, and the options below are hidden.\nOn: the rows checked below cast (shadows need the 3D slider).\nSaved with the game."_s,
            makePickerOptions({"Off", "On"}), settings3DS.ShadowsMode, DIALOG_TYPE_INFO, true,
            []( int val ) { if (CheckAndUpdate(settings3DS.ShadowsMode, val)) { s_stereoPreviewDirty = true; stereo3dMarkTabsDirty(); } });
        s_stereoShadowFirst = (int)items.size();
        s_stereoShadowCount = 0;
        for (int r = 0; r < 12 && settings3DS.ShadowsMode != 0; r++) {
            int layer = rows[r].layer, prio = rows[r].prio;
            // a marked row stays listed even when this scene does not use it:
            // hidden, it could never be unmarked (Jorge: BG1 P1 marked in one
            // scene kept casting, invisibly and at a BG layer's cost, in another)
            const bool markedHere = ((*stereoEditField(8)) >> stereo_shadow_row(layer, prio)) & 1;
            if (!stereo3dRowUsed(layer, prio) && settings3DS.StereoHideUnused && !markedHere) continue;
            s_stereoShadowLayer[s_stereoShadowCount] = layer;   // the row spotlights on the top screen (Jorge)
            s_stereoShadowPrio[s_stereoShadowCount] = prio;
            s_stereoShadowCount++;
            const int bit = stereo_shadow_row(layer, prio);
            char label[40]; snprintf(label, sizeof(label), "%s", rows[r].name);
            AddMenuCheckbox(items, std::string(label), ((*stereoEditField(8)) >> bit) & 1,
                [bit]( int val ) {
                    int *mask = stereoEditField(8);
                    int next = val ? (*mask | (1 << bit)) : (*mask & ~(1 << bit));
                    if (CheckAndUpdate(*mask, next)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; }
                });
            stereoHelp(items, "This row draws a silhouette of itself, offset by\nShadow X/Y, at the depth of the row behind it (the nearest\nsmaller Depth gauge), in Shadow Color, only where that row is the\nvisible surface. One extra pass of this row per\nreceiving plane, only in 3D.");
            if (!stereo3dRowUsed(layer, prio)) items.back().TextColor = stereo3dDimColor();
        }
        if (settings3DS.ShadowsMode != 0) {
        s_stereoShadowFxFirst = (int)items.size();
        AddMenuGauge(items, "  Offset X"_s, -4, 4, *stereoEditField(9),
            []( int val ) { if (CheckAndUpdate(*stereoEditField(9), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } }, true, true);
        stereoHelp(items, "Horizontal offset of every shadow, in pixels (+ = right).\nOne light per scene.");
        AddMenuGauge(items, "  Offset Y"_s, -4, 4, *stereoEditField(10),
            []( int val ) { if (CheckAndUpdate(*stereoEditField(10), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } }, true, true);
        stereoHelp(items, "Vertical offset of every shadow, in pixels (+ = down).");
        AddMenuGauge(items, "  Opacity"_s, STEREO_SHADOW_ALPHA_MIN, STEREO_SHADOW_ALPHA_MAX, *stereoEditField(13),
            []( int val ) { if (CheckAndUpdate(*stereoEditField(13), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } }, true, true);
        stereoHelp(items, "How dark every shadow is, in eighths (4 = half).");
        AddMenuCheckbox(items, "  Fade by Distance"_s, *stereoEditField(14) != 0,
            []( int val ) { if (CheckAndUpdate(*stereoEditField(14), val ? 1 : 0)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } });
        stereoHelp(items, "A shadow gets lighter the further its row sits from\nthe row behind it in the Depth gauges, like a real\nshadow diluting as the surface moves away.");
        AddMenuPicker(items, "  Soft Edge"_s, "Softens every shadow's edge. Light: a 2x2 pixel box of the\nsilhouette, four passes of the caster. Full: a 3x3 box, nine\npasses. Shadow Quality Auto lowers it under load."_s,
            makePickerOptions({"Off", "Light (4 passes)", "Full (9 passes)"}), *stereoEditField(12), DIALOG_TYPE_INFO, true,
            []( int val ) { if (CheckAndUpdate(*stereoEditField(12), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } });
        AddMenuPicker(items, "  Quality"_s, "Full: as set, always. Auto: the Soft Edge drops one level\nfor each load tier the Blur Auto controller reports (a missed\nframe), and climbs back after clean windows. Auto, Off under\nload: also fades the whole shadow out over half a second when\nload persists, and back in the same way."_s,
            makePickerOptions({"Full", "Auto", "Auto, Off under load"}), *stereoEditField(15), DIALOG_TYPE_INFO, true,
            []( int val ) { if (CheckAndUpdate(*stereoEditField(15), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } });
        {
            std::vector<SMenuItem> colorOptions;
            for (int c = 0; c < STEREO_SHADOW_COLORS; c++)
                AddMenuDialogOption(colorOptions, c, std::string(stereo_shadow_color_name(c)), ""_s);
            AddMenuPicker(items, "  Color"_s, "Colour of every shadow. Black reads as a shadow;\nlighter colours work as a halo.\nOne light per scene."_s,
                colorOptions, *stereoEditField(11), DIALOG_TYPE_INFO, true,
                []( int val ) { if (CheckAndUpdate(*stereoEditField(11), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } });
        }
        }   // ShadowsMode
        // Glow (issue #77): the marked rows' bright texels glow, additively
        AddMenuHeader2(items, "Glow"_s);
        AddMenuPicker(items, "  Enabled"_s, "Off: no glow, and the options below are hidden.\n3D only: only while the 3D slider is up.\nAlways: in 2D too.\nSaved with the game."_s,
            makePickerOptions({"Off", "3D only", "Always"}), settings3DS.GlowMode, DIALOG_TYPE_INFO, true,
            []( int val ) { if (CheckAndUpdate(settings3DS.GlowMode, val)) { s_stereoPreviewDirty = true; stereo3dMarkTabsDirty(); } });
        if (settings3DS.GlowMode != 0) {
        AddMenuPicker(items, "  Source"_s, "Marked rows: the rows and palettes checked below glow,\nhidden by layers in front. Whole screen: everything\nin the frame above Glow Threshold glows, HUD included -\na post-process bloom through the Spread target (needs\nGlow Spread, 1 if it is 0)."_s,
            makePickerOptions({"Marked rows", "Whole screen"}), *stereoEditField(23), DIALOG_TYPE_INFO, true,
            []( int val ) { if (CheckAndUpdate(*stereoEditField(23), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; menu3dsMarkTabDirty(TAB_EFFECTS); } });
        const bool glowWholeScreen = *stereoEditField(23) == 1;   // rows and palettes do not apply (Jorge)
        s_stereoGlowFirst = (int)items.size();
        s_stereoGlowCount = 0;
        for (int r = 0; r < 12 && !glowWholeScreen; r++) {
            int layer = rows[r].layer, prio = rows[r].prio;
            const int bit = stereo_shadow_row(layer, prio);
            const bool markedHere = ((*stereoEditField(16)) >> bit) & 1;
            if (!stereo3dRowUsed(layer, prio) && settings3DS.StereoHideUnused && !markedHere) continue;
            s_stereoGlowLayer[s_stereoGlowCount] = layer;
            s_stereoGlowPrio[s_stereoGlowCount] = prio;
            s_stereoGlowCount++;
            char label[40]; snprintf(label, sizeof(label), "%s", rows[r].name);
            AddMenuCheckbox(items, std::string(label), markedHere,
                [bit]( int val ) {
                    int *mask = stereoEditField(16);
                    int next = val ? (*mask | (1 << bit)) : (*mask & ~(1 << bit));
                    if (CheckAndUpdate(*mask, next)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; }
                });
            stereoHelp(items, "This row's bright texels (above Glow Threshold) are\ndrawn again, added to the frame in their own colours\nwith a small halo. One pass of the row per halo copy.");
            if (!stereo3dRowUsed(layer, prio)) items.back().TextColor = stereo3dDimColor();
        }
        // which sprite palettes glow (Jorge: per sprite, not only per row):
        // the charged shot, explosions and effects rarely share X's palette
        s_stereoPalFirst = (int)items.size();
        s_stereoPalCount = 0;
        if (!glowWholeScreen) {
            const unsigned palUsed = settings3DS.isRomLoaded ? S9xObjPalettesUsedLastFrame() : 0xFF;
            for (int pal = 0; pal < 8; pal++) {
                const bool used = (palUsed >> pal) & 1, marked = ((*stereoEditField(21)) >> pal) & 1;
                if (!used && settings3DS.StereoHideUnused && marked) continue;   // an unused but marked palette costs nothing: no row to show
                if (!used && settings3DS.StereoHideUnused) continue;
                s_stereoPalIdx[s_stereoPalCount++] = pal;
                char label[40];
                const int n = settings3DS.isRomLoaded ? S9xObjPaletteCountLastFrame(pal) : 0;
                if (n > 0) snprintf(label, sizeof(label), "  Palette %d (%d sprite%s)", pal, n, n == 1 ? "" : "s");
                else       snprintf(label, sizeof(label), "  Palette %d", pal);
                AddMenuCheckbox(items, std::string(label), marked,
                    [pal]( int val ) {
                        int *mask = stereoEditField(21);
                        int next = val ? (*mask | (1 << pal)) : (*mask & ~(1 << pal));
                        if (CheckAndUpdate(*mask, next)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; }
                    });
                stereoHelp(items, "Sprites drawn with this OBJ palette glow (the marked\nrows above still decide which priorities). The top screen\nshows only this palette's sprites while the cursor is here.");
                if (!used) items.back().TextColor = stereo3dDimColor();
            }
        }
        AddMenuGauge(items, "  Threshold"_s, 0, STEREO_GLOW_THRESH_MAX, *stereoEditField(17),
            []( int val ) { if (CheckAndUpdate(*stereoEditField(17), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } }, true, true);
        stereoHelp(items, "How bright a texel must be to glow (0 = everything,\n15 = only near-white). Luminance of the texel, like\na bloom's bright pass.");
        AddMenuPicker(items, "  Threshold Mode"_s, "Absolute: the cut is Threshold/16 of white, the same in\nevery scene - a dark scene has nothing above it.\nRelative: the cut is Threshold/16 of the scene's own bright\n(the palette's 90th-percentile luma, tracked over 20 frames),\nand weak lights add more, so the glow lives in dark scenes."_s,
            makePickerOptions({"Absolute", "Relative"}), *stereoEditField(27), DIALOG_TYPE_INFO, true,
            []( int val ) { if (CheckAndUpdate(*stereoEditField(27), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } });
        AddMenuGauge(items, "  Strength"_s, 1, STEREO_GLOW_STRENGTH_MAX, *stereoEditField(18),
            []( int val ) { if (CheckAndUpdate(*stereoEditField(18), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } }, true, true);
        stereoHelp(items, "How much is added, in quarters (4 = the texel's own\ncolour once more).");
        AddMenuGauge(items, "  Spread"_s, 0, STEREO_GLOW_SPREAD_MAX, *stereoEditField(22),
            []( int val ) { if (CheckAndUpdate(*stereoEditField(22), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } }, true, true);
        stereoHelp(items, "Lets the light leak: the glow is drawn at a quarter of the\nresolution and blurred back over the frame (1: ~4 px,\n2: ~8 px with 3 taps, 3: ~8 px with 5 taps). Replaces the\nhalo while on. Each tap is one full-frame fill.");
        AddMenuPicker(items, "  Halo"_s, "Off: brightens in place, one pass. Cross: plus the four\nneighbours, five passes. Box: 3x3, nine passes. Ignored\nwhile Spread is on (the blur replaces it). Quality Auto\nlowers it under load."_s,
            makePickerOptions({"Off (1 pass)", "Cross (5 passes)", "Box (9 passes)"}), *stereoEditField(19), DIALOG_TYPE_INFO, true,
            []( int val ) { if (CheckAndUpdate(*stereoEditField(19), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } });
        if (*stereoEditField(22) > 0) items.back().TextColor = stereo3dDimColor();   // Spread replaces the halo
        AddMenuPicker(items, "  Quality"_s, "Full: Halo and Spread as set, always. Auto: they drop one\nlevel for each load tier the Blur Auto controller reports,\nwith a smooth crossfade (the glow fades out, switches, fades\nback in), and climb back the same way when the load eases."_s,
            makePickerOptions({"Full", "Auto"}), *stereoEditField(26), DIALOG_TYPE_INFO, true,
            []( int val ) { if (CheckAndUpdate(*stereoEditField(26), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } });
        AddMenuGauge(items, "  Persistence"_s, 0, STEREO_GLOW_PERSIST_MAX, *stereoEditField(24),
            []( int val ) { if (CheckAndUpdate(*stereoEditField(24), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } }, true, true);
        stereoHelp(items, "Keeps part of the last frame's glow (1 = a quarter, 3 = three\nquarters): a flash that blinks every frame then glows alike in\nboth eyes, which are drawn on alternate frames. Needs Spread.\nA short, fading trail on fast motion is the price.");
        {
            std::vector<SMenuItem> tintOptions;
            for (int c = 0; c < STEREO_GLOW_COLORS; c++)
                AddMenuDialogOption(tintOptions, c, std::string(stereo_glow_color_name(c)), ""_s);
            AddMenuPicker(items, "  Tint"_s, "Multiplies the glow's colour."_s,
                tintOptions, *stereoEditField(20), DIALOG_TYPE_INFO, true,
                []( int val ) { if (CheckAndUpdate(*stereoEditField(20), val)) { settings3dsStereoApplyDefault(); s_stereoPreviewDirty = true; } });
        }
        }   // GlowMode
        s_stereoShadowFxLast = (int)items.size();

    } else if (settings3DS.isRomLoaded) {
        AddMenuDisabledOption(items, "  Shadows need the 3D slider (not on this console)."_s);
        AddMenuDisabledOption(items, ""_s);
    }

    AddMenuHeader2(items, "Color"_s);
    AddMenuGauge(items, "  Saturation"_s, SCREEN_GRADE_MIN, SCREEN_GRADE_MAX, settings3DS.ColorSat,
        []( int val ) { CheckAndUpdate(settings3DS.ColorSat, val); }, true, true);
    AddMenuGauge(items, "  Contrast"_s, SCREEN_GRADE_MIN, SCREEN_GRADE_MAX, settings3DS.ColorCon,
        []( int val ) { CheckAndUpdate(settings3DS.ColorCon, val); }, true, true);
    AddMenuGauge(items, "  Brightness"_s, SCREEN_GRADE_MIN, SCREEN_GRADE_MAX, settings3DS.ColorBri,
        []( int val ) { CheckAndUpdate(settings3DS.ColorBri, val); }, true, true);
    AddMenuDisabledOption(items, ""_s);
}

void makeStereo3dMenu(std::vector<SMenuItem>& items, std::vector<SMenuTab>& menuTabs, int& currentMenuTab) {
    items.clear();

    AddMenuHeader1(items, "3D STEREOSCOPIC SETTINGS"_s);
    AddMenuDisabledOption(items, ""_s);

    if (gpu3dsIs3DAvailable()) {
        addSceneProfileItems(items, menuTabs, currentMenuTab);





    }

    AddMenuHeader2(items, "Enable / Disable Layers"_s);

    static const char *layerNames[LAYER_BRIGHTNESS + 1] = { "  BG1", "  BG2", "  BG3", "  BG4", "  Sprites", "  Backdrop", "  Color Math", "  Brightness" };
    for (int layer = LAYER_BG0; layer <= LAYER_BRIGHTNESS; layer++) {
        bool used = layer > LAYER_OBJ || stereo3dRowUsed(layer, -1);
        if (!layer_toggle_visible(used, settings3DS.LayerEnabled[layer], settings3DS.StereoHideUnused)) continue;
        AddMenuCheckbox(items, layerNames[layer], settings3DS.LayerEnabled[layer],
            [layer]( int val ) {
                if (CheckAndUpdateToggle( settings3DS.LayerEnabled[layer], val )
                    && settings3DS.isRomLoaded && gpu3dsIs3DAvailable()) {
                    // live: repaint the paused frame so the toggle shows
                    // immediately (the replay skips disabled layers)
                    stereo3dRestorePausedLook();
                }
            });
        stereoHelp(items, "Diagnostic: hides this layer in the paused preview and\nin game. Not saved - it comes back on the next load.");
        if (!used) items.back().TextColor = stereo3dDimColor();
    }

    if (gpu3dsIs3DAvailable()) {
        AddMenuHeader2(items, "Depth"_s);

        s_stereoGaugeFirst = (int)items.size();
        s_stereoGaugeCount = 0;
        const GaugeRow *rows = stereoRowTable();
        char rowLog[160]; rowLog[0] = '\0';
        bool m7Block = settings3DS.isRomLoaded && (S9xMode7DrawnLastFrame() || PPU.BGMode == 7);
        bool extbg = settings3DS.isRomLoaded && IPPU.Mode7EXTBGFlag;
        for (int r = 0; r < 12; r++) {
            int layer = rows[r].layer, prio = rows[r].prio;
            // the plane's gauges live in the Mode 7 block (Jorge)
            if (m7Block && layer == 0 && prio == 0) continue;
            if (m7Block && extbg && layer == 1 && prio == 1) continue;
            bool used = stereo3dRowUsed(layer, prio);
            if (used) { size_t n = strlen(rowLog); snprintf(rowLog + n, sizeof(rowLog) - n, "%s%s", n ? " " : "", rows[r].name + 2); }
            if (!used && settings3DS.StereoHideUnused) continue;
            AddMenuGauge(items, rows[r].name, -8, 8, *stereo3dGaugeValue(layer, prio),
                [layer, prio]( int val ) { if (CheckAndUpdate( *stereo3dGaugeValue(layer, prio), val )) s_stereoPreviewDirty = true; }, true, true);
            stereoHelp(items, "Depth of this layer / priority. + pops out of the screen,\n- sinks into it. The cursor spotlights its tiles on the game\nscreen, moving live; hold X to see the full scene. A BG's\ntwo tile priorities (floor vs. detail) and the sprites'\nfour priorities can sit at different depths.");
            if (!used) items.back().TextColor = stereo3dDimColor();
            s_stereoGaugeLayer[s_stereoGaugeCount] = layer;
            s_stereoGaugePrio[s_stereoGaugeCount] = prio;
            s_stereoGaugeCount++;
        }
        // what the paused frame drew, for field reports and the harness
        log3dsWrite("[3dtab] used rows: %s | listed %d | mode7 block %s", rowLog, s_stereoGaugeCount,
                    (!settings3DS.isRomLoaded || S9xMode7DrawnLastFrame() || PPU.BGMode == 7) ? "yes" : "no");

        // the Focus/Effects zone previews live too: full scene, effects
        // applied as the gauges move (issue #61 follow-up, Jorge's ask)
        s_stereoFxFirst = (int)items.size();
        s_stereoPlaneGaugeIdx = -1;
        s_stereoExtbgGaugeIdx = -1;
        {
            // Mode 7 (issue #62 / #76): the block exists only while the game
            // uses Mode 7 - "used" = a plane drew in the last rendered frame
            // OR the PPU sits in mode 7 right now (Jorge's report: the block
            // vanished under Hide Unused on hardware while racing)
            bool m7Used = settings3DS.isRomLoaded && (S9xMode7DrawnLastFrame() || PPU.BGMode == 7);
            log3dsWrite("[m7] menu: drawnLastFrame=%d bgMode=%d bg1used=%d hideUnused=%d",
                        S9xMode7DrawnLastFrame() ? 1 : 0, (int)PPU.BGMode,
                        S9xLayerUsedLastFrame(0, 0) ? 1 : 0, settings3DS.StereoHideUnused);
            if (m7Used) {
                AddMenuHeader2(items, "Mode 7"_s);
                AddMenuCheckbox(items, "  Effects by Distance"_s, *stereoEditField(7) != 0,
                    []( int val ) { int v = val ? 1 : 0; if (CheckAndUpdate( *stereoEditField(7), v )) s_stereoPreviewDirty = true; });
                stereoHelp(items, "Fade, haze and blur grow towards the horizon on the\nMode 7 plane instead of covering it evenly.\nA top-down map stays flat.");
                AddMenuGauge(items, "  Perspective"_s, 0, 8, *stereoEditField(6),
                    []( int val ) { if (CheckAndUpdate( *stereoEditField(6), val )) s_stereoPreviewDirty = true; }, true);
                stereoHelp(items, "Each Mode 7 scanline shifts by its own distance, so the\nplane recedes instead of standing like a wall.\n0 = flat (the whole plane at one depth), 4 = full\nperspective, 5-8 push the near rows further out.\nThe horizon stays on the screen plane.");
                // the plane's own gauge lives here, not in the Depth list
                // (Jorge): BG1 is the Mode 7 plane; with EXTBG the BG2
                // Prio 1 pass carries the per-pixel priority
                s_stereoPlaneGaugeIdx = (int)items.size();
                AddMenuGauge(items, "  Plane Depth  (BG1 P0)"_s, -8, 8, *stereo3dGaugeValue(0, 0),
                    []( int val ) { if (CheckAndUpdate( *stereo3dGaugeValue(0, 0), val )) s_stereoPreviewDirty = true; }, true, true);
                stereoHelp(items, "The Mode 7 plane's depth at its nearest row (BG1).\n+ pops out of the screen, - sinks into it. With\nPerspective 0 the whole plane sits here; otherwise the\nhorizon stays on the screen plane. Sprites keep their\nOBJ priority depths.");
                if (settings3DS.isRomLoaded && IPPU.Mode7EXTBGFlag) {
                    s_stereoExtbgGaugeIdx = (int)items.size();
                    AddMenuGauge(items, "  Priority Pixels  (BG2 P1)"_s, -8, 8, *stereo3dGaugeValue(1, 1),
                        []( int val ) { if (CheckAndUpdate( *stereo3dGaugeValue(1, 1), val )) s_stereoPreviewDirty = true; }, true, true);
                    stereoHelp(items, "EXTBG: the plane's high-priority pixels are drawn again\nas BG2 above the sprites. Their depth, usually the same\nas the plane's.");
                }
            }
        }
        AddMenuHeader2(items, "Focus"_s);
        AddMenuGauge(items, "  Back"_s, -8, 0, *stereoEditField(3),
            []( int val ) { if (CheckAndUpdate( *stereoEditField(3), val )) s_stereoPreviewDirty = true; }, true);
        stereoHelp(items, "Back edge of the focus zone. Layers inside Back..Front\nare untouched; fade, haze and blur grow with the distance\nbeyond it (gray depth values in the list).");
        AddMenuGauge(items, "  Front"_s, 0, 8, *stereoEditField(4),
            []( int val ) { if (CheckAndUpdate( *stereoEditField(4), val )) s_stereoPreviewDirty = true; }, true);
        stereoHelp(items, "Front edge of the focus zone (see Back).");

        AddMenuHeader2(items, "Effects"_s);
        AddMenuGauge(items, "  Fade"_s, 0, 8, *stereoEditField(0),
            []( int val ) { if (CheckAndUpdate( *stereoEditField(0), val )) s_stereoPreviewDirty = true; }, true);
        stereoHelp(items, "Darkens layers behind the focus zone, more the deeper\nthey sit.");
        AddMenuGauge(items, "  Haze"_s, 0, 8, *stereoEditField(1),
            []( int val ) { if (CheckAndUpdate( *stereoEditField(1), val )) s_stereoPreviewDirty = true; }, true);
        stereoHelp(items, "Fogs layers behind the focus zone, more the deeper\nthey sit.");
        AddMenuGauge(items, "  Blur"_s, 0, 8, *stereoEditField(2),
            []( int val ) { if (CheckAndUpdate( *stereoEditField(2), val )) s_stereoPreviewDirty = true; }, true);
        stereoHelp(items, "Smudges layers outside the focus zone, back and front,\nmore the farther from it. Costs GPU time: Blur Quality\nAuto drops to Light when a frame is missed. May show\nsmall artifacts at layer edges.");
        s_stereoFxLast = (int)items.size();

        AddMenuDisabledOption(items, ""_s);
        AddMenuHeader2(items, "Settings"_s);
        AddMenuPicker(items, "  Slider Response"_s,
            "Discrete: shifts snap to whole pixels - layers always move as one solid block, but the slider steps through few levels. Continuous: smooth analog response; at partial slider a layer can visibly split. At FULL slider both modes are identical."_s,
            makePickerOptions({"Discrete (solid layers)", "Continuous (smooth)"}),
            settings3DS.StereoShiftMode, DIALOG_TYPE_INFO, true,
            []( int val ) {
                if (CheckAndUpdate( settings3DS.StereoShiftMode, val )) {
                    stereo3dRestorePausedLook();   // live: the shift rounding shows at partial slider
                    s_stereoPreviewDirty = true;
                }
            });
        AddMenuPicker(items, "  Edge Cleanup"_s,
            "The per-layer parallax corrupts a few columns at the screen edges. Trim narrows the game window (scale kept); Zoom crops them away, absorbed by the stretch; Off shows the raw edges. Applies to the whole game - every layer, every profile."_s,
            makePickerOptions({"Off", "Trim", "Zoom"}), settings3DS.StereoEdgeMode, DIALOG_TYPE_INFO, true,
            []( int val ) {
                if (CheckAndUpdate( settings3DS.StereoEdgeMode, val )) {
                    // live, both buffers - the menu's one-pass redraw left the
                    // other buffer on the old crop (Trim -> Zoom broke the top screen)
                    stereo3dRestorePausedLook();
                    s_stereoPreviewDirty = true;
                }
            });
        AddMenuPicker(items, "  Blur Quality"_s,
            "Auto: Full while the game holds its frame rate, Light the moment a frame drops, back to Full after a run of clean seconds - a longer run each time it has to switch again soon. Auto with Off: the same, and if Light still drops frames for two seconds the blur switches off until a few clean seconds pass - for games that sit at the limit of an Old 3DS. Full: two ghost copies smear both sides - the softest look. Light: one ghost per eye, on opposite sides in the two eyes - half the blur's cost.",
            makeBlurQualityOptions(),
            settings3DS.StereoBlurQuality, DIALOG_TYPE_INFO, true,
            []( int val ) {
                if (CheckAndUpdate( settings3DS.StereoBlurQuality, val )) {
                    stereo3dRestorePausedLook();   // live outside the gauges too
                    s_stereoPreviewDirty = true;
                }
            });
        AddMenuCheckbox(items, "  Fill Priority Gaps"_s, settings3DS.StereoFillGaps != 0,
            []( int val ) {
                int v = val ? 1 : 0;
                if (CheckAndUpdate( settings3DS.StereoFillGaps, v )) {
                    settings3DS.isDirty = true;
                    stereo3dRestorePausedLook();   // live, like the layer toggles
                }
            });
        stereoHelp(items, "Splitting a BG's two priorities uncovers a strip that\nbelongs to neither; this paints it with the far one.");
        AddMenuCheckbox(items, "  Hide Unused Layers"_s, settings3DS.StereoHideUnused != 0,
            []( int val ) {
                int v = val ? 1 : 0;
                if (CheckAndUpdate( settings3DS.StereoHideUnused, v )) {
                    settings3DS.isDirty = true;
                    stereo3dMarkTabsDirty();   // rebuild with the rows filtered
                }
            });
        stereoHelp(items, "Rows the paused screen did not draw are dimmed; this\nhides them instead. Disabled layer toggles stay visible\nso you can reenable them. Hidden depths are preserved.");
        AddMenuDisabledOption(items, ""_s);

        AddMenuHeader2(items, "Tools"_s);
        // the actions, with their help on SELECT (issue #75)
        static std::vector<std::pair<std::string, std::function<void(int)>>> tools;
        tools.clear();
        tools.push_back({ "Scene Matcher Info", [&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab; bool isDialog = false;
            char info[512];
            settings3dsStereoMatchInfo(info, sizeof(info));
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Scene Matcher Info",
                info, Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo,
                makeOptionsForOk(), -1, false, 8);
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        } });
        tools.push_back({ "Set as Global Default", [&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab; bool isDialog = false;
            bool confirmed = confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
                "Set as Global Default",
                "Use this game's look (depths, focus, effects) as the\nstarting point for games without their own settings?", true, true);
            if (!confirmed) return;

            settingsSaveStereo3DDefault();
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Set as Global Default",
                "Saved to stereo3d/default.3d. Games without a .3d\nfile now start from this look.",
                Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, makeOptionsForOk(), -1, false);
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        } });
        tools.push_back({ "Copy 3D Settings From...", [&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab; bool isDialog = false;

            char curPath[PATH_MAX], legacyPath[PATH_MAX];
            stereo3dGamePath(curPath, sizeof(curPath), "stereo3d");
            stereo3dLegacyPath(legacyPath, sizeof(legacyPath), "stereo3d");
            const char *curBase = strrchr(curPath, '/');
            curBase = curBase ? curBase + 1 : curPath;
            const char *legacyBase = strrchr(legacyPath, '/');
            legacyBase = legacyBase ? legacyBase + 1 : legacyPath;

            char dirPath[PATH_MAX];
            snprintf(dirPath, sizeof(dirPath), "%s/stereo3d", settings3DS.RootDir);

            std::vector<std::string> files;
            DIR *d = opendir(dirPath);
            if (d) {
                struct dirent *e;
                while ((e = readdir(d)) != NULL) {
                    if (e->d_name[0] == '.') continue;
                    size_t len = strlen(e->d_name);
                    if (len < 4 || strcasecmp(e->d_name + len - 3, ".3d") != 0) continue;
                    if (strcasecmp(e->d_name, "default.3d") == 0) continue;
                    if (strcmp(e->d_name, curBase) == 0) continue;
                    if (strcmp(e->d_name, legacyBase) == 0) continue;   // this game's pre-migration file
                    files.push_back(e->d_name);
                }
                closedir(d);
            }
            std::sort(files.begin(), files.end());

            if (files.empty()) {
                menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Copy 3D Settings From",
                    "No other game has 3D settings saved yet.",
                    Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, makeOptionsForOk(), -1, false);
                menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
                return;
            }

            std::vector<SMenuItem> fileItems;
            for (size_t i = 0; i < files.size(); i++)
                AddMenuDialogOption(fileItems, (int)i, files[i].substr(0, files[i].size() - 3), ""_s);

            int idx = menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Copy 3D Settings From",
                "Import another game's look as this game's settings.",
                Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, fileItems, -1, true);
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
            if (idx < 0 || idx >= (int)files.size()) return;

            bool confirmed = confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
                "Copy 3D Settings From",
                "Replace this game's 3D settings with that look?\nThis game's profiles will be removed.", true, true);
            if (!confirmed) return;

            // import only the global look: profiles/binds/watch are
            // per-game fingerprints and stay behind
            char srcPath[PATH_MAX * 2];
            snprintf(srcPath, sizeof(srcPath), "%s/%s", dirPath, files[idx].c_str());
            FILE *in = fopen(srcPath, "r");
            FILE *out = curPath[0] != '\0' ? fopen(curPath, "w") : NULL;
            if (in && out) {
                char line[96];
                while (fgets(line, sizeof(line), in)) {
                    if (strncmp(line, "PROFILE=", 8) == 0 ||
                        strncmp(line, "WATCH=", 6) == 0 ||
                        strncmp(line, "BIND=", 5) == 0)
                        break;
                    fputs(line, out);
                }
            }
            if (in) fclose(in);
            if (out) fclose(out);

            int savedWatch = settings3DS.StereoWatchAddr;   // game metadata, keep
            settingsLoadStereo3D();
            settings3DS.StereoWatchAddr = savedWatch;
            settings3dsStereoApplyDefault();
            settings3DS.isDirty = true;
            stereo3dMarkTabsDirty();
        } });
        tools.push_back({ "Backup 3D Settings", [&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab; bool isDialog = false;
            char path[PATH_MAX], bak[PATH_MAX];
            stereo3dGamePath(path, sizeof(path), "stereo3d");
            // hidden sibling folder keeps the shareable stereo3d/ clean
            stereo3dGamePath(bak, sizeof(bak), ".stereo3d-bak");

            settingsSaveStereo3D();
            bool ok = path[0] != '\0' && bak[0] != '\0' && stereoCopyFile(path, bak);
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Backup 3D Settings",
                ok ? "Snapshot saved. 'Restore 3D Settings Backup' brings\nit back at any time."
                   : "Could not write the backup file.",
                Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, makeOptionsForOk(), -1, false);
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        } });
        tools.push_back({ "Restore 3D Settings Backup", [&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab; bool isDialog = false;
            char path[PATH_MAX], bak[PATH_MAX];
            stereo3dGamePath(path, sizeof(path), "stereo3d");
            stereo3dGamePath(bak, sizeof(bak), ".stereo3d-bak");
            stereo3dMigrateLegacy(bak, ".stereo3d-bak");   // snapshots from older builds

            if (bak[0] == '\0' || !IsFileExists(bak)) {
                menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Restore 3D Settings Backup",
                    "No backup found for this game yet.\nUse 'Backup 3D Settings' to create one.",
                    Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, makeOptionsForOk(), -1, false);
                menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
                return;
            }

            bool confirmed = confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
                "Restore 3D Settings Backup",
                "This OVERWRITES all current 3D settings AND\nprofiles of this game with the snapshot. Restore?", true, true);
            if (!confirmed) return;

            if (path[0] != '\0' && stereoCopyFile(bak, path)) {
                settingsLoadStereo3D();
                settings3dsStereoApplyDefault();
                settings3DS.isDirty = true;
                stereo3dMarkTabsDirty();
            }
        } });
        tools.push_back({ "Reset 3D Settings", [&menuTabs, &currentMenuTab](int val) {
            SMenuTab dialogTab; bool isDialog = false;
            bool confirmed = confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
                "Reset 3D Settings",
                "Delete ALL profiles and their screen binds, and\nrestore the Default profile to factory values?", true, true);
            if (!confirmed) return;

            settingsResetStereo3D();
            settings3dsStereoApplyDefault();
            settings3DS.isDirty = true;
            stereo3dMarkTabsDirty();
        } });

        // the six actions as rows (Jorge: a dialog for them was one step too many)
        static const char *toolHelp[6] = {
            "What the scene matcher sees on the screen you paused on:\nthe PPU signature and the profile it picked.",
            "Use this game's look (depths, focus, effects) as the\nstarting point for games without their own settings.",
            "Import another game's look as this game's settings.\nThis game's profiles are removed.",
            "Snapshot the current 3D setup before experimenting.\nRestore brings it back at any time.",
            "Overwrites all current 3D settings and profiles of\nthis game with the snapshot.",
            "Deletes every profile and restores factory values.",
        };
        for (size_t ti = 0; ti < tools.size(); ti++) {
            items.emplace_back(tools[ti].second, MenuItemType::Action, "  " + tools[ti].first, ""_s);
            if (ti < 6) stereoHelp(items, toolHelp[ti]);
        }
    }
    AddMenuDisabledOption(items, ""_s);
};

void makeControlsMenu(std::vector<SMenuItem>& items, std::vector<SMenuTab>& menuTabs, int& currentMenuTab) {
    items.clear();

    const char *t3dsButtonNames[10];
    t3dsButtonNames[BTN3DS_A] = "3DS A Button";
    t3dsButtonNames[BTN3DS_B] = "3DS B Button";
    t3dsButtonNames[BTN3DS_X] = "3DS X Button";
    t3dsButtonNames[BTN3DS_Y] = "3DS Y Button";
    t3dsButtonNames[BTN3DS_L] = "3DS L Button";
    t3dsButtonNames[BTN3DS_R] = "3DS R Button";
    t3dsButtonNames[BTN3DS_ZL] = "3DS ZL Button";
    t3dsButtonNames[BTN3DS_ZR] = "3DS ZR Button";
    t3dsButtonNames[BTN3DS_SELECT] = "3DS SELECT Button";
    t3dsButtonNames[BTN3DS_START] = "3DS START Button";

    AddMenuHeader1(items, "EMULATOR INGAME FUNCTIONS"_s);


    AddMenuCheckbox(items, "  Apply hotkey mappings to all games"_s, settings3DS.UseGlobalEmuControlKeys,
                []( int val )
                {
                    CheckAndUpdateToggle( settings3DS.UseGlobalEmuControlKeys, val );
                    if (settings3DS.UseGlobalEmuControlKeys) {
                        for (int i = 0; i < HOTKEYS_COUNT; ++i)
                            settings3DS.GlobalButtonHotkeys[i].MappingBitmasks[0] = settings3DS.ButtonHotkeys[i].MappingBitmasks[0];
                    }
                    else {
                        for (int i = 0; i < HOTKEYS_COUNT; ++i)
                            settings3DS.ButtonHotkeys[i].MappingBitmasks[0] = settings3DS.GlobalButtonHotkeys[i].MappingBitmasks[0];
                    }
                });

    for (int displayIdx = 0; displayIdx < HOTKEYS_COUNT; ++displayIdx) {
        int i = hotkeyDisplayOrder[displayIdx];
        AddMenuPicker( items,  hotkeysData[i][1], hotkeysData[i][2], makeOptionsFor3DSButtonMapping(), 
            settings3DS.UseGlobalEmuControlKeys ? settings3DS.GlobalButtonHotkeys[i].MappingBitmasks[0] : settings3DS.ButtonHotkeys[i].MappingBitmasks[0], DIALOG_TYPE_INFO, true,
            [i]( int val ) {
                if (settings3DS.UseGlobalEmuControlKeys)
                    CheckAndUpdate( settings3DS.GlobalButtonHotkeys[i].MappingBitmasks[0], (u32)val );
                else
                    CheckAndUpdate( settings3DS.ButtonHotkeys[i].MappingBitmasks[0], (u32)val );
            }
        );
    }

    AddMenuDisabledOption(items, ""_s);

    AddMenuHeader1(items, "BUTTON CONFIGURATION"_s);
    AddMenuCheckbox(items, "  Apply button mappings to all games"_s, settings3DS.UseGlobalButtonMappings,
                []( int val )
                {
                    CheckAndUpdateToggle( settings3DS.UseGlobalButtonMappings, val );

                    if (settings3DS.UseGlobalButtonMappings) {
                        for (int i = 0; i < 10; i++)
                            for (int j = 0; j < 4; j++)
                                settings3DS.GlobalButtonMapping[i][j] = settings3DS.ButtonMapping[i][j];
                        settings3DS.GlobalBindCirclePad = settings3DS.BindCirclePad;
                    }
                    else {
                        for (int i = 0; i < 10; i++)
                            for (int j = 0; j < 4; j++)
                                settings3DS.ButtonMapping[i][j] = settings3DS.GlobalButtonMapping[i][j];
                        settings3DS.BindCirclePad = settings3DS.GlobalBindCirclePad;
                    }

                });
    AddMenuCheckbox(items, "  Apply rapid fire settings to all games"_s, settings3DS.UseGlobalTurbo,
                []( int val )
                {
                    CheckAndUpdateToggle( settings3DS.UseGlobalTurbo, val );
                    if (settings3DS.UseGlobalTurbo) {
                        for (int i = 0; i < 8; i++)
                            settings3DS.GlobalTurbo[i] = settings3DS.Turbo[i];
                    }
                    else {
                        for (int i = 0; i < 8; i++)
                            settings3DS.Turbo[i] = settings3DS.GlobalTurbo[i];
                    }
                });
    
    
    AddMenuHeader2(items, "Analog to Digital Type"_s);
    AddMenuCheckbox(items, "  Bind Circle Pad to D-Pad"_s, settings3DS.UseGlobalButtonMappings ? settings3DS.GlobalBindCirclePad : settings3DS.BindCirclePad,
                  []( int val ) {
                    if (CheckAndUpdateToggle(settings3DS.UseGlobalButtonMappings ? settings3DS.GlobalBindCirclePad : settings3DS.BindCirclePad, val)) {
                        // reset hotkeys that conflict with the new circle pad binding;
                        // the rebuild regenerates each hotkey picker's options and value
                        for (int i = 0; i < HOTKEYS_COUNT; ++i)
                            ResetHotkeyIfNecessary(i, val);
                        menu3dsMarkTabDirty(TAB_CONTROLS);
                    }
                });
    items.back().PickerDescription = "Makes the Circle Pad act as the SNES D-Pad.\nWhen disabled, the Circle Pad is available\nfor hotkeys.";
                
    for (size_t i = 0; i < 10; ++i) {
        // skip option for ZL and ZR button when device is O3DS/O2DS
        if ((i == BTN3DS_ZL || i == BTN3DS_ZR) && !settings3DS.isNew3DS) {
            continue;
        }

        std::string optionButtonName = std::string(t3dsButtonNames[i]);
        AddMenuHeader2(items, optionButtonName);

        for (size_t j = 0; j < 3; ++j) {
            AddMenuPicker( items, "  Maps to"_s, ""_s, makeOptionsForButtonMapping(), 
                settings3DS.UseGlobalButtonMappings ? settings3DS.GlobalButtonMapping[i][j] : settings3DS.ButtonMapping[i][j],
                DIALOG_TYPE_INFO, true,
                [i, j]( int val ) {
                    if (settings3DS.UseGlobalButtonMappings)
                        CheckAndUpdate( settings3DS.GlobalButtonMapping[i][j], val );
                    else
                        CheckAndUpdate( settings3DS.ButtonMapping[i][j], val );
                }
            );
        }

        if (i < 8)
            AddMenuGauge(items, "  Rapid-Fire Speed"_s, 0, 10, 
                settings3DS.UseGlobalTurbo ? settings3DS.GlobalTurbo[i] : settings3DS.Turbo[i],
                [i]( int val )
                {
                    if (settings3DS.UseGlobalTurbo)
                        CheckAndUpdate( settings3DS.GlobalTurbo[i], val ); 
                    else
                        CheckAndUpdate( settings3DS.Turbo[i], val ); 
                });
        
    }
}

//-------------------------------------------------------
// Sets up all the cheats to be displayed in the menu.
//-------------------------------------------------------

void makeCheatMenu(std::vector<SMenuItem>& items)
{
    int cheatsActive = 0;

    items.clear();

    if (Cheat.num_cheats > 0) {
        items.reserve(Cheat.num_cheats + 1); 
    } else {
        items.reserve(1);
    }

    if (Cheat.num_cheats > 0) {
        AddMenuHeader1(items, "");

        char buffer[128]; 

        for (uint32 i = 0; i < static_cast<uint32>(MAX_CHEATS) && i < Cheat.num_cheats; i++) {
            std::string name = Cheat.c[i].name;
            if (utils3dsIsAllUppercase(Cheat.c[i].name)) {
                for (size_t j = 1; j < name.length(); j++) {
                    if (std::isalpha(name[j])) {
                        name[j] = std::tolower(name[j]);
                    }
                }
            }

            snprintf(buffer, sizeof(buffer), "  %s", Cheat.c[i].name);

            if (Cheat.c[i].enabled) {
                cheatsActive++;
            }

            items.emplace_back(
                nullptr, 
                MenuItemType::Checkbox, 
                buffer, 
                Cheat.c[i].cheat_code, 
                Cheat.c[i].enabled ? 1 : 0
            );
        }
    }
    else {
        char romName[NAME_MAX + 1];
        utils3dsGetTrimmedBasename(Memory.ROMFilename, romName, sizeof(romName), false);

        static char message[PATH_MAX];
        snprintf(message, sizeof(message),
            "\nNo cheats found for this game. To enable cheats, copy\n"
            "\"%s.chx\" (or *.cht) into folder \"%s\" on your sd card.\n"
            "\n\nGame-Genie and Pro Action Replay Codes are supported.\n"
            "Format for *.chx is [Y/N],[CheatCode],[Name].\n"
            "See %s for more info\n"
            "\n\nCheat collection (roughly tested): %s",
            romName,
            "3ds/snes9x_3ds/cheats",
            "github.com/matbo87/snes9x_3ds-assets",
            "https://github.com/matbo87/snes9x_3ds-assets/releases/download/v0.1.0/cheats.zip");

        items.emplace_back(nullptr, MenuItemType::Textarea, message, "");
    }

    menu3dsSetCheatsCount(items[0], cheatsActive, Cheat.num_cheats);
}

//----------------------------------------------------------------------
// Read/write all possible game specific settings.
//----------------------------------------------------------------------
bool settingsReadWriteFullListByGame(bool writeMode)
{
    char path[PATH_MAX];
    file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ".cfg", "configs");
    
    if (path[0] == '\0') {
        return false;
    }
    
    BufferedFileWriter stream;

    if (writeMode) {
        if (!stream.open(path, "w"))
            return false;
    } else {
        if (!stream.open(path, "r"))
            return false;
        config3dsResetParseWarning();
    }

    char version[16];
    snprintf(version, sizeof(version), "%.1f", GAME_CONFIG_FILE_TARGET_VERSION);
    config3dsReadWriteString(stream, writeMode, "# v%s\n", "# v%15[^\n]\n", version);

    // if writing, we are definitely on the latest version
    // if reading, we parse what we just read into 'version'
    float detectedConfigVersion = writeMode 
        ? GAME_CONFIG_FILE_TARGET_VERSION 
        : config3dsGetVersionFromFile(true, version);

    config3dsReadWriteInt32(stream, writeMode, "# Do not modify this file or risk losing your settings.\n", NULL, 0, 0);

    // skip reading Framerate setting from older cfg files to avoid expected parse-mismatch warnings
    if (writeMode || detectedConfigVersion >= 1.2f) {
        config3dsReadWriteEnum(stream, writeMode, "Framerate=%d\n", &settings3DS.Framerate, 0, 1);
    }

    if (writeMode || detectedConfigVersion >= 1.4f) {
        config3dsReadWriteEnum(stream, writeMode, "CropEnabled=%d\n", &settings3DS.CropEnabled, 0, 1);
        config3dsReadWriteInt32(stream, writeMode, "CropTop=%d\n", &settings3DS.CropTop, 0, 32);
        config3dsReadWriteInt32(stream, writeMode, "CropBottom=%d\n", &settings3DS.CropBottom, 0, 32);
        config3dsReadWriteEnum(stream, writeMode, "Overscan=%d\n", &settings3DS.Overscan, 0, 1);
        config3dsReadWriteEnum(stream, writeMode, "FrameSync=%d\n", &settings3DS.FrameSync, 0, 1);
        config3dsReadWriteEnum(stream, writeMode, "Mode7BilinearFilter=%d\n", &settings3DS.Mode7BilinearFilter, 0, 1);
        config3dsReadWriteInt32(stream, writeMode, "AudioBuffer=%d\n", &settings3DS.AudioBuffer, 0, 2);
    }

    if (writeMode || detectedConfigVersion >= 1.5f) {
        config3dsReadWriteEnum(stream, writeMode, "EnhancedResolution=%d\n", &settings3DS.EnhancedResolution, 0, 2);
        config3dsReadWriteEnum(stream, writeMode, "PaletteDeferBgMask=%d\n", &settings3DS.PaletteDeferBgMask, 0, 7);
    }

    if (writeMode || detectedConfigVersion >= 1.9f) {
        config3dsReadWriteInt32(stream, writeMode, "Msu1Volume=%d\n", &settings3DS.Msu1Volume, 0, 8);
    }
    else if (detectedConfigVersion >= 1.6f) {
        // Interim MSU-1 builds wrote extra keys here; consume them so the
        // sequential parse stays aligned, then remap to the gauge scale.
        if (detectedConfigVersion < 1.7f)
            config3dsReadWriteInt32(stream, writeMode, "Msu1Enabled=%d\n", NULL, 0, 1);
        config3dsReadWriteInt32(stream, writeMode, "Msu1Volume=%d\n", &settings3DS.Msu1Volume, 0, 8);
        if (detectedConfigVersion >= 1.8f)
            settings3DS.Msu1Volume += 4;    // v1.8 scale was 0..4 = 100%..200%
    }

    if (writeMode || detectedConfigVersion >= 2.0f) {
        config3dsReadWriteEnum(stream, writeMode, "IdleLoopSkip=%d\n", &settings3DS.IdleLoopSkip, 0, 1);
    }

    config3dsReadWriteInt32(stream, writeMode, "Frameskips=%d\n", &settings3DS.MaxFrameSkips, 0, 4);
    if (writeMode || detectedConfigVersion >= 1.9f) {
        config3dsReadWriteInt32(stream, writeMode, "Vol=%d\n", &settings3DS.Volume, 0, SND3DS_VOLUME_MAX);
    } else {
        // Pre-gauge scale was 0..4 = 100%..200%; gauge midpoint 4 = 100%.
        config3dsReadWriteInt32(stream, writeMode, "Vol=%d\n", &settings3DS.Volume, 0, 4);
        settings3DS.Volume += 4;
    }
    config3dsReadWriteInt32(stream, writeMode, "PalFix=%d\n", &settings3DS.PaletteFix, 0, 3);

    config3dsReadWriteEnum(stream, writeMode, "AutoSavestate=%d\n", &settings3DS.AutoSavestate, 0, 1);
    config3dsReadWriteInt32(stream, writeMode, "SRAMInterval=%d\n", &settings3DS.SRAMSaveInterval, 0, 4);
    config3dsReadWriteEnum(stream, writeMode, "ForceSRAMWrite=%d\n", &settings3DS.ForceSRAMWriteOnPause, 0, 1);
    config3dsReadWriteEnum(stream, writeMode, "BindCirclePad=%d\n", &settings3DS.BindCirclePad, 0, 1);
    config3dsReadWriteInt32(stream, writeMode, "LastSaveSlot=%d\n", &settings3DS.CurrentSaveSlot, 0, 5);

    static const char *buttonName[10] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "SELECT","START"};
    char keyBuf[64];

    for (int i = 0; i < 10; ++i) {
        for (int j = 0; j < 3; ++j) {
            snprintf(keyBuf, sizeof(keyBuf), "ButtonMap%s_%d=%%d\n", buttonName[i], j);
            config3dsReadWriteInt32(stream, writeMode, keyBuf, &settings3DS.ButtonMapping[i][j]);
        }
    }

    static const char *turboButtonName[8] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR"};
    for (int i = 0; i < 8; ++i) {
        snprintf(keyBuf, sizeof(keyBuf), "Turbo%s=%%d\n", turboButtonName[i]);
        config3dsReadWriteInt32(stream, writeMode, keyBuf, &settings3DS.Turbo[i], 0, 10);
    }

    // skip reading new hotkey schema from older cfg files and map legacy key names in-place
    bool usesLegacyHotkeys = !writeMode && detectedConfigVersion < 1.3f;
    for (int i = 0; i < HOTKEYS_COUNT; ++i) {
        if (!strlen(hotkeysData[i][0])) {
            continue;
        }

        const char* hotkeyName = hotkeysData[i][0];
        if (usesLegacyHotkeys) {
            if (i == HOTKEY_FAST_FORWARD_HOLD) {
                settings3DS.ButtonHotkeys[i].SetSingleMapping(0);
                continue;
            }

            if (i == HOTKEY_FAST_FORWARD_TOGGLE) {
                hotkeyName = "DisableFramelimitHold";
            }
        }

        snprintf(keyBuf, sizeof(keyBuf), "ButtonMapping%s_0=%%d\n", hotkeyName);
        config3dsReadWriteBitmask(stream, writeMode, keyBuf, &settings3DS.ButtonHotkeys[i].MappingBitmasks[0]);
    }

    return true;
}


//----------------------------------------------------------------------
// Read/write all possible global settings.
//----------------------------------------------------------------------
bool settingsReadWriteFullListGlobal(bool writeMode)
{
    char globalConfig[PATH_MAX];
    snprintf(globalConfig, sizeof(globalConfig), "%s/%s", settings3DS.RootDir, "settings.cfg");
    
    BufferedFileWriter stream;

    if (writeMode) {
        if (!stream.open(globalConfig, "w"))
            return false;
    } else {
        if (!stream.open(globalConfig, "r"))
            return false;
        config3dsResetParseWarning();
    }


    char version[16];
    snprintf(version, sizeof(version), "%.1f", GLOBAL_CONFIG_FILE_TARGET_VERSION);
    config3dsReadWriteString(stream, writeMode, "# v%s\n", "# v%15[^\n]\n", version);

    // if writing, we are definitely on the latest version
    // if reading, we parse what we just read into 'version'
    float detectedConfigVersion = writeMode 
        ? GLOBAL_CONFIG_FILE_TARGET_VERSION 
        : config3dsGetVersionFromFile(false, version);

    config3dsReadWriteInt32(stream, writeMode, "# Do not modify this file or risk losing your settings.\n", NULL, 0, 0);
    config3dsReadWriteEnum(stream, writeMode, "GameScreen=%d\n", &settings3DS.GameScreen, 0, 1);
    config3dsReadWriteEnum(stream, writeMode, "Theme=%d\n", &settings3DS.Theme, 0, TOTALTHEMECOUNT - 1);
    config3dsReadWriteEnum(stream, writeMode, "GameThumbnailType=%d\n", &settings3DS.GameThumbnailType, 0, 3);
    config3dsReadWriteEnum(stream, writeMode, "ScreenStretch=%d\n", &settings3DS.ScreenStretch, 0, 7);
    
    if (writeMode || detectedConfigVersion >= 1.6f) {
        config3dsReadWriteEnum(stream, writeMode, "SaveStateScreenshots=%d\n", &settings3DS.SaveStateScreenshots, 0, 1);
        config3dsReadWriteInt32(stream, writeMode, "ScanlineIntensity=%d\n", &settings3DS.ScanlineIntensity, 0, SCANLINE_INTENSITY_MAX);
    } else if (!writeMode) {
        const int legacyStretch = static_cast<int>(settings3DS.ScreenStretch);
        if (legacyStretch == 5) {
            settings3DS.ScreenStretch = Setting::ScreenStretch::Fit_4_3;
        } else if (legacyStretch == 7) {
            settings3DS.ScreenStretch = Setting::ScreenStretch::Full;
        }
    }

    config3dsReadWriteEnum(stream, writeMode, "GameOverlay=%d\n", &settings3DS.GameOverlay, 0, 3);
    config3dsReadWriteEnum(stream, writeMode, "GameOverlayAutoFit=%d\n", &settings3DS.GameOverlayAutoFit, 0, 1);
    config3dsReadWriteEnum(stream, writeMode, "SecondScreenBg=%d\n", &settings3DS.SecondScreenBg, 0, 3);
    config3dsReadWriteInt32(stream, writeMode, "SecondScreenBgOpacity=%d\n", &settings3DS.SecondScreenBgOpacity, 1, OPACITY_STEPS);
    config3dsReadWriteEnum(stream, writeMode, "GameScreenBg=%d\n", &settings3DS.GameScreenBg, 0, 3);
    config3dsReadWriteInt32(stream, writeMode, "GameScreenBgOpacity=%d\n", &settings3DS.GameScreenBgOpacity, 1, OPACITY_STEPS);
    config3dsReadWriteEnum(stream, writeMode, "Disable3DSlider=%d\n", &settings3DS.Disable3DSlider, 0, 1);

    if (writeMode || detectedConfigVersion >= 1.6f) {
        config3dsReadWriteEnum(stream, writeMode, "Intensity3D=%d\n", &settings3DS.Intensity3D, 0, 2);
    }

    if (writeMode || detectedConfigVersion >= 1.7f) {
        config3dsReadWriteInt32(stream, writeMode, "Msu1VideoFps=%d\n", &settings3DS.Msu1VideoFps, 0, 5);
    }

    // Gauge-era leftovers (v1.8-2.0 wrote different keys here) hit the parse
    // mismatch, keep defaults for the rest and self-heal on the next save.
    if (writeMode || detectedConfigVersion >= 2.1f) {
        config3dsReadWriteInt32(stream, writeMode, "GlobalMsu1Volume=%d\n", &settings3DS.GlobalMsu1Volume, 0, 8);
    }
    
    config3dsReadWriteEnum(stream, writeMode, "Font=%d\n", &settings3DS.Font, 0, 2);
    config3dsReadWriteEnum(stream, writeMode, "LogFileEnabled=%d\n", &settings3DS.LogFileEnabled, 0, 1);

    if (writeMode || detectedConfigVersion >= 2.2f) {
        config3dsReadWriteInt32(stream, writeMode, "UpdateChannel=%d\n", &settings3DS.UpdateChannel, 0, 1);
        config3dsReadWriteEnum(stream, writeMode, "UpdateAutoCheck=%d\n", &settings3DS.UpdateAutoCheck, 0, 1);
    }

    if (writeMode || detectedConfigVersion >= 2.3f) {
        config3dsReadWriteInt32(stream, writeMode, "StereoShiftMode=%d\n", &settings3DS.StereoShiftMode, 0, 1);
    }

    if (writeMode || detectedConfigVersion >= 2.4f) {
        config3dsReadWriteInt32(stream, writeMode, "StereoFillGaps=%d\n", &settings3DS.StereoFillGaps, 0, 1);
    }

    if (writeMode || detectedConfigVersion >= 2.5f) {
        config3dsReadWriteInt32(stream, writeMode, "StereoBlurQuality=%d\n", &settings3DS.StereoBlurQuality, 0, 3);
        // v2.5 wrote 0 = Full as an implicit default; v2.6 renumbers to
        // 0 = Auto, 1 = Full, 2 = Light and adopts Auto for those files
        if (!writeMode && detectedConfigVersion < 2.6f)
            settings3DS.StereoBlurQuality = 0;
    }
    if (writeMode || detectedConfigVersion >= 2.7f) {
        config3dsReadWriteInt32(stream, writeMode, "StereoHideUnused=%d\n", &settings3DS.StereoHideUnused, 0, 1);
    }
    if (writeMode || detectedConfigVersion >= 2.8f) {
        config3dsReadWriteEnum(stream, writeMode, "AutoSaveLoad=%d\n", &settings3DS.AutoSaveLoad, 0, 1);
    }

    char formatBuf[64];
    snprintf(formatBuf, sizeof(formatBuf), "DefaultDir=%%%zu[^\n]\n", sizeof(settings3DS.defaultDir) - 1);
    config3dsReadWriteString(stream, writeMode, "DefaultDir=%s\n", formatBuf, settings3DS.defaultDir);
    snprintf(formatBuf, sizeof(formatBuf), "LastSelectedDir=%%%zu[^\n]\n", sizeof(settings3DS.lastSelectedDir) - 1);
    config3dsReadWriteString(stream, writeMode, "LastSelectedDir=%s\n", formatBuf, settings3DS.lastSelectedDir);
    snprintf(formatBuf, sizeof(formatBuf), "LastSelectedFilename=%%%zu[^\n]\n", sizeof(settings3DS.lastSelectedFilename) - 1);
    config3dsReadWriteString(stream, writeMode, "LastSelectedFilename=%s\n", formatBuf, settings3DS.lastSelectedFilename);

    if (writeMode || detectedConfigVersion >= 2.1f) {
        config3dsReadWriteInt32(stream, writeMode, "Vol=%d\n", &settings3DS.GlobalVolume, 0, SND3DS_VOLUME_MAX);
    } else {
        // Pre-gauge scale was 0..4 = 100%..200%; gauge midpoint 4 = 100%.
        config3dsReadWriteInt32(stream, writeMode, "Vol=%d\n", &settings3DS.GlobalVolume, 0, 4);
        settings3DS.GlobalVolume += 4;
    }
    config3dsReadWriteEnum(stream, writeMode, "BindCirclePad=%d\n", &settings3DS.GlobalBindCirclePad, 0, 1);

    static const char *buttonName[10] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "SELECT","START"};
    char keyBuf[64];

    for (int i = 0; i < 10; ++i) {
        for (int j = 0; j < 3; ++j) {
            snprintf(keyBuf, sizeof(keyBuf), "ButtonMap%s_%d=%%d\n", buttonName[i], j);
            config3dsReadWriteInt32(stream, writeMode, keyBuf, &settings3DS.GlobalButtonMapping[i][j]);
        }
    }
    
    static const char *turboButtonName[8] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR"};
    for (int i = 0; i < 8; ++i) {
        snprintf(keyBuf, sizeof(keyBuf), "Turbo%s=%%d\n", turboButtonName[i]);
        config3dsReadWriteInt32(stream, writeMode, keyBuf, &settings3DS.GlobalTurbo[i], 0, 10);
    }

    // skip reading new hotkey schema from older cfg files and map legacy key names in-place
    bool usesLegacyGlobalHotkeys = !writeMode && detectedConfigVersion < 1.5f;
    for (int i = 0; i < HOTKEYS_COUNT; ++i) {
        if (!strlen(hotkeysData[i][0])) {
            continue;
        }

        const char* hotkeyName = hotkeysData[i][0];
        if (usesLegacyGlobalHotkeys) {
            if (i == HOTKEY_FAST_FORWARD_HOLD) {
                settings3DS.GlobalButtonHotkeys[i].SetSingleMapping(0);
                continue;
            }

            if (i == HOTKEY_FAST_FORWARD_TOGGLE) {
                hotkeyName = "DisableFramelimitHold";
            }
        }

        snprintf(keyBuf, sizeof(keyBuf), "ButtonMapping%s_0=%%d\n", hotkeyName);
        config3dsReadWriteBitmask(stream, writeMode, keyBuf, &settings3DS.GlobalButtonHotkeys[i].MappingBitmasks[0]);
    }

    config3dsReadWriteEnum(stream, writeMode, "ScreenFilter=%d\n", &settings3DS.ScreenFilter, 0, 2);

    config3dsReadWriteEnum(stream, writeMode, "UseGlobalButtonMappings=%d\n", &settings3DS.UseGlobalButtonMappings, 0, 1);
    config3dsReadWriteEnum(stream, writeMode, "UseGlobalTurbo=%d\n", &settings3DS.UseGlobalTurbo, 0, 1);
    config3dsReadWriteEnum(stream, writeMode, "UseGlobalVolume=%d\n", &settings3DS.UseGlobalVolume, 0, 1);
    config3dsReadWriteEnum(stream, writeMode, "UseGlobalEmuControlKeys=%d\n", &settings3DS.UseGlobalEmuControlKeys, 0, 1);

    config3dsReadWriteEnum(stream, writeMode, "ShowFPS=%d\n", &settings3DS.ShowFPS, 0, 1);
    config3dsReadWriteEnum(stream, writeMode, "Overclock=%d\n", &settings3DS.Overclock, 0, CPU_MODES - 1);
    config3dsReadWriteEnum(stream, writeMode, "RewindCountdown=%d\n", &settings3DS.RewindCountdown, 0, 3);
    config3dsReadWriteEnum(stream, writeMode, "RewindEnabled=%d\n", &settings3DS.RewindEnabled, 0, 1);
    config3dsReadWriteEnum(stream, writeMode, "RewindMaxWindow=%d\n", &settings3DS.RewindMaxWindow, 0, 2);
    config3dsReadWriteEnum(stream, writeMode, "RewindMaxWait=%d\n", &settings3DS.RewindMaxWait, 0, 4);

    return true;
}

//----------------------------------------------------------------------
// Stereoscopic 3D depths live in their own shareable files:
// sd:/3ds/snes9x_3ds/stereo3d/<rom>.3d (fallback: default.3d).
//----------------------------------------------------------------------
static const int stereoDepthDefault[5] = { 0, -2, -1, 0, 0 };
static const char *stereoDepthKeys[5] = { "BG1", "BG2", "BG3", "BG4", "OBJ" };

// Factory state: no profiles/binds, Default profile at its factory values.
// Keeps StereoWatchAddr - the WATCH byte is file metadata about the game,
// not a user setting, and it is painful to re-mine.
void settingsResetStereo3D()
{
    for (int i = 0; i < 5; i++) {
        settings3DS.StereoDepth[i] = stereoDepthDefault[i];
        settings3DS.StereoDepthP1[i] = stereoDepthDefault[i];
    }
    settings3DS.StereoDepthOBJHi[0] = stereoDepthDefault[4];
    settings3DS.StereoDepthOBJHi[1] = stereoDepthDefault[4];

    settings3DS.StereoFade = 0;
    settings3DS.StereoHaze = 0;
    settings3DS.StereoBlur = 0;
    settings3DS.StereoShadowRows = 0; settings3DS.StereoShadowX = 3; settings3DS.StereoShadowY = -1; settings3DS.StereoShadowColor = 0; settings3DS.StereoShadowAlpha = 3; settings3DS.StereoShadowFade = 0; settings3DS.StereoShadowSoft = 0; settings3DS.StereoShadowQuality = 1;
    settings3DS.StereoGlowRows = 0; settings3DS.StereoGlowThresh = 12; settings3DS.StereoGlowStrength = 2; settings3DS.StereoGlowSoft = 1; settings3DS.StereoGlowColor = 0; settings3DS.StereoGlowPal = 255; settings3DS.StereoGlowSpread = 1; settings3DS.StereoGlowSource = 1; settings3DS.StereoGlowPersist = 1; settings3DS.StereoGlowQuality = 1; settings3DS.StereoGlowRelative = 1;
    settings3DS.StereoFocusBack = -1;
    settings3DS.StereoFocusFront = 1;
    settings3DS.StereoEdgeMode = 1;   // Trim
    settings3DS.ColorSat = 1; settings3DS.ColorCon = 0; settings3DS.ColorBri = -1;   // Jorge's defaults (2026-10-16)
    settings3DS.ShadowsMode = 0; settings3DS.GlowMode = 0;
    settings3DS.StereoMode7Persp = 8;   // full perspective on Mode 7 planes
    settings3DS.StereoMode7Fx = 1;      // effects by distance on the plane
    settings3DS.StereoProfilesCount = 0;
    settings3DS.StereoBindsCount = 0;
    s_stereoEditIdx = -1;
}

void settingsLoadStereo3D()
{
    settingsResetStereo3D();
    settings3DS.StereoWatchAddr = -1;

    char path[PATH_MAX];
    stereo3dGamePath(path, sizeof(path), "stereo3d");
    stereo3dMigrateLegacy(path, "stereo3d");

    FILE *f = path[0] != '\0' ? fopen(path, "r") : NULL;
    bool fallback = false;
    if (!f) {
        snprintf(path, sizeof(path), "%s/stereo3d/default.3d", settings3DS.RootDir);
        f = fopen(path, "r");
        fallback = true;
    }
    if (!f) return;

    // keys route to the "current target": the flat default fields, or the
    // profile opened by the last PROFILE= line (issue #23)
    int *tDepth = settings3DS.StereoDepth;
    int *tDepthP1 = settings3DS.StereoDepthP1;
    int *tObjHi = settings3DS.StereoDepthOBJHi;
    int *tFade = &settings3DS.StereoFade;
    int *tHaze = &settings3DS.StereoHaze;
    int *tBlur = &settings3DS.StereoBlur;
    int *tShRows = &settings3DS.StereoShadowRows, *tShX = &settings3DS.StereoShadowX, *tShY = &settings3DS.StereoShadowY, *tShColor = &settings3DS.StereoShadowColor, *tShAlpha = &settings3DS.StereoShadowAlpha, *tShFade = &settings3DS.StereoShadowFade, *tShSoft = &settings3DS.StereoShadowSoft, *tShQual = &settings3DS.StereoShadowQuality;
    int *tGlRows = &settings3DS.StereoGlowRows, *tGlThresh = &settings3DS.StereoGlowThresh, *tGlStr = &settings3DS.StereoGlowStrength, *tGlSoft = &settings3DS.StereoGlowSoft, *tGlColor = &settings3DS.StereoGlowColor, *tGlPal = &settings3DS.StereoGlowPal, *tGlSpread = &settings3DS.StereoGlowSpread, *tGlSrc = &settings3DS.StereoGlowSource, *tGlPersist = &settings3DS.StereoGlowPersist, *tGlQual = &settings3DS.StereoGlowQuality, *tGlRel = &settings3DS.StereoGlowRelative;
    int *tFB = &settings3DS.StereoFocusBack;
    int *tFF = &settings3DS.StereoFocusFront;
    int *tEdge = &settings3DS.StereoEdgeMode;
    int *tM7 = &settings3DS.StereoMode7Persp;
    int *tM7Fx = &settings3DS.StereoMode7Fx;

    char line[96], name[16];
    int v;
    unsigned long long sv, mv;
    while (fgets(line, sizeof(line), f)) {
        // default.3d only carries the global look: profiles/binds/watch are
        // per-game fingerprints and must never leak across games
        if (fallback && (strncmp(line, "PROFILE=", 8) == 0 ||
                         strncmp(line, "WATCH=", 6) == 0 ||
                         strncmp(line, "BIND=", 5) == 0))
            continue;
        if (sscanf(line, "PROFILE=%15[^\r\n]", name) == 1) {
            if (settings3DS.StereoProfilesCount < STEREO_PROFILES_MAX) {
                S9xSettings3DS::SStereoProfile *p =
                    &settings3DS.StereoProfiles[settings3DS.StereoProfilesCount++];
                snprintf(p->Name, sizeof(p->Name), "%s", name);
                for (int i = 0; i < 5; i++) p->Depth[i] = stereoDepthDefault[i];
                for (int i = 0; i < 5; i++) p->DepthP1[i] = stereoDepthDefault[i];
                for (int i = 0; i < 2; i++) p->DepthOBJHi[i] = stereoDepthDefault[4];
                p->Fade = p->Haze = p->Blur = 0;
                p->FocusBack = -1; p->FocusFront = 1; p->EdgeMode = 1; p->Mode7Persp = 8; p->Mode7Fx = 1;
                p->ShadowRows = 0; p->ShadowX = 3; p->ShadowY = -1; p->ShadowColor = 0; p->ShadowAlpha = 3; p->ShadowFade = 0; p->ShadowSoft = 0; p->ShadowQuality = 1;
                p->GlowRows = 0; p->GlowThresh = 12; p->GlowStrength = 2; p->GlowSoft = 1; p->GlowColor = 0; p->GlowPal = 255; p->GlowSpread = 1; p->GlowSource = 1; p->GlowPersist = 1; p->GlowQuality = 1; p->GlowRelative = 1;
                tDepth = p->Depth; tDepthP1 = p->DepthP1; tObjHi = p->DepthOBJHi;
                tShRows = &p->ShadowRows; tShX = &p->ShadowX; tShY = &p->ShadowY; tShColor = &p->ShadowColor; tShAlpha = &p->ShadowAlpha; tShFade = &p->ShadowFade; tShSoft = &p->ShadowSoft; tShQual = &p->ShadowQuality;
                tGlRows = &p->GlowRows; tGlThresh = &p->GlowThresh; tGlStr = &p->GlowStrength; tGlSoft = &p->GlowSoft; tGlColor = &p->GlowColor; tGlPal = &p->GlowPal; tGlSpread = &p->GlowSpread; tGlSrc = &p->GlowSource; tGlPersist = &p->GlowPersist; tGlQual = &p->GlowQuality; tGlRel = &p->GlowRelative;
                tFade = &p->Fade; tHaze = &p->Haze;
                tBlur = &p->Blur; tFB = &p->FocusBack; tFF = &p->FocusFront;
                tEdge = &p->EdgeMode; tM7 = &p->Mode7Persp; tM7Fx = &p->Mode7Fx;
            }
            continue;
        }
        if (sscanf(line, "WATCH=%llx", &sv) == 1) {
            settings3DS.StereoWatchAddr = (int)(sv & 0x1FFFF);
            continue;
        }
        unsigned long long sv2 = 0, mv2 = 0;
        int wv = -1;
        int bn = sscanf(line, "BIND=%15[^:]:%llx:%llx:%llx:%llx:%x", name, &sv, &mv, &sv2, &mv2, &wv);
        if (bn >= 3) {
            if (settings3DS.StereoBindsCount < STEREO_BINDS_MAX) {
                for (int i = 0; i < settings3DS.StereoProfilesCount; i++) {
                    if (strcmp(settings3DS.StereoProfiles[i].Name, name) == 0) {
                        S9xSettings3DS::SStereoBind *b =
                            &settings3DS.StereoBinds[settings3DS.StereoBindsCount++];
                        b->Sig = sv; b->Mask = mv;
                        b->Sig2 = sv2; b->Mask2 = mv2;
                        b->WatchVal = (bn >= 6 && wv <= 0xFF) ? wv : -1;
                        b->ProfileIdx = i;
                        break;
                    }
                }
            }
            continue;
        }
        for (int i = 0; i < 5; i++) {
            char fmt[20];
            snprintf(fmt, sizeof(fmt), "%s=%%d", stereoDepthKeys[i]);
            if (sscanf(line, fmt, &v) == 1) {
                v = v < -8 ? -8 : (v > 8 ? 8 : v);
                tDepth[i] = v;
                tDepthP1[i] = v;    // mirrored until a P1 key overrides
                if (i == 4) {       // OBJ= seeds all four sprite priorities
                    tObjHi[0] = v;
                    tObjHi[1] = v;
                }
            }
            snprintf(fmt, sizeof(fmt), "%sP1=%%d", stereoDepthKeys[i]);
            if (sscanf(line, fmt, &v) == 1)
                tDepthP1[i] = v < -8 ? -8 : (v > 8 ? 8 : v);
        }
        if (sscanf(line, "OBJP2=%d", &v) == 1)
            tObjHi[0] = v < -8 ? -8 : (v > 8 ? 8 : v);
        if (sscanf(line, "OBJP3=%d", &v) == 1)
            tObjHi[1] = v < -8 ? -8 : (v > 8 ? 8 : v);
        if (sscanf(line, "FADE=%d", &v) == 1)
            *tFade = v < 0 ? 0 : (v > 8 ? 8 : v);
        if (sscanf(line, "HAZE=%d", &v) == 1)
            *tHaze = v < 0 ? 0 : (v > 8 ? 8 : v);
        if (sscanf(line, "BLUR=%d", &v) == 1)
            *tBlur = v < 0 ? 0 : (v > 8 ? 8 : v);
        if (sscanf(line, "FOCUSBACK=%d", &v) == 1)
            *tFB = v < -8 ? -8 : (v > 0 ? 0 : v);
        if (sscanf(line, "FOCUSFRONT=%d", &v) == 1)
            *tFF = v < 0 ? 0 : (v > 8 ? 8 : v);
        if (sscanf(line, "EFFECTS=%d", &v) == 1) { settings3DS.ShadowsMode = v != 0; settings3DS.GlowMode = v < 0 ? 0 : (v > 2 ? 2 : v); }   // nightly 075b025's single switch
        if (sscanf(line, "SHADOWS=%d", &v) == 1) settings3DS.ShadowsMode = v != 0;
        if (sscanf(line, "GLOWMODE=%d", &v) == 1) settings3DS.GlowMode = v < 0 ? 0 : (v > 2 ? 2 : v);
        if (sscanf(line, "COLORSAT=%d", &v) == 1) settings3DS.ColorSat = screen_grade_clamp(v);
        if (sscanf(line, "COLORCON=%d", &v) == 1) settings3DS.ColorCon = screen_grade_clamp(v);
        if (sscanf(line, "COLORBRI=%d", &v) == 1) settings3DS.ColorBri = screen_grade_clamp(v);
        if (sscanf(line, "EDGEMODE=%d", &v) == 1)
            *tEdge = v < 0 ? 0 : (v > 2 ? 2 : v);
        if (sscanf(line, "M7PERSP=%d", &v) == 1)
            *tM7 = v < 0 ? 0 : (v > 8 ? 8 : v);
        // M7MODE=0 ("Layer", 2026-09-12 nightlies) was the flat plane, i.e.
        // Perspective 0: migrate; other keys of that experiment (GSPR,
        // GLIFT, GROUNDX) are unknown lines and simply ignored
        if (sscanf(line, "M7MODE=%d", &v) == 1 && v == 0)
            *tM7 = 0;
        if (sscanf(line, "M7FX=%d", &v) == 1)
            *tM7Fx = v ? 1 : 0;
        // drop shadows (issue #77): rows mask + offset
        if (sscanf(line, "SHADOW=%d", &v) == 1)
            *tShRows = v & 0xFFF;
        if (sscanf(line, "SHADOWX=%d", &v) == 1)
            *tShX = stereo_shadow_clamp_offset(v);
        if (sscanf(line, "SHADOWY=%d", &v) == 1)
            *tShY = stereo_shadow_clamp_offset(v);
        if (sscanf(line, "SHADOWCOLOR=%d", &v) == 1)
            *tShColor = v < 0 ? 0 : (v >= STEREO_SHADOW_COLORS ? 0 : v);
        if (sscanf(line, "SHADOWALPHA=%d", &v) == 1)
            *tShAlpha = stereo_shadow_clamp_alpha(v);
        if (sscanf(line, "SHADOWFADE=%d", &v) == 1)
            *tShFade = v ? 1 : 0;
        if (sscanf(line, "SHADOWSOFT=%d", &v) == 1)
            *tShSoft = stereo_shadow_clamp_soft(v);
        if (sscanf(line, "SHADOWQUALITY=%d", &v) == 1)
            *tShQual = v < 0 ? 0 : (v > 2 ? 2 : v);
        // glow (issue #77): rows mask + threshold / strength / halo / tint
        if (sscanf(line, "GLOW=%d", &v) == 1)
            *tGlRows = v & 0xFFF;
        if (sscanf(line, "GLOWTHRESH=%d", &v) == 1)
            *tGlThresh = stereo_glow_clamp_thresh(v);
        if (sscanf(line, "GLOWSTRENGTH=%d", &v) == 1)
            *tGlStr = stereo_glow_clamp_strength(v);
        if (sscanf(line, "GLOWSOFT=%d", &v) == 1)
            *tGlSoft = stereo_glow_clamp_soft(v);
        if (sscanf(line, "GLOWCOLOR=%d", &v) == 1)
            *tGlColor = v < 0 || v >= STEREO_GLOW_COLORS ? 0 : v;
        if (sscanf(line, "GLOWPAL=%d", &v) == 1)
            *tGlPal = v & 0xFF;
        if (sscanf(line, "GLOWSPREAD=%d", &v) == 1)
            *tGlSpread = stereo_glow_clamp_spread(v);
        if (sscanf(line, "GLOWSRC=%d", &v) == 1)
            *tGlSrc = v ? 1 : 0;
        if (sscanf(line, "GLOWPERSIST=%d", &v) == 1)
            *tGlPersist = v < 0 ? 0 : (v > STEREO_GLOW_PERSIST_MAX ? STEREO_GLOW_PERSIST_MAX : v);
        if (sscanf(line, "GLOWQUALITY=%d", &v) == 1)
            *tGlQual = v != 0;
        if (sscanf(line, "GLOWREL=%d", &v) == 1)
            *tGlRel = v != 0;
    }
    fclose(f);
}

static void settingsWriteStereo3DGlobals(FILE *f)
{
    fprintf(f, "# snes9x_3ds stereoscopic 3D depths (-8..8): + pops out, - sinks in\n");
    for (int i = 0; i < 5; i++)
        fprintf(f, "%s=%d\n", stereoDepthKeys[i], settings3DS.StereoDepth[i]);
    for (int i = 0; i < 5; i++)
        fprintf(f, "%sP1=%d\n", stereoDepthKeys[i], settings3DS.StereoDepthP1[i]);
    fprintf(f, "OBJP2=%d\nOBJP3=%d\n",
        settings3DS.StereoDepthOBJHi[0], settings3DS.StereoDepthOBJHi[1]);
    fprintf(f, "# effects apply only outside the focus zone [FOCUSBACK..FOCUSFRONT],\n");
    fprintf(f, "# growing linearly with the distance to the zone edge (0..8 each):\n");
    fprintf(f, "# fade darkens / haze fogs behind it, blur smudges in both directions\n");
    fprintf(f, "FADE=%d\n", settings3DS.StereoFade);
    fprintf(f, "HAZE=%d\n", settings3DS.StereoHaze);
    fprintf(f, "BLUR=%d\n", settings3DS.StereoBlur);
    fprintf(f, "FOCUSBACK=%d\n", settings3DS.StereoFocusBack);
    fprintf(f, "FOCUSFRONT=%d\n", settings3DS.StereoFocusFront);
    fprintf(f, "# edge cleanup for parallax side columns: 0 off, 1 trim, 2 zoom\n");
    fprintf(f, "EDGEMODE=%d\n", settings3DS.StereoEdgeMode);
    fprintf(f, "# shadows: 0 off, 1 on; glow: 0 off, 1 only with the 3D slider up, 2 always\n");
    fprintf(f, "SHADOWS=%d\nGLOWMODE=%d\n", settings3DS.ShadowsMode, settings3DS.GlowMode);
    fprintf(f, "# output colour: saturation / contrast / brightness, -4..4 (0 = untouched), applied in the screen blit\n");
    fprintf(f, "COLORSAT=%d\nCOLORCON=%d\nCOLORBRI=%d\n", settings3DS.ColorSat, settings3DS.ColorCon, settings3DS.ColorBri);
    fprintf(f, "# Mode 7 perspective: each scanline shifts by its own distance (0 flat .. 8 full)\n");
    fprintf(f, "M7PERSP=%d\n", settings3DS.StereoMode7Persp);
    fprintf(f, "# Mode 7 effects by distance: fade/haze/blur grow towards the horizon (0/1)\n");
    fprintf(f, "M7FX=%d\n", settings3DS.StereoMode7Fx);
    fprintf(f, "# drop shadows: 12-bit mask of Depth rows that cast one (BG1P0=1 BG1P1=2 ... OBJP3=2048), offset in px\n");
    fprintf(f, "SHADOW=%d\nSHADOWX=%d\nSHADOWY=%d\nSHADOWCOLOR=%d\nSHADOWALPHA=%d\nSHADOWFADE=%d\nSHADOWSOFT=%d\nSHADOWQUALITY=%d\n", settings3DS.StereoShadowRows, settings3DS.StereoShadowX, settings3DS.StereoShadowY, settings3DS.StereoShadowColor, settings3DS.StereoShadowAlpha, settings3DS.StereoShadowFade, settings3DS.StereoShadowSoft, settings3DS.StereoShadowQuality);
    fprintf(f, "# glow: 12-bit mask of Depth rows whose bright texels glow, threshold 0-15, strength quarters, halo 0-2, tint\n");
    fprintf(f, "GLOW=%d\nGLOWTHRESH=%d\nGLOWSTRENGTH=%d\nGLOWSOFT=%d\nGLOWCOLOR=%d\nGLOWPAL=%d\nGLOWSPREAD=%d\nGLOWSRC=%d\nGLOWPERSIST=%d\nGLOWQUALITY=%d\nGLOWREL=%d\n", settings3DS.StereoGlowRows, settings3DS.StereoGlowThresh, settings3DS.StereoGlowStrength, settings3DS.StereoGlowSoft, settings3DS.StereoGlowColor, settings3DS.StereoGlowPal, settings3DS.StereoGlowSpread, settings3DS.StereoGlowSource, settings3DS.StereoGlowPersist, settings3DS.StereoGlowQuality, settings3DS.StereoGlowRelative);
}

// Writes the current game's LOOK (depths/focus/effects/edge) as the global
// default for games without their own .3d. Profiles/binds stay per-game.
void settingsSaveStereo3DDefault()
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/stereo3d/default.3d", settings3DS.RootDir);

    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# global default look - applied to games without their own .3d\n");
    settingsWriteStereo3DGlobals(f);
    fclose(f);
}

void settingsSaveStereo3D()
{
    char path[PATH_MAX];
    stereo3dGamePath(path, sizeof(path), "stereo3d");
    if (path[0] == '\0') return;

    FILE *f = fopen(path, "w");
    if (!f) return;

    settingsWriteStereo3DGlobals(f);

    // per-scene profiles + PPU-signature binds (issue #23). BIND bytes:
    // b0=2105 b1=TM b2=TS b3=2130 b4=2131 b5=2106 b6=420C; mask byte 00
    // ignores that register.
    for (int pi = 0; pi < settings3DS.StereoProfilesCount; pi++) {
        const S9xSettings3DS::SStereoProfile *p = &settings3DS.StereoProfiles[pi];
        fprintf(f, "PROFILE=%s\n", p->Name);
        for (int i = 0; i < 5; i++)
            fprintf(f, "%s=%d\n", stereoDepthKeys[i], p->Depth[i]);
        for (int i = 0; i < 5; i++)
            fprintf(f, "%sP1=%d\n", stereoDepthKeys[i], p->DepthP1[i]);
        fprintf(f, "OBJP2=%d\nOBJP3=%d\n", p->DepthOBJHi[0], p->DepthOBJHi[1]);
        fprintf(f, "FADE=%d\nHAZE=%d\nBLUR=%d\n", p->Fade, p->Haze, p->Blur);
        fprintf(f, "FOCUSBACK=%d\nFOCUSFRONT=%d\nEDGEMODE=%d\nM7PERSP=%d\nM7FX=%d\n",
            p->FocusBack, p->FocusFront, p->EdgeMode, p->Mode7Persp, p->Mode7Fx);
        fprintf(f, "SHADOW=%d\nSHADOWX=%d\nSHADOWY=%d\nSHADOWCOLOR=%d\nSHADOWALPHA=%d\nSHADOWFADE=%d\nSHADOWSOFT=%d\nSHADOWQUALITY=%d\n", p->ShadowRows, p->ShadowX, p->ShadowY, p->ShadowColor, p->ShadowAlpha, p->ShadowFade, p->ShadowSoft, p->ShadowQuality);
        fprintf(f, "GLOW=%d\nGLOWTHRESH=%d\nGLOWSTRENGTH=%d\nGLOWSOFT=%d\nGLOWCOLOR=%d\nGLOWPAL=%d\nGLOWSPREAD=%d\nGLOWSRC=%d\nGLOWPERSIST=%d\nGLOWQUALITY=%d\nGLOWREL=%d\n", p->GlowRows, p->GlowThresh, p->GlowStrength, p->GlowSoft, p->GlowColor, p->GlowPal, p->GlowSpread, p->GlowSource, p->GlowPersist, p->GlowQuality, p->GlowRelative);
    }
    if (settings3DS.StereoWatchAddr >= 0)
        fprintf(f, "WATCH=%X\n", settings3DS.StereoWatchAddr);
    for (int bi = 0; bi < settings3DS.StereoBindsCount; bi++) {
        const S9xSettings3DS::SStereoBind *b = &settings3DS.StereoBinds[bi];
        fprintf(f, "BIND=%s:%016llX:%016llX:%016llX:%016llX:%02X\n",
            settings3DS.StereoProfiles[b->ProfileIdx].Name,
            (unsigned long long)b->Sig, (unsigned long long)b->Mask,
            (unsigned long long)b->Sig2, (unsigned long long)b->Mask2,
            b->WatchVal < 0 ? 0xFFFF : b->WatchVal);
    }
    fclose(f);
}

//----------------------------------------------------------------------
// Save settings by game.
//----------------------------------------------------------------------
bool settingsSave(bool includeGameSettings)
{
    if (!settings3DS.isDirty) return true;

    TickCounter timer;

    osTickCounterStart(&timer);

    cfgFileAvailable[0] = settingsReadWriteFullListGlobal(true);
    if (cfgFileAvailable[0]) {
        osTickCounterUpdate(&timer);
        log3dsWrite("Global settings saved in %.3fms", osTickCounterRead(&timer));
    }

    if (includeGameSettings) {
        osTickCounterStart(&timer);

        cfgFileAvailable[1] = settingsReadWriteFullListByGame(true);
        if (cfgFileAvailable[1]) {
            osTickCounterUpdate(&timer);
            log3dsWrite("Game settings saved in %.3fms", osTickCounterRead(&timer));
        }

        settingsSaveStereo3D();
    }
    
    settings3DS.isDirty = false;

    return true;
}

//-------------------------------------------------------
// Load the ROM and reset the CPU.
//-------------------------------------------------------
bool emulatorLoadRom()
{
    if (settings3DS.isRomLoaded) {
        // save previous game state
        impl3dsSaveStateAuto();
        impl3dsSaveCheats();
    }
    
    // save global + previous game config
    settingsSave(settings3DS.isRomLoaded);

    char romFileNameFullPath[PATH_MAX];
    snprintf(romFileNameFullPath, sizeof(romFileNameFullPath), "%s%s", file3dsGetCurrentDir(), romFileName);

    // Block the audio mixing thread from touching APU/memory state while
    // Memory.LoadROM tears down and rebuilds SNES9x globals AND while
    // dependent state is rebuilt (settings, slot state, savestate auto-load).
    // Without this the mixing thread faults reading half-initialised state.
    snd3dsDrainMixing();

    // when impl3dsLoadROM fails, our previous game (if any) is also unusable
    // therefore we always set ROMCRC32 to 0
    Memory.ROMCRC32 = 0;
    msu3dsOnEvent(Msu1Event::RomUnload);
    rewind3dsReset();
    settings3DS.isRomLoaded = impl3dsLoadROM(romFileNameFullPath) && Memory.ROMCRC32;

    if (!settings3DS.isRomLoaded) {
        snd3dsResumeMixing();
        return false;
    }

    log3dsWrite("ROM loaded: %s [%s] CRC=%08X %s %s %s %s %s",
                Memory.ROMName, Memory.ROMId, Memory.ROMCRC32,
                Memory.MapType(), Memory.Size(),
                (Memory.ROMSpeed & 0x10) ? "FastROM" : "SlowROM",
                (Memory.ROMRegion > 12 || Memory.ROMRegion < 2) ? "NTSC" : "PAL",
                Memory.KartContents());

    // clear stale data
    gpu3dsClearTexture(&GPU3DS.textures[SNES_MAIN], 0);
    gpu3dsClearTexture(&GPU3DS.textures[SNES_SUB], 0);
    gpu3dsClearTexture(&GPU3DS.textures[SNES_DEPTH], 0);

    // update global config
    snprintf(settings3DS.lastSelectedDir, sizeof(settings3DS.lastSelectedDir), "%s", file3dsGetCurrentDir());
    snprintf(settings3DS.lastSelectedFilename, sizeof(settings3DS.lastSelectedFilename), "%s", romFileName);

    settings3DS.isDirty = true;
    settings3dsResetGameDefaults();

    // if file exists, overwrite the defaults
    // if not, stay on defaults
    cfgFileAvailable[1] = settingsReadWriteFullListByGame(false);

    settingsLoadStereo3D();

    settings3dsUpdate(true);

    // MSU-1 games raise the mixer's syscore budget (FLAC decode); everyone
    // else keeps the small share - see SND3DS_O3DS_CPU_LIMIT (issue #54).
    snd3dsApplyCpuLimit();

    // reset hotkeys that conflict with the active circle pad binding
    bool cpadBound = settings3DS.UseGlobalButtonMappings ? settings3DS.GlobalBindCirclePad : settings3DS.BindCirclePad;
    for (int i = 0; i < HOTKEYS_COUNT; ++i)
        ResetHotkeyIfNecessary(i, cpadBound);

    // cache which save slots already have a savestate for the loaded game
    for (int slot = 1; slot <= SAVESLOTS_MAX; ++slot)
        impl3dsUpdateSlotState(slot);

    if (settings3DS.SaveStateScreenshots) {
        impl3dsEnsureStateScreenshotDir();
    } else {
        impl3dsDeleteStateScreenshots();
    }

    if (impl3dsAutoSaveActive())
        impl3dsLoadStateAuto();   // issue #72: the game starts where it was left

    float targetFps = (float)TICKS_PER_SEC / settings3DS.TicksPerFrame;
        notif3dsFpsUpdate(targetFps, settings3DS.GameScreen);

    snd3dsResumeMixing();
    return true;
}

// Tear the loaded game down mid-session (the self-updater parks it and
// resumes it afterwards, issue #73): the teardown emulatorLoadRom does
// before the next ROM, without the load. Per-game settings and cheats
// are saved first; the mixer stays drained until a ROM comes back.
static void emulatorUnloadRom()
{
    if (!settings3DS.isRomLoaded)
        return;
    log3dsFlush();
    sram3dsDrain();
    impl3dsSaveCheats();
    settingsSave(true);
    snd3dsDrainMixing();
    Memory.ROMCRC32 = 0;
    msu3dsOnEvent(Msu1Event::RomUnload);
    rewind3dsReset();
    rewind3dsFinalize();
    settings3DS.isRomLoaded = false;
    menu3dsMarkTabDirty(TAB_EMULATOR);
    log3dsWrite("[upd] game unloaded for the update");
}

// Point the browser at a full ROM path the way a browser pick would:
// current dir = the ROM's folder and romFileName = the file - unless that
// folder is an MSU-1 pack, which the browser shows as ONE virtual entry
// ("Pack/rom.sfc") from its parent and never enters. Without this the
// resume after an update left the browser inside the pack (Jorge's
// report). Returns false when the path has no directory part.
static bool emulatorPointBrowserAt(const char* romPath)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s", romPath);
    char* slash = strrchr(path, '/');
    if (slash == NULL || slash[1] == '\0') { return false; }
    *slash = '\0';
    const char* file = slash + 1;

    char* parentSlash = strrchr(path, '/');
    if (parentSlash != NULL && parentSlash[1] != '\0') {
        char parent[PATH_MAX];
        size_t n = (size_t)(parentSlash - path) + 1;      // keep the trailing '/'
        if (n < sizeof(parent)) {
            memcpy(parent, path, n); parent[n] = '\0';
            if (file3dsIsMsuPackDir(parent, parentSlash + 1)) {
                parent[n - 1] = '\0';                   // SetCurrentDir adds it back
                file3dsSetCurrentDir(parent);
                snprintf(romFileName, sizeof(romFileName), "%s/%s", parentSlash + 1, file);
                return true;
            }
        }
    }
    file3dsSetCurrentDir(path);
    snprintf(romFileName, sizeof(romFileName), "%s", file);
    return true;
}

// Bring a parked game back: load the ROM at romPath, then its
// <rom>.update.frz (consumed on success). Shared by the in-session
// resume after an update and by the next-launch resume (update-resume.txt).
static bool emulatorResumeParked(const char* romPath)
{
    if (!emulatorPointBrowserAt(romPath)) { return false; }
    if (!emulatorLoadRom()) {
        log3dsWrite("[upd] resume: could not reload %s", romPath);
        return false;
    }
    char statePath[PATH_MAX];
    file3dsGetRelatedPath(Memory.ROMFilename, statePath, sizeof(statePath),
                          ".update.frz", "savestates");
    if (statePath[0] != 0) {
        // inside a mixer drain window, like the per-game auto load in
        // emulatorLoadRom: the MSU-1 SavestateLoaded event clears the
        // audio queue and must never race the mixer's fill (Jorge's
        // report: MSU-1 silent after the post-update resume)
        snd3dsDrainMixing();
        bool loaded = impl3dsLoadState(statePath);
        snd3dsResumeMixing();
        if (loaded)
            remove(statePath);
    }
    menu3dsMarkTabDirty(TAB_EMULATOR);
    stereo3dMarkTabsDirty();
    return true;
}

//----------------------------------------------------------------------
// Find the ID of the last selected item in the file list.
//----------------------------------------------------------------------
int findLastSelected(std::vector<DirectoryEntry>& entries, const char* name)
{
    if (name == NULL || name[0] == '\0') {
		return -1;
	}

    for (size_t i = 0; i < entries.size(); i++)
    {
       if (strncmp(entries[i].Filename, name, sizeof(entries[i].Filename) - 1) == 0)
            return static_cast<int>(i);
    }

    return -1;
}

//----------------------------------------------------------------------
// Handle menu cheats.
//----------------------------------------------------------------------

bool syncCheatsFromMenu(std::vector<SMenuItem>& cheatMenu, bool applyCheats)
{
    if (cheatMenu.empty() || Cheat.num_cheats == 0) return false;

    bool cheatsUpdated = false;
    int cheatIndex = 0;

    for (const auto& item : cheatMenu) {
        if (cheatIndex >= MAX_CHEATS || static_cast<uint32>(cheatIndex) >= Cheat.num_cheats) {
            break;
        }

        if (item.Type != MenuItemType::Checkbox) {
            continue;
        }
        
        bool enabledInMenu = (item.Value == 1);
                
        if (Cheat.c[cheatIndex].enabled != enabledInMenu) {
            Cheat.c[cheatIndex].enabled = enabledInMenu;
            
            if (applyCheats) {
                if (enabledInMenu) 
                    S9xEnableCheat(cheatIndex);
                else 
                    S9xDisableCheat(cheatIndex);
            }

            cheatsUpdated = true;
        }
        
        cheatIndex++;
    }

    return cheatsUpdated;
}

// returns the index of the item matching 'selectedItemName', or 0 if not found/empty
int fillFileMenuEntries(std::vector<SMenuItem>& fileMenu, const char *selectedItemName) {
    fileMenu.clear();
    fileMenu.reserve(entries.size());

    int selectedItemIndex = 0;

    for (size_t i = 0; i < entries.size(); ++i) {
        // get the permanent address of the item in the global vector
        const DirectoryEntry* entry = &entries[i];

        const char* prefix = MENU_PREFIX_FILE; 

        if (entry->Type == FileEntryType::ChildDirectory)
            prefix = MENU_PREFIX_CHILD_DIRECTORY;
        else if (entry->Type == FileEntryType::ParentDirectory)
            prefix = MENU_PREFIX_PARENT_DIRECTORY;

        // MSU pack folders are shown by their folder name, booting the ROM inside
        char displayName[NAME_MAX + 1];
        if (entry->Type == FileEntryType::VirtualFile) {
            file3dsGetVirtualDisplayName(*entry, displayName, sizeof(displayName));
        } else {
            snprintf(displayName, sizeof(displayName), "%s", entry->Filename);
        }

        char label[NAME_MAX + 1];
        const size_t prefixLen = strlen(prefix);
        const size_t maxFilenameLen = (prefixLen < sizeof(label) - 1) ? (sizeof(label) - 1 - prefixLen) : 0;
        snprintf(label, sizeof(label), "%s%.*s", prefix, (int)maxFilenameLen, displayName);

        if (selectedItemName && selectedItemName[0] != '\0') {
            if (strncmp(entry->Filename, selectedItemName, NAME_MAX) == 0) {
                selectedItemIndex = i;
            }
        }

        fileMenu.emplace_back(
            // Do NOT use [&entry] here (previous implementation, dangling reference)
            // capture the pointer by value [entry]
            [entry](int val) { 
                selectedEntry = entry; 
            }, 
            MenuItemType::Action, 
            label, 
            "", 
            99999
        );

        // MSU pack entries stand out in blue (issue #29);
        // under the cursor they go light blue instead of the theme color
        if (entry->Type == FileEntryType::VirtualFile) {
            fileMenu.back().TextColor = 0x529eeb;
            fileMenu.back().SelectedTextColor = 0x9ccdff;
        }
    }

    return selectedItemIndex;
}


// firstItemIndex < 0 keeps the current scroll offset (rescan/delete/initial build);
// >= 0 forces it (0 = top when entering a child, or a restored offset going back up).
void updateFileMenuTab(const char *selectedItemName, bool showCachingIndicator, int firstItemIndex = -1) {
    SMenuTab& fileMenuTab = menuTabs.back();

    fileMenuTab.SubTitle.assign(file3dsGetCurrentDir());

    file3dsGetFiles(entries, menuTabs, showCachingIndicator);
    fileMenuTab.SelectedItemIndex = fillFileMenuEntries(fileMenuTab.MenuItems, selectedItemName);
    if (firstItemIndex >= 0) {
        fileMenuTab.FirstItemIndex = firstItemIndex;
    }
    fileMenuTab.MakeSureSelectionIsOnScreen(MENU_HEIGHT, 2);
}

// Applies a background directory-cache refresh (issue #6) on the UI thread:
// swaps in the fresh list and rebuilds the file tab, keeping the selection.
static void fileMenuIdleTick() {
    if (menuTabs.empty()) return;

    SMenuTab& fileMenuTab = menuTabs.back();

    char selectedName[NAME_MAX + 1] = "";
    int selected = fileMenuTab.SelectedItemIndex;
    if (selected >= 0 && selected < static_cast<int>(entries.size())) {
        snprintf(selectedName, sizeof(selectedName), "%s", entries[selected].Filename);
    }

    if (!file3dsBgRefreshTake(entries)) return;

    fileMenuTab.SelectedItemIndex = fillFileMenuEntries(fileMenuTab.MenuItems, selectedName);
    fileMenuTab.MakeSureSelectionIsOnScreen(MENU_HEIGHT, 2);
    menu3dsSetScreenDirty(true, true);
}

static void menuIdleRouter() {
    fileMenuIdleTick();
    stereo3dIdleTick();
}

void setupMenu(int& currentMenuTab) {
    menu3dsSetIdleCallback(menuIdleRouter);
    // the 3D tab only exists with a game loaded on 3D-capable hardware;
    // it sits between Cheats and Load Game so every existing positional
    // TAB_* comparison stays valid (TAB_3D == position 4)
    bool tab3d = settings3DS.isRomLoaded && gpu3dsIs3DAvailable();
    int requiredTabs = settings3DS.isRomLoaded ? (tab3d ? 7 : 6) : 2;   // + Effects (issue #77)
    int fileMenuTabIndex = requiredTabs - 1;
    bool isFirstRun = menuTabs.empty();
    bool requiredTabsChanged = menuTabs.size() != static_cast<size_t>(requiredTabs);
    bool romChanged = !isFirstRun && Memory.ROMCRC32 != lastLoadedRomCRC;
    bool preserveSelection = !requiredTabsChanged && !romChanged;

    // only reallocate if the size grows, otherwise reuse the buffer
    if (requiredTabsChanged) {
        menuTabs.resize(requiredTabs);
    }

    // tabs are identified by TAB_* ids, not positions - 3D Stereo sits
    // beside Settings and shifts Controls/Cheats without breaking anything
    const char* tabsStart[]  = { "Emulator", "Games" };
    const int   idsStart[]   = { TAB_EMULATOR, -1 };
    const char* tabsGame[]   = { "Emulator", "Settings", "Effects", "Controls", "Cheats", "Games" };
    const int   idsGame[]    = { TAB_EMULATOR, TAB_SETTINGS, TAB_EFFECTS, TAB_CONTROLS, TAB_CHEATS, -1 };
    const char* tabsGame3d[] = { "Emulator", "Settings", "3D Stereo", "Effects", "Controls", "Cheats", "Games" };
    const int   idsGame3d[]  = { TAB_EMULATOR, TAB_SETTINGS, TAB_3D, TAB_EFFECTS, TAB_CONTROLS, TAB_CHEATS, -1 };
    const char** tabs = settings3DS.isRomLoaded ? (tab3d ? tabsGame3d : tabsGame)
                                                : tabsStart;
    const int*   ids  = settings3DS.isRomLoaded ? (tab3d ? idsGame3d : idsGame)
                                                : idsStart;

    for (int i = 0; i < requiredTabs; i++) {
        menuTabs[i].TabId = ids[i];
        if (i != fileMenuTabIndex) {
            // skip clean tabs (dirty flags are id-indexed)
            if (!(requiredTabsChanged || romChanged) && !settings3DS.menuTabDirty[ids[i]])
                continue;

            menuTabs[i].SetTitle(tabs[i]);
            menuTabs[i].SubTitle.clear();

            // remember the row under the cursor by identity: rows above it
            // can appear or vanish on a rebuild (Hide Unused Layers), so
            // the index alone would land on a neighbour (Jorge's report)
            // ...and by ordinal among rows with the same text: the row names
            // repeat in the Depth, Shadows and Glow blocks, and the first
            // match sent a Glow row's cursor back to Shadows (Jorge). A
            // trailing " (...)" is ignored: the palette rows carry a live count.
            std::string prevText;
            MenuItemType prevType = MenuItemType::Disabled;
            int prevOrdinal = 0;
            auto itemKey = [](const std::string &t) { size_t p = t.find(" ("); return p == std::string::npos ? t : t.substr(0, p); };
            {
                int ps = menuTabs[i].SelectedItemIndex;
                if (preserveSelection && ps >= 0 && ps < static_cast<int>(menuTabs[i].MenuItems.size())) {
                    prevText = itemKey(menuTabs[i].MenuItems[ps].Text);
                    prevType = menuTabs[i].MenuItems[ps].Type;
                    for (int k = 0; k < ps; k++)
                        if (menuTabs[i].MenuItems[k].Type == prevType && itemKey(menuTabs[i].MenuItems[k].Text) == prevText) prevOrdinal++;
                }
            }

            switch (ids[i]) {
                case TAB_EMULATOR:
                    makeEmulatorMenu(menuTabs[i].MenuItems, menuTabs, currentMenuTab);
                    break;
                case TAB_SETTINGS:
                    makeOptionMenu(menuTabs[i].MenuItems, menuTabs, currentMenuTab);
                    break;
                case TAB_CONTROLS:
                    makeControlsMenu(menuTabs[i].MenuItems, menuTabs, currentMenuTab);
                    break;
                case TAB_CHEATS:
                    makeCheatMenu(menuTabs[i].MenuItems);
                    break;
                case TAB_3D:
                    makeStereo3dMenu(menuTabs[i].MenuItems, menuTabs, currentMenuTab);
                    break;
                case TAB_EFFECTS:
                    makeEffectsMenu(menuTabs[i].MenuItems, menuTabs, currentMenuTab);
                    break;
            }

            if (!prevText.empty()) {
                int seen = 0, lastMatch = -1;
                for (size_t j = 0; j < menuTabs[i].MenuItems.size(); j++) {
                    if (menuTabs[i].MenuItems[j].Type == prevType && itemKey(menuTabs[i].MenuItems[j].Text) == prevText) {
                        lastMatch = (int)j;
                        if (seen++ < prevOrdinal) continue;   // an earlier twin: keep looking for ours
                        menuTabs[i].SelectedItemIndex = (int)j;
                        int first = menuTabs[i].FirstItemIndex;
                        if ((int)j < first || (int)j >= first + MENU_HEIGHT - 1) {
                            first = (int)j - MENU_HEIGHT / 2;
                            menuTabs[i].FirstItemIndex = first < 0 ? 0 : first;
                        }
                        lastMatch = -1;
                        break;
                    }
                }
                if (lastMatch >= 0) menuTabs[i].SelectedItemIndex = lastMatch;   // our twin is gone: the nearest one
            }

            int selected = menuTabs[i].SelectedItemIndex;
            bool validSelection = preserveSelection
                && selected >= 0 && selected < static_cast<int>(menuTabs[i].MenuItems.size())
                && menuTabs[i].MenuItems[selected].IsHighlightable();

            if (!validSelection) {
                for (size_t j = 0; j < menuTabs[i].MenuItems.size(); j++) {
                    if (menuTabs[i].MenuItems[j].IsHighlightable()) {
                        menuTabs[i].SelectedItemIndex = static_cast<int>(j);
                        break;
                    }
                }
            }

            menuTabs[i].MakeSureSelectionIsOnScreen(MENU_HEIGHT, 2);
        } else {
            // file tab is expensive and content is layout-/navigation-driven, not ROM-driven
            if (!requiredTabsChanged)
                continue;

            menuTabs[i].SetTitle(tabs[i]);
            menuTabs[i].SubTitle.clear();
            updateFileMenuTab(settings3DS.lastSelectedFilename, !isFirstRun);
        }
    }

    for (int i = 0; i < TAB_DIRTY_COUNT; i++)
        settings3DS.menuTabDirty[i] = false;
}

FileMenuOption showFileMenuOptions(SMenuTab& dialogTab, bool& isDialog, int& currentMenuTab) {
    int selectedItemIndex = menuTabs[currentMenuTab].SelectedItemIndex;
    DirectoryEntry *entry = &entries[selectedItemIndex];

    char selectedFileName[NAME_MAX + 1];
    
    if (entry->Type == FileEntryType::File) {
        snprintf(selectedFileName, sizeof(selectedFileName), "%s", entry->Filename);
    } else {
        selectedFileName[0] = '\0';
    }

    std::vector<FileMenuOption> options;
    std::vector<SMenuItem> menuItems = makeOptionsForFileMenu(options, selectedFileName);
    
    int optionIndex = menu3dsShowDialog(
        dialogTab, isDialog, currentMenuTab, menuTabs, 
        "File Menu Options", 
        "On startup, the default directory is shown.\nIf unset, it resumes from the last played game's location. If ROMs changed, refresh the ROM list.", 
        Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, 
        menuItems
    );

    if (optionIndex < 0 || optionIndex >= static_cast<int>(options.size())) {
        if (isDialog) {
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        }
        return FileMenuOption::None;
    }

    FileMenuOption option = options[optionIndex];

    switch (option) {
        case FileMenuOption::SetDefaultDir:
            file3dsSetDefaultDir(false);
            break;

        case FileMenuOption::ResetDefaultDir:
            file3dsSetDefaultDir(true);
            break;

        case FileMenuOption::RandomGame:
        {
            // implies directories first, then ROMs
            int minIndex = entries.size() - file3dsGetCurrentDirRomCount();
            int maxIndex = entries.size() - 1;

            // we could exclude lastSelectedFilename here, but let's keep it simple for now
            menu3dsSelectRandomGameIndex(menuTabs[currentMenuTab], minIndex, maxIndex, -1);

            break;
        }
            
        case FileMenuOption::RescanDir:
        {
            dialogTab.Title = "Rescanning directory...";
            dialogTab.DialogText = "";
            menu3dsDrawEverything(dialogTab, isDialog, currentMenuTab, menuTabs);
            menu3dsSwapBuffersAndWaitForVBlank();

            file3dsDeleteCurrentDirCache();
            updateFileMenuTab(NULL, false);

            char cachePath[PATH_MAX];
            char message[PATH_MAX + 50];
            file3dsGetCurrentDirCacheName(cachePath, sizeof(cachePath));
            snprintf(message, sizeof(message), "Directory cache created (%s).", cachePath);
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Success", message, Themes[static_cast<int>(settings3DS.Theme)].dialogColorSuccess, makeOptionsForOk(), -1, false);
            
            break;
        }

        case FileMenuOption::DeleteGame:
        {
            char message[NAME_MAX + 64];
            snprintf(message, sizeof(message), "Do you really want to remove \"%s\" from your SD card?", selectedFileName);
            bool confirmed = confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Delete Game", message, false, false);

            if (confirmed) {
                // if current selected game is also last selected game, reset lastSelectedFilename
                if (strcmp(selectedFileName, settings3DS.lastSelectedFilename) == 0) {
                    settings3DS.lastSelectedFilename[0] = '\0';
                    settings3DS.isDirty = true;
                }

                char path[PATH_MAX];
                snprintf(path, sizeof(path), "%s%s", file3dsGetCurrentDir(), selectedFileName);
                dialogTab.Title = "Deleting...";
                dialogTab.DialogText = "";
                menu3dsDrawEverything(dialogTab, isDialog, currentMenuTab, menuTabs);
                menu3dsSwapBuffersAndWaitForVBlank();
                
                if (remove(path) == 0) {
                    file3dsDeleteCurrentDirCache();

                    char nextSelectedFilename[NAME_MAX + 1] = ""; 
                    bool listIsEmpty = (entries.size() <= 1);
                    bool isLastItem = listIsEmpty || (selectedItemIndex >= static_cast<int>(entries.size()) - 1);

                    if (!listIsEmpty) {
                        // grab the next filename before we clear the vector
                        int nextIndex = isLastItem ? selectedItemIndex - 1 : selectedItemIndex + 1;
                        if (nextIndex >= 0 && nextIndex < static_cast<int>(entries.size())) {
                            snprintf(nextSelectedFilename, sizeof(nextSelectedFilename), "%s", entries[nextIndex].Filename);
                        }
                    }

                    updateFileMenuTab(listIsEmpty ? NULL : nextSelectedFilename, false);

                    snprintf(message, sizeof(message), "%s removed from SD card.", selectedFileName);
                    menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Success", message, Themes[static_cast<int>(settings3DS.Theme)].dialogColorSuccess, makeOptionsForOk(), -1, false);                
                } else {
                    snprintf(message, sizeof(message), "Failed to remove %s", selectedFileName);
                    menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Error", message, Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn, makeOptionsForOk(), -1, false);
                }
            }
            break;
        }
        default: 
            // none selected
            break;
    }

    if (isDialog) {
        menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs, option != FileMenuOption::RandomGame);
    }

    return option;
}

void onDirectoryEntrySelected(
    SMenuTab& dialogTab, 
    bool& isDialog, 
    int currentMenuTab, 
    bool& runNextGame,
    std::vector<SMenuItem>& cheatMenu,
    const DirectoryEntry*& entry
) {
    if (entry->Type == FileEntryType::File || entry->Type == FileEntryType::VirtualFile) 
    {
        snprintf(romFileName, sizeof(romFileName), "%s", entry->Filename);

        char basename[NAME_MAX + 1];
        utils3dsGetBasename(romFileName, basename, sizeof(basename), false);
        menu3dsShowRomLoadingDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Loading Game:", basename, Themes[static_cast<int>(settings3DS.Theme)].dialogColorInfo, romFileName);
        
        if (syncCheatsFromMenu(cheatMenu, false)) {
            settings3DS.cheatsDirty = true;
        }
        
        runNextGame = emulatorLoadRom();
        
        if (!runNextGame) {
            menu3dsShowDialog(dialogTab, isDialog, currentMenuTab, menuTabs, "Loading Game:", "Oops. Unable to load Game", Themes[static_cast<int>(settings3DS.Theme)].dialogColorWarn, makeOptionsForOk(), -1, false);
            menu3dsHideDialog(dialogTab, isDialog, currentMenuTab, menuTabs);
        } else {
            GPU3DS.emulatorState = EMUSTATE_EMULATE;
        }
    } 
    else if (entry->Type == FileEntryType::ParentDirectory || entry->Type == FileEntryType::ChildDirectory) 
    {
        char lastDirectoryName[128] = ""; // e.g. for "sdmc:/roms/snes/EUR" it's "EUR"
        int restoreFirstItemIndex;

        if (entry->Type == FileEntryType::ParentDirectory) {
            file3dsGetCurrentDirName(lastDirectoryName, sizeof(lastDirectoryName));
            restoreFirstItemIndex = fileMenuScrollStack.empty() ? 0 : fileMenuScrollStack.back();
            if (!fileMenuScrollStack.empty()) {
                fileMenuScrollStack.pop_back();
            }
        } else {
            fileMenuScrollStack.push_back(menuTabs.back().FirstItemIndex);
            restoreFirstItemIndex = 0; // start a fresh child directory at the top
        }

        file3dsGoUpOrDownDirectory(*entry);
        updateFileMenuTab(lastDirectoryName, true, restoreFirstItemIndex);
    }
}

// Rewind timeline (issue #42): the Yes/No confirmation is the menu's own
// modal dialog, run from the game context. The tabs may not exist yet -
// entering via hotkey on an autobooted game means showMenu() never built
// them, and the dialog's backdrop draws menuTabs[currentMenuTab] (this
// empty-vector access is what crashed the first attempt at reusing it).
bool rewind3dsConfirmResume()
{
    int currentMenuTab = menu3dsGetLastSelectedTabIndex();
    if (menuTabs.empty() || Memory.ROMCRC32 != lastLoadedRomCRC || menu3dsHasDirtyTabs())
    {
        setupMenu(currentMenuTab);
        lastLoadedRomCRC = Memory.ROMCRC32;
    }

    SMenuTab dialogTab;
    bool isDialog = false;
    // hideAfter=false: the hide animation draws the real MENU behind the
    // fading dialog - the blink to the main menu on Yes (field report
    // 16/08). The timeline repaints the whole screen right after either
    // answer, so the dialog can simply vanish under it.
    return confirmDialog(dialogTab, isDialog, currentMenuTab, menuTabs,
        "Rewind", "Resume the game from this moment?", true, false);
}

// Menu-open latency (Jorge, 2026-11-07: ~7 s from the touch to the menu
// on one session, 0.15 s on another with the same build): stamps from the
// game loop's exit, logged once the menu is up
static u64 s_menuEnterTick = 0, s_menuAudioTick = 0;
static inline unsigned menuMsSince(u64 t0, u64 t1) { return (unsigned)((t1 - t0) / 268123u); }

void showMenu() {
    static std::vector<SMenuItem> emptyCheats;
    int currentMenuTab = menu3dsGetLastSelectedTabIndex();
    const u64 menuT0 = svcGetSystemTick();
    if (s_menuEnterTick)
        log3dsWrite("[menu] open: audio stop %u ms, to showMenu %u ms", menuMsSince(s_menuEnterTick, s_menuAudioTick), menuMsSince(s_menuEnterTick, menuT0));

    // opening the menu points 'Editing Profile' at the profile the current
    // screen matches, not whichever one was edited last
    if (settings3DS.isRomLoaded) {
        int activeIdx = settings3dsStereoActiveIndex();
        if (activeIdx != s_stereoEditIdx) {
            s_stereoEditIdx = activeIdx;
            stereo3dMarkTabsDirty();
        }
    }
    stereo3dPreviewForget();

    // Auto Save (issue #72): opening the menu is one of the save points -
    // the game is paused and the mixer idle, so the write costs nothing
    // visible. HOME already saved in the APT hook; this one is cheap.
    log3dsMark("pause: menu setup");
    if (settings3DS.isRomLoaded && impl3dsAutoSaveActive())
        impl3dsSaveStateAutoFor("menu");

    // 3. a game is paused: the 3D tab's used/unused rows describe THIS
    //    pause's frame (Jorge's report: Hide Unused never refreshed)
    if (settings3DS.isRomLoaded && gpu3dsIs3DAvailable())
        stereo3dMarkTabsDirty();
    // 1. first boot
    // 2. new game loaded
    if (menuTabs.empty() || Memory.ROMCRC32 != lastLoadedRomCRC || menu3dsHasDirtyTabs())
    {
        setupMenu(currentMenuTab);
        lastLoadedRomCRC = Memory.ROMCRC32;
    }

    std::vector<SMenuItem>& cheatMenu = settings3DS.isRomLoaded ? menuTabs[3].MenuItems : emptyCheats;

    bool isDialog = false;
    bool runNextGame = false;
    SMenuTab dialogTab;

    // startup auto check runs on the first menu of the session, with the
    // same dialogs the manual path uses
    if (s_bootAutoCheckPending) {
        s_bootAutoCheckPending = false;
        menuAutoCheckForUpdates(menuTabs, currentMenuTab);
    }

    if (g_menuProbeActive) {
        g_menuProbeActive = false;
        g_menuProbeCountdown = 600;          // re-arm the next round-trip
        if (g_menuProbeLoadSlot > 0) {
            // the Load Slot item's exact sequence
            snd3dsDrainMixing();
            bool result = impl3dsLoadStateSlot(g_menuProbeLoadSlot);
            snd3dsResumeMixing();
            log3dsWrite("[menuprobe] load slot %d -> %s", g_menuProbeLoadSlot, result ? "ok" : "failed");
            g_menuProbeLoadSlot = 0;
            g_menuProbeArmed = false;        // one shot: the music after it is the test
        }
        GPU3DS.emulatorState = EMUSTATE_EMULATE;
        log3dsWrite("[menuprobe] leaving menu (instant)");
    }

    while (aptMainLoop() && GPU3DS.emulatorState == EMUSTATE_PAUSEMENU) {
        int result = menu3dsMenuSelectItem(dialogTab, isDialog, currentMenuTab, menuTabs);

        if (menu3dsHasDirtyTabs())
        {
            setupMenu(currentMenuTab);
        }

        // user pressed X button in file menu
        // selectedEntry is set for option FileMenuOption::RandomGame
        if (result == MENU_ENTRY_CONTEXT_MENU) 
        {
            showFileMenuOptions(dialogTab, isDialog, currentMenuTab);
        }

        // user pressed START button in pause menu -> continue game
        if (result == MENU_CONTINUE_GAME) 
        {
            GPU3DS.emulatorState = EMUSTATE_EMULATE;
        }
        else if (selectedEntry) 
        {
            onDirectoryEntrySelected(dialogTab, isDialog, currentMenuTab, runNextGame, cheatMenu, selectedEntry);
            selectedEntry = nullptr;
        }
    }
    
    // load/resume game
    if (GPU3DS.emulatorState == EMUSTATE_EMULATE) {
        input3dsWaitForRelease();

        if (!runNextGame) {
            if (syncCheatsFromMenu(cheatMenu, true)) {
                settings3DS.cheatsDirty = true;
            }
        
            settings3dsUpdate(true);
        }

        // point to first tab when running a new game
        menu3dsSetLastSelectedTabIndex(runNextGame ? 0 : currentMenuTab);

        impl3dsUpdateUiAssets();

        if (slotLoaded) {
            if (impl3dsHasBrokenAudioStateSignature()) {
                char path[PATH_MAX], ext[16];
                snprintf(ext, sizeof(ext), ".%d.frz", settings3DS.CurrentSaveSlot);
                file3dsGetRelatedPath(Memory.ROMFilename, path, sizeof(path), ext, "savestates");
                impl3dsLogBrokenAudioSignatureContext("load-menu", path);
                notif3dsTrigger(Notif::BrokenAudioLoad, Notif::Type::Warning, settings3DS.GameScreen);
            } else {
                notif3dsTrigger(Notif::LoadState, Notif::Type::Success, settings3DS.GameScreen);
            }

            slotLoaded = false;
        }
    }

    menu3dsHideMenu(dialogTab, isDialog, currentMenuTab, menuTabs);
    menu3dsSetScreenDirty();
}

//--------------------------------------------------------
// Initialize the emulator engine and everything else.
// This calls the impl3dsInitialize, which executes
// initialization code specific to the emulation core.
//--------------------------------------------------------
bool emulatorInitialize()
{
    log3dsInitialize();
    log3dsWrite("==== START Logging (%s, %s) ====", settings3dsGetAppVersion("v"), log3dsGetCurrentDate());
    stall3dsInitialize();

    GSPGPU_FramebufferFormat gpuBufFmt = (GSPGPU_FramebufferFormat)DISPLAY_TRANSFER_FMT;
    gfxInit(gpuBufFmt, gpuBufFmt, false);
    // draw our start up message as early as possible
    ui3dsPrepare();
    menu3dsShowSplashMessage("Loading");
    
    Result rc = romfsInit();
    settings3DS.isRomFsLoaded = !R_FAILED(rc);
    
    if (settings3DS.isRomFsLoaded) {
        file3dsSetRomNameMappings("romfs:/mappings.txt");
    }

    if (!file3dsInitialize()) return false;
    if (!gpu3dsInitialize()) return false;
    if (!ui3dsInitialize()) return false;
    if (!notif3dsInitialize()) return false;
    if (!impl3dsInitialize()) return false;
    if (!img3dsInitialize()) return false;
    impl3dsAllocGlowTexture();   // optional, last: VRAM is nearly full after the UI textures
    if (!snd3dsInitialize()) return false;
    log3dsStartWriter(-2);   // no sound core chosen (no NDSP: Azahar): the SD writer still runs, on the caller's core
    sram3dsInitialize();   // async SRAM writer (issue #59)

    // Fence MSU-1 register writes against the mixing thread. Unconditional:
    // snesAccessLock exists even when NDSP init failed (audioType != 2).
    msu1_set_lock_hooks(snd3dsLockSnesAccess, snd3dsUnlockSnesAccess);

    if (snd3DS.audioType == 2) msu3dsNdspInstall();

    enableAptHooks();

    #ifndef PROFILING_DISABLED
        t3dsResetTimers();
    #endif

	log3dsWrite("#### memory in use ####");
    log3dsWrite("linear: %dkb / %dkb", (GPU3DS.linearMemTotal - linearSpaceFree()) / 1024, GPU3DS.linearMemTotal / 1024);
    log3dsWrite("vram: %dkb / %dkb", (GPU3DS.vramTotal - vramSpaceFree()) / 1024, GPU3DS.vramTotal / 1024);
	log3dsWrite("---- initialized ----");

    return true;
}

//--------------------------------------------------------
// Finalize the emulator.
//--------------------------------------------------------
int emulatorFinalize()
{
	log3dsWrite("---- emulatorFinalize ----");
    consoleClear();
    disableAptHooks();

    // Park the mixer before tearing down channel 1: under drain the fill
    // queues nothing, so AppExit's clear_queue/shutdown cannot race it.
    // Guarded: the mixing thread (and the initialized lock) only exist
    // when NDSP came up.
    if (snd3DS.audioType == 2) snd3dsDrainMixing();

    msu3dsOnEvent(Msu1Event::AppExit);
    rewind3dsFinalize();
    msu3dsNdspUninstall();

    sram3dsFinalize();   // lands any in-flight .srm before the SD goes away
    snd3dsFinalize();
    impl3dsFinalize();
    img3dsFinalize();
    ui3dsFinalize();
    gpu3dsFinalize();
    file3dsFinalize();
    romfsExit();

    osSetSpeedupEnable(false);

    log3dsWrite("==== END Logging (%s, %s) ====", settings3dsGetAppVersion("v"), log3dsGetCurrentDate());
    log3dsClose();

    return 0;
}


//---------------------------------------------------------
// decides whether to sleep, skip rendering,
// or accept slowdown based on accumulated skew.
//---------------------------------------------------------
bool paceFrame(long actualTicksThisFrame, int totalFrames, long &snesFrameTotalActualTicks, long &snesFrameTotalAccurateTicks, int &snesFramesSkipped)
{
    snesFrameTotalActualTicks += actualTicksThisFrame;
    snesFrameTotalAccurateTicks += settings3DS.TicksPerFrame;
    long skew = snesFrameTotalAccurateTicks - snesFrameTotalActualTicks;

    if (skew < 0)
    {
        // Running slow. Skip rendering if beyond 10% of a frame
        // and we haven't hit the max skip limit yet.
        if (skew < -settings3DS.TicksPerFrame / 10 && snesFramesSkipped < settings3DS.MaxFrameSkips)
        {
            snesFramesSkipped++;
            return true;  // skip next frame's rendering
        }

        // skipping didn't help — accept slowdown, reset window
        if (snesFramesSkipped >= settings3DS.MaxFrameSkips)
        {
            snesFramesSkipped = 0;
            snesFrameTotalActualTicks = actualTicksThisFrame;
            snesFrameTotalAccurateTicks = settings3DS.TicksPerFrame;
        }

        return false;
    }

    // On pace or ahead — reset timing window
    snesFrameTotalActualTicks = 0;
    snesFrameTotalAccurateTicks = 0;
    snesFramesSkipped = 0;

    if (settings3DS.TurboMode)
        return (totalFrames % 2) == 0;

    if (settings3DS.FrameSync == Setting::FrameSync::Sleep || !GPU3DS.isReal3DS)
        svcSleepThread((s64)((double)skew * 1e9 / TICKS_PER_SEC));
    else
        gpu3dsWaitForVBlank(settings3DS.GameScreen);

    return false;
}

//---------------------------------------------------------
// Prints profiling timer data to the second screen.
//---------------------------------------------------------

void updateProfilingOutput(int totalFrames)
{
    #ifndef PROFILING_DISABLED
#ifndef PROFILE_LOG
        if (GPU3DS.profilingMode == PROFILING_OFF)
            return;
#endif

        if (totalFrames % PROFILING_WINDOW_FRAMES == 0) {
            t3dsPrintTimers(PROFILING_WINDOW_FRAMES);
            t3dsResetTimers();
        }
    #endif
}

//----------------------------------------------------------
// This is the main emulation loop. It calls the 
//    impl3dsRunOneFrame
//   (which must be implemented for any new core)
// for the execution of the frame.
//----------------------------------------------------------
void emulatorLoop()
{
    // menu is currently rendered via software and may have configured the screen for
    // a lower color depth than our other screen content rendered via GPU.
    // therefore we check the screen format first to ensure pixel data is interpreted correctly
    GSPGPU_FramebufferFormat gpuBufFmt = (GSPGPU_FramebufferFormat)DISPLAY_TRANSFER_FMT;

    if (gfxGetScreenFormat(settings3DS.SecondScreen) != gpuBufFmt) {
        gfxSetScreenFormat(settings3DS.SecondScreen, gpuBufFmt);
    }

    gpu3dsResetState();

    GPU3DSExt.render2x.enabled = settings3DS.EnhancedResolution != Setting::EnhancedResolution::Off;

    // Menu-triggered timeline runs BEFORE any repaint: the menu image
    // stays on the second screen until the timeline draws over it - the
    // format switch and wallpaper below were the blink on the way in
    // (field report 16/08). B inside the timeline goes back to the menu,
    // and returning early skips the same repaints on the way out.
    if (rewind3dsTakeTimelineRequest()) {
        gpu3dsSetTopMode();
        rewind3dsTimelineShow();
        if (GPU3DS.emulatorState == EMUSTATE_PAUSEMENU)
            return;
    }

    // render one frame before lcd3dsSetEmulationRate below,
    // otherwise game screen glitches and real hardware freezes.
    if (gpu3dsSetTopMode()) {
        gpu3dsFrameBegin(C3D_FRAME_SYNCDRAW, false);
            impl3dsSceneRender(true);
        gpu3dsFrameEnd();
    }

    if (GPU3DS.profilingMode == PROFILING_OFF) {
        for (int pass = 0; pass < 2; pass++) {
            gpu3dsFrameBegin(C3D_FRAME_SYNCDRAW, false, true);
                gpu3dsClearScreen(settings3DS.SecondScreen);
                img3dsDrawBackground(UI_BG_SECOND);
            gpu3dsFrameEnd();
        }
    } else {
        // consoleInit(...) sets double buffering to false
        // make sure to enable double buffering again when leaving emulatorLoop()
        consoleInit(settings3DS.SecondScreen, NULL);
        t3dsResetTimers();
    }

    int totalFrames = 0;
    int fpsFrameCount = 0;

    int  snesFramesSkipped = 0;
    long snesFrameTotalActualTicks = 0;
    long snesFrameTotalAccurateTicks = 0;

    snd3dsResumeMixing();
    snd3dsStartPlaying();
    msu3dsOnEvent(Msu1Event::MenuExit);

    lcd3dsSetEmulationRate(settings3DS.TicksPerFrame);

    u64 frameCountTick = svcGetSystemTick();
    bool firstFrame = true;
    bool skipDrawing = true; // skip first ingame render to show game screen faster after menu exit
    SGPU_PROFILING_MODE lastProfilingMode = GPU3DS.profilingMode;

    stall3dsArm(true);   // until the pause menu's backdrop is drawn (3dsmenu.cpp)
    while (aptMainLoop() && GPU3DS.emulatorState == EMUSTATE_EMULATE)
    {
        u64 startFrameTick = svcGetSystemTick();

        stall3dsBeat();
        stall3dsStage(STALL_T_MAIN, "frame: input");
        input3dsScanInputForEmulation();
        stall3dsStage(STALL_T_MAIN, "frame: before run");

        if (GPU3DS.profilingMode != lastProfilingMode) {
            if (lastProfilingMode == PROFILING_OFF) {
                gpu3dsClearScreen(settings3DS.SecondScreen);
                consoleInit(settings3DS.SecondScreen, NULL);
            }

            lastProfilingMode = GPU3DS.profilingMode;
            consoleClear();
            t3dsResetTimers();
        }

        updateProfilingOutput(++totalFrames);
        log3dsTick();

        t3dsStartTimer(TIMER_RUN_ONE_FRAME);
        impl3dsRunOneFrame(firstFrame, skipDrawing);
        t3dsStopTimer(TIMER_RUN_ONE_FRAME);
        stall3dsStage(STALL_T_MAIN, "frame: rewind tick, perf line");

        {
            // frame load feeds the graduated capture patience: a due
            // capture waits for an idle frame, relaxing its bar over time
            long ticksSoFar = (long)(svcGetSystemTick() - startFrameTick);
            int frameLoadPercent = (int)(ticksSoFar * 100 / (long)settings3DS.TicksPerFrame);
            rewind3dsFrameTick(input3dsIsRewindHoldPressed(), frameLoadPercent);

            // Field number for the console (issue #78 coverage): the
            // emulation thread's share of the frame budget, every 5 s.
            // Load is input + core + render submission, not the vsync
            // wait; a frame over 100% is one the pacer may skip drawing.
            // GPU cost probe (gpu_probe.h): one step per 5 s, each logged
            // the first counted frame of the baseline and 3D-off steps lists its
            // draws (where the ~3000 quads a frame come from)
            if (s_gpuProbe.active && s_gpuProbe.frame == GPU_PROBE_SETTLE_FRAMES && (s_gpuProbe.step == 0 || s_gpuProbe.step == 9))
                GPU3DSExt.probeDumpDraws = true;
            if (s_gpuProbe.active && gpu_probe_frame(&s_gpuProbe, GPU3DSExt.gpuWaitLast, (u64)ticksSoFar, GPU3DSExt.gpuBusyLast, GPU3DSExt.drawCallsLast, GPU3DSExt.drawVertsLast, frameLoadPercent >= 100, skipDrawing, GPU3DSExt.bgTilesLast, GPU3DSExt.bgOpaqueLast, GPU3DSExt.culledTilesLast)) {
                const u64 n = s_gpuProbe.counted ? (u64)s_gpuProbe.counted : 1, tpu = 268111856ull / 1000000ull;
                log3dsWrite("[probe][gpu] step %d %s: gpu=%u us gpuwait=%u us load=%u us (%d%%) draws=%u verts=%u opaque-tiles=%u/%u,%u/%u,%u/%u,%u/%u culled=%u over-budget=%d skipped-draws=%d of %d",
                    s_gpuProbe.step, gpu_probe_name(s_gpuProbe.step),
                    (unsigned)(s_gpuProbe.busyTicks / n / tpu), (unsigned)(s_gpuProbe.waitTicks / n / tpu), (unsigned)(s_gpuProbe.loadTicks / n / tpu),
                    (int)(s_gpuProbe.loadTicks / n * 100 / (u64)settings3DS.TicksPerFrame),
                    (unsigned)(s_gpuProbe.draws / n), (unsigned)(s_gpuProbe.verts / n),
                    gpu_probe_per_drawn(&s_gpuProbe, s_gpuProbe.opaque[0]), gpu_probe_per_drawn(&s_gpuProbe, s_gpuProbe.tiles[0]),
                    gpu_probe_per_drawn(&s_gpuProbe, s_gpuProbe.opaque[1]), gpu_probe_per_drawn(&s_gpuProbe, s_gpuProbe.tiles[1]),
                    gpu_probe_per_drawn(&s_gpuProbe, s_gpuProbe.opaque[2]), gpu_probe_per_drawn(&s_gpuProbe, s_gpuProbe.tiles[2]),
                    gpu_probe_per_drawn(&s_gpuProbe, s_gpuProbe.opaque[3]), gpu_probe_per_drawn(&s_gpuProbe, s_gpuProbe.tiles[3]),
                    gpu_probe_per_drawn(&s_gpuProbe, s_gpuProbe.culled),
                    s_gpuProbe.overBudget, s_gpuProbe.skipped, s_gpuProbe.counted);
                gpu_probe_next(&s_gpuProbe);
                g_gpuProbeMask = gpu_probe_current_mask(&s_gpuProbe);
                if (!s_gpuProbe.active) {
                    log3dsWrite("[probe][gpu] done");
                    notif3dsTrigger(Notif::Misc, Notif::Type::Success, settings3DS.GameScreen, 6000, "GPU cost probe done: send the log");
                }
            }
            static TimingStats s_frameLoad; static int s_frameLoadN = 0, s_frameOver = 0, s_frameSkips = 0;
            s_frameLoad.record((uint64_t)ticksSoFar);
            if (frameLoadPercent >= 100) s_frameOver++;
            if (skipDrawing) s_frameSkips++;
#ifdef PROBE_FLUSH_TRACE
            g_flushTrace = (s_frameLoadN == 150 || s_frameLoadN == 151);
#endif
            // The average load mixes two kinds of frame: the one that draws
            // and the one that skipped drawing. Kept apart so the report
            // can say by how much the drawn frame misses the budget
            static u64 s_splitLoad[2], s_splitCore[2], s_splitDraw[2], s_splitMax[2], s_prevCore = 0, s_prevDraw = 0;
            static int s_splitN[2], s_splitOver[2];
            {
                const int k = skipDrawing ? 1 : 0;
                s_splitN[k]++;
                s_splitLoad[k] += (u64)ticksSoFar;
                if ((u64)ticksSoFar > s_splitMax[k]) s_splitMax[k] = (u64)ticksSoFar;
                if (frameLoadPercent >= 100) s_splitOver[k]++;
                s_splitCore[k] += GPU3DSExt.coreTicks - s_prevCore;
                s_splitDraw[k] += GPU3DSExt.drawTicks - s_prevDraw;
                s_prevCore = GPU3DSExt.coreTicks; s_prevDraw = GPU3DSExt.drawTicks;
            }
            if (++s_frameLoadN >= 300 && log3dsIsReady()) {
                const int tier = GPU3DSExt.blurAutoOff ? 2 : (GPU3DSExt.blurAutoLight ? 1 : 0);
                // CPU time per frame by phase (us): the core, the eyes' layer
                // submission, the shadow/glow phase inside it - the rest is
                // input, audio, the blit and the pacer
                const u64 N = (u64)s_frameLoadN, TPU = 268111856ull / 1000000ull;   // ticks per us (SYSCLOCK_ARM11)
                log3dsWrite("[perf][frame] %d frames: load avg=%d%% max=%d%% over-budget=%d skipped-draws=%d blur=%s shadow-draws/frame=%u soft=%d rows=%03x glow-draws/frame=%u glow=%03x | 3d=%s edge=%d sh=%d gm=%d src=%d spread=%d halo=%d persist=%d rel=%d bright=%d | us/frame core=%u (ppu=%u) draw=%u fx=%u flush=%u gpuwait=%u gpu=%u draws=%u verts=%u culled=%u idle=%u aidle=%u asleep=%u drawR=%u scratch=%u split=%u fcalls=%u",
                    s_frameLoadN,
                    (int)(s_frameLoad.average_ticks() * 100 / (uint64_t)settings3DS.TicksPerFrame),
                    (int)(s_frameLoad.maximum_ticks() * 100 / (uint64_t)settings3DS.TicksPerFrame),
                    s_frameOver, s_frameSkips, tier == 2 ? "off" : (tier == 1 ? "light" : "full"),
                    GPU3DSExt.shadowDraws / (unsigned)s_frameLoadN, GPU3DSExt.shadowSoftLevel, (unsigned)GPU3DS.stereoShadowRows,
                    GPU3DSExt.glowDraws / (unsigned)s_frameLoadN, (unsigned)GPU3DS.stereoGlowRows,
                    GPU3DSExt.stereoOnLastFrame ? "on" : "off", settings3DS.StereoEdgeMode, settings3DS.ShadowsMode, settings3DS.GlowMode,
                    GPU3DS.stereoGlowSource, GPU3DS.stereoGlowSpread, GPU3DS.stereoGlowSoft, GPU3DS.stereoGlowPersist, GPU3DS.stereoGlowRelative, GPU3DSExt.glowRelBright,
                    (unsigned)(GPU3DSExt.coreTicks / N / TPU), (unsigned)(GPU3DSExt.ppuTicks / N / TPU), (unsigned)(GPU3DSExt.drawTicks / N / TPU), (unsigned)(GPU3DSExt.fxTicks / N / TPU),
                    (unsigned)(GPU3DSExt.flushTicks / N / TPU), (unsigned)(GPU3DSExt.gpuWaitTicks / N / TPU), (unsigned)(GPU3DSExt.gpuBusyFrames ? GPU3DSExt.gpuBusyTicks / GPU3DSExt.gpuBusyFrames / TPU : 0), GPU3DSExt.drawCalls / (unsigned)N, GPU3DSExt.drawVerts / (unsigned)N, GPU3DSExt.culledTilesWin / (unsigned)N, (unsigned)(g_idleSkips / (uint32)N), (unsigned)(g_apuSkips / (uint32)N), (unsigned)(g_apuSleeps / (uint32)N),
                    (unsigned)(GPU3DSExt.drawRightTicks / N / TPU), (unsigned)(GPU3DSExt.scratchTicks / N / TPU), (unsigned)(GPU3DSExt.splitTicks / N / TPU), (unsigned)GPU3DSExt.flushCalls);
                {
                    // how much of the frame the 65816 really ran: two logs of the
                    // same scene only compare when this matches (a player moving
                    // gives the game more to do than a savestate standing still)
                    const unsigned frameCycles = (unsigned)Settings.H_Max * (Settings.PAL ? 312u : 262u);
                    const unsigned skipped = g_idleSkipCycles / (unsigned)N;
                    log3dsWrite("[perf][work] 65816 busy=%u%% of the frame (idle skips jumped %u of %u cycles a frame)",
                        frameCycles ? 100u - (skipped < frameCycles ? skipped * 100u / frameCycles : 100u) : 0u, skipped, frameCycles);
                }
                {
                    const u64 TPF = (u64)settings3DS.TicksPerFrame;
                    const u64 nd = s_splitN[0] ? (u64)s_splitN[0] : 1, ns = s_splitN[1] ? (u64)s_splitN[1] : 1;
                    log3dsWrite("[perf][split] drawn %d: load avg=%d%% max=%d%% over-budget=%d core=%u draw=%u | skipped %d: load avg=%d%% max=%d%% over-budget=%d core=%u draw=%u",
                        s_splitN[0], (int)(s_splitLoad[0] / nd * 100 / TPF), (int)(s_splitMax[0] * 100 / TPF), s_splitOver[0],
                        (unsigned)(s_splitCore[0] / nd / TPU), (unsigned)(s_splitDraw[0] / nd / TPU),
                        s_splitN[1], (int)(s_splitLoad[1] / ns * 100 / TPF), (int)(s_splitMax[1] * 100 / TPF), s_splitOver[1],
                        (unsigned)(s_splitCore[1] / ns / TPU), (unsigned)(s_splitDraw[1] / ns / TPU));
                    // which BG walk the drawn frames took (gfxhw.cpp): a row at
                    // a time, or tile by tile (offset-per-tile, hi-res; a
                    // mosaic layer is in neither). gap fill= are the row
                    // walk's tiles of a BG whose two priorities sit at
                    // different depths, slices= what it drew to close the gaps
                    log3dsWrite("[perf][walk] BG tiles a drawn frame: by row=%u (gap fill=%u slices=%u) tile by tile=%u",
                        (unsigned)(GPU3DSExt.walkRowTiles / nd), (unsigned)(GPU3DSExt.walkFillTiles / nd), (unsigned)(GPU3DSExt.walkSlices / nd), (unsigned)(GPU3DSExt.walkOtherTiles / nd));
                    GPU3DSExt.walkRowTiles = GPU3DSExt.walkOtherTiles = GPU3DSExt.walkSlices = GPU3DSExt.walkFillTiles = 0;
                    // where the mid-frame splits' time goes: the cache flush calls
                    // (count, time, bytes), the tile atlas's dirty range among
                    // them, and C3D_FrameSplit itself. Per frame of the window
                    log3dsWrite("[perf][flush] us/frame calls=%u.%u fus=%u fkb=%u | atlas us=%u kb=%u | split=%u splitgx=%u svcfail=%u | cut draws=%u.%u kpx=%u skip=%u.%u",
                        (unsigned)(GPU3DSExt.flushCalls / N), (unsigned)(GPU3DSExt.flushCalls * 10 / N % 10),
                        (unsigned)(GPU3DSExt.flushCallTicks / N / TPU), (unsigned)(GPU3DSExt.flushBytes / N / 1024),
                        (unsigned)(GPU3DSExt.atlasFlushTicks / N / TPU), (unsigned)(GPU3DSExt.atlasFlushBytes / N / 1024),
                        (unsigned)(GPU3DSExt.splitTicks / N / TPU), (unsigned)(GPU3DSExt.splitGxTicks / N / TPU),
                        (unsigned)GPU3DSExt.flushSvcFails,
                        // cover_scissor.h: draws under a cut rectangle, the pixels of those rectangles and, of those draws, the ones not made, per frame
                        (unsigned)(GPU3DSExt.cutDraws / N), (unsigned)(GPU3DSExt.cutDraws * 10 / N % 10), (unsigned)(GPU3DSExt.cutPx / N / 1000),
                        (unsigned)(GPU3DSExt.cutSkips / N), (unsigned)(GPU3DSExt.cutSkips * 10 / N % 10));
                    // where an eye's pass goes, from the sampled drawn frames
                    // (eye_profile.h): per pass, the draw calls by phase with
                    // the state side and citro3d's apart, the index loops
                    for (int e = 0; e < 2; e++) {
                        const EyeProfile *ep = &GPU3DSExt.eyeProf;
                        const u64 n = ep->samples[e];
                        if (n == 0) continue;
                        const EyeProfileCell *c = ep->cell[e];
                        log3dsWrite("[perf][eye] %c sampled=%u us/pass total=%u index=%u (tiles tested=%u verts copied=%u) | layers draws=%u.%u draw=%u state=%u c3d=%u | fx us=%u draws=%u.%u draw=%u state=%u c3d=%u | scratch us=%u draws=%u.%u draw=%u state=%u c3d=%u",
                            e ? 'R' : 'L', (unsigned)n, (unsigned)(ep->eyeTicks[e] / n / TPU), (unsigned)(ep->indexTicks[e] / n / TPU), (unsigned)(ep->cullTiles[e] / n), (unsigned)(ep->plainVerts[e] / n),
                            (unsigned)(c[0].draws / n), (unsigned)(c[0].draws * 10 / n % 10), (unsigned)(c[0].drawTicks / n / TPU), (unsigned)(c[0].stateTicks / n / TPU), (unsigned)(c[0].c3dTicks / n / TPU),
                            (unsigned)(ep->phaseTicks[e][EYE_PHASE_FX] / n / TPU),
                            (unsigned)(c[1].draws / n), (unsigned)(c[1].draws * 10 / n % 10), (unsigned)(c[1].drawTicks / n / TPU), (unsigned)(c[1].stateTicks / n / TPU), (unsigned)(c[1].c3dTicks / n / TPU),
                            (unsigned)(ep->phaseTicks[e][EYE_PHASE_SCRATCH] / n / TPU),
                            (unsigned)(c[2].draws / n), (unsigned)(c[2].draws * 10 / n % 10), (unsigned)(c[2].drawTicks / n / TPU), (unsigned)(c[2].stateTicks / n / TPU), (unsigned)(c[2].c3dTicks / n / TPU));
                    }
                    eye_profile_window_reset(&GPU3DSExt.eyeProf);
                    GPU3DSExt.flushSvcFails = 0;
                    GPU3DSExt.cutDraws = 0; GPU3DSExt.cutPx = 0; GPU3DSExt.cutSkips = 0;
                    GPU3DSExt.flushCallTicks = GPU3DSExt.flushBytes = GPU3DSExt.atlasFlushTicks = GPU3DSExt.atlasFlushBytes = GPU3DSExt.splitGxTicks = 0;
                    for (int k = 0; k < 2; k++) { s_splitN[k] = s_splitOver[k] = 0; s_splitLoad[k] = s_splitCore[k] = s_splitDraw[k] = s_splitMax[k] = 0; }
                    s_prevCore = s_prevDraw = 0;
                }
                // where the core's time goes, from the sampled frames
                // (core_profile.h): drawn frames and frames whose draw was
                // skipped apart; cpu= is what is left outside every part, the
                // 65816's opcode loop. reads= are the profile's own tick
                // reads in a sampled frame, tickread= what one costs
                {
                    static unsigned s_tickReadNs = 0;
                    if (!s_tickReadNs) {
                        const u64 a = svcGetSystemTick();
                        for (int i = 0; i < 255; i++) (void)svcGetSystemTick();
                        const u64 b = svcGetSystemTick();
                        s_tickReadNs = (unsigned)((b - a) * 1000000000ull / 268111856ull / 256);
                        if (!s_tickReadNs) s_tickReadNs = 1;
                    }
                    static const char *const kindName[CORE_KINDS] = { "drawn", "skipped" };
                    for (int k = 0; k < CORE_KINDS; k++) {
                        const u64 n = g_coreProf.samples[k];
                        if (!n) continue;
                        const u64 *t = g_coreProf.ticks[k];
                        const unsigned *c = g_coreProf.calls[k];
                        log3dsWrite("[perf][core] %s sampled=%u us/frame core=%u cpu=%u line=%u apu=%u hdma=%u dma=%u ppu=%u (setup=%u sub=%u main=%u tail=%u) | calls line=%u apu=%u hdma=%u dma=%u sections=%u rendered=%u | reads=%u tickread=%u ns",
                            kindName[k], (unsigned)n,
                            (unsigned)(g_coreProf.coreTicks[k] / n / TPU), (unsigned)(core_profile_cpu_ticks(&g_coreProf, k) / n / TPU),
                            (unsigned)(t[CORE_PH_LINE] / n / TPU), (unsigned)(t[CORE_PH_APU] / n / TPU), (unsigned)(t[CORE_PH_HDMA] / n / TPU), (unsigned)(t[CORE_PH_DMA] / n / TPU),
                            (unsigned)(core_profile_ppu_ticks(&g_coreProf, k) / n / TPU),
                            (unsigned)(t[CORE_PH_PPU_SETUP] / n / TPU), (unsigned)(t[CORE_PH_PPU_SUB] / n / TPU), (unsigned)(t[CORE_PH_PPU_MAIN] / n / TPU), (unsigned)(t[CORE_PH_PPU_TAIL] / n / TPU),
                            (unsigned)(c[CORE_PH_LINE] / n), (unsigned)(c[CORE_PH_APU] / n), (unsigned)(c[CORE_PH_HDMA] / n), (unsigned)(c[CORE_PH_DMA] / n),
                            (unsigned)(c[CORE_PH_PPU_TAIL] / n), (unsigned)(c[CORE_PH_PPU_MAIN] / n),
                            (unsigned)(g_coreProf.reads[k] / n), s_tickReadNs);
                    }
                    core_profile_window_reset(&g_coreProf);
                }
                // the processor's counters around the core, with the test
                // switch on (pmu_profile.h): per frame, each event over the
                // frames that counted it, its MPCore number in brackets
                if (g_pmuTestOn) {
                    char line[PMU_LINE];
                    for (int k = 0; k < PMU_KINDS; k++)
                        if (k != PMU_KIND_SPIN && pmu_text_averages(&g_pmuProf, k, line, sizeof(line)))
                            log3dsWrite("%s", line);
                    pmu_profile_window_reset(&g_pmuProf);
                    // every PMU_FIT_FRAMES frames (pmu_profile.h): each kind's
                    // head, the spin's lines (an event against the
                    // instructions of its windows: only there are the extra
                    // ones all the others') and the planes of the P3D mode
                    // that just ran (an event against each waker's wakes);
                    // then the P3D stamp changes hands
                    if (pmu_profile_fit_due(&g_pmuProf)) {
                        int wakerCore[PMU_WAKERS];
                        for (int w = 0; w < PMU_WAKERS; w++) wakerCore[w] = (int)g_pmuWakerCore[w];
                        const int mode = pmu_profile_p3d_mode(&g_pmuProf);
                        for (int k = 0; k < PMU_KINDS; k++) {
                            if (!pmu_text_fit_head(&g_pmuProf, k, wakerCore, line, sizeof(line))) continue;
                            log3dsWrite("%s", line);
                            if (k == PMU_KIND_SPIN)
                                for (int e = 0; pmu_text_fit_events(&g_pmuProf, k, &e, line, sizeof(line)); )
                                    log3dsWrite("%s", line);
                            for (int i = 0; pmu_text_wakes(&g_pmuProf, k, mode, &i, line, sizeof(line)); )
                                log3dsWrite("%s", line);
                        }
                        pmu_profile_fit_reset(&g_pmuProf);
                        pmu3dsCensusRestart();
                        gpu3dsPmuCensus(true, pmu_profile_p3d_mode(&g_pmuProf) == PMU_P3D_CALLBACK);
                    }
                }
#ifdef PROBE_CORE
                probeCoreReport((unsigned)s_frameLoadN);
#endif
                s_frameLoad.reset(); s_frameLoadN = 0; s_frameOver = 0; s_frameSkips = 0; GPU3DSExt.shadowDraws = 0; GPU3DSExt.glowDraws = 0;
                GPU3DSExt.coreTicks = GPU3DSExt.ppuTicks = GPU3DSExt.drawTicks = GPU3DSExt.fxTicks = GPU3DSExt.flushTicks = GPU3DSExt.gpuWaitTicks = GPU3DSExt.gpuBusyTicks = 0; GPU3DSExt.gpuBusyFrames = 0; GPU3DSExt.drawRightTicks = GPU3DSExt.scratchTicks = GPU3DSExt.splitTicks = 0; GPU3DSExt.flushCalls = 0; GPU3DSExt.drawCalls = GPU3DSExt.drawVerts = GPU3DSExt.culledTilesWin = 0; g_idleSkips = 0; g_idleSkipCycles = 0; g_apuSkips = 0; g_apuSleeps = 0;
            }
        }

        if (rewind3dsTakeHoldRequest()) {
            rewind3dsHoldShow();
            firstFrame = true;
            snesFrameTotalActualTicks = 0;
            snesFrameTotalAccurateTicks = 0;
            snesFramesSkipped = 0;
            startFrameTick = svcGetSystemTick();
        }

        if (rewind3dsTakeTimelineRequest()) {
            rewind3dsTimelineShow();
            firstFrame = true;   // repaint cleanly after the modal screen

            // The modal session's wall time sits inside this iteration's
            // startFrameTick window; left alone, paceFrame reads it as
            // seconds of schedule debt and skips drawing until "caught
            // up" - a frozen screen with audio running (field report
            // 16/08). Resume on a fresh schedule instead.
            snesFrameTotalActualTicks = 0;
            snesFrameTotalAccurateTicks = 0;
            snesFramesSkipped = 0;
            startFrameTick = svcGetSystemTick();
        }


        if (g_menuProbeArmed && g_menuProbeCountdown > 0 && --g_menuProbeCountdown == 0) {
            g_menuProbeActive = true;
            GPU3DS.emulatorState = EMUSTATE_PAUSEMENU;
            log3dsWrite("[menuprobe] entering menu");        }

        stall3dsStage(STALL_T_MAIN, "frame: pace");
        long actualTicksThisFrame = (long)(svcGetSystemTick() - startFrameTick);
        skipDrawing = paceFrame(actualTicksThisFrame, totalFrames, snesFrameTotalActualTicks, snesFrameTotalAccurateTicks, snesFramesSkipped);

        // FPS display (~every second)
        float targetFps = (float)TICKS_PER_SEC / settings3DS.TicksPerFrame;
        if (++fpsFrameCount >= (int)targetFps)
        {
            u64 now = svcGetSystemTick();

            if (skipNextFpsUpdate) {
                skipNextFpsUpdate = false;
                frameCountTick = now;
                fpsFrameCount = 0;
                firstFrame = false;
                continue;
            }

            float elapsed = (float)(now - frameCountTick) / TICKS_PER_SEC;
            float fps = fpsFrameCount / elapsed;

            notif3dsFpsUpdate(fps, settings3DS.GameScreen);
            frameCountTick = now;
            fpsFrameCount = 0;
        }

        firstFrame = false;
    }

    stall3dsStage(STALL_T_MAIN, "pause: left the frame loop");
    // underrun visibility for Old-3DS SD-latency diagnosis (docs/msu1.md checklist)
    if (Settings.MSU1)
        log3dsWrite("MSU-1 underruns: %u", (unsigned)msu3dsGetUnderrunCount());

    s_menuEnterTick = svcGetSystemTick();
    { extern bool g_pauseMarks; g_pauseMarks = true; }
    log3dsMark("pause: left the emulation loop");
    stall3dsStage(STALL_T_MAIN, "pause: msu menu enter");
    msu3dsOnEvent(Msu1Event::MenuEnter);
    stall3dsStage(STALL_T_MAIN, "pause: stop playing");
    snd3dsStopPlaying();
    stall3dsStage(STALL_T_MAIN, "pause: resume mixing");
    snd3dsResumeMixing();
    log3dsMark("pause: audio stopped");
    stall3dsStage(STALL_T_MAIN, "pause: lcd rate restore");
    lcd3dsRestoreDefaultRate();
    log3dsMark("pause: lcd rate restored");
    // leaving for the menu the watch stays on until the backdrop is drawn
    if (GPU3DS.emulatorState != EMUSTATE_PAUSEMENU) stall3dsArm(false);
    s_menuAudioTick = svcGetSystemTick();

    gfxSetDoubleBuffering(settings3DS.SecondScreen, true);
}

//---------------------------------------------------------
// Main entrypoint.
//---------------------------------------------------------
// Dev convenience (used for emulator-driven validation, e.g. Azahar): boot
// straight into the ROM whose absolute path is the first line of
// sdmc:/autoboot.txt. Absent/unreadable file = normal menu boot.
static void msu1LogToFile(const char* message) { log3dsWrite("[msu1] %s", message); }


// One-shot resume after a self-update (issue #66): the marker holds the
// ROM's full path; its .update.frz savestate brings the session back to
// the exact moment the update interrupted. Consumed (deleted) on sight,
// so a failed load falls back to a normal menu boot instead of looping.
static bool tryUpdateResume()
{
    char markerPath[PATH_MAX];
    snprintf(markerPath, sizeof(markerPath), "%s/update-resume.txt",
             settings3DS.RootDir);
    FILE* f = fopen(markerPath, "r");
    if (f == NULL) { return false; }
    char path[PATH_MAX] = {};
    bool ok = fgets(path, sizeof(path), f) != NULL;
    fclose(f);
    remove(markerPath);
    if (!ok) { return false; }
    path[strcspn(path, "\r\n")] = '\0';
    return emulatorResumeParked(path);
}

static bool tryAutoBoot()
{
    FILE* f = fopen("sdmc:/autoboot.txt", "r");
    if (f == NULL) { return false; }
    settings3DS.LogFileEnabled = 1;   // autoboot is a dev/validation mode
    log3dsInitialize();
    FILE* probe = fopen("sdmc:/menuprobe.txt", "r");
    if (probe != NULL) {
        char line[32] = {};
        if (fgets(line, sizeof(line), probe) != NULL && sscanf(line, "loadslot %d", &g_menuProbeLoadSlot) == 1 && g_menuProbeLoadSlot > 0)
            log3dsWrite("[menuprobe] armed: one menu round-trip at ~600 frames loading slot %d", g_menuProbeLoadSlot);
        else {
            g_menuProbeLoadSlot = 0;
            log3dsWrite("[menuprobe] armed: instant menu round-trip every ~600 frames");
        }
        fclose(probe);
        g_menuProbeArmed = true;
        g_menuProbeCountdown = 600;
    }
    char path[PATH_MAX] = {};
    bool ok = fgets(path, sizeof(path), f) != NULL;
    fclose(f);
    if (!ok) { return false; }
    path[strcspn(path, "\r\n")] = '\0';
    if (!emulatorPointBrowserAt(path)) { return false; }
    log3dsWrite("[autoboot] dir=%s file=%s", file3dsGetCurrentDir(), romFileName);
    return emulatorLoadRom();
}

int main()
{
    APT_CheckNew3DS(&settings3DS.isNew3DS);
    osSetSpeedupEnable(true);
    utils3dsInitialize();
    update3dsNetReserve();   // 1MB aligned, while the heap is whole (issue #73)

    // ---- load/update settings first ----
    menu3dsSetHotkeysData(hotkeysData);
    settings3dsResetGlobalDefaults();
    settings3dsResetGameDefaults();
    // load global config, overwrites defaults if file exists
    cfgFileAvailable[0] = settingsReadWriteFullListGlobal(false);
    settings3dsUpdate(false);

    // honor the 3DS Mode preference (no-op on Old 3DS/2DS)
    apply3dsMode(settings3DS.Overclock);

    if (!emulatorInitialize()) {
        return emulatorFinalize();
    }
    // the log opened after the mode was applied: say which one this session runs in
    if (settings3DS.isNew3DS)
        log3dsWrite("[cpu] %s", cpu_mode_label(settings3DS.Overclock));

    // msu1 diagnostics feed the session log whenever logging is enabled
    // (log3dsWrite is a no-op otherwise) — menu boots included, not just autoboot.
    msu1_set_log_hook(msu1LogToFile);
    
    img3dsSetThumbMode();
    gfxSetDoubleBuffering(settings3DS.SecondScreen, true);

    GPU3DS.emulatorState = (tryUpdateResume() || tryAutoBoot())
        ? EMUSTATE_EMULATE : EMUSTATE_PAUSEMENU;

    // Startup auto update check (issue #64) happens on the session's
    // first menu, where real dialogs exist - never on an autobooted game.
    s_bootAutoCheckPending = (GPU3DS.emulatorState == EMUSTATE_PAUSEMENU &&
                              settings3DS.UpdateAutoCheck);

    while (aptMainLoop() && GPU3DS.emulatorState != EMUSTATE_END) {
        switch (GPU3DS.emulatorState) {
            case EMUSTATE_PAUSEMENU:
                showMenu();
                break;
            case EMUSTATE_EMULATE:
                emulatorLoop();
                break;
            default:
                GPU3DS.emulatorState = EMUSTATE_END;
        }
    }

    log3dsWrite("==== EXIT emulator ====");
    log3dsFlush();   // the post-update exit crash (2026-09-06) was diagnosed from this tail

    menu3dsShowSplashMessage("Saving & Exiting");

    update3dsNetExit();
    settingsSave(settings3DS.isRomLoaded);
    impl3dsSaveStateAuto();
    impl3dsSaveCheats();

    // clear global vectors first
    entries.clear();    
    menuTabs.clear();

    return emulatorFinalize();
}
