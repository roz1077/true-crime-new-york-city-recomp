#pragma once
#include <cstdlib>
#include "core/dev_env.h"
#include <filesystem>

// diagnostics switched on by environment variables, read once
namespace diag {

// XBE_PERF set: perf log lines once a second and the read-backs named
inline bool Perf() {
    static const bool on = DevEnv("XBE_PERF") != nullptr;
    return on;
}

// Developer frame captures default to captures/ under the install root.
// XBE_CAPTURE_DIR can override the destination for scripted runs.
inline const std::filesystem::path& CaptureDir() {
    static const std::filesystem::path dir = [] {
#if defined(TCNYC_DEV_TOOLS) && TCNYC_DEV_TOOLS
#ifdef _WIN32
        const wchar_t* v = DevWEnv(L"XBE_CAPTURE_DIR");
#else
        const char* v = DevEnv("XBE_CAPTURE_DIR");
#endif
        return v && *v ? std::filesystem::path(v) : std::filesystem::path("captures");
#else
        return std::filesystem::path();
#endif
    }();
    return dir;
}

}  // namespace diag
