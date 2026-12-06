// The recompiled game code is built on the player's PC, so a release carries none of it: xbe_recomp translates each
// xbe of GameInfo::images to C++, clang compiles that and lld links it into <exe>.dll beside the executables, all from
// the compiler folder. The first start does this behind a progress window. Finished objects are kept, so a closed window
// or a crash loses only the files in progress and the next start carries on.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "app/game_source.h"
#include "core/dev_env.h"
#include "core/input.h"
#include "core/log.h"
#include "hook_exports.h"
#include "image_symbols.h"
#include "kernel/disc.h"
#include "xbe/grid_patch.h"

namespace dispatch {
bool Load(const std::filesystem::path& dll);  // cpu/dispatch.cpp
}

namespace app {

namespace {

namespace fs = std::filesystem;

// an executable and the xbe recompiled into it, from GameInfo::images, with the config that names that xbe
struct Image {
    std::wstring exe;
    std::string xbe;
    fs::path config;
};

// as CMakePresets.json and CMakeLists.txt compile it for build.bat.
// -march=native: this DLL is compiled on the machine that runs it, so the host's instruction set is the
// right target. An install can still move to another PC (an external drive, a new machine, a VM), so the
// stamp and the object cache key carry CpuSignature(): on a different CPU both are stale and the code is
// rebuilt instead of loading instructions this CPU may not have.
constexpr wchar_t kClangFlags[] =
    L"-target x86_64-pc-windows-msvc -fms-extensions -fms-compatibility-version=19.40 -std=c++20 -O2 -march=native "
    L"-fno-strict-aliasing -DNDEBUG -DX86_GAME_CODE -nostdinc -nostdinc++ -w";
constexpr wchar_t kLinkFlags[] = L"/dll /noentry /nodefaultlib /machine:x64 /opt:noicf";
constexpr uint64_t kJobMemory = 512ull << 20;  // a compiler's peak on the biggest file is about half of this
constexpr uint64_t kDiskNeeded = 1ull << 30;    // both images' sources, objects and DLLs, with room to spare

// the window's colours
constexpr COLORREF kBackground = RGB(10, 11, 10);
constexpr COLORREF kText = RGB(227, 232, 219);
constexpr COLORREF kDim = RGB(145, 153, 138);
constexpr COLORREF kBarEmpty = RGB(28, 33, 26);
constexpr COLORREF kBarFull = RGB(145, 158, 130);

enum class Stage { Translating, Compiling, Linking, Ready };

// written by the build thread, read by the window
struct Progress {
    std::atomic<Stage> stage{Stage::Translating};
    std::atomic<uint64_t> bytes_done{0};
    std::atomic<uint64_t> bytes_total{0};
    std::atomic<uint32_t> files_done{0};
    std::atomic<uint32_t> files_total{0};
    std::atomic<uint32_t> first_wave{1};  // files compiled before the time left is worth showing
    std::atomic<int64_t> compile_start{0};  // steady clock ms
    std::atomic<bool> cancel{false};
};

Progress g_progress;
std::wstring g_failure;  // the step that failed, written by the build thread before it ends
HWND g_window = nullptr;
bool g_start = false;  // the player picked Start once the game was ready
bool g_delete_compiler = false;  // ticked on the ready page
uint64_t g_compiler_bytes = 0;
constexpr UINT kBuildDone = WM_APP + 1;

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

fs::path CompilerDir() { return ExeDir() / "compiler"; }

// the config in compiler\config whose [xbe] path is this xbe; an included one has no path
fs::path ConfigFor(const std::string& xbe) {
#ifdef XBE_IMAGE_CONFIG
    // Regional builds can ship configs for two XBEs named default.xbe.
    if (xbe == IMAGE_XBE) return CompilerDir() / "config" / XBE_IMAGE_CONFIG;
#endif
    std::error_code ec;
    for (auto& e : fs::directory_iterator(CompilerDir() / "config", ec)) {
        try {
            toml::table t = toml::parse_file(e.path().u8string());
            if (fs::path(t["xbe"]["path"].value_or(std::string())).filename() == xbe) return e.path();
        } catch (const toml::parse_error&) {
        }
    }
    return {};
}

std::vector<Image> Images() {
    std::vector<Image> images;
    for (auto& [xbe, exe] : kGame.images) {
        std::string name = exe;
        images.push_back({std::wstring(name.begin(), name.end()), xbe, ConfigFor(xbe)});
    }
    return images;
}

fs::path WorkDir(const Image& image) {
    if (auto data = RecompLauncherDataDir(); !data.empty()) return data / "build" / "work" / image.exe;
    return CompilerDir() / "work" / image.exe;
}
fs::path CodeDll(const Image& image) {
    if (auto data = RecompLauncherDataDir(); !data.empty()) return data / "build" / (image.exe + L".dll");
    return ExeFolder() / (image.exe + L".dll");
}
// Beside the DLL, not in the compiler work folder: a release deletes that folder after the first run.
fs::path StampFile(const Image& image) {
    if (auto data = RecompLauncherDataDir(); !data.empty()) return data / "build" / (image.exe + L".dll.stamp");
    return ExeFolder() / (image.exe + L".dll.stamp");
}
std::wstring Quote(const fs::path& path) { return L"\"" + path.wstring() + L"\""; }
fs::path CompileLog() {
#if TCNYC_PAL_EU
    return DataDir() / "logs" / "compile-pal-eu.log";
#elif defined(TCNYC_PAL)
    return DataDir() / "logs" / "compile-pal.log";
#else
    return DataDir() / "logs" / "compile.log";
#endif
}

// keeps the failed step for the message the player sees; false, to return
bool RecordFailure(const std::wstring& what) {
    g_failure = what;
    LOGE("Game code: %ls", what.c_str());
    return false;
}

// an image to build, with what its finished DLL is stamped with
struct Target {
    const Image* image = nullptr;
    std::vector<uint8_t> xbe;
    std::string stamp;
};

bool Sha1File(const fs::path& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::vector<uint8_t> data;
    char buffer[64 * 1024];
    while (f) {
        f.read(buffer, sizeof(buffer));
        data.insert(data.end(), buffer, buffer + f.gcount());
    }
    if (f.bad()) return false;
    out = Sha1(data);
    return true;
}

// The CPU's identity and every feature word -march=native can act on: vendor, family/model/stepping,
// leaves 1, 7.0, 7.1 and 0x80000001, and the register state the OS enables (XCR0: AVX and AVX-512 can
// be off under a VM or by policy). "cpu=" plus a short hash, as a stamp field.
#if defined(__clang__)
__attribute__((target("xsave")))
#endif
std::string CpuSignature() {
    static const std::string signature = [] {
        std::string id;
        const auto add = [&](int leaf, int sub) {
            int r[4] = {};
            __cpuidex(r, leaf, sub);
            if (leaf == 1) r[1] = 0;  // EBX: the APIC ID of whichever core this runs on, not a feature
            for (int v : r) id += std::to_string(uint32_t(v)) + ",";
        };
        int r[4] = {};
        __cpuid(r, 0);
        const int max_leaf = r[0];
        id.append(reinterpret_cast<const char*>(&r[1]), 4);
        id.append(reinterpret_cast<const char*>(&r[3]), 4);
        id.append(reinterpret_cast<const char*>(&r[2]), 4);
        id += ";";
        add(1, 0);
        if (max_leaf >= 7) {
            add(7, 0);
            add(7, 1);
        }
        __cpuid(r, int(0x80000000u));
        if (uint32_t(r[0]) >= 0x80000001u) add(int(0x80000001u), 0);
        __cpuid(r, 1);
        if (r[2] & (1 << 27)) id += "xcr0=" + std::to_string(_xgetbv(0));  // OSXSAVE
        const std::vector<uint8_t> bytes(id.begin(), id.end());
        return "cpu=" + Sha1(bytes).substr(0, 16);
    }();
    return signature;
}

// Stamp format shared with the CMake build (StampGameCode.cmake): host, XBE, image config, DLL hashes. The
// config is part of it because its [functions] entries change the generated code. A DLL this file compiles
// (-march=native) has CpuSignature() between the config and the DLL hash; the CMake build compiles for the
// portable baseline and writes no CPU field.
bool StampFor(const Image& image, const std::vector<uint8_t>& xbe, std::string& stamp) {
    if (!Sha1File(ExeFolder() / (image.exe + L".exe"), stamp)) return false;
    std::string config;
    if (image.config.empty() || !Sha1File(image.config, config)) return false;
    stamp += " " + Sha1(xbe) + " " + config;
    return true;
}

bool Current(const Target& target) {
    std::ifstream f(StampFile(*target.image));
    std::string line;
    if (!std::getline(f, line)) return false;
    const std::string prefix = target.stamp + " ";
    if (line.rfind(prefix, 0) != 0) return false;
    std::string rest = line.substr(prefix.size());
    if (rest.rfind("cpu=", 0) == 0) {
        const size_t space = rest.find(' ');
        if (space == std::string::npos) return false;
        if (rest.compare(0, space, CpuSignature()) != 0) {
            LOGR("Game code: built for another CPU (%s, this one %s), rebuilding", rest.substr(0, space).c_str(),
                 CpuSignature().c_str());
            return false;
        }
        rest.erase(0, space + 1);
    }
    std::string hash;
    return Sha1File(CodeDll(*target.image), hash) && hash == rest;
}

// an image's xbe from the game in assets: the extracted file, else the mounted disc image
bool ReadXbe(const GameFiles& game, const char* name, std::vector<uint8_t>& out) {
    if (std::string_view(name) == IMAGE_XBE) {
        out = game.xbe;
        return true;
    }
    std::ifstream f(game.dir / name, std::ios::binary);
    if (f) {
        constexpr uint64_t kMaxXbeBytes = 64ull << 20;
        std::error_code ec;
        const uintmax_t size = std::filesystem::file_size(game.dir / name, ec);
        if (ec || size > kMaxXbeBytes) return false;
        out.resize(size_t(size));
        return f.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size())).good();
    }
    const kernel::Disc* disc = kernel::MountedDisc();
    return disc && disc->Load(name, out);
}

std::vector<Target> StaleTargets(const GameFiles& game, const std::vector<Image>& images) {
    std::vector<Target> stale;
    for (const Image& image : images) {
        Target target{&image};
        if (!ReadXbe(game, image.xbe.c_str(), target.xbe)) {
            LOGR("Game code: no %s in the game files, %ls is not built", image.xbe.c_str(), image.exe.c_str());
            continue;
        }
        if (!StampFor(image, target.xbe, target.stamp)) {
            RecordFailure(L"Could not read " + std::wstring(image.exe.begin(), image.exe.end()) + L".exe");
            continue;
        }
        if (Current(target)) continue;
        stale.push_back(std::move(target));
    }
    return stale;
}

// a source to compile and the object it makes
struct Job {
    fs::path source;
    fs::path object;
    uint64_t bytes = 0;
};

uint32_t PartitionCount(const Image& image) {
    try {
        toml::table t = toml::parse_file(image.config.u8string());
        return uint32_t(t["xbe"]["partitions"].value_or(int64_t(0)));
    } catch (const toml::parse_error&) {
        return 0;
    }
}

// the newest of what every object of an image is built from besides its own source
fs::file_time_type SharedInputsTime(const Image& image) {
    std::error_code ec;
    fs::file_time_type newest = fs::last_write_time(WorkDir(image) / "x86_recomp_shared.h", ec);
    newest = std::max(newest, fs::last_write_time(CompilerDir() / "clang.exe", ec));
    for (auto& e : fs::recursive_directory_iterator(CompilerDir() / "include", ec))
        newest = std::max(newest, e.last_write_time(ec));
    return newest;
}

std::string Narrow(const wchar_t* text) {
    std::string out;
    for (; *text; ++text) out.push_back(char(*text));
    return out;
}

void KeyField(std::vector<uint8_t>& key, std::string_view field) {
    const uint64_t size = field.size();
    for (int i = 0; i < 8; i++) key.push_back(uint8_t(size >> (i * 8)));
    key.insert(key.end(), field.begin(), field.end());
}

void KeyFile(std::vector<uint8_t>& key, std::string_view name, const fs::path& path) {
    KeyField(key, name);
    std::string hash;
    KeyField(key, Sha1File(path, hash) ? hash : std::string("missing"));
}

// everything outside an object's own source that decides its bytes; false when the include tree cannot be read
bool CacheKey(const Image& image, std::string& out) {
    std::vector<uint8_t> key;
    KeyField(key, "game-code object cache 1");
    KeyField(key, Narrow(kClangFlags));
    KeyField(key, Narrow(kLinkFlags));
    KeyField(key, CpuSignature());  // -march=native objects are only valid on this CPU
    KeyFile(key, "host", ExeFolder() / (image.exe + L".exe"));
    for (const wchar_t* tool : {L"clang.exe", L"lld-link.exe", L"xbe_recomp.exe", L"grid_patch.exe"})
        KeyFile(key, Narrow(tool), CompilerDir() / tool);
    KeyFile(key, "shared", WorkDir(image) / "x86_recomp_shared.h");
    std::vector<std::pair<std::string, fs::path>> headers;
    std::error_code ec;
    const fs::path include = CompilerDir() / "include";
    for (auto it = fs::recursive_directory_iterator(include, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec)) continue;
        headers.emplace_back(it->path().lexically_relative(include).generic_string(), it->path());
    }
    if (ec) return false;
    std::sort(headers.begin(), headers.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    KeyField(key, "headers");
    for (auto& [name, path] : headers) KeyFile(key, name, path);
    out = Sha1(key);
    return true;
}

// a changed key throws away every object built from the old tools, headers or flags
bool RefreshCacheKey(const Image& image, const std::string& key) {
    const fs::path work = WorkDir(image);
    const fs::path file = work / "cache-key";
    std::error_code ec;
    {
        std::ifstream in(file, std::ios::binary);
        std::string old;
        if (in && std::getline(in, old) && old == key) return true;
    }
    std::vector<fs::path> stale;
    for (auto& e : fs::directory_iterator(work, ec)) {
        std::error_code entry_ec;
        if (!e.is_regular_file(entry_ec)) continue;
        const fs::path path = e.path();
        const std::wstring name = path.filename().wstring();
        const bool object = path.extension().wstring() == L".obj";
        const bool temp = name.size() >= 8 && name.compare(name.size() - 8, 8, L".obj.tmp") == 0;
        if (object || temp) stale.push_back(path);
    }
    if (ec) return RecordFailure(L"Could not list " + work.wstring() + L" for stale objects.");
    for (const fs::path& path : stale) {
        fs::remove(path, ec);
        if (ec) return RecordFailure(L"Could not discard the stale object " + path.filename().wstring() + L".");
    }
    fs::path temp = file;
    temp += L".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return RecordFailure(L"Could not write " + temp.wstring() + L".");
        out << key << "\n";
        out.flush();
        if (!out) {
            out.close();
            fs::remove(temp, ec);
            return RecordFailure(L"Could not write " + temp.wstring() + L".");
        }
        out.close();
        if (out.fail()) {
            fs::remove(temp, ec);
            return RecordFailure(L"Could not close " + temp.wstring() + L".");
        }
    }
    fs::rename(temp, file, ec);
    if (ec) {
        fs::remove(temp, ec);
        return RecordFailure(L"Could not save " + file.wstring() + L".");
    }
    return true;
}

// the image's sources whose object is missing or older than what it is built from
bool AddJobs(const Image& image, std::vector<Job>& jobs) {
    fs::path work = WorkDir(image);
    std::string key;
    if (!CacheKey(image, key)) return RecordFailure(L"Could not read the compiler's include headers.");
    if (!RefreshCacheKey(image, key)) return false;
    std::vector<std::string> names{"x86_func_mapping"};
    for (uint32_t i = 0; i < PartitionCount(image); i++) names.push_back("x86_recomp." + std::to_string(i));
    fs::file_time_type shared = SharedInputsTime(image);
    for (const std::string& name : names) {
        Job job{work / (name + ".cpp"), work / (name + ".obj")};
        std::error_code ec;
        job.bytes = fs::file_size(job.source, ec);
        if (ec) job.bytes = 0;
        ec.clear();
        const fs::file_time_type source_time = fs::last_write_time(job.source, ec);
        std::error_code exists_ec;
        const bool source_ok = !ec && fs::exists(job.source, exists_ec) && !exists_ec;
        ec.clear();
        fs::file_time_type built = fs::last_write_time(job.object, ec);
        if (!ec && source_ok && built > shared && built > source_time) continue;
        jobs.push_back(std::move(job));
    }
    return true;
}

// compilers that run at once: one a logical processor, as many as the free memory holds
size_t Slots() {
    MEMORYSTATUSEX mem{sizeof(mem)};
    GlobalMemoryStatusEx(&mem);
    size_t by_memory = size_t(mem.ullAvailPhys / kJobMemory);
    size_t by_cpu = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return std::clamp<size_t>(std::min(by_memory, by_cpu), 1, MAXIMUM_WAIT_OBJECTS);
}

// starts and waits on the build's processes; closing the job, or this process ending, ends them all
class Processes {
public:
    Processes() {
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (!job_) {
            failure_ = L"Could not create the build job object (error " + std::to_wstring(GetLastError()) + L").";
            return;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
        limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limit, sizeof(limit))) {
            failure_ = L"Could not configure the build job object (error " + std::to_wstring(GetLastError()) + L").";
            CloseHandle(job_);
            job_ = nullptr;
            return;
        }
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        DWORD attributes = FILE_ATTRIBUTE_NORMAL;
        log_ = CreateFileW(CompileLog().c_str(), FILE_APPEND_DATA, share, &inherit, CREATE_ALWAYS, attributes, nullptr);
        if (log_ == INVALID_HANDLE_VALUE)
            failure_ = L"Could not open " + CompileLog().wstring() + L" (error " + std::to_wstring(GetLastError()) + L").";
    }
    ~Processes() {
        if (job_) CloseHandle(job_);
        for (HANDLE process : children_) CloseHandle(process);
        if (log_ != INVALID_HANDLE_VALUE) CloseHandle(log_);
    }

    // empty when the job object and compile log are ready
    const std::wstring& Failure() const { return failure_; }

    // null when it did not start; its output goes to logs\compile.log
    HANDLE Start(std::wstring command, const fs::path& dir) {
        if (!job_ || log_ == INVALID_HANDLE_VALUE) {
            LOGE("game code: the build process environment is not ready (%ls)", failure_.c_str());
            return nullptr;
        }
        STARTUPINFOW si{sizeof(si)};
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = log_;
        si.hStdError = log_;
        PROCESS_INFORMATION pi{};
        DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS;
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, flags, nullptr, dir.c_str(), &si, &pi)) {
            LOGE("game code: could not start %ls (%lu)", command.c_str(), GetLastError());
            return nullptr;
        }
        if (!AssignProcessToJobObject(job_, pi.hProcess)) {
            const DWORD error = GetLastError();
            LOGE("game code: could not add %ls to the build job (%lu)", command.c_str(), error);
            Discard(pi);
            return nullptr;
        }
        if (ResumeThread(pi.hThread) == DWORD(-1)) {
            const DWORD error = GetLastError();
            LOGE("game code: could not resume %ls (%lu)", command.c_str(), error);
            Discard(pi);
            return nullptr;
        }
        CloseHandle(pi.hThread);
        children_.push_back(pi.hProcess);
        return pi.hProcess;
    }

    // closes the process; 0 when it exited cleanly
    DWORD ExitCode(HANDLE process) {
        DWORD code = 1;
        if (!GetExitCodeProcess(process, &code)) {
            LOGE("game code: could not read a process exit code (%lu)", GetLastError());
            code = 1;
        }
        // Processes owns every child handle until the build scope ends.
        return code;
    }
    bool Succeeded(HANDLE process) { return ExitCode(process) == 0; }

    // false when cancelled or when waiting fails, which ends every process of the build
    bool WaitAll(std::vector<HANDLE>& processes) {
        while (!processes.empty()) {
            const DWORD wait = WaitForMultipleObjects(DWORD(processes.size()), processes.data(), TRUE, 250);
            if (wait == WAIT_TIMEOUT) {
                if (g_progress.cancel) return Cancel();
                continue;
            }
            if (wait == WAIT_FAILED) {
                const DWORD error = GetLastError();
                LOGE("game code: waiting on the build processes failed (%lu)", error);
                RecordFailure(L"Waiting on the build processes failed (error " + std::to_wstring(error) + L").");
                return Cancel();
            }
            return true;  // WAIT_OBJECT_0: every process has ended
        }
        return true;
    }

    bool Cancel() {
        if (job_ && !TerminateJobObject(job_, 1))
            LOGE("game code: could not end the build processes (%lu)", GetLastError());
        return false;
    }

private:
    static void Discard(PROCESS_INFORMATION& pi) {
        // The child is still suspended, so it has run none of its own cleanup.
        if (TerminateProcess(pi.hProcess, 1))
            WaitForSingleObject(pi.hProcess, INFINITE);
        else
            LOGE("game code: could not terminate a suspended build process (%lu)", GetLastError());
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    std::vector<HANDLE> children_;
    HANDLE job_ = nullptr;
    HANDLE log_ = INVALID_HANDLE_VALUE;
    std::wstring failure_;
};

// xbe_recomp writes each image's C++ into its work folder, the images side by side
bool Translate(std::vector<Target>& targets, Processes& run) {
    std::vector<HANDLE> processes;
    for (Target& target : targets) {
        fs::path work = WorkDir(*target.image);
        fs::path xbe = work / target.image->xbe;
        std::ofstream input(xbe, std::ios::binary);
        input.write(reinterpret_cast<const char*>(target.xbe.data()), target.xbe.size());
        input.close();
        if (!input) return RecordFailure(L"Could not stage " + xbe.filename().wstring() + L" for translation.");
        std::wstring command = Quote(CompilerDir() / "xbe_recomp.exe") + L" " + Quote(target.image->config);
        command += L" " + Quote(xbe) + L" " + Quote(work) + L" --xdk " + Quote(CompilerDir() / "xdk");
        HANDLE process = run.Start(command, work);
        if (!process) return RecordFailure(L"xbe_recomp.exe could not be started.");
        processes.push_back(process);
    }
    if (!run.WaitAll(processes)) return false;
    bool ok = true;
    constexpr DWORD kDllNotFound = 0xC0000135;  // STATUS_DLL_NOT_FOUND, the process never started
    const wchar_t* missing_runtime = L"xbe_recomp.exe needs msvcp140.dll and vcruntime140.dll beside it in the compiler folder. Extract the whole release again, then start the game.";
    for (size_t i = 0; i < processes.size(); i++) {
        DWORD code = run.ExitCode(processes[i]);
        const std::string& xbe = targets[i].image->xbe;
        if (code == kDllNotFound) ok = RecordFailure(missing_runtime);
        else if (code) ok = RecordFailure(L"Translating " + std::wstring(xbe.begin(), xbe.end()) + L" failed.");
    }
    if (ok) {
        for (Target& target : targets) {
            const xbe::GridPatchResult patch =
                xbe::PatchGridSources(WorkDir(*target.image), PartitionCount(*target.image));
            if (!patch.ok()) {
                ok = RecordFailure(L"Applying the city-grid fix failed: " +
                                   std::wstring(patch.error.begin(), patch.error.end()));
                break;
            }
        }
    }
    return ok;
}

std::wstring CompileCommand(const Job& job) {
    fs::path include = CompilerDir() / "include";
    std::wstring command = Quote(CompilerDir() / "clang.exe") + L" " + kClangFlags;
    command += L" -isystem " + Quote(include / "freestanding") + L" -I" + Quote(include) + L" -c ";
    return command + job.source.filename().wstring() + L" -o " + job.object.filename().wstring() + L".tmp";
}

// an object is written beside its final name and moved there once whole
bool FinishJob(const Job& job, HANDLE process, Processes& run) {
    std::wstring name = job.source.parent_path().filename().wstring() + L"\\" + job.source.filename().wstring();
    if (!run.Succeeded(process)) return RecordFailure(L"Compiling " + name + L" failed.");
    fs::path temp = job.object;
    temp += ".tmp";
    std::error_code ec;
    fs::rename(temp, job.object, ec);
    if (ec) return RecordFailure(L"Saving the compiled " + name + L" failed.");
    g_progress.bytes_done += job.bytes;
    g_progress.files_done++;
    return true;
}

// the biggest files first, as many at once as Slots allows
bool Compile(std::vector<Job>& jobs, Processes& run) {
    std::sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) { return a.bytes > b.bytes; });
    size_t slots = Slots();
    LOGR("Game code: compiling %zu files, %zu at a time", jobs.size(), slots);
    for (const Job& job : jobs) g_progress.bytes_total += job.bytes;
    g_progress.files_total = uint32_t(jobs.size());
    g_progress.first_wave = uint32_t(std::min(slots, jobs.size()));
    g_progress.compile_start = NowMs();
    g_progress.stage = Stage::Compiling;

    std::vector<HANDLE> running;
    std::vector<const Job*> running_jobs;
    size_t next = 0;
    while (next < jobs.size() || !running.empty()) {
        for (; running.size() < slots && next < jobs.size(); next++) {
            HANDLE process = run.Start(CompileCommand(jobs[next]), jobs[next].source.parent_path());
            if (!process) {
                RecordFailure(L"clang.exe could not be started.");
                return run.Cancel();
            }
            running.push_back(process);
            running_jobs.push_back(&jobs[next]);
        }
        DWORD wait = WaitForMultipleObjects(DWORD(running.size()), running.data(), FALSE, 250);
        if (g_progress.cancel) return run.Cancel();
        if (wait == WAIT_TIMEOUT) continue;
        size_t done = wait - WAIT_OBJECT_0;
        if (done >= running.size()) {
            RecordFailure(L"Waiting on the compilers failed.");
            return run.Cancel();
        }
        if (!FinishJob(*running_jobs[done], running[done], run)) return run.Cancel();
        running.erase(running.begin() + done);
        running_jobs.erase(running_jobs.begin() + done);
    }
    return true;
}

// lld links the objects against the executable's exports into the DLL, then the stamp says what it was built from
bool Link(const Target& target, Processes& run) {
    const Image& image = *target.image;
    fs::path work = WorkDir(image);
    const fs::path dll = CodeDll(image);
    const fs::path staged = dll.wstring() + L".tmp";
    const fs::path stamp = StampFile(image);
    const fs::path stamp_tmp = stamp.wstring() + L".tmp";
    std::error_code ec;
    fs::create_directories(dll.parent_path(), ec);
    // Never let an interrupted link leave a file the next launch would load.
    fs::remove(staged, ec);
    fs::remove(stamp_tmp, ec);
    std::wstring command = Quote(CompilerDir() / "lld-link.exe") + L" " + kLinkFlags + L" /def:exports.def";
    command += L" /implib:code.lib /out:" + Quote(staged);
    command += L" " + Quote(CompilerDir() / (image.exe + L".lib")) + L" x86_func_mapping.obj";
    for (uint32_t i = 0; i < PartitionCount(image); i++) command += L" x86_recomp." + std::to_wstring(i) + L".obj";
    std::wstring name = dll.filename().wstring();
    std::vector<HANDLE> process{run.Start(command, work)};
    if (!process[0]) return RecordFailure(L"lld-link.exe could not be started.");
    if (!run.WaitAll(process)) return false;
    if (!run.Succeeded(process[0])) {
        fs::remove(staged, ec);
        std::wstring hint = L" If the game is already running, close it, then start it again.";
        return RecordFailure(L"Linking " + name + L" failed." + hint);
    }
    if (!fs::exists(staged, ec) || fs::file_size(staged, ec) == 0) {
        fs::remove(staged, ec);
        return RecordFailure(L"Linking " + name + L" produced no file.");
    }
    std::string hash;
    if (!Sha1File(staged, hash)) {
        DeleteFileW(staged.c_str());
        return RecordFailure(L"Could not verify " + name + L" after linking.");
    }
    {
        std::ofstream f(stamp_tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            DeleteFileW(staged.c_str());
            return RecordFailure(L"Could not write the build stamp for " + name + L".");
        }
        f << target.stamp << " " << CpuSignature() << " " << hash << "\n";
        f.flush();
        if (!f) {
            f.close();
            DeleteFileW(stamp_tmp.c_str());
            DeleteFileW(staged.c_str());
            return RecordFailure(L"Could not write the build stamp for " + name + L".");
        }
        f.close();
        if (f.fail()) {
            DeleteFileW(stamp_tmp.c_str());
            DeleteFileW(staged.c_str());
            return RecordFailure(L"Could not close the build stamp for " + name + L".");
        }
    }
    if (!MoveFileExW(staged.c_str(), dll.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD error = GetLastError();
        DeleteFileW(staged.c_str());
        DeleteFileW(stamp_tmp.c_str());
        return RecordFailure(L"Publishing " + name + L" failed (error " + std::to_wstring(error) + L").");
    }
    if (!MoveFileExW(stamp_tmp.c_str(), stamp.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD error = GetLastError();
        DeleteFileW(stamp_tmp.c_str());
        return RecordFailure(L"Publishing the build stamp for " + name + L" failed (error " +
                             std::to_wstring(error) + L").");
    }
    return true;
}

bool Build(std::vector<Target>& targets) {
    Processes run;
    if (!run.Failure().empty()) return RecordFailure(run.Failure());
    if (!Translate(targets, run)) return false;
    std::vector<Job> jobs;
    for (const Target& target : targets)
        if (!AddJobs(*target.image, jobs)) return false;
    if (!Compile(jobs, run)) return false;
    g_progress.stage = Stage::Linking;
    for (const Target& target : targets)
        if (!Link(target, run)) return false;
    return true;
}

// what stops a build before it starts, for the player to fix; empty when nothing does
std::wstring Blocker(const std::vector<Target>& targets) {
    for (const wchar_t* tool : {L"clang.exe", L"lld-link.exe", L"xbe_recomp.exe"}) {
        std::error_code ec;
        if (!fs::exists(CompilerDir() / tool, ec))
            return L"The compiler folder is missing files. Extract the whole release again, then start the game.";
    }
    for (const Target& target : targets) {
        if (target.image->config.empty())
            return L"The compiler folder is missing files. Extract the whole release again, then start the game.";
        std::error_code ec;
        fs::create_directories(WorkDir(*target.image), ec);
        if (ec)
            return L"The game's folder cannot be written to. Move it somewhere you can write to, such as Documents.";
    }
    ULARGE_INTEGER free{};
    if (GetDiskFreeSpaceExW(CompilerDir().c_str(), &free, nullptr, nullptr) && free.QuadPart < kDiskNeeded)
        return L"Preparing the game needs 1 GB of free space on the drive it is on.";
    return {};
}

std::wstring StageText() {
    switch (g_progress.stage.load()) {
        case Stage::Translating:
            return L"Translating the game's code";
        case Stage::Compiling:
            return L"Compiling the game's code, file " +
                   std::to_wstring(std::min(g_progress.files_done + 1, g_progress.files_total.load())) + L" of " +
                   std::to_wstring(g_progress.files_total);
        case Stage::Linking:
            return L"Linking the game's code";
        default:
            return L"Start the game now?";
    }
}

// from the rate the files compiled so far went at, once every compiler has finished one
std::wstring TimeLeftText() {
    if (g_progress.stage != Stage::Compiling) return {};
    uint64_t done = g_progress.bytes_done;
    if (g_progress.files_done < g_progress.first_wave || !done) return L"Working out the time left";
    double elapsed = double(NowMs() - g_progress.compile_start);
    double left = elapsed * double(g_progress.bytes_total - done) / double(done);
    int minutes = int(left / 60000.0 + 0.5);
    if (minutes < 1) return L"Less than a minute left";
    return L"About " + std::to_wstring(minutes) + (minutes == 1 ? L" minute left" : L" minutes left");
}

float Fraction() {
    switch (g_progress.stage.load()) {
        case Stage::Translating:
            return 0.0f;
        case Stage::Compiling:
            return g_progress.bytes_total ? float(g_progress.bytes_done) / float(g_progress.bytes_total) : 0.0f;
        default:
            return 1.0f;
    }
}

void DrawLine(HDC dc, RECT row, const std::wstring& text, COLORREF color, UINT align) {
    SetTextColor(dc, color);
    DrawTextW(dc, text.c_str(), int(text.size()), &row, align | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

void FillBox(HDC dc, const RECT& box, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &box, brush);
    DeleteObject(brush);
}

// top to bottom: a heading, the stage, the bar, then the percentage and time left, or the buttons once ready
struct Layout {
    RECT heading;
    RECT stage;
    RECT bar;
    RECT bottom;
    RECT start;
    RECT exit;
    RECT delete_toggle;
};

Layout Arrange(const RECT& client, int unit) {
    Layout l;
    l.heading = {client.left + unit, client.top + unit, client.right - unit, client.top + unit * 3};
    l.stage = l.heading;
    OffsetRect(&l.stage, 0, unit * 2);
    l.bar = {l.stage.left, l.stage.bottom + unit / 2, l.stage.right, l.stage.bottom + unit / 2 + unit};
    l.bottom = {l.bar.left, l.bar.bottom + unit / 2, l.bar.right, l.bar.bottom + unit / 2 + unit * 2};
    l.exit = {l.bottom.right - unit * 8, l.bottom.top, l.bottom.right, l.bottom.bottom};
    l.start = {l.exit.left - unit * 9, l.bottom.top, l.exit.left - unit, l.bottom.bottom};
    l.delete_toggle = {l.bottom.left, l.bottom.top, l.start.left - unit, l.bottom.bottom};
    return l;
}

// the ready page's buttons, with the controller button that presses each
bool SharedCompiler() {
    std::error_code ec;
#ifdef TCNYC_PAL
    return fs::is_regular_file(ExeDir() / "TrueCrimeNYC.exe", ec);
#else
    return fs::is_regular_file(ExeDir() / kRegionsFolder / "TrueCrimeNYCPAL.exe", ec) ||
           fs::is_regular_file(ExeDir() / kRegionsFolder / "TrueCrimeNYCPALEU.exe", ec);
#endif
}

void PaintChoices(HDC dc, const Layout& l, int unit) {
    FillBox(dc, l.start, kBarFull);
    DrawLine(dc, l.start, L"Start (A)", kBackground, DT_CENTER);
    FillBox(dc, l.exit, kBarEmpty);
    DrawLine(dc, l.exit, L"Exit (B)", kText, DT_CENTER);
    if (SharedCompiler()) return;
    int middle = (l.delete_toggle.top + l.delete_toggle.bottom) / 2;
    RECT box{l.delete_toggle.left, middle - unit / 2, l.delete_toggle.left + unit, middle + unit / 2};
    FillBox(dc, box, kBarEmpty);
    if (g_delete_compiler) InflateRect(&box, -unit / 4, -unit / 4);
    if (g_delete_compiler) FillBox(dc, box, kBarFull);
    RECT label = l.delete_toggle;
    label.left += unit * 3 / 2;
    std::wstring megabytes = std::to_wstring(g_compiler_bytes >> 20);
    DrawLine(dc, label, L"Delete the compiler files, " + megabytes + L" MB (X)", kText, DT_LEFT);
}

void Paint(HDC dc, const RECT& client, int unit) {
    Layout l = Arrange(client, unit);
    bool ready = g_progress.stage == Stage::Ready;
    FillBox(dc, client, kBackground);
    SetBkMode(dc, TRANSPARENT);
    const wchar_t* heading = ready ? L"The game is ready." : L"Preparing the game for this PC. This only happens once.";
    DrawLine(dc, l.heading, heading, kText, DT_LEFT);
    DrawLine(dc, l.stage, StageText(), kDim, DT_LEFT);
    FillBox(dc, l.bar, kBarEmpty);
    RECT filled = l.bar;
    filled.right = l.bar.left + LONG(float(l.bar.right - l.bar.left) * Fraction());
    FillBox(dc, filled, kBarFull);
    if (ready) {
        PaintChoices(dc, l, unit);
        return;
    }
    DrawLine(dc, l.bottom, std::to_wstring(int(Fraction() * 100.0f)) + L"%", kDim, DT_LEFT);
    DrawLine(dc, l.bottom, TimeLeftText(), kDim, DT_RIGHT);
}

int Unit(HWND hwnd) { return MulDiv(10, GetDpiForWindow(hwnd), 96); }

// painted off screen, then copied, so the bar does not flicker
void PaintWindow(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT client;
    GetClientRect(hwnd, &client);
    HDC memory = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, client.right, client.bottom);
    HGDIOBJ old_bitmap = SelectObject(memory, bitmap);
    HGDIOBJ old_font = SelectObject(memory, reinterpret_cast<HFONT>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)));
    Paint(memory, client, Unit(hwnd));
    BitBlt(dc, 0, 0, client.right, client.bottom, memory, 0, 0, SRCCOPY);
    SelectObject(memory, old_font);
    SelectObject(memory, old_bitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
    EndPaint(hwnd, &ps);
}

// what the compiler folder holds, shown beside the delete box
uint64_t CompilerBytes() {
    uint64_t bytes = 0;
    std::error_code ec;
    for (auto& e : fs::recursive_directory_iterator(CompilerDir(), ec))
        if (e.is_regular_file(ec)) bytes += e.file_size(ec);
    return bytes;
}

// the game runs from the DLLs alone; a later release brings the compiler again
void DeleteCompiler() {
    std::error_code ec;
    fs::remove_all(CompilerDir(), ec);
    if (ec) LOGE("Game code: deleting the compiler folder failed: %s", ec.message().c_str());
    else LOGR("Game code: compiler folder deleted");
}

void CloseWindowWith(HWND hwnd, bool start) {
    g_start = start;
    if (g_progress.stage == Stage::Ready && g_delete_compiler && !SharedCompiler()) DeleteCompiler();
    DeleteObject(reinterpret_cast<HFONT>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)));
    DestroyWindow(hwnd);
}

// once ready: Start or Enter starts the game, Exit, Escape or the close button leaves, Space ticks the delete box
void OnClick(HWND hwnd, LPARAM lp) {
    if (g_progress.stage != Stage::Ready) return;
    RECT client;
    GetClientRect(hwnd, &client);
    Layout l = Arrange(client, Unit(hwnd));
    POINT at{short(LOWORD(lp)), short(HIWORD(lp))};
    if (PtInRect(&l.start, at)) CloseWindowWith(hwnd, true);
    else if (PtInRect(&l.exit, at)) CloseWindowWith(hwnd, false);
    else if (PtInRect(&l.delete_toggle, at)) g_delete_compiler = !g_delete_compiler;
}

// a controller's A starts, B leaves and X ticks the delete box, once ready; on the press, not the hold
void PollController(HWND hwnd) {
    static uint16_t held = 0;
    uint16_t now = input::HeldOnAnyController();
    uint16_t pressed = now & ~held;
    held = now;
    if (g_progress.stage != Stage::Ready) return;
    if (pressed & XINPUT_GAMEPAD_X) g_delete_compiler = !g_delete_compiler;
    if (pressed & XINPUT_GAMEPAD_A) CloseWindowWith(hwnd, true);
    else if (pressed & XINPUT_GAMEPAD_B) CloseWindowWith(hwnd, false);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    bool ready = g_progress.stage == Stage::Ready;
    switch (msg) {
        case WM_PAINT:
            PaintWindow(hwnd);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
            InvalidateRect(hwnd, nullptr, FALSE);
            PollController(hwnd);
            return 0;
        case WM_LBUTTONUP:
            OnClick(hwnd, lp);
            return 0;
        case WM_KEYDOWN:
            if (ready && wp == VK_SPACE) g_delete_compiler = !g_delete_compiler;
            if (ready && (wp == VK_RETURN || wp == VK_ESCAPE)) CloseWindowWith(hwnd, wp == VK_RETURN);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CLOSE: {
            if (ready) {
                CloseWindowWith(hwnd, false);
                return 0;
            }
            const wchar_t* question = L"Stop preparing the game? What is done so far is kept, and the next start carries on.";
            if (MessageBoxW(hwnd, question, kGame.title, MB_YESNO | MB_ICONQUESTION) == IDYES) g_progress.cancel = true;
            return 0;
        }
        case kBuildDone:
            if (!wp) {
                CloseWindowWith(hwnd, false);  // failed or stopped; ready stays up for the player's pick
                return 0;
            }
            g_compiler_bytes = CompilerBytes();
#if TCNYC_DEV_TOOLS
            // XBE_DEV_SKIP_LAUNCHER has no launcher and nobody watching the window: go straight in
            if (DevEnv("XBE_DEV_SKIP_LAUNCHER")) {
                CloseWindowWith(hwnd, true);
                return 0;
            }
#endif
            FlashWindow(hwnd, TRUE);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// centred on the primary monitor, sized for its DPI, in the message font
HWND OpenWindow() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    std::wstring class_name = std::wstring(kGame.name) + L"GameCode";
    wc.lpszClassName = class_name.c_str();
    RegisterClassExW(&wc);
    UINT dpi = GetDpiForSystem();
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r{0, 0, MulDiv(520, dpi, 96), MulDiv(130, dpi, 96)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
    int w = r.right - r.left;
    int h = r.bottom - r.top;
    int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, kGame.title, style, x, y, w, h, nullptr, nullptr, inst, nullptr);
    NONCLIENTMETRICSW metrics{sizeof(metrics)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, dpi);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, LONG_PTR(CreateFontIndirectW(&metrics.lfMessageFont)));
    SetTimer(hwnd, 1, 50, nullptr);  // the controller is read with each repaint
    ShowWindow(hwnd, SW_SHOW);
    return hwnd;
}

// the last lines of logs\compile.log, where a compiler's error is
std::wstring CompileLogTail() {
    constexpr size_t kTailBytes = 1500;
    std::ifstream f(CompileLog(), std::ios::binary | std::ios::ate);
    if (!f) return {};
    std::streamoff size = f.tellg();
    std::streamoff start = size > std::streamoff(kTailBytes) ? size - std::streamoff(kTailBytes) : 0;
    std::string tail(size_t(size - start), '\0');
    f.seekg(start);
    f.read(tail.data(), std::streamsize(tail.size()));
    if (start) tail.erase(0, tail.find('\n') + 1);  // from a whole line
    int length = MultiByteToWideChar(CP_UTF8, 0, tail.data(), int(tail.size()), nullptr, 0);
    std::wstring text(size_t(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, tail.data(), int(tail.size()), text.data(), length);
    return text;
}

void ShowFailure() {
    std::wstring text = L"Preparing the game failed. " + g_failure;
    if (std::wstring tail = CompileLogTail(); !tail.empty()) text += L"\n\nThe last lines of the log:\n\n" + tail;
    text += L"\n\nThe full details are in " + CompileLog().filename().wstring() + L" in logs.";
    MessageBoxW(nullptr, text.c_str(), kGame.title, MB_ICONERROR);
}

// the build on its own thread, the window on this one; false when it failed, the player stopped it, or chose Exit
bool BuildWithWindow(std::vector<Target>& targets) {
    if (std::wstring blocker = Blocker(targets); !blocker.empty()) {
        MessageBoxW(nullptr, blocker.c_str(), kGame.title, MB_ICONERROR);
        return false;
    }
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);  // no sleep while it works
    input::Init();
    g_window = OpenWindow();
    bool ok = false;
    std::thread worker([&] {
        ok = Build(targets);
        if (ok) g_progress.stage = Stage::Ready;
        PostMessageW(g_window, kBuildDone, ok, 0);
    });
    MSG msg;
    while (IsWindow(g_window) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    worker.join();
    SetThreadExecutionState(ES_CONTINUOUS);
    if (!ok && !g_progress.cancel) ShowFailure();
    return ok && g_start;
}

}  // namespace

bool PrepareGameCode(const GameFiles& game) {
    // one build at a time: a second copy of the game started meanwhile waits for it, then finds the DLL current
    std::wstring mutex_name = std::wstring(kGame.name) + L"-GameCode";
    HANDLE lock = CreateMutexW(nullptr, FALSE, mutex_name.c_str());
    const DWORD wait = lock ? WaitForSingleObject(lock, INFINITE) : WAIT_FAILED;
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        if (lock) CloseHandle(lock);
        MessageBoxW(nullptr, L"Could not acquire the game-code build lock.", kGame.title, MB_ICONERROR);
        return false;
    }
    std::vector<Image> images = Images();
    std::vector<Target> stale = StaleTargets(game, images);
    if (!g_failure.empty()) {
        ShowFailure();
        ReleaseMutex(lock);
        CloseHandle(lock);
        return false;
    }
    for (const Target& target : stale) LOGR("Game code: building %ls.dll", target.image->exe.c_str());
    bool built = stale.empty() || BuildWithWindow(stale);
    bool loaded = false;
    if (built) {
        for (const Image& image : images) {
            if (image.xbe != IMAGE_XBE) continue;
            Target target{&image};
            if (StampFor(image, game.xbe, target.stamp) && Current(target)) loaded = dispatch::Load(CodeDll(image));
            break;
        }
    }
    ReleaseMutex(lock);
    CloseHandle(lock);
    if (!built || loaded) return loaded;
    MessageBoxW(nullptr, L"The game's code could not be loaded, see the log in the logs folder.", kGame.title,
                MB_ICONERROR);
    return false;
}

namespace {

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void WriteStdHandle(DWORD which, const std::string& text) {
    HANDLE h = GetStdHandle(which);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, text.data(), DWORD(text.size()), &written, nullptr);
}

void EmitProgress(double fraction, const std::string& label) {
    if (fraction < 0.0) fraction = 0.0;
    if (fraction > 1.0) fraction = 1.0;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "progress %.3f %s\n", fraction, label.c_str());
    WriteStdHandle(STD_OUTPUT_HANDLE, buf);
}

void CleanLeftoverTemps(const std::vector<Target>& targets) {
    std::error_code ec;
    for (const Target& target : targets) {
        const fs::path work = WorkDir(*target.image);
        if (fs::is_directory(work, ec)) {
            for (fs::directory_iterator it(work, ec), end; !ec && it != end; it.increment(ec)) {
                if (it->path().extension() == ".tmp") fs::remove(it->path(), ec);
            }
        }
        const fs::path dll = CodeDll(*target.image);
        fs::remove(dll.wstring() + L".tmp", ec);
        fs::remove(StampFile(*target.image).wstring() + L".tmp", ec);
    }
}

}  // namespace

bool PrepareGameCodeHeadless(const GameFiles& game, std::string* error) {
    std::wstring mutex_name = std::wstring(kGame.name) + L"-GameCode";
    HANDLE lock = CreateMutexW(nullptr, FALSE, mutex_name.c_str());
    const DWORD wait = lock ? WaitForSingleObject(lock, INFINITE) : WAIT_FAILED;
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        if (lock) CloseHandle(lock);
        const std::string msg = "Could not acquire the game-code build lock.";
        if (error) *error = msg;
        WriteStdHandle(STD_ERROR_HANDLE, msg + "\n");
        return false;
    }

    g_failure.clear();
    g_progress.stage = Stage::Translating;
    g_progress.bytes_done = 0;
    g_progress.bytes_total = 0;
    g_progress.files_done = 0;
    g_progress.files_total = 0;
    g_progress.cancel = false;

    std::vector<Image> images = Images();
    std::vector<Target> stale = StaleTargets(game, images);
    if (!g_failure.empty()) {
        const std::string msg = "Preparing the game failed: " + WideToUtf8(g_failure);
        if (error) *error = msg;
        WriteStdHandle(STD_ERROR_HANDLE, msg + "\n");
        ReleaseMutex(lock);
        CloseHandle(lock);
        return false;
    }

    if (stale.empty()) {
        if (!WritePreparedMarker()) {
            const std::string msg = "Preparing the game failed: could not write the prepared marker.";
            if (error) *error = msg;
            WriteStdHandle(STD_ERROR_HANDLE, msg + "\n");
            ReleaseMutex(lock);
            CloseHandle(lock);
            return false;
        }
        EmitProgress(1.0, "Already built");
        ReleaseMutex(lock);
        CloseHandle(lock);
        return true;
    }

    if (std::wstring blocker = Blocker(stale); !blocker.empty()) {
        const std::string msg = WideToUtf8(blocker);
        if (error) *error = msg;
        WriteStdHandle(STD_ERROR_HANDLE, msg + "\n");
        ReleaseMutex(lock);
        CloseHandle(lock);
        return false;
    }

    CleanLeftoverTemps(stale);
    for (const Target& target : stale) LOGR("Game code (headless): building %ls.dll", target.image->exe.c_str());

    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    EmitProgress(0.02, "Translating Xbox executable");
    std::atomic<bool> done{false};
    bool ok = false;
    std::thread worker([&] {
        ok = Build(stale);
        done = true;
    });

    int last_permille = 20;
    Stage last_stage = Stage::Translating;
    uint64_t last_emit_ms = NowMs();
    while (!done.load()) {
        Sleep(250);
        const Stage stage = g_progress.stage.load();
        double frac = 0.05;
        std::string label = "Translating Xbox executable";
        if (stage == Stage::Compiling) {
            const uint64_t total = g_progress.bytes_total.load();
            const uint64_t completed = g_progress.bytes_done.load();
            const double ratio = total ? double(completed) / double(total) : 0.0;
            frac = 0.10 + 0.80 * std::clamp(ratio, 0.0, 1.0);
            char buf[96];
            std::snprintf(buf, sizeof(buf), "Compiling game code (%u/%u)",
                          g_progress.files_done.load(), g_progress.files_total.load());
            label = buf;
        } else if (stage == Stage::Linking) {
            frac = 0.95;
            label = "Linking game code";
        }
        const int permille = int(frac * 1000.0);
        const uint64_t now = NowMs();
        if (stage != last_stage || permille != last_permille || now - last_emit_ms >= 30000) {
            EmitProgress(frac, label);
            last_stage = stage;
            last_permille = permille;
            last_emit_ms = now;
        }
    }
    worker.join();
    SetThreadExecutionState(ES_CONTINUOUS);

    bool verified = false;
    if (ok) {
        for (const Image& image : images) {
            if (image.xbe != IMAGE_XBE) continue;
            Target target{&image};
            verified = StampFor(image, game.xbe, target.stamp) && Current(target);
            break;
        }
    }

    ReleaseMutex(lock);
    CloseHandle(lock);

    if (!ok || !verified) {
        std::string msg = "Preparing the game failed.";
        if (!g_failure.empty()) msg += " " + WideToUtf8(g_failure);
        if (std::wstring tail = CompileLogTail(); !tail.empty())
            WriteStdHandle(STD_ERROR_HANDLE, WideToUtf8(tail) + "\n");
        WriteStdHandle(STD_ERROR_HANDLE, msg + "\n");
        if (error) *error = msg;
        return false;
    }

    if (!WritePreparedMarker()) {
        const std::string msg = "Preparing the game failed: could not write the prepared marker.";
        if (error) *error = msg;
        WriteStdHandle(STD_ERROR_HANDLE, msg + "\n");
        return false;
    }
    EmitProgress(1.0, "Ready");
    return true;
}

}  // namespace app
