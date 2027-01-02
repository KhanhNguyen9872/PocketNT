#include "start.hpp"

#include "programs.hpp"
#include "taskbar.hpp"
#include "texts.hpp"

#include <objbase.h>

#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <memory>
#include <string>
#include <vector>

using programs::Program;
using ui::px;

namespace start {

static constexpr UINT kFound = WM_APP;  // lParam: the programs
static constexpr UINT kBack = WM_APP + 1;  // to the front again
static ULONGLONG g_begun;
static constexpr UINT_PTR kSlide = 1, kGlide = 2;
static constexpr wchar_t kGroupsVal[] = L"StartGroups";

enum class Page { Pinned = 0, AllApps = 1, AzJump = 2 };

struct AppGroup {
    std::wstring name;
    std::vector<std::wstring> paths;
};

static HWND g_window;
static bool g_shown, g_looking;
static std::vector<Program> g_all;
static std::vector<std::wstring> g_pins;
static std::vector<AppGroup> g_groups;
static std::wstring g_typed;
static Page g_page = Page::Pinned;
static int g_open_group = -1;       // index in g_groups when a folder is expanded on Page::Pinned
static bool g_renaming = false;     // editing g_groups[g_open_group].name inline
static std::wstring g_rename_buf;
static int g_scroll, g_height, g_selected = -1;
static ULONGLONG g_opened;  // when the menu was

static bool g_caret;  // in the search box, once it was touched or something was typed

// A finger or the pointer that is down: dragging scrolls (or drags a pinned app into a group).
static bool g_down, g_dragged;
static int g_down_x, g_down_y, g_down_scroll, g_down_item = -1;
static float g_speed, g_glide;  // in pixels a ms; where it is, more exactly than g_scroll
static int g_last_y;
static DWORD g_last_time;

// What is on the screen. The list is kept apart, so that scrolling paints only the rows that come into view.
static std::unique_ptr<Canvas> g_list, g_frame;
static int g_list_at, g_list_selected;  // how far it is scrolled in g_list, and what is marked there
static bool g_list_old = true, g_frame_old = true;

enum class Kind { Program, Group, HeaderBtn, LetterHeader, AzTile, GroupBack, GroupRename, GroupUngroup };

struct Item {
    RECT r;         // in the scrolled content
    Kind kind = Kind::Program;
    int index = -1; // program index, group index, or az bucket index (0='#', 1..26='A'..'Z')
    bool tile = false;
    bool enabled = true;
    wchar_t letter = 0;
};

struct SectionTitle {
    int y = 0;
    std::wstring text;
};

static std::vector<Item> g_items;
static std::vector<SectionTitle> g_titles;
static int g_letter_y[27];     // scroll y for '#' and 'A'..'Z' in AllApps (-1 if none)
static bool g_letter_has[27];

static SIZE g_size;  // of the menu. Only layout() measures it: the screen can change at any time, also in the middle of a drawing
static RECT search_box() { return {px(28), px(20), g_size.cx - px(28), px(56)}; }
static RECT view() { return {px(12), px(68), g_size.cx - px(12), g_size.cy - px(56)}; }
static RECT power_button() { return {g_size.cx - px(68), g_size.cy - px(48), g_size.cx - px(28), g_size.cy - px(8)}; }

static int index_of(const std::wstring &path) {
    for (int by = 0; by < 3; by++)
        for (size_t i = 0; i < g_all.size(); i++)
            if (programs::is(g_all[i], path, by)) return static_cast<int>(i);
    return -1;
}

static int letter_bucket(const std::wstring &name) {
    for (wchar_t ch : name) {
        if (iswspace(ch)) continue;
        wchar_t u = static_cast<wchar_t>(towupper(ch));
        if (u >= L'A' && u <= L'Z') return 1 + (u - L'A');
        return 0;  // '#' for digits & non-Latin symbols/scripts
    }
    return 0;
}

static wchar_t bucket_char(int b) { return b == 0 ? L'#' : static_cast<wchar_t>(L'A' + b - 1); }

static void load_groups() {
    g_groups.clear();
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, ui::kKey, kGroupsVal, RRF_RT_REG_MULTI_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS || size < 4)
        return;
    std::vector<wchar_t> data(size / 2 + 2);
    if (RegGetValueW(HKEY_CURRENT_USER, ui::kKey, kGroupsVal, RRF_RT_REG_MULTI_SZ, nullptr, data.data(), &size) != ERROR_SUCCESS)
        return;
    for (const wchar_t *p = data.data(); *p; p += lstrlenW(p) + 1) {
        if (p[0] == L'G' && p[1] == L'\t') {
            g_groups.push_back({p + 2, {}});
        } else if (p[0] == L'A' && p[1] == L'\t' && !g_groups.empty()) {
            g_groups.back().paths.push_back(p + 2);
        }
    }
    std::erase_if(g_groups, [](const AppGroup &g) { return g.paths.empty(); });
}

static void save_groups() {
    std::erase_if(g_groups, [](const AppGroup &g) { return g.paths.empty(); });
    std::wstring all;
    for (const AppGroup &g : g_groups) {
        all += L"G\t";
        all += g.name.empty() ? text_of(Text::FolderDefault) : g.name;
        all.push_back(L'\0');
        for (const std::wstring &path : g.paths) {
            all += L"A\t";
            all += path;
            all.push_back(L'\0');
        }
    }
    all.push_back(L'\0');
    RegSetKeyValueW(HKEY_CURRENT_USER, ui::kKey, kGroupsVal, REG_MULTI_SZ, all.data(), static_cast<DWORD>(all.size() * sizeof(wchar_t)));
}

static int group_of_program(int prog) {
    for (size_t gi = 0; gi < g_groups.size(); ++gi)
        for (const std::wstring &p : g_groups[gi].paths)
            if (index_of(p) == prog) return static_cast<int>(gi);
    return -1;
}

static void remove_from_groups(int prog) {
    for (AppGroup &g : g_groups)
        std::erase_if(g.paths, [&](const std::wstring &p) { return index_of(p) == prog; });
    if (g_open_group >= 0 && (g_open_group >= static_cast<int>(g_groups.size()) || g_groups[g_open_group].paths.empty())) {
        g_open_group = -1;
        g_renaming = false;
    }
    save_groups();
}

static void ensure_pinned(const std::wstring &path, int prog) {
    bool found = std::any_of(g_pins.begin(), g_pins.end(), [&](const std::wstring &q) { return index_of(q) == prog; });
    if (!found) {
        g_pins.push_back(path);
        programs::set_pins(g_pins);
    }
}

// Where what was typed is in the name; -1: nowhere. Android's keyboards put a space after a word that was chosen: it does not count.
static int found_at(const std::wstring &name) {
    std::wstring what = g_typed;
    while (!what.empty() && iswspace(what.back())) what.pop_back();
    if (what.empty()) return 0;
    for (const wchar_t *locale : {static_cast<const wchar_t *>(LOCALE_NAME_USER_DEFAULT), static_cast<const wchar_t *>(LOCALE_NAME_INVARIANT)}) {
        SetLastError(0);
        const int at = FindNLSStringEx(locale, FIND_FROMSTART | LINGUISTIC_IGNORECASE, name.c_str(), -1, what.c_str(), -1, nullptr, nullptr, nullptr, 0);
        if (at >= 0 || !GetLastError()) return at;
    }
    return -1;
}

static void layout() {
    const RECT work = ui::work_area();
    const int gap = px(12);
    g_size = {std::min<int>(px(600), work.right - work.left - 2 * gap), std::min<int>(px(620), work.bottom - work.top - 2 * gap)};
    g_items.clear();
    g_titles.clear();
    g_list_old = true;
    for (int i = 0; i < 27; ++i) g_letter_y[i] = -1, g_letter_has[i] = false;

    RECT v = view();
    int width = v.right - v.left, y = 0;
    const int margin = px(12);

    // Pre-compute available A-Z buckets across all installed programs.
    for (size_t i = 0; i < g_all.size(); ++i) g_letter_has[letter_bucket(g_all[i].name)] = true;

    if (!g_typed.empty()) {
        // Instant search results from any page.
        std::vector<std::pair<int, int>> found;
        for (size_t i = 0; i < g_all.size(); i++) {
            int in_name = found_at(g_all[i].name), in_also = found_at(g_all[i].also);
            if (in_name >= 0) found.push_back({in_name, static_cast<int>(i)});
            else if (in_also >= 0) found.push_back({1000 + in_also, static_cast<int>(i)});
        }
        std::sort(found.begin(), found.end());
        for (auto &[rank, i] : found) {
            g_items.push_back({{px(8), y, width - px(8), y + px(44)}, Kind::Program, i, false, true, 0});
            y += px(44);
        }
    } else if (g_page == Page::AzJump) {
        // Back button + A-Z jump title
        g_items.push_back({{margin, y + px(4), margin + px(92), y + px(32)}, Kind::HeaderBtn, 1, false, true, 0});
        g_titles.push_back({y + px(2), text_of(Text::JumpToLetter)});
        y += px(44);
        const int cols = 5, cgap = px(8);
        const int cw = (width - 2 * margin - (cols - 1) * cgap) / cols;
        const int ch = px(48);
        for (int b = 0; b < 27; ++b) {
            int col = b % cols, row = b / cols;
            int x0 = margin + col * (cw + cgap), y0 = y + row * (ch + cgap);
            g_items.push_back({{x0, y0, x0 + cw, y0 + ch}, Kind::AzTile, b, false, g_letter_has[b], bucket_char(b)});
        }
        y += ((27 + cols - 1) / cols) * (ch + cgap) + px(8);
    } else if (g_page == Page::AllApps) {
        // Page 2: "< Back" button, "All apps" title, and "A-Z" quick jump button.
        g_items.push_back({{margin, y + px(4), margin + px(86), y + px(32)}, Kind::HeaderBtn, 1, false, true, 0});
        g_items.push_back({{width - margin - px(64), y + px(4), width - margin, y + px(32)}, Kind::HeaderBtn, 2, false, true, 0});
        y += px(42);

        // Recently added apps live here on the second page (off Page 1, like native Windows 11).
        if (std::vector<int> fresh = programs::recent(g_all); !fresh.empty()) {
            g_titles.push_back({y, text_of(Text::Recent)});
            y += px(34);
            const int half = (width - 2 * margin) / 2;
            for (size_t i = 0; i < fresh.size(); i++) {
                int x = margin + static_cast<int>(i) % 2 * half, top = y + static_cast<int>(i) / 2 * px(44);
                g_items.push_back({{x, top, x + half, top + px(44)}, Kind::Program, fresh[i], false, true, 0});
            }
            y += static_cast<int>(fresh.size() + 1) / 2 * px(44) + px(10);
        }

        // Full A-Z grouped list with clickable letter headers for quick switching.
        std::vector<int> buckets[27];
        for (size_t i = 0; i < g_all.size(); ++i) buckets[letter_bucket(g_all[i].name)].push_back(static_cast<int>(i));
        for (int b = 0; b < 27; ++b) {
            if (buckets[b].empty()) continue;
            g_letter_y[b] = y;
            g_items.push_back({{margin, y, margin + px(40), y + px(32)}, Kind::LetterHeader, b, false, true, bucket_char(b)});
            y += px(34);
            for (int prog : buckets[b]) {
                g_items.push_back({{margin, y, width - margin, y + px(42)}, Kind::Program, prog, false, true, 0});
                y += px(42);
            }
            y += px(6);
        }
    } else if (g_open_group >= 0 && g_open_group < static_cast<int>(g_groups.size())) {
        // Expanded App Group view on Page 1.
        g_items.push_back({{margin, y + px(4), margin + px(86), y + px(32)}, Kind::GroupBack, 0, false, true, 0});
        g_items.push_back({{margin + px(96), y + px(2), width - margin - px(104), y + px(34)}, Kind::GroupRename, g_open_group, false, true, 0});
        g_items.push_back({{width - margin - px(96), y + px(4), width - margin, y + px(32)}, Kind::GroupUngroup, g_open_group, false, true, 0});
        y += px(44);

        const int columns = std::max(1, (width - 2 * margin) / px(88)), cell = (width - 2 * margin) / columns;
        int n = 0;
        std::vector<int> seen;
        for (const std::wstring &path : g_groups[g_open_group].paths) {
            int i = index_of(path);
            if (i < 0 || std::find(seen.begin(), seen.end(), i) != seen.end()) continue;
            seen.push_back(i);
            int x = margin + n % columns * cell, top = y + n / columns * px(84);
            g_items.push_back({{x, top, x + cell, top + px(84)}, Kind::Program, i, true, true, 0});
            n++;
        }
        y += ((n + columns - 1) / columns) * px(84) + px(12);
    } else {
        // Page 1: Pinned header + "All apps >" pill button, followed by Pinned groups & app tiles.
        g_titles.push_back({y + px(2), ui::word(ui::Word::Pinned)});
        g_items.push_back({{width - margin - px(108), y + px(4), width - margin, y + px(32)}, Kind::HeaderBtn, 0, false, true, 0});
        y += px(42);

        const int columns = std::max(1, (width - 2 * margin) / px(88)), cell = (width - 2 * margin) / columns;
        int n = 0;
        std::vector<int> seen;

        // First render App Groups (folders) that contain at least one installed program.
        for (size_t gi = 0; gi < g_groups.size(); ++gi) {
            bool any = false;
            for (const std::wstring &p : g_groups[gi].paths) {
                int idx = index_of(p);
                if (idx >= 0) {
                    any = true;
                    if (std::find(seen.begin(), seen.end(), idx) == seen.end()) seen.push_back(idx);
                }
            }
            if (!any) continue;
            int x = margin + n % columns * cell, top = y + n / columns * px(84);
            g_items.push_back({{x, top, x + cell, top + px(84)}, Kind::Group, static_cast<int>(gi), true, true, 0});
            n++;
        }

        // Then render ungrouped pinned apps.
        for (const std::wstring &path : g_pins) {
            int i = index_of(path);
            if (i < 0 || std::find(seen.begin(), seen.end(), i) != seen.end()) continue;
            seen.push_back(i);
            int x = margin + n % columns * cell, top = y + n / columns * px(84);
            g_items.push_back({{x, top, x + cell, top + px(84)}, Kind::Program, i, true, true, 0});
            n++;
        }
        y += ((n + columns - 1) / columns) * px(84) + px(12);
    }

    g_height = y;
    int most = std::max(0, g_height - static_cast<int>(v.bottom - v.top));
    g_scroll = std::clamp(g_scroll, 0, most);
    if (g_selected >= static_cast<int>(g_items.size())) g_selected = -1;
}

// A part of the list, in rows of the view.
static void paint(int from, int to) {
    Canvas &c = *g_list;
    if (g_selected >= 0 && g_selected < static_cast<int>(g_items.size())) {
        const int top = g_items[g_selected].r.top - g_scroll, bottom = g_items[g_selected].r.bottom - g_scroll;
        if (top < to && bottom > from) from = std::min(from, top), to = std::max(to, bottom);
    }
    from = std::max(from, 0), to = std::min(to, c.height);
    if (from >= to) return;
    HRGN clip = CreateRectRgn(0, from, c.width, to);
    SelectClipRgn(c.dc, clip);
    DeleteObject(clip);
    c.fill({0, from, c.width, to}, ui::kPanel);

    for (const SectionTitle &st : g_titles) {
        if (st.y - g_scroll >= to || st.y - g_scroll + px(32) <= from) continue;
        const int tx = (g_page == Page::AzJump) ? px(116) : px(20);
        c.text(st.text.c_str(), {tx, st.y - g_scroll, c.width - px(120), st.y - g_scroll + px(32)}, ui::kText, ui::font(13, true));
    }

    for (size_t i = 0; i < g_items.size(); i++) {
        const Item &it = g_items[i];
        RECT r = it.r;
        OffsetRect(&r, 0, -g_scroll);
        if (r.bottom <= from || r.top >= to) continue;
        const bool hot = static_cast<int>(i) == g_selected;

        if (it.kind == Kind::HeaderBtn || it.kind == Kind::GroupBack || it.kind == Kind::GroupUngroup) {
            c.round(r, px(6), hot ? ui::kHover : ui::kField);
            if (it.kind == Kind::HeaderBtn && it.index == 0) {
                std::wstring lbl = std::wstring(text_of(Text::AllApps)) + L"  >";
                c.text(lbl.c_str(), r, ui::kText, ui::font(11), DT_CENTER);
            } else if (it.kind == Kind::HeaderBtn && it.index == 2) {
                c.text(text_of(Text::JumpToLetter), r, ui::kAccent, ui::font(11, true), DT_CENTER);
            } else if (it.kind == Kind::GroupUngroup) {
                c.text(text_of(Text::Ungroup), r, ui::kText, ui::font(11), DT_CENTER);
            } else {
                std::wstring lbl = std::wstring(L"<  ") + text_of(Text::Back);
                c.text(lbl.c_str(), r, ui::kText, ui::font(11), DT_CENTER);
            }
        } else if (it.kind == Kind::GroupRename) {
            c.round(r, px(6), g_renaming ? ui::kField : (hot ? ui::kHover : ui::kPanel));
            if (g_renaming) {
                c.round({r.left, r.bottom - px(2), r.right, r.bottom}, px(1), ui::kAccent);
                std::wstring disp = g_rename_buf + L"|";
                c.text(disp.c_str(), {r.left + px(8), r.top, r.right - px(8), r.bottom}, ui::kText, ui::font(13, true));
            } else {
                const wchar_t *nm = (it.index >= 0 && it.index < static_cast<int>(g_groups.size()))
                    ? g_groups[it.index].name.c_str() : text_of(Text::FolderDefault);
                c.text(nm, {r.left + px(8), r.top, r.right - px(8), r.bottom}, ui::kText, ui::font(13, true));
            }
        } else if (it.kind == Kind::LetterHeader) {
            c.round(r, px(6), hot ? ui::kHover : ui::kPanel);
            wchar_t s[2] = {it.letter, 0};
            c.text(s, r, hot ? ui::kAccent : ui::kText, ui::font(13, true), DT_CENTER);
        } else if (it.kind == Kind::AzTile) {
            c.round(r, px(8), (it.enabled && hot) ? ui::kAccent : (it.enabled ? ui::kField : ui::kPanel));
            wchar_t s[2] = {it.letter, 0};
            COLORREF fg = !it.enabled ? ui::kBorder : (hot ? RGB(255, 255, 255) : ui::kText);
            c.text(s, r, fg, ui::font(16, it.enabled), DT_CENTER);
        } else if (it.kind == Kind::Group) {
            if (hot) c.round({r.left + px(2), r.top + px(2), r.right - px(2), r.bottom - px(2)}, px(6), ui::kHover);
            const AppGroup &g = g_groups[it.index];
            const int fsz = px(44);
            RECT box{(r.left + r.right - fsz) / 2, r.top + px(6), (r.left + r.right + fsz) / 2, r.top + px(6) + fsz};
            c.round(box, px(8), ui::kBorder);
            c.round({box.left + 1, box.top + 1, box.right - 1, box.bottom - 1}, px(7), ui::kField);
            // 2x2 mini-icon preview of up to 4 apps inside the folder.
            int drawn = 0;
            const int mini = px(15), pad = px(5), step = px(19);
            for (const std::wstring &p : g.paths) {
                int pi = index_of(p);
                if (pi < 0) continue;
                int gx = box.left + pad + (drawn % 2) * step;
                int gy = box.top + pad + (drawn / 2) * step;
                c.icon(g_all[pi].icon, gx, gy, mini);
                if (++drawn >= 4) break;
            }
            c.text(g.name.c_str(), {r.left + px(4), r.top + px(54), r.right - px(4), r.top + px(76)}, ui::kText, ui::font(12), DT_CENTER);
        } else {
            const Program &p = g_all[it.index];
            if (hot) c.round({r.left + px(2), r.top + px(2), r.right - px(2), r.bottom - px(2)}, px(5), ui::kHover);
            int side = px(32);
            if (it.tile) {
                c.icon(p.icon, (r.left + r.right - side) / 2, r.top + px(12), side);
                c.text(p.name.c_str(), {r.left + px(4), r.top + px(50), r.right - px(4), r.top + px(72)}, ui::kText, ui::font(12), DT_CENTER);
            } else {
                side = px(24);
                c.icon(p.icon, r.left + px(12), (r.top + r.bottom - side) / 2, side);
                c.text(p.name.c_str(), {r.left + px(46), r.top, r.right - px(8), r.bottom}, ui::kText, ui::font(12));
            }
        }
    }

    if (g_items.empty() && !g_typed.empty())
        c.text(ui::word(ui::Word::NoMatch), {0, 0, c.width, px(60)}, ui::kFaint, ui::font(12), DT_CENTER);
    SelectClipRgn(c.dc, nullptr);
}

static void paint_list() {
    const RECT v = view();
    const int wide = v.right - v.left, tall = v.bottom - v.top;
    if (!g_list || g_list->width != wide || g_list->height != tall) g_list = std::make_unique<Canvas>(wide, tall), g_list_old = true;
    const int moved = g_scroll - g_list_at;
    if (g_list_old || abs(moved) >= tall) {
        paint(0, tall);
    } else {
        if (moved) {
            g_list->scroll(moved);
            if (moved > 0) paint(tall - moved, tall);
            else paint(0, -moved);
        }
        if (g_list_selected != g_selected)
            for (int i : {g_list_selected, g_selected})
                if (i >= 0 && i < static_cast<int>(g_items.size())) paint(g_items[i].r.top - g_scroll, g_items[i].r.bottom - g_scroll);
    }
    g_list_old = false;
    g_list_at = g_scroll;
    g_list_selected = g_selected;
}

// What is around the list.
static void paint_frame() {
    const SIZE s = g_size;
    const RECT v = view();
    if (!g_frame || g_frame->width != s.cx || g_frame->height != s.cy) g_frame = std::make_unique<Canvas>(s.cx, s.cy);
    Canvas &c = *g_frame;
    c.fill({0, 0, s.cx, s.cy}, ui::kPanel);
    c.fill({0, v.bottom, s.cx, s.cy}, ui::kBar);
    c.fill({0, v.bottom, s.cx, v.bottom + 1}, ui::kBorder);
    RECT box = search_box();
    c.round(box, px(17), ui::kBorder);
    c.round({box.left + 1, box.top + 1, box.right - 1, box.bottom - 1}, px(16), ui::kField);
    c.symbol(0xE721, {box.left + px(6), box.top, box.left + px(38), box.bottom}, ui::kFaint, 14);
    RECT text{box.left + px(42), box.top, box.right - px(12), box.bottom};
    c.text(g_typed.empty() ? ui::word(ui::Word::SearchHint) : g_typed.c_str(), text, g_typed.empty() ? ui::kFaint : ui::kText, ui::font(13));
    SIZE typed{};
    SelectObject(c.dc, ui::font(13));
    GetTextExtentPoint32W(c.dc, g_typed.c_str(), static_cast<int>(g_typed.size()), &typed);

    wchar_t user[64] = L"";
    GetEnvironmentVariableW(L"USERNAME", user, 64);
    RECT foot{px(28), v.bottom, s.cx / 2, s.cy};
    c.round({foot.left, s.cy - px(42), foot.left + px(28), s.cy - px(14)}, px(14), ui::kActive);
    c.symbol(0xE77B, {foot.left, s.cy - px(42), foot.left + px(28), s.cy - px(14)}, ui::kText, 14);
    c.text(user, {foot.left + px(38), foot.top, foot.right, foot.bottom}, ui::kText, ui::font(12));
    c.symbol(0xE7E8, power_button(), ui::kText, 16);
    c.panel(px(8), ui::kBorder);
    const int at = std::min<int>(text.left + typed.cx, text.right);
    SetCaretPos(Canvas::from_right ? s.cx - 1 - at : at, box.top + px(9));
    g_frame_old = false;
}

// Where the menu is while it slides in.
static void place() {
    if (!g_shown || !g_frame) return;
    const RECT work = ui::work_area();
    const int side = (Canvas::from_right ? GetSystemMetrics(SM_CXSCREEN) - work.right : work.left) + px(12);
    const int x = taskbar::in_the_middle() ? std::max<int>(side, (work.left + work.right - g_frame->width) / 2) : side;
    ui::slide_panel(*g_frame, g_window, x, taskbar::start_on_bar() ? work.bottom + px(12) : work.bottom, g_opened);
}

static void draw() {
    if (!g_shown) return;
    const SIZE s = g_size;
    if (g_frame_old || !g_frame || g_frame->width != s.cx || g_frame->height != s.cy) paint_frame();
    paint_list();
    const RECT v = view();
    Canvas &c = *g_frame;
    c.insert(*g_list, v.left, v.top);
    const RECT edge{v.right, v.top, s.cx - 1, v.bottom};
    c.fill(edge, ui::kPanel);
    const int tall = v.bottom - v.top;
    if (g_height > tall) {
        int len = std::max(px(24), tall * tall / g_height), at = v.top + (tall - len) * g_scroll / (g_height - tall);
        c.round({s.cx - px(8), at, s.cx - px(5), at + len}, px(1), ui::kFaint, 160);
    }
    c.opaque(edge);
    place();
}

static void caret(bool on) {
    if (on == g_caret) return;
    g_caret = on;
    if (on) {
        CreateCaret(g_window, nullptr, 1, px(18));
        ShowCaret(g_window);
        g_frame_old = true;
        draw();
    } else {
        DestroyCaret();
    }
}

static void look() {
    if (g_looking) return;
    g_looking = true;
    HANDLE t = CreateThread(nullptr, 0, [](void *) -> DWORD {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        auto *all = programs::find();
        CoUninitialize();
        PostMessageW(g_window, kFound, 0, reinterpret_cast<LPARAM>(all));
        return 0;
    }, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

static POINT g_pointer;

static bool tapped_beside() {
    POINT at;
    RECT r;
    LASTINPUTINFO last{sizeof last};
    GetCursorPos(&at);
    GetWindowRect(g_window, &r);
    GetLastInputInfo(&last);
    return !PtInRect(&r, at) && (at.x != g_pointer.x || at.y != g_pointer.y) && GetTickCount() - last.dwTime < 1000;
}

void hide() {
    if (!g_shown) return;
    g_shown = false;
    g_down = false;
    g_renaming = false;
    KillTimer(g_window, kSlide);
    KillTimer(g_window, kGlide);
    ShowWindow(g_window, SW_HIDE);
    Canvas(1, 1).show(g_window, 0, 0);
    g_list.reset();
    g_frame.reset();
}

static void show() {
    g_shown = true;
    g_typed.clear();
    g_page = Page::Pinned;
    g_open_group = -1;
    g_renaming = false;
    g_scroll = 0;
    g_selected = -1;
    g_opened = GetTickCount64();
    GetCursorPos(&g_pointer);
    g_frame_old = true;
    layout();
    draw();
    ShowWindow(g_window, SW_SHOW);
    SetForegroundWindow(g_window);
    SetFocus(g_window);
    SetTimer(g_window, kSlide, ui::kSlideTick, nullptr);
    look();
}

static void commit_rename() {
    if (!g_renaming) return;
    g_renaming = false;
    if (g_open_group >= 0 && g_open_group < static_cast<int>(g_groups.size())) {
        std::wstring trimmed = g_rename_buf;
        while (!trimmed.empty() && iswspace(trimmed.back())) trimmed.pop_back();
        if (!trimmed.empty()) {
            g_groups[g_open_group].name = trimmed;
            save_groups();
        }
    }
    layout();
    draw();
}

static void switch_page(Page next, int target_scroll = 0) {
    g_renaming = false;
    g_page = next;
    g_open_group = -1;
    g_scroll = target_scroll;
    g_selected = -1;
    layout();
    if (target_scroll > 0) {
        const RECT v = view();
        g_scroll = std::clamp(target_scroll, 0, std::max(0, g_height - static_cast<int>(v.bottom - v.top)));
    }
    draw();
}

static void activate_item(int item) {
    if (item < 0 && !g_typed.empty()) {
        std::wstring file = g_typed, args;
        bool quoted = file[0] == L'"';
        size_t end = quoted ? file.find(L'"', 1) : file.find(L' ');
        if (end != std::wstring::npos) {
            args = file.substr(end + 1);
            file = file.substr(quoted ? 1 : 0, end - (quoted ? 1 : 0));
        }
        hide();
        ui::open(file.c_str(), args.c_str());
        return;
    }
    if (item < 0 || item >= static_cast<int>(g_items.size())) return;
    const Item it = g_items[item];
    if (!it.enabled) return;
    switch (it.kind) {
        case Kind::Program:
            hide();
            programs::start(g_all[it.index]);
            break;
        case Kind::Group:
            g_open_group = it.index;
            g_renaming = false;
            g_scroll = 0;
            g_selected = -1;
            layout();
            draw();
            break;
        case Kind::HeaderBtn:
            if (it.index == 0) switch_page(Page::AllApps);
            else if (it.index == 1) switch_page(g_page == Page::AzJump ? Page::AllApps : Page::Pinned);
            else if (it.index == 2) switch_page(Page::AzJump);
            break;
        case Kind::LetterHeader:
            switch_page(Page::AzJump);
            break;
        case Kind::AzTile: {
            const int bucket = it.index;
            g_page = Page::AllApps;
            g_open_group = -1;
            g_scroll = 0;
            g_selected = -1;
            layout();
            if (bucket >= 0 && bucket < 27 && g_letter_y[bucket] >= 0) {
                const RECT v = view();
                g_scroll = std::clamp(g_letter_y[bucket], 0, std::max(0, g_height - static_cast<int>(v.bottom - v.top)));
            }
            draw();
            break;
        }
        case Kind::GroupBack:
            commit_rename();
            g_open_group = -1;
            g_scroll = 0;
            g_selected = -1;
            layout();
            draw();
            break;
        case Kind::GroupRename:
            if (it.index >= 0 && it.index < static_cast<int>(g_groups.size())) {
                g_renaming = true;
                g_rename_buf = g_groups[it.index].name;
                caret(false);
                g_list_old = true;
                draw();
            }
            break;
        case Kind::GroupUngroup:
            if (it.index >= 0 && it.index < static_cast<int>(g_groups.size())) {
                g_renaming = false;
                g_groups.erase(g_groups.begin() + it.index);
                save_groups();
                g_open_group = -1;
                g_scroll = 0;
                g_selected = -1;
                layout();
                draw();
            }
            break;
    }
}

static int item_at(int x, int y) {
    RECT v = view();
    POINT p{x, y};
    if (!PtInRect(&v, p)) return -1;
    p.x -= v.left;
    p.y += g_scroll - v.top;
    for (size_t i = 0; i < g_items.size(); i++)
        if (PtInRect(&g_items[i].r, p)) return static_cast<int>(i);
    return -1;
}

static void select(int item) {
    if (item == g_selected) return;
    g_selected = item;
    draw();
}

static void scroll_to(int y) {
    const RECT v = view();
    y = std::clamp(y, 0, std::max(0, g_height - static_cast<int>(v.bottom - v.top)));
    if (y == g_scroll) return;
    g_scroll = y;
    draw();
}

static void move(int dx, int dy) {
    if (g_items.empty()) return;
    int best = -1;
    if (g_selected < 0) {
        best = 0;
    } else {
        const RECT &from = g_items[g_selected].r;
        LONG least = 0x7FFFFFFF, fx = (from.left + from.right) / 2, fy = (from.top + from.bottom) / 2;
        for (size_t i = 0; i < g_items.size(); i++) {
            if (!g_items[i].enabled) continue;
            const RECT &r = g_items[i].r;
            LONG x = (r.left + r.right) / 2 - fx, y = (r.top + r.bottom) / 2 - fy;
            if (dx ? (x * dx <= 0 || y) : y * dy <= 0) continue;
            LONG away = labs(x) + labs(y) * 8;
            if (away < least) least = away, best = static_cast<int>(i);
        }
    }
    if (best < 0) return;
    g_selected = best;
    RECT v = view();
    const RECT &r = g_items[best].r;
    if (r.top < g_scroll) g_scroll = r.top - px(36);
    if (r.bottom > g_scroll + v.bottom - v.top) g_scroll = r.bottom - (v.bottom - v.top);
    g_scroll = std::max(g_scroll, 0);
    draw();
}

static void typed_changed() {
    caret(true);
    g_renaming = false;
    g_frame_old = true;
    g_scroll = 0;
    layout();
    g_selected = !g_typed.empty() && !g_items.empty() ? 0 : -1;
    draw();
}

static void item_menu(int item, POINT at) {
    const Item it = g_items[item];
    if (it.kind == Kind::Group) {
        HMENU menu = ui::popup_menu();
        AppendMenuW(menu, MF_STRING, 1, text_of(Text::RenameGroup));
        AppendMenuW(menu, MF_STRING, 2, text_of(Text::Ungroup));
        UINT cmd = TrackPopupMenu(menu, Canvas::menu(TPM_RETURNCMD), at.x, at.y, 0, g_window, nullptr);
        DestroyMenu(menu);
        if (cmd == 1 && it.index >= 0 && it.index < static_cast<int>(g_groups.size())) {
            g_open_group = it.index;
            g_renaming = true;
            g_rename_buf = g_groups[it.index].name;
            g_scroll = 0;
            g_selected = -1;
            layout();
            draw();
        } else if (cmd == 2 && it.index >= 0 && it.index < static_cast<int>(g_groups.size())) {
            g_groups.erase(g_groups.begin() + it.index);
            save_groups();
            layout();
            draw();
        }
        return;
    }
    if (it.kind != Kind::Program) return;
    const int program = it.index;
    const programs::Program p = g_all[program];
    auto pinned = std::find_if(g_pins.begin(), g_pins.end(), [&](const std::wstring &q) { return index_of(q) == program; });
    const int in_group = group_of_program(program);
    const bool can_bar = !p.path.empty() && p.place.empty();
    const bool on_bar = can_bar && taskbar::is_pinned(p.path, p.target);

    HMENU menu = ui::popup_menu();
    AppendMenuW(menu, MF_STRING, 1, ui::word(pinned == g_pins.end() ? ui::Word::Pin : ui::Word::Unpin));
    if (can_bar) AppendMenuW(menu, MF_STRING, 4, text_of(on_bar ? Text::UnpinFromTaskbar : Text::PinToTaskbar));
    AppendMenuW(menu, MF_STRING, 2, ui::word(ui::Word::ToDesktop));
    if (programs::can_limit(p)) AppendMenuW(menu, MF_STRING, 3, text_of(Text::NoAdmin));

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (in_group >= 0) {
        AppendMenuW(menu, MF_STRING, 5, text_of(Text::RemoveFromGroup));
    } else {
        AppendMenuW(menu, MF_STRING, 6, text_of(Text::NewGroup));
        if (!g_groups.empty()) {
            HMENU sub = ui::popup_menu();
            for (size_t gi = 0; gi < g_groups.size() && gi < 32; ++gi)
                AppendMenuW(sub, MF_STRING, 100 + static_cast<UINT>(gi), g_groups[gi].name.c_str());
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(sub), text_of(Text::AddToGroup));
        }
    }

    UINT command = TrackPopupMenu(menu, Canvas::menu(TPM_RETURNCMD), at.x, at.y, 0, g_window, nullptr);
    DestroyMenu(menu);
    if (command == 4) {
        taskbar::toggle_pin(p.path, p.name, p.target);
        return;
    }
    if (command == 3) {
        hide();
        return programs::start_limited(p);
    }
    if (command == 2) {
        programs::to_desktop(p);
        return;
    }
    if (command == 5) {
        remove_from_groups(program);
        layout();
        draw();
        return;
    }
    if (command == 6) {
        ensure_pinned(p.path, program);
        remove_from_groups(program);
        AppGroup ng;
        ng.name = text_of(Text::FolderDefault);
        ng.paths.push_back(p.path);
        g_groups.push_back(std::move(ng));
        save_groups();
        g_page = Page::Pinned;
        g_open_group = static_cast<int>(g_groups.size()) - 1;
        g_renaming = true;
        g_rename_buf = g_groups[g_open_group].name;
        layout();
        draw();
        return;
    }
    if (command >= 100 && command < 100 + g_groups.size()) {
        size_t gi = command - 100;
        ensure_pinned(p.path, program);
        remove_from_groups(program);
        if (gi < g_groups.size()) {
            g_groups[gi].paths.push_back(p.path);
            save_groups();
        }
        layout();
        draw();
        return;
    }
    if (command != 1) return;
    if (pinned == g_pins.end()) {
        g_pins.push_back(p.path);
    } else {
        std::erase_if(g_pins, [&](const std::wstring &q) { return index_of(q) == program; });
        remove_from_groups(program);
    }
    programs::set_pins(g_pins);
    layout();
    draw();
}

void power_menu(HWND owner, POINT at) {
    HMENU menu = ui::popup_menu();
    AppendMenuW(menu, MF_STRING, 1, ui::word(ui::Word::ShutDown));
    AppendMenuW(menu, MF_STRING, 2, ui::word(ui::Word::Restart));
    UINT command = TrackPopupMenu(menu, Canvas::menu(TPM_RETURNCMD | TPM_BOTTOMALIGN | TPM_RIGHTALIGN), at.x, at.y, 0, owner, nullptr);
    DestroyMenu(menu);
    if (!command) return;
    hide();
    CloseHandle(ui::end_session(command == 2));
}

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    const POINT pointer = Canvas::pointer(w, lp);
    const int x = pointer.x, y = pointer.y;
    switch (msg) {
        case kFound: {
            auto *all = reinterpret_cast<std::vector<Program> *>(lp);
            std::swap(g_all, *all);
            for (Program &p : *all)
                if (p.icon) DestroyIcon(p.icon);
            delete all;
            g_looking = false;
            layout();
            if (g_selected < 0 && !g_typed.empty() && !g_items.empty()) g_selected = 0;
            draw();
            return 0;
        }
        case WM_TIMER:
            if (wp == kSlide) {
                if (GetTickCount64() - g_opened >= ui::kSlideTime) KillTimer(w, kSlide);
                place();
            } else if (wp == kGlide) {
                const DWORD now = GetTickCount(), past = std::min<DWORD>(now - g_last_time, 50);
                const int before = g_scroll;
                g_last_time = now;
                g_glide += g_speed * past;
                g_speed *= std::pow(0.997f, static_cast<float>(past));
                scroll_to(static_cast<int>(g_glide));
                if (std::fabs(g_speed) < 0.05f || (g_scroll == before && std::fabs(g_glide - g_scroll) >= 1)) KillTimer(w, kGlide);
            }
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) != WA_INACTIVE) return 0;
            if (g_shown && GetTickCount64() - g_begun < 30000 && reinterpret_cast<HWND>(lp) == taskbar::desktop() && GetAsyncKeyState(VK_LBUTTON) >= 0 && !tapped_beside())
                PostMessageW(w, kBack, 0, 0);
            else hide();
            return 0;
        case kPinned:
            g_pins = programs::pins();
            load_groups();
            look();
            return 0;
        case kBack:
            if (g_shown) SetForegroundWindow(w), SetFocus(w);
            return 0;
        case WM_KILLFOCUS: caret(false); return 0;
        case WM_LBUTTONDOWN:
            g_down = true;
            g_dragged = KillTimer(w, kGlide);
            g_speed = 0;
            g_down_x = x;
            g_last_y = y;
            g_last_time = GetMessageTime();
            g_down_y = y;
            g_down_scroll = g_scroll;
            g_down_item = item_at(x, y);
            SetCapture(w);
            select(g_down_item);
            return 0;
        case WM_MOUSEMOVE:
            if (g_down && (g_dragged || abs(y - g_down_y) > px(8) || abs(x - g_down_x) > px(8))) {
                g_dragged = true;
                // Only scroll when moving vertically; horizontal drag between pinned tiles drops into a group on release.
                if (abs(y - g_down_y) >= abs(x - g_down_x) || g_page != Page::Pinned || g_open_group >= 0) {
                    if (const DWORD now = GetMessageTime(); now != g_last_time) {
                        g_speed = g_speed * .4f + .6f * static_cast<float>(g_last_y - y) / static_cast<float>(now - g_last_time);
                        g_last_time = now;
                        g_last_y = y;
                    }
                    scroll_to(g_down_scroll + g_down_y - y);
                } else {
                    select(item_at(x, y));
                }
            } else if (!g_down) {
                select(item_at(x, y));
            }
            return 0;
        case WM_LBUTTONUP: {
            bool click = g_down && !g_dragged;
            int src_item = g_down_item;
            g_down = false;
            g_down_item = -1;
            ReleaseCapture();
            // Dragging a pinned app onto another pinned app or folder creates / adds to an app group.
            if (g_dragged && g_typed.empty() && g_page == Page::Pinned && g_open_group < 0 &&
                src_item >= 0 && src_item < static_cast<int>(g_items.size()) && g_items[src_item].kind == Kind::Program) {
                int dst_item = item_at(x, y);
                if (dst_item >= 0 && dst_item != src_item && dst_item < static_cast<int>(g_items.size())) {
                    const Item &src = g_items[src_item];
                    const Item &dst = g_items[dst_item];
                    const std::wstring src_path = g_all[src.index].path;
                    if (dst.kind == Kind::Group && dst.index >= 0 && dst.index < static_cast<int>(g_groups.size())) {
                        ensure_pinned(src_path, src.index);
                        g_groups[dst.index].paths.push_back(src_path);
                        save_groups();
                        layout();
                        draw();
                        return 0;
                    }
                    if (dst.kind == Kind::Program && dst.index != src.index) {
                        const std::wstring dst_path = g_all[dst.index].path;
                        ensure_pinned(src_path, src.index);
                        ensure_pinned(dst_path, dst.index);
                        AppGroup ng;
                        ng.name = text_of(Text::FolderDefault);
                        ng.paths.push_back(dst_path);
                        ng.paths.push_back(src_path);
                        g_groups.push_back(std::move(ng));
                        save_groups();
                        layout();
                        draw();
                        return 0;
                    }
                }
            }
            if (g_dragged && static_cast<DWORD>(GetMessageTime()) - g_last_time < 60 && std::fabs(g_speed) > 0.2f) {
                g_glide = static_cast<float>(g_scroll);
                g_last_time = GetTickCount();
                SetTimer(w, kGlide, 15, nullptr);
            }
            if (!click) return 0;
            RECT power = power_button(), search = search_box();
            POINT p{x, y};
            if (g_renaming && (item_at(x, y) < 0 || g_items[item_at(x, y)].kind != Kind::GroupRename)) commit_rename();
            caret(PtInRect(&search, p));
            if (PtInRect(&power, p)) {
                power_menu(w, Canvas::on_screen(w, {power.right, power.top}));
            } else if (int item = item_at(x, y); item >= 0) {
                activate_item(item);
            }
            return 0;
        }
        case WM_RBUTTONUP:
            if (int item = item_at(x, y); item >= 0) {
                select(item);
                item_menu(item, Canvas::on_screen(w, pointer));
            }
            return 0;
        case WM_MOUSEWHEEL: scroll_to(g_scroll - GET_WHEEL_DELTA_WPARAM(wp) * px(60) / WHEEL_DELTA); return 0;
        case WM_KEYDOWN:
            switch (wp) {
                case VK_ESCAPE:
                    if (g_renaming) {
                        g_renaming = false;
                        g_list_old = true;
                        draw();
                    } else if (!g_typed.empty()) {
                        g_typed.clear(), typed_changed();
                    } else if (g_page == Page::AzJump) {
                        switch_page(Page::AllApps);
                    } else if (g_page == Page::AllApps) {
                        switch_page(Page::Pinned);
                    } else if (g_open_group >= 0) {
                        g_open_group = -1;
                        layout();
                        draw();
                    } else {
                        hide();
                    }
                    return 0;
                case VK_RETURN:
                    if (g_renaming) commit_rename();
                    else activate_item(g_selected);
                    return 0;
                case VK_LEFT: if (!g_renaming) move(Canvas::from_right ? 1 : -1, 0); return 0;
                case VK_RIGHT: if (!g_renaming) move(Canvas::from_right ? -1 : 1, 0); return 0;
                case VK_UP: if (!g_renaming) move(0, -1); return 0;
                case VK_DOWN: if (!g_renaming) move(0, 1); return 0;
            }
            return 0;
        case WM_CHAR:
            if (g_renaming) {
                if (wp == VK_BACK) {
                    if (!g_rename_buf.empty()) g_rename_buf.pop_back();
                } else if (wp >= 32 && g_rename_buf.size() < 28) {
                    g_rename_buf += static_cast<wchar_t>(wp);
                } else {
                    return 0;
                }
                g_list_old = true;
                draw();
                return 0;
            }
            if (g_page == Page::AzJump && g_typed.empty() && wp >= 32) {
                wchar_t u = static_cast<wchar_t>(towupper(static_cast<wchar_t>(wp)));
                int b = (u >= L'A' && u <= L'Z') ? (1 + u - L'A') : (u == L'#' ? 0 : -1);
                if (b >= 0 && g_letter_has[b]) {
                    g_page = Page::AllApps;
                    g_scroll = 0;
                    layout();
                    if (g_letter_y[b] >= 0) {
                        const RECT v = view();
                        g_scroll = std::clamp(g_letter_y[b], 0, std::max(0, g_height - static_cast<int>(v.bottom - v.top)));
                    }
                    draw();
                    return 0;
                }
            }
            if (wp == VK_BACK) {
                if (!g_typed.empty()) g_typed.pop_back();
            } else if (wp >= 32) {
                g_typed += static_cast<wchar_t>(wp);
            } else {
                return 0;
            }
            typed_changed();
            return 0;
        case WM_CLOSE: hide(); return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void init() {
    g_begun = GetTickCount64();
    g_window = ui::popup(L"PntStart", proc);
    g_pins = programs::pins();
    load_groups();
    look();
}

void toggle() {
    if (g_shown && GetTickCount64() - g_opened < 600) return;
    if (g_shown) hide();
    else show();
}

bool shown() { return g_shown; }

void fit() {
    if (!g_shown) return;
    g_frame_old = true;
    layout();
    draw();
}

}  // namespace start
