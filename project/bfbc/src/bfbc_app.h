// bfbc - the app this executable runs.
//
// SDK 0.11 replaced rex::ReXApp with rex::app::App and rex::app::TitleApp
// (docs/site/pages/app/app-lifecycle.md). A title is no longer started as part of the runtime
// setup: TitleApp runs Init, then LaunchTitle, then Run, and the hooks a project used to hang
// work off the runtime setup now hang off the title launch. What each old hook became:
//
//   OnConfigurePaths(rex::PathConfig&)  -> OnConfigure(rex::SettingsRegistry&)
//   OnPostInitLogging()                 -> OnInit()
//   OnPreSetup(rex::RuntimeConfig&)     -> gone: GetRequirements() says what the app needs,
//                                          and TitleApp already requires the Xenos graphics
//                                          family, so there is no gpu_plugin field to set.
//   OnPreLaunchModule()                 -> OnTitleLaunch(rex::kernel::TitleRuntime&),
//                                          which runs after the title is loaded and before the
//                                          first guest instruction.
//   REX_DEFINE_APP(bfbc, BfbcApp::Create) -> REX_TITLE_APP(BfbcApp), in main.cpp.

#pragma once

#include <filesystem>
#include <system_error>

#include <rex/app/title_app.h>
#include <rex/logging/logger.h>
#include <rex/platform/file.h>
#include <rex/result.h>
#include <rex/settings_registry.h>

#include "bfbc_log.h"
#include "bfbc_compat_hooks.h"
#include "bfbc_fault_report.h"

class BfbcApp final : public rex::app::TitleApp {
 public:
  // kPPCImageConfig is the image the codegen wrote: it is declared in
  // generated/default/bfbc_pch.h, which generated/default/bfbc_init.h includes, and main.cpp
  // includes that before this header.
  BfbcApp() : TitleApp("bfbc", kPPCImageConfig) {}

 protected:
  // The earliest hook there is, and still the only supported way to give this game its paths
  // without a command line. It runs after the modules connect and before the config file,
  // environment and command line are applied, so anything set here is a default those layers
  // may still override - which is what the title layer means (docs:app/settings.md,
  // "Precedence"). In 0.10 the path cvars were read from a PathConfig before <exe>/bfbc.toml
  // was loaded, and a path in that file came too late; in 0.11 a path in the file would work,
  // but it would also be the only place to put it, and the game root here is found from the
  // executable, which no config file can do.
  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    // Before anything of ours can write a log line: an unregistered category still logs, but
    // with a warning on every line and no log.categories.bfbc to set.
    REX_TRY_VOID(REX_LOGGER().AddCategories(rex::log::kBfbcLogCategories));

    const std::filesystem::path exe_dir = rex::platform::GetExecutableFolder();

    // The game root is found by walking up from the executable looking for the image this
    // project was decompiled from - a default.xex on disk is the thing actually required, and
    // it keeps working if the build tree moves.
    std::error_code ec;
    std::filesystem::path game_root;
    std::filesystem::path dir = exe_dir;
    // path::parent_path() of a drive root is the root itself, so the loop has to notice that -
    // an earlier version of this test spun forever on C:\ before logging existed (one core busy,
    // 12 MB working set, no window, no log file).
    while (!dir.empty() && game_root.empty()) {
      for (const std::filesystem::path& candidate : {dir, dir / "extracted"}) {
        if (std::filesystem::is_regular_file(candidate / "default.xex", ec)) {
          game_root = candidate;
          break;
        }
      }
      const std::filesystem::path parent = dir.parent_path();
      if (parent == dir) break;  // reached the drive root
      dir = parent;
    }
    if (!game_root.empty()) {
      // TitleApp::LaunchTitle fails when this is empty or not a folder, and says so in a dialog
      // rather than in the log. SetText takes the value as text and the setting parses it, so a
      // path with a space in it is passed the same way as any other.
      REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.game_root",
                                   game_root.string()));
    }

    // Saves and the shader cache stay beside the executable, which is also where the runs that
    // warm the shader cache put them. The 0.11 defaults are <exe>/user and no cache at all, so
    // these have to be set to keep the layout the playtests and the cache-warming runs use.
    // They are app.* settings rather than title.*, and they are read when the systems start,
    // which is after this hook - setting them at the title layer is still the earliest write.
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "app.user_root",
                                 (exe_dir / "userdata").string()));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "app.cache_root",
                                 (exe_dir / "cache").string()));

    return rex::Ok();
  }

  // First hook that runs after the log file exists and the window is up: put fault reporting in
  // place before the title can go wrong. In 0.10 this was OnPostInitLogging; OnInit is the
  // equivalent point in the new lifecycle, and TitleApp launches the title only after Init
  // returns, so the handler is installed before any guest code runs.
  [[nodiscard]] rex::Result<void> OnInit() override {
    bfbc::InstallFaultReporting();
    return rex::Ok();
  }

  // Runs after TitleRuntime::Load and before the guest starts: the title's host-side shims have
  // to be in place before the first guest instruction. A failure here stops the launch and the
  // app reports it, so say what went wrong instead of returning an opaque error.
  [[nodiscard]] rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& /*title*/) override {
    bfbc::InstallCompatHooks();
    return rex::Ok();
  }
};
