// MGPU Bridge - adapter enumeration and selection (T2)
//
// Brief section 06, four rules. The gates are evaluated in an order that is
// safe under partial application - every gate can only withhold a selection,
// never cause a wrong one:
//
//   [rule 2] the game LUID gate, first: a selection may proceed only from
//            the swapchain-derived game LUID (the device
//            CreateSwapChainForHwnd was called on). UE5's probe devices make
//            the first init_device untrustworthy - one run captured a
//            *software adapter* as the game LUID. init_device captures a
//            provisional value that the swapchain value overrides.
//   [rule 3] the software filter: an adapter is software if it carries
//            DXGI_ADAPTER_FLAG_SOFTWARE *or* reports Microsoft's vendor id
//            0x1414. The flag alone is not sufficient - a rig run enumerated
//            two "Microsoft Basic Render Driver" adapters with identical
//            vendor, device id and memory reporting different Flags in the
//            same session (0x0 and 0x2), so an unflagged WARP survived the
//            filter and made the tiebreak ambiguous. Software adapters are
//            still enumerated and logged (Flags in hex, VendorId and
//            DedicatedVideoMemory); they simply cannot be selected.
//            DedicatedVideoMemory is logged and never filtered on -
//            integrated GPUs legitimately report zero.
//   [rule 4] the output count: logged for every adapter; consulted only as a
//            tiebreak when more than two hardware adapters exist. It is never
//            the primary discriminator - this project's topology puts the
//            display on the target card.
//   [rule 1] refuse rather than guess, last: exactly one candidate or
//            nothing. Listed first in the brief because it replaces the old
//            last-in-enum-order fallback and governs every non-unanimous
//            outcome; it is the final gate before a selection is committed.
//
// The binding keys on the LUID, never the enumeration index (index order is
// not stable across driver restarts). The selected IDXGIAdapter1 is held
// AddRef'd from the enumeration itself - T3's D3D12CreateDevice takes that
// pointer directly, so no LUID re-resolution is needed.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>   // IDXGIFactory4 (EnumAdapters1 is inherited from
                      // IDXGIFactory1; the spec names factory 4) and the
                      // DXGI 1.4 surface this file calls: IDXGIAdapter3 and
                      // its QueryVideoMemoryInfo (DXGI_QUERY_VIDEO_MEMORY_INFO,
                      // DXGI_MEMORY_SEGMENT_GROUP - all declared in dxgi1_4.h,
                      // not dxgi1_3.h)
#include <reshade.hpp>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "adapter.hpp"
#include "adapter_selection.hpp"
#include "diag.hpp"
#include "mgpu_ini_parser.hpp"   // R269: the Display= key

// get_native() returns uint64_t: unwrapping it to ID3D12Device * needs
// reinterpret_cast, not static_cast (integer to pointer is only
// reinterpret_cast). GetAdapterLuid() takes no parameters and returns the
// LUID by value - there is no SUCCEEDED to check.

namespace mgpu::adapter
{
namespace
{
    struct entry
    {
        IDXGIAdapter1 *adapter = nullptr;   // AddRef'd by EnumAdapters1
        LUID luid{};
        UINT flags = 0;
        UINT vendor_id = 0;
        UINT device_id = 0;
        UINT subsys_id = 0;      // R301: evidence and pin matching, never a rule
        UINT revision = 0;
        UINT64 dedicated_vram = 0;          // bytes, DXGI_ADAPTER_DESC1
        UINT outputs = 0;
        bool has_vmem_info = false;
        // Diagnostics only (QueryVideoMemoryInfo, LOCAL segment): this
        // process's usage on this adapter. Multi-GB where the game renders,
        // near-zero elsewhere. Nothing below reads these back into the
        // candidate logic - they must not influence the selection.
        UINT64 vram_budget = 0;
        UINT64 vram_current_usage = 0;
        UINT64 vram_avail_reservation = 0;
        UINT64 vram_cur_reservation = 0;
        char desc[128]{};
    };

    struct state
    {
        std::atomic<bool> initialised{false};
        HANDLE ready = nullptr;             // manual-reset event
        std::mutex cs;
        std::vector<entry> table;
        bool table_enumerated = false;      // sticky: first successful pass
        bool provisional_known = false;     // first init_device's LUID
        LUID provisional_luid{};
        bool decided = false;               // selected or terminally refused
        selection_result result;
        // P7.10. When the last swapchain event arrived, and how many of them
        // named a device that was not d3d12.
        //
        // The first exists for AutoArm. The stream is armed once against the
        // game's swapchain as it stands at that instant - source size, format,
        // row pitch and the shared heap are all fixed then - and a game that
        // rebuilds its swapchain afterwards leaves the consumer bound to an
        // arrangement that no longer exists. A rig log caught exactly that: a
        // ResizeBuffers on the game's chain, and a second later a continuous run
        // of DROPPED and REORDERED seals. Anything that arms by itself has to
        // wait for this to go quiet first.
        //
        // The second is how the panel can tell a D3D11 or Vulkan title from a
        // D3D12 one that simply has not reached its swapchain yet. Without it
        // the only honest thing the UI can say is "waiting", forever.
        std::atomic<unsigned long long> last_sc_ms{0};
        // R174. THE SECOND CLOCK, AND WHY THERE HAS TO BE ONE.
        //
        // last_sc_ms above is stamped for EVERY swapchain event, before any
        // filtering, because AutoArm's question is "did the presentation
        // setup change" and the bridge's own present chain changing counts.
        // R170 asked a DIFFERENT question of the same value - "is the GAME
        // mid-teardown" - and got a wrong answer for it on the Cyberpunk
        // control run: the bridge's own P7.1 resize stamped the clock and
        // stood the producer still for 500 ms immediately after arm. That is
        // the R33 size-band defect again, a clock correct for the consumer
        // that asked for it and reused by a second consumer with a different
        // question. So the second consumer gets its own stamp, written only
        // where the event's LUID is the game's.
        std::atomic<unsigned long long> last_game_sc_ms{0};
        // R182/R184. The GAME adapter, resolved once and held, plus a count of
        // the swapchain events that were its own. Both exist because the only
        // vmem numbers in any log today are from the T2 enumeration at startup
        // and the only swapchain count is a grep. Neither is readable while a
        // session is running, which is when the question is asked.
        IDXGIAdapter3 *game_ad3 = nullptr;
        std::atomic<unsigned> game_sc_events{0};
        std::atomic<unsigned> non_d3d12_sc{0};
    };

    // ---- R301: THE ADD-ON'S OWN mgpu.ini, READ ONCE ----
    //
    // Both key readers below (Display=, and the BridgeAdapter* pins) come
    // through here, so the two can never disagree about which file they read.
    // "Once" is safe because a selection is one-shot: try_select_locked is
    // guarded by S.decided and never runs twice.
    const char *ini_text(size_t *out_len)
    {
        static char buf[mgpu::config::MAX_BYTES + 2u];
        static size_t len = 0;
        static std::once_flag once;
        std::call_once(once, [] {
            wchar_t path[MAX_PATH * 2] = {};
            HMODULE h = nullptr;
            static const int anchor = 0;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(&anchor), &h) || h == nullptr)
                return;
            const DWORD got = GetModuleFileNameW(h, path, MAX_PATH * 2);
            if (got == 0 || got >= MAX_PATH * 2) return;
            wchar_t *sl = wcsrchr(path, L'\\');
            if (sl == nullptr) return;
            sl[1] = L'\0';
            wcscat_s(path, L"mgpu.ini");
            FILE *f = nullptr;
            if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return;
            const size_t r = fread(buf, 1, mgpu::config::MAX_BYTES + 1u, f);
            fclose(f);
            if (r > mgpu::config::MAX_BYTES) { buf[0] = '\0'; return; }
            buf[r] = '\0';
            len = r;
        });
        if (len == 0) return nullptr;
        if (out_len != nullptr) *out_len = len;
        return buf;
    }

    // R301. GDI display name -> kernel adapter LUID. Declared once here
    // because two callers need it: the Display= key below, and the active-
    // display owner collection (which asks the same question of every path).
    struct kmt_open_gdi
    {
        WCHAR DeviceName[32];
        UINT hAdapter;
        LUID AdapterLuid;
        UINT VidPnSourceId;
    };
    typedef LONG (WINAPI *pfn_kmt_open_gdi)(kmt_open_gdi *);

    // ---- R269: Display= - THE DISPLAY THE USER CHOSE, AND THE CARD BEHIND IT ----
    //
    // LAUNCHER_LEDGER stage 4. The launcher writes Display=\\.\DISPLAYn (and
    // DisplayName= beside it) into mgpu.ini. ABSENT = this function returns
    // false and selection runs exactly as it always has. Present: the GDI
    // name is resolved by the kernel's own display -> adapter mapping
    // (D3DKMTOpenAdapterFromGdiDisplayName; R265/SK-44 showed it follows the
    // cable where DXGI's output count follows the composition owner). The
    // LUID it returns is in the namespace this table binds on. What the
    // caller does with it: that adapter takes the neural load if it is a
    // candidate; if it is the game's own card, selection refuses and says
    // what to change; if it is no candidate (an iGPU), selection refuses too.
    bool read_display_key(LUID &out, char *gdi_utf8, size_t gdi_n, char *why, size_t why_n)
    {
        size_t text_len = 0;
        const char *text = ini_text(&text_len);
        if (text == nullptr) return false;
        const char *v = mgpu::config::find(text, text_len, "Display");
        if (v == nullptr) return false;
        char gdi[64] = {};
        size_t n = 0;
        while (v[n] != '\0' && v[n] != '\r' && v[n] != '\n' && n < sizeof gdi - 1) { gdi[n] = v[n]; ++n; }
        while (n > 0 && (gdi[n - 1] == ' ' || gdi[n - 1] == '\t')) gdi[--n] = '\0';
        if (n == 0) return false;   // "Display=" with nothing after it: as absent
        strncpy(gdi_utf8, gdi, gdi_n - 1); gdi_utf8[gdi_n - 1] = '\0';

        struct kmt_close { UINT hAdapter; };
        typedef LONG (WINAPI *pfn_kmt_close)(const kmt_close *);
        HMODULE g = GetModuleHandleW(L"gdi32.dll");
        pfn_kmt_open_gdi p_open = g ? reinterpret_cast<pfn_kmt_open_gdi>(
            reinterpret_cast<void *>(GetProcAddress(g, "D3DKMTOpenAdapterFromGdiDisplayName"))) : nullptr;
        pfn_kmt_close p_close = g ? (pfn_kmt_close)(void *)GetProcAddress(g, "D3DKMTCloseAdapter") : nullptr;
        if (p_open == nullptr) { snprintf(why, why_n, "D3DKMTOpenAdapterFromGdiDisplayName did not resolve"); return false; }
        kmt_open_gdi ko{};
        MultiByteToWideChar(CP_UTF8, 0, gdi, -1, ko.DeviceName, 32);
        const LONG ks = p_open(&ko);
        if (ks != 0) { snprintf(why, why_n, "the kernel does not know a display named \"%s\" (status 0x%08lX) - is it still connected and active?", gdi, (unsigned long)ks); return false; }
        out = ko.AdapterLuid;
        if (p_close) { kmt_close kc{ ko.hAdapter }; p_close(&kc); }
        why[0] = '\0';
        return true;
    }

    // ---- R301: THE ONE FACT A CLONED DISPLAY ADAPTER CANNOT COPY ----
    //
    // Measured 2026-12-02 on this project's own rig, with a virtual display
    // driver installed: DXGI enumerated a third adapter that reported the
    // same vendor 0x10DE, device 0x2C05, SubSysId, Revision, 15995 MB of
    // dedicated VRAM and even the same description as the real second card,
    // and D3D12CreateDevice SUCCEEDED on it. Every identity field the add-on
    // could read was identical. The kernel, however, reports its
    // D3DKMT_ADAPTERADDRESS as the all-ones sentinel, because the device is
    // enumerated on the ROOT\DISPLAY bus rather than on PCI - see
    // 70_tools\select_probe (the same structs, from the SDK header, printing
    // 1:0:0 / 2:0:0 for the two real cards and 4294967295:65535:65535 for
    // the clone and for WARP).
    //
    // Declared here rather than included: d3dkmthk.h lives in the WDK/shared
    // SDK tree, and the add-on otherwise has no dependency on it. The layouts
    // are the documented ones and were verified against the SDK header by the
    // probe above; only the three calls and one struct are needed.
    struct kmt_open_luid { LUID AdapterLuid; UINT hAdapter; };
    struct kmt_close_adapter { UINT hAdapter; };
    struct kmt_query { UINT hAdapter; UINT type; void *data; UINT bytes; };
    struct kmt_address { UINT bus; UINT device; UINT function; };
    typedef LONG (WINAPI *pfn_kmt_open_luid)(kmt_open_luid *);
    typedef LONG (WINAPI *pfn_kmt_close_adapter)(const kmt_close_adapter *);
    typedef LONG (WINAPI *pfn_kmt_query)(const kmt_query *);

    struct kmt_api
    {
        pfn_kmt_open_luid open = nullptr;
        pfn_kmt_close_adapter close = nullptr;
        pfn_kmt_query query = nullptr;
    };

    const kmt_api &kmt()
    {
        static const kmt_api api = [] {
            kmt_api a{};
            HMODULE g = GetModuleHandleW(L"gdi32.dll");
            if (g != nullptr)
            {
                a.open = reinterpret_cast<pfn_kmt_open_luid>(
                    reinterpret_cast<void *>(GetProcAddress(g, "D3DKMTOpenAdapterFromLuid")));
                a.close = reinterpret_cast<pfn_kmt_close_adapter>(
                    reinterpret_cast<void *>(GetProcAddress(g, "D3DKMTCloseAdapter")));
                a.query = reinterpret_cast<pfn_kmt_query>(
                    reinterpret_cast<void *>(GetProcAddress(g, "D3DKMTQueryAdapterInfo")));
            }
            return a;
        }();
        return api;
    }

    // TRUE only when the kernel POSITIVELY reports a bus address. `known`
    // separates "the query could not run" (leave the adapter physical) from
    // "the query ran and said there is no bus" (a display-only adapter).
    bool query_bus_address(LUID luid, unsigned &bus, unsigned &device, unsigned &function, bool &known)
    {
        known = false;
        const kmt_api &a = kmt();
        if (a.open == nullptr || a.close == nullptr || a.query == nullptr)
            return false;
        kmt_open_luid o{};
        o.AdapterLuid = luid;
        if (a.open(&o) != 0)
            return false;
        kmt_address addr{};
        kmt_query q{};
        q.hAdapter = o.hAdapter;
        q.type = 6u;   // KMTQAITYPE_ADAPTERADDRESS
        q.data = &addr;
        q.bytes = static_cast<UINT>(sizeof addr);
        const LONG qs = a.query(&q);
        kmt_close_adapter c{};
        c.hAdapter = o.hAdapter;
        a.close(&c);
        if (qs != 0)
            return false;
        known = true;
        bus = addr.bus;
        device = addr.device;
        function = addr.function;
        return !(bus == 0xFFFFFFFFu && device == 0xFFFFu && function == 0xFFFFu);
    }

    // ---- R301: WHICH ADAPTERS DRIVE AN ACTIVE DISPLAY ----
    struct display_owner_sets
    {
        std::vector<LUID> ccd;      // QueryDisplayConfig sourceInfo.adapterId
        std::vector<LUID> kernel;   // D3DKMTOpenAdapterFromGdiDisplayName on the path's GDI name
        bool ccd_ok = false;
        bool kernel_ok = false;
    };

    void collect_display_owners(display_owner_sets &out)
    {
        UINT32 npaths = 0, nmodes = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &npaths, &nmodes) != ERROR_SUCCESS)
            return;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(npaths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(nmodes);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &npaths, paths.data(), &nmodes,
                               modes.data(), nullptr) != ERROR_SUCCESS)
            return;
        out.ccd_ok = true;

        HMODULE g = GetModuleHandleW(L"gdi32.dll");
        pfn_kmt_open_gdi p_open = g != nullptr
            ? reinterpret_cast<pfn_kmt_open_gdi>(
                  reinterpret_cast<void *>(GetProcAddress(g, "D3DKMTOpenAdapterFromGdiDisplayName")))
            : nullptr;
        pfn_kmt_close_adapter p_close = kmt().close;

        for (UINT32 i = 0; i < npaths; ++i)
        {
            out.ccd.push_back(paths[i].sourceInfo.adapterId);

            if (p_open == nullptr || p_close == nullptr)
                continue;
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
            src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src.header.size = sizeof src;
            src.header.adapterId = paths[i].sourceInfo.adapterId;
            src.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS)
                continue;
            kmt_open_gdi ko{};
            wcsncpy_s(ko.DeviceName, src.viewGdiDeviceName, _TRUNCATE);
            if (p_open(&ko) != 0)
                continue;
            out.kernel.push_back(ko.AdapterLuid);
            out.kernel_ok = true;
            kmt_close_adapter kc{};
            kc.hAdapter = ko.hAdapter;
            p_close(&kc);
        }
    }

    // ---- R301: THE EXPLICIT PIN KEYS ----
    struct pin_keys
    {
        mgpu::adapter::pin_spec spec;
        bool malformed = false;
        char why[240] = {};
        char name[96] = {};
    };

    bool parse_hex32(const char *s, unsigned &out)
    {
        if (s == nullptr) return false;
        while (*s == ' ' || *s == '\t') ++s;
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
        unsigned value = 0;
        size_t digits = 0;
        for (; *s != '\0' && *s != '\r' && *s != '\n' && *s != ' ' && *s != '\t' && *s != ';'; ++s)
        {
            int d;
            const char c = *s;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return false;
            value = (value << 4) | static_cast<unsigned>(d);
            if (++digits > 8) return false;
        }
        if (digits == 0) return false;
        out = value;
        return true;
    }

    bool copy_key_value(const char *text, size_t len, const char *key, char *dst, size_t cap)
    {
        const char *v = mgpu::config::find(text, len, key);
        if (v == nullptr) return false;
        size_t i = 0;
        while (v[i] != '\0' && v[i] != '\r' && v[i] != '\n' && i + 1 < cap)
        {
            dst[i] = v[i];
            ++i;
        }
        while (i > 0 && (dst[i - 1] == ' ' || dst[i - 1] == '\t')) --i;
        dst[i] = '\0';
        return i > 0;
    }

    void read_pin_keys(pin_keys &k)
    {
        size_t len = 0;
        const char *text = ini_text(&len);
        if (text == nullptr) return;

        char luid_txt[64] = {}, subsys_txt[32] = {}, name_txt[96] = {};
        const bool has_luid = copy_key_value(text, len, "BridgeAdapterLuid", luid_txt, sizeof luid_txt);
        const bool has_subsys = copy_key_value(text, len, "BridgeAdapterSubSys", subsys_txt, sizeof subsys_txt);
        const bool has_name = copy_key_value(text, len, "BridgeAdapterNameContains", name_txt, sizeof name_txt);
        if (!has_luid && !has_subsys && !has_name)
            return;

        k.spec.present = true;

        if (has_luid)
        {
            // "0xHIGH-0xLOW" exactly as the log prints it, or just the low
            // part (the high part of a LUID is 0 on every machine seen so far,
            // but it is compared, never assumed).
            char hi[32] = {}, lo[32] = {};
            const char *dash = std::strchr(luid_txt, '-');
            size_t hl = dash != nullptr ? static_cast<size_t>(dash - luid_txt) : 0;
            if (hl >= sizeof hi) hl = sizeof hi - 1;
            if (dash != nullptr)
            {
                std::memcpy(hi, luid_txt, hl);
                hi[hl] = '\0';
                strncpy_s(lo, sizeof lo, dash + 1, _TRUNCATE);
            }
            else
                strncpy_s(lo, sizeof lo, luid_txt, _TRUNCATE);

            unsigned h = 0, l = 0;
            const bool ok = (dash == nullptr || parse_hex32(hi, h)) && parse_hex32(lo, l);
            if (!ok)
            {
                k.malformed = true;
                snprintf(k.why, sizeof k.why,
                         "BridgeAdapterLuid=\"%s\" is not hex of the form 0xHIGH-0xLOW or 0xLOW", luid_txt);
                return;
            }
            k.spec.has_luid = true;
            k.spec.luid.HighPart = static_cast<LONG>(h);
            k.spec.luid.LowPart = static_cast<DWORD>(l);
        }

        if (has_subsys)
        {
            unsigned s = 0;
            if (!parse_hex32(subsys_txt, s))
            {
                k.malformed = true;
                snprintf(k.why, sizeof k.why,
                         "BridgeAdapterSubSys=\"%s\" is not a hex 32-bit value", subsys_txt);
                return;
            }
            k.spec.has_subsys = true;
            k.spec.subsys = s;
        }

        if (has_name)
        {
            strncpy_s(k.name, sizeof k.name, name_txt, _TRUNCATE);
            k.spec.name_contains = k.name;
        }
    }

    state &st()
    {
        static state s;
        return s;
    }

    // The CAS alone published `initialised = true` before `ready` was
    // assigned, so a thread that lost the race could read a null handle from
    // ready_event() while the winner was still inside CreateEventW. Ordering
    // by argument (game thread first) is not a guarantee once the bridge
    // thread exists. std::call_once closes it: every caller blocks until the
    // handle is written.
    std::once_flag g_init_once;

    void ensure_init()
    {
        std::call_once(g_init_once, [] {
            st().ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            st().initialised.store(true, std::memory_order_release);
        });
    }

    bool luid_eq(const LUID &a, const LUID &b)
    {
        return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
    }

    // R301. The decision's name, for one [T2p] line. Pure text: the policy
    // decides, this says which layer decided.
    const char *decision_name(choice_result::decision d)
    {
        switch (d)
        {
        case choice_result::decision::pin:            return "pin";
        case choice_result::decision::physical:       return "physical-bus";
        case choice_result::decision::display_owner:  return "display-owner";
        case choice_result::decision::outputs:        return "outputs";
        case choice_result::decision::single:         return "single-candidate";
        case choice_result::decision::none:
        default:                                      return "none";
        }
    }

    // Enumerate the full adapter table. Caller holds S.cs. The VRAM figures
    // are diagnostics only (brief: "must not influence selection") - they
    // are logged and stored, and the selection logic never reads them.
    bool enumerate_table_locked(state &S)
    {
        IDXGIFactory4 *factory = nullptr;
        const HRESULT hr = CreateDXGIFactory2(0, __uuidof(IDXGIFactory4),
                                              reinterpret_cast<void **>(&factory));
        if (FAILED(hr) || factory == nullptr)
        {
            char line[192];
            snprintf(line, sizeof line,
                     "[MGPU][T2] CreateDXGIFactory2 hr=0x%08X - enumeration impossible this pass; "
                     "selection deferred until a later device event retries",
                     (unsigned)hr);
            mgpu::diag::error(line);
            if (factory != nullptr)
                factory->Release();
            return false;
        }

        S.table.clear();
        for (UINT i = 0;; ++i)
        {
            IDXGIAdapter1 *ad1 = nullptr;
            if (FAILED(factory->EnumAdapters1(i, &ad1)))
                break;   // DXGI_ERROR_NOT_FOUND: table exhausted
            entry e;
            e.adapter = ad1;
            DXGI_ADAPTER_DESC1 d{};
            ad1->GetDesc1(&d);
            e.luid = d.AdapterLuid;
            e.flags = d.Flags;
            e.vendor_id = d.VendorId;
            e.device_id = d.DeviceId;
            e.subsys_id = d.SubSysId;
            e.revision = d.Revision;
            e.dedicated_vram = static_cast<UINT64>(d.DedicatedVideoMemory);

            // Output count: logged for every adapter; a rule 4 tiebreak
            // input only when more than two hardware adapters are present.
            // Never the primary discriminator.
            IDXGIAdapter *ad0 = nullptr;
            if (SUCCEEDED(ad1->QueryInterface(__uuidof(IDXGIAdapter),
                                              reinterpret_cast<void **>(&ad0))))
            {
                IDXGIOutput *out = nullptr;
                while (SUCCEEDED(ad0->EnumOutputs(e.outputs, &out)))
                {
                    out->Release();
                    ++e.outputs;
                }
                ad0->Release();
            }

            // Diagnostics only: this process's VRAM usage on this adapter.
            // Expected multi-GB on the adapter the game renders on and
            // near-zero on every other one - it identifies the game's
            // adapter independently of output counts.
            IDXGIAdapter3 *ad3 = nullptr;
            if (SUCCEEDED(ad1->QueryInterface(__uuidof(IDXGIAdapter3),
                                              reinterpret_cast<void **>(&ad3))))
            {
                DXGI_QUERY_VIDEO_MEMORY_INFO vmem{};
                if (SUCCEEDED(ad3->QueryVideoMemoryInfo(0,
                                    DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmem)))
                {
                    e.has_vmem_info = true;
                    e.vram_budget = vmem.Budget;
                    e.vram_current_usage = vmem.CurrentUsage;
                    e.vram_avail_reservation = vmem.AvailableForReservation;
                    e.vram_cur_reservation = vmem.CurrentReservation;
                }
                ad3->Release();
            }

            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1,
                                e.desc, 127, nullptr, nullptr);
            e.desc[127] = '\0';
            S.table.push_back(e);

            // ---- R141: THE DRIVER VERSION, HERE, WHERE THE ADAPTER IS ----
            //
            // It has only ever existed in nvngx.log, which is a SEPARATE FILE
            // a reporter may not send and which nothing in ReShade.log points
            // at. Establishing "which driver was this run on" cost a round
            // trip more than once during issue 15, and on the one occasion it
            // mattered - a device hang that appeared on 616.92 and not on
            // 616.64 - it was the whole question.
            //
            // CheckInterfaceSupport(IDXGIDevice) returns the user-mode driver
            // version as a packed LARGE_INTEGER. It is the documented way and
            // it costs one call per adapter, once. A failure is not an error:
            // some adapters legitimately do not answer, and 0.0.0.0 says so
            // rather than pretending.
            unsigned dv[4] = {0, 0, 0, 0};
            if (S.table.back().adapter != nullptr)
            {
                LARGE_INTEGER umd{};
                if (SUCCEEDED(S.table.back().adapter->CheckInterfaceSupport(
                        __uuidof(IDXGIDevice), &umd)))
                {
                    dv[0] = (unsigned)((umd.QuadPart >> 48) & 0xFFFF);
                    dv[1] = (unsigned)((umd.QuadPart >> 32) & 0xFFFF);
                    dv[2] = (unsigned)((umd.QuadPart >> 16) & 0xFFFF);
                    dv[3] = (unsigned)( umd.QuadPart        & 0xFFFF);
                }
            }

            char line[512];
            snprintf(line, sizeof line,
                     "[MGPU][T2] adapter[%u] driver=%u.%u.%u.%u luid=0x%08X-0x%08X flags=0x%X vendor=0x%04X "
                     "device=0x%04X dedicated_vram=%lluMB outputs=%u desc=\"%s\"",
                     i, dv[0], dv[1], dv[2], dv[3],
                     (unsigned)e.luid.HighPart, (unsigned)e.luid.LowPart,
                     (unsigned)e.flags, (unsigned)e.vendor_id, (unsigned)e.device_id,
                     (unsigned long long)(e.dedicated_vram / (1024ull * 1024ull)),
                     (unsigned)e.outputs, e.desc);
            mgpu::diag::info(line);
            if (e.has_vmem_info)
            {
                snprintf(line, sizeof line,
                         "[MGPU][T2] adapter[%u] vmem(local) budget=%lluMB current_usage=%lluMB "
                         "avail_reservation=%lluMB current_reservation=%lluMB "
                         "(diagnostic only - this process's usage on this adapter)",
                         i,
                         (unsigned long long)(e.vram_budget / (1024ull * 1024ull)),
                         (unsigned long long)(e.vram_current_usage / (1024ull * 1024ull)),
                         (unsigned long long)(e.vram_avail_reservation / (1024ull * 1024ull)),
                         (unsigned long long)(e.vram_cur_reservation / (1024ull * 1024ull)));
                mgpu::diag::info(line);
            }
        }

        factory->Release();
        if (S.table.empty())
        {
            mgpu::diag::error("[MGPU][T2] zero adapters enumerated - no selection possible; "
                              "a later device event will retry");
            return false;
        }
        S.table_enumerated = true;
        return true;
    }

    // The selection pipeline. Caller holds S.cs. Runs at most once: it
    // decides (selects or terminally refuses), sets S.decided, and signals
    // the ready event. A deferral returns without a decision - the ready
    // event stays unset and a later event may complete the selection.
    void try_select_locked(state &S)
    {
        if (S.decided)
            return;
        // [rule 2] the gate: the swapchain-derived game LUID is the only
        // value a selection may proceed from. No swapchain yet -> refuse to
        // select (a deferral, not a terminal refusal).
        if (!S.result.game_luid_from_swapchain)
            return;
        if (!S.table_enumerated)
            return;   // the failure was logged at the enumeration site

        // == the swapchain LUID, by the gate above.
        const LUID game = S.result.game_luid;

        char line[700];   // R269: the Display= refusal lines are long

        // [rule 3] the software filter, plus exclusion of the game's own
        // adapter (a LUID match, never an index match).
        std::vector<size_t> hw;     // hardware adapters
        std::vector<size_t> cand;   // of those, luid != the game LUID
        std::vector<choice_input> policy;
        policy.reserve(S.table.size());

        // ---- R301: THE TWO KERNEL FACTS, ASKED ONCE ----
        //
        // `display_owners` answers "which adapters drive an active display"
        // in the kernel's own namespace: QueryDisplayConfig gives the path,
        // D3DKMTOpenAdapterFromGdiDisplayName on that path's GDI name gives
        // the adapter the monitor is CABLEd to. The CCD adapter id is kept as
        // a second source and used only if the kernel call resolves nothing,
        // because a cloned display adapter can appear in one and not the
        // other and the kernel side is the one that follows the cable.
        display_owner_sets owners;
        collect_display_owners(owners);
        {
            snprintf(line, sizeof line,
                     "[MGPU][T2p] display owners: CCD=%zu path(s) adapter(s), kernel=%zu resolved%s - "
                     "the kernel mapping (D3DKMTOpenAdapterFromGdiDisplayName) is the one used; it "
                     "follows the cable, CCD's adapter id follows composition",
                     owners.ccd.size(), owners.kernel.size(),
                     owners.kernel_ok ? "" : " (kernel unresolved - falling back to the CCD ids)");
            mgpu::diag::info(line);
        }
        for (const LUID &l : owners.kernel.empty() ? owners.ccd : owners.kernel)
        {
            snprintf(line, sizeof line, "[MGPU][T2p] display owner luid=0x%08X-0x%08X",
                     (unsigned)l.HighPart, (unsigned)l.LowPart);
            mgpu::diag::info(line);
        }

        // R301. The explicit pin, read before any rule so that a pin that
        // cannot be honoured refuses instead of quietly becoming a suggestion.
        pin_keys pins;
        read_pin_keys(pins);
        if (pins.spec.present && !pins.malformed)
        {
            char pin_luid[48] = "any";
            char pin_subsys[16] = "any";
            if (pins.spec.has_luid)
                snprintf(pin_luid, sizeof pin_luid, "0x%08X-0x%08X",
                         (unsigned)pins.spec.luid.HighPart, (unsigned)pins.spec.luid.LowPart);
            if (pins.spec.has_subsys)
                snprintf(pin_subsys, sizeof pin_subsys, "0x%08X", pins.spec.subsys);
            snprintf(line, sizeof line,
                     "[MGPU][T2p] pin present in mgpu.ini: luid=%s subsys=%s name_contains=%s - "
                     "exactly one candidate must match ALL of them, and a pin that matches none "
                     "or several refuses instead of falling back to the rules",
                     pin_luid, pin_subsys, pins.spec.name_contains != nullptr ? pins.spec.name_contains : "any");
            mgpu::diag::info(line);
        }
        if (pins.malformed)
        {
            snprintf(line, sizeof line,
                     "[MGPU][T2p] REFUSING: %s. Fix the key in mgpu.ini, or remove it and let the "
                     "rules choose (the [T2c] lines below list every candidate).", pins.why);
            mgpu::diag::error(line);
        }

        for (size_t i = 0; i < S.table.size(); ++i)
        {
            // The flag is not reliable on its own - see the rule 3 note at
            // the top of this file. Vendor 0x1414 is Microsoft, which ships
            // no hardware GPU, so it is the backstop that catches an
            // unflagged WARP / Basic Render Driver / virtual adapter.
            // Never gate on dedicated_vram == 0: integrated GPUs report zero.
            const bool is_software =
                (S.table[i].flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
                S.table[i].vendor_id == 0x1414;

            // R131. The neural stage is DLSS Neural Rendering and it needs an
            // NVIDIA adapter. 0x10DE is NVIDIA. Anything else is real
            // hardware that could never have run the stage, so it is
            // enumerated, logged, and never a candidate - the same contract
            // `software` has had since rule 3, with its own line because
            // calling an AMD iGPU "software" in a log would be a lie.
            const bool neural_capable = (S.table[i].vendor_id == 0x10DE);

            // R301. The physical-bus question, asked per adapter. `physical`
            // stays true unless the kernel ANSWERED and the answer was the
            // all-ones sentinel - an unavailable query must never demote a
            // real card. `owner` is looked up in the kernel set when it
            // resolved anything, in the CCD set otherwise.
            unsigned bus = 0, bus_device = 0, bus_function = 0;
            bool bus_known = false;
            const bool on_bus = query_bus_address(S.table[i].luid, bus, bus_device, bus_function, bus_known);
            const bool physical = !(bus_known && !on_bus);
            const std::vector<LUID> &owner_set = owners.kernel_ok ? owners.kernel : owners.ccd;
            bool owner = false;
            for (const LUID &l : owner_set)
                if (luid_eq(l, S.table[i].luid)) { owner = true; break; }

            policy.push_back({S.table[i].luid, is_software, S.table[i].outputs,
                              neural_capable, physical, owner,
                              S.table[i].subsys_id, S.table[i].revision, S.table[i].desc});
            if (is_software)
            {
                snprintf(line, sizeof line,
                         "[MGPU][T2] adapter[%zu] rejected as software (flags=0x%X vendor=0x%04X) "
                         "- enumerated and logged, never selectable",
                         i, (unsigned)S.table[i].flags, (unsigned)S.table[i].vendor_id);
                mgpu::diag::info(line);
                continue;
            }
            hw.push_back(i);
            if (!neural_capable)
            {
                snprintf(line, sizeof line,
                         "[MGPU][T2] adapter[%zu] not neural-capable (vendor=0x%04X, not NVIDIA "
                         "0x10DE) - real hardware, counted as a GPU, never a candidate. DLSS "
                         "Neural Rendering does not run here, so selecting it could only fail "
                         "later. A display attached to this adapter is fine and is ignored by "
                         "the rule 4 tiebreak.",
                         i, (unsigned)S.table[i].vendor_id);
                mgpu::diag::info(line);
                continue;
            }
            if (!luid_eq(S.table[i].luid, game))
            {
                cand.push_back(i);

                // R301. The evidence line. Deliberately NOT folded into the
                // [T2] adapter[] line above: that one has parsers and its
                // schema does not change. SubSysId and Revision are printed
                // because a reporter's virtual-display clone carries the same
                // ones as the real card - which is the fact that rules them
                // out as a tiebreak and makes the bus address the honest one.
                char bus_text[48];
                if (!bus_known)
                    snprintf(bus_text, sizeof bus_text, "unknown");
                else if (on_bus)
                    snprintf(bus_text, sizeof bus_text, "%u:%u:%u", bus, bus_device, bus_function);
                else
                    snprintf(bus_text, sizeof bus_text, "none");
                snprintf(line, sizeof line,
                         "[MGPU][T2c] candidate adapter[%zu] luid=0x%08X-0x%08X desc=\"%s\" "
                         "subsys=0x%08X rev=0x%04X vram=%lluMB outputs=%u bus=%s physical=%s "
                         "display_owner=%s",
                         i, (unsigned)S.table[i].luid.HighPart, (unsigned)S.table[i].luid.LowPart,
                         S.table[i].desc, (unsigned)S.table[i].subsys_id, (unsigned)S.table[i].revision,
                         (unsigned long long)(S.table[i].dedicated_vram / (1024ull * 1024ull)),
                         (unsigned)S.table[i].outputs, bus_text,
                         physical ? (bus_known ? "YES" : "YES (unconfirmed)") : "NO",
                         owner ? "YES" : "no");
                mgpu::diag::info(line);
            }
        }

        const char *rule = "none";
        size_t sel = static_cast<size_t>(-1);
        bool degenerate = false;

        // R301. A pin key that cannot be parsed is a terminal refusal. It is
        // NOT a fallback to the rules: a user who typed a key must be told it
        // is wrong, not silently served a different card.
        const choice_result choice =
            pins.malformed
                ? choice_result{}
                : choose_adapter(policy.data(), policy.size(), game,
                                 pins.spec.present ? &pins.spec : nullptr);

        if (pins.malformed)
        {
            rule = "none (refused: a BridgeAdapter* pin key could not be parsed)";
        }
        else if (!choice.game_luid_found)
        {
            // The authoritative game LUID is absent from the enumeration.
            // Every hardware adapter is therefore an untrusted candidate;
            // output count cannot identify the game's own card in this state.
            snprintf(line, sizeof line,
                     "[MGPU][T2] REFUSING: the swapchain-derived game luid=0x%08X-0x%08X matches "
                     "no enumerated adapter (%zu hardware adapters, all candidates) - the "
                     "game's own card is unidentified. Selecting nothing rather than guessing.",
                     (unsigned)game.HighPart, (unsigned)game.LowPart, hw.size());
            mgpu::diag::error(line);
            rule = "none (refused: game luid not in adapter table)";
        }
        else if (choice.valid)
        {
            sel = choice.selected_index;
            degenerate = choice.degenerate;
            switch (choice.by)
            {
            case choice_result::decision::pin:
                rule = "explicit pin (BridgeAdapter* key in mgpu.ini)";
                break;
            case choice_result::decision::physical:
                rule = "physical bus: exactly one candidate has a PCI address "
                       "(a display-only clone has none)";
                break;
            case choice_result::decision::display_owner:
                rule = "display owner: exactly one physical candidate drives an active display";
                break;
            case choice_result::decision::outputs:
                rule = "exclusion + software filter + output-count tiebreak "
                       "(R189-A: display-count aware)";
                break;
            case choice_result::decision::single:
            case choice_result::decision::none:
            default:
                rule = "exclusion (luid != swapchain game luid) + software filter";
                break;
            }
            snprintf(line, sizeof line,
                     "[MGPU][T2p] decision=%s selected=adapter[%zu] luid=0x%08X-0x%08X | "
                     "candidates=%zu with_pci_address=%zu driving_a_display=%zu pin=%s",
                     decision_name(choice.by), sel,
                     (unsigned)S.table[sel].luid.HighPart, (unsigned)S.table[sel].luid.LowPart,
                     choice.candidates, choice.physical_candidates,
                     choice.display_owner_candidates,
                     choice.pin_present ? "yes" : "no");
            mgpu::diag::info(line);
        }
        else if (choice.pin_present)
        {
            // A pin that matched nothing, or more than one. The layers below
            // are deliberately NOT consulted: "explicit" has to mean explicit.
            snprintf(line, sizeof line,
                     "[MGPU][T2] REFUSING: the BridgeAdapter* pin in mgpu.ini matched %zu of %zu "
                     "candidates - a pin must match exactly one, and it is never a fallback. The "
                     "card you named is not a selectable adapter here; the [T2c] lines above list "
                     "every candidate with its SubSysId, PCI bus and description.",
                     choice.pin_matches, choice.candidates);
            mgpu::diag::error(line);
            rule = "none (refused: the explicit pin matched no single candidate)";
        }
        else if (cand.empty())
        {
            // [rule 1] refused: nothing besides the game's own card.
            snprintf(line, sizeof line,
                     "[MGPU][T2] REFUSING: no hardware adapter differs from the swapchain-derived "
                     "game luid=0x%08X-0x%08X (%zu hardware adapters total; the game's is the only "
                     "one) - single-adapter topology, P0 needs a second GPU. Selecting nothing: a "
                     "missing device is diagnosable, a device on the wrong adapter is not.",
                     (unsigned)game.HighPart, (unsigned)game.LowPart, hw.size());
            mgpu::diag::error(line);
            rule = "none (refused: no non-game hardware adapter)";
        }
        else
        {
            // [rule 1] not yet satisfied: more than one candidate and no
            // layer singled one out. The rule 4 input line stays exactly as
            // it was (a parser reads it); everything R301 adds goes beside it.
            size_t n_with_outputs = 0;
            for (size_t c : cand)
            {
                snprintf(line, sizeof line,
                         "[MGPU][T2] candidate adapter[%zu] luid=0x%08X-0x%08X outputs=%u "
                         "(rule 4 input)",
                         c, (unsigned)S.table[c].luid.HighPart,
                         (unsigned)S.table[c].luid.LowPart,
                         (unsigned)S.table[c].outputs);
                mgpu::diag::info(line);
                if (S.table[c].outputs > 0)
                    ++n_with_outputs;
            }
            snprintf(line, sizeof line,
                     "[MGPU][T2p] layers: candidates=%zu with_pci_address=%zu driving_a_display=%zu "
                     "outputs_above_zero=%zu rule4_gate=%s -> no layer singled one out",
                     choice.candidates, choice.physical_candidates,
                     choice.display_owner_candidates, n_with_outputs,
                     hw.size() > 2 ? "open" : "closed (needs 3+ hardware adapters)");
            mgpu::diag::info(line);
            snprintf(line, sizeof line,
                     "[MGPU][T2] REFUSING: %zu non-game hardware adapters remain and no layer singled "
                     "one out. Pin the card in mgpu.ini: BridgeAdapterLuid=0x%08X-0x%08X, or "
                     "BridgeAdapterSubSys=0x%08X, or BridgeAdapterNameContains=<part of the name> "
                     "(the [T2c] lines above are the candidate table). Selecting nothing rather than "
                     "guessing.",
                     cand.size(),
                     (unsigned)S.table[cand[0]].luid.HighPart, (unsigned)S.table[cand[0]].luid.LowPart,
                     (unsigned)S.table[cand[0]].subsys_id);
            mgpu::diag::error(line);
            rule = "none (refused: no layer singled one out)";
        }

        // ---- R269: the Display= key, applied after the rules, never around them ----
        //
        // R301: EXCEPT when a pin is in play at all. Two explicit keys that
        // name different cards must not be resolved by "whichever code runs
        // last". The pin is the more specific statement (it names the
        // adapter, not the monitor) and it has already refused rather than
        // fall back, so letting R269 select a card here would both override a
        // pin that decided and RESCUE a pin that refused - the one thing an
        // explicit key must never allow.
        if (pins.malformed || pins.spec.present)
        {
            if (pins.malformed)
                mgpu::diag::info("[MGPU][R269] Display= NOT applied: the BridgeAdapter* pin key in "
                                 "mgpu.ini could not be parsed, and selection refuses. Fix the key "
                                 "or remove it.");
            else if (choice.by == choice_result::decision::pin)
                mgpu::diag::info("[MGPU][R269] Display= NOT applied: a BridgeAdapter* pin already "
                                 "decided the adapter, and a pin outranks the display key. Remove one "
                                 "of the two from mgpu.ini if this is not what you meant.");
            else
                mgpu::diag::info("[MGPU][R269] Display= NOT applied: the BridgeAdapter* pin in mgpu.ini "
                                 "matched no single candidate and selection refuses. A pin that missed "
                                 "is not rescued by another key.");
        }
        else
        {
            LUID dl{}; char gdi[64] = {}; char why[200] = {};
            const bool have = read_display_key(dl, gdi, sizeof gdi, why, sizeof why);
            if (!have && why[0] != '\0')
            {
                snprintf(line, sizeof line,
                         "[MGPU][R269] Display= is set in mgpu.ini but could not be resolved: %s. "
                         "Selection proceeds as if the key were absent.", why);
                mgpu::diag::warn(line);
            }
            else if (have)
            {
                if (luid_eq(dl, game))
                {
                    snprintf(line, sizeof line,
                             "[MGPU][R269] REFUSING: the display you chose (%s) is on the card the game "
                             "renders on (luid=0x%08X-0x%08X). The neural work must run on the other card "
                             "and show on a display connected to it. Connect this display to the other "
                             "card, or set the game to run on the other GPU in Windows Graphics settings, "
                             "or clear Display= in mgpu.ini to let the add-on choose.",
                             gdi, (unsigned)dl.HighPart, (unsigned)dl.LowPart);
                    mgpu::diag::error(line);
                    sel = static_cast<size_t>(-1);
                    rule = "none (refused: Display= is on the game's card)";
                }
                else
                {
                    size_t pick = static_cast<size_t>(-1);
                    for (size_t c : cand) if (luid_eq(S.table[c].luid, dl)) pick = c;
                    if (pick != static_cast<size_t>(-1))
                    {
                        const bool same = (pick == sel);
                        sel = pick; degenerate = false;
                        rule = same ? "Display= key (the adapter driving the chosen display; the rules chose the same)"
                                    : "Display= key (the adapter driving the chosen display)";
                        snprintf(line, sizeof line,
                                 "[MGPU][R269] Display=%s -> the kernel says it is driven by adapter luid=0x%08X-0x%08X "
                                 "(adapter[%zu] \"%s\"): the neural load goes there%s.",
                                 gdi, (unsigned)dl.HighPart, (unsigned)dl.LowPart, pick, S.table[pick].desc,
                                 same ? " - the same card the rules chose" : "");
                        mgpu::diag::info(line);
                    }
                    else
                    {
                        snprintf(line, sizeof line,
                                 "[MGPU][R269] REFUSING: the display you chose (%s) is driven by adapter "
                                 "luid=0x%08X-0x%08X, which cannot take the neural work (not an NVIDIA card in "
                                 "this table, or software). Connect the display to the card that does the "
                                 "neural work, or clear Display= in mgpu.ini.",
                                 gdi, (unsigned)dl.HighPart, (unsigned)dl.LowPart);
                        mgpu::diag::error(line);
                        sel = static_cast<size_t>(-1);
                        rule = "none (refused: Display= is on a card that cannot do the neural work)";
                    }
                }
            }
        }

        S.decided = true;
        if (sel != static_cast<size_t>(-1))
        {
            const entry &e = S.table[sel];

            // ---- R182: TAKE THE GAME ADAPTER BEFORE THE LOOP BELOW KILLS IT ----
            //
            // The loop releases every adapter except the SELECTED one, and the
            // game's is by definition not selected - [rule 2] excludes it. So a
            // later lookup by LUID finds a null pointer and returns nothing,
            // which is exactly what R182 did on its first run: budget=0MB,
            // usage=0MB, low water never sampled, for a whole 30,000-frame run.
            //
            // Resolved and AddRef'd here, released in shutdown(). This does not
            // change the lifetime of anything the loop already owns.
            for (size_t gi = 0; gi < S.table.size(); ++gi)
            {
                if (S.table[gi].adapter == nullptr) continue;
                if (!luid_eq(S.table[gi].luid, game)) continue;
                IDXGIAdapter3 *ga3 = nullptr;
                if (SUCCEEDED(S.table[gi].adapter->QueryInterface(
                        __uuidof(IDXGIAdapter3), reinterpret_cast<void **>(&ga3))))
                    S.game_ad3 = ga3;
                break;
            }

            // Release every adapter except the selected one, which stays
            // AddRef'd for T3's D3D12CreateDevice (it takes the pointer
            // directly - no LUID re-resolution); adapter::shutdown()
            // releases it. selected_index is for the log only.
            for (size_t i = 0; i < S.table.size(); ++i)
            {
                if (i != sel)
                {
                    S.table[i].adapter->Release();
                    S.table[i].adapter = nullptr;
                }
            }
            S.result.valid = true;
            S.result.degenerate = degenerate;
            S.result.selected_luid = e.luid;
            S.result.selected_index = static_cast<UINT>(sel);
            S.result.selected_outputs = e.outputs;
            // R185. Same table, the game's row this time.
            S.result.game_outputs = 0;
            for (size_t gj = 0; gj < S.table.size(); ++gj)
                if (luid_eq(S.table[gj].luid, game))
                { S.result.game_outputs = S.table[gj].outputs; break; }
            strncpy(S.result.selected_desc, e.desc, sizeof S.result.selected_desc - 1);
            S.result.selected_desc[sizeof S.result.selected_desc - 1] = '\0';
            S.result.rule = rule;
            S.result.selected_adapter = e.adapter;

            snprintf(line, sizeof line,
                     "[MGPU][T2] SELECTED adapter[%u] luid=0x%08X-0x%08X desc=\"%s\" outputs=%u "
                     "rule=\"%s\" | game luid=0x%08X-0x%08X (source: swapchain)",
                     (unsigned)S.result.selected_index,
                     (unsigned)e.luid.HighPart, (unsigned)e.luid.LowPart,
                     e.desc, (unsigned)e.outputs, rule,
                     (unsigned)game.HighPart, (unsigned)game.LowPart);
            mgpu::diag::info(line);
            if (degenerate)
                mgpu::diag::warn("[MGPU][T2] WARNING: an output-count tie-break was used - confirm "
                                 "the binding manually before trusting anything downstream");
        }
        else
        {
            // Terminal refusal: release every adapter reference.
            for (entry &e : S.table)
            {
                e.adapter->Release();
                e.adapter = nullptr;
            }
            S.result.valid = false;
            S.result.degenerate = false;
            S.result.rule = rule;
            mgpu::diag::error("[MGPU][T2] no adapter selected (see the REFUSING line above) - T3 "
                              "will refuse to create a device");
        }

        // A decision was made - an adapter selected, or a terminal refusal
        // logged. The worker may now read get_selection(); deferrals never
        // reach this line.
        SetEvent(S.ready);
    }
}

void on_device(::reshade::api::device *device)
{
    ensure_init();
    auto &S = st();

    LUID luid{};
    bool is_d3d12 = false;
    if (device != nullptr &&
        device->get_api() == ::reshade::api::device_api::d3d12 &&
        reinterpret_cast<ID3D12Device *>(device->get_native()) != nullptr)
    {
        luid = reinterpret_cast<ID3D12Device *>(device->get_native())->GetAdapterLuid();
        is_d3d12 = true;
    }

    std::lock_guard<std::mutex> lk(S.cs);

    if (is_d3d12 && !S.provisional_known)
    {
        // [rule 2] provisional capture only. The first init_device in a UE5
        // startup is frequently a throwaway probe device (one run captured a
        // software adapter as the "game" LUID), so this value never
        // authorises a selection - the swapchain-derived LUID overrides it.
        // The first capture wins; later device events are logged, not
        // captured.
        S.provisional_known = true;
        S.provisional_luid = luid;
        S.result.game_luid = luid;
        S.result.game_luid_known = true;
        S.result.game_luid_from_swapchain = false;
        char line[320];
        snprintf(line, sizeof line,
                 "[MGPU][T2] init_device luid=0x%08X-0x%08X captured as PROVISIONAL game luid "
                 "(init_device is not trusted - a UE5 probe device is not the game's renderer; "
                 "the swapchain-derived luid overrides it)",
                 (unsigned)luid.HighPart, (unsigned)luid.LowPart);
        mgpu::diag::info(line);
    }
    else if (is_d3d12)
    {
        // A later D3D12CreateDevice in the process - at P0 that is our own
        // T3 device. A free, independent confirmation of the T3 binding;
        // logged with the T3 id, never trusted for selection.
        log_device_luid("init_device (subsequent)", device);
    }
    else
    {
        mgpu::diag::info("[MGPU][T2] init_device: not a d3d12 device - ignored for selection");
    }

    // The first successful pass builds the full table (with the VRAM
    // diagnostics) so it exists in the log even if no swapchain ever
    // arrives; a failed pass retries on the next device event.
    if (!S.table_enumerated)
        enumerate_table_locked(S);

    // A device event never makes the selection on its own: [rule 2]
    // requires the swapchain-derived game LUID. This call only completes a
    // selection whose adapter table was still missing when the swapchain
    // fired.
    try_select_locked(S);
}

void on_swapchain(::reshade::api::swapchain *swapchain, bool resize)
{
    ensure_init();
    if (swapchain == nullptr)
        return;
    // P7.10. Stamped for EVERY swapchain event, before any filtering and
    // including the resize path that returns early below. The value AutoArm
    // needs is "when did the presentation setup last change", and a resize is
    // exactly such a change even though it establishes no new game LUID.
    st().last_sc_ms.store(GetTickCount64(), std::memory_order_relaxed);
    ::reshade::api::device *dev = swapchain->get_device();
    ID3D12Device *dev12 = nullptr;
    if (dev != nullptr &&
        dev->get_api() == ::reshade::api::device_api::d3d12 &&
        reinterpret_cast<ID3D12Device *>(dev->get_native()) != nullptr)
        dev12 = reinterpret_cast<ID3D12Device *>(dev->get_native());
    if (dev12 == nullptr)
    {
        // P7.10. Counted, not just warned. A D3D11 or Vulkan title reaches this
        // line on every swapchain it creates and never reaches any other, so the
        // count is the difference between "this API is not supported" and "the
        // game has not got there yet" - and the panel has no other way to tell
        // those apart. Said in the log the first time only; the counter carries
        // the rest.
        const unsigned n = st().non_d3d12_sc.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1)
            mgpu::diag::warn("[MGPU][T2] init_swapchain: the swapchain's device is not d3d12 - this "
                             "event establishes no game luid. If every swapchain in this process "
                             "looks like this, the title is D3D11 or Vulkan and this add-on does "
                             "nothing on it: it hooks ReShade's D3D12 path and creates a D3D12 "
                             "device on the second adapter. Some Unity titles accept -force-d3d12.");
        return;
    }
    // The device that owns the swapchain is the device
    // CreateSwapChainForHwnd was called on - the authoritative game render
    // device.
    const LUID luid = dev12->GetAdapterLuid();

    auto &S = st();
    std::lock_guard<std::mutex> lk(S.cs);

    // R174. The game-only stamp, and it is written HERE - after the d3d12
    // filter, after the LUID is in hand, and before the early return below -
    // so that a resize of the game's own chain still counts while the bridge's
    // does not. The first swapchain event is the game's by definition: it is
    // the one that establishes the value everything else is compared against.
    if (!S.result.game_luid_from_swapchain || luid_eq(luid, S.result.game_luid))
    {
        S.last_game_sc_ms.store(GetTickCount64(), std::memory_order_relaxed);
        S.game_sc_events.fetch_add(1, std::memory_order_relaxed);   // R184
    }

    if (S.result.game_luid_from_swapchain)
    {
        // A subsequent swapchain event (a resize, a re-create, another
        // window's swapchain): logged, never re-select. The selection is
        // one-shot; whatever was decided stands.
        char line[320];
        snprintf(line, sizeof line,
                 "[MGPU][T2] init_swapchain%s luid=0x%08X-0x%08X - swapchain-derived game luid "
                 "0x%08X-0x%08X already established; not re-selecting",
                 resize ? " (resize)" : "",
                 (unsigned)luid.HighPart, (unsigned)luid.LowPart,
                 (unsigned)S.result.game_luid.HighPart,
                 (unsigned)S.result.game_luid.LowPart);
        mgpu::diag::info(line);
        return;
    }

    // [rule 2] the authoritative value; it overrides whatever the
    // provisional init_device capture held.
    S.result.game_luid = luid;
    S.result.game_luid_known = true;
    S.result.game_luid_from_swapchain = true;
    {
        char line[320];
        snprintf(line, sizeof line,
                 "[MGPU][T2] init_swapchain%s: swapchain-derived game luid=0x%08X-0x%08X "
                 "established (the device CreateSwapChainForHwnd was called on)%s",
                 resize ? " [first event was a resize]" : "",
                 (unsigned)luid.HighPart, (unsigned)luid.LowPart,
                 S.provisional_known ? " - overrides the provisional init_device value"
                                     : " - no provisional value had been captured");
        mgpu::diag::info(line);
        if (S.provisional_known && !luid_eq(S.provisional_luid, luid))
        {
            snprintf(line, sizeof line,
                     "[MGPU][T2] WARNING: the provisional init_device luid=0x%08X-0x%08X DIFFERS "
                     "from the swapchain-derived luid - the first init_device was a probe device; "
                     "the swapchain value wins (the case rule 2 exists for)",
                     (unsigned)S.provisional_luid.HighPart,
                     (unsigned)S.provisional_luid.LowPart);
            mgpu::diag::warn(line);
        }
    }

    if (!S.table_enumerated)
        enumerate_table_locked(S);
    try_select_locked(S);
}

// R227. See adapter.hpp. Written the same way as on_swapchain's D3D12 tail
// so the two cannot drift: record, log, enumerate, select, set the event.
void note_game_luid_d3d11(unsigned long long luid_low, long luid_high)
{
    ensure_init();
    LUID luid{};
    luid.LowPart = (DWORD)luid_low;
    luid.HighPart = (LONG)luid_high;
    auto &S = st();
    std::lock_guard<std::mutex> lk(S.cs);
    char line[320];
    if (S.result.game_luid_from_swapchain)
    {
        snprintf(line, sizeof line,
                 "[MGPU][T2] dx11 producer luid=0x%08X-0x%08X - swapchain-derived game luid "
                 "0x%08X-0x%08X already established; not re-selecting",
                 (unsigned)luid.HighPart, (unsigned)luid.LowPart,
                 (unsigned)S.result.game_luid.HighPart, (unsigned)S.result.game_luid.LowPart);
        mgpu::diag::info(line);
        return;
    }
    S.result.game_luid = luid;
    S.result.game_luid_known = true;
    S.result.game_luid_from_swapchain = true;
    snprintf(line, sizeof line,
             "[MGPU][T2] dx11 producer: game luid=0x%08X-0x%08X established from the game's D3D11 "
             "device's adapter (a D3D11 chain cannot say it)%s",
             (unsigned)luid.HighPart, (unsigned)luid.LowPart,
             S.provisional_known ? " - overrides the provisional init_device value"
                                 : " - no provisional value had been captured");
    mgpu::diag::info(line);
    if (!S.table_enumerated)
        enumerate_table_locked(S);
    try_select_locked(S);
}

void shutdown()
{
    auto &S = st();
    std::lock_guard<std::mutex> lk(S.cs);
    if (S.result.selected_adapter != nullptr)
    {
        static_cast<IDXGIAdapter1 *>(S.result.selected_adapter)->Release();
        S.result.selected_adapter = nullptr;
    }
    // Drop the decision's wake-up so a re-armed bridge thread (see
    // worker::ensure_started's re-arm) starts from an unset event and
    // cannot act on this run's stale selection.
    if (S.ready != nullptr)
        ResetEvent(S.ready);
    if (S.game_ad3 != nullptr) { S.game_ad3->Release(); S.game_ad3 = nullptr; }   // R182
}

HANDLE ready_event()
{
    ensure_init();
    return st().ready;
}

void get_selection(selection_result &out)
{
    auto &S = st();
    std::lock_guard<std::mutex> lk(S.cs);
    out = S.result;
}

// P7.10. Both are atomics read without the lock deliberately: they are called
// from the bridge thread's present loop and from an overlay callback, neither
// of which may block behind a selection that is mid-decision.
unsigned long long ms_since_last_swapchain_event()
{
    ensure_init();
    const unsigned long long t = st().last_sc_ms.load(std::memory_order_relaxed);
    if (t == 0)
        return 0;   // no swapchain event yet - "not quiet", which is the safe answer
    const unsigned long long now = GetTickCount64();
    return (now > t) ? (now - t) : 0;
}

// R174. The game-only clock. Note the sentinel: where the all-events clock
// above answers "not quiet" when nothing has happened yet, this one answers
// "quiet", and the difference is deliberate. AutoArm must not arm into an
// unknown, so its safe answer is to wait. SwapGuard PAUSES THE PRODUCER, so
// its safe answer is the opposite - a "not quiet" default on a title whose
// game chain is never seen would stand the producer still for the whole run
// with no event able to clear it. A guard that can never clear is standing
// down, which is R171 and a different decision.
unsigned long long ms_since_last_game_swapchain_event()
{
    ensure_init();
    const unsigned long long t = st().last_game_sc_ms.load(std::memory_order_relaxed);
    if (t == 0)
        return ~0ull;   // no GAME swapchain event yet - quiet, see above
    const unsigned long long now = GetTickCount64();
    return (now > t) ? (now - t) : 0;
}

// R184. How many swapchain events named the GAME's adapter. The count a triage
// currently gets by grepping init_swapchain and reading timestamps by eye - and
// which was read wrongly once already, from three long logs that showed only
// startup churn while two short ones carried mid-session pairs.
unsigned game_swapchain_events()
{
    ensure_init();
    return st().game_sc_events.load(std::memory_order_relaxed);
}

// R182. Live occupancy of the adapter the GAME renders on. Returns false until
// a game LUID is established or if the adapter refuses the query.
//
// MUST NOT BE CALLED WHILE HOLDING THE STREAM'S s.cs. It takes this module's
// own lock and calls into DXGI; DEFECT E is the rule and the R167 round already
// paid for breaking it. Callers compute here, print later.
bool game_adapter_vmem(unsigned long long &budget, unsigned long long &usage)
{
    ensure_init();
    auto &S = st();
    std::lock_guard<std::mutex> lk(S.cs);
    if (!S.result.game_luid_known) return false;

    // R182. Captured at SELECTION - see try_select_locked. Looking it up here
    // cannot work: the table's non-selected adapters are released the moment a
    // selection is made, and the game's is always one of those.
    if (S.game_ad3 == nullptr) return false;

    DXGI_QUERY_VIDEO_MEMORY_INFO vmem{};
    if (FAILED(S.game_ad3->QueryVideoMemoryInfo(
            0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmem)))
        return false;
    budget = vmem.Budget;
    usage  = vmem.CurrentUsage;
    return true;
}

unsigned non_d3d12_swapchain_events()
{
    ensure_init();
    return st().non_d3d12_sc.load(std::memory_order_relaxed);
}

void log_device_luid(const char *event, ::reshade::api::device *device)
{
    LUID luid{};
    bool have = false;
    if (device != nullptr && device->get_api() == ::reshade::api::device_api::d3d12)
    {
        if (auto *dev12 = reinterpret_cast<ID3D12Device *>(device->get_native()))
        {
            luid = dev12->GetAdapterLuid();
            have = true;
        }
    }
    char line[256];
    if (have)
        snprintf(line, sizeof line, "[MGPU][T3] %s luid=0x%08X-0x%08X",
                 event, (unsigned)luid.HighPart, (unsigned)luid.LowPart);
    else
        snprintf(line, sizeof line,
                 "[MGPU][T3] %s luid=unknown (not a d3d12 device, or get_native failed)", event);
    mgpu::diag::info(line);
}
}