#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "gpu/state.h"

// HLSL for the title's shaders and for its fixed function state, per the XDK's definitions of both
namespace gpu {

enum TexKind : uint8_t { kTexNone, kTex2D, kTex3D, kTexCube };

struct TexInfo {
    uint8_t kind = kTexNone;
    uint8_t rect = 0;    // linear texture, coordinates in texels
    uint8_t shadow = 0;  // depth texture: 1 D24, 2 D16
    uint8_t flags = 0;   // kTex* flags; bits 0 and 1 are a backend extension's
};
enum : uint8_t {
    kTexWide = 4,    // an upscaled target shrunk by the pass: each tap averaged over console texels
    kTexTarget = 8,  // a render target, read where the console's pixel offset puts it (DrawConstants::rtshift)
    kTexClipShadow = 16,     // diagnostic: a projected colour shadow contributes nothing outside its map
    kTexUnpremul = 32,       // premultiplied overlay target: unpremultiply rgb by a after sampling
    kTexCarReflect = 64,     // opaque car body reflection map: boost to compensate for low 0.0745 specular
    kTexShadowLitGate = 128, // world wall/terrain shadow receiver: suppress back-projected shadows on unlit surfaces
};

struct PixelKey {
    uint32_t programmable = 0;
    // combiners, straight from D3DPIXELSHADERDEF
    uint32_t count = 0, rgb_in[8] = {}, rgb_out[8] = {}, a_in[8] = {}, a_out[8] = {}, final_abcd = 0, final_efg = 0;
    uint32_t tex_modes = 0, dot_mapping = 0, input_texture = 0, compare_mode = 0;
    // fixed function stages: colorop, arg1, arg2, arg0, alphaop, arg1, arg2, arg0, result
    uint32_t ff[4][9] = {};
    TexInfo tex[4];
    uint32_t alphakill = 0;  // bit per stage
    uint32_t flat = 0, two_sided = 0;
    uint32_t proj = 0;       // fixed function: bit per stage sampled at coordinates divided by w
    uint32_t quad = 0;       // a screen quad: QuadHlsl
    uint32_t alphatest = 0;  // alpha test on: only then may the shader discard, which turns off early depth tests
    uint32_t ao = 0;         // scene AO: 1 scale by 1 - the occlusion at t4, 3 write view distance (prepass)
    uint32_t motion = 0;     // SV_Target1: 1 = previous-frame UV offset, 2 = guest HUD marker, 3 = FSR reactive coverage
    uint32_t int_shadow = 0; // interior projective shadow receiver: N·L gate + host light-space wall depth map at t1
    bool operator==(const PixelKey& o) const;
};

uint64_t Hash(const void* p, size_t n, uint64_t h = 1469598103934665603ull);

PixelKey MakePixelKey(const State& s, const TexInfo tex[4]);

// vertex program microcode to HLSL, regs is the bit mask of v registers the draw supplies
// decode: VertexDecode per register, 4 bits each, for elements the input assembler hands over raw
// prev: also run the program on the previous frame's constants (cp, register b2) for TAA's motion (HAS_PREV)
std::string VertexProgramHlsl(const std::vector<uint32_t>& program, uint16_t regs, uint64_t decode = 0, bool prev = false);
// the program reads c-37, the viewport offset that carries the XDK's half pixel screen space offset
bool ReadsViewportOffset(const std::vector<uint32_t>& program);
// fixed function vertex state a shader is built for
struct FixedKey {
    uint32_t light = 0;    // bit 0 lighting, 1 specular, 2 local viewer, 3 normalize, then D3DMCS 2 bits each from bit 8:
                           // diffuse, specular, ambient, emissive (material when the vertex lacks that colour)
    uint32_t types = 0;    // D3DLIGHTTYPE per light, 2 bits each, 0 off
    uint32_t tex[4] = {};  // per stage: coordinate set, texgen at bit 4, D3DTTFF count at bit 8, projected bit 11, set size at bit 12
};
FixedKey MakeFixedKey(const State& s);
std::string FixedVertexHlsl(uint16_t regs, bool pretransformed, uint64_t decode = 0, const FixedKey& f = {});
std::string InteriorShadowDepthVsHlsl(uint16_t regs, uint64_t decode = 0, bool vulkan = false);
std::string InteriorShadowDepthPsHlsl();
std::string PixelHlsl(const PixelKey& k);
// a screen quad's vertex or pixel shader: texture coordinates as the quad was drawn, before its far edges were pulled out
std::string QuadHlsl(std::string s);
// depth stored reversed (1 at the near clip, 0 at the far one) from DrawConstants::zparams, for a vertex shader
std::string ReversedDepthHlsl(std::string s);
// the geometry shader that draws a point as its console pixel
std::string PointHlsl();
std::string LineHlsl();

// HLSL a backend extension adds; the defaults write the console path
struct ShaderHooks {
    virtual ~ShaderHooks() = default;
    // the cbuffer line for DrawConstants::ext
    virtual std::string Constants() const;
    // float4 shadow(Texture2D<float> t, SamplerComparisonState s, float2 uv, float z, int fmt, float2 px, float2 size)
    virtual std::string Shadow() const;
    // what spreadtap scales a render target's colour by
    virtual std::string ReadScale(const TexInfo&) const { return "1"; }
    // a cube sampled along dir at stage i, empty for a plain sample
    virtual std::string Cube(const TexInfo&, int, const std::string&) const { return {}; }
    // after stage i's fetch
    virtual std::string Fetched(const TexInfo&, int) const { return {}; }
    // outc to the target, after the alpha test
    virtual std::string Output() const;
};
inline const ShaderHooks* g_shader_hooks = nullptr;
inline bool g_reversed_depth = false;  // the renderer stores depth reversed: shadow compares turn r with it
inline bool g_ao_debug_view = false;   // TCNYC_AO_VIEW=1: AO receivers output 1 - occlusion as grey

// the Shadow softness setting (0 off, 1 soft, 2 softer) as DrawConstants::tscale[3]
inline float ShadowSpacing(uint32_t softness) { return softness == 1 ? 1.0f : softness >= 2 ? 1.75f : 0.0f; }

// the constant buffer layout both stages share, register b1
struct DrawConstants {
    float surf[4];      // target width, height, 1 / depth scale, 0
    float fog[4];       // start, end, density, mode
    float fog_color[4];
    float misc[4];      // alpha ref, alpha func, shadow func, specular
    float pc[18][4];    // combiner c0 c1 per stage, then final c0 c1
    float tfactor[4];
    float texsize[4][4];  // width, height, then a uv shift only renderer copies from before rtshift set
    float bump[4][4];   // 00 01 10 11
    float bumpl[4][4];  // scale offset
    float wvp[16];      // fixed function
    float ext[4];       // a backend extension's, declared by ShaderHooks::Constants
    float spread[4][4]; // kTexWide: tap step in uv, taps per axis
    // fixed function, lit in view space
    float wv[16];
    float wvn[16];       // normals: inverse transpose of wv
    float tm[4][16];     // texture transforms
    float mat[5][4];     // material diffuse, ambient, specular, emissive, power
    float amb[4];        // D3DRS_AMBIENT
    float lt[8][7][4];   // per light: diffuse, specular, ambient, position range, direction falloff, attenuation, cos theta/2 phi/2
    float rtshift[4];    // per kTexTarget stage: console pixels its reads move along x and y, negative up and left
    float zparams[4];    // ReversedDepthHlsl: W scale (0 for Z), far W, polygon offset, Z scale
    float zclips[4];     // depth clip planes: near, far in screen z, 1 when on
    float vdef[16][4];   // vertex program inputs no stream feeds: State::vdef
    float tscale[4];     // host pixels per console pixel of the bound target along x and y; z scales screen x
                         // about the centre (2D drawn for 16:9 on a wider frame); w the shadow filter's tap
                         // spacing in shadow map texels, 0 for the console's single compare
    float rtclip[4][4];  // per kTexTarget stage: uv min xy, max zw its reads are held to (RegionClip)
};

}  // namespace gpu
