// MGPU Bridge - panel_simple: the one-click panel for people who just want to play.
//
// WHAT THIS IS. A second view of the SAME controls the full panel has, with the log lines, the
// counters and the timing readouts stripped out, so a player who does not care about any of that can
// change what matters and get on with the game. It is NOT a mock-up: every row here calls the same
// setter the full panel calls (ui_nrs_stage / ui_nrs_set / ...), so a change applies live, to the
// same state, and persists the same way. If a row is added here it must carry real behaviour - the
// whole point of the mode is that it is the full panel with less on screen, not a simplified copy.
//
// THE LAYOUT IS DATA, NOT CODE. `panel_simple.txt` next to the add-on decides which rows appear and
// in what order, and carries their Chinese labels and their help text. A row that exists in code but
// not in the file does not appear; a file line whose id has no drawer is reported and skipped. So a
// new feature lands by adding one `row()` call and one line in the file - the simple panel never has
// to be "unfrozen" for it.
//
// CHINESE. The add-on cannot add a font to ReShade's ImGui (it links only through the function
// table, which exposes no ImFontAtlas entry point - see the LNK2019 note in dllmain). The glyphs
// therefore have to come from the font ReShade itself loaded: `Font=` in ReShade.ini. When that font
// has no CJK glyphs the panel falls back to the English label automatically, so a player who never
// touches ReShade.ini still gets a usable panel instead of boxes.
//
// Log tag: [R330] (init / file, mode switch, unknown id). R330 is the merge of N01950's commit;
// every later squashed commit on this work is a letter on it: R330, R330, ... (one letter per
// commit). The merge also carries the review fixes: PanelSimple is held here, not in ui_ini_read's
// 12-slot mirror; the hotkey acts after the bridge thread's message drain (worker.cpp); the full
// panel's install-layout warning is drawn in the simple panel too; "export items" and the
// registered count work before the simple panel was ever drawn.
//
// THREADS (R330, F1). The layout (g_layout, g_by_id, g_rows) is read and rebuilt ONLY on the render
// thread, from the overlay's draw. toggle() - the bridge thread's hotkey - touches the ini only.

#include "panel_simple.hpp"

#include <windows.h>
#include <shellapi.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <map>
#include <atomic>

// Same rule as dllmain: imgui.h has to come first so reshade.hpp binds the ImGui function table, and
// ImTextureID must be ReShade's 64-bit handle. Guarded so a build without the headers still compiles
// (the panel is then absent, as in dllmain's P7.1).
#if defined(__has_include)
#  if __has_include(<imgui.h>)
#    define MGPU_HAVE_IMGUI 1
#    define ImTextureID ImU64
#    include <imgui.h>
#  endif
#endif

#include <reshade.hpp>          // the ImGui wrappers (function table), as everywhere else
#include "gpu1_context.hpp"     // ui_ini_read / ui_ini_write / ui_nrs_* / ui_read
#include "residual.hpp"         // R364: residual::carries for the live Residual / Native row
#include "nrhdr.hpp"            // 2026-12-05: the scRGB bridge's live white point
#include "fg_map.hpp"           // R330: frame-generation mode/keep are live only through fgmap
#include "fg_gpu1.hpp"          // [G/0.6.0] mgpu::fg::on() - this build only runs the author's FG module (FgOurs=0)
#include "xess_fg.hpp"          // [HOT 2026-11-29] the XeSS live switch (on/off + SetNumInterpolatedFrames)
#include "diag.hpp"

namespace mgpu::psimple
{
    namespace
    {
        struct entry
        {
            std::string id;
            std::string zh;      // Chinese label, empty = use the code's English one
            std::string help;    // \n allowed, expanded when drawn
            // R330: a line that starts with '=' is a SECTION HEADER, not a control. Its text is the
            // title drawn with SeparatorText, and the rows that follow it belong to that section. An
            // empty banner (just '======') draws a plain separator.
            bool        header = false;
        };

        struct row_def
        {
            std::string id;
            std::string en;
            draw_fn     fn = nullptr;
        };

        std::wstring             g_dir;              // the add-on's directory, trailing backslash (R330, F3: wide)
        std::vector<entry>       g_layout;           // as the file has it, in order
        std::vector<row_def>     g_rows;             // registered drawers, in code order
        std::map<std::string, entry> g_by_id;        // lookup for labels/help
        unsigned long long       g_file_mtime = 0;
        // R330: the PanelSimple key, held here. -1 = not read yet; 0 / 1 = the file's value, then
        // whatever set_enabled() last wrote. ui_ini_read is deliberately NOT used: its mirror has 12
        // slots, the full panel already uses most of them, and a full mirror re-reads mgpu.ini every
        // frame for every key it could not cache. Read and written from the file directly instead.
        std::atomic<int>         g_simple{ -1 };

        int simple_flag()
        {
            int v = g_simple.load(std::memory_order_relaxed);
            if (v >= 0) return v;
            char w[16];
            mgpu::gpu1::ui_ini_read_word("PanelSimple", w, sizeof w);   // the file itself, no mirror slot
            v = (w[0] == '1') ? 1 : 0;
            g_simple.store(v, std::memory_order_relaxed);
            return v;
        }
        bool                     g_tried_load = false;
        std::vector<std::string> g_reported;         // ids already complained about

        std::wstring path_of(const wchar_t *name)
        {
            std::wstring p = g_dir;
            p += name;
            return p;
        }

        // For log lines only: the wide path as UTF-8.
        std::string narrow(const std::wstring &w)
        {
            if (w.empty()) return std::string();
            const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
            if (n <= 0) return std::string();
            std::string out((size_t)n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
            return out;
        }

        bool read_file(const std::wstring &path, std::string &out)
        {
            FILE *f = nullptr;
            if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || f == nullptr) return false;
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n <= 0) { fclose(f); out.clear(); return true; }
            out.resize((size_t)n);
            const size_t got = fread(&out[0], 1, (size_t)n, f);
            out.resize(got);
            fclose(f);
            return true;
        }

        unsigned long long mtime_of(const std::wstring &path)
        {
            WIN32_FILE_ATTRIBUTE_DATA d{};
            if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
            return ((unsigned long long)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
        }

        std::string trim(const std::string &s)
        {
            size_t a = 0, b = s.size();
            while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
            while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
            return s.substr(a, b - a);
        }

        void parse(const std::string &text)
        {
            g_layout.clear();
            g_by_id.clear();
            size_t pos = 0;
            while (pos <= text.size())
            {
                size_t nl = text.find('\n', pos);
                if (nl == std::string::npos) nl = text.size();
                std::string line = text.substr(pos, nl - pos);
                pos = nl + 1;
                // A UTF-8 BOM on the first line (Notepad writes one) is not a comment and not an id.
                if (line.size() >= 3 && (unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB &&
                    (unsigned char)line[2] == 0xBF)
                    line.erase(0, 3);
                line = trim(line);
                if (line.empty() || line[0] == '#' || line[0] == ';') continue;
                // R330: a banner is a header. '==== 模型 / 画风 ====' becomes a section title, and an
                // empty '======' becomes a plain separator. The '=' runs are stripped from both ends,
                // so the operator writes the title once, the way the commented banners already read.
                if (line[0] == '=')
                {
                    size_t a = 0, b = line.size();
                    while (a < b && line[a] == '=') ++a;
                    while (b > a && line[b - 1] == '=') --b;
                    entry h;
                    h.header = true;
                    h.id = "section:" + trim(line.substr(a, b - a));
                    h.zh = trim(line.substr(a, b - a));
                    g_layout.push_back(h);
                    continue;
                }
                entry e;
                const size_t p1 = line.find('|');
                if (p1 == std::string::npos)
                {
                    e.id = line;
                }
                else
                {
                    e.id = trim(line.substr(0, p1));
                    const size_t p2 = line.find('|', p1 + 1);
                    if (p2 == std::string::npos)
                        e.zh = trim(line.substr(p1 + 1));
                    else
                    {
                        e.zh = trim(line.substr(p1 + 1, p2 - p1 - 1));
                        e.help = trim(line.substr(p2 + 1));
                    }
                }
                if (e.id.empty()) continue;
                g_by_id[e.id] = e;
                g_layout.push_back(e);
            }
        }

        // R330 (F6): is panel_simple.txt beside the add-on? A stat, no read, no log line.
        bool file_present()
        {
            return !g_dir.empty() && mtime_of(path_of(L"panel_simple.txt")) != 0ull;
        }

        void load_if_changed(bool force)
        {
            if (g_dir.empty()) return;
            const std::wstring p = path_of(L"panel_simple.txt");
            const unsigned long long mt = mtime_of(p);
            if (!force && g_tried_load && mt == g_file_mtime) return;
            g_tried_load = true;
            g_file_mtime = mt;
            std::string text;
            if (!read_file(p, text))
            {
                g_layout.clear();
                g_by_id.clear();
                char l[400];
                snprintf(l, sizeof l, "[MGPU][R330] panel_simple.txt not found at %s - the simple panel will "
                                      "show nothing. Use 'export items' in the full panel to write a template.",
                         narrow(p).c_str());
                mgpu::diag::warn(l);
                return;
            }
            parse(text);
            char l[320];
            snprintf(l, sizeof l, "[MGPU][R330] panel_simple.txt: %u row(s) in the layout (%s)",
                     (unsigned)g_layout.size(), narrow(p).c_str());
            mgpu::diag::info(l);
        }

        const row_def *find_row(const std::string &id)
        {
            for (const row_def &r : g_rows)
                if (r.id == id) return &r;
            return nullptr;
        }

        void report_once(const std::string &id, const char *why)
        {
            for (const std::string &s : g_reported)
                if (s == id) return;
            g_reported.push_back(id);
            char l[320];
            snprintf(l, sizeof l, "[MGPU][R330] panel_simple.txt names '%s' but %s - that line is skipped.",
                     id.c_str(), why);
            mgpu::diag::warn(l);
        }

        // "\n" written as two characters in the file becomes a real line break here.
        std::string unescape(const std::string &s)
        {
            std::string out;
            out.reserve(s.size());
            for (size_t i = 0; i < s.size(); ++i)
            {
                if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') { out.push_back('\n'); ++i; }
                else out.push_back(s[i]);
            }
            return out;
        }
    }   // namespace

    void init(HMODULE mod)
    {
        // R330 (F2): runs inside DllMain, so it only remembers the directory - no file read, no log line.
        // The file is read on the first panel draw that needs it (enabled() with the key set, or the
        // editor section when the file is present).
        wchar_t p[MAX_PATH]{};
        if (GetModuleFileNameW(mod, p, MAX_PATH) == 0) return;
        wchar_t *slash = wcsrchr(p, L'\\');
        if (slash != nullptr) *(slash + 1) = 0;
        g_dir = p;
    }

#ifdef MGPU_HAVE_IMGUI

    bool cjk()
    {
        ImFont *f = ImGui::GetFont();
        return f != nullptr && f->IsGlyphInFont((ImWchar)0x4E2D) != false;
    }

    bool enabled()
    {
        // R330 (F1, F2): called on the render thread only. The key is read first, so with PanelSimple
        // unset nothing is read from disk and nothing is logged.
        if (simple_flag() == 0) return false;   // R330
        load_if_changed(false);
        return !g_layout.empty();
    }

    void set_enabled(bool on)
    {
        // R330: the word writer, not ui_ini_write - the latter would put the key into the mirror.
        (void)mgpu::gpu1::ui_ini_write_word("PanelSimple", on ? "1" : "0");
        g_simple.store(on ? 1 : 0, std::memory_order_relaxed);
        char l[200];
        snprintf(l, sizeof l, "[MGPU][R330] PanelSimple=%d (%s mode)", on ? 1 : 0,
                 on ? "simple" : "full");
        mgpu::diag::info(l);
    }

    void toggle()
    {
        // R330 (F1): the hotkey's path. Flips the flag (R330: read from the file once if nobody has
        // yet) and writes it back; the layout is not touched here, so this is safe from the bridge
        // thread. R330: worker.cpp calls this after its message drain, never inside it.
        set_enabled(simple_flag() == 0);
    }

    void reload() { load_if_changed(true); }
    int layout_count() { return (int)g_layout.size(); }

    void row(const char *id, const char *en, draw_fn fn)
    {
        if (id == nullptr || fn == nullptr) return;
        for (const row_def &r : g_rows)
            if (r.id == id) return;   // registered once
        row_def r;
        r.id = id;
        r.en = (en != nullptr) ? en : id;
        r.fn = fn;
        g_rows.push_back(r);
    }

    const char *zh(const char *id)
    {
        if (id == nullptr) return nullptr;
        auto it = g_by_id.find(id);
        if (it == g_by_id.end() || it->second.zh.empty()) return nullptr;
        return it->second.zh.c_str();
    }

    void label(const char *id, const char *en)
    {
        const char *z = cjk() ? zh(id) : nullptr;
        ImGui::TextUnformatted(z != nullptr ? z : (en != nullptr ? en : ""));
    }

    void help(const char *id)
    {
        auto it = g_by_id.find(id != nullptr ? id : "");
        if (it == g_by_id.end() || it->second.help.empty()) return;
        const std::string body = unescape(it->second.help);
        ImGui::SameLine();
        ImGui::TextDisabled("(?)");
        if (ImGui::IsItemHovered())
        {
            // First line only on hover - the popup carries the whole text.
            const size_t nl = body.find('\n');
            ImGui::SetTooltip("%s", body.substr(0, nl).c_str());
        }
        if (ImGui::IsItemClicked())
            ImGui::OpenPopup(id);
        if (ImGui::BeginPopup(id))
        {
            ImGui::PushTextWrapPos(420.0f);
            ImGui::TextUnformatted(body.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndPopup();
        }
    }

    void open_editor()
    {
        const std::wstring p = path_of(L"panel_simple.txt");
        // notepad is always there; the file's own association is deliberately not used so this works
        // on a machine where .txt is bound to something modal. R330 (F3): the real wide path, quoted.
        const std::wstring arg = L"\"" + p + L"\"";
        ShellExecuteW(nullptr, L"open", L"notepad.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
        mgpu::diag::info("[MGPU][R330] opened panel_simple.txt in notepad");
    }

    namespace { void register_rows(); }   // defined with the rows below

    void export_items()
    {
        register_rows();   // R330: the list exists before the simple panel was ever drawn
        const std::wstring p = path_of(L"panel_simple_items.txt");
        FILE *f = nullptr;
        if (_wfopen_s(&f, p.c_str(), L"wb") != 0 || f == nullptr)
        {
            mgpu::diag::warn("[MGPU][R330] could not write panel_simple_items.txt");
            return;
        }
        // A template the operator can copy lines out of: every registered row with its English name
        // and a placeholder Chinese label, in the file's own syntax.
        fprintf(f, "# Every row this build can put in the simple panel.\n");
        fprintf(f, "# Copy a line into panel_simple.txt and edit the label and the help text.\n");
        fprintf(f, "# format:  id | 中文标签 | 说明（可写 \\n 换行）\n\n");
        for (const row_def &r : g_rows)
            fprintf(f, "%-18s | %s | \n", r.id.c_str(), r.en.c_str());
        fclose(f);
        char l[320];
        snprintf(l, sizeof l, "[MGPU][R330] wrote %u row(s) to %s", (unsigned)g_rows.size(), narrow(p).c_str());
        mgpu::diag::info(l);
    }

    // ---------------------------------------------------------------------
    // R330 (F4): the labels INSIDE the rows (buttons, radio choices, slider text) come from the file
    // like the row labels: a `ui.<name> | label` line, shown when the font has CJK glyphs, English
    // otherwise. A missing line shows the English text. `ui.*` lines are labels, not rows.
    // ---------------------------------------------------------------------
    namespace
    {
        std::string T(const char *key, const char *en)
        {
            const char *z = cjk() ? zh(key) : nullptr;
            return std::string(z != nullptr ? z : en);
        }
        // T + an ImGui id suffix, for button / radio / checkbox labels.
        std::string L(const char *key, const char *en, const char *id)
        {
            std::string s = T(key, en);
            s += "##";
            s += id;
            return s;
        }
        // T made safe as a printf format: a '%' typed in the file is doubled.
        std::string F(const char *key, const char *en)
        {
            const std::string t = T(key, en);
            std::string out;
            out.reserve(t.size() + 4);
            for (char c : t) { out.push_back(c); if (c == '%') out.push_back('%'); }
            return out;
        }
    }

    // ---------------------------------------------------------------------
    // The rows themselves. Each one is the SAME call the full panel makes, with the label removed
    // (the simple panel draws the label from the file): ui_nrs_stage / ui_nrs_set are the live
    // setters, so a drag here is a drag there.
    // ---------------------------------------------------------------------
    namespace
    {
        void row_nrs_scale()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            if (!st.nrs_on) { ImGui::TextDisabled("NRScale not set in mgpu.ini"); return; }
            float sc = st.nrs_scale;
            const float top = (st.nrs_cap > 1.0f) ? st.nrs_cap : 1.0f;
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::SliderFloat("##nrs_scale", &sc, 0.30f, top, "%.2f"))
                mgpu::gpu1::ui_nrs_stage(sc);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.default", "default", "nrs_scale").c_str())) mgpu::gpu1::ui_nrs_stage(0.75f);
        }

        void row_nrs_gain()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            if (!st.nrs_on) { ImGui::TextDisabled("-"); return; }
            float v = st.nrs_gain;
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::SliderFloat("##nrs_gain", &v, 0.0f, 2.0f, "%.2f"))
                mgpu::gpu1::ui_nrs_set(0, v);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.default", "default", "nrs_gain").c_str())) mgpu::gpu1::ui_nrs_set(0, 1.00f);
        }

        void row_nrs_sharp()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            if (!st.nrs_on) { ImGui::TextDisabled("-"); return; }
            float v = st.nrs_sharpness;
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::SliderFloat("##nrs_sharp", &v, 0.0f, 1.0f, "%.2f"))
                mgpu::gpu1::ui_nrs_set(1, v);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.default", "default", "nrs_sharp").c_str())) mgpu::gpu1::ui_nrs_set(1, 0.50f);
        }

        void row_nrs_colour()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            if (!st.nrs_on) { ImGui::TextDisabled("-"); return; }
            float v = st.nrs_color;
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::SliderFloat("##nrs_col", &v, 0.0f, 1.0f, "%.2f"))
                mgpu::gpu1::ui_nrs_set(2, v);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.default", "default", "nrs_col").c_str())) mgpu::gpu1::ui_nrs_set(2, 0.90f);
        }

        void row_nrs_mode()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            if (!st.nrs_on) { ImGui::TextDisabled("-"); return; }
            int mo = (int)st.nrs_mode;
            if (ImGui::RadioButton(L("ui.residual", "residual", "nrs_mode1").c_str(), mo == 1)) mgpu::gpu1::ui_nrs_set(3, 1.0f);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.direct", "direct", "nrs_mode0").c_str(), mo == 0)) mgpu::gpu1::ui_nrs_set(3, 0.0f);
        }

        // 2026-12-05: the scRGB colour bridge's white point. 203 = BT.2408's SDR
        // reference white (the general default); 80 = scene/1.0, the diagnostic
        // "no white-point scaling" arm. Live: the next frame uses it.
        void row_nrhdr_white()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            if (!st.nr_hdr_on) { ImGui::TextDisabled("HDR colour bridge off (not scRGB, or NrHdrScrgb=0)"); return; }
            float v = st.nr_hdr_white_nits;
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::SliderFloat("##nrhdr_white", &v, 80.0f, 1000.0f, "%.0f nits"))
                mgpu::gpu1::ui_set_nr_hdr_white_nits(v);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.default", "default", "nrhdr_white").c_str()))
                mgpu::gpu1::ui_set_nr_hdr_white_nits(203.0f);
        }

        // ---- R330: the rows a player may also want, all live setters ----
        void row_passes()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            int p = (int)st.passes;
            if (ImGui::RadioButton("×1##passes", p == 1)) mgpu::gpu1::ui_set_passes(1);
            ImGui::SameLine();
            if (ImGui::RadioButton("×2##passes", p == 2)) mgpu::gpu1::ui_set_passes(2);
        }

        void row_intensity()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            // R330: index 0 is the full panel's "all passes" - it distributes across every pass. The
            // first cut used 1 (pass 1 only), which silently ignored pass 2 whenever x2 was on.
            float v = st.intensity[0];
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::SliderFloat("##intensity", &v, 0.0f, 2.0f, "%.2f"))
                mgpu::gpu1::ui_set_intensity(0, v);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.default", "default", "intensity").c_str())) mgpu::gpu1::ui_set_intensity(0, 2.00f);
        }

        void row_view()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            int pm = st.present_mode;
            if (ImGui::RadioButton(L("ui.output", "output", "view0").c_str(), pm == 0)) mgpu::gpu1::ui_set_present_mode(0);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.input", "input", "view1").c_str(), pm == 1)) mgpu::gpu1::ui_set_present_mode(1);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.split", "split", "view2").c_str(), pm == 2)) mgpu::gpu1::ui_set_present_mode(2);
            if (pm == 2)
            {
                float sp = st.split_pos;
                ImGui::SetNextItemWidth(190.0f);
                if (ImGui::SliderFloat("##seam", &sp, 0.0f, 1.0f, (F("ui.seam", "seam") + " %.2f").c_str()))
                    mgpu::gpu1::ui_set_split_pos(sp);
            }
        }

        void row_neural()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            bool on = st.neural;
            if (ImGui::Checkbox("##neural", &on)) mgpu::gpu1::ui_set_neural(on);
        }

        void row_mvec_mode()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            int m = st.mvec_mode;
            if (ImGui::RadioButton(L("ui.off", "off", "mvecmode0").c_str(), m == 0)) mgpu::gpu1::ui_set_mvec_mode(0);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.synthetic", "synthetic", "mvecmode1").c_str(), m == 1)) mgpu::gpu1::ui_set_mvec_mode(1);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.real", "real", "mvecmode3").c_str(), m == 3)) mgpu::gpu1::ui_set_mvec_mode(3);
        }

        // ---- R330: the model group, the preset curves and the two keys that need a re-arm ----
        void row_model_style()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            int v = (int)st.style;
            if (ImGui::RadioButton("A##style", v == 0)) mgpu::gpu1::ui_set_tuning_value(3, 0.0f);
            ImGui::SameLine();
            if (ImGui::RadioButton("B##style", v == 1)) mgpu::gpu1::ui_set_tuning_value(3, 1.0f);
            ImGui::SameLine();
            if (ImGui::RadioButton("C##style", v == 2)) mgpu::gpu1::ui_set_tuning_value(3, 2.0f);
        }

        void row_model_tone()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            float v = st.tone_strength;
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::SliderFloat("##tone", &v, 0.0f, 2.0f, "%.2f"))
                mgpu::gpu1::ui_set_tuning_value(0, v);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.default", "default", "tone").c_str())) mgpu::gpu1::ui_set_tuning_value(0, 1.00f);
        }

        void row_model_structure()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            float v = st.structure_strength;
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::SliderFloat("##structure", &v, 0.0f, 2.0f, "%.2f"))
                mgpu::gpu1::ui_set_tuning_value(1, v);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.default", "default", "structure").c_str())) mgpu::gpu1::ui_set_tuning_value(1, 1.00f);
        }

        void row_model_skin()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            float v = st.skin_strength;
            ImGui::SetNextItemWidth(190.0f);
            if (ImGui::SliderFloat("##skin", &v, 0.0f, 2.0f, "%.2f"))
                mgpu::gpu1::ui_set_tuning_value(2, v);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.default", "default", "skin").c_str())) mgpu::gpu1::ui_set_tuning_value(2, 1.00f);
        }

        void row_model_mask()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            bool on = st.auto_mask;
            if (ImGui::Checkbox("##automask", &on)) mgpu::gpu1::ui_set_tuning_value(4, on ? 1.0f : 0.0f);
        }

        void row_preset()
        {
            mgpu::gpu1::ui_state st;
            mgpu::gpu1::ui_read(st);
            int p = st.preset;
            if (ImGui::RadioButton(L("ui.manual", "manual", "preset0").c_str(), p == 0)) mgpu::gpu1::ui_set_preset(0);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.front", "front", "preset1").c_str(), p == 1)) mgpu::gpu1::ui_set_preset(1);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.back", "back", "preset2").c_str(), p == 2)) mgpu::gpu1::ui_set_preset(2);
        }

        // R330: one slider, 0 = off. The checkbox that used to sit here read as "an empty box and a
        // number", which is exactly the ambiguity the simple panel is meant to remove.
        void row_frame_cap()
        {
            int v = mgpu::gpu1::ui_ini_read("FrameCap", 0);
            ImGui::SetNextItemWidth(150.0f);
            if (ImGui::SliderInt("##capfps", &v, 0, 240, (v == 0) ? "off" : "%d"))
                (void)mgpu::gpu1::ui_ini_write("FrameCap", v);
            ImGui::SameLine();
            if (ImGui::SmallButton(L("ui.turn_off", "off", "cap_zero").c_str())) (void)mgpu::gpu1::ui_ini_write("FrameCap", 0);
        }

        void row_colour16()
        {
            bool on = mgpu::gpu1::ui_ini_read("NRInput16", 0) != 0;
            if (ImGui::Checkbox("##n16", &on))
                (void)mgpu::gpu1::ui_ini_write("NRInput16", on ? 4 : 0);
        }

        void row_crop()
        {
            const int mode = mgpu::gpu1::ui_ini_read("ScaleMode", 0);
            const int auto_crop = mgpu::gpu1::ui_ini_read("CropAuto", 1);
            const int cur = (mode == 0) ? 0 : (auto_crop != 0 ? 2 : 1);
            if (ImGui::RadioButton(L("ui.off", "off", "crop0").c_str(), cur == 0))
                (void)mgpu::gpu1::ui_ini_write("ScaleMode", 0);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.on", "on", "crop1").c_str(), cur == 1))
            {
                (void)mgpu::gpu1::ui_ini_write("CropAuto", 0);
                (void)mgpu::gpu1::ui_ini_write("ScaleMode", 1);
            }
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.auto", "auto", "crop2").c_str(), cur == 2))
            {
                (void)mgpu::gpu1::ui_ini_write("CropAuto", 1);
                (void)mgpu::gpu1::ui_ini_write("ScaleMode", 1);
            }
        }

        // ---- R330: the blocks that only exist on titles with DLSS, frame generation, or x2 ----
        // The bridge is not an FC6 add-on. On a title with native DLSS these are the controls a
        // player actually touches, so they belong in the simple panel too - and every one of them is
        // marked for what it is: live, or "needs a restart".
        void row_sr_enable()
        {
            bool on = mgpu::gpu1::ui_ini_read("SRUpscale", 0) != 0;
            if (ImGui::Checkbox("##sron", &on))
                (void)mgpu::gpu1::ui_ini_write("SRUpscale", on ? 1 : 0);
        }

        void row_sr_quality()
        {
            // R330 (F5): the SAME writes as the full panel's DLSS box (dllmain, write_mode): SRQuality
            // always; SRScale=0 + SRMvLowRes=0 when Native Upscaling is on (SRScale=0 in the ini), else
            // SRScale 67/58/50 + SRMvLowRes=1. SRUpscale is not written here (that is sr.enable). Like the
            // full panel, the choice is greyed while DLSS on GPU 1 is off or Native Upscaling is on.
            const bool on    = mgpu::gpu1::ui_ini_read("SRUpscale", 0) != 0;
            const bool match = mgpu::gpu1::ui_ini_read("SRScale", 0) == 0;
            const int  mode  = mgpu::gpu1::ui_ini_read("SRQuality", 2);
            const auto write_mode = [match](int m)
            {
                (void)mgpu::gpu1::ui_ini_write("SRQuality", m);
                if (match)
                {
                    (void)mgpu::gpu1::ui_ini_write("SRScale",    0);
                    (void)mgpu::gpu1::ui_ini_write("SRMvLowRes", 0);
                }
                else
                {
                    const int scale = (m == 2) ? 67 : ((m == 1) ? 58 : 50);
                    (void)mgpu::gpu1::ui_ini_write("SRScale",    scale);
                    (void)mgpu::gpu1::ui_ini_write("SRMvLowRes", 1);
                }
            };
            ImGui::BeginDisabled(!on || match);
            if (ImGui::RadioButton(L("ui.performance", "performance", "srq0").c_str(), mode == 0)) write_mode(0);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.balanced", "balanced", "srq1").c_str(), mode == 1)) write_mode(1);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.quality", "quality", "srq2").c_str(), mode == 2)) write_mode(2);
            ImGui::EndDisabled();
            ImGui::SameLine();
        }

        void row_sr_preset()
        {
            const int pr = mgpu::gpu1::ui_ini_read("SRPreset", 0);
            if (ImGui::RadioButton(L("ui.title_default", "title default", "srp0").c_str(), pr == 0))       (void)mgpu::gpu1::ui_ini_write("SRPreset", 0);
            ImGui::SameLine();
            if (ImGui::RadioButton("K##srp", pr == 11))          (void)mgpu::gpu1::ui_ini_write("SRPreset", 11);
            ImGui::SameLine();
            if (ImGui::RadioButton("L##srp", pr == 12))          (void)mgpu::gpu1::ui_ini_write("SRPreset", 12);
            ImGui::SameLine();
            if (ImGui::RadioButton("M##srp", pr == 13))          (void)mgpu::gpu1::ui_ini_write("SRPreset", 13);
        }

        void row_fg_mode()
        {
            const int fm = (int)mgpu::fgmap::ui_mode();
            if (ImGui::RadioButton(L("ui.off", "off", "fg0").c_str(), fm == 0))
            { mgpu::fgmap::ui_set_mode(0); (void)mgpu::gpu1::ui_ini_write("NRFrameFilter", 0); }
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.fg_fix", "fix vectors", "fg2").c_str(), fm == 2))
            { mgpu::fgmap::ui_set_mode(2); (void)mgpu::gpu1::ui_ini_write("NRFrameFilter", 2); }
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.fg_fix_thin", "fix + thin", "fg3").c_str(), fm == 3))
            { mgpu::fgmap::ui_set_mode(3); (void)mgpu::gpu1::ui_ini_write("NRFrameFilter", 3); }
        }

        void row_fg_keep()
        {
            int n = (int)mgpu::fgmap::ui_keep();
            ImGui::SetNextItemWidth(110.0f);
            if (ImGui::SliderInt("##fgkeep", &n, 2, 8, "%d"))
                mgpu::fgmap::ui_set_keep((unsigned)n);
            if (ImGui::IsItemDeactivatedAfterEdit())
                (void)mgpu::gpu1::ui_ini_write("NRFrameKeep", (int)mgpu::fgmap::ui_keep());
            ImGui::SameLine();
            ImGui::TextDisabled("%s", T("ui.fg_keep_hint", "keep 1 in N").c_str());
        }

        // ---- [R141r 2026-11-25] THE FRAME-RATE OVERLAY ----
        //
        // panel_simple.txt has carried a `fg.hud` line since the panel was written, but no drawer was
        // ever registered for that id, so the panel reported an unknown id and SKIPPED it.
        //
        // [HUD 2026-11-29] THE OVERLAY IS IN THIS BUILD: fg_hud.hpp (a layered GDI window outside the
        // render path) is compiled into the author's module and ticked from its pacing thread, so this
        // is a checkbox over real live state (mgpu::fg::ui_hud / ui_set_hud) plus the same ini write
        // every other row does, so FgHud survives a restart.
        void row_fg_hud()
        {
            bool on = mgpu::fg::ui_hud();
            if (ImGui::Checkbox("##fghud", &on))
            {
                mgpu::fg::ui_set_hud(on);
                (void)mgpu::gpu1::ui_ini_write("FgHud", on ? 1 : 0);
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%s", T("ui.fg_hud_hint", "frame rate overlay").c_str());
        }

        // ---- [PORT FG-PANEL 2026-11-24] THE THREE GENERATOR ROWS 0.5.1 HAD ----
        //
        // Ported from nc-051/src/panel_simple.cpp:983-1065 (fg_off_radio / fg_pick /
        // fg_row_note / row_fg_dlss / row_fg_fsr / row_fg_xess). ONE adaptation: the
        // selection state is read from the ini keys the next arm will use (FrameGen /
        // FgBackend / FgMulti) rather than from fg::ui_enabled(), because this tree's
        // mgpu::fg has no such live flag and those keys are exactly what the panel writes.
        //
        // WHAT EACH ROW CAN DO IN THIS BUILD, said on the row, because a selector that
        // does not say what it selects is how a panel starts lying:
        //   fg.dlss  off / 2x / 3x / 4x  -> FrameGen=4 FgBackend=1 FgMulti=2/3/4.
        //            2x/3x/4x are LIVE (within the armed max): FrameGen=4 makes the arm read
        //            FGMulti, and FGLive=1 makes the author's module re-read FGPace/FGMulti from
        //            mgpu.ini every 120 hand-overs ([R372]). ON/OFF is next-launch only.
        //   fg.fsr   off / 2x            -> FrameGen=3 FgBackend=2 FgMulti=2. RECORDED, NOT BUILT.
        //   fg.xess  off / 2x / 3x / 4x  -> FrameGen=6 FgBackend=3 FgMulti=2/3/4. Same.
        // FrameGen / FgBackend ARE still read at arm, because they select the ROUTE and the
        // backend, not the rate: picking FSR or XeSS here changes the note, not the run.
        //
        // [G/0.6.0 ADAPTATION 2026-11-29] THE LIVE SWITCHES THE OLD PANEL DROVE DO NOT EXIST HERE.
        // fgx::ui_set_enabled / ui_set_mult / ui_mult / ours() are the pacing block's additions to the
        // author's module ([HOT/GROW/LIVEMULT 2026-11-28], fg_gpu1.hpp +12 lines) and that block is
        // not ported. What 0.6.0 DOES honour live is the multiplier, through FGLive=1 + FGMulti, so the
        // 2x/3x/4x rows keep their live meaning; on/off has no live path and says so.
        // The key written is always FGMulti: this build only ever runs the author's module (FgOurs=0,
        // no fg_ours.cpp), so the FgMulti spelling would collapse to the same case-insensitive line.
        void fg_write(int fg, int be, int mul)
        {
            (void)mgpu::gpu1::ui_ini_write("FrameGen", fg);
            (void)mgpu::gpu1::ui_ini_write("FgBackend", be);
            (void)mgpu::gpu1::ui_ini_write("FGMulti", mul);
            // [GROW 2026-11-28] multiplier is read live only with FGLive=1. Selecting a row is the
            // operator asking for a live change; without this the new FGMulti waits for a restart.
            (void)mgpu::gpu1::ui_ini_write("FGLive", 1);
            // [PANEL XESS 2026-11-29] 0.5.1 的规矩照抄：选 DLSS / FSR / off 时把 XeFG 三键清 0。
            // 否则一条残留的 XeFG=1 会让下一局去 arm Intel 库、占住链，而用户以为自己在跑 DLSS。
            if (fg != 6)
            {
                (void)mgpu::gpu1::ui_ini_write("XeFG", 0);
                (void)mgpu::gpu1::ui_ini_write("XeFGChain", 0);
                (void)mgpu::gpu1::ui_ini_write("XeFGHandover", 0);
            }
        }

        void fg_off_radio(const char *id)
        {
            const int c_fg = mgpu::gpu1::ui_ini_read("FrameGen", 0);
            if (ImGui::RadioButton(L("ui.off", "off", id).c_str(), c_fg == 0))
            {
                fg_write(0, 0, 2);
                // [HOT 2026-11-28] off is live, not just the ini key. The feature stays armed; the
                // next pair onward presents real frames at 1x with no re-arm and no chain change.
                // [HUD/HOT 2026-11-29] this pair IS in this build again (fg::ui_set_enabled), so the
                // radio is live exactly as the old panel had it.
                if (mgpu::fg::on()) mgpu::fg::ui_set_enabled(false);
            }
        }

        void fg_pick(int fg, int be, int mul, const char *label, const char *id)
        {
            const int c_fg  = mgpu::gpu1::ui_ini_read("FrameGen", 0);
            const int c_be  = mgpu::gpu1::ui_ini_read("FgBackend", (c_fg == 4) ? 1 : 0);
            // [LIVEMULT 2026-11-28] the marked row is the multiplier IN USE while the feature is
            // armed, not the ini key: with a live switch the two can disagree for a moment (or
            // for good, if a request was refused), and a panel that marks the file would then
            // show 4x while the picture runs 2x.
            const int c_mul = (fg == 4 && mgpu::fg::ui_enabled())
                                  ? mgpu::fg::ui_mult()
                                  : mgpu::gpu1::ui_ini_read("FGMulti", 2);
            if (ImGui::RadioButton(L("ui.fgopt", label, id).c_str(), c_fg == fg && c_be == be && c_mul == mul))
            {
                fg_write(fg, be, mul);
                if (fg == 4)
                {
                    // [HOT 2026-11-28] the DLSS row is a live arm/select, not an ini-only switch:
                    // on, then the multiplier (record() grows the missing textures on demand).
                    if (mgpu::fg::on())
                    {
                        mgpu::fg::ui_set_enabled(true);
                        mgpu::fg::ui_set_mult((unsigned)mul);   // [GROW] allocates at the next pair
                    }
                }
            }
        }

        void fg_row_note(int fg, int be, const char *tag)
        {
            ImGui::SameLine();
            const int c_fg = mgpu::gpu1::ui_ini_read("FrameGen", 0);
            const int c_mul = mgpu::gpu1::ui_ini_read("FGMulti", 2);
            const bool armed = (c_fg == fg) && mgpu::fg::on();
            if (c_fg != fg)
                ImGui::TextDisabled("%s: %s", tag, T("ui.fg_off_note", "not selected (marker is the ini key)").c_str());
            else if (be != 1)
                ImGui::TextDisabled("%s: %s", tag, T("ui.fg_notbuilt",
                    "RECORDED, NOT BUILT in this build - DLSS-G keeps running, see [R341]").c_str());
            else if (armed && mgpu::fg::ui_enabled())
                ImGui::TextDisabled("%s: %s %d%s", tag,
                    T("ui.fg_live", "live: on/off now, multiplier at the next pair, armed").c_str(),
                    c_mul, T("ui.fg_x", "x").c_str());
            else if (armed)
                ImGui::TextDisabled("%s: %s", tag, T("ui.fg_hot_off",
                    "generation OFF live (feature still armed) - click 2x/3x/4x to resume").c_str());
            else
                ImGui::TextDisabled("%s: %s", tag, T("ui.fg_restart",
                    "takes effect next launch (the feature is not armed this run)").c_str());
        }

        void row_fg_dlss()
        {
            fg_off_radio("dlss_off"); ImGui::SameLine();
            fg_pick(4, 1, 2, "2x", "dlss_x2"); ImGui::SameLine();
            fg_pick(4, 1, 3, "3x", "dlss_x3"); ImGui::SameLine();
            fg_pick(4, 1, 4, "4x", "dlss_x4");
            fg_row_note(4, 1, "DLSS-G");
        }

        void row_fg_fsr()
        {
            fg_off_radio("fsr_off"); ImGui::SameLine();
            fg_pick(3, 2, 2, "2x", "fsr_x2");
            fg_row_note(3, 2, "FSR");
        }

        // [HOT 2026-11-29] THE XeSS ROW IS LIVE NOW, the way the DLSS-G row is: off is
        // xefgSwapChainSetEnabled(0) (the feature stays armed, the proxy passes real frames
        // through, no re-arm and no chain change) and 2x/3x/4x are
        // xefgSwapChainSetNumInterpolatedFrames(1/2/3). The keys below are what the next launch
        // reads; the live calls are what this session uses.
        //
        // WHAT IS NOT COPIED FROM THE DLSS-G ROW: its grow/shrink. There the textures belong to
        // us, so a down-shift really releases VRAM. Here the provider sizes its temporary heaps
        // at init from maxInterpolatedFrames, so the up-shift ceiling is what init asked for and a
        // down-shift frees nothing until the chain is rebuilt. The note says so instead of
        // promising megabytes it cannot give.
        void xess_pick(int frames_n)
        {
            // [X5 2026-12-01] ONE CLICK IS THE WHOLE STARTER SET. The user's ask was literal: the
            // keys are too many to remember and the failure mode of forgetting one is silent (a
            // missing XeFGUnlock leaves the provider at its shipped ceiling of 1, so the picture is
            // 2x and nothing says why). So this writes the set that a hand-tuned ini needs:
            //   XeFG / XeFGHandover / XeFGGen  - the three the 0.6.0 arm reads before it will touch
            //                                    the chain at all (FrameGen is NOT one of them in this
            //                                    tree: that key belongs to the DLSS-G and FSR arms, so
            //                                    it is written 0 to make sure only one backend arms).
            //   XeFGFrames                     - the count this session asks for
            //   XeFGMaxInterp                  - the ceiling baked into the provider's immediates at
            //                                    arm; X6 = 5 is the last value the table accepts
            //   XeFGUnlock=3                   - the five-site in-memory patch without which the
            //                                    ceiling stays 1 whatever the two keys above say
            //   Depth / MVec                   - the two GUIDE INPUTS. Without them the provider is
            //                                    handed no depth and no vectors, answers "Missing
            //                                    resource" and passes the real frame through: a
            //                                    correct-looking 2x-less picture that no key names.
            //                                    Raised only when they are below what XeSS needs, so a
            //                                    deliberate higher setting survives.
            (void)mgpu::gpu1::ui_ini_write("FrameGen", 0);        // 0.6.0: DLSS-G/FSR off, XeFG gates on XeFG=
            (void)mgpu::gpu1::ui_ini_write("XeFG", 1);
            (void)mgpu::gpu1::ui_ini_write("XeFGHandover", 1);
            (void)mgpu::gpu1::ui_ini_write("XeFGGen", 1);
            (void)mgpu::gpu1::ui_ini_write("XeFGUnlock", 3);
            // [HOT-XFG 2026-12-01] THE CEILING IS NOT THE RATE. It is handed to InitFromSwapChain and
            // sizes the provider's temporary heaps; once the chain exists it cannot move, and every
            // live rate request is clamped to it. Writing the picked rate here is what made "pick a
            // higher rate" demand a restart. Bake the table's last value (5 = 6x) and let
            // SetNumInterpolatedFrames move the rate inside it, live.
            (void)mgpu::gpu1::ui_ini_write("XeFGMaxInterp", 5);
            (void)mgpu::gpu1::ui_ini_write("XeFGFrames", frames_n);
            if (mgpu::gpu1::ui_ini_read("Depth", 0) < 1) (void)mgpu::gpu1::ui_ini_write("Depth", 1);
            if (mgpu::gpu1::ui_ini_read("MVec", 0) < 3) (void)mgpu::gpu1::ui_ini_write("MVec", 3);
            // [X5-BIND 2026-12-01] XeSS-FG AND THE COMPOSITION CHAIN ARE MUTUALLY EXCLUSIVE, AND THE
            // FAILURE IS A CRASH, NOT AN ERROR. A composition chain has no HWND, so
            // InitFromSwapChain returns -18 and 9 ms later the process dies in ntdll writing 0x24
            // (two dumps, same instruction). The binding is therefore written here as well as
            // enforced at arm: DcompOverlay=0 whenever XeSS-FG is on.
            (void)mgpu::gpu1::ui_ini_write("DcompOverlay", 0);
            mgpu::xess_fg::ui_set_enabled(true);
            mgpu::xess_fg::ui_set_frames((unsigned)frames_n);
        }

        void row_fg_xess()
        {
            // [X5 2026-12-01] selected means "the XeFG gate is on" (XeFG=1), not FrameGen==6: in
            // this tree FrameGen belongs to the other two arms, and the run that produced
            // framesPresented=5 had FrameGen=0.
            const bool sel = (mgpu::gpu1::ui_ini_read("XeFG", 0) == 1);
            const bool live = mgpu::xess_fg::handover_live();
            // the marker is the count IN USE while the chain lives, not the ini key
            const int c_n = live ? (int)mgpu::xess_fg::ui_frames()
                                 : (mgpu::gpu1::ui_ini_read("XeFGFrames", 1));
            const bool on = live ? mgpu::xess_fg::ui_enabled()
                                 : (mgpu::gpu1::ui_ini_read("XeFGGen", 0) != 0);
            // the ceiling the provider was patched to at arm; a pick above it cannot be honoured
            // in this session, only in the next one. The EFFECTIVE value is asked for, not the ini's,
            // because the arm raises a lower ini value to 5 in memory.
            const int c_max = (int)mgpu::xess_fg::ui_ceiling();

            if (ImGui::RadioButton(L("ui.off", "off", "xess_off").c_str(), sel && !on))
            {
                (void)mgpu::gpu1::ui_ini_write("XeFGGen", 0);
                if (live) mgpu::xess_fg::ui_set_enabled(false);
            }
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.fgopt", "2x", "xess_x2").c_str(), sel && on && c_n == 1)) xess_pick(1);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.fgopt", "3x", "xess_x3").c_str(), sel && on && c_n == 2)) xess_pick(2);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.fgopt", "4x", "xess_x4").c_str(), sel && on && c_n == 3)) xess_pick(3);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.fgopt", "5x", "xess_x5").c_str(), sel && on && c_n == 4)) xess_pick(4);
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.fgopt", "6x", "xess_x6").c_str(), sel && on && c_n == 5)) xess_pick(5);
            ImGui::SameLine();
            if (!sel)
                ImGui::TextDisabled("%s", T("ui.xess_note_off",
                    "XeSS: not selected - click a rate to turn it on (writes every key it needs)").c_str());
            else if (!live)
                ImGui::TextDisabled("%s %d%s | %d%s", T("ui.xess_note_launch",
                    "XeSS: RESTART to apply - DcompOverlay is 0, ceiling baked").c_str(), c_max + 1,
                    T("ui.fg_x", "x").c_str(), c_n + 1, T("ui.fg_x", "x").c_str());
            else if (c_n > c_max)
                ImGui::TextDisabled("%s %d%s", T("ui.xess_note_restart",
                    "XeSS: restart required - this session was patched to a ceiling of").c_str(),
                    c_max + 1, T("ui.fg_x", "x").c_str());
            else
                ImGui::TextDisabled("%s %d%s", T("ui.xess_note_live",
                    "XeSS: live - off/passthrough now, rate at the next present; in use:").c_str(),
                    on ? c_n + 1 : 1, T("ui.fg_x", "x").c_str());
        }

        // [OURS 2026-11-24] The composite's silhouette guard. The 11-21 config ran it OFF
        // (NRScaleResolveDepth=0); the ported config runs it ON (key absent).
        //
        // [G/0.6.0 ADAPTATION 2026-11-29] NO LIVE SWITCH IN THIS TREE. ui_get_res_depth /
        // ui_set_res_depth are the [OURS] live pair added next to the composite; that block is not
        // ported, so the row writes the ini key the arm reads
        // (gpu1_context.cpp:14939: absent = unchanged/true, present = the flag) and says the change
        // lands on the next launch. The key is read with the same meaning the arm uses: absent means
        // ON, so "ON" writes 1 explicitly and "OFF" writes 0.
        void row_nrs_resdepth()
        {
            const bool has = mgpu::gpu1::ui_ini_read("NRScaleResolveDepth", 1) != 0;
            bool on = has;
            if (ImGui::Checkbox(L("ui.nrs_rd", "silhouette guard", "nrs_rd").c_str(), &on))
                (void)mgpu::gpu1::ui_ini_write("NRScaleResolveDepth", on ? 1 : 0);
            ImGui::SameLine();
            ImGui::TextDisabled("%s", T("ui.nrs_rd_hint",
                "depth-cut of the neural residual (next launch)").c_str());
        }

        void row_x2_mode()
        {
            // Same three writes the full panel makes: Full is ResidualPass=0; Medium and Light are
            // ResidualPass=2 plus a 0.75 scale, differing only in ResidualRender.
            const int rp = mgpu::gpu1::ui_ini_read("ResidualPass", 0);
            const int rr = mgpu::gpu1::ui_ini_read("ResidualRender", 0);
            const int cur = (rp == 0) ? 2 : (rr == 1 ? 1 : 0);   // 0 Medium, 1 Light, 2 Full
            if (ImGui::RadioButton(L("ui.medium", "medium", "x2_0").c_str(), cur == 0))
            {
                (void)mgpu::gpu1::ui_ini_write("ResidualPass", 2);
                (void)mgpu::gpu1::ui_ini_write_float("ResidualScale", 0.75f);
                (void)mgpu::gpu1::ui_ini_write("ResidualRender", 0);
            }
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.light", "light", "x2_1").c_str(), cur == 1))
            {
                (void)mgpu::gpu1::ui_ini_write("ResidualPass", 2);
                (void)mgpu::gpu1::ui_ini_write_float("ResidualScale", 0.75f);
                (void)mgpu::gpu1::ui_ini_write("ResidualRender", 1);
            }
            ImGui::SameLine();
            if (ImGui::RadioButton(L("ui.full", "full", "x2_2").c_str(), cur == 2))
                (void)mgpu::gpu1::ui_ini_write("ResidualPass", 0);
            ImGui::SameLine();
        }

        void row_nrs1()
        {
            char v[32] = {};
            mgpu::gpu1::ui_ini_read_word("NRScale", v, sizeof v);
            const bool on = (v[0] != 0 && atof(v) > 0.05);
            if (ImGui::RadioButton("off##nrs1", !on))
                (void)mgpu::gpu1::ui_ini_write_float("NRScale", 0.0f);
            ImGui::SameLine();
            if (ImGui::RadioButton("on##nrs1", on))
            {
                (void)mgpu::gpu1::ui_ini_write_float("NRScale", 0.75f);
                (void)mgpu::gpu1::ui_ini_write("NRScaleResolveDepth", 0);
            }
            ImGui::SameLine();
            ImGui::TextDisabled("pass 1 at 0.75, detail added back at full size (restart)");
        }

        // ---- R356 (0.5.0, Marcelo's shape, the same keys the full panel's "Pass settings" writes) ----
        // Network: Light-FP8 (the small network, NRPreset<n>=0, green, FPS+) | Full-FP8 (the big one,
        // NRPreset<n>=1, red, FPS-). Resolution: Residual Neural (green, FPS+) | Native (red, FPS-) -
        // pass 1 is NRS 1|0; pass 2 is Pass2 nrs|full with NRS=1, ResidualPass 2|0 without it.
        // All read at arm: the restart line is the full panel's.
        bool ps_pick(const std::string &label, bool selected, bool green)
        {
            const ImVec4 on  = green ? ImVec4(0.18f, 0.62f, 0.30f, 1.0f) : ImVec4(0.72f, 0.24f, 0.24f, 1.0f);
            const ImVec4 off = green ? ImVec4(0.18f, 0.62f, 0.30f, 0.28f) : ImVec4(0.72f, 0.24f, 0.24f, 0.28f);
            ImGui::PushStyleColor(ImGuiCol_Button, selected ? on : off);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, on);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, on);
            const bool c = ImGui::Button(label.c_str(), ImVec2(140.0f, 0.0f));
            ImGui::PopStyleColor(3);
            return c;
        }
        void ps_net(unsigned i)
        {
            static const char *const key[2] = { "NRPreset1", "NRPreset2" };   // literals: the mirror keeps the pointer
            // R363: live. The row shows the network the pass runs now; a click rebuilds it (ui_set_network) and
            // writes the key for the next launch (pass 1 at x2+ -> NRPreset1x2).
            mgpu::gpu1::ui_state stn; mgpu::gpu1::ui_read(stn);
            const bool live = stn.armed && stn.nr_ok;
            const char *key_now = (i == 0u && stn.passes >= 2u) ? "NRPreset1x2" : key[i];
            const int cur = live ? ((stn.nr_preset_pass[i] == 1) ? 1 : 0)
                                 : ((mgpu::gpu1::ui_ini_read(key[i], mgpu::gpu1::ui_ini_read("NRPreset", 0)) == 1) ? 1 : 0);
            char id[16];
            snprintf(id, sizeof id, "psn%u0", i);
            if (ps_pick(L("ui.light_fp8", "Light-FP8  FPS+", id), cur == 0, true) && cur != 0)
            { (void)mgpu::gpu1::ui_ini_write(key_now, 0); if (live) mgpu::gpu1::ui_set_network(i, 0); }   // R364: ini first
            ImGui::SameLine();
            snprintf(id, sizeof id, "psn%u1", i);
            if (ps_pick(L("ui.full_fp8", "Full-FP8  FPS-", id), cur == 1, false) && cur != 1)
            { (void)mgpu::gpu1::ui_ini_write(key_now, 1); if (live) mgpu::gpu1::ui_set_network(i, 1); }
            ImGui::SameLine();
        }
        void ps_res(unsigned i)
        {
            const bool nrs1 = (mgpu::gpu1::ui_ini_read("NRS", 0) == 1);
            const int rp = mgpu::gpu1::ui_ini_read("ResidualPass", 0);
            mgpu::gpu1::ui_state stn; mgpu::gpu1::ui_read(stn);
            const bool live = stn.armed && stn.nr_ok;   // R364: the row shows and switches what the pass runs now
            int cur;
            if (live) cur = mgpu::residual::carries(i) ? 1 : 0;
            else if (i == 0u) cur = nrs1 ? 1 : 0;
            else
            {
                char w[16] = {};
                mgpu::gpu1::ui_ini_read_word("Pass2", w, sizeof w);
                cur = (nrs1 && w[0] != 0) ? ((w[0] == 'n' || w[0] == 'N') ? 1 : 0) : (rp == 2 ? 1 : 0);
            }
            auto write = [&](int v)
            {
                if (i == 0u) (void)mgpu::gpu1::ui_ini_write("NRS", v);
                else if (nrs1) (void)mgpu::gpu1::ui_ini_write_word("Pass2", v ? "nrs" : "full");
                else           (void)mgpu::gpu1::ui_ini_write("ResidualPass", v ? 2 : 0);
                if (live) mgpu::gpu1::ui_set_resolution(i, v == 1);   // R364: after the ini write
            };
            char id[16];
            snprintf(id, sizeof id, "psr%u1", i);
            if (ps_pick(L("ui.residual_neural", "Residual Neural  FPS+", id), cur == 1, true) && cur != 1) write(1);
            ImGui::SameLine();
            snprintf(id, sizeof id, "psr%u0", i);
            if (ps_pick(L("ui.native", "Native  FPS-", id), cur == 0, false) && cur != 0) write(0);
            ImGui::SameLine();
        }
        void row_pass1_net() { ps_net(0u); }
        void row_pass1_res() { ps_res(0u); }
        void row_pass2_net() { ps_net(1u); }
        void row_pass2_res() { ps_res(1u); }
        void row_fg_gpu1()
        {
            // [HOT 2026-11-28] LIVE on/off, the same switch fg_ours exposes through ui_set_enabled.
            // Armed: toggling calls the module directly (real frames keep presenting at 1x, no re-arm,
            // no chain change). Not armed: the tick only records FrameGen for the NEXT launch and the
            // note says so - a live switch cannot create a feature that was never armed.
            //
            // [G/0.6.0 ADAPTATION 2026-11-29] The live half does not exist here: ui_enabled /
            // ui_set_enabled are the pacing block's additions to the author's module, and that block
            // is not ported. So this is an ini row with an honest note. mgpu::fg::on() (which IS in
            // 0.6.0) still tells the operator whether the feature is armed THIS run, which is what
            // decides whether the tick can matter before the next launch.
            const bool armed = mgpu::fg::on();
            bool on = armed ? mgpu::fg::ui_enabled()
                            : (mgpu::gpu1::ui_ini_read("FrameGen", 0) == 4);
            if (ImGui::Checkbox(L("ui.fg1_live", "on", "fg1_live").c_str(), &on))
            {
                if (on)
                {
                    (void)mgpu::gpu1::ui_ini_write("FrameGen", 4);
                    if (armed) mgpu::fg::ui_set_enabled(true);
                }
                else
                {
                    if (armed) mgpu::fg::ui_set_enabled(false);
                    (void)mgpu::gpu1::ui_ini_write("FrameGen", 0);
                }
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%s", armed
                ? T("ui.fg1_live_hint", "live; no restart, no re-arm").c_str()
                : T("ui.fg1_arm_hint", "not armed - takes effect next launch").c_str());
        }
        void row_pass_best()
        {
            if (ImGui::Button(L("ui.best_qp", "Best Quality-Performance", "psbest").c_str()))
            {
                // Marcelo's default (R360): Full-FP8 + Residual on pass 1 and on the last (2nd) pass.
                (void)mgpu::gpu1::ui_ini_write("NRS", 1);
                (void)mgpu::gpu1::ui_ini_write("NRPreset1", 1);
                (void)mgpu::gpu1::ui_ini_write("NRPreset1x2", 0);   // R361: Light-FP8 on pass 1 while x2 runs
                (void)mgpu::gpu1::ui_ini_write("NRPreset2", 1);
                (void)mgpu::gpu1::ui_ini_write_word("Pass2", "nrs");
                (void)mgpu::gpu1::ui_ini_write("FrameGen", 0);
            }
            ImGui::SameLine();
        }

        void register_rows()
        {
            row("nrs.scale",  "NRScale",        &row_nrs_scale);
            row("nrs.gain",   "detail gain",    &row_nrs_gain);
            row("nrs.sharp",  "sharpness",      &row_nrs_sharp);
            row("nrs.colour", "colour strength",&row_nrs_colour);
            row("nrs.resdepth", "silhouette guard", &row_nrs_resdepth);   // [OURS] live NRScaleResolveDepth
            row("nrs.mode",   "mode",           &row_nrs_mode);
            row("nrhdr.white", "HDR white point (nits)", &row_nrhdr_white);   // 2026-12-05
            // R330: nrs1.on is the author's "Pass 1 scale (NRS)" On/Off radio, nrs.scale is the live
            // slider under "Neural scale (our own path)". BOTH already exist in 0.4.0 and both write
            // NRScale, so they are one control: the simple panel exposes a single slider and accepts
            // either id in the layout file for it.
            row("nrs1.on",    "pass 1 scale",   &row_nrs_scale);
            row("passes",     "passes",         &row_passes);
            row("intensity",  "intensity",      &row_intensity);
            row("intensity.preset", "intensity curve", &row_preset);
            row("view",       "view",           &row_view);
            row("neural",     "neural stage",   &row_neural);
            row("mvec.mode",  "motion vectors", &row_mvec_mode);
            row("model.style",     "model style",  &row_model_style);
            row("model.tone",      "tone",         &row_model_tone);
            row("model.structure", "structure",    &row_model_structure);
            row("model.skin",      "skin",         &row_model_skin);
            row("model.mask",      "auto mask",    &row_model_mask);
            row("fps.cap",         "fps cap",      &row_frame_cap);
            row("colour.16bit",    "16-bit colour",&row_colour16);
            row("crop",            "crop",         &row_crop);
            // R330: these seven were written but never registered, so the DLSS / frame-generation /
            // x2 sections came up empty. A row has to be BOTH drawn and registered.
            row("x2.mode",         "2nd pass (x2)",&row_x2_mode);
            row("pass1.network",   "pass 1 network",    &row_pass1_net);   // R356
            row("pass1.resolution","pass 1 resolution", &row_pass1_res);
            row("pass2.network",   "pass 2 network",    &row_pass2_net);
            row("pass2.resolution","pass 2 resolution", &row_pass2_res);
            row("fg.gpu1",         "frame generation on the neural card", &row_fg_gpu1);
            // [PORT FG-PANEL 2026-11-24] the three rows 0.5.1 had, registered here so the
            // lines already present in panel_simple.txt stop being skipped unknowns.
            row("fg.dlss",         "DLSS frame generation", &row_fg_dlss);
            row("fg.fsr",          "FSR frame generation",  &row_fg_fsr);
            row("fg.xess",         "XeSS frame generation", &row_fg_xess);
            // [R141r 2026-11-25] the `fg.hud` line panel_simple.txt already had now has a drawer, so
            // the panel stops reporting it as an unknown id and the overlay becomes toggleable live.
            row("fg.hud",          "frame rate overlay", &row_fg_hud);
            row("pass.best",       "defaults",          &row_pass_best);
            row("sr.enable",       "DLSS on GPU 1",&row_sr_enable);
            row("sr.quality",      "DLSS quality", &row_sr_quality);
            row("sr.preset",       "DLSS preset",  &row_sr_preset);
            row("fg.mode",         "frame generation", &row_fg_mode);
            row("fg.keep",         "keep 1 in N",  &row_fg_keep);
        }
    }   // namespace

    void draw_simple_panel()
    {
        load_if_changed(false);
        register_rows();

        const char *title_zh = cjk() ? zh("panel.title") : nullptr;
        ImGui::TextUnformatted(title_zh != nullptr ? title_zh : "MGPU - neural rendering");
        help("panel.title");

        // R330: the full panel's install-layout warning, same words. A player in simple mode with
        // nvngx_dlssnr.dll beside the exe is heading for the crash and must see it here too.
        {
            const int layout = mgpu::gpu1::ui_install_layout();
            if (layout == 1)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f),
                                   "INSTALL PROBLEM - the neural stage will crash this game.");
                ImGui::TextUnformatted("nvngx_dlssnr.dll is next to the game's exe. The game loads it");
                ImGui::TextUnformatted("there and claims the wrong GPU before this add-on starts.");
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "MOVE it into the mgpu folder next to the add-on, then restart.");
                ImGui::Separator();
            }
            else if (layout == 2)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "nvngx_dlssnr.dll not found - neural rendering cannot start.");
                ImGui::TextUnformatted("Put it in the mgpu folder next to the add-on, then restart.");
                ImGui::Separator();
            }
        }

        unsigned drawn = 0;
        for (const entry &e : g_layout)
        {
            if (e.id == "panel.title") continue;
            if (e.id.compare(0, 3, "ui.") == 0) continue;   // R330 (F4): labels for controls, not rows
            // R330: a banner in the file becomes a section title here. An empty banner is just a
            // separator, so '======' on its own is a rule and '==== 画质 ====' is a heading.
            if (e.header)
            {
                if (e.zh.empty()) ImGui::Separator();
                else              ImGui::SeparatorText(e.zh.c_str());
                continue;
            }
            const row_def *r = find_row(e.id);
            if (r == nullptr) { report_once(e.id, "no control in this build has that id"); continue; }
            ImGui::PushID(e.id.c_str());
            // The label and help come from the file, the control itself from the same code the full
            // panel uses - so the simple panel cannot drift away from what it is controlling.
            // One row per control: label in a fixed left column, the control beside it, "?" last.
            label(e.id.c_str(), r->en.c_str());
            ImGui::SameLine(150.0f);
            r->fn();
            help(e.id.c_str());
            ImGui::PopID();
            ++drawn;
        }
        if (drawn == 0)
            ImGui::TextDisabled("panel_simple.txt has no row this build can draw.");

        ImGui::Separator();
        if (ImGui::Button(L("ui.advanced", "Advanced  >>", "advanced").c_str()))
            set_enabled(false);
        ImGui::SameLine();
        if (ImGui::SmallButton(L("ui.reload", "reload", "reload").c_str()))
            reload();
    }

    void draw_editor()
    {
        // R330 (F6): the checkbox is there for everyone; the rest only when panel_simple.txt is beside
        // the add-on. Without the file nothing is read and nothing is logged.
        ImGui::SeparatorText("Simple panel");
        bool on = simple_flag() != 0;   // R330
        if (ImGui::Checkbox("PanelSimple - show the simple panel instead of this one", &on))
            set_enabled(on);
        if (!file_present()) return;
        load_if_changed(false);
        register_rows();   // R330: the count below is right before the simple panel was ever drawn
        ImGui::SameLine();
        ImGui::TextDisabled("cjk font: %s | %d row(s) in panel_simple.txt, %d registered in this build",
                            cjk() ? "yes" : "NO (labels fall back to English)",
                            (int)g_layout.size(), (int)g_rows.size());
        if (ImGui::SmallButton("open panel_simple.txt")) open_editor();
        ImGui::SameLine();
        if (ImGui::SmallButton("export items")) export_items();
        ImGui::SameLine();
        if (ImGui::SmallButton(L("ui.reload", "reload", "reload").c_str())) reload();
        ImGui::TextDisabled("A row appears in the simple panel only if panel_simple.txt names it, and"
                            " it must have a control in this build to be drawn.");
    }
}
#else

    // No ImGui headers in this build: the panel does not exist, so neither does the simple mode.
    bool cjk() { return false; }
    void label(const char *, const char *) {}
    void help(const char *) {}
    void draw_simple_panel() {}
    void draw_editor() {}

#endif  // MGPU_HAVE_IMGUI
