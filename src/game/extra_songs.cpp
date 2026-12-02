#include "game_addresses.h"
#include "core/dev_env.h"
// Extra Music Player songs from the custom music folder.
//
// The player's save structure (player+0x1058) has 128 4-byte song slots and the
// original game uses 93 of them (6000..6092), which used to cap extra songs at
// 35. To support up to 128 custom songs without changing the save format:
//   - The song manager (0x3735FC) and player+0x1058 keep only the 93 original
//     songs, untouched.
//   - Custom song ratings live host-side (defaulting to 3 stars).
//   - Switching onto the sixth Music Player tab ("CUSTOM MUSIC", genre 5)
//     snapshots the menu's 128-entry song buffer (menu+0x248), fills it with up
//     to 128 custom songs (tracks 6093..6220), and restores the original entries
//     when leaving the tab or closing the Music Player.
//   - Song/band title getters (0xB0020/0xB0060), track-number lookup (0xB00A0),
//     text lookup (0x260710), and car radio shuffle (0x79A60 -> 0xB00A0) all
//     serve both the 93 original songs and all custom songs seamlessly.

#include "custom_music_decoder.h"

#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"
#include "app/app.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace game {
namespace {

constexpr uint32_t kSongManager = TCNYC_PAL_EU ? 0x00373DCCu : TCNYC_PAL ? 0x373ECCu : 0x3735FCu;
constexpr uint32_t kPlayerPointer = TCNYC_PAL_EU ? 0x003615BCu : TCNYC_PAL ? 0x3616BCu : 0x360E00u;
constexpr uint32_t kRatingWeights = TCNYC_PAL_EU ? 0x00371F40u : TCNYC_PAL ? 0x00372040u : 0x00371770u;

constexpr uint32_t kTabFilterOpenReturn = TC_ADDR(0x000C15AEu);
constexpr uint32_t kRadioPickReturn = TCNYC_PAL_EU ? 0x00079795u : TCNYC_PAL ? 0x00079795u : 0x00079675u;
constexpr uint32_t kMenuSongNameReturn = TCNYC_PAL_EU ? 0x000B888Fu : TCNYC_PAL ? 0x000B89BFu : 0x000B849Fu;
constexpr uint32_t kMenuBandNameReturn = TCNYC_PAL_EU ? 0x000B88DAu : TCNYC_PAL ? 0x000B8A0Au : 0x000B84EAu;
constexpr uint32_t kNowPlayingFind1 = TCNYC_PAL_EU ? 0x000BD540u : TCNYC_PAL ? 0x000BD670u : 0x000BD190u;
constexpr uint32_t kNowPlayingBand = TCNYC_PAL_EU ? 0x000BD565u : TCNYC_PAL ? 0x000BD695u : 0x000BD1B5u;
constexpr uint32_t kNowPlayingFind2 = TCNYC_PAL_EU ? 0x000BD5B0u : TCNYC_PAL ? 0x000BD6E0u : 0x000BD200u;
constexpr uint32_t kNowPlayingSong = TCNYC_PAL_EU ? 0x000BD5D5u : TCNYC_PAL ? 0x000BD705u : 0x000BD225u;
constexpr uint32_t kMenuCloseRatingReturn = TCNYC_PAL_EU ? 0x000C1B1Fu : TCNYC_PAL ? 0x000C1C4Fu : 0x000C1753u;
constexpr uint32_t kMenuCloseOwnedReturn = TCNYC_PAL_EU ? 0x000C1B2Bu : TCNYC_PAL ? 0x000C1C5Bu : 0x000C175Fu;

constexpr uint32_t kFirstTrack = 6000;
constexpr uint32_t kOriginalLastTrack = 6092;
constexpr uint32_t kSongSlots = 128;      // Music Player menu + save table capacity
constexpr uint32_t kOriginalSongs = 93;   // 6000..6092
constexpr uint32_t kLegacyMaxExtras = 35; // Beta 6.1 and older filled slots 93..127
constexpr uint32_t kMaxExtras = kSongSlots;
constexpr uint32_t kTextHashBase = 0xC0570000u;  // name 2i, band 2i+1
constexpr uint32_t kCustomGenre = 5;  // a sixth Music Player tab after the game's five
constexpr uint32_t kMenuEntriesOffset = 0x248;

struct MenuSongEntry {
    uint32_t file_number;
    int32_t rating;
    int32_t genre;
    int32_t price;
    uint32_t owned;
};
static_assert(sizeof(MenuSongEntry) == 0x14, "Music Player song entry size mismatch");

uint8_t R8(uint32_t va) { return *static_cast<uint8_t*>(kernel::HostPtr(va)); }
void W8(uint32_t va, uint8_t v) { *static_cast<uint8_t*>(kernel::HostPtr(va)) = v; }

struct Extra {
    fs::path path;
    std::string name, band;
    uint32_t name_va = 0, band_va = 0;  // guest copies of the text, made on first use
};

std::string Upper(std::string s) {
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string Utf8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

bool IsOriginalTrackName(const std::string& stem) {
    if (stem.empty() || stem.size() > 4 || !std::all_of(stem.begin(), stem.end(), ::isdigit)) return false;
    const unsigned long n = std::strtoul(stem.c_str(), nullptr, 10);
    return n >= kFirstTrack && n <= kOriginalLastTrack;
}

// The game's font is plain ASCII: anything else becomes '?'.
std::string Printable(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = s[i];
        if (c < 0x80) {
            out += c == '_' ? ' ' : char(c);
        } else if ((c & 0xC0) != 0x80) {
            out += '?';
        }
    }
    return out;
}

std::vector<Extra> Scan() {
    std::vector<Extra> extras;
    const fs::path folder = MusicFolder();
    if (folder.empty()) return extras;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& p = it->path();
        const std::string ext = Upper(Utf8(p.extension()));
        if (ext != ".MP3" && ext != ".OGG" && ext != ".WMA" && ext != ".FLAC" && ext != ".WAV") continue;
        if (IsOriginalTrackName(Utf8(p.stem()))) continue;
        std::error_code type_ec;
        if (!fs::is_regular_file(p, type_ec)) continue;
        Extra e;
        e.path = p;
        // "Band - Title" when the file is named that way
        const std::string stem = Printable(Utf8(p.stem()));
        if (const size_t dash = stem.find(" - "); dash != std::string::npos) {
            e.band = stem.substr(0, dash);
            e.name = stem.substr(dash + 3);
        } else {
            e.band = "Custom Music";
            e.name = stem;
        }
        extras.push_back(std::move(e));
    }
    std::sort(extras.begin(), extras.end(), [](const Extra& a, const Extra& b) { return a.path < b.path; });
    if (extras.size() > kMaxExtras) {
        LOGW("radio: %zu extra songs found; the Music Player holds %u, the rest are skipped", extras.size(),
             kMaxExtras);
        extras.resize(kMaxExtras);
    }
    if (!extras.empty()) LOGR("radio: %zu extra songs in the custom music folder", extras.size());
    return extras;
}

// Read once: the song list is built when the game starts.
std::vector<Extra>& Extras() {
    static std::vector<Extra> extras = Scan();
    return extras;
}

std::mutex g_text_lock;
std::atomic<uint32_t> g_added{0};  // extra songs available; read by the streamer thread

std::array<uint8_t, kMaxExtras> InitRatings() {
    std::array<uint8_t, kMaxExtras> r{};
    r.fill(3);
    return r;
}
std::array<uint8_t, kMaxExtras> g_extra_ratings = InitRatings();

uint32_t g_last_tab_menu = 0, g_last_tab = 0;
bool g_on_custom_tab = false;
bool g_saved_orig_valid = false;
uint32_t g_saved_orig_menu = 0;
std::array<MenuSongEntry, kSongSlots> g_saved_orig_entries{};

uint32_t GuestString(const std::string& s) {
    const uint32_t va = mem::AllocSystem(uint32_t(s.size() + 1));
    if (va) std::memcpy(kernel::HostPtr(va), s.c_str(), s.size() + 1);
    return va;
}

void SyncCustomRatingsFromMenu(uint32_t menu) {
    const uint32_t count = g_added.load(std::memory_order_relaxed);
    const auto* entries = static_cast<const MenuSongEntry*>(kernel::HostPtr(menu + kMenuEntriesOffset));
    for (uint32_t i = 0; i < count; ++i) {
        const int32_t rating = entries[i].rating;
        if (rating >= 0 && rating <= 5) g_extra_ratings[i] = uint8_t(rating);
    }
}

void EnterCustomTab(uint32_t menu) {
    auto* entries = static_cast<MenuSongEntry*>(kernel::HostPtr(menu + kMenuEntriesOffset));
    std::memcpy(g_saved_orig_entries.data(), entries, sizeof(g_saved_orig_entries));
    g_saved_orig_menu = menu;
    g_saved_orig_valid = true;

    const uint32_t count = g_added.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < kSongSlots; ++i) {
        if (i < count) {
            entries[i] = {kOriginalLastTrack + 1 + i, int32_t(g_extra_ratings[i]), int32_t(kCustomGenre), 0, 1};
        } else {
            entries[i] = {0xFFFFFFFFu, -1, -1, -1, 0};
        }
    }
}

void LeaveCustomTab(uint32_t menu, bool sync_ratings) {
    if (sync_ratings) SyncCustomRatingsFromMenu(menu);
    if (g_saved_orig_valid && menu == g_saved_orig_menu) {
        std::memcpy(kernel::HostPtr(menu + kMenuEntriesOffset), g_saved_orig_entries.data(),
                    sizeof(g_saved_orig_entries));
    }
    g_saved_orig_valid = false;
    g_on_custom_tab = false;
}

std::mt19937& RadioRng() {
    static std::mt19937 rng(std::random_device{}());
    return rng;
}

// Picks a song across the 93 original songs (in player+0x1058) and all custom
// songs using the game's two-pass rating-weighted shuffle.
// Returns {is_custom, index} or {false, UINT32_MAX} if nothing is enabled.
std::pair<bool, uint32_t> PickRadioSong() {
    const uint32_t player = kernel::R32(kPlayerPointer);
    const uint32_t orig_count = std::min<uint32_t>(kernel::R32(kSongManager + 8), kSongSlots);
    const uint32_t extra_count = g_added.load(std::memory_order_relaxed);

    struct Candidate {
        bool custom;
        uint32_t index;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(orig_count + extra_count);

    auto& rng = RadioRng();
    std::uniform_int_distribution<int32_t> dist100(0, 99);

    auto rating_weight = [](uint8_t rating) -> int32_t {
        if (rating < 1 || rating > 5) return 0;
        return int32_t(kernel::R32(kRatingWeights + uint32_t(rating - 1) * 4));
    };

    for (int pass = 0; pass < 2; ++pass) {
        const bool weighted = (pass == 0);
        candidates.clear();
        if (player) {
            for (uint32_t i = 0; i < orig_count; ++i) {
                const uint32_t slot = player + 0x1058 + i * 4;
                const uint8_t owned = R8(slot + 2);
                const uint8_t rating = R8(slot);
                if (!owned) continue;
                if (weighted) {
                    if (!rating) continue;
                    if (dist100(rng) > rating_weight(rating)) continue;
                }
                candidates.push_back({false, i});
            }
        }
        for (uint32_t i = 0; i < extra_count; ++i) {
            const uint8_t rating = g_extra_ratings[i];
            if (weighted) {
                if (!rating) continue;
                if (dist100(rng) > rating_weight(rating)) continue;
            }
            candidates.push_back({true, i});
        }
        if (!candidates.empty()) break;
    }
    if (candidates.empty()) return {false, UINT32_MAX};
    std::uniform_int_distribution<size_t> pick(0, candidates.size() - 1);
    const Candidate chosen = candidates[pick(rng)];
    return {chosen.custom, chosen.index};
}

bool HasEnabledOriginalSong(uint32_t player) {
    const uint32_t orig_count = std::min<uint32_t>(kernel::R32(kSongManager + 8), kSongSlots);
    for (uint32_t i = 0; i < orig_count; ++i) {
        const uint32_t slot = player + 0x1058 + i * 4;
        if (R8(slot + 2) && R8(slot)) return true;
    }
    return false;
}

bool HasEnabledCustomSong() {
    const uint32_t count = g_added.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; ++i)
        if (g_extra_ratings[i] > 0) return true;
    return false;
}

// Beta 6.1 put up to 35 extra songs in player+0x1058 slots 93..127. Keep the
// ratings those saves recorded (the files are scanned in the same order), then
// clear the slots: 6.2 keeps custom songs host-side, and stale "owned" entries
// would otherwise make the car radio select an index the song manager no
// longer has.
void MigrateLegacyExtraSlots(uint32_t player) {
    if (!player) return;
    const uint32_t count = std::min<uint32_t>(g_added.load(std::memory_order_relaxed), kLegacyMaxExtras);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t slot = player + 0x1058 + (kOriginalSongs + i) * 4;
        const uint8_t rating = R8(slot);
        if (R8(slot + 2) && rating >= 1 && rating <= 5) g_extra_ratings[i] = rating;
    }
    for (uint32_t i = kOriginalSongs; i < kSongSlots; ++i) {
        const uint32_t slot = player + 0x1058 + i * 4;
        if (kernel::R32(slot)) kernel::W32(slot, 0);
    }
}

} // namespace

fs::path MusicFolder() {
    fs::path folder;
    if (const std::string chosen = app::Snapshot().music_folder; !chosen.empty())
        folder = fs::path(reinterpret_cast<const char8_t*>(chosen.c_str()));
#if TCNYC_DEV_TOOLS
#ifdef _WIN32
    else if (const wchar_t* test = DevWEnv(L"TCNYC_TEST_RADIO_FOLDER"))
        folder = test;
#else
    else if (const char* test = DevEnv("TCNYC_TEST_RADIO_FOLDER"))
        folder = test;
#endif
#endif
    // the default: music\ beside the executable, made on first use so it is easy to find
    if (folder.empty()) {
        folder = app::ExeDir() / "music";
        std::error_code ec;
        fs::create_directories(folder, ec);
    }
    if (folder.is_relative()) folder = app::ExeDir() / folder;
    return folder;
}

// Only songs that made it into the custom list are valid tracks.
fs::path ExtraSongPath(uint32_t track) {
    if (track <= kOriginalLastTrack || track - kOriginalLastTrack - 1 >= g_added.load()) return {};
    return Extras()[track - kOriginalLastTrack - 1].path;
}

uint32_t LastMusicTrack() { return kOriginalLastTrack + g_added.load(); }

} // namespace game

// song manager init (this, tag root)
X86_EXTERN_FUNC(__imp__sub_000B89F0);
X86_FUNC(sub_000B89F0) {
    __imp__sub_000B89F0(ctx, base);
    const uint32_t count = uint32_t(std::min<size_t>(game::Extras().size(), game::kMaxExtras));
    game::g_added.store(count, std::memory_order_release);
}

// Music Player list build: resets custom tab state before building the original 93 songs
X86_EXTERN_FUNC(__imp__sub_000B8740);
X86_FUNC(sub_000B8740) {
    game::g_on_custom_tab = false;
    game::g_saved_orig_valid = false;
    game::MigrateLegacyExtraSlots(kernel::R32(game::kPlayerPointer));
    __imp__sub_000B8740(ctx, base);
}

// next song for the car radio: if all original songs are muted but custom songs
// are enabled, temporarily mark one spare slot enabled so the game reaches
// sub_000B00A0 where PickRadioSong() selects across all original + custom songs.
X86_EXTERN_FUNC(__imp__sub_00079A60);
X86_FUNC(sub_00079A60) {
    const uint32_t player = kernel::R32(game::kPlayerPointer);
    game::MigrateLegacyExtraSlots(player);
    const uint32_t spare_slot = player ? player + 0x1058 + game::kOriginalSongs * 4 : 0;
    uint32_t saved_slot = 0;
    bool patched = false;
    if (spare_slot && game::g_added.load(std::memory_order_relaxed) > 0 &&
        !game::HasEnabledOriginalSong(player) && game::HasEnabledCustomSong()) {
        saved_slot = kernel::R32(spare_slot);
        kernel::W32(spare_slot, 0xFF010303u);  // {rating=3, pref=3, owned=1, last_played=0xFF}
        patched = true;
    }
    __imp__sub_00079A60(ctx, base);
    if (patched) kernel::W32(spare_slot, saved_slot);
}

// Music Player tab filter (this): lists owned songs of genre this+0x2C. The
// input handler wraps the tab between 0 and 4 before calling it; a wrap is
// turned into a stop at the custom tab instead.
X86_EXTERN_FUNC(__imp__sub_000AFF30);
X86_FUNC(sub_000AFF30) {
    const uint32_t menu = ctx.ecx;
    uint32_t tab = kernel::R32(menu + 0x2C);
    const bool opening = kernel::R32(ctx.esp) == game::kTabFilterOpenReturn;
    if (opening) {
        game::g_on_custom_tab = false;
        game::g_saved_orig_valid = false;
    }
    if (game::g_added.load(std::memory_order_relaxed) && !opening && menu == game::g_last_tab_menu) {
        const uint32_t last = game::g_last_tab;
        if ((last == 4 && tab == 0) || (last == 0 && tab == 4)) {
            tab = game::kCustomGenre;
            kernel::W32(menu + 0x2C, tab);
        }
    }
    game::g_last_tab_menu = menu;
    game::g_last_tab = tab;

    const bool want_custom = (tab == game::kCustomGenre) && game::g_added.load(std::memory_order_relaxed) > 0;
    if (want_custom && !game::g_on_custom_tab) {
        LOGR("radio: custom music tab opened (%u songs)", game::g_added.load(std::memory_order_relaxed));
        game::EnterCustomTab(menu);
        game::g_on_custom_tab = true;
    } else if (!want_custom && game::g_on_custom_tab) {
        game::LeaveCustomTab(menu, true);
    }
    __imp__sub_000AFF30(ctx, base);
}

// Song name hash getter (this, song_index)
X86_EXTERN_FUNC(__imp__sub_000B0020);
X86_FUNC(sub_000B0020) {
    const uint32_t ret = kernel::R32(ctx.esp);
    const uint32_t count = game::g_added.load(std::memory_order_relaxed);
    if (ret == game::kMenuSongNameReturn && game::g_on_custom_tab) {
        const uint32_t idx = kernel::R32(ctx.esp + 4);
        if (idx < count) {
            ctx.eax = game::kTextHashBase + idx * 2;
            ctx.esp += 8;
            return;
        }
    } else if (ret == game::kNowPlayingSong) {
        const uint32_t track = ctx.ebx;
        if (track > game::kOriginalLastTrack && track - game::kOriginalLastTrack - 1 < count) {
            ctx.eax = game::kTextHashBase + (track - game::kOriginalLastTrack - 1) * 2;
            ctx.esp += 8;
            return;
        }
    }
    __imp__sub_000B0020(ctx, base);
}

// Band name hash getter (this, song_index)
X86_EXTERN_FUNC(__imp__sub_000B0060);
X86_FUNC(sub_000B0060) {
    const uint32_t ret = kernel::R32(ctx.esp);
    const uint32_t count = game::g_added.load(std::memory_order_relaxed);
    if (ret == game::kMenuBandNameReturn && game::g_on_custom_tab) {
        const uint32_t idx = kernel::R32(ctx.esp + 4);
        if (idx < count) {
            ctx.eax = game::kTextHashBase + idx * 2 + 1;
            ctx.esp += 8;
            return;
        }
    } else if (ret == game::kNowPlayingBand) {
        const uint32_t track = ctx.ebx;
        if (track > game::kOriginalLastTrack && track - game::kOriginalLastTrack - 1 < count) {
            ctx.eax = game::kTextHashBase + (track - game::kOriginalLastTrack - 1) * 2 + 1;
            ctx.esp += 8;
            return;
        }
    }
    __imp__sub_000B0060(ctx, base);
}

// FileNumber getter (this, song_index)
X86_EXTERN_FUNC(__imp__sub_000B00A0);
X86_FUNC(sub_000B00A0) {
    const uint32_t ret = kernel::R32(ctx.esp);
    const uint32_t count = game::g_added.load(std::memory_order_relaxed);
    if (count > 0) {
        if (ret == game::kNowPlayingFind1 || ret == game::kNowPlayingFind2) {
            const uint32_t track = ctx.ebx;
            if (track > game::kOriginalLastTrack && track - game::kOriginalLastTrack - 1 < count) {
                ctx.eax = track;
                ctx.esp += 8;
                return;
            }
        } else if (ret == game::kRadioPickReturn) {
            const auto [is_custom, idx] = game::PickRadioSong();
            if (is_custom) {
                ctx.eax = game::kOriginalLastTrack + 1 + idx;
                ctx.esp += 8;
                return;
            }
            if (idx != UINT32_MAX) {
                kernel::W32(ctx.esp + 4, idx);
                __imp__sub_000B00A0(ctx, base);
                return;
            }
        }
    }
    __imp__sub_000B00A0(ctx, base);
}

// Music Player close writeback: save custom ratings host-side and write back the
// snapshotted original songs' ratings/owned flags to player+0x1058.
X86_EXTERN_FUNC(__imp__sub_000B0160);
X86_FUNC(sub_000B0160) {
    if (game::g_on_custom_tab && kernel::R32(ctx.esp) == game::kMenuCloseRatingReturn) {
        const uint32_t idx = kernel::R32(ctx.esp + 4);
        const uint32_t rating = kernel::R32(ctx.esp + 8);
        if (idx < game::g_added.load(std::memory_order_relaxed) && rating <= 5)
            game::g_extra_ratings[idx] = uint8_t(rating);
        if (game::g_saved_orig_valid && idx < game::kOriginalSongs) {
            kernel::W32(ctx.esp + 8, uint32_t(game::g_saved_orig_entries[idx].rating));
            __imp__sub_000B0160(ctx, base);
            return;
        }
        ctx.esp += 12;
        return;
    }
    __imp__sub_000B0160(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_000B0190);
X86_FUNC(sub_000B0190) {
    if (game::g_on_custom_tab && kernel::R32(ctx.esp) == game::kMenuCloseOwnedReturn) {
        const uint32_t idx = kernel::R32(ctx.esp + 4);
        const bool last = (idx == game::kSongSlots - 1);
        if (game::g_saved_orig_valid && idx < game::kOriginalSongs) {
            kernel::W32(ctx.esp + 8, game::g_saved_orig_entries[idx].owned & 0xFFu);
            __imp__sub_000B0190(ctx, base);
        } else {
            ctx.esp += 12;
        }
        if (last) game::LeaveCustomTab(game::g_saved_orig_menu, false);
        return;
    }
    __imp__sub_000B0190(ctx, base);
}

// text lookup (this, hash, bool* found)
X86_EXTERN_FUNC(__imp__sub_00260710);
X86_FUNC(sub_00260710) {
    const uint32_t hash = kernel::R32(ctx.esp + 4);
    // The tab label is the text for table[tab] at 0x2E6EEC (five hashes). On the
    // custom tab the read lands on the float 1.0 stored after the table.
    if (hash == 0x3F800000u && game::g_on_custom_tab) {
        static uint32_t label = game::GuestString("CUSTOM MUSIC");
        if (const uint32_t found = kernel::R32(ctx.esp + 8)) game::W8(found, label != 0);
        ctx.eax = label;
        ctx.esp += 12;
        return;
    }
    const uint32_t index = (hash - game::kTextHashBase) / 2;
    if (hash - game::kTextHashBase >= game::kMaxExtras * 2 || index >= game::g_added.load(std::memory_order_relaxed)) {
        __imp__sub_00260710(ctx, base);
        return;
    }
    game::Extra& e = game::Extras()[index];
    uint32_t va;
    {
        std::lock_guard<std::mutex> lock(game::g_text_lock);
        uint32_t& slot = hash & 1 ? e.band_va : e.name_va;
        if (!slot) slot = game::GuestString(hash & 1 ? e.band : e.name);
        va = slot;
    }
    if (const uint32_t found = kernel::R32(ctx.esp + 8)) game::W8(found, va != 0);
    ctx.eax = va;
    ctx.esp += 12;
}
