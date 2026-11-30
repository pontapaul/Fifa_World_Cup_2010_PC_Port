// worldcup2010 - ReXGlue Recompiled Project
//
// Customize your app by overriding virtual hooks from rex::ReXApp.

#pragma once

#include <rex/rex_app.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/ui/window.h>

#if !defined(_WIN32)
#include "game_fonts.h"
#endif

class WorldCup2010App : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(
      rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<WorldCup2010App>(new WorldCup2010App(ctx, "worldcup2010",
        PPCImageConfig));
  }

  void OnPreSetup(rex::RuntimeConfig& config) override {
    if (config.gpu_plugin.empty()) {
      config.gpu_plugin = "xenos";
    }
  }

  void OnConfigurePaths(rex::PathConfig& paths) override {
    const auto default_user_root = rex::filesystem::GetUserFolder() / "worldcup2010";
    if (paths.user_data_root == default_user_root) {
      paths.user_data_root = rex::filesystem::GetUserFolder() / "FIFA World Cup 2010";
    }
    if (paths.game_data_root.empty()) {
      const auto executable_folder = rex::filesystem::GetExecutableFolder();
      for (const auto& candidate : {executable_folder, executable_folder / "GameData",
                                   executable_folder.parent_path() / "GameData",
                                   executable_folder.parent_path()}) {
        std::error_code error;
        if (std::filesystem::is_regular_file(candidate / "default.xex", error)) {
          paths.game_data_root = candidate;
          break;
        }
      }
    }
  }

#if !defined(_WIN32)
  void OnConfigureFonts(ImFontAtlas* atlas) override {
    // The runtime would look for the fonts of another title, and only in the
    // folder of the game_data_root option, which is not needed here (see
    // OnConfigurePaths): its overlays fell back to ImGui's bitmap font.
    game_fonts::Load(atlas, game_data_root());
  }
#endif

  void OnCreateDialogs(rex::ui::ImGuiDrawer*) override {
    window()->SetTitle("2010 FIFA World Cup South Africa PC");
  }

  void OnPostSetup() override {
    rex::cvar::SetFlagByName("gpu_allow_invalid_fetch_constants", "true");
#if !defined(_WIN32)
    // Vulkan host render targets: after composing the frame, replays and
    // cutscenes clear depth with an unclipped 4x MSAA rectangle. Without
    // running that draw's vertex shader on the CPU its extent is unknown, the
    // whole EDRAM counts as touched, ownership of the colour range moves to
    // the clear's render target and the frame that was just composed is lost:
    // the cutscene is presented black.
    if (!rex::cvar::HasNonDefaultValue("execute_unclipped_draw_vs_on_cpu")) {
      rex::cvar::SetFlagByName("execute_unclipped_draw_vs_on_cpu", "true");
    }
#endif
  }
};
