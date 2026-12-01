// Prompt token glyph lookup: separates stick clicks ($INPUT_CROUCH$,
// $INPUT_PRECISION_AIM$) from stick movement ($INPUT_LSTICK$, $INPUT_RSTICK$)
// when keyboard & mouse prompts are active.
//
// In the original Xbox executable, sub_000AE0D0 maps:
//   - mask 0x40 (LS click / $INPUT_CROUCH$)       -> 0xAB (same glyph as $INPUT_LSTICK$ / WASD)
//   - mask 0x80 (RS click / $INPUT_PRECISION_AIM$) -> 0x90 (same glyph as $INPUT_RSTICK$ / mouse)
// On keyboard & mouse, $INPUT_LSTICK$ stays on 0xAB (WASD) and $INPUT_RSTICK$
// stays on 0x90 (mouse), while:
//   - mask 0x40 returns glyph 0x9B at (53, 279), where prompt_glyphs.cpp draws
//     the bound Left Stick Click key (default C).
//   - mask 0x80 returns the bound Right Stick Click key label (default SHF)
//     in the same white text color escape so it always tracks rebinds.
#include "game/game_addresses.h"
#include "core/input.h"
#include "cpu/x86_context.h"
#include "cpu/x86_ops.h"
#include "kernel/memory.h"

#include <cstdio>
#include <cstring>

namespace {

uint32_t g_ls_click_glyph_va = 0;
uint32_t g_rs_click_glyph_va = 0;

uint32_t LsClickGlyphString(uint8_t* base) {
    if (!g_ls_click_glyph_va) {
        const uint32_t va = mem::AllocSystem(16);
        if (va) {
            constexpr uint8_t kGlyph[7] = {0x01, 0x80, 0x80, 0x80, 0x9B, 0x15, 0x00};
            std::memcpy(base + va, kGlyph, sizeof(kGlyph));
            g_ls_click_glyph_va = va;
        }
    }
    return g_ls_click_glyph_va;
}

uint32_t RsClickGlyphString(uint8_t* base) {
    if (!g_rs_click_glyph_va) g_rs_click_glyph_va = mem::AllocSystem(16);
    if (!g_rs_click_glyph_va) return 0;
    char label[8] = {};
    input::PromptLabel(input::PadInput::RS, false, label);
    char buf[16] = {};
    const int n = std::snprintf(buf, sizeof(buf), "\x01\x80\x80\x80%.4s\x15", label[0] ? label : "-");
    if (n <= 0 || size_t(n) >= sizeof(buf)) return 0;
    std::memcpy(base + g_rs_click_glyph_va, buf, size_t(n) + 1);
    return g_rs_click_glyph_va;
}

}  // namespace

X86_EXTERN_FUNC(__imp__sub_000AE0D0);
X86_FUNC(sub_000AE0D0) {
    const uint32_t mask = X86_MEM32(ctx.esp + 4u);
    if (input::KeyboardMouseActive()) {
        if (mask == 0x40u) {
            if (const uint32_t va = LsClickGlyphString(base)) {
                ctx.eax = va;
                ctx.esp += 4;
                return;
            }
        } else if (mask == 0x80u) {
            if (const uint32_t va = RsClickGlyphString(base)) {
                ctx.eax = va;
                ctx.esp += 4;
                return;
            }
        }
    }
    __imp__sub_000AE0D0(ctx, base);
}
