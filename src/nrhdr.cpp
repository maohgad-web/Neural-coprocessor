// MGPU Bridge - the scRGB/linear-HDR colour bridge. See nrhdr.hpp for why.
#include "nrhdr.hpp"

#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

#include "diag.hpp"
#include "mgpu_ini_parser.hpp"

namespace mgpu::nrhdr
{
namespace
{
const unsigned SLOTS_PER_PARITY = 6;   // encode 0/1, decode input 2/3, decode output 4/5
const unsigned PARITIES = 2;

std::atomic<bool> g_active{false};
ID3D12Device         *g_dev = nullptr;   // borrowed, not AddRef'd
ID3D12RootSignature  *g_rs = nullptr;
ID3D12PipelineState  *g_pso = nullptr;
ID3D12DescriptorHeap *g_heap = nullptr;
UINT                  g_inc = 0;

ID3D12Resource *g_proxy = nullptr;      // full frame, proxy space
ID3D12Resource *g_in_lin = nullptr;     // work extent, linear
ID3D12Resource *g_out_lin = nullptr;    // work extent, linear
D3D12_RESOURCE_STATES g_proxy_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
D3D12_RESOURCE_STATES g_in_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
D3D12_RESOURCE_STATES g_out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

unsigned g_w = 0, g_h = 0, g_work_w = 0, g_work_h = 0;
std::atomic<float> g_wp{2.5375f};      // 203 / 80; atomic so the panel can retune it live
bool     g_said_off = false;
bool     g_said_badfmt = false;
bool     g_said_auto_fmt = false;

// Code values in, code values out. One kernel does both directions: mode 0 is the
// encode (linear light -> sRGB(SoftKnee(linear/white))), mode 1 the reference's
// composed decode (sRGB^-1(proxy) * white). SoftKnee is the reference's DEFAULT
// shoulder (DlssNrReversibleMode = 0 in OptiScaler's Config.h); it is not
// inverted, and the composed resolve does not invert it either - the model's
// difference is added to the untouched linear anchor. The optional Neutwo
// shoulder is NOT used: it is a non-default "reversible proxy" and its inverse
// has a pole at 1.
// No saturate on the linear side; the sRGB OETF saturates by definition, and
// SoftKnee keeps every non-negative value at or below 1. This mirrors
// OptiScaler dlssnr.hlsl: SoftKnee at :300-332, LinearToSrgb at :271-275,
// SrgbToLinear at :277-281, the encode at :755-769, the composed decode at
// :815-816 / :831-832 / :993.
const char kHLSL[] =
    "Texture2D<float4>   gIn  : register(t0);\n"
    "RWTexture2D<float4> gOut : register(u0);\n"
    "cbuffer C : register(b0) { uint gW; uint gH; uint gMode; float gWhitePoint; };\n"
    "float3 LinearToSrgb(float3 v)\n"
    "{\n"
    "  v = saturate(v);\n"
    "  return lerp(v * 12.92, 1.055 * pow(max(v, 1e-8), 1.0 / 2.4) - 0.055, step(0.0031308, v));\n"
    "}\n"
    "float3 SrgbToLinear(float3 v)\n"
    "{\n"
    "  v = saturate(v);\n"
    "  return lerp(v / 12.92, pow((v + 0.055) / 1.055, 2.4), step(0.04045, v));\n"
    "}\n"
    "float3 SoftKnee(float3 display)\n"
    "{\n"
    "  float luma = dot(display, float3(0.2126, 0.7152, 0.0722));\n"
    "  if (luma > 0.75)\n"
    "  {\n"
    "    float rolled = 0.75 + 0.25 * (1.0 - exp(-(luma - 0.75) / 0.25));\n"
    "    display *= rolled / luma;\n"
    "  }\n"
    "  float peak = max(display.r, max(display.g, display.b));\n"
    "  if (peak > 1.0) display /= peak;\n"
    "  return display;\n"
    "}\n"
    "[numthreads(8,8,1)]\n"
    "void scale(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "  if (id.x >= gW || id.y >= gH) return;\n"
    "  const float4 c = gIn.Load(int3(id.xy, 0));\n"
    "  const float wp = max(gWhitePoint, 1e-4);\n"
    "  float3 rgb;\n"
    "  if (gMode == 0u)\n"
    "    rgb = LinearToSrgb(SoftKnee(max(c.rgb, 0.0) / wp));\n"
    "  else\n"
    "    rgb = SrgbToLinear(c.rgb) * wp;\n"
    "  gOut[id.xy] = float4(rgb, c.a);\n"
    "}\n";

typedef HRESULT (WINAPI *pfn_d3dcompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
                                         ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
                                         ID3DBlob **, ID3DBlob **);

void rel(IUnknown *&p)
{
    if (p != nullptr) { p->Release(); p = nullptr; }
}

void release_all()
{
    g_active.store(false, std::memory_order_relaxed);
    IUnknown *u;
    u = g_proxy;   rel(u); g_proxy   = nullptr;
    u = g_in_lin;  rel(u); g_in_lin  = nullptr;
    u = g_out_lin; rel(u); g_out_lin = nullptr;
    u = g_pso;     rel(u); g_pso     = nullptr;
    u = g_rs;      rel(u); g_rs      = nullptr;
    u = g_heap;    rel(u); g_heap    = nullptr;
    g_dev = nullptr;
    g_w = g_h = g_work_w = g_work_h = 0;
}

// ---- keys, from mgpu.ini beside the module ----
bool ini_path(wchar_t *path, size_t n)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm))
        return false;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    _snwprintf_s(path, n, _TRUNCATE, L"%lsmgpu.ini", mod);
    return true;
}

// mode: 2 = auto (default when the key is absent or says "auto"), 1 = on, 0 = off.
// Auto means: on for R16G16B16A16_FLOAT (scRGB), off for every other format - the
// player does not have to know or set anything. white_state: -1 default, 0 out of
// range, 1 read.
void read_keys(int &mode, int &white_state)
{
    mode = 2; white_state = -1; g_wp.store(2.5375f, std::memory_order_relaxed);
    wchar_t path[MAX_PATH];
    if (!ini_path(path, MAX_PATH)) return;
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return;   // whole-document rule
    buf[got] = '\0';

    const char *v = mgpu::config::find(buf.data(), got, "NrHdrScrgb");
    if (v != nullptr)
    {
        if (*v == 'a' || *v == 'A') mode = 2;          // auto
        else mode = (atoi(v) != 0) ? 1 : 0;            // 1 / 0
    }
    if (mode == 0) return;

    const char *n = mgpu::config::find(buf.data(), got, "NrHdrWhiteNits");
    if (n != nullptr)
    {
        char *end = nullptr;
        const double d = strtod(n, &end);
        if (end != n && d >= 80.0 && d <= 1000.0)
        {
            g_wp.store((float)(d / 80.0), std::memory_order_relaxed);   // 203 nits -> 2.5375 in scRGB's 80-nit units
            white_state = 1;
        }
        else white_state = 0;
    }
}

// ---- GPU objects ----
HRESULT make_tex16(ID3D12Device *dev, unsigned w, unsigned h, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                        IID_PPV_ARGS(out));
}

bool build_kernels(ID3D12Device *dev)
{
    char line[900];
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    pfn_d3dcompile compile = (dc != nullptr)
                               ? (pfn_d3dcompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (compile == nullptr)
    {
        mgpu::diag::error("[MGPU][NRHDR] d3dcompiler_47.dll / D3DCompile not available - the "
                          "colour bridge stays off for this arm.");
        return false;
    }
    ID3DBlob *cs = nullptr, *err = nullptr;
    // cs_5_0: FC6's d3dcompiler_47 rejects cs_5_1 (nr16.cpp's R208a finding).
    const HRESULT hr = compile(kHLSL, strlen(kHLSL), "nrhdr", nullptr, nullptr, "scale",
                               "cs_5_0", 0, 0, &cs, &err);
    if (FAILED(hr) || cs == nullptr)
    {
        snprintf(line, sizeof line, "[MGPU][NRHDR] kernel failed to compile: 0x%08X %s",
                 (unsigned)hr, (err != nullptr) ? (const char *)err->GetBufferPointer() : "");
        mgpu::diag::error(line);
        if (err != nullptr) err->Release();
        if (cs != nullptr) cs->Release();
        return false;
    }
    if (err != nullptr) err->Release();

    D3D12_DESCRIPTOR_RANGE rng[2] = {};
    rng[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    rng[0].NumDescriptors = 1;
    rng[0].BaseShaderRegister = 0;
    rng[0].OffsetInDescriptorsFromTableStart = 0;
    rng[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    rng[1].NumDescriptors = 1;
    rng[1].BaseShaderRegister = 0;
    rng[1].OffsetInDescriptorsFromTableStart = 1;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 2;
    rp[0].DescriptorTable.pDescriptorRanges = rng;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.ShaderRegister = 0;
    rp[1].Constants.Num32BitValues = 4;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2;
    rsd.pParameters = rp;

    ID3DBlob *sig = nullptr, *serr = nullptr;
    HRESULT h = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &serr);
    if (serr != nullptr) serr->Release();
    if (SUCCEEDED(h))
    {
        h = dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                     IID_PPV_ARGS(&g_rs));
        sig->Release();
    }
    if (SUCCEEDED(h))
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_rs;
        pd.CS.pShaderBytecode = cs->GetBufferPointer();
        pd.CS.BytecodeLength = cs->GetBufferSize();
        h = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_pso));
    }
    cs->Release();
    if (FAILED(h))
    {
        snprintf(line, sizeof line, "[MGPU][NRHDR] root signature / PSO failed: 0x%08X", (unsigned)h);
        mgpu::diag::error(line);
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = PARITIES * SLOTS_PER_PARITY;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    h = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap));
    if (FAILED(h)) return false;
    g_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

void transition(ID3D12GraphicsCommandList *cl, ID3D12Resource *r,
                D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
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

D3D12_GPU_DESCRIPTOR_HANDLE write_pair(unsigned parity, unsigned first,
                                       ID3D12Resource *srv_res, ID3D12Resource *uav_res)
{
    const SIZE_T slot = (SIZE_T)(parity & 1u) * SLOTS_PER_PARITY + first;
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += slot * g_inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    g_dev->CreateShaderResourceView(srv_res, &sv, h);
    h.ptr += g_inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    g_dev->CreateUnorderedAccessView(uav_res, nullptr, &uv, h);
    D3D12_GPU_DESCRIPTOR_HANDLE g = g_heap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += (UINT64)slot * g_inc;
    return g;
}

void dispatch_scale(ID3D12GraphicsCommandList *cl, unsigned parity, unsigned first,
                    ID3D12Resource *src, ID3D12Resource *dst,
                    D3D12_RESOURCE_STATES *dst_state, unsigned mode, float white_point,
                    unsigned w, unsigned h)
{
    if (cl == nullptr || src == nullptr || dst == nullptr) return;
    transition(cl, dst, *dst_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    *dst_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    const D3D12_GPU_DESCRIPTOR_HANDLE t = write_pair(parity, first, src, dst);
    ID3D12DescriptorHeap *heaps[1] = { g_heap };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_rs);
    cl->SetPipelineState(g_pso);
    cl->SetComputeRootDescriptorTable(0, t);
    struct { unsigned w, h, mode; float wp; } c{ w, h, mode, white_point };
    cl->SetComputeRoot32BitConstants(1, 4, &c, 0);
    cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

    uav_barrier(cl, dst);
    transition(cl, dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    *dst_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
}
} // namespace

bool arm(ID3D12Device *dev, unsigned width, unsigned height,
         unsigned work_w, unsigned work_h, unsigned format)
{
    int mode = 2, white_state = -1;
    read_keys(mode, white_state);
    if (mode == 0)
    {
        if (!g_said_off)
        {
            g_said_off = true;
            mgpu::diag::info("[MGPU][NRHDR] colour bridge OFF (NrHdrScrgb=0). "
                             "The model is fed the caller's values, as before.");
        }
        release_all();
        return false;
    }
    if (format != (unsigned)DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        if (mode == 1)
        {
            if (!g_said_badfmt)
            {
                g_said_badfmt = true;
                char l[300];
                snprintf(l, sizeof l, "[MGPU][NRHDR] colour bridge OFF (NrHdrScrgb=1): format %u is not "
                         "R16G16B16A16_FLOAT (the linear-HDR case this bridge is for).", format);
                mgpu::diag::info(l);
            }
        }
        else if (!g_said_auto_fmt)
        {
            g_said_auto_fmt = true;
            char l[300];
            snprintf(l, sizeof l, "[MGPU][NRHDR] auto: format %u is not R16G16B16A16_FLOAT - the colour "
                     "bridge stays off (this chain is not scRGB).", format);
            mgpu::diag::info(l);
        }
        release_all();
        return false;
    }
    if (dev == nullptr || width == 0u || height == 0u || work_w == 0u || work_h == 0u)
    {
        release_all();
        return false;
    }
    if (g_active.load(std::memory_order_relaxed) && g_dev == dev &&
        g_w == width && g_h == height && g_work_w == work_w && g_work_h == work_h)
        return true;

    release_all();
    g_dev = dev;
    g_w = width; g_h = height; g_work_w = work_w; g_work_h = work_h;
    g_said_off = false; g_said_badfmt = false; g_said_auto_fmt = false;

    HRESULT h = make_tex16(dev, width, height, &g_proxy);
    if (SUCCEEDED(h)) h = make_tex16(dev, work_w, work_h, &g_in_lin);
    if (SUCCEEDED(h)) h = make_tex16(dev, work_w, work_h, &g_out_lin);
    if (FAILED(h) || !build_kernels(dev))
    {
        char l[300];
        snprintf(l, sizeof l, "[MGPU][NRHDR] colour bridge could not be built (0x%08X) - OFF for "
                 "this arm; the model is fed the caller's values.", (unsigned)h);
        mgpu::diag::error(l);
        release_all();
        return false;
    }
    g_proxy_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    g_in_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    g_out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    char l[620];
    const float wp = g_wp.load(std::memory_order_relaxed);
    const unsigned long long bytes =
        (unsigned long long)width * height * 8ull + 2ull * (unsigned long long)work_w * work_h * 8ull;
    snprintf(l, sizeof l,
             "[MGPU][NRHDR] COLOUR BRIDGE ON: fmt=%u %ux%u, work=%ux%u, white=%.1f nits -> "
             "scene/%.4f; proxy = sRGB(SoftKnee(scene/wp)), decode = sRGB^-1(proxy) * wp; "
             "%llu MB. The model sees a display-referred proxy; the composite's anchor stays "
             "linear and the model's input and output are decoded back before the residual is "
             "composed. (NrHdrScrgb=%s)",
             format, width, height, work_w, work_h, (double)wp * 80.0, (double)wp,
             bytes / (1024ull * 1024ull), (mode == 2) ? "auto" : "1");
    mgpu::diag::info(l);
    if (white_state == 0)
        mgpu::diag::warn("[MGPU][NRHDR] NrHdrWhiteNits out of range 80..1000 - the default 203 "
                         "(scale 2.5375) is used.");
    g_active.store(true, std::memory_order_release);
    return true;
}

bool ready(unsigned work_w, unsigned work_h)
{
    return g_active.load(std::memory_order_relaxed) &&
           g_work_w == work_w && g_work_h == work_h;
}

bool armed()
{
    return g_active.load(std::memory_order_relaxed);
}

void encode(ID3D12GraphicsCommandList *cl, unsigned parity, ID3D12Resource *src)
{
    if (!g_active.load(std::memory_order_relaxed)) return;
    dispatch_scale(cl, parity, 0u, src, g_proxy, &g_proxy_state, 0u,
                   g_wp.load(std::memory_order_relaxed), g_w, g_h);
}

void decode_input(ID3D12GraphicsCommandList *cl, unsigned parity, ID3D12Resource *src)
{
    if (!g_active.load(std::memory_order_relaxed)) return;
    dispatch_scale(cl, parity, 2u, src, g_in_lin, &g_in_state, 1u,
                   g_wp.load(std::memory_order_relaxed), g_work_w, g_work_h);
}

void decode_output(ID3D12GraphicsCommandList *cl, unsigned parity, ID3D12Resource *src)
{
    if (!g_active.load(std::memory_order_relaxed)) return;
    dispatch_scale(cl, parity, 4u, src, g_out_lin, &g_out_state, 1u,
                   g_wp.load(std::memory_order_relaxed), g_work_w, g_work_h);
}

void set_white_nits(float nits)
{
    if (nits < 80.0f) nits = 80.0f;
    if (nits > 1000.0f) nits = 1000.0f;
    g_wp.store(nits / 80.0f, std::memory_order_relaxed);
}

float white_nits()
{
    return g_wp.load(std::memory_order_relaxed) * 80.0f;
}

ID3D12Resource *proxy()       { return g_proxy; }
ID3D12Resource *linear_input()  { return g_in_lin; }
ID3D12Resource *linear_output() { return g_out_lin; }

void release()
{
    release_all();
    g_said_off = false;
    g_said_badfmt = false;
    g_said_auto_fmt = false;
}
} // namespace mgpu::nrhdr
