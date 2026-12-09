// MGPU Bridge - R440 the vectors validated against the game's own pair of frames, and the wave. See mv_validate.hpp
// for what it is for and the contract it keeps; the equations are section 7 of LINEAR_ALGORITHMIC_RENDERING_LEDGER
// ((7) the test per texel, (8) the wave, (9) the landing). The compute-pass plumbing follows lar_calib.cpp (R427),
// which ran on the CI build of 2026-12-06 on the same textures at the same point of the stream.
//
// In this file, in order: the two kernels; the module's state; the key reader and the D3D12 helpers; the build;
// arm; pre (the test, before the passes); post (the neural side, after the last pass); collect (the counters into
// the wave, the file, the lines, the landing).

#include "mv_validate.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <ctime>
#include <vector>

#include "diag.hpp"
#include "mgpu_ini_parser.hpp"

namespace mgpu::mvv
{
namespace
{
// One thread per texel of the vector texture. PRE: the test of equation (7) and the game's luminance kept for
// the next evaluate. POST: the wave's neural side, equation (8), on the texels PRE classed. Sums leave the group
// through one atomic per counter per 8x8 group. cs_5_0 for the reason residual.cpp gives (R316c).
//   t0  PRE the picked game frame (colour)        POST the model's output (colour)
//   t1  PRE the vectors as the lane holds them     POST L_A, the game luminance of the evaluate before
//   t2  PRE L_A                                    POST L_B, this evaluate's game luminance
//   u0  the validated copy (PRE writes)
//   u1  PRE L_B (written)                          POST N_A read, N_B written (the model's luminance kept)
//   u2  the per-texel state (bits below)
//   u3  the counters (32 uints)
//   u4  the zero field (written once, flag 1)
const char kHLSL[] =
    "cbuffer C : register(b0)\n"
    "{\n"
    "  uint  gMW;   uint  gMH;    uint  gW;     uint  gH;\n"
    "  float gSx;   float gSy;    float gStat;  float gAlpha;\n"
    "  uint  gFlags; float gEps;  float gDark;  float gFloor;\n"
    "  float gFlat;  uint  gStep; float gLine;  float gPad3;\n"
    "};\n"
    "Texture2D<float4>   gT0    : register(t0);\n"
    "Texture2D<float4>   gT1    : register(t1);\n"
    "Texture2D<float4>   gT2    : register(t2);\n"
    "RWTexture2D<float2> gOut   : register(u0);\n"
    "RWTexture2D<float>  gLum   : register(u1);\n"
    "RWTexture2D<uint>   gState : register(u2);\n"
    "RWByteAddressBuffer gCnt   : register(u3);\n"
    "RWTexture2D<float2> gZero  : register(u4);\n"
    "SamplerState gLin : register(s0);\n"
    "SamplerState gPnt : register(s1);\n"
    "static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);\n"
    "static const uint NC = 26u;\n"   // R451: 24 = sum of e_stay over the tested texels (x 64), 25 = their count
    "groupshared uint gAcc[26];\n"
    // luminance in the encoding the model sees; a float (scene-linear) frame is folded into 0..1
    "float lum(float3 c)\n"
    "{\n"
    "  float l = dot(max(c, float3(0.0, 0.0, 0.0)), kLuma);\n"
    "  return ((gFlags & 8u) != 0u) ? (l / (1.0 + l)) : l;\n"
    "}\n"
    "void acc_begin(uint gi)\n"
    "{\n"
    "  if (gi < NC) gAcc[gi] = 0u;\n"
    "  GroupMemoryBarrierWithGroupSync();\n"
    "}\n"
    "void acc_end(uint gi)\n"
    "{\n"
    "  GroupMemoryBarrierWithGroupSync();\n"
    "  if (gi < NC && gAcc[gi] != 0u) gCnt.InterlockedAdd(gi * 4u, gAcc[gi]);\n"
    "}\n"
    "void add(uint k, uint v) { if (v != 0u) InterlockedAdd(gAcc[k], v); }\n"
    // ---- PRE: the test per texel, equation (7) ----
    // state bits: 1 the last test failed; 2 zeroed (two failures in a row); 4 static this evaluate; 8 ok this
    // evaluate (followed, or pending its second failure); 16 the sign of the last shown change (1 = negative);
    // 32 that change was above the floor; 64 the texel was judged by POST before (N_A is this texel's)
    // R450: one thread per BLOCK of gStep x gStep texels. The block's origin texel is the sample (its vector, the
    // picture at the block's centre); every texel of the block takes the verdict and the state, and is handed
    // its OWN vector (or zero). Step 1 is the texel-exact kernel; 2 at rest, 4 in motion (pre() picks it).
    "[numthreads(8, 8, 1)]\n"
    "void CS_Pre(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)\n"
    "{\n"
    "  acc_begin(gi);\n"
    "  uint2 p = id.xy * gStep;\n"
    "  bool inside = (p.x < gMW && p.y < gMH);\n"
    "  if (inside)\n"
    "  {\n"
    "    float2 sz = float2((float)gMW, (float)gMH);\n"
    "    float2 inv = 1.0 / sz;\n"
    "    float2 uv = (float2(p) + 0.5 * (float)gStep) * inv;\n"
    "    uint st = ((gFlags & 1u) != 0u) ? 0u : gState[p];\n"
    "    float lb = lum(gT0.SampleLevel(gLin, uv, 0.0).rgb);\n"
    "    float2 v = gT1.Load(int3((int)p.x, (int)p.y, 0)).xy;\n"
    "    float2 d = v * float2(gSx, gSy);\n"
    "    float dl = length(d);\n"
    "    float2 q = uv + d * inv;\n"
    "    bool outside = (q.x < 0.0 || q.y < 0.0 || q.x > 1.0 || q.y > 1.0);\n"
    "    bool havea = ((gFlags & 2u) != 0u);\n"
    "    float es = 0.0;\n"
    "    float ef = 0.0;\n"
    "    [unroll] for (int oy = -1; oy <= 1; ++oy)\n"
    "    {\n"
    "      [unroll] for (int ox = -1; ox <= 1; ++ox)\n"
    "      {\n"
    "        float2 o = float2((float)ox, (float)oy) * inv;\n"
    "        float b = lum(gT0.SampleLevel(gLin, uv + o, 0.0).rgb);\n"
    "        es += abs(b - gT2.SampleLevel(gLin, uv + o, 0.0).r);\n"
    "        ef += abs(b - gT2.SampleLevel(gLin, q + o, 0.0).r);\n"
    "      }\n"
    "    }\n"
    "    st &= ~(4u | 8u);\n"
    "    float2 outv = v;\n"
    "    uint cls = 0u;\n"   // 0 followed, 1 static, 2 zeroed, 3 out, 4 not judged (no frame before), 5 flat (undecidable)
    "    if (dl < gStat) { cls = 1u; outv = float2(0.0, 0.0); st &= ~(1u | 2u); st |= 4u; }\n"
    "    else if (!havea) { cls = 4u; st |= 8u; }\n"
    "    else if (outside) { cls = 3u; st |= 8u; }\n"
    "    else if (es < gFlat && ef < gFlat) { cls = 5u; st |= 8u; }\n"   // R443: neither way explains anything: the picture is flat here
    "    else if (ef <= gAlpha * es + gEps) { cls = 0u; st &= ~(1u | 2u); st |= 8u; }\n"
    "    else if (ef > 2.0 * es + gEps) { cls = 2u; outv = float2(0.0, 0.0); st |= (1u | 2u); }\n"   // R443: a gross failure is zeroed at once
    "    else\n"
    "    {\n"   // a marginal failure: zeroed on the second in a row (Feeder's hysteresis), one pass restores
    "      if ((st & 1u) != 0u) st |= 2u;\n"
    "      st |= 1u;\n"
    "      if ((st & 2u) != 0u) { cls = 2u; outv = float2(0.0, 0.0); }\n"
    "      else { cls = 0u; st |= 8u; }\n"
    "    }\n"
    // R448 / R449: a failed texel is counted as zeroed (the wave and the CSV read as before) but PRE writes it
    // through; CS_Land zeroes it after this frame's own count says the picture is at rest (R449: the decision was
    // the evaluate before's in R448, which left one frame of zeros at every start of motion - SK3). In motion the
    // game's vector is handed: a zero on a texel that moved tells the model it stood still and it trails history
    // onto it; the game's wrong vector the model's own history check rejects. State bit 2 marks it for LAND.
    "    bool zero_all = (cls == 1u);\n"   // R450: the static verdict zeroes the block; a failed block keeps its own vectors (LAND decides)
    "    for (uint by = 0u; by < gStep; ++by)\n"
    "    {\n"
    "      for (uint bx = 0u; bx < gStep; ++bx)\n"
    "      {\n"
    "        uint2 q2 = p + uint2(bx, by);\n"
    "        if (q2.x < gMW && q2.y < gMH)\n"
    "        {\n"
    "          if ((gFlags & 1u) != 0u) gZero[q2] = float2(0.0, 0.0);\n"
    "          gOut[q2] = zero_all ? float2(0.0, 0.0) : gT1.Load(int3((int)q2.x, (int)q2.y, 0)).xy;\n"
    "          gState[q2] = st;\n"
    "          gLum[q2] = lb;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    uint dq = (uint)(min(dl, 64.0) * 4.0 + 0.5);\n"
    "    add(0u, 1u);\n"
    "    if (cls == 1u) add(1u, 1u);\n"
    "    if (cls == 0u) add(2u, 1u);\n"
    "    if (cls == 2u) add(3u, 1u);\n"
    "    if (cls == 3u) add(9u, 1u);\n"
    "    if (cls == 5u) add(18u, 1u);\n"
    "    if (dl > 8.0) add(19u, 1u);\n"      // R443: the length histogram, in place of the clamped mean
    "    if (dl > 64.0) add(20u, 1u);\n"
    "    if (dl > 512.0) add(21u, 1u);\n"
    "    add(4u, dq);\n"
    "    if (cls != 4u) { add(24u, (uint)(es * 64.0 + 0.5)); add(25u, 1u); }\n"   // R451/R452: the picture's own change, statics included (the still frames measure the floor)
    "    if (cls == 0u || cls == 2u)\n"
    "    {\n"
    "      add(5u, (uint)(es * 64.0 + 0.5));\n"
    "      if (cls == 0u) add(6u, (uint)(ef * 64.0 + 0.5));\n"
    "      else { add(7u, (uint)(ef * 64.0 + 0.5)); add(8u, (uint)(es * 64.0 + 0.5)); }\n"
    "    }\n"
    "  }\n"
    "  acc_end(gi);\n"
    "}\n"
    // ---- POST: the wave's neural side, equation (8) ----
    "[numthreads(8, 8, 1)]\n"
    "void CS_Post(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)\n"
    "{\n"
    "  acc_begin(gi);\n"
    "  uint2 p = id.xy * gStep;\n"   // R450: per block, the origin texel
    "  bool inside = (p.x < gMW && p.y < gMH);\n"
    "  if (inside)\n"
    "  {\n"
    "    float2 sz = float2((float)gMW, (float)gMH);\n"
    "    float2 uv = (float2(p) + 0.5 * (float)gStep) / sz;\n"
    "    uint st = gState[p];\n"
    "    float nb = lum(gT0.SampleLevel(gLin, uv, 0.0).rgb);\n"
    "    float na = gLum[p];\n"
    "    float la = gT1.Load(int3((int)p.x, (int)p.y, 0)).r;\n"
    "    float lb = gT2.Load(int3((int)p.x, (int)p.y, 0)).r;\n"
    "    float dn = nb - na;\n"
    "    float dg = lb - la;\n"
    "    bool judged = ((st & 64u) != 0u) && ((gFlags & 2u) != 0u);\n"
    "    bool stat = ((st & 4u) != 0u);\n"
    "    if (judged && stat)\n"
    "    {\n"
    "      add(10u, 1u);\n"
    "      add(11u, (uint)(abs(dn) * 1024.0 + 0.5));\n"
    "      add(12u, (uint)(abs(dg) * 1024.0 + 0.5));\n"
    "      bool big = (abs(dn) > gFloor);\n"
    "      bool neg = (dn < 0.0);\n"
    "      if (big && (st & 32u) != 0u && (neg != ((st & 16u) != 0u))) add(13u, 1u);\n"
    "      if (lb < gDark)\n"
    "      {\n"
    "        add(15u, 1u);\n"
    "        add(14u, (uint)(int)((nb - lb) * 1024.0));\n"
    "      }\n"
    "      st &= ~(16u | 32u);\n"
    "      if (neg) st |= 16u;\n"
    "      if (big) st |= 32u;\n"
    "    }\n"
    "    else if (judged && (st & 8u) != 0u)\n"
    "    {\n"
    "      add(16u, 1u);\n"
    "      add(17u, (uint)(abs(dn) * 1024.0 + 0.5));\n"
    "      st &= ~(16u | 32u);\n"
    "    }\n"
    "    st |= 64u;\n"
    "    for (uint by = 0u; by < gStep; ++by)\n"
    "    {\n"
    "      for (uint bx = 0u; bx < gStep; ++bx)\n"
    "      {\n"
    "        uint2 q2 = p + uint2(bx, by);\n"
    "        if (q2.x < gMW && q2.y < gMH) { gLum[q2] = nb; gState[q2] = st; }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  acc_end(gi);\n"
    "}\n"
    // ---- R445 LAND: the frame-level landing. Runs after PRE on the same list, reads PRE's counters: when the
    // evaluate before was still (flag 16, the CPU knows it from the evaluate before's reading) and this one has
    // under 1 % static texels with a fifth leaving the frame (R443's signature, now on the GPU, before the model
    // is handed anything), the texture is not this frame's: the validated copy becomes the zero field whole,
    // off-screen texels included (flag 32 = this evaluate hands the validated copy). Counter 22 = the signature
    // fired, 23 = the frame was zeroed whole. No flag 16: the kernel is a no-op.
    // R449: LAND runs on every evaluate that hands the validated copy (flag 128), after PRE's count of THIS frame:
    //   whole  - flag 16 (the evaluate before was still) and the signature (static < 1 %, out >= 20 %): the zero field
    //            over the whole copy (R445);
    //   rest   - the frame's mean |d| under 4 px (counter 4 is sum of min(|d|,64) x 16), or flag 64 (zero in motion
    //            too, MVecValidateMotion=1): the texels PRE marked failed (state bit 2) are zeroed;
    //   else   - the copy stays as PRE wrote it: the game's vectors with the statics at exact zero.
    // Counter 22 = the signature fired, 23 = zeroed whole. Flag 128 clear (mode 1, or stood down): counters only.
    "[numthreads(8, 8, 1)]\n"
    "void CS_Land(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "  uint n = gCnt.Load(0u);\n"
    "  if (n == 0u) return;\n"
    "  uint ns = gCnt.Load(4u);\n"
    "  uint no = gCnt.Load(36u);\n"
    "  uint sd = gCnt.Load(16u);\n"
    "  bool hand = ((gFlags & 128u) != 0u);\n"
    // R451: a wild start and a garbage frame look alike by their vectors (every texel moving, a share off-screen);
    // they differ in the picture: at a stop the game frame did not change from the one before (e_stay near zero),
    // at a wild start it changed everywhere. R452: no absolute line - the CPU keeps the picture's own change at REST
    // (the still evaluates, measured live on this rig and title: the denoiser's floor, whatever it is here) and hands
    // gLine = that floor x 2.5 in the counter's units; the frame signs only under it. F2 (Cyberpunk PT): garbage frames
    // at 1.0x the floor, wild starts at 4-7x. gLine 0 = no floor measured yet: nothing signs. Off-screen share: a tenth.
    "  uint se = gCnt.Load(96u);\n"
    "  uint ne = gCnt.Load(100u);\n"
    "  bool stillpic = (ne != 0u) && (gLine > 0.0) && ((float)se < (float)ne * gLine);\n"
    "  bool sig = ((gFlags & 16u) != 0u) && (ns * 100u < n) && (no * 10u >= n) && stillpic;\n"
    "  bool rest = (sd < n * 16u) || ((gFlags & 64u) != 0u);\n"
    "  uint2 p = id.xy * gStep;\n"   // R450: per block
    "  bool inside = (p.x < gMW && p.y < gMH);\n"
    "  if (hand && inside)\n"
    "  {\n"
    "    bool z = sig || (rest && (gState[p] & 2u) != 0u);\n"
    "    if (z)\n"
    "    {\n"
    "      for (uint by = 0u; by < gStep; ++by)\n"
    "      {\n"
    "        for (uint bx = 0u; bx < gStep; ++bx)\n"
    "        {\n"
    "          uint2 q2 = p + uint2(bx, by);\n"
    "          if (q2.x < gMW && q2.y < gMH) gOut[q2] = float2(0.0, 0.0);\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if (sig && id.x == 0u && id.y == 0u)\n"
    "  {\n"
    "    gCnt.InterlockedAdd(88u, 1u);\n"
    "    if (hand) gCnt.InterlockedAdd(92u, 1u);\n"
    "  }\n"
    "}\n";

typedef HRESULT (WINAPI *pfn_d3dcompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
                                         LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

const unsigned SLOTS = 8u;            // t0..t2, u0..u4
const unsigned SETS = 4u;             // parity x (pre, post)
const unsigned CONSTS = 16u;
const unsigned NCNT = 32u;            // counters (128 bytes)
const unsigned WAVE_WIN = 300u;       // evaluates per WAVE line
const unsigned LAND_SCORED = 120u;    // rest evaluates each candidate is judged on (mode 3)
const unsigned LAND_MOST = 1500u;     // evaluates a candidate is held at most while rest does not come (mode 3)
const unsigned REST_FROM = 8u;        // r from which a texel's rest counts as "at rest for a while"

struct consts_t
{
    UINT mw, mh, W, H;
    float sx, sy, stat, alpha;
    UINT flags; float eps, dark, floor_;
    float flat; UINT step; float line, pad3;   // R450: step = the block side (1, 2 or 4 texels); R452: line = the picture gate (rest floor x 2.5, counter units)
};
static_assert(sizeof(consts_t) == CONSTS * 4u, "the kernel's constant block is 16 values");

// one evaluate's reading, from the counters
struct rec
{
    unsigned long long f = 0ull;
    unsigned elapsed = 1u;
    unsigned cand = 0u;               // 0 as handed, 1 validated, 2 the zero field (what the model was handed)
    unsigned n = 0u, n_static = 0u, n_ok = 0u, n_zero = 0u, n_out = 0u;
    unsigned n_flat = 0u, n_d8 = 0u, n_d64 = 0u, n_d512 = 0u;   // R443
    unsigned n_sig = 0u, n_whole = 0u;                           // R445: the kernel saw the signature / zeroed the frame whole
    double es_mean = 0.0;                                        // R451: mean e_stay over the tested texels (the picture's own change over the 3x3 box)
    double m = 0.0;                   // mean |d| (vector px)
    double gain_ok = 1.0;             // e_follow / e_stay over the ok texels (below 1: following explains)
    double gain_zero = 1.0;           // the same over the zeroed texels (above 1: following does not)
    unsigned r = 0u;                  // evaluates since the stop
    unsigned n_rest = 0u, n_flip = 0u, n_dark = 0u, n_mov = 0u;
    double rho = 0.0, phi = 0.0, beta = 0.0, rho_mov = 0.0;
    bool judged = false;              // N_A existed: the neural side is a reading
};

std::atomic<bool> g_up{false};
std::atomic<unsigned> g_rebuilds{0u};

ID3D12Device *g_dev = nullptr;        // borrowed
ID3D12RootSignature *g_rs = nullptr;
ID3D12PipelineState *g_pso_pre = nullptr, *g_pso_post = nullptr, *g_pso_land = nullptr;   // R445: land
ID3D12DescriptorHeap *g_heap = nullptr;
UINT g_inc = 0;
ID3D12Resource *g_lumg[2] = {};       // the game's luminance, R32F, ping-pong
D3D12_RESOURCE_STATES g_lumg_state[2] = { D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
ID3D12Resource *g_lumn = nullptr;     // the model's luminance, R32F
ID3D12Resource *g_state = nullptr;    // R32_UINT
ID3D12Resource *g_out = nullptr;      // the validated copy, R16G16_FLOAT
D3D12_RESOURCE_STATES g_out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
ID3D12Resource *g_zero = nullptr;     // the zero field, R16G16_FLOAT
D3D12_RESOURCE_STATES g_zero_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
ID3D12Resource *g_cnt = nullptr;      // the counters, a raw buffer of NCNT uints
D3D12_RESOURCE_STATES g_cnt_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
ID3D12Resource *g_zup = nullptr;      // 128 zero bytes, upload heap
ID3D12Resource *g_read = nullptr;     // the readback
unsigned g_rd = 0u;                   // which g_lumg holds the frame before
bool g_have_a = false;                // a frame before exists
unsigned long long g_have_f = 0ull;   // its game frame
unsigned g_W = 0u, g_H = 0u, g_mw = 0u, g_mh = 0u;
DXGI_FORMAT g_mv_view = DXGI_FORMAT_UNKNOWN, g_col_view = DXGI_FORMAT_UNKNOWN;
bool g_hdr = false;
bool g_init_done = false;             // the zero field written, the state cleared

int g_mode = 0;
float g_stat = 0.20f, g_rest = 0.50f;
bool g_pending = false;               // pre() ran: post() and collect() follow
bool g_post_ran = false;
rec g_cur;
unsigned g_cur_parity = 0u;
bool g_said_shape = false, g_said_fmt = false, g_said_nocol = false;
unsigned long long g_evals = 0ull;    // evaluates with vectors this arm
unsigned g_r = 0u;                    // evaluates since the stop
double g_prev_ok = -1.0;              // the ok-share of the evaluate before (the alternation test)

// the window of the WAVE line
struct bin { unsigned n = 0u; double rho = 0.0, phi = 0.0, beta = 0.0; };
bin g_bins[7];                        // r: 0-1, 2-3, 4-7, 8-15, 16-31, 32-63, 64+
bin g_mov;                            // in motion (rho_mov in .rho)
unsigned g_win_n = 0u, g_win_alt = 0u, g_win_pairs = 0u;
double g_win_static = 0.0, g_win_ok = 0.0, g_win_zero = 0.0, g_win_out = 0.0, g_win_m = 0.0;
double g_win_ok_min = 1.0, g_win_ok_max = 0.0, g_win_gain_ok = 0.0, g_win_gain_zero = 0.0;
unsigned g_win_gain_n = 0u;
double g_win_flat = 0.0, g_win_d8 = 0.0, g_win_d64 = 0.0, g_win_d512 = 0.0;   // R443
unsigned g_prev_n = 0u; unsigned long long g_prev_f = 0ull; double g_prev_m = 0.0, g_prev_static = 0.0;   // R443: the evaluate before
std::atomic<bool> g_suspect{false};                                       // R443: set at the signature, read and cleared by tail_suspect()
unsigned g_suspect_n = 0u; unsigned long long g_suspect_f = 0ull;
unsigned g_win_sig = 0u, g_win_whole = 0u, g_whole_n = 0u;                 // R445: per window, and this arm
// R444: the stop after a wild move, for the held verdict. Motion = m >= STOP_MOVE px on STOP_RUN consecutive
// evaluates; the stop = the first still evaluate (>= 90 % static, under 1 px) within STOP_GAP game frames of it.
const double STOP_MOVE = 16.0; const unsigned STOP_RUN = 6u; const unsigned long long STOP_GAP = 30ull;
unsigned g_mov_run = 0u; unsigned long long g_last_mov_f = 0ull; unsigned g_stop_n = 0u;
std::atomic<unsigned long long> g_stop_f{0ull};
// R447 (MVecValidateGuard=1, mode 2): the validated copy stands down when the test is clearly wrong on this title. In
// motion (m >= GUARD_MOVE px, most texels moving, the picture not flat, no signature frame), the test zeroing most of the
// moving texels is a scale or a test that does not fit, not a game handing garbage on every frame. A leaky count:
// +1 on such an evaluate, -1 on a motion evaluate the test follows, held on the rest; at GUARD_N the game's vectors are
// handed as they are, said once per stand-down, re-judged after GUARD_REJUDGE evaluates, on a scale change and on a
// pass rebuild. Off: as built.
bool g_guard = false;                 // the key
bool g_motion_zero = false;           // R448 (MVecValidateMotion=1): the per-texel zeroing in motion too; absent = at rest only
bool g_csv_on = false;                // MVecValidateCsv=1: the per-evaluate file (ours, on a test rig); absent = the WAVE line only
UINT g_cur_step = 1u;                 // R450: the block side this evaluate's kernels run on (1 / 2 / 4)
double g_rest_es = 0.0; unsigned g_rest_es_n = 0u;   // R452/R453: the floor in use (box units) and how many still evaluates stand behind it
const double LINE_MULT = 2.5;         // R452: a frame signs when its change is under this multiple of the floor (F2: garbage 1.0x, wild starts 4-7x)
// R453: the floor is read per STILL EPISODE (a run of still evaluates; it counts from eight), and the median of the last three
// episodes decides - a menu opened mid-game is one episode with a near-zero floor, and one outlier does not move a median of
// three. While only the first episode exists its running mean is the floor, from eight evaluates on. FLOOR_MIN: a title whose
// still frames do not change at all would give a floor of zero and a line nothing could pass; one 8-bit step over the box.
const double FLOOR_MIN = 0.004 * 9.0;
double g_ep_sum = 0.0; unsigned g_ep_n = 0u;          // the episode being measured
double g_ep_floor[3] = {}; unsigned g_ep_count = 0u;  // the last three closed episodes (ring) and how many were ever closed
void floor_refresh()
{
    double v[4]; unsigned k = (g_ep_count < 3u) ? g_ep_count : 3u;   // three closed and the open one
    for (unsigned i = 0u; i < k; ++i) v[i] = g_ep_floor[i];
    if (g_ep_n >= 8u) { v[k] = g_ep_sum / (double)g_ep_n; ++k; }   // the open episode counts once it has eight
    if (k == 0u) { g_rest_es = 0.0; g_rest_es_n = 0u; return; }
    for (unsigned i = 1u; i < k; ++i) for (unsigned j = i; j > 0u && v[j - 1u] > v[j]; --j) { const double t = v[j]; v[j] = v[j - 1u]; v[j - 1u] = t; }
    double m = v[k / 2u];   // the upper median: with two episodes the higher one, so a menu beside a gameplay stop does not halve the floor
    if (m < FLOOR_MIN) m = FLOOR_MIN;
    g_rest_es = m; g_rest_es_n = 8u;   // the gate opens on the first episode's eighth evaluate, as before
}
unsigned long long g_step_n[3] = {};  // R450: evaluates at step 1 / 2 / 4 this arm, for the WAVE line
const double GUARD_MOVE = 4.0; const unsigned GUARD_N = 90u; const unsigned long long GUARD_REJUDGE = 18000ull;
unsigned g_guard_run = 0u; bool g_guard_down = false; unsigned long long g_guard_until = 0ull;
unsigned g_guard_n = 0u; double g_guard_zero = 0.0, g_guard_ok = 0.0; unsigned g_guard_acc = 0u;   // the evidence, for the line

// the landing (mode 3)
unsigned g_cand = 0u;                 // the candidate handed now
unsigned g_land_state = 0u;           // 0 judging, 1 landed
unsigned g_land_scored = 0u, g_land_held = 0u;
double g_land_phi[3] = {}, g_land_rho[3] = {};
unsigned g_land_n[3] = {};
unsigned g_rebuilds_seen = 0u;
float g_sig_sx = 0.0f, g_sig_sy = 0.0f;

FILE *g_csv = nullptr;
unsigned g_csv_rows = 0u;

template <class T> void relt(T *&p) { if (p != nullptr) { p->Release(); p = nullptr; } }

// ---- the keys, from mgpu.ini beside the module (the residual.cpp reader, same rules) ----
bool module_dir(wchar_t *path, size_t n)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm))
        return false;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    _snwprintf_s(path, n, _TRUNCATE, L"%ls", mod);
    return true;
}

int read_keys(float &stat, float &rest, bool &guard, bool &motion, bool &csv)
{
    stat = 0.20f; rest = 0.50f; guard = false; motion = false; csv = false;
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    if (!module_dir(dir, MAX_PATH)) return 0;
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", dir);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return 0;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return 0;   // whole-document rule
    buf[got] = '\0';
    const char *v = mgpu::config::find(buf.data(), got, "MVecValidate");
    if (v == nullptr) return 0;
    const int m = atoi(v);
    if (m < 1 || m > 3) return 0;
    v = mgpu::config::find(buf.data(), got, "MVecValidateStatic");
    if (v != nullptr) { const double d = strtod(v, nullptr); if (std::isfinite(d) && d >= 0.0 && d <= 8.0) stat = (float)d; }
    v = mgpu::config::find(buf.data(), got, "MVecValidateRest");
    if (v != nullptr) { const double d = strtod(v, nullptr); if (std::isfinite(d) && d >= 0.0 && d <= 64.0) rest = (float)d; }
    v = mgpu::config::find(buf.data(), got, "MVecValidateGuard");   // R447
    if (v != nullptr && atoi(v) == 1) guard = true;
    v = mgpu::config::find(buf.data(), got, "MVecValidateMotion");  // R448
    if (v != nullptr && atoi(v) == 1) motion = true;
    v = mgpu::config::find(buf.data(), got, "MVecValidateCsv");     // the file, off by default
    if (v != nullptr && atoi(v) == 1) csv = true;
    return m;
}

// A colour resource read as code values (an _SRGB view would linearise on read).
DXGI_FORMAT colour_view(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:                                return f;
    }
}

// A vector resource whose first two channels are floats, or UNKNOWN.
DXGI_FORMAT vector_view(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_TYPELESS:          return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_TYPELESS:          return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:    return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:    return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default:                                   return DXGI_FORMAT_UNKNOWN;
    }
}

HRESULT make_tex(unsigned w, unsigned h, DXGI_FORMAT fmt, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                          IID_PPV_ARGS(out));
}

HRESULT make_buf(UINT64 bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                 ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = flags;
    return g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(out));
}

D3D12_CPU_DESCRIPTOR_HANDLE cpu_slot(unsigned set, unsigned slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += ((SIZE_T)(set % SETS) * SLOTS + slot) * g_inc;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE gpu_slot(unsigned set)
{
    D3D12_GPU_DESCRIPTOR_HANDLE g = g_heap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += ((UINT64)(set % SETS) * SLOTS) * g_inc;
    return g;
}

void write_srv(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource *r, DXGI_FORMAT fmt)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(r, &d, h);
}

void write_uav(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource *r, DXGI_FORMAT fmt)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev->CreateUnorderedAccessView(r, nullptr, &d, h);
}

void write_uav_raw(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource *r, unsigned n)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    d.Buffer.NumElements = n;
    d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g_dev->CreateUnorderedAccessView(r, nullptr, &d, h);
}

void transition(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    if (r == nullptr || from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    cl->ResourceBarrier(1, &b);
}

void uav_barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *r)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    cl->ResourceBarrier(1, &b);
}

void lumg_to(ID3D12GraphicsCommandList *cl, unsigned k, D3D12_RESOURCE_STATES to)
{
    transition(cl, g_lumg[k], g_lumg_state[k], to);
    g_lumg_state[k] = to;
}

void cnt_to(ID3D12GraphicsCommandList *cl, D3D12_RESOURCE_STATES to)
{
    transition(cl, g_cnt, g_cnt_state, to);
    g_cnt_state = to;
}

void csv_close()
{
    if (g_csv != nullptr) { fclose(g_csv); g_csv = nullptr; }
    g_csv_rows = 0u;
}

void release_all()
{
    g_up.store(false, std::memory_order_relaxed);
    csv_close();
    relt(g_read); relt(g_zup); relt(g_cnt);
    relt(g_zero); relt(g_out); relt(g_state); relt(g_lumn);
    relt(g_lumg[0]); relt(g_lumg[1]);
    relt(g_heap); relt(g_pso_pre); relt(g_pso_post); relt(g_pso_land); relt(g_rs);
    g_dev = nullptr;
    g_lumg_state[0] = g_lumg_state[1] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    g_out_state = g_zero_state = g_cnt_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    g_rd = 0u; g_have_a = false; g_have_f = 0ull;
    g_init_done = false;
    g_mode = 0;
    g_pending = false; g_post_ran = false; g_cur = rec{}; g_cur_parity = 0u;
    g_said_shape = g_said_fmt = g_said_nocol = false;
    g_evals = 0ull; g_r = 0u; g_prev_ok = -1.0;
    for (int i = 0; i < 7; ++i) g_bins[i] = bin{};
    g_mov = bin{};
    g_win_n = g_win_alt = g_win_pairs = 0u;
    g_win_static = g_win_ok = g_win_zero = g_win_out = g_win_m = 0.0;
    g_win_ok_min = 1.0; g_win_ok_max = 0.0; g_win_gain_ok = g_win_gain_zero = 0.0; g_win_gain_n = 0u;
    g_win_flat = g_win_d8 = g_win_d64 = g_win_d512 = 0.0;
    g_prev_n = 0u; g_prev_f = 0ull; g_prev_m = g_prev_static = 0.0;
    g_suspect.store(false, std::memory_order_relaxed); g_suspect_n = 0u; g_suspect_f = 0ull;
    g_win_sig = g_win_whole = g_whole_n = 0u;                                                   // R445
    g_mov_run = 0u; g_last_mov_f = 0ull; g_stop_n = 0u; g_stop_f.store(0ull, std::memory_order_relaxed);   // R444
    g_motion_zero = false;   // R448
    g_csv_on = false;
    g_cur_step = 1u; g_step_n[0] = g_step_n[1] = g_step_n[2] = 0ull;   // R450
    g_rest_es = 0.0; g_rest_es_n = 0u;   // R452
    g_ep_sum = 0.0; g_ep_n = 0u; g_ep_count = 0u; g_ep_floor[0] = g_ep_floor[1] = g_ep_floor[2] = 0.0;   // R453
    g_guard = false; g_guard_run = 0u; g_guard_down = false; g_guard_until = 0ull; g_guard_n = 0u; g_guard_zero = g_guard_ok = 0.0; g_guard_acc = 0u;   // R447
    g_cand = 0u; g_land_state = 0u; g_land_scored = g_land_held = 0u;
    for (int i = 0; i < 3; ++i) { g_land_phi[i] = g_land_rho[i] = 0.0; g_land_n[i] = 0u; }
    g_rebuilds_seen = 0u; g_sig_sx = g_sig_sy = 0.0f;
    g_rebuilds.store(0u, std::memory_order_relaxed);
}

bool compile_one(pfn_d3dcompile compile, const char *entry, ID3D12PipelineState **pso, char *why, size_t n)
{
    ID3DBlob *cs = nullptr, *err = nullptr;
    HRESULT hr = compile(kHLSL, strlen(kHLSL), "mv_validate", nullptr, nullptr, entry, "cs_5_0", 0, 0, &cs, &err);
    if (FAILED(hr) || cs == nullptr)
    {
        snprintf(why, n, "the kernel %s did not compile: 0x%08X %.400s", entry, (unsigned)hr,
                 (err != nullptr) ? (const char *)err->GetBufferPointer() : "");
        if (err != nullptr) err->Release();
        if (cs != nullptr) cs->Release();
        return false;
    }
    if (err != nullptr) err->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_rs;
    pd.CS.pShaderBytecode = cs->GetBufferPointer();
    pd.CS.BytecodeLength = cs->GetBufferSize();
    hr = g_dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(pso));
    cs->Release();
    if (FAILED(hr)) { snprintf(why, n, "the pass %s could not be built (0x%08X)", entry, (unsigned)hr); return false; }
    return true;
}

bool build(char *why, size_t n)
{
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    pfn_d3dcompile compile = (dc != nullptr) ? (pfn_d3dcompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (compile == nullptr) { snprintf(why, n, "d3dcompiler_47.dll / D3DCompile is not available"); return false; }

    D3D12_DESCRIPTOR_RANGE rng[2] = {};
    rng[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    rng[0].NumDescriptors = 3;
    rng[0].BaseShaderRegister = 0;
    rng[0].OffsetInDescriptorsFromTableStart = 0;
    rng[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    rng[1].NumDescriptors = 5;
    rng[1].BaseShaderRegister = 0;
    rng[1].OffsetInDescriptorsFromTableStart = 3;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.ShaderRegister = 0;
    rp[0].Constants.Num32BitValues = CONSTS;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 2;
    rp[1].DescriptorTable.pDescriptorRanges = rng;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC ss[2] = {};
    for (int i = 0; i < 2; ++i)
    {
        ss[i].Filter = (i == 0) ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
        ss[i].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss[i].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss[i].MaxLOD = D3D12_FLOAT32_MAX;
        ss[i].ShaderRegister = (UINT)i;
        ss[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2;
    rsd.pParameters = rp;
    rsd.NumStaticSamplers = 2;
    rsd.pStaticSamplers = ss;
    ID3DBlob *sig = nullptr, *err = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (err != nullptr) { err->Release(); err = nullptr; }
    if (SUCCEEDED(hr))
    {
        hr = g_dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_rs));
        sig->Release();
    }
    if (FAILED(hr)) { snprintf(why, n, "the root signature could not be built (0x%08X)", (unsigned)hr); return false; }
    if (!compile_one(compile, "CS_Pre", &g_pso_pre, why, n)) return false;
    if (!compile_one(compile, "CS_Post", &g_pso_post, why, n)) return false;
    if (!compile_one(compile, "CS_Land", &g_pso_land, why, n)) return false;   // R445

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = SETS * SLOTS;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap));
    if (SUCCEEDED(hr))
    {
        g_inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (int k = 0; k < 2 && SUCCEEDED(hr); ++k) hr = make_tex(g_mw, g_mh, DXGI_FORMAT_R32_FLOAT, &g_lumg[k]);
    }
    if (SUCCEEDED(hr)) hr = make_tex(g_mw, g_mh, DXGI_FORMAT_R32_FLOAT, &g_lumn);
    if (SUCCEEDED(hr)) hr = make_tex(g_mw, g_mh, DXGI_FORMAT_R32_UINT, &g_state);
    if (SUCCEEDED(hr)) hr = make_tex(g_mw, g_mh, DXGI_FORMAT_R16G16_FLOAT, &g_out);
    if (SUCCEEDED(hr)) hr = make_tex(g_mw, g_mh, DXGI_FORMAT_R16G16_FLOAT, &g_zero);
    if (SUCCEEDED(hr)) hr = make_buf(NCNT * 4ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &g_cnt);
    if (SUCCEEDED(hr)) hr = make_buf(NCNT * 4ull, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, &g_zup);
    if (SUCCEEDED(hr))
    {
        void *p = nullptr;
        D3D12_RANGE none{ 0, 0 };
        hr = g_zup->Map(0, &none, &p);
        if (SUCCEEDED(hr)) { memset(p, 0, NCNT * 4u); g_zup->Unmap(0, nullptr); }
    }
    if (SUCCEEDED(hr)) hr = make_buf(NCNT * 4ull, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_COPY_DEST, &g_read);
    if (FAILED(hr)) { snprintf(why, n, "its textures or its buffers could not be built (0x%08X)", (unsigned)hr); return false; }
    return true;
}

void csv_open()
{
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    if (!module_dir(dir, MAX_PATH)) return;
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu", dir);
    CreateDirectoryW(path, nullptr);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu\\mgpu_wave_%04u%02u%02u_%02u%02u%02u.csv", dir,
                 (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay, (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond);
    if (_wfopen_s(&g_csv, path, L"wb") != 0) { g_csv = nullptr; return; }
    fprintf(g_csv, "eval,frame,elapsed,handed,m,r,static,ok,zeroed,out,gain_ok,gain_zero,rho,phi,beta,rho_mov,n_rest,n_mov,flat,d_over8,d_over64,d_over512,sig,whole,es_mean,es_rest\n");
}

const char *cand_name(unsigned c) { return (c == 0u) ? "as handed" : (c == 1u) ? "validated" : "the zero field"; }

ID3D12Resource *cand_tex(unsigned c) { return (c == 0u) ? nullptr : (c == 1u) ? g_out : g_zero; }

void say_wave(unsigned long long f)
{
    static const char *const names[7] = { "0-1", "2-3", "4-7", "8-15", "16-31", "32-63", "64+" };
    char l[1500];
    int w = snprintf(l, sizeof l, "[MGPU][R440] WAVE at game frame %llu, %u evaluates with vectors (%s handed): vectors static %.1f%%, "
                     "followed %.1f%%, zeroed %.1f%%, out %.1f%%, flat %.1f%%; length over 8 px %.1f%%, over 64 px %.1f%%, over 512 px %.1f%%; "
                     "motion m %.2f px (clamped at 64); following explains %.2f of staying on the "
                     "followed texels, %.2f on the zeroed; ok-share per evaluate %.2f..%.2f, %u of %u consecutive pairs differ "
                     "by more than 0.30%s; not-this-frame's signature seen %u time(s) this arm, by the kernel %u frame(s) this window, "
                     "%u handed the zero field whole (%u this arm); stops after a wild move %u this arm; validation stood down %u time(s)%s; grid 1/2/4: %llu/%llu/%llu evaluates this arm; the picture's change at rest %.3f (the floor; %u still episode(s) closed, %u evaluates in the open one). At rest, by evaluates since the stop (n, rho, phi, beta):",
                     f, g_win_n, (g_mode == 1) ? "as handed" : (g_mode == 2) ? ((g_guard && g_guard_down) ? "as handed, validation stood down" : "validated") : cand_name(g_cand),   // R445: the label said the calibrator's candidate in mode 2
                     (g_win_n != 0u) ? 100.0 * g_win_static / g_win_n : 0.0, (g_win_n != 0u) ? 100.0 * g_win_ok / g_win_n : 0.0,
                     (g_win_n != 0u) ? 100.0 * g_win_zero / g_win_n : 0.0, (g_win_n != 0u) ? 100.0 * g_win_out / g_win_n : 0.0,
                     (g_win_n != 0u) ? 100.0 * g_win_flat / g_win_n : 0.0,
                     (g_win_n != 0u) ? 100.0 * g_win_d8 / g_win_n : 0.0, (g_win_n != 0u) ? 100.0 * g_win_d64 / g_win_n : 0.0,
                     (g_win_n != 0u) ? 100.0 * g_win_d512 / g_win_n : 0.0,
                     (g_win_n != 0u) ? g_win_m / g_win_n : 0.0,
                     (g_win_gain_n != 0u) ? g_win_gain_ok / g_win_gain_n : 0.0, (g_win_gain_n != 0u) ? g_win_gain_zero / g_win_gain_n : 0.0,
                     g_win_ok_min, g_win_ok_max, g_win_alt, g_win_pairs,
                     (g_win_pairs >= 20u && g_win_alt * 2u >= g_win_pairs) ? " - THE FIT ALTERNATES FROM ONE EVALUATE TO THE NEXT" : "",
                     g_suspect_n, g_win_sig, g_win_whole, g_whole_n, g_stop_n, g_guard_n, g_guard_down ? " - DOWN NOW" : "",
                     g_step_n[0], g_step_n[1], g_step_n[2], g_rest_es, g_ep_count, g_ep_n);
    for (int i = 0; i < 7 && w > 0 && (size_t)w + 80u < sizeof l; ++i)
    {
        const bin &b = g_bins[i];
        if (b.n == 0u) w += snprintf(l + w, sizeof l - (size_t)w, " %s: -;", names[i]);
        else w += snprintf(l + w, sizeof l - (size_t)w, " %s: %u, %.2f, %.3f, %.1f;", names[i], b.n, b.rho / b.n, b.phi / b.n, b.beta / b.n);
    }
    if (w > 0 && (size_t)w + 80u < sizeof l)
    {
        if (g_mov.n == 0u) snprintf(l + w, sizeof l - (size_t)w, " in motion: -.");
        else snprintf(l + w, sizeof l - (size_t)w, " in motion: %u, shown change %.4f per texel.", g_mov.n, g_mov.rho / g_mov.n);
    }
    mgpu::diag::info(l);
    for (int i = 0; i < 7; ++i) g_bins[i] = bin{};
    g_mov = bin{};
    g_win_n = g_win_alt = g_win_pairs = 0u;
    g_win_static = g_win_ok = g_win_zero = g_win_out = g_win_m = 0.0;
    g_win_ok_min = 1.0; g_win_ok_max = 0.0; g_win_gain_ok = g_win_gain_zero = 0.0; g_win_gain_n = 0u;
    g_win_flat = g_win_d8 = g_win_d64 = g_win_d512 = 0.0;
    g_win_sig = g_win_whole = 0u;   // R445
}

// R447
void guard_restart(const char *why, unsigned long long f)
{
    const bool was = g_guard_down;
    g_guard_run = 0u; g_guard_down = false; g_guard_until = 0ull; g_guard_acc = 0u; g_guard_zero = g_guard_ok = 0.0;
    if (was)
    {
        char l[260];
        snprintf(l, sizeof l, "[MGPU][R447] the validated copy is handed again at game frame %llu (%s); the guard judges again.", f, why);
        mgpu::diag::info(l);
    }
}

void guard_step(const rec &r)
{
    if (!g_guard || r.n == 0u) return;
    if (g_guard_down)
    {
        if (g_evals >= g_guard_until) guard_restart("re-judge", r.f);
        return;
    }
    const double moving = (double)(r.n - r.n_static);
    const bool motion = r.m >= GUARD_MOVE && moving >= 0.5 * (double)r.n;
    const bool structured = r.n_flat * 2u < r.n;
    const bool signature = r.n_out * 5u >= r.n || r.n_sig != 0u;   // a frame that is not this frame's is what the test is for
    if (!motion || !structured || signature) return;
    const double zero_m = (double)r.n_zero / moving, ok_m = (double)r.n_ok / moving;
    if (zero_m >= 0.5 && ok_m <= 0.4)
    {
        ++g_guard_run; ++g_guard_acc; g_guard_zero += zero_m; g_guard_ok += ok_m;
        if (g_guard_run >= GUARD_N)
        {
            g_guard_down = true; g_guard_until = g_evals + GUARD_REJUDGE; ++g_guard_n;
            char l[420];
            snprintf(l, sizeof l, "[MGPU][R447] VALIDATION STOOD DOWN at game frame %llu: in motion the test zeroed %.0f%% of the moving texels "
                     "and followed %.0f%% over %u evaluates with structure - the vector scale or the test does not fit this title. The game's "
                     "vectors are handed as they are (MVecValidate=1 behaviour); re-judged in %llu evaluates, on a scale change, on a pass rebuild. "
                     "%u time(s) this arm.", r.f, 100.0 * g_guard_zero / (double)g_guard_acc, 100.0 * g_guard_ok / (double)g_guard_acc,
                     g_guard_acc, GUARD_REJUDGE, g_guard_n);
            mgpu::diag::warn(l);
            g_guard_run = 0u; g_guard_acc = 0u; g_guard_zero = g_guard_ok = 0.0;
        }
    }
    else if (ok_m >= 0.6 && g_guard_run != 0u) --g_guard_run;
}

void land_restart(const char *why, unsigned long long f)
{
    g_land_state = 0u; g_cand = 0u; g_land_scored = g_land_held = 0u;
    for (int i = 0; i < 3; ++i) { g_land_phi[i] = g_land_rho[i] = 0.0; g_land_n[i] = 0u; }
    char l[300];
    snprintf(l, sizeof l, "[MGPU][R440] the calibrator judges again at game frame %llu (%s): as handed first, then validated, then the zero field.", f, why);
    mgpu::diag::info(l);
}

// equation (9): one candidate at a time, on rest evaluates only
void land_step(const rec &r)
{
    if (g_mode != 3 || g_land_state != 0u) return;
    ++g_land_held;
    if (r.judged && r.r >= REST_FROM && r.n_rest >= 1000u)
    {
        g_land_phi[g_cand] += r.phi; g_land_rho[g_cand] += r.rho; ++g_land_n[g_cand];
        ++g_land_scored;
    }
    if (g_land_scored < LAND_SCORED && g_land_held < LAND_MOST) return;
    char l[600];
    snprintf(l, sizeof l, "[MGPU][R440] judged '%s' over %u rest evaluate(s) (%u held): phi %.3f, rho %.2f.", cand_name(g_cand),
             g_land_n[g_cand], g_land_held, (g_land_n[g_cand] != 0u) ? g_land_phi[g_cand] / g_land_n[g_cand] : 1.0,
             (g_land_n[g_cand] != 0u) ? g_land_rho[g_cand] / g_land_n[g_cand] : 9.0);
    mgpu::diag::info(l);
    g_land_scored = g_land_held = 0u;
    if (g_cand < 2u) { ++g_cand; return; }
    // all three judged: the smallest phi, then rho, lands
    unsigned best = 0u; double bp = 9.0, br = 9.0;
    for (unsigned c = 0; c < 3u; ++c)
    {
        const double p = (g_land_n[c] != 0u) ? g_land_phi[c] / g_land_n[c] : 9.0;
        const double q = (g_land_n[c] != 0u) ? g_land_rho[c] / g_land_n[c] : 9.0;
        if (p < bp - 0.005 || (std::fabs(p - bp) <= 0.005 && q < br)) { best = c; bp = p; br = q; }
    }
    g_cand = best; g_land_state = 1u;
    snprintf(l, sizeof l, "[MGPU][R440] LANDED on '%s' (phi %.3f, rho %.2f): the model is handed it from the next evaluate. The calibrator "
             "has STOPPED; it judges again when a pass is rebuilt or the vector scale changes.", cand_name(best), bp, br);
    mgpu::diag::info(l);
}
}   // namespace

bool arm(const arm_info &i)
{
    release_all();
    float stat = 0.2f, rest = 0.5f; bool guard = false, motion = false, csv = false;
    const int mode = read_keys(stat, rest, guard, motion, csv);
    if (mode == 0) return false;   // key absent or 0: the module does not exist
    char l[1000];
    if (i.dev == nullptr || i.W < 64u || i.H < 64u || i.mw < 16u || i.mh < 16u)
    {
        mgpu::diag::warn("[MGPU][R440] MVecValidate: no device, or no vector lane at the arm - OFF this arm.");
        return false;
    }
    g_mv_view = vector_view(i.mv_fmt);
    g_col_view = colour_view(i.colour_fmt);
    if (g_mv_view == DXGI_FORMAT_UNKNOWN)
    {
        snprintf(l, sizeof l, "[MGPU][R440] MVecValidate: the vector lane's format %d is not one this module reads - OFF this arm.", (int)i.mv_fmt);
        mgpu::diag::warn(l);
        return false;
    }
    g_hdr = (g_col_view == DXGI_FORMAT_R16G16B16A16_FLOAT || g_col_view == DXGI_FORMAT_R32G32B32A32_FLOAT);
    g_dev = i.dev; g_W = i.W; g_H = i.H; g_mw = i.mw; g_mh = i.mh;
    char why[520] = {};
    if (!build(why, sizeof why))
    {
        snprintf(l, sizeof l, "[MGPU][R440] MVecValidate: %s - OFF this arm; the stream is unchanged.", why);
        mgpu::diag::error(l);
        release_all();
        return false;
    }
    g_mode = mode; g_stat = stat; g_rest = rest; g_guard = guard && (mode == 2);   // R447: mode 2 only
    g_motion_zero = motion;   // R448
    g_csv_on = csv;
    if (g_csv_on) csv_open();
    g_up.store(true, std::memory_order_release);
    snprintf(l, sizeof l,
             "[MGPU][R440] MVEC VALIDATE ON (MVecValidate=%d): on every evaluate with vectors each texel of the %ux%u vector texture "
             "(format %d) is tested against the pair of game frames the card holds - following the vector must explain this frame "
             "better than not moving; a vector under %.2f px is an exact zero; a texel that fails twice is zeroed until it passes. %s "
             "The wave (m, r, rho, phi, beta) goes to a [R440] WAVE line every %u evaluates (six times, then every 1800)%s; rest = "
             "motion under %.2f px. The test runs on 2x2 blocks at rest and 4x4 in motion (R450; every texel is handed its own "
             "vector, the block decides). It never holds a frame, takes no lock, rebuilds nothing.",
             mode, g_mw, g_mh, (int)i.mv_fmt, (double)stat,
             (mode == 1) ? "1: measure only, the model is handed what it was."
             : (mode == 2) ? (g_guard ? (g_motion_zero ? "2: the model is handed the validated copy, zeroing in motion too (MVecValidateMotion=1); MVecValidateGuard=1 (R447): it stands down to the game's vectors when in motion the test zeroes most moving texels."
                                                       : "2: the model is handed the validated copy - zeroed per texel at rest, whole on a frame that is not this frame's, the game's own in motion (R448); MVecValidateGuard=1 (R447) on.")
                                       : (g_motion_zero ? "2: the model is handed the validated copy, zeroing in motion too (MVecValidateMotion=1)."
                                                       : "2: the model is handed the validated copy - zeroed per texel at rest, whole on a frame that is not this frame's, the game's own in motion (R448)."))
                           : "3: the calibrator - 'as handed', 'validated' and 'the zero field' are judged at rest, the steadiest is handed, it stops.",
             WAVE_WIN, g_csv_on ? " and to mgpu\\mgpu_wave_*.csv per evaluate (MVecValidateCsv=1)" : "", (double)rest);
    mgpu::diag::info(l);
    return true;
}

bool active() { return g_up.load(std::memory_order_relaxed); }

int mode() { return g_mode; }

void shape_skip(unsigned why)
{
    if (g_said_shape || !active()) return;
    g_said_shape = true;
    char l[320];
    snprintf(l, sizeof l, "[MGPU][R440] this frame is not the plain full-frame shape (why 0x%X: 1 Profile=1, 2 SRUpscale, 4 ScaleMode, "
             "8 a foveated pass, 16 Subrect below 100) - the module does not run on such frames. Said once.", why);
    mgpu::diag::warn(l);
}

void pass_rebuilt()
{
    if (active()) g_rebuilds.fetch_add(1u, std::memory_order_relaxed);
}

ID3D12Resource *pre(ID3D12GraphicsCommandList *cl, const pre_frame &fr)
{
    if (!active() || cl == nullptr || fr.game == nullptr || fr.mv == nullptr) return nullptr;
    const D3D12_RESOURCE_DESC gd = fr.game->GetDesc();
    const D3D12_RESOURCE_DESC md = fr.mv->GetDesc();
    if ((unsigned)gd.Width != g_W || gd.Height != g_H || (unsigned)md.Width != g_mw || md.Height != g_mh) return nullptr;
    if (vector_view(md.Format) != g_mv_view)
    {
        if (!g_said_fmt)
        {
            g_said_fmt = true;
            char l[200];
            snprintf(l, sizeof l, "[MGPU][R440] the vectors' format changed to %d after the arm - the module does not run until the next arm. Said once.", (int)md.Format);
            mgpu::diag::warn(l);
        }
        return nullptr;
    }
    if (fr.sx == 0.0f || fr.sy == 0.0f) return nullptr;
    if (g_pending)
    {   // the evaluate before ran pre() and its collect() has not come: a frame the stream dropped; start over on this one
        g_pending = false; g_post_ran = false;
    }
    // the base scale (for one game frame) is the vector buffer's signature: a change restarts a landing
    const unsigned el = (fr.elapsed < 1u) ? 1u : fr.elapsed;
    const float bsx = fr.sx / (float)el, bsy = fr.sy / (float)el;
    if (g_sig_sx != 0.0f && (std::fabs(bsx - g_sig_sx) > 1e-3f * std::fabs(g_sig_sx) || std::fabs(bsy - g_sig_sy) > 1e-3f * std::fabs(g_sig_sy)))
    {
        if (g_mode == 3) land_restart("the vector scale changed", fr.f);
        if (g_guard) guard_restart("the vector scale changed", fr.f);   // R447
        g_have_a = false;
    }
    g_sig_sx = bsx; g_sig_sy = bsy;
    const unsigned rb = g_rebuilds.load(std::memory_order_relaxed);
    if (rb != g_rebuilds_seen)
    {
        g_rebuilds_seen = rb;
        if (g_mode == 3 && g_land_state != 0u) land_restart("a pass was rebuilt", fr.f);
        if (g_guard) guard_restart("a pass was rebuilt", fr.f);   // R447
    }
    // the kept frame is "the frame before" only when it is the evaluate before this one, el game frames back
    const bool have_a = g_have_a && el < 64u && fr.f > g_have_f && (fr.f - g_have_f) == (unsigned long long)el;
    const unsigned rd = g_rd, wr = g_rd ^ 1u;
    const unsigned set = (fr.parity & 1u) * 2u;   // the pre set of this parity

    // descriptors for this evaluate (the list of the evaluate before has run: the stream waited for it)
    write_srv(cpu_slot(set, 0), fr.game, g_col_view);
    write_srv(cpu_slot(set, 1), fr.mv, g_mv_view);
    write_srv(cpu_slot(set, 2), g_lumg[rd], DXGI_FORMAT_R32_FLOAT);
    write_uav(cpu_slot(set, 3), g_out, DXGI_FORMAT_R16G16_FLOAT);
    write_uav(cpu_slot(set, 4), g_lumg[wr], DXGI_FORMAT_R32_FLOAT);
    write_uav(cpu_slot(set, 5), g_state, DXGI_FORMAT_R32_UINT);
    write_uav_raw(cpu_slot(set, 6), g_cnt, NCNT);
    write_uav(cpu_slot(set, 7), g_zero, DXGI_FORMAT_R16G16_FLOAT);

    // the counters cleared; every texture of ours in the state the kernel wants
    cnt_to(cl, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyBufferRegion(g_cnt, 0, g_zup, 0, NCNT * 4ull);
    cnt_to(cl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    lumg_to(cl, rd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    lumg_to(cl, wr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(cl, g_out, g_out_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); g_out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    transition(cl, g_zero, g_zero_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); g_zero_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    consts_t c{};
    c.mw = g_mw; c.mh = g_mh; c.W = g_W; c.H = g_H;
    c.sx = fr.sx; c.sy = fr.sy; c.stat = g_stat; c.alpha = 0.70f;
    // what the model is handed this evaluate (R445 needs it before the kernels run)
    unsigned hand = 0u;
    if (g_mode == 2) hand = (g_guard && g_guard_down) ? 0u : 1u;   // R447: stood down = the game's vectors as they are
    else if (g_mode == 3) hand = g_cand;
    if (!have_a && hand == 1u) hand = 0u;   // no frame before: nothing was validated; the game's vectors as they are
    // R445: the evaluate before was still and this is the very next game frame (its reading came in collect())
    const bool prev_still = have_a && el == 1u && g_prev_n != 0u && g_prev_f + 1ull == fr.f && g_prev_static >= 0.90 && g_prev_m < 1.0;
    // R448 / R449: 64 = zero the failed texels in motion too (MVecValidateMotion=1); 128 = this evaluate hands the validated copy
    c.flags = (g_init_done ? 0u : 1u) | (have_a ? 2u : 0u) | (g_hdr ? 8u : 0u) | (prev_still ? 16u : 0u) | ((prev_still && hand == 1u) ? 32u : 0u) |
              (g_motion_zero ? 64u : 0u) | ((hand == 1u) ? 128u : 0u);
    c.eps = 0.004f * 9.0f;      // one 8-bit step over the 3x3 box
    c.dark = 0.10f;
    c.floor_ = 0.004f;          // one 8-bit step
    c.flat = 0.006f * 9.0f;     // R443: under a step and a half over the box, neither way says anything
    // R450: the grid. The first evaluate (the state and the zero field are written) runs texel-exact; at rest, or
    // when the evaluate before is not known, 2x2 blocks; in motion (the evaluate before at 4 px or more) 4x4 - in
    // motion the handed copy is the game's vectors either way and the kernels only count. A finer grid than the
    // state asks for is never a wrong answer, so the first frame after a stop runs coarse and the next one fine.
    const UINT step = (!g_init_done) ? 1u : (have_a && g_prev_n != 0u && g_prev_m >= 4.0 && !prev_still) ? 4u : 2u;
    c.step = step;
    c.line = (g_rest_es_n >= 8u) ? (float)(g_rest_es * LINE_MULT * 64.0) : 0.0f;   // R452: after eight still evaluates
    const UINT gx = ((g_mw + step - 1u) / step + 7u) / 8u, gy = ((g_mh + step - 1u) / step + 7u) / 8u;
    g_cur_step = step; ++g_step_n[(step == 1u) ? 0 : (step == 2u) ? 1 : 2];
    ID3D12DescriptorHeap *heaps[1] = { g_heap };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_rs);
    cl->SetPipelineState(g_pso_pre);
    cl->SetComputeRoot32BitConstants(0, CONSTS, &c, 0);
    cl->SetComputeRootDescriptorTable(1, gpu_slot(set));
    cl->Dispatch(gx, gy, 1u);
    uav_barrier(cl, g_out);
    uav_barrier(cl, g_cnt);
    uav_barrier(cl, g_state);
    uav_barrier(cl, g_lumg[wr]);
    if (!g_init_done) uav_barrier(cl, g_zero);
    {   // R445 / R449: the landing reads PRE's count of this frame; same constants, same table; every evaluate
        cl->SetPipelineState(g_pso_land);
        cl->Dispatch(gx, gy, 1u);
        uav_barrier(cl, g_out);
        uav_barrier(cl, g_cnt);
    }
    // what the model may be handed rests readable until the next pre()
    transition(cl, g_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_out_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    transition(cl, g_zero, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_zero_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    g_init_done = true;

    g_cur = rec{};
    g_cur.f = fr.f; g_cur.elapsed = el; g_cur.judged = have_a && fr.dlss;
    g_cur_parity = fr.parity & 1u;
    g_pending = true; g_post_ran = false;
    g_rd = wr; g_have_a = true; g_have_f = fr.f;

    g_cur.cand = hand;
    return cand_tex(hand);
}

void post(ID3D12GraphicsCommandList *cl, ID3D12Resource *out, unsigned parity)
{
    if (!active() || !g_pending || g_post_ran || cl == nullptr || out == nullptr) return;
    const D3D12_RESOURCE_DESC od = out->GetDesc();
    if ((unsigned)od.Width != g_W || od.Height != g_H)
    {
        if (!g_said_nocol) { g_said_nocol = true; mgpu::diag::warn("[MGPU][R440] the model's output is not at the frame's size - the wave's neural side is not read. Said once."); }
        g_post_ran = true;   // the counters of pre() are still read
        return;
    }
    const unsigned set = (parity & 1u) * 2u + 1u;   // the post set of this parity
    const unsigned la = g_rd ^ 1u, lb = g_rd;        // after pre(): g_rd is the texture holding L_B; the other L_A
    write_srv(cpu_slot(set, 0), out, colour_view(od.Format));
    write_srv(cpu_slot(set, 1), g_lumg[la], DXGI_FORMAT_R32_FLOAT);
    write_srv(cpu_slot(set, 2), g_lumg[lb], DXGI_FORMAT_R32_FLOAT);
    write_uav(cpu_slot(set, 3), g_out, DXGI_FORMAT_R16G16_FLOAT);       // not written by CS_Post
    write_uav(cpu_slot(set, 4), g_lumn, DXGI_FORMAT_R32_FLOAT);
    write_uav(cpu_slot(set, 5), g_state, DXGI_FORMAT_R32_UINT);
    write_uav_raw(cpu_slot(set, 6), g_cnt, NCNT);
    write_uav(cpu_slot(set, 7), g_zero, DXGI_FORMAT_R16G16_FLOAT);     // not written by CS_Post

    transition(cl, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    lumg_to(cl, lb, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // g_out and g_zero rest in NON_PIXEL_SHADER_RESOURCE and are bound as UAVs the kernel never touches: the
    // binding is legal only in UNORDERED_ACCESS, so they go there and back
    transition(cl, g_out, g_out_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); g_out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    transition(cl, g_zero, g_zero_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); g_zero_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    consts_t c{};
    c.mw = g_mw; c.mh = g_mh; c.W = g_W; c.H = g_H;
    c.stat = g_stat; c.alpha = 0.70f;
    c.flags = (g_cur.judged ? 2u : 0u) | (g_hdr ? 8u : 0u);
    c.eps = 0.004f * 9.0f; c.dark = 0.10f; c.floor_ = 0.004f; c.flat = 0.006f * 9.0f;
    c.step = g_cur_step;   // R450: the grid PRE ran on this evaluate
    c.line = 0.0f;
    ID3D12DescriptorHeap *heaps[1] = { g_heap };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_rs);
    cl->SetPipelineState(g_pso_post);
    cl->SetComputeRoot32BitConstants(0, CONSTS, &c, 0);
    cl->SetComputeRootDescriptorTable(1, gpu_slot(set));
    cl->Dispatch(((g_mw + g_cur_step - 1u) / g_cur_step + 7u) / 8u, ((g_mh + g_cur_step - 1u) / g_cur_step + 7u) / 8u, 1u);   // R450
    uav_barrier(cl, g_cnt);
    uav_barrier(cl, g_lumn);
    uav_barrier(cl, g_state);
    transition(cl, out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(cl, g_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_out_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    transition(cl, g_zero, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); g_zero_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // the counters to the readback
    cnt_to(cl, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->CopyResource(g_read, g_cnt);
    cnt_to(cl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_post_ran = true;
}

void collect()
{
    if (!active() || !g_pending) return;
    g_pending = false;
    if (!g_post_ran) return;   // the counters never reached the readback this evaluate
    unsigned cnt[NCNT] = {};
    {
        void *p = nullptr;
        D3D12_RANGE rr{ 0, NCNT * 4u };
        if (FAILED(g_read->Map(0, &rr, &p)) || p == nullptr) return;
        memcpy(cnt, p, sizeof cnt);
        D3D12_RANGE none{ 0, 0 };
        g_read->Unmap(0, &none);
    }
    rec &r = g_cur;
    r.n = cnt[0]; r.n_static = cnt[1]; r.n_ok = cnt[2]; r.n_zero = cnt[3]; r.n_out = cnt[9];
    r.n_flat = cnt[18]; r.n_d8 = cnt[19]; r.n_d64 = cnt[20]; r.n_d512 = cnt[21];   // R443
    r.n_sig = cnt[22]; r.n_whole = cnt[23];   // R445
    r.es_mean = (cnt[25] != 0u) ? (double)cnt[24] / 64.0 / (double)cnt[25] : 0.0;   // R451
    if (r.n != 0u && cnt[25] != 0u && r.n_static * 10u >= r.n * 9u && r.m < 1.0)
    {   // R453: a still evaluate adds to the open episode
        g_ep_sum += r.es_mean; ++g_ep_n;
        floor_refresh();
    }
    else if (g_ep_n != 0u)
    {   // the episode closed: it counts if it had eight evaluates; the ring keeps the last three
        if (g_ep_n >= 8u) { g_ep_floor[g_ep_count % 3u] = g_ep_sum / (double)g_ep_n; ++g_ep_count; }
        g_ep_sum = 0.0; g_ep_n = 0u;
        floor_refresh();
    }
    if (r.n_whole != 0u) ++g_whole_n;
    r.m = (r.n != 0u) ? (double)cnt[4] / 4.0 / (double)r.n : 0.0;   // R449: counter 4 is sum of min(|d|,64) x 4
    r.gain_ok = (cnt[5] != 0u && r.n_ok != 0u) ? (double)cnt[6] / ((double)cnt[5] - (double)cnt[8] + 1.0) : 1.0;
    r.gain_zero = (cnt[8] != 0u) ? (double)cnt[7] / ((double)cnt[8] + 1.0) : 1.0;
    r.n_rest = cnt[10]; r.n_flip = cnt[13]; r.n_dark = cnt[15]; r.n_mov = cnt[16];
    r.rho = (r.n_rest != 0u) ? (double)cnt[11] / ((double)cnt[12] + 4.0 * (double)r.n_rest) : 0.0;   // + one 8-bit step a texel on the game's own change
    r.phi = (r.n_rest != 0u) ? (double)r.n_flip / (double)r.n_rest : 0.0;
    r.beta = (r.n_dark != 0u) ? (double)(int)cnt[14] / 1024.0 / (double)r.n_dark * 255.0 : 0.0;
    r.rho_mov = (r.n_mov != 0u) ? (double)cnt[17] / 1024.0 / (double)r.n_mov : 0.0;
    // the time since the stop
    if (r.m < (double)g_rest) ++g_r; else g_r = 0u;
    r.r = g_r;
    ++g_evals;
    // R443: the signature of a vector texture that is not this frame's - the evaluate before was still (99 % static,
    // under 1 px) and this one, the very next game frame, has every texel moving with a fifth of them leaving the frame.
    // No camera does that. Counted, said, and offered to gpu1_context (tail_suspect) for the R442 guard.
    if (r.n != 0u && g_prev_n != 0u && r.elapsed == 1u && r.f == g_prev_f + 1ull &&
        g_prev_static >= 0.90 && g_prev_m < 1.0 && r.n_static * 100u < r.n && r.n_out * 10u >= r.n &&
        g_rest_es_n >= 8u && r.es_mean < g_rest_es * LINE_MULT)   // R451/R452: and the picture changed no more than it does at rest here
    {
        ++g_suspect_n; g_suspect_f = r.f;
        g_suspect.store(true, std::memory_order_release);
        if (g_suspect_n <= 3u || (g_suspect_n % 100u) == 0u)
        {
            char sl[300];
            snprintf(sl, sizeof sl, "[MGPU][R443] the vectors handed at game frame %llu are NOT this frame's: the frame before was still "
                     "(%.0f%% static, %.2f px) and this one has every texel moving, %.0f%% of them leaving the frame. Seen %u time(s) this arm.",
                     r.f, 100.0 * g_prev_static, g_prev_m, 100.0 * (double)r.n_out / (double)r.n, g_suspect_n);
            mgpu::diag::warn(sl);
        }
    }
    g_prev_n = r.n; g_prev_f = r.f; g_prev_m = r.m; g_prev_static = (r.n != 0u) ? (double)r.n_static / (double)r.n : 0.0;
    // R444: the stop after a wild move, offered to gpu1_context (last_stop_frame) for the held verdict
    if (r.m >= STOP_MOVE) { if (++g_mov_run >= STOP_RUN) g_last_mov_f = r.f; }
    else
    {
        g_mov_run = 0u;
        if (g_last_mov_f != 0ull && r.n != 0u && r.n_static * 10u >= r.n * 9u && r.m < 1.0)
        {
            if (r.f >= g_last_mov_f && r.f - g_last_mov_f <= STOP_GAP) { g_stop_f.store(r.f, std::memory_order_release); ++g_stop_n; }
            g_last_mov_f = 0ull;
        }
    }

    // the file
    if (g_csv != nullptr)
    {
        fprintf(g_csv, "%llu,%llu,%u,%u,%.3f,%u,%.4f,%.4f,%.4f,%.4f,%.3f,%.3f,%.4f,%.4f,%.2f,%.5f,%u,%u,%.4f,%.4f,%.4f,%.4f,%u,%u,%.4f,%.4f\n",
                g_evals, r.f, r.elapsed, r.cand, r.m, r.r,
                (r.n != 0u) ? (double)r.n_static / r.n : 0.0, (r.n != 0u) ? (double)r.n_ok / r.n : 0.0,
                (r.n != 0u) ? (double)r.n_zero / r.n : 0.0, (r.n != 0u) ? (double)r.n_out / r.n : 0.0,
                r.gain_ok, r.gain_zero, r.rho, r.phi, r.beta, r.rho_mov, r.n_rest, r.n_mov,
                (r.n != 0u) ? (double)r.n_flat / r.n : 0.0, (r.n != 0u) ? (double)r.n_d8 / r.n : 0.0,
                (r.n != 0u) ? (double)r.n_d64 / r.n : 0.0, (r.n != 0u) ? (double)r.n_d512 / r.n : 0.0,
                r.n_sig, r.n_whole, r.es_mean, g_rest_es);
        if ((++g_csv_rows % 60u) == 0u) fflush(g_csv);
    }
    // the window
    ++g_win_n;
    if (r.n != 0u)
    {
        const double ok = (double)(r.n_ok + r.n_static) / r.n;   // texels that are explained (followed, or still)
        const double moving = (double)(r.n - r.n_static);
        const double ok_m = (moving > 0.0) ? (double)r.n_ok / moving : 1.0;   // of the moving texels, the share followed
        g_win_static += (double)r.n_static / r.n; g_win_ok += (double)r.n_ok / r.n;
        g_win_zero += (double)r.n_zero / r.n; g_win_out += (double)r.n_out / r.n; g_win_m += r.m;
        g_win_flat += (double)r.n_flat / r.n; g_win_d8 += (double)r.n_d8 / r.n; g_win_d64 += (double)r.n_d64 / r.n; g_win_d512 += (double)r.n_d512 / r.n;   // R443
        if (r.n_sig != 0u) ++g_win_sig;       // R445
        if (r.n_whole != 0u) ++g_win_whole;
        if (moving >= 0.05 * r.n)   // the alternation test needs motion on the texels
        {
            if (ok_m < g_win_ok_min) g_win_ok_min = ok_m;
            if (ok_m > g_win_ok_max) g_win_ok_max = ok_m;
            if (g_prev_ok >= 0.0) { ++g_win_pairs; if (std::fabs(ok_m - g_prev_ok) > 0.30) ++g_win_alt; }
            g_prev_ok = ok_m;
        }
        else g_prev_ok = -1.0;
        if (r.n_ok + r.n_zero != 0u) { g_win_gain_ok += r.gain_ok; g_win_gain_zero += r.gain_zero; ++g_win_gain_n; }
        (void)ok;
    }
    if (r.judged)
    {
        if (r.m < (double)g_rest && r.n_rest != 0u)
        {
            const unsigned k = (r.r <= 1u) ? 0u : (r.r <= 3u) ? 1u : (r.r <= 7u) ? 2u : (r.r <= 15u) ? 3u : (r.r <= 31u) ? 4u : (r.r <= 63u) ? 5u : 6u;
            bin &b = g_bins[k];
            ++b.n; b.rho += r.rho; b.phi += r.phi; b.beta += r.beta;
        }
        else if (r.n_mov != 0u) { ++g_mov.n; g_mov.rho += r.rho_mov; }
    }
    if (g_evals <= 6ull * WAVE_WIN ? (g_evals % WAVE_WIN) == 0ull : (g_evals % (6ull * WAVE_WIN)) == 0ull) say_wave(r.f);   // 300 x 6, then every 1800
    land_step(r);
    guard_step(r);   // R447
}

unsigned long long last_stop_frame()
{
    return active() ? g_stop_f.load(std::memory_order_acquire) : 0ull;   // R444
}

bool tail_suspect(unsigned long long &f)
{
    if (!active() || !g_suspect.load(std::memory_order_acquire)) return false;
    g_suspect.store(false, std::memory_order_relaxed);
    f = g_suspect_f;
    return true;
}

void release()
{
    release_all();
}
}
