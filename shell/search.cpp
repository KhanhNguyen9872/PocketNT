#include "search.hpp"

#include "programs.hpp"
#include "taskbar.hpp"
#include "texts.hpp"

#include <objbase.h>
#include <windowsx.h>

#include <algorithm>
#include <cwctype>
#include <memory>
#include <string>
#include <vector>

using programs::Program;
using ui::px;

namespace search {

static constexpr UINT kFound = WM_APP + 20;
static constexpr UINT_PTR kSlide = 1;

enum class Tab { All = 0, Apps = 1, Settings = 2 };

struct SettingEntry {
    const wchar_t *name;
    const wchar_t *keywords;
    const wchar_t *file;
    const wchar_t *args;
    wchar_t glyph;
    bool open_taskbar_settings;
};

static const SettingEntry kSettings[] = {
    {L"Taskbar settings", L"taskbar settings align autohide combine position small search peek", nullptr, nullptr, 0xE713, true},
    {L"Task Manager", L"taskmgr cpu memory gpu processes performance", L"taskmgr.exe", nullptr, 0xE9D9, false},
    {L"Control Panel", L"control settings system", L"control.exe", nullptr, 0xE713, false},
    {L"File Explorer", L"explorer files folders drive", L"explorer.exe", L"C:\\", 0xE8B7, false},
    {L"Command Prompt", L"cmd terminal console shell", L"cmd.exe", nullptr, 0xE756, false},
    {L"PowerShell", L"powershell ps terminal console", L"powershell.exe", nullptr, 0xE756, false},
    {L"Notepad", L"notepad text editor", L"notepad.exe", nullptr, 0xE70F, false},
    {L"Registry Editor", L"regedit registry", L"regedit.exe", nullptr, 0xE74C, false},
    {L"Power Options", L"power battery sleep plan powercfg", L"control.exe", L"powercfg.cpl", 0xE83F, false},
    {L"Network Connections", L"network wifi ethernet lan adapter ncpa", L"control.exe", L"ncpa.cpl", 0xE701, false},
    {L"Programs and Features", L"uninstall apps programs appwiz", L"control.exe", L"appwiz.cpl", 0xE74C, false},
    {L"Device Manager", L"devices hardware drivers devmgmt", L"devmgmt.msc", nullptr, 0xE964, false},
    {L"System Properties", L"system environment variables sysdm", L"control.exe", L"sysdm.cpl", 0xE770, false},
};

struct Result {
    enum class Kind { App, Setting, RunCommand } kind;
    int index = -1;
    std::wstring title;
    std::wstring subtitle;
    HICON icon = nullptr;
    wchar_t glyph = 0;
    RECT rect{};
};

static HWND g_window;
static bool g_shown, g_looking, g_caret;
static ULONGLONG g_opened;
static Tab g_tab = Tab::All;
static std::vector<Program> g_apps;
static std::wstring g_query;
static std::vector<Result> g_results;
static int g_selected = 0, g_hover = -1, g_tab_hover = -1;
static int g_scroll = 0, g_content_h = 0;
static SIZE g_size{};
static bool g_dragging = false;
static int g_drag_y = 0, g_drag_scroll = 0;
static std::unique_ptr<Canvas> g_frame;

static RECT input_rect() { return {px(20), px(18), g_size.cx - px(20), px(54)}; }
static RECT clear_rect() {
    RECT r = input_rect();
    return {r.right - px(34), r.top + px(4), r.right - px(6), r.bottom - px(4)};
}
static RECT tab_rect(int i) {
    const int x = px(20) + i * px(88);
    return {x, px(64), x + px(82), px(90)};
}
static RECT list_view() { return {px(14), px(98), g_size.cx - px(14), g_size.cy - px(16)}; }

static int match_rank(const std::wstring &haystack, const std::wstring &needle) {
    if (needle.empty()) return 0;
    for (const wchar_t *locale : {static_cast<const wchar_t *>(LOCALE_NAME_USER_DEFAULT), static_cast<const wchar_t *>(LOCALE_NAME_INVARIANT)}) {
        SetLastError(0);
        int at = FindNLSStringEx(locale, FIND_FROMSTART | LINGUISTIC_IGNORECASE, haystack.c_str(), -1, needle.c_str(), -1, nullptr, nullptr, nullptr, 0);
        if (at >= 0 || !GetLastError()) return at;
    }
    return -1;
}

static std::wstring trimmed_query() {
    std::wstring q = g_query;
    while (!q.empty() && iswspace(q.back())) q.pop_back();
    while (!q.empty() && iswspace(q.front())) q.erase(q.begin());
    return q;
}

static void rebuild() {
    const RECT work = ui::work_area();
    g_size = {
        std::min<int>(px(560), std::max<int>(px(300), work.right - work.left - px(24))),
        std::min<int>(px(520), std::max<int>(px(260), work.bottom - work.top - px(24))),
    };
    g_results.clear();
    const std::wstring q = trimmed_query();
    const RECT v = list_view();
    const int w = v.right - v.left;
    int y = 0;

    if (q.empty()) {
        if (g_tab == Tab::All || g_tab == Tab::Apps) {
            std::vector<int> top_idx = programs::recent(g_apps);
            for (int i = 0; i < static_cast<int>(g_apps.size()) && top_idx.size() < 8; ++i) {
                if (std::find(top_idx.begin(), top_idx.end(), i) == top_idx.end()) top_idx.push_back(i);
            }
            const int cols = std::max(2, std::min(4, w / px(120)));
            const int cw = w / cols, ch = px(78);
            int placed = 0;
            for (int idx : top_idx) {
                if (idx < 0 || idx >= static_cast<int>(g_apps.size())) continue;
                int col = placed % cols, row = placed / cols;
                RECT r{col * cw + px(4), y + row * ch + px(4), (col + 1) * cw - px(4), y + (row + 1) * ch - px(4)};
                g_results.push_back({Result::Kind::App, idx, g_apps[idx].name, text_of(Text::SearchApps), g_apps[idx].icon, 0, r});
                ++placed;
                if (placed >= (g_tab == Tab::Apps ? 16 : 8)) break;
            }
            if (placed > 0) y += ((placed + cols - 1) / cols) * ch + px(8);
        }
        if (g_tab == Tab::All || g_tab == Tab::Settings) {
            for (int i = 0; i < static_cast<int>(ARRAYSIZE(kSettings)); ++i) {
                RECT r{px(4), y, w - px(4), y + px(42)};
                const wchar_t *nm = kSettings[i].open_taskbar_settings ? text_of(Text::TaskbarSettings) : kSettings[i].name;
                g_results.push_back({Result::Kind::Setting, i, nm, text_of(Text::SearchSettings), nullptr, kSettings[i].glyph, r});
                y += px(44);
            }
        }
    } else {
        struct Scored { int rank; Result res; };
        std::vector<Scored> scored;
        if (g_tab == Tab::All || g_tab == Tab::Apps) {
            for (int i = 0; i < static_cast<int>(g_apps.size()); ++i) {
                int r1 = match_rank(g_apps[i].name, q);
                int r2 = r1 >= 0 ? -1 : match_rank(g_apps[i].also, q);
                if (r1 >= 0 || r2 >= 0) {
                    int rank = r1 >= 0 ? r1 : (500 + r2);
                    scored.push_back({rank, {Result::Kind::App, i, g_apps[i].name, text_of(Text::SearchApps), g_apps[i].icon, 0, {}}});
                }
            }
        }
        if (g_tab == Tab::All || g_tab == Tab::Settings) {
            for (int i = 0; i < static_cast<int>(ARRAYSIZE(kSettings)); ++i) {
                const wchar_t *nm = kSettings[i].open_taskbar_settings ? text_of(Text::TaskbarSettings) : kSettings[i].name;
                int r1 = match_rank(nm, q);
                int r2 = r1 >= 0 ? -1 : match_rank(kSettings[i].keywords, q);
                if (r1 >= 0 || r2 >= 0) {
                    int rank = r1 >= 0 ? (10 + r1) : (600 + r2);
                    scored.push_back({rank, {Result::Kind::Setting, i, nm, text_of(Text::SearchSettings), nullptr, kSettings[i].glyph, {}}});
                }
            }
        }
        std::sort(scored.begin(), scored.end(), [](const Scored &a, const Scored &b) { return a.rank < b.rank; });
        for (auto &sc : scored) {
            sc.res.rect = {px(4), y, w - px(4), y + px(46)};
            g_results.push_back(std::move(sc.res));
            y += px(48);
        }
        // Always offer direct Run command at the bottom of search results.
        RECT rr{px(4), y, w - px(4), y + px(46)};
        g_results.push_back({Result::Kind::RunCommand, -1, q, text_of(Text::SearchRun), nullptr, 0xE756, rr});
        y += px(48);
    }

    g_content_h = y;
    const int max_scroll = std::max<int>(0, g_content_h - (v.bottom - v.top));
    g_scroll = std::clamp(g_scroll, 0, max_scroll);
    if (g_results.empty()) g_selected = -1;
    else g_selected = std::clamp(g_selected, 0, static_cast<int>(g_results.size()) - 1);
}

static POINT anchor_pos(int pw, int ph) {
    const RECT work = ui::work_area();
    const int gap = px(12);
    const taskbar::Side s = taskbar::side();
    int x = work.left + gap, y = work.bottom - gap - ph;
    if (s == taskbar::Side::Bottom || s == taskbar::Side::Top) {
        if (taskbar::in_the_middle())
            x = std::max<int>(work.left + gap, (work.left + work.right - pw) / 2);
        else
            x = (Canvas::from_right ? GetSystemMetrics(SM_CXSCREEN) - work.right : work.left) + gap;
        y = (s == taskbar::Side::Top) ? (work.top + gap) : (work.bottom - gap - ph);
    } else if (s == taskbar::Side::Left) {
        x = work.left + gap;
        y = work.top + gap;
    } else {
        x = std::max<int>(work.left + gap, work.right - gap - pw);
        y = work.top + gap;
    }
    x = std::clamp<int>(x, work.left + px(4), std::max<int>(work.left + px(4), work.right - pw - px(4)));
    y = std::clamp<int>(y, work.top + px(4), std::max<int>(work.top + px(4), work.bottom - ph - px(4)));
    return {x, y};
}

static void place() {
    if (!g_shown || !g_frame) return;
    POINT pt = anchor_pos(g_frame->width, g_frame->height);
    ui::slide_panel_to(*g_frame, g_window, pt.x, pt.y, static_cast<int>(taskbar::side()), g_opened);
}

static void draw() {
    if (!g_shown) return;
    const int w = g_size.cx, h = g_size.cy;
    if (w <= 0 || h <= 0) return;
    g_frame = std::make_unique<Canvas>(w, h);
    Canvas &c = *g_frame;
    c.fill({0, 0, w, h}, ui::kPanel);

    // Search input box
    const RECT box = input_rect();
    const int rad = (box.bottom - box.top) / 2;
    c.round(box, rad, ui::kField);
    c.round({box.left, box.bottom - px(2), box.right, box.bottom}, px(1), ui::kAccent);
    c.symbol(0xE721, {box.left + px(10), box.top, box.left + px(36), box.bottom}, ui::kAccent, 14);
    RECT tr{box.left + px(40), box.top, g_query.empty() ? box.right - px(14) : box.right - px(38), box.bottom};
    c.text(g_query.empty() ? ui::word(ui::Word::SearchHint) : g_query.c_str(), tr,
           g_query.empty() ? ui::kFaint : ui::kText, ui::font(13));
    if (!g_query.empty()) {
        c.symbol(0xE711, clear_rect(), ui::kFaint, 10);
    }
    SIZE typed{};
    SelectObject(c.dc, ui::font(13));
    GetTextExtentPoint32W(c.dc, g_query.c_str(), static_cast<int>(g_query.size()), &typed);
    const int caret_x = std::min<int>(tr.left + typed.cx, tr.right);
    SetCaretPos(Canvas::from_right ? w - 1 - caret_x : caret_x, box.top + px(9));

    // Category tabs
    const wchar_t *tab_labels[3] = {text_of(Text::SearchAll), text_of(Text::SearchApps), text_of(Text::SearchSettings)};
    for (int i = 0; i < 3; ++i) {
        RECT r = tab_rect(i);
        const bool active = static_cast<int>(g_tab) == i;
        if (active) c.round(r, px(13), ui::kAccent);
        else if (g_tab_hover == i) c.round(r, px(13), ui::kHover);
        else c.round(r, px(13), ui::kHover, 100);
        COLORREF fg = active ? (GetRValue(ui::kAccent) * 299 + GetGValue(ui::kAccent) * 587 + GetBValue(ui::kAccent) * 114 > 140000 ? RGB(16, 16, 16) : RGB(255, 255, 255)) : ui::kText;
        c.text(tab_labels[i], r, fg, ui::font(12, active), DT_CENTER);
    }
    c.fill({px(16), px(94), w - px(16), px(95)}, ui::kBorder);

    // Results list inside clipped viewport
    const RECT v = list_view();
    const int vw = v.right - v.left, vh = v.bottom - v.top;
    Canvas list(vw, vh);
    list.fill({0, 0, vw, vh}, ui::kPanel);

    if (g_results.empty()) {
        list.text(ui::word(ui::Word::NoMatch), {0, px(24), vw, px(64)}, ui::kFaint, ui::font(12), DT_CENTER);
    } else {
        for (int i = 0; i < static_cast<int>(g_results.size()); ++i) {
            const Result &res = g_results[i];
            RECT r = res.rect;
            OffsetRect(&r, 0, -g_scroll);
            if (r.bottom <= 0 || r.top >= vh) continue;
            const bool sel = (i == g_selected), hov = (i == g_hover);
            if (sel) list.round(r, px(6), ui::kActive);
            else if (hov) list.round(r, px(6), ui::kHover);

            const bool is_tile = (r.bottom - r.top) > px(56);
            if (is_tile) {
                const int isz = px(28);
                if (res.icon) list.icon(res.icon, (r.left + r.right - isz) / 2, r.top + px(10), isz);
                else if (res.glyph) list.symbol(res.glyph, {r.left, r.top + px(8), r.right, r.top + px(40)}, ui::kAccent, 20);
                list.text(res.title.c_str(), {r.left + px(6), r.top + px(44), r.right - px(6), r.bottom - px(4)}, ui::kText, ui::font(11), DT_CENTER);
            } else {
                const int isz = px(22);
                if (res.icon) list.icon(res.icon, r.left + px(10), (r.top + r.bottom - isz) / 2, isz);
                else if (res.glyph) list.symbol(res.glyph, {r.left + px(8), r.top, r.left + px(38), r.bottom}, ui::kAccent, 16);
                list.text(res.title.c_str(), {r.left + px(44), r.top + px(4), r.right - px(10), (r.top + r.bottom) / 2 + px(2)}, ui::kText, ui::font(12, sel));
                list.text(res.subtitle.c_str(), {r.left + px(44), (r.top + r.bottom) / 2, r.right - px(10), r.bottom - px(4)}, ui::kFaint, ui::font(10));
            }
        }
    }
    c.insert(list, v.left, v.top);

    // Scrollbar indicator
    if (g_content_h > vh) {
        int len = std::max(px(24), vh * vh / g_content_h);
        int at = v.top + (vh - len) * g_scroll / std::max(1, g_content_h - vh);
        c.round({w - px(8), at, w - px(5), at + len}, px(1), ui::kFaint, 160);
    }

    c.panel(px(8), ui::kBorder);
    place();
}

static void launch(int idx) {
    if (idx < 0 || idx >= static_cast<int>(g_results.size())) return;
    const Result res = g_results[idx];
    hide();
    if (res.kind == Result::Kind::App && res.index >= 0 && res.index < static_cast<int>(g_apps.size())) {
        programs::start(g_apps[res.index]);
    } else if (res.kind == Result::Kind::Setting && res.index >= 0 && res.index < static_cast<int>(ARRAYSIZE(kSettings))) {
        const SettingEntry &se = kSettings[res.index];
        if (se.open_taskbar_settings) taskbar::open_settings();
        else if (se.file) ui::open(se.file, se.args);
    } else if (res.kind == Result::Kind::RunCommand && !res.title.empty()) {
        ui::open(res.title.c_str());
    }
}

static void context_menu(int idx, POINT at) {
    if (idx < 0 || idx >= static_cast<int>(g_results.size())) return;
    const Result &res = g_results[idx];
    if (res.kind != Result::Kind::App || res.index < 0 || res.index >= static_cast<int>(g_apps.size())) return;
    const Program p = g_apps[res.index];
    const bool can_bar = !p.path.empty() && p.place.empty();
    const bool pinned = can_bar && taskbar::is_pinned(p.path, p.target);
    enum { kOpen = 1, kPin = 2, kNoAdmin = 3 };
    HMENU m = ui::popup_menu();
    AppendMenuW(m, MF_STRING, kOpen, text_of(Text::Open));
    if (can_bar) AppendMenuW(m, MF_STRING, kPin, text_of(pinned ? Text::UnpinFromTaskbar : Text::PinToTaskbar));
    if (programs::can_limit(p)) AppendMenuW(m, MF_STRING, kNoAdmin, text_of(Text::NoAdmin));
    UINT cmd = TrackPopupMenu(m, Canvas::menu(TPM_RETURNCMD), at.x, at.y, 0, g_window, nullptr);
    DestroyMenu(m);
    if (cmd == kOpen) {
        hide();
        programs::start(p);
    } else if (cmd == kPin) {
        taskbar::toggle_pin(p.path, p.name, p.target);
    } else if (cmd == kNoAdmin) {
        hide();
        programs::start_limited(p);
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

static int hit_result(POINT p) {
    const RECT v = list_view();
    if (!PtInRect(&v, p)) return -1;
    POINT lp{p.x - v.left, p.y - v.top + g_scroll};
    for (int i = 0; i < static_cast<int>(g_results.size()); ++i)
        if (PtInRect(&g_results[i].rect, lp)) return i;
    return -1;
}

static void ensure_visible(int idx) {
    if (idx < 0 || idx >= static_cast<int>(g_results.size())) return;
    const RECT v = list_view();
    const int vh = v.bottom - v.top;
    const RECT &r = g_results[idx].rect;
    if (r.top < g_scroll) g_scroll = r.top;
    else if (r.bottom > g_scroll + vh) g_scroll = r.bottom - vh;
    g_scroll = std::clamp(g_scroll, 0, std::max(0, g_content_h - vh));
}

bool shown() { return g_shown; }

void hide() {
    if (!g_shown) return;
    g_shown = false;
    g_dragging = false;
    KillTimer(g_window, kSlide);
    if (g_caret) {
        DestroyCaret();
        g_caret = false;
    }
    ShowWindow(g_window, SW_HIDE);
    Canvas(1, 1).show(g_window, 0, 0);
    g_frame.reset();
    taskbar::changed();
}

void fit() {
    if (!g_shown) return;
    rebuild();
    draw();
}

void open(const wchar_t *initial) {
    g_shown = true;
    g_query = initial ? initial : L"";
    g_tab = Tab::All;
    g_scroll = 0;
    g_selected = 0;
    g_hover = -1;
    g_tab_hover = -1;
    g_opened = GetTickCount64();
    rebuild();
    draw();
    ShowWindow(g_window, SW_SHOW);
    SetForegroundWindow(g_window);
    SetFocus(g_window);
    if (!g_caret) {
        CreateCaret(g_window, nullptr, 1, px(18));
        ShowCaret(g_window);
        g_caret = true;
        draw();
    }
    SetTimer(g_window, kSlide, ui::kSlideTick, nullptr);
    look();
    taskbar::changed();
}

void toggle() {
    if (g_shown) return hide();
    open();
}

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    const POINT p = Canvas::pointer(w, lp);
    switch (msg) {
        case kFound: {
            g_looking = false;
            std::unique_ptr<std::vector<Program>> fresh(reinterpret_cast<std::vector<Program> *>(lp));
            if (fresh) {
                for (Program &old : g_apps)
                    if (old.icon) DestroyIcon(old.icon);
                g_apps = std::move(*fresh);
                if (g_shown) {
                    rebuild();
                    draw();
                }
            }
            return 0;
        }
        case WM_TIMER:
            if (wp == kSlide) {
                if (GetTickCount64() - g_opened >= ui::kSlideTime) KillTimer(w, kSlide);
                place();
            }
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && g_shown) hide();
            return 0;
        case WM_CHAR:
            if (wp == VK_BACK) {
                if (!g_query.empty()) {
                    g_query.pop_back();
                    g_scroll = 0;
                    g_selected = 0;
                    rebuild();
                    draw();
                }
            } else if (wp >= 32) {
                g_query.push_back(static_cast<wchar_t>(wp));
                g_scroll = 0;
                g_selected = 0;
                rebuild();
                draw();
            }
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                hide();
            } else if (wp == VK_RETURN) {
                launch(g_selected >= 0 ? g_selected : 0);
            } else if (wp == VK_DOWN && !g_results.empty()) {
                g_selected = (g_selected + 1) % static_cast<int>(g_results.size());
                ensure_visible(g_selected);
                draw();
            } else if (wp == VK_UP && !g_results.empty()) {
                g_selected = (g_selected - 1 + static_cast<int>(g_results.size())) % static_cast<int>(g_results.size());
                ensure_visible(g_selected);
                draw();
            } else if (wp == VK_TAB) {
                g_tab = static_cast<Tab>((static_cast<int>(g_tab) + 1) % 3);
                g_scroll = 0;
                g_selected = 0;
                rebuild();
                draw();
            }
            return 0;
        case WM_MOUSEWHEEL: {
            const RECT v = list_view();
            int max_scroll = std::max<int>(0, g_content_h - (v.bottom - v.top));
            g_scroll = std::clamp(g_scroll - GET_WHEEL_DELTA_WPARAM(wp) * px(40) / WHEEL_DELTA, 0, max_scroll);
            draw();
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (g_dragging) {
                const RECT v = list_view();
                int max_scroll = std::max<int>(0, g_content_h - (v.bottom - v.top));
                g_scroll = std::clamp<int>(g_drag_scroll - (p.y - g_drag_y), 0, max_scroll);
                draw();
                return 0;
            }
            int th = -1;
            for (int i = 0; i < 3; ++i) {
                RECT tr = tab_rect(i);
                if (PtInRect(&tr, p)) { th = i; break; }
            }
            int rh = hit_result(p);
            if (th != g_tab_hover || rh != g_hover) {
                g_tab_hover = th;
                g_hover = rh;
                draw();
            }
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, w, 0};
            TrackMouseEvent(&t);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (g_hover != -1 || g_tab_hover != -1) {
                g_hover = -1;
                g_tab_hover = -1;
                draw();
            }
            return 0;
        case WM_LBUTTONDOWN: {
            const RECT v = list_view();
            if (PtInRect(&v, p)) {
                g_dragging = true;
                g_drag_y = p.y;
                g_drag_scroll = g_scroll;
                SetCapture(w);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            bool moved = g_dragging && std::abs(p.y - g_drag_y) > px(8);
            if (g_dragging) {
                g_dragging = false;
                ReleaseCapture();
            }
            if (moved) return 0;
            if (!g_query.empty()) {
                RECT cr = clear_rect();
                if (PtInRect(&cr, p)) {
                    g_query.clear();
                    g_scroll = 0;
                    g_selected = 0;
                    rebuild();
                    draw();
                    return 0;
                }
            }
            for (int i = 0; i < 3; ++i) {
                RECT tr = tab_rect(i);
                if (PtInRect(&tr, p)) {
                    g_tab = static_cast<Tab>(i);
                    g_scroll = 0;
                    g_selected = 0;
                    rebuild();
                    draw();
                    return 0;
                }
            }
            int idx = hit_result(p);
            if (idx >= 0) launch(idx);
            return 0;
        }
        case WM_RBUTTONUP: {
            int idx = hit_result(p);
            if (idx >= 0) context_menu(idx, Canvas::on_screen(w, p));
            return 0;
        }
        case WM_CLOSE: hide(); return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void init() {
    g_window = ui::popup(L"PntSearch", proc);
    look();
}

}
