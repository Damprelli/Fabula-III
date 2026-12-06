// fable_3 - ReXGlue Recompiled Project
//
// Customize your app by overriding virtual hooks from rex::ReXApp.

#pragma once

#include <rex/rex_app.h>
#include <rex/runtime.h>

#include "fable3_globals.h"

class Fable3App : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(
      rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<Fable3App>(new Fable3App(ctx, "fable_3",
        PPCImageConfig));
  }

  // Emulate the Xenos GPU with the D3D12 plugin (rexgpu-xenos.dll next to the
  // exe) unless --gpu_plugin picks another one. Without a plugin the Vd* GPU
  // calls are ignored and the game waits forever for the GPU.
  void OnPreSetup(rex::RuntimeConfig& config) override {
    Fable3RaiseTimerResolution();
    if (config.gpu_plugin.empty()) {
      config.gpu_plugin = "xenos";
    }
  }

  // Override virtual hooks for customization:
  // void OnPostInitLogging() override {}
  // void OnLoadXexImage(std::string& xex_image) override {}
  // void OnPostLoadXexImage() override {}
  void OnPostSetup() override { g_fable3_graphics = runtime()->graphics_system(); }
  // void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {}
  // std::unique_ptr<rex::ui::ImGuiDialog> CreateAchievementsOverlay() override;
  // std::unique_ptr<rex::ui::AchievementNotificationDialog>
  // CreateAchievementNotificationDialog() override;
  // void OnShutdown() override {}
  // void OnConfigurePaths(rex::PathConfig& paths) override {}
};
