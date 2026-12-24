#include "app/app.h"
#include "app/keys.h"
#include "app/menu.h"
#if defined(__ANDROID__)
#include "android/touch.h"
#include <iterator>
#endif

namespace motogp {
void OnGameLoaded();
void OnPadTick(int port, input::Pad& pad);
bool IsBackgroundMovie();
}

namespace {

void OnGameInit() {
#if defined(__ANDROID__)
    static constexpr touch::DefaultOverride kRacingLayout[] = {
        {"lstick",      0.135f, 0.720f, 1.35f, false},
        {"steer_left",  0.100f, 0.781f, 1.10f, false},
        {"steer_right", 0.247f, 0.781f, 1.10f, false},
        {"rstick",      0.655f, 0.720f, 1.00f, true},
        {"dpad_up",     0.105f, 0.275f, 0.85f, false},
        {"dpad_down",   0.105f, 0.405f, 0.85f, false},
        {"dpad_left",   0.075f, 0.340f, 0.85f, false},
        {"dpad_right",  0.135f, 0.340f, 0.85f, false},

        {"btn_cross",   0.900f, 0.755f, 1.38f, false},
        {"btn_square",  0.765f, 0.805f, 1.24f, false},
        {"btn_circle",  0.915f, 0.500f, 1.02f, false},
        {"btn_triangle",0.790f, 0.545f, 0.96f, false},

        {"btn_l1",      0.085f, 0.120f, 0.95f, false},
        {"btn_l2",      0.205f, 0.120f, 0.95f, false},
        {"btn_r2",      0.795f, 0.120f, 0.95f, false},
        {"btn_r1",      0.915f, 0.120f, 0.95f, false},

        {"btn_select",  0.405f, 0.080f, 0.85f, false},
        {"btn_menu",    0.500f, 0.080f, 0.90f, false},
        {"btn_start",   0.595f, 0.080f, 0.85f, false},
        {"btn_l3",      0.359f, 0.875f, 1.00f, true},
        {"btn_r3",      0.542f, 0.875f, 1.00f, true},
    };
    touch::SetDefaultOverrides(kRacingLayout, std::size(kRacingLayout));
    touch::EnableSteerArrows();
#endif
}

constexpr app::CompilerColours kMotoGPCompilerColours = {
    .bg        = 0x0B0D12,
    .panel     = 0x161B24,
    .border    = 0xE63946,
    .text      = 0xF1F5F9,
    .dim       = 0x94A3B8,
    .accent    = 0xE63946,
    .accent_hi = 0xFF6B6B,
};

}

const app::GameInfo app::kGame = {
    .title = L"MotoGP 08",
    .short_title = L"MotoGP 08",
    .name = L"MotoGP08",
    .log = "motogp08",
    .settings = "settings.toml",
    .splash = L"splash",
    .missing = L"Put MotoGP 08 disc image (.iso, .chd, .bin/.cue) and SLUS_218.11 in the assets folder.",
    .images = {{"SLUS_218.11", "MotoGP08"}},
    .options = {},
    .load = app::keys::Load,
    .save = app::keys::Save,
    .init = OnGameInit,
    .loaded = motogp::OnGameLoaded,
    .window = nullptr,
    .message = app::menu::HandleMessage,
    .ui = app::menu::Draw,
    .pad = motogp::OnPadTick,
    .rumble = nullptr,
    .compiler_colours = &kMotoGPCompilerColours,
    .widescreen_2d = true,
    .movie_is_background = motogp::IsBackgroundMovie,
    .storage_folder = "MotoGP08",
};
