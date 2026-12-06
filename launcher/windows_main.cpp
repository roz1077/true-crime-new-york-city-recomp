#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include "core/dev_env.h"
#include <shellapi.h>

#include <cstdlib>
#include <cwchar>
#include <string>
#include <string_view>
#include <utility>

#include "app/app.h"
#include "core/log.h"
#include "launcher.h"
#include "updater.h"

extern "C" int WINAPI RecompMain(HINSTANCE, HINSTANCE, PWSTR, int);

namespace {

void WriteStdOut(std::string_view text) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, text.data(), DWORD(text.size()), &written, nullptr);
}

const char* RegionName(app::GameRegion region) {
    switch (region) {
    case app::GameRegion::Ntsc: return "US NTSC";
    case app::GameRegion::Pal: return "European PAL";
    case app::GameRegion::PalEu: return "European PAL (other)";
    default: return "unknown";
    }
}

std::string Utf8(const std::filesystem::path& path) {
    const auto bytes = path.u8string();
    return {bytes.begin(), bytes.end()};
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hinstance, HINSTANCE previous, PWSTR args, int show) {
    // Install the crash filter before the launcher runs too. A fault while the
    // launcher closes its window then leaves a dump instead of a silent exit.
    app::InstallCrashHandler();

    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::string update_argument;
    if (argc > 1) {
        const std::wstring_view first(argv[1]);
        if (first.starts_with(L"--apply-update=") || first.starts_with(L"--recover-update="))
            update_argument.assign(first.begin(), first.end());
    }
    const bool under_recomplauncher = app::UnderRecompLauncher();
    launcher::LogLine("launcher: start v%s (%d arguments%s)", launcher::Updater::Current(),
                      argc > 0 ? argc - 1 : 0, under_recomplauncher ? ", RecompLauncher" : "");
    if (!under_recomplauncher) {
        if (const auto handled = launcher::Updater::HandleStartup(update_argument)) {
            launcher::LogLine("launcher: update handling returned %d", *handled);
            if (argv) LocalFree(argv);
            return *handled;
        }
    }
    bool skip = false;
    bool prepare = false;
    int instance = 0;
    app::GameSource source;
#if TCNYC_DEV_TOOLS
    skip = DevWEnv(L"XBE_DEV_SKIP_LAUNCHER") != nullptr;
#endif
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--game-source" && i + 1 < argc) source.path = argv[++i];
        else if (arg.starts_with(L"--game-source=")) source.path = std::wstring(arg.substr(14));
        else if (arg == L"--instance" && i + 1 < argc) instance = _wtoi(argv[++i]);
        else if (arg == L"--prepare") prepare = true;
        else if (arg == L"--skip-launcher" || arg == L"--relaunched") skip = true;
    }
    if (argv) LocalFree(argv);
    launcher::LogLine("launcher: skip=%d prepare=%d instance=%d source=%s", skip ? 1 : 0, prepare ? 1 : 0, instance,
                      source.path.empty() ? "(local assets)" : Utf8(source.path).c_str());

    if (prepare) {
        logx::Init(app::DataDir() / "logs", app::kGame.log, false);
        const auto detected = app::DetectGameSource(source.path);
        if (detected.region == app::GameRegion::Unknown) {
            WriteStdOut("wrong-input game This is not a supported True Crime: New York City Xbox disc image or folder.\n");
            logx::Flush();
            return 1;
        }
        source = detected;
#ifndef TCNYC_PAL
        if (app::IsPal(source.region)) {
            launcher::LogLine("prepare: %s disc, starting the region executable", RegionName(source.region));
            logx::Flush();
            return launcher::LaunchPal(source, /*prepare=*/true) ? launcher::WaitForGame() : 1;
        }
#endif
        app::GameFiles game;
        std::string game_error;
        if (!app::FindGame(game, &game_error, source.path)) {
            WriteStdOut("wrong-input game " + (game_error.empty() ? std::string("Unsupported Xbox disc image or folder.") : game_error) + "\n");
            logx::Flush();
            return 1;
        }
        std::string build_error;
        const bool ok = app::PrepareGameCodeHeadless(game, &build_error);
        logx::Flush();
        return ok ? 0 : 1;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (!skip) {
        if (source.path.empty()) {
            launcher::LogLine("launcher: opening the launcher window");
            if (!launcher::Run(source)) {
                launcher::LogLine("launcher: closed without starting the game");
                return 0;
            }
            // HIT THE STREETS already started the game in its own process, before
            // the launcher began shutting SDL down. Stay until it exits, so Steam
            // and other wrappers that track this process see the game running.
            launcher::LogLine("launcher: window closed after starting the game");
            return launcher::WaitForGame();
        }
        // A source on the command line: no launcher window. Keep running in this
        // process so wrappers such as RecompLauncher see the game's own process.
        launcher::LogLine("launcher: no window (game source on the command line)");
    }

    // A game process: started with --skip-launcher (or by the updater). Run in-process.
#ifndef TCNYC_PAL
    if (source.region == app::GameRegion::Unknown) {
        const auto detected = app::DetectGameSource(source.path);
        if (detected.region != app::GameRegion::Unknown) source = detected;
    }
    if (app::IsPal(source.region)) {
        launcher::LogLine("handoff: %s disc, starting the region executable", RegionName(source.region));
        return launcher::LaunchPal(source, false, app::Instance()) ? launcher::WaitForGame() : 1;
    }
#endif
    std::shared_ptr<void> game_files;
    if (!under_recomplauncher) {
        launcher::LogLine("handoff: holding the game files");
        game_files = launcher::Updater::HoldGameFiles();
        if (!game_files) {
            launcher::LogLine("handoff: the game files are unavailable");
            return 1;
        }
    }
    launcher::LogLine("handoff: entering the game main (%s)", RegionName(source.region));
    app::SetStartupGameLocation(std::move(source.path));
    return RecompMain(hinstance, previous, args, show);
}
