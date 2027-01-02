// Personalization panel: Windows 11-style Colors & Background settings with live desktop preview,
// Dark/Light mode, Transparency toggle, 48-color Windows palette + Recent & Custom color picker,
// accent on Start/taskbar & title bars, Picture / Solid color / Slideshow wallpaper, and draggable scrollbar.
#include "personalize.hpp"

#include "canvas.hpp"
#include "taskbar.hpp"
#include "texts.hpp"
#include "ui.hpp"
#include "wallpaper.hpp"

#include <commdlg.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windowsx.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using ui::px;

namespace personalize {

static HWND g_window;
static bool g_shown;
static int g_tab = 0;  // 0: Colors, 1: Background
static int g_hover = -1;
static int g_scroll = 0, g_content_h = 0;
static bool g_dragging = false, g_sb_drag = false, g_sb_hover = false, g_tracking = false;
static int g_drag_y = 0, g_drag_scroll = 0, g_sb_grab_y = 0;
static int g_win_x = 0, g_win_y = 0;
static bool g_positioned = false;

static std::unique_ptr<Canvas> g_frame, g_content, g_thumb;
static int g_thumb_w = 0, g_thumb_h = 0;
static bool g_thumb_dirty = true;
static bool g_layout_dirty = true;
static bool g_frame_dirty = true;
static bool g_content_dirty = true;

static constexpr wchar_t kRecentAccentsVal[] = L"RecentAccents";
static std::vector<COLORREF> g_recent_accents;

// Official 48-color Windows 11 Accent Palette (9 columns x 5 rows + 3 swatches on row 6).
static constexpr COLORREF kWindowsColors[48] = {
    // Row 1: Yellows, Oranges, Reds
    RGB(255, 185, 0),   RGB(255, 140, 0),   RGB(247, 99, 12),   RGB(202, 80, 16),   RGB(218, 59, 1),
    RGB(239, 105, 80),  RGB(209, 52, 56),   RGB(255, 67, 67),   RGB(231, 72, 86),
    // Row 2: Crimsons, Pinks, Purples, Blues
    RGB(232, 17, 35),   RGB(234, 0, 94),    RGB(195, 0, 82),    RGB(227, 0, 140),   RGB(191, 0, 119),
    RGB(194, 57, 179),  RGB(154, 0, 137),   RGB(0, 120, 215),   RGB(0, 99, 177),
    // Row 3: Lavenders, Violets, Teals
    RGB(142, 140, 216), RGB(107, 105, 214), RGB(135, 100, 184), RGB(116, 77, 169),  RGB(177, 70, 194),
    RGB(136, 23, 152),  RGB(0, 153, 188),   RGB(45, 125, 154),  RGB(0, 183, 195),
    // Row 4: Greens, Grays, Slates
    RGB(3, 131, 135),   RGB(0, 178, 148),   RGB(1, 133, 116),   RGB(0, 204, 106),   RGB(16, 137, 62),
    RGB(122, 117, 116), RGB(93, 90, 88),    RGB(104, 118, 138), RGB(81, 92, 107),
    // Row 5: Sages, Olives, Neutrals
    RGB(86, 124, 115),  RGB(72, 104, 96),   RGB(73, 130, 5),    RGB(16, 124, 16),   RGB(118, 118, 118),
    RGB(76, 74, 72),    RGB(105, 121, 126), RGB(74, 84, 89),    RGB(100, 124, 100),
    // Row 6: Moss, Ochre, Taupe
    RGB(82, 94, 84),    RGB(132, 117, 69),  RGB(126, 115, 95),
};

// Curated 24 solid desktop background swatches (8 columns x 3 rows).
static constexpr COLORREF kSolidSwatches[24] = {
    RGB(24, 24, 28),   RGB(32, 58, 92),   RGB(16, 82, 82),   RGB(28, 78, 52),
    RGB(76, 46, 36),   RGB(92, 30, 50),   RGB(64, 42, 92),   RGB(56, 68, 82),
    RGB(0, 99, 177),   RGB(0, 120, 212),  RGB(0, 153, 188),  RGB(1, 133, 116),
    RGB(16, 124, 16),  RGB(73, 130, 5),   RGB(132, 117, 69), RGB(116, 98, 76),
    RGB(195, 0, 82),   RGB(136, 23, 152), RGB(116, 77, 169), RGB(104, 118, 138),
    RGB(76, 74, 72),   RGB(44, 44, 48),   RGB(232, 236, 242),RGB(245, 245, 245),
};

static constexpr int kIntervals[4] = {1, 5, 15, 30};

enum HitId {
    kClose = 0,
    kTabColors = 1,
    kTabBackground = 2,

    // Colors tab
    kThemeDark = 10,
    kThemeLight = 11,
    kToggleTransparency = 12,
    kAccentModeManual = 13,
    kAccentModeAuto = 14,
    kAccentModeAndroid = 15,
    kCustomAccentBtn = 16,
    kToggleAccentShell = 17,
    kToggleAccentTitles = 18,
    kRecentBase = 30,    // 30..34
    kWinColorBase = 40,  // 40..87

    // Background tab
    kModePicture = 100,
    kModeSolid = 101,
    kModeSlideshow = 102,
    kPickPicture = 103,
    kPickFolder = 104,
    kNextSlide = 105,
    kCustomSolidBtn = 106,
    kIntervalBase = 110,  // 110..113
    kSolidBase = 120,     // 120..143
};

struct Hit {
    int id;
    RECT r;
    bool in_scroll = true;
};

struct Layout {
    int w = 0, h = 0;
    RECT view{};
    RECT sb_track{};
    RECT preview_card{};
    // Colors tab card bounds (in scroll content coordinates)
    RECT mode_card{}, transp_card{}, accent_card{};
    int y_recent_lbl = 0, y_win_lbl = 0;
    RECT custom_row{}, shell_row{}, titles_row{};
    // Background tab bounds (in scroll content coordinates)
    RECT bg_card{}, bg_info{};
    int y_bg_label = 0, y_solid_lbl = 0;
    int content_h = 0;
    std::vector<Hit> hits;
};

static void load_recent_accents() {
    g_recent_accents.clear();
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, ui::kKey, kRecentAccentsVal, RRF_RT_REG_BINARY, nullptr, nullptr, &size) == ERROR_SUCCESS &&
        size >= 4 && size <= 5 * 4) {
        std::vector<DWORD> raw(size / 4);
        if (RegGetValueW(HKEY_CURRENT_USER, ui::kKey, kRecentAccentsVal, RRF_RT_REG_BINARY, nullptr, raw.data(), &size) == ERROR_SUCCESS) {
            for (DWORD v : raw) g_recent_accents.push_back(RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF));
        }
    }
    if (g_recent_accents.empty()) {
        g_recent_accents = {RGB(0, 120, 215), RGB(0, 183, 195), RGB(93, 90, 88), RGB(232, 17, 35), RGB(234, 0, 94)};
    }
}

static void push_recent_accent(COLORREF col) {
    std::erase_if(g_recent_accents, [&](COLORREF c) { return c == col; });
    g_recent_accents.insert(g_recent_accents.begin(), col);
    if (g_recent_accents.size() > 5) g_recent_accents.resize(5);
    std::vector<DWORD> raw;
    for (COLORREF c : g_recent_accents)
        raw.push_back((static_cast<DWORD>(GetRValue(c)) << 16) | (static_cast<DWORD>(GetGValue(c)) << 8) | GetBValue(c));
    RegSetKeyValueW(HKEY_CURRENT_USER, ui::kKey, kRecentAccentsVal, REG_BINARY, raw.data(), static_cast<DWORD>(raw.size() * 4));
}

static bool bright_color(COLORREF c) {
    return (GetRValue(c) * 299 + GetGValue(c) * 587 + GetBValue(c) * 114) > 145000;
}

static COLORREF pick_custom_color_dialog(COLORREF initial) {
    HMODULE mod = LoadLibraryW(L"comdlg32.dll");
    if (!mod) return CLR_INVALID;
    using ChooseColorFn = BOOL(WINAPI *)(LPCHOOSECOLORW);
    auto fn = reinterpret_cast<ChooseColorFn>(GetProcAddress(mod, "ChooseColorW"));
    COLORREF result = CLR_INVALID;
    if (fn) {
        static COLORREF custom[16] = {
            RGB(0, 120, 215), RGB(0, 183, 195), RGB(16, 137, 62), RGB(255, 185, 0),
            RGB(247, 99, 12), RGB(232, 17, 35), RGB(234, 0, 94),  RGB(136, 23, 152),
            RGB(107, 105, 214), RGB(81, 92, 107), RGB(76, 74, 72), RGB(132, 117, 69),
            RGB(24, 24, 28),  RGB(32, 58, 92),  RGB(16, 82, 82),  RGB(245, 245, 245),
        };
        CHOOSECOLORW cc{};
        cc.lStructSize = sizeof cc;
        cc.hwndOwner = g_window;
        cc.rgbResult = initial;
        cc.lpCustColors = custom;
        cc.Flags = CC_FULLOPEN | CC_RGBINIT;
        if (fn(&cc)) result = cc.rgbResult;
    }
    FreeLibrary(mod);
    return result;
}

static Layout compute_layout() {
    const RECT work = ui::work_area();
    Layout l;
    l.w = std::min<int>(px(520), std::max<int>(px(340), work.right - work.left - 2 * px(12)));
    l.h = std::min<int>(px(640), std::max<int>(px(320), work.bottom - work.top - 2 * px(12)));

    // Header buttons (fixed, outside scroll area)
    l.hits.push_back({kClose, {l.w - px(42), px(10), l.w - px(10), px(40)}, false});
    l.hits.push_back({kTabColors, {l.w - px(214), px(12), l.w - px(136), px(38)}, false});
    l.hits.push_back({kTabBackground, {l.w - px(130), px(12), l.w - px(48), px(38)}, false});

    l.view = {px(10), px(52), l.w - px(14), l.h - px(10)};
    l.sb_track = {l.w - px(14), l.view.top, l.w - px(1), l.view.bottom};

    const int vw = l.view.right - l.view.left;
    const int pad = px(10), right = vw - pad;
    int y = px(8);

    // Live Windows 11 desktop & window preview banner (at top of both tabs)
    const int prev_w = std::min<int>(px(248), right - pad);
    const int prev_h = px(132);
    l.preview_card = {pad, y, pad + prev_w, y + prev_h};
    y += prev_h + px(14);

    if (g_tab == 0) {
        // Card 1: Choose your mode (Dark / Light)
        l.mode_card = {pad, y, right, y + px(52)};
        const int seg_w = px(68), seg_h = px(30);
        l.hits.push_back({kThemeLight, {right - px(12) - seg_w, y + px(11), right - px(12), y + px(11) + seg_h}, true});
        l.hits.push_back({kThemeDark, {right - px(12) - 2 * seg_w - px(6), y + px(11), right - px(12) - seg_w - px(6), y + px(11) + seg_h}, true});
        y += px(52) + px(8);

        // Card 2: Transparency effects toggle
        l.transp_card = {pad, y, right, y + px(50)};
        l.hits.push_back({kToggleTransparency, l.transp_card, true});
        y += px(50) + px(8);

        // Card 3: Accent color + Recent + 48 Windows colors + Custom + Toggles
        const int acc_top = y;
        y += px(10);
        const bool has_android = ui::android_accent() != CLR_INVALID;
        const int mcnt = has_android ? 3 : 2;
        const int mw = has_android ? px(74) : px(84);
        const int mgap = px(6);
        int mx = right - px(12) - mcnt * mw - (mcnt - 1) * mgap;
        l.hits.push_back({kAccentModeManual, {mx, y, mx + mw, y + px(28)}, true});
        mx += mw + mgap;
        l.hits.push_back({kAccentModeAuto, {mx, y, mx + mw, y + px(28)}, true});
        if (has_android) {
            mx += mw + mgap;
            l.hits.push_back({kAccentModeAndroid, {mx, y, mx + mw, y + px(28)}, true});
        }
        y += px(40);

        const int inner_l = pad + px(14), inner_r = right - px(14);
        const int cols = 9, sgap = px(5);
        const int sw = std::max(px(22), (inner_r - inner_l - (cols - 1) * sgap) / cols);
        const int sh = sw;

        // Recent colors (5 swatches)
        l.y_recent_lbl = y;
        y += px(22);
        const int rcnt = std::min<int>(5, static_cast<int>(g_recent_accents.size()));
        for (int i = 0; i < rcnt; ++i) {
            int x0 = inner_l + i * (sw + sgap);
            l.hits.push_back({kRecentBase + i, {x0, y, x0 + sw, y + sh}, true});
        }
        y += sh + px(14);

        // Windows colors (48 swatches, 9 columns x 6 rows)
        l.y_win_lbl = y;
        y += px(22);
        for (int i = 0; i < 48; ++i) {
            int col = i % cols, row = i / cols;
            int x0 = inner_l + col * (sw + sgap), y0 = y + row * (sh + sgap);
            l.hits.push_back({kWinColorBase + i, {x0, y0, x0 + sw, y0 + sh}, true});
        }
        const int rows = (48 + cols - 1) / cols;
        y += rows * sh + (rows - 1) * sgap + px(14);

        // Custom colors row ("View colors")
        l.custom_row = {pad, y, right, y + px(46)};
        l.hits.push_back({kCustomAccentBtn, {right - px(114), y + px(8), right - px(12), y + px(38)}, true});
        y += px(46);

        // Show accent color on Start and taskbar
        l.shell_row = {pad, y, right, y + px(46)};
        l.hits.push_back({kToggleAccentShell, l.shell_row, true});
        y += px(46);

        // Show accent color on title bars and window borders
        l.titles_row = {pad, y, right, y + px(46)};
        l.hits.push_back({kToggleAccentTitles, l.titles_row, true});
        y += px(46);

        l.accent_card = {pad, acc_top, right, y};
        y += px(10);
    } else {
        // Background tab
        const int bg_top = y;
        l.y_bg_label = y + px(12);
        y += px(38);

        const int inner_l = pad + px(14), inner_r = right - px(14);
        const int seg_gap = px(6), seg_w = (inner_r - inner_l - 2 * seg_gap) / 3, seg_h = px(32);
        for (int i = 0; i < 3; ++i)
            l.hits.push_back({kModePicture + i, {inner_l + i * (seg_w + seg_gap), y, inner_l + i * (seg_w + seg_gap) + seg_w, y + seg_h}, true});
        y += seg_h + px(14);

        const wallpaper::Mode m = wallpaper::mode();
        if (m == wallpaper::Mode::Picture) {
            l.bg_info = {inner_l, y, inner_r, y + px(24)};
            y += px(30);
            l.hits.push_back({kPickPicture, {inner_l, y, inner_r, y + px(34)}, true});
            y += px(46);
        } else if (m == wallpaper::Mode::Solid) {
            l.y_solid_lbl = y;
            y += px(22);
            const int cols = 8, gap = px(6);
            const int sw = std::max(px(24), (inner_r - inner_l - (cols - 1) * gap) / cols);
            const int sh = px(34);
            for (int i = 0; i < 24; ++i) {
                int col = i % cols, row = i / cols;
                int x0 = inner_l + col * (sw + gap), y0 = y + row * (sh + gap);
                l.hits.push_back({kSolidBase + i, {x0, y0, x0 + sw, y0 + sh}, true});
            }
            y += 3 * sh + 2 * gap + px(12);
            l.custom_row = {pad, y, right, y + px(46)};
            l.hits.push_back({kCustomSolidBtn, {right - px(114), y + px(8), right - px(12), y + px(38)}, true});
            y += px(50);
        } else {
            l.bg_info = {inner_l, y, inner_r, y + px(24)};
            y += px(30);
            const int bw = (inner_r - inner_l - px(8)) / 2;
            l.hits.push_back({kPickFolder, {inner_l, y, inner_l + bw, y + px(34)}, true});
            l.hits.push_back({kNextSlide, {inner_l + bw + px(8), y, inner_r, y + px(34)}, true});
            y += px(44);
            const int iw = (inner_r - inner_l - 3 * px(6)) / 4;
            for (int i = 0; i < 4; ++i)
                l.hits.push_back({kIntervalBase + i, {inner_l + i * (iw + px(6)), y, inner_l + i * (iw + px(6)) + iw, y + px(30)}, true});
            y += px(42);
        }
        l.bg_card = {pad, bg_top, right, y};
        y += px(10);
    }

    l.content_h = y;
    g_content_h = y;
    const int vh = l.view.bottom - l.view.top;
    g_scroll = std::clamp(g_scroll, 0, std::max(0, g_content_h - vh));
    return l;
}

static Layout g_layout;

static const Layout &current_layout() {
    if (g_layout_dirty || g_layout.w <= 0) {
        g_layout = compute_layout();
        g_layout_dirty = false;
    }
    return g_layout;
}

static RECT sb_thumb(const Layout &l) {
    const int vh = l.view.bottom - l.view.top;
    if (l.content_h <= vh || vh <= 0) return {};
    const int max_s = std::max(1, l.content_h - vh);
    const int len = std::max(px(28), vh * vh / l.content_h);
    const int at = l.view.top + (vh - len) * g_scroll / max_s;
    return {l.sb_track.left + px(2), at, l.sb_track.right - px(2), at + len};
}

static void draw_toggle(Canvas &c, RECT row, bool on) {
    const int tw = px(40), th = px(20);
    const int tx = row.right - px(14) - tw;
    const int ty = (row.top + row.bottom - th) / 2;
    RECT pill{tx, ty, tx + tw, ty + th};
    c.text(text_of(on ? Text::On : Text::Off), {tx - px(44), row.top, tx - px(8), row.bottom}, ui::kFaint, ui::font(11), DT_RIGHT);
    if (on) {
        c.round(pill, th / 2, ui::kAccent);
        const int kd = th - px(6);
        const COLORREF knob = bright_color(ui::kAccent) ? RGB(16, 16, 16) : RGB(255, 255, 255);
        c.round({pill.right - px(3) - kd, ty + px(3), pill.right - px(3), ty + px(3) + kd}, kd / 2, knob);
    } else {
        c.round(pill, th / 2, ui::kBorder);
        c.round({pill.left + 1, pill.top + 1, pill.right - 1, pill.bottom - 1}, th / 2 - 1, ui::kField);
        const int kd = th - px(6);
        c.round({pill.left + px(3), ty + px(3), pill.left + px(3) + kd, ty + px(3) + kd}, kd / 2, ui::kFaint);
    }
}

static void draw_swatch(Canvas &c, RECT r, COLORREF col, bool sel, bool hover) {
    if (sel) {
        c.round(r, px(5), RGB(255, 255, 255));
        RECT in{r.left + px(2), r.top + px(2), r.right - px(2), r.bottom - px(2)};
        c.round(in, px(3), col);
        // Top-right Windows 11 white corner check badge
        const int bsz = std::max<int>(px(12), (in.right - in.left) * 42 / 100);
        RECT badge{in.right - bsz, in.top, in.right, in.top + bsz};
        c.round(badge, px(2), RGB(255, 255, 255));
        c.symbol(0xE73E, badge, RGB(20, 20, 20), 9);
    } else {
        if (hover) c.round(r, px(5), ui::kText);
        const int inset = hover ? px(1) : 0;
        c.round({r.left + inset, r.top + inset, r.right - inset, r.bottom - inset}, px(4), col);
    }
}

static void draw_preview_banner(Canvas &c, RECT outer) {
    // Monitor bezel
    c.round(outer, px(10), RGB(12, 12, 14));
    RECT scr{outer.left + px(5), outer.top + px(5), outer.right - px(5), outer.bottom - px(5)};
    const int sw = scr.right - scr.left, sh = scr.bottom - scr.top;
    if (sw <= 4 || sh <= 4) return;

    if (g_thumb_dirty || !g_thumb || g_thumb_w != sw || g_thumb_h != sh) {
        g_thumb.reset(wallpaper::thumbnail(sw, sh));
        g_thumb_w = sw;
        g_thumb_h = sh;
        g_thumb_dirty = false;
    }
    if (g_thumb) {
        c.picture(*g_thumb, scr.left, scr.top);
    } else {
        c.fill(scr, wallpaper::solid_color());
    }

    // Mini taskbar strip at bottom of preview
    const int tb_h = px(14);
    RECT tb{scr.left, scr.bottom - tb_h, scr.right, scr.bottom};
    const bool light = ui::is_light_theme();
    COLORREF tb_col = ui::accent_on_surfaces() ? ui::kBar : (light ? RGB(240, 240, 244) : RGB(24, 24, 28));
    c.fill(tb, tb_col);
    // Mini taskbar icons
    const int mid_x = (tb.left + tb.right) / 2;
    c.round({mid_x - px(14), tb.top + px(4), mid_x - px(8), tb.bottom - px(4)}, px(1), ui::kAccent);
    c.round({mid_x - px(4), tb.top + px(4), mid_x + px(2), tb.bottom - px(4)}, px(1), light ? RGB(100, 100, 108) : RGB(190, 190, 200));
    c.round({mid_x + px(6), tb.top + px(4), mid_x + px(12), tb.bottom - px(4)}, px(1), light ? RGB(100, 100, 108) : RGB(190, 190, 200));

    // Mini floating Windows 11 app window on the right half
    RECT win{scr.left + sw * 42 / 100, scr.top + px(16), scr.right - px(14), scr.bottom - tb_h - px(8)};
    const COLORREF win_bg = light ? RGB(246, 246, 248) : RGB(40, 40, 44);
    const COLORREF win_border = ui::accent_on_titles() ? ui::kAccent : (light ? RGB(195, 195, 202) : RGB(78, 78, 84));
    c.round(win, px(6), win_border);
    c.round({win.left + 1, win.top + 1, win.right - 1, win.bottom - 1}, px(5), win_bg);
    if (ui::accent_on_titles()) {
        c.round({win.left + 1, win.top + 1, win.right - 1, win.top + px(14)}, px(4), ui::kAccent);
    }
    const COLORREF line_col = light ? RGB(170, 170, 178) : RGB(145, 145, 152);
    const int ly = win.top + px(18);
    c.fill({win.left + px(10), ly, win.right - px(14), ly + px(2)}, line_col);
    c.fill({win.left + px(10), ly + px(8), win.right - px(14), ly + px(10)}, line_col);
    c.fill({win.left + px(10), ly + px(16), win.right - px(14), ly + px(18)}, line_col);
    c.fill({win.left + px(10), ly + px(24), win.left + (win.right - win.left) * 62 / 100, ly + px(26)}, line_col);

    // Mini accent button inside preview window
    c.round({win.right - px(34), win.bottom - px(17), win.right - px(10), win.bottom - px(8)}, px(3), ui::kAccent);
}

static RECT find_hit_rect(const Layout &l, int id) {
    for (const Hit &h : l.hits)
        if (h.id == id) return h.r;
    return {};
}

static bool is_header_hit(int id) {
    return id == kClose || id == kTabColors || id == kTabBackground;
}

static void paint_frame(const Layout &l) {
    if (!g_frame || g_frame->width != l.w || g_frame->height != l.h) {
        g_frame = std::make_unique<Canvas>(l.w, l.h);
        g_positioned = false;
    }
    Canvas &c = *g_frame;
    c.fill({0, 0, l.w, l.h}, ui::kPanel);

    // Header breadcrumb: "Personalization > Colors / Background"
    c.symbol(0xE771, {px(14), px(10), px(38), px(40)}, ui::kAccent, 16);
    std::wstring hdr = std::wstring(text_of(Text::Personalize)) + L"  >  " + text_of(g_tab == 0 ? Text::Colors : Text::Background);
    c.text(hdr.c_str(), {px(42), px(10), l.w - px(220), px(40)}, ui::kText, ui::font(14, true));

    // Top tab pills (Colors | Background)
    for (int t = 0; t < 2; ++t) {
        const int id = (t == 0) ? kTabColors : kTabBackground;
        RECT tr = find_hit_rect(l, id);
        const bool sel = (g_tab == t);
        c.round(tr, px(6), sel ? ui::kAccent : (g_hover == id ? ui::kHover : ui::kField));
        COLORREF fg = sel ? (bright_color(ui::kAccent) ? RGB(16, 16, 16) : RGB(255, 255, 255)) : ui::kText;
        c.text(text_of(t == 0 ? Text::Colors : Text::Background), tr, fg, ui::font(11, sel), DT_CENTER);
    }
    RECT xr = find_hit_rect(l, kClose);
    if (g_hover == kClose) c.round(xr, px(6), ui::kHover);
    c.symbol(0xE711, xr, ui::kText, 11);
    c.fill({0, px(48), l.w, px(49)}, ui::kBorder);

    // Bake rounded window frame & border ONCE instead of per-scroll-pixel.
    c.panel(px(8), ui::kBorder);
    g_frame_dirty = false;
}

static void paint_content(const Layout &l) {
    const int vw = l.view.right - l.view.left;
    const int ch = std::max<int>(l.view.bottom - l.view.top, l.content_h);
    if (!g_content || g_content->width != vw || g_content->height != ch)
        g_content = std::make_unique<Canvas>(vw, ch);
    Canvas &body = *g_content;
    body.fill({0, 0, vw, ch}, ui::kPanel);

    auto draw_card = [](Canvas &dst, RECT r) {
        dst.round(r, px(8), ui::kBorder);
        dst.round({r.left + 1, r.top + 1, r.right - 1, r.bottom - 1}, px(7), ui::kField);
    };

    // Preview banner
    draw_preview_banner(body, l.preview_card);

    if (g_tab == 0) {
        // Card 1: Choose your mode
        RECT mc = l.mode_card;
        draw_card(body, mc);
        body.symbol(0xE790, {mc.left + px(12), mc.top, mc.left + px(38), mc.bottom}, ui::kText, 15);
        body.text(text_of(Text::ChooseMode), {mc.left + px(44), mc.top, mc.right - px(164), mc.bottom}, ui::kText, ui::font(12));
        const bool light = ui::is_light_theme();
        for (int i = 0; i < 2; ++i) {
            const int id = (i == 0) ? kThemeDark : kThemeLight;
            const bool sel = (i == 0) ? !light : light;
            RECT br = find_hit_rect(l, id);
            body.round(br, px(5), sel ? ui::kAccent : (g_hover == id ? ui::kHover : ui::kPanel));
            COLORREF fg = sel ? (bright_color(ui::kAccent) ? RGB(16, 16, 16) : RGB(255, 255, 255)) : ui::kText;
            body.text(text_of(i == 0 ? Text::ModeDark : Text::ModeLight), br, fg, ui::font(11, sel), DT_CENTER);
        }

        // Card 2: Transparency effects
        RECT tc = l.transp_card;
        draw_card(body, tc);
        if (g_hover == kToggleTransparency) body.round({tc.left + 1, tc.top + 1, tc.right - 1, tc.bottom - 1}, px(7), ui::kHover);
        body.symbol(0xEF20, {tc.left + px(12), tc.top, tc.left + px(38), tc.bottom}, ui::kText, 15);
        body.text(text_of(Text::TransparencyEffects), {tc.left + px(44), tc.top, tc.right - px(108), tc.bottom}, ui::kText, ui::font(12));
        draw_toggle(body, tc, ui::transparency_enabled());

        // Card 3: Accent color
        RECT ac = l.accent_card;
        draw_card(body, ac);
        body.symbol(0xE790, {ac.left + px(12), ac.top + px(6), ac.left + px(38), ac.top + px(42)}, ui::kText, 15);
        body.text(text_of(Text::AccentColor), {ac.left + px(44), ac.top + px(6), ac.left + px(180), ac.top + px(42)}, ui::kText, ui::font(12, true));

        const ui::AccentMode am = ui::accent_mode();
        auto draw_mode_btn = [&](int id, bool sel, const wchar_t *lbl, COLORREF dot = CLR_INVALID) {
            RECT br = find_hit_rect(l, id);
            if (br.right <= br.left) return;
            body.round(br, px(5), sel ? ui::kAccent : (g_hover == id ? ui::kHover : ui::kPanel));
            if (!sel && dot != CLR_INVALID)
                body.round({br.left + px(6), (br.top + br.bottom - px(10)) / 2, br.left + px(16), (br.top + br.bottom + px(10)) / 2}, px(5), dot);
            COLORREF fg = sel ? (bright_color(ui::kAccent) ? RGB(16, 16, 16) : RGB(255, 255, 255)) : ui::kText;
            body.text(lbl, {br.left + (!sel && dot != CLR_INVALID ? px(18) : px(4)), br.top, br.right - px(4), br.bottom}, fg, ui::font(11, sel), DT_CENTER);
        };
        draw_mode_btn(kAccentModeManual, am == ui::AccentMode::Custom, text_of(Text::AccentManual));
        draw_mode_btn(kAccentModeAuto, am == ui::AccentMode::Default, text_of(Text::AccentAuto));
        if (const COLORREF aac = ui::android_accent(); aac != CLR_INVALID)
            draw_mode_btn(kAccentModeAndroid, am == ui::AccentMode::Android, text_of(Text::FollowAndroid), aac);

        body.fill({ac.left + px(12), ac.top + px(46), ac.right - px(12), ac.top + px(47)}, ui::kBorder);

        // Recent colors
        body.text(text_of(Text::RecentColors), {ac.left + px(14), l.y_recent_lbl, ac.right - px(14), l.y_recent_lbl + px(20)}, ui::kFaint, ui::font(11));
        const COLORREF active_col = ui::kAccent;
        const int rcnt = std::min<int>(5, static_cast<int>(g_recent_accents.size()));
        for (int i = 0; i < rcnt; ++i) {
            RECT sr = find_hit_rect(l, kRecentBase + i);
            draw_swatch(body, sr, g_recent_accents[i], am == ui::AccentMode::Custom && g_recent_accents[i] == active_col, g_hover == kRecentBase + i);
        }

        // 48 Windows colors
        body.text(text_of(Text::WindowsColors), {ac.left + px(14), l.y_win_lbl, ac.right - px(14), l.y_win_lbl + px(20)}, ui::kFaint, ui::font(11));
        for (int i = 0; i < 48; ++i) {
            RECT sr = find_hit_rect(l, kWinColorBase + i);
            draw_swatch(body, sr, kWindowsColors[i], am == ui::AccentMode::Custom && kWindowsColors[i] == active_col, g_hover == kWinColorBase + i);
        }

        // Custom colors row
        RECT cr = l.custom_row;
        body.fill({cr.left + px(12), cr.top, cr.right - px(12), cr.top + 1}, ui::kBorder);
        body.text(text_of(Text::CustomColors), {cr.left + px(14), cr.top, cr.right - px(126), cr.bottom}, ui::kText, ui::font(12));
        RECT vbtn = find_hit_rect(l, kCustomAccentBtn);
        body.round(vbtn, px(5), ui::kBorder);
        body.round({vbtn.left + 1, vbtn.top + 1, vbtn.right - 1, vbtn.bottom - 1}, px(4), g_hover == kCustomAccentBtn ? ui::kHover : ui::kPanel);
        body.text(text_of(Text::ViewColors), vbtn, ui::kText, ui::font(11), DT_CENTER);

        // Show accent on Start and taskbar
        RECT sh = l.shell_row;
        body.fill({sh.left + px(12), sh.top, sh.right - px(12), sh.top + 1}, ui::kBorder);
        if (g_hover == kToggleAccentShell) body.round({sh.left + 2, sh.top + 2, sh.right - 2, sh.bottom - 2}, px(5), ui::kHover);
        body.text(text_of(Text::AccentOnShell), {sh.left + px(14), sh.top, sh.right - px(108), sh.bottom}, ui::kText, ui::font(12));
        draw_toggle(body, sh, ui::accent_on_surfaces());

        // Show accent on title bars and window borders
        RECT tt = l.titles_row;
        body.fill({tt.left + px(12), tt.top, tt.right - px(12), tt.top + 1}, ui::kBorder);
        if (g_hover == kToggleAccentTitles) body.round({tt.left + 2, tt.top + 2, tt.right - 2, tt.bottom - 2}, px(5), ui::kHover);
        body.text(text_of(Text::AccentOnTitles), {tt.left + px(14), tt.top, tt.right - px(108), tt.bottom}, ui::kText, ui::font(12));
        draw_toggle(body, tt, ui::accent_on_titles());
    } else {
        // Background tab
        RECT bc = l.bg_card;
        draw_card(body, bc);
        body.text(text_of(Text::Background), {bc.left + px(14), l.y_bg_label, bc.right - px(14), l.y_bg_label + px(22)}, ui::kText, ui::font(12, true));

        static const Text kModeLabels[3] = {Text::Picture, Text::SolidColor, Text::Slideshow};
        const wallpaper::Mode m = wallpaper::mode();
        for (int i = 0; i < 3; ++i) {
            const int id = kModePicture + i;
            RECT rr = find_hit_rect(l, id);
            const bool sel = static_cast<int>(m) == i;
            body.round(rr, px(6), sel ? ui::kAccent : (g_hover == id ? ui::kHover : ui::kPanel));
            COLORREF fg = sel ? (bright_color(ui::kAccent) ? RGB(16, 16, 16) : RGB(255, 255, 255)) : ui::kText;
            body.text(text_of(kModeLabels[i]), rr, fg, ui::font(11, sel), DT_CENTER);
        }

        if (m == wallpaper::Mode::Picture) {
            std::wstring p = wallpaper::picture_path();
            const wchar_t *fn = PathFindFileNameW(p.c_str());
            body.text(fn && *fn ? fn : p.c_str(), l.bg_info, ui::kFaint, ui::font(11));
            RECT br = find_hit_rect(l, kPickPicture);
            body.round(br, px(6), ui::kBorder);
            body.round({br.left + 1, br.top + 1, br.right - 1, br.bottom - 1}, px(5), g_hover == kPickPicture ? ui::kHover : ui::kPanel);
            body.text(text_of(Text::ChoosePicture), br, ui::kText, ui::font(12), DT_CENTER);
        } else if (m == wallpaper::Mode::Solid) {
            body.text(text_of(Text::SolidColor), {bc.left + px(14), l.y_solid_lbl, bc.right - px(14), l.y_solid_lbl + px(20)}, ui::kFaint, ui::font(11));
            const COLORREF cur = wallpaper::solid_color();
            for (int i = 0; i < 24; ++i) {
                RECT sr = find_hit_rect(l, kSolidBase + i);
                draw_swatch(body, sr, kSolidSwatches[i], kSolidSwatches[i] == cur, g_hover == kSolidBase + i);
            }
            RECT cr = l.custom_row;
            body.fill({cr.left + px(12), cr.top, cr.right - px(12), cr.top + 1}, ui::kBorder);
            body.text(text_of(Text::CustomColors), {cr.left + px(14), cr.top, cr.right - px(126), cr.bottom}, ui::kText, ui::font(12));
            RECT vbtn = find_hit_rect(l, kCustomSolidBtn);
            body.round(vbtn, px(5), ui::kBorder);
            body.round({vbtn.left + 1, vbtn.top + 1, vbtn.right - 1, vbtn.bottom - 1}, px(4), g_hover == kCustomSolidBtn ? ui::kHover : ui::kPanel);
            body.text(text_of(Text::ViewColors), vbtn, ui::kText, ui::font(11), DT_CENTER);
        } else {
            std::wstring folder = wallpaper::slideshow_folder();
            body.text(folder.c_str(), l.bg_info, ui::kFaint, ui::font(11));
            RECT fr = find_hit_rect(l, kPickFolder), nr = find_hit_rect(l, kNextSlide);
            body.round(fr, px(6), g_hover == kPickFolder ? ui::kHover : ui::kPanel);
            body.text(text_of(Text::ChooseFolder), fr, ui::kText, ui::font(11), DT_CENTER);
            body.round(nr, px(6), g_hover == kNextSlide ? ui::kHover : ui::kPanel);
            body.text(text_of(Text::NextBackground), nr, ui::kText, ui::font(11), DT_CENTER);
            const int cur_min = wallpaper::slideshow_minutes();
            for (int i = 0; i < 4; ++i) {
                const int id = kIntervalBase + i;
                RECT ir = find_hit_rect(l, id);
                const bool sel = cur_min == kIntervals[i];
                body.round(ir, px(6), sel ? ui::kAccent : (g_hover == id ? ui::kHover : ui::kPanel));
                wchar_t buf[32];
                wsprintfW(buf, L"%d %s", kIntervals[i], text_of(Text::MinutesShort));
                COLORREF fg = sel ? (bright_color(ui::kAccent) ? RGB(16, 16, 16) : RGB(255, 255, 255)) : ui::kText;
                body.text(buf, ir, fg, ui::font(11, sel), DT_CENTER);
            }
        }
    }

    // Pre-bake alpha once into g_content so scroll/present is a pure BitBlt!
    body.frosted(ui::kPanel);
    g_content_dirty = false;
}

static void present() {
    if (!g_shown || !g_window) return;
    const Layout &l = current_layout();
    if (g_frame_dirty || !g_frame || g_frame->width != l.w || g_frame->height != l.h) paint_frame(l);
    if (g_content_dirty || !g_content) paint_content(l);
    Canvas &c = *g_frame;
    const int vw = l.view.right - l.view.left, vh = l.view.bottom - l.view.top;
    const int vx = Canvas::from_right ? l.w - l.view.left - vw : l.view.left;
    BitBlt(c.dc, vx, l.view.top, vw, vh, g_content->dc, 0, g_scroll, SRCCOPY);

    // Paint only the narrow scrollbar strip (not the whole window!).
    const RECT edge{l.view.right, l.view.top, l.w - 1, l.view.bottom};
    c.fill(edge, ui::kPanel);
    if (l.content_h > vh) {
        const RECT th = sb_thumb(l);
        const bool active = g_sb_drag || g_sb_hover;
        if (active) c.round({l.w - px(10), l.view.top, l.w - px(3), l.view.bottom}, px(3), ui::kField, 180);
        const int x0 = active ? l.w - px(9) : l.w - px(7);
        const int x1 = l.w - px(4);
        c.round({x0, th.top, x1, th.bottom}, active ? px(3) : px(1), g_sb_drag ? ui::kAccent : ui::kFaint, active ? 230 : 160);
    }
    c.opaque(edge);

    if (!g_positioned) {
        const RECT work = ui::work_area();
        g_win_x = (work.left + work.right - l.w) / 2;
        g_win_y = std::max<int>(work.top + px(8), (work.top + work.bottom - l.h) / 2);
        c.show(g_window, g_win_x, g_win_y);
        g_positioned = true;
    } else {
        c.show_here(g_window);
    }
}

static void draw() {
    g_frame_dirty = true;
    g_content_dirty = true;
    present();
}

static std::wstring pick_picture_file() {
    HMODULE mod = LoadLibraryW(L"comdlg32.dll");
    if (!mod) return L"";
    using GetOpenFn = BOOL(WINAPI *)(LPOPENFILENAMEW);
    auto fn = reinterpret_cast<GetOpenFn>(GetProcAddress(mod, "GetOpenFileNameW"));
    std::wstring result;
    if (fn) {
        wchar_t file[MAX_PATH] = L"";
        wchar_t init_dir[MAX_PATH] = L"";
        ExpandEnvironmentStringsW(L"%SystemRoot%\\Web\\Wallpaper", init_dir, MAX_PATH);
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof ofn;
        ofn.hwndOwner = g_window;
        ofn.lpstrFilter = L"Images (*.jpg;*.png;*.bmp)\0*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.tif;*.tiff\0All Files\0*.*\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrInitialDir = init_dir;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (fn(&ofn)) result = file;
    }
    FreeLibrary(mod);
    return result;
}

static std::wstring pick_folder() {
    BROWSEINFOW bi{};
    bi.hwndOwner = g_window;
    bi.lpszTitle = text_of(Text::ChooseFolder);
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return L"";
    wchar_t path[MAX_PATH] = L"";
    std::wstring out = SHGetPathFromIDListW(pidl, path) ? path : L"";
    CoTaskMemFree(pidl);
    return out;
}

static int hit_at(const Layout &l, POINT p) {
    for (const Hit &h : l.hits) {
        if (!h.in_scroll && PtInRect(&h.r, p)) return h.id;
    }
    if (!PtInRect(&l.view, p)) return -1;
    POINT q{p.x - l.view.left, p.y - l.view.top + g_scroll};
    // Check smaller child buttons before full-row containers
    for (auto it = l.hits.rbegin(); it != l.hits.rend(); ++it) {
        if (it->in_scroll && PtInRect(&it->r, q)) return it->id;
    }
    return -1;
}

static void click_hit(int id) {
    if (id == kClose) return hide();
    if (id == kTabColors) {
        if (g_tab != 0) { g_tab = 0; g_scroll = 0; g_layout_dirty = true; draw(); }
        return;
    }
    if (id == kTabBackground) {
        if (g_tab != 1) { g_tab = 1; g_scroll = 0; g_layout_dirty = true; draw(); }
        return;
    }
    if (id == kThemeDark || id == kThemeLight) {
        ui::keep_theme(id == kThemeLight ? L"light" : L"dark");
        ui::load_theme();
        taskbar::changed();
        return draw();
    }
    if (id == kToggleTransparency) {
        ui::set_transparency(!ui::transparency_enabled());
        taskbar::changed();
        return draw();
    }
    if (id == kAccentModeManual) {
        ui::set_accent(ui::AccentMode::Custom, ui::custom_accent());
        taskbar::changed();
        return draw();
    }
    if (id == kAccentModeAuto) {
        ui::set_accent(ui::AccentMode::Default, ui::custom_accent());
        taskbar::changed();
        return draw();
    }
    if (id == kAccentModeAndroid) {
        ui::set_accent(ui::AccentMode::Android, ui::custom_accent());
        taskbar::changed();
        return draw();
    }
    if (id >= kRecentBase && id < kRecentBase + static_cast<int>(g_recent_accents.size())) {
        COLORREF col = g_recent_accents[id - kRecentBase];
        push_recent_accent(col);
        ui::set_accent(ui::AccentMode::Custom, col);
        taskbar::changed();
        return draw();
    }
    if (id >= kWinColorBase && id < kWinColorBase + 48) {
        COLORREF col = kWindowsColors[id - kWinColorBase];
        push_recent_accent(col);
        ui::set_accent(ui::AccentMode::Custom, col);
        taskbar::changed();
        return draw();
    }
    if (id == kCustomAccentBtn) {
        hide();
        if (COLORREF picked = pick_custom_color_dialog(ui::kAccent); picked != CLR_INVALID) {
            push_recent_accent(picked);
            ui::set_accent(ui::AccentMode::Custom, picked);
            taskbar::changed();
        }
        show();
        return;
    }
    if (id == kToggleAccentShell) {
        ui::set_accent_on_surfaces(!ui::accent_on_surfaces());
        taskbar::changed();
        return draw();
    }
    if (id == kToggleAccentTitles) {
        ui::set_accent_on_titles(!ui::accent_on_titles());
        taskbar::changed();
        return draw();
    }
    if (id == kModePicture) {
        wallpaper::set_picture(nullptr);
        g_layout_dirty = true;
        g_thumb_dirty = true;
        return draw();
    }
    if (id == kModeSolid) {
        wallpaper::set_solid(wallpaper::solid_color());
        g_layout_dirty = true;
        g_thumb_dirty = true;
        return draw();
    }
    if (id == kModeSlideshow) {
        wallpaper::set_slideshow(nullptr, wallpaper::slideshow_minutes());
        g_layout_dirty = true;
        g_thumb_dirty = true;
        return draw();
    }
    if (id == kPickPicture) {
        hide();
        if (std::wstring p = pick_picture_file(); !p.empty()) wallpaper::set_picture(p.c_str());
        g_thumb_dirty = true;
        show();
        return;
    }
    if (id == kPickFolder) {
        hide();
        if (std::wstring f = pick_folder(); !f.empty()) wallpaper::set_slideshow(f.c_str(), wallpaper::slideshow_minutes());
        g_thumb_dirty = true;
        show();
        return;
    }
    if (id == kNextSlide) {
        wallpaper::next_slide();
        g_thumb_dirty = true;
        return draw();
    }
    if (id == kCustomSolidBtn) {
        hide();
        if (COLORREF picked = pick_custom_color_dialog(wallpaper::solid_color()); picked != CLR_INVALID)
            wallpaper::set_solid(picked);
        g_thumb_dirty = true;
        show();
        return;
    }
    if (id >= kIntervalBase && id < kIntervalBase + 4) {
        wallpaper::set_slideshow(nullptr, kIntervals[id - kIntervalBase]);
        return draw();
    }
    if (id >= kSolidBase && id < kSolidBase + 24) {
        wallpaper::set_solid(kSolidSwatches[id - kSolidBase]);
        g_thumb_dirty = true;
        return draw();
    }
}

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    const POINT p = Canvas::pointer(w, lp);
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && g_shown) hide();
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) hide();
            return 0;
        case WM_MOUSEWHEEL: {
            const Layout &l = current_layout();
            const int vh = l.view.bottom - l.view.top;
            const int next = std::clamp(g_scroll - GET_WHEEL_DELTA_WPARAM(wp) * px(44) / WHEEL_DELTA, 0, std::max(0, l.content_h - vh));
            if (next != g_scroll) {
                g_scroll = next;
                present();
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const Layout &l = current_layout();
            const int vh = l.view.bottom - l.view.top;
            if (l.content_h > vh && PtInRect(&l.sb_track, p)) {
                const RECT th = sb_thumb(l);
                g_sb_drag = true;
                g_sb_hover = true;
                const int len = th.bottom - th.top;
                const int span = std::max(1, vh - len);
                if (p.y >= th.top && p.y <= th.bottom) {
                    g_sb_grab_y = p.y - th.top;
                } else {
                    g_sb_grab_y = len / 2;
                    int clamped = std::clamp<int>(p.y - g_sb_grab_y - l.view.top, 0, span);
                    g_scroll = clamped * (l.content_h - vh) / span;
                }
                SetCapture(w);
                present();
                return 0;
            }
            if (PtInRect(&l.view, p)) {
                g_dragging = true;
                g_drag_y = p.y;
                g_drag_scroll = g_scroll;
                SetCapture(w);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const Layout &l = current_layout();
            const int vh = l.view.bottom - l.view.top;
            if (g_sb_drag) {
                const RECT th = sb_thumb(l);
                const int len = th.bottom - th.top;
                const int span = std::max(1, vh - len);
                int clamped = std::clamp<int>(p.y - g_sb_grab_y - l.view.top, 0, span);
                int next = clamped * (l.content_h - vh) / span;
                if (next != g_scroll) {
                    g_scroll = next;
                    present();
                }
                return 0;
            }
            if (g_dragging && std::abs(p.y - g_drag_y) > px(6)) {
                int next = std::clamp<int>(g_drag_scroll - (p.y - g_drag_y), 0, std::max(0, l.content_h - vh));
                if (next != g_scroll) {
                    g_scroll = next;
                    present();
                }
                return 0;
            }
            if (!g_tracking) {
                TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, w, 0};
                g_tracking = TrackMouseEvent(&t) != FALSE;
            }
            const bool hsb = l.content_h > vh && PtInRect(&l.sb_track, p);
            const int hov = hsb ? -1 : hit_at(l, p);
            if (hov != g_hover || hsb != g_sb_hover) {
                const int prev = g_hover;
                g_hover = hov;
                g_sb_hover = hsb;
                if (is_header_hit(prev) || is_header_hit(hov)) g_frame_dirty = true;
                if (prev != hov && (!is_header_hit(prev) || !is_header_hit(hov))) g_content_dirty = true;
                present();
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            g_tracking = false;
            if (g_hover != -1 || g_sb_hover) {
                const int prev = g_hover;
                g_hover = -1;
                g_sb_hover = false;
                if (is_header_hit(prev)) g_frame_dirty = true;
                if (prev >= 0 && !is_header_hit(prev)) g_content_dirty = true;
                present();
            }
            return 0;
        case WM_LBUTTONUP: {
            if (g_sb_drag) {
                g_sb_drag = false;
                ReleaseCapture();
                present();
                return 0;
            }
            bool moved = g_dragging && std::abs(p.y - g_drag_y) > px(8);
            if (g_dragging) {
                g_dragging = false;
                ReleaseCapture();
            }
            if (moved) return 0;
            const Layout &l = current_layout();
            if (int id = hit_at(l, p); id >= 0) click_hit(id);
            return 0;
        }
        case WM_CLOSE: hide(); return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void init() {
    load_recent_accents();
    g_window = ui::popup(L"PntPersonalize", proc);
}

void show() {
    if (!g_window) return;
    load_recent_accents();
    g_shown = true;
    g_hover = -1;
    g_tracking = false;
    g_positioned = false;
    g_layout_dirty = true;
    g_thumb_dirty = true;
    draw();
    ShowWindow(g_window, SW_SHOW);
    SetForegroundWindow(g_window);
}

void hide() {
    if (!g_shown) return;
    g_shown = false;
    g_hover = -1;
    g_dragging = false;
    g_sb_drag = false;
    g_sb_hover = false;
    g_tracking = false;
    g_positioned = false;
    if (g_window) ShowWindow(g_window, SW_HIDE);
    g_frame.reset();
    g_content.reset();
    g_thumb.reset();
    g_thumb_dirty = true;
    g_layout_dirty = true;
    g_frame_dirty = true;
    g_content_dirty = true;
}

bool shown() { return g_shown; }

void fit() {
    g_layout_dirty = true;
    g_thumb_dirty = true;
    g_positioned = false;
    if (g_shown) draw();
}

}  // namespace personalize
