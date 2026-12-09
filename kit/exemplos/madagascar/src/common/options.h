#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <string>

// the game's own settings, in the settings file through app::kGame.options
namespace game {

// the languages, saved by these codes: English, French, German, Italian, Spanish, Indonesian. Indonesian is the
// recomp's own text only: the game files have none, so the game itself stays in English
inline constexpr const char* kLanguages[] = {"int", "fra", "deu", "ita", "esp", "ind"};

struct Options {
    bool skip_intros = false;  // logos at boot and the film after pressing start
    bool fps_counter = false;
    // 0 is the standard Android widescreen 16:9 picture; 1 is the edge-to-edge 21:9 ultrawide presentation.
    // This is read before boot so the title consistently uses its widescreen projection.
#ifdef MADAGASCAR_ANDROID
    uint32_t aspect_ratio = 1;
#else
    uint32_t aspect_ratio = 0;
#endif
    uint32_t fmv_scale = 0;  // 4:3 films on a wider screen: 0 fill it, top and bottom cut; 1 kept 4:3
    // a look over the frame: 0 none, 1 and 2 a CRT (light, strong), 3 sharpen, 4 vibrant, 5 noir, 6 sepia,
    // 7 night vision, 8 VHS
    uint32_t screen_filter = 0;
#ifdef MADAGASCAR_ANDROID
    // Android renderer options; kept out of the Switch UI unless that host grows the same render passes.
    // A low-resolution glow composite must remain opt-in until it is visually verified on each backend. The original
    // game frame stays sharp by default; players can still enable bloom in the launcher after testing it.
    bool bloom = false;
    bool fog = true;
    uint32_t anti_aliasing = 0;  // 0 off, 1 FXAA, 2 2x SSAA
    bool hdr = false;
    // 0 Auto (Vulkan then GLES fallback), 1 Vulkan only, 2 OpenGL ES 3.2 only.
    uint32_t renderer = 0;
    // Keep the original frame sharp by default. Dynamic downscaling remains available in the launcher for phones that need it.
    bool dynamic_resolution = false;
    uint32_t dynamic_target_fps = 30;
    uint32_t dynamic_min_percent = 45;
    uint32_t dynamic_max_percent = 100;
    uint32_t dynamic_hold = 5;
#endif
    uint32_t brightness = 5;
    uint32_t oled = 0;  // the darks lifted further for the OLED model's screen: 0 auto (OLED, out of the dock), 1 off, 2 on
    // the lamps' shadows: passes that subtract with REVERSE_SUBTRACT, reading the lamp's depth map. Drawn since the
    // map's border reads as the far plane (host-switch/vulkan.cpp); true leaves them out, as the old port did
    bool skip_revsub = false;
    bool skip_shadow = false;   // test: the draws that read a depth texture (shadow buffer) are left out
    bool reload_blur = true;
    uint32_t draw_distance = 1;  // times the game's LOD and draw distances
    float mouse_sensitivity = 1.0f;
    float touch_sensitivity = 1.0f;  // the touch screen's look, apart from the mouse's
    bool invert_mouse = false;
    bool hold_aim = true;  // scopes too, keyboard and mouse
    uint32_t fov = 70;  // horizontal degrees on a 4:3 frame, 70 is the game's
    uint32_t viewmodel_fov = 70;  // the gun and arms, the same measure
    uint32_t walk_speed = 50;  // percent of running, while the walk key is held
    // a controller's sticks: the radial dead zone as percent of the travel, 0 the game's own, and what the travel
    // past it is scaled by; the left stick moves, the right looks
    uint32_t left_deadzone = 0;
    uint32_t right_deadzone = 0;
    float left_sensitivity = 1.0f;
    float right_sensitivity = 1.0f;
    uint32_t audio_output = 0;  // audio::kOutputAuto, kOutputStereo, kOutputSurround or kOutputMono
    std::string language = "int";  // one of kLanguages
    bool infinite_ammo = false;  // cheat: the player's magazine and reserve never go down
    uint32_t rapid_fire = 1;  // cheat: times the player's rate of fire, 1 the game's
    bool no_recoil = false;  // cheat: the player's shots do not kick the view
    uint32_t game_speed = 100;  // cheat: percent of the game's speed, menus and films keep theirs
    bool god_mode = false;  // cheat: no hit takes the player's health
    bool one_hit_kill = false;  // cheat: any hit of the player's bullets kills
    bool infinite_grenades = false;  // cheat: throwing a grenade keeps the count
    bool unlock_levels = false;  // cheat: every mission open on every difficulty, the save is left as it is
    bool unlock_black_ops = false;  // cheat: Black Ops open on the missions open on another difficulty, the same
    std::map<std::string, std::string> keys;  // action id to key names, absent is the default
};
Options& Opt();
bool OledBoost();  // src/game/oled.cpp: the brightness ramp lifts the darks further
// the language setting as this run started, the language the game boots in
const std::string& BootLanguage();
bool HasLanguages();  // language.cpp
bool LanguageAvailable(const std::string& code);  // language.cpp: the LANGUAGE row offers it
inline std::atomic<float> g_fps{0};  // from the host, for the game's own counter
inline std::atomic<bool> g_hide_hud{false};  // the toggle HUD key: the gameplay HUD is not drawn
// the view's zoom as the look update scales the turn by (src/game/mouse.cpp): 1 none, about 0.74 a rifle's sights,
// a scope's levels under that (a half at X2, a quarter at X5)
inline std::atomic<float> g_zoom{1.0f};
inline std::atomic<bool> g_focus_paused{false};  // the game thread waits while the app is in the background
inline std::atomic<uint32_t> g_focus_pauses{0};  // focus pauses ended so far
void WaitWhileUnfocused();  // native/game_host.cpp: game thread, before the present
bool HudShown();  // src/game/hud.cpp: the player's HUD drew lately, a hint's pause too

#ifdef MADAGASCAR_ANDROID
// Madagascar advances its gameplay once per Swap and was authored around a 30 Hz simulation. A high Android
// presentation cap repeats completed pictures between simulation ticks instead of making animation, physics and
// game timers run faster. These are called by the Android D3D Swap implementation on the game thread.
uint32_t PresentationPasses();
void PaceSimulation();
#endif

}  // namespace game
