// Cursors and icons: user objects any process of the session can draw. The bitmaps a program
// hands over belong to it, so their pixels are copied into the session. Supports animated (.ani /
// CURSORF_ACON) cursors and synchronizes system cursors from HKCU\Control Panel\Cursors.
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "../fs.hpp"
#include "../log.hpp"
#include "../registry.hpp"
#include "../syscall.hpp"
#include "draw.hpp"
#include "window.hpp"

namespace pn::win32k {

namespace {

constexpr char16_t kCursorsKey[] =
    u"\\REGISTRY\\USER\\S-1-5-21-1385281523-3014575127-2380912836-1000\\Control Panel\\Cursors";

struct Frame {
    i32 cx = 0, cy = 0;
    bool has_alpha = false, has_color = false;
    svector<u32> color;  // BGRA
    svector<u8> mask;    // 1: transparent (or, without a colour bitmap, the XOR half in bit 1)
};

struct AniStep {
    u32 frame_idx = 0;
    u32 jiffies = 3;  // 1 jiffy = 1/60 s
};

struct CurIcon {
    u64 h = 0, obj = 0;
    u32 pid = 0;
    sstring module;  // upper case
    u32 res_id = 0;
    sstring res_name;
    bool icon = false, shared = false, acon = false;
    i32 hot_x = 0, hot_y = 0;
    Frame frame;
    svector<u64> frame_handles;  // owned child frame HCURSORs when acon == true
    svector<AniStep> steps;
    u32 total_jiffies = 0;
};

struct Cursors {
    smap<u64, CurIcon> all;  // by handle
    u32 gen = 1;
    i32 base_size = 32;
    bool scheme_loaded = false;
};
Cursors& cursors() { return shared_state<Cursors>(SLOT_CURSORS); }

CurIcon* find(u64 h) {
    auto it = cursors().all.find(h & 0xFFFFFFFF);
    return it == cursors().all.end() ? nullptr : &it->second;
}

CurIcon* new_curicon(u32 tid, bool icon) {
    u64 obj = heap_alloc(0x40);
    u64 h = handle_alloc(TYPE_CURSOR, obj, tid);
    if (!h) return heap_free(obj), nullptr;
    CurIcon& ci = cursors().all[h];
    ci.h = h;
    ci.obj = obj;
    ci.icon = icon;
    ci.pid = tid ? current_pid() : 0;
    return &ci;
}

void free_owned_frames(CurIcon& ci) {
    if (ci.frame_handles.empty()) return;
    std::vector<u64> kids(ci.frame_handles.begin(), ci.frame_handles.end());
    ci.frame_handles.clear();
    ci.steps.clear();
    ci.total_jiffies = 0;
    ci.acon = false;
    auto& all = cursors().all;
    for (u64 kh : kids) {
        if (kh == ci.h) continue;
        auto it = all.find(kh & 0xFFFFFFFF);
        if (it != all.end() && !it->second.shared) {
            handle_free(it->second.h);
            heap_free(it->second.obj);
            all.erase(it);
        }
    }
}

CurIcon* resolve_step(CurIcon* ci, u32 step, u32* out_jiffies = nullptr, u32* out_steps = nullptr) {
    if (!ci) return nullptr;
    if (!ci->acon || ci->steps.empty() || ci->frame_handles.empty()) {
        if (out_jiffies) *out_jiffies = 0;
        if (out_steps) *out_steps = 1;
        return ci;
    }
    const u32 n = static_cast<u32>(ci->steps.size());
    const AniStep& st = ci->steps[step % n];
    if (out_jiffies) *out_jiffies = st.jiffies ? st.jiffies : 3;
    if (out_steps) *out_steps = n;
    const u32 fidx = st.frame_idx % static_cast<u32>(ci->frame_handles.size());
    CurIcon* child = find(ci->frame_handles[fidx]);
    return child ? child : ci;
}

u32 active_ani_step(const CurIcon* ci) {
    if (!ci || !ci->acon || ci->steps.empty() || ci->total_jiffies == 0) return 0;
    const u64 jif = (now_ms() * 60ull / 1000ull) % ci->total_jiffies;
    u64 acc = 0;
    for (u32 i = 0; i < ci->steps.size(); ++i) {
        acc += ci->steps[i].jiffies ? ci->steps[i].jiffies : 1;
        if (jif < acc) return i;
    }
    return 0;
}

// A UNICODE_STRING that may hold an integer resource id in its Buffer.
void read_res(u64 us, u32& id, sstring& name) {
    id = 0;
    name.clear();
    if (!us) return;
    u64 buf = *gp<u64>(us + 8);
    if (buf && buf < 0x10000) id = static_cast<u32>(buf);
    else if (buf) name.assign(gp<char16_t>(buf), *gp<u16>(us) / 2);
}

sstring module_name(u64 us) {
    if (!us || !*gp<u64>(us + 8)) return sstring();
    std::u16string s(gp<char16_t>(*gp<u64>(us + 8)), *gp<u16>(us) / 2);
    size_t slash = s.find_last_of(u'\\');
    if (slash != std::u16string::npos) s = s.substr(slash + 1);
    s = upcase(s);
    if (s.size() > 4 && s.compare(s.size() - 4, 4, u".DLL") == 0) s.resize(s.size() - 4);
    return sstr(s);
}

void take_bitmaps(Frame& f, u64 hmask, u64 hcolor) {
    auto mask = gdi_get_as<Bitmap>(hmask, GDI_BITMAP), color = gdi_get_as<Bitmap>(hcolor, GDI_BITMAP);
    f = Frame{};
    if (!mask && !color) return;
    if (mask && mask->shadow) mask->load();
    if (color && color->shadow) color->load();
    f.cx = color ? color->width : mask->width;
    f.cy = color ? color->height : mask->height / 2;
    f.has_color = color != nullptr;
    size_t n = size_t(f.cx) * f.cy;
    f.color.assign(n, 0);
    f.mask.assign(n, 0);
    for (i32 y = 0; y < f.cy; ++y)
        for (i32 x = 0; x < f.cx; ++x) {
            size_t i = size_t(y) * f.cx + x;
            if (color) {
                f.color[i] = color->row(y)[x];
                if (color->bpp == 32 && f.color[i] >> 24) f.has_alpha = true;
            }
            if (mask && x < mask->width && y < mask->height) f.mask[i] = (mask->row(y)[x] & 0xFFFFFF) ? 1 : 0;
            if (!color && y + f.cy < mask->height && (mask->row(y + f.cy)[x] & 0xFFFFFF)) f.mask[i] |= 2;
        }
}

// ---- .cur / .ico / .ani (RIFF ACON) file decoder for Windows cursor scheme sync -----------

template <typename T>
T rd_le(const u8* b, size_t len, size_t off) {
    T v{};
    if (off + sizeof(T) <= len) std::memcpy(&v, b + off, sizeof(T));
    return v;
}

struct DecodedCur {
    i32 hot_x = 0, hot_y = 0;
    i32 cx = 0, cy = 0;
    bool has_alpha = false, has_color = false;
    std::vector<u32> color;
    std::vector<u8> mask;
};

bool decode_cur_bytes(const u8* data, size_t len, i32 want_px, DecodedCur& out) {
    if (!data || len < 22) return false;
    const u16 reserved = rd_le<u16>(data, len, 0);
    const u16 type = rd_le<u16>(data, len, 2);
    const u16 count = rd_le<u16>(data, len, 4);
    if (reserved != 0 || (type != 1 && type != 2) || count == 0 || count > 128) return false;
    if (6 + size_t(count) * 16 > len) return false;

    int best = -1;
    i32 best_w = 0;
    u32 best_bytes = 0;
    for (u16 i = 0; i < count; ++i) {
        const size_t e = 6 + size_t(i) * 16;
        const u32 bytes = rd_le<u32>(data, len, e + 8);
        const u32 off = rd_le<u32>(data, len, e + 12);
        if (bytes < 40 || size_t(off) + bytes > len) continue;
        // Skip PNG-compressed entries; DIB BITMAPINFOHEADER starts with biSize == 40.
        if (rd_le<u32>(data, len, off) != 40) continue;
        i32 w = data[e] ? data[e] : 256;
        if (w <= 0 || w > 256) continue;
        if (best < 0) {
            best = i;
            best_w = w;
            best_bytes = bytes;
        } else {
            const bool cur_ge = w >= want_px, best_ge = best_w >= want_px;
            bool better = false;
            if (cur_ge != best_ge) better = cur_ge;
            else if (cur_ge) better = (w < best_w) || (w == best_w && bytes > best_bytes);
            else better = (w > best_w) || (w == best_w && bytes > best_bytes);
            if (better) {
                best = i;
                best_w = w;
                best_bytes = bytes;
            }
        }
    }
    if (best < 0) return false;

    const size_t e = 6 + size_t(best) * 16;
    const u32 bytes = rd_le<u32>(data, len, e + 8);
    const u32 off = rd_le<u32>(data, len, e + 12);
    const i32 bi_w = rd_le<i32>(data, len, off + 4);
    const i32 bi_h_raw = rd_le<i32>(data, len, off + 8);
    const u16 bpp = rd_le<u16>(data, len, off + 14);
    const u32 comp = rd_le<u32>(data, len, off + 16);
    const u32 clr_used = rd_le<u32>(data, len, off + 32);
    if (comp != 0 && !(comp == 3 && bpp == 32)) return false;
    const i32 w = bi_w > 0 ? bi_w : best_w;
    const i32 h = bi_h_raw > 0 ? (bi_h_raw / 2) : (data[e + 1] ? data[e + 1] : 256);
    if (w <= 0 || h <= 0 || w > 256 || h > 256) return false;

    const u32 pal_cnt = (bpp <= 8) ? (clr_used ? std::min<u32>(clr_used, 256) : (1u << bpp)) : (comp == 3 ? 3u : 0u);
    const size_t pal_off = off + 40;
    const size_t xor_off = pal_off + size_t(pal_cnt) * 4;
    const size_t xor_stride = ((size_t(w) * bpp + 31) / 32) * 4;
    const size_t and_off = xor_off + xor_stride * size_t(h);
    const size_t and_stride = ((size_t(w) + 31) / 32) * 4;
    if (xor_off + xor_stride * size_t(h) > off + bytes) return false;
    const bool have_and = (and_off + and_stride * size_t(h) <= off + bytes);

    out = DecodedCur{};
    out.cx = w;
    out.cy = h;
    out.hot_x = type == 2 ? std::clamp<i32>(rd_le<u16>(data, len, e + 4), 0, w - 1) : w / 2;
    out.hot_y = type == 2 ? std::clamp<i32>(rd_le<u16>(data, len, e + 6), 0, h - 1) : h / 2;
    out.color.assign(size_t(w) * h, 0);
    out.mask.assign(size_t(w) * h, 0);
    out.has_color = (bpp > 1);

    for (i32 y = 0; y < h; ++y) {
        const size_t src_y = static_cast<size_t>(h - 1 - y);
        const u8* xr = data + xor_off + src_y * xor_stride;
        const u8* ar = have_and ? (data + and_off + src_y * and_stride) : nullptr;
        for (i32 x = 0; x < w; ++x) {
            const size_t idx = size_t(y) * w + x;
            u8 m = (ar && ((ar[x >> 3] >> (7 - (x & 7))) & 1)) ? 1 : 0;
            if (bpp == 32) {
                u32 px = 0;
                std::memcpy(&px, xr + size_t(x) * 4, 4);
                out.color[idx] = px;
                if (px >> 24) out.has_alpha = true;
            } else if (bpp == 24) {
                out.color[idx] = u32(xr[x * 3]) | (u32(xr[x * 3 + 1]) << 8) | (u32(xr[x * 3 + 2]) << 16);
            } else if (bpp == 8) {
                u32 pi = xr[x];
                out.color[idx] = (pi < pal_cnt) ? (rd_le<u32>(data, len, pal_off + pi * 4) & 0xFFFFFF) : 0;
            } else if (bpp == 4) {
                u32 pi = (x & 1) ? (xr[x >> 1] & 0xF) : (xr[x >> 1] >> 4);
                out.color[idx] = (pi < pal_cnt) ? (rd_le<u32>(data, len, pal_off + pi * 4) & 0xFFFFFF) : 0;
            } else if (bpp == 1) {
                const bool bit = ((xr[x >> 3] >> (7 - (x & 7))) & 1) != 0;
                if (bit) m |= 2;
                out.color[idx] = bit ? 0xFFFFFF : 0;
            }
            out.mask[idx] = m;
        }
    }
    return true;
}

void assign_decoded(CurIcon& ci, const DecodedCur& dc) {
    ci.hot_x = dc.hot_x;
    ci.hot_y = dc.hot_y;
    ci.frame.cx = dc.cx;
    ci.frame.cy = dc.cy;
    ci.frame.has_alpha = dc.has_alpha;
    ci.frame.has_color = dc.has_color;
    ci.frame.color.assign(dc.color.begin(), dc.color.end());
    ci.frame.mask.assign(dc.mask.begin(), dc.mask.end());
}

bool load_cursor_file_into(CurIcon& ci, const std::u16string& dos_path, i32 want_px) {
    if (dos_path.empty()) return false;
    ResolvedPath rp;
    if (!nt_success(resolve_nt_path(dos_to_nt(dos_path), rp)) || !rp.exists) return false;
    FILE* f = std::fopen(rp.host.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::rewind(f);
    if (n <= 0 || n > 16 * 1024 * 1024) {
        std::fclose(f);
        return false;
    }
    std::vector<u8> buf(static_cast<size_t>(n));
    if (std::fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        std::fclose(f);
        return false;
    }
    std::fclose(f);

    // Animated cursor: RIFF .... ACON
    if (buf.size() >= 12 && std::memcmp(buf.data(), "RIFF", 4) == 0 && std::memcmp(buf.data() + 8, "ACON", 4) == 0) {
        u32 default_rate = 3;
        std::vector<u32> rates;
        std::vector<u32> seq;
        std::vector<DecodedCur> frames;

        size_t pos = 12;
        while (pos + 8 <= buf.size()) {
            const u8* id = buf.data() + pos;
            const u32 csz = rd_le<u32>(buf.data(), buf.size(), pos + 4);
            pos += 8;
            if (pos + csz > buf.size()) break;
            if (std::memcmp(id, "anih", 4) == 0 && csz >= 36) {
                u32 dr = rd_le<u32>(buf.data(), buf.size(), pos + 28);
                if (dr > 0 && dr < 3600) default_rate = dr;
            } else if (std::memcmp(id, "rate", 4) == 0) {
                const u32 cnt = std::min<u32>(csz / 4, 256);
                rates.resize(cnt);
                for (u32 i = 0; i < cnt; ++i) rates[i] = std::max<u32>(1, rd_le<u32>(buf.data(), buf.size(), pos + i * 4));
            } else if (std::memcmp(id, "seq ", 4) == 0) {
                const u32 cnt = std::min<u32>(csz / 4, 256);
                seq.resize(cnt);
                for (u32 i = 0; i < cnt; ++i) seq[i] = rd_le<u32>(buf.data(), buf.size(), pos + i * 4);
            } else if (std::memcmp(id, "LIST", 4) == 0 && csz >= 4 && std::memcmp(buf.data() + pos, "fram", 4) == 0) {
                size_t sp = pos + 4, end = pos + csz;
                while (sp + 8 <= end && frames.size() < 256) {
                    const u8* sid = buf.data() + sp;
                    const u32 ssz = rd_le<u32>(buf.data(), buf.size(), sp + 4);
                    sp += 8;
                    if (sp + ssz > end) break;
                    if (std::memcmp(sid, "icon", 4) == 0) {
                        DecodedCur dc;
                        if (decode_cur_bytes(buf.data() + sp, ssz, want_px, dc)) frames.push_back(std::move(dc));
                    }
                    sp += (ssz + 1) & ~size_t(1);
                }
            }
            pos += (csz + 1) & ~size_t(1);
        }
        if (frames.empty()) return false;

        free_owned_frames(ci);
        ci.acon = true;
        assign_decoded(ci, frames[0]);
        for (const DecodedCur& dc : frames) {
            CurIcon* child = new_curicon(0, false);
            if (!child) break;
            child->shared = false;
            assign_decoded(*child, dc);
            ci.frame_handles.push_back(child->h);
        }
        if (ci.frame_handles.empty()) {
            ci.acon = false;
            return false;
        }
        const u32 nsteps = seq.empty() ? static_cast<u32>(ci.frame_handles.size()) : static_cast<u32>(seq.size());
        ci.total_jiffies = 0;
        for (u32 i = 0; i < nsteps; ++i) {
            const u32 fi = seq.empty() ? i : (seq[i] % static_cast<u32>(ci.frame_handles.size()));
            const u32 jf = (i < rates.size() && rates[i] > 0) ? rates[i] : default_rate;
            ci.steps.push_back({fi, jf});
            ci.total_jiffies += jf;
        }
        return true;
    }

    // Static .cur / .ico file
    DecodedCur dc;
    if (!decode_cur_bytes(buf.data(), buf.size(), want_px, dc)) return false;
    free_owned_frames(ci);
    assign_decoded(ci, dc);
    return true;
}

std::u16string expand_cursor_env(const std::u16string& raw) {
    std::u16string out;
    for (size_t i = 0; i < raw.size();) {
        if (raw[i] == u'%') {
            size_t end = raw.find(u'%', i + 1);
            if (end != std::u16string::npos && end > i + 1) {
                std::u16string var = upcase(raw.substr(i + 1, end - i - 1));
                if (var == u"SYSTEMROOT" || var == u"WINDIR") {
                    out += u"C:\\Windows";
                    i = end + 1;
                    continue;
                }
                if (var == u"SYSTEMDRIVE") {
                    out += u"C:";
                    i = end + 1;
                    continue;
                }
                if (var == u"USERPROFILE") {
                    out += u"C:\\Users\\User";
                    i = end + 1;
                    continue;
                }
            }
        }
        out.push_back(raw[i++]);
    }
    while (!out.empty() && out.back() == 0) out.pop_back();
    return out;
}

struct SysCursorSpec {
    u32 id;
    const char16_t* reg_val;
    const char16_t* fallback;
};

constexpr SysCursorSpec kSysCursors[] = {
    {32512, u"Arrow",       u"C:\\Windows\\Cursors\\aero_arrow.cur"},
    {32513, u"IBeam",       u"C:\\Windows\\Cursors\\beam_r.cur"},
    {32514, u"Wait",        u"C:\\Windows\\Cursors\\aero_busy.ani"},
    {32515, u"Crosshair",   u"C:\\Windows\\Cursors\\cross_r.cur"},
    {32516, u"UpArrow",     u"C:\\Windows\\Cursors\\aero_up.cur"},
    {32631, u"NWPen",       u"C:\\Windows\\Cursors\\aero_pen.cur"},
    {32642, u"SizeNWSE",    u"C:\\Windows\\Cursors\\aero_nwse.cur"},
    {32643, u"SizeNESW",    u"C:\\Windows\\Cursors\\aero_nesw.cur"},
    {32644, u"SizeWE",      u"C:\\Windows\\Cursors\\aero_ew.cur"},
    {32645, u"SizeNS",      u"C:\\Windows\\Cursors\\aero_ns.cur"},
    {32646, u"SizeAll",     u"C:\\Windows\\Cursors\\aero_move.cur"},
    {32648, u"No",          u"C:\\Windows\\Cursors\\aero_unavail.cur"},
    {32649, u"Hand",        u"C:\\Windows\\Cursors\\aero_link.cur"},
    {32650, u"AppStarting", u"C:\\Windows\\Cursors\\aero_working.ani"},
    {32651, u"Help",        u"C:\\Windows\\Cursors\\aero_helpsel.cur"},
    {32671, u"Pin",         u"C:\\Windows\\Cursors\\aero_pin.cur"},
    {32672, u"Person",      u"C:\\Windows\\Cursors\\aero_person.cur"},
};

CurIcon* find_or_make_system_cursor(u32 id) {
    for (auto& [h, ci] : cursors().all)
        if (ci.shared && !ci.pid && !ci.icon && ci.res_id == id && ci.res_name.empty() && (ci.module.empty() || ci.module == u"USER32"))
            return &ci;
    CurIcon* made = new_curicon(0, false);
    if (!made) return nullptr;
    made->module = u"USER32";
    made->res_id = id;
    made->shared = true;
    return made;
}

void ensure_scheme_loaded() {
    if (!cursors().scheme_loaded) reload_system_cursors();
}

}  // namespace

void reload_system_cursors() {
    Cursors& cs = cursors();
    cs.scheme_loaded = true;
    std::shared_ptr<RegNode> key;
    const bool has_key = nt_success(reg_open(kCursorsKey, false, key)) && key;

    i32 base_sz = 32;
    if (has_key) {
        if (const RegValue* v = reg_value(*key, u"CursorBaseSize"); v && v->data.size() >= 4) {
            u32 raw = 32;
            std::memcpy(&raw, v->data.data(), 4);
            if (raw >= 16 && raw <= 256) base_sz = static_cast<i32>(raw);
        }
    }
    cs.base_size = base_sz;
    const i32 want_px = std::clamp(dp(base_sz), 16, 256);

    for (const SysCursorSpec& spec : kSysCursors) {
        CurIcon* ci = find_or_make_system_cursor(spec.id);
        if (!ci) continue;
        std::u16string path;
        if (has_key) {
            if (const RegValue* v = reg_value(*key, spec.reg_val); v && v->data.size() >= 2) {
                std::u16string raw(reinterpret_cast<const char16_t*>(v->data.data()), v->data.size() / 2);
                path = expand_cursor_env(raw);
            }
        }
        bool ok = !path.empty() && load_cursor_file_into(*ci, path, want_px);
        if (!ok && spec.fallback) ok = load_cursor_file_into(*ci, spec.fallback, want_px);
        if (!ok) {
            free_owned_frames(*ci);
            ci->frame = Frame{};
        }
    }
    ++cs.gen;
}

void cursors_gone(u32 pid) {
    auto& all = cursors().all;
    for (auto it = all.begin(); it != all.end();) {
        if (it->second.pid == pid) {
            handle_free(it->second.h);
            heap_free(it->second.obj);
            it = all.erase(it);
        } else {
            ++it;
        }
    }
}

u32 cursor_shape(u64 h) {
    if (!h) return 0;
    CurIcon* ci = find(h);
    return ci && ci->res_id >= 32512 && ci->res_id <= 32672 ? ci->res_id : 1;
}

u64 system_cursor(u32 id) {
    ensure_scheme_loaded();
    CurIcon* ci = find_or_make_system_cursor(id);
    return ci ? ci->h : 0;
}

u32 pointer_shape() {
    const Input& in = input_state();
    Window* w = window(in.capture);
    if (!w) w = window(in.over);
    if (const Queue* q = w && w->tid ? find_queue(w->tid) : nullptr; q && q->cursor_count < 0) return 0;
    return cursor_shape(in.cursor);
}

u64 pointer_picture_key() {
    ensure_scheme_loaded();
    CurIcon* ci = find(input_state().cursor);
    if (!ci) return 0;
    const u32 step = active_ani_step(ci);
    CurIcon* frame_ci = resolve_step(ci, step);
    if (!frame_ci || frame_ci->frame.color.empty() || frame_ci->frame.cx > 256 || frame_ci->frame.cy > 256) return 0;
    return (u64(cursors().gen) << 40) ^ (frame_ci->h << 12) ^ u64(step + 1);
}

u32 pointer_anim_ms() {
    CurIcon* ci = find(input_state().cursor);
    if (!ci || !ci->acon || ci->steps.empty()) return 0;
    const u32 step = active_ani_step(ci);
    const u32 jif = ci->steps[step].jiffies ? ci->steps[step].jiffies : 3;
    return std::clamp<u32>(jif * 1000u / 60u, 16u, 200u);
}

bool pointer_picture(PointerPicture& out) {
    ensure_scheme_loaded();
    CurIcon* ci = find(input_state().cursor);
    if (!ci) return false;
    CurIcon* frame_ci = resolve_step(ci, active_ani_step(ci));
    if (!frame_ci || frame_ci->frame.color.empty() || frame_ci->frame.cx > 256 || frame_ci->frame.cy > 256) return false;
    const Frame& f = frame_ci->frame;
    out.w = f.cx, out.h = f.cy;
    out.x = std::clamp(frame_ci->hot_x, 0, f.cx - 1), out.y = std::clamp(frame_ci->hot_y, 0, f.cy - 1);
    const i32 base_sz = std::clamp(cursors().base_size, 16, 256);
    const bool is_sys = ci->shared && !ci->pid && ci->res_id >= 32512 && ci->res_id <= 32672;
    // CursorArt scales shape=1 by (32/24)/usual; using 42/base_sz keeps default 32px Windows cursors compact while scaling with CursorBaseSize.
    out.usual = is_sys ? std::max<i32>(1, f.cx * 42 / base_sz) : std::max<i32>(1, dp(32));
    out.bgra.assign(f.color.begin(), f.color.end());
    if (f.has_alpha) return true;
    for (size_t i = 0; i < out.bgra.size(); ++i) {
        if (!f.has_color) out.bgra[i] = f.mask[i] == 2 ? 0xFFFFFF : 0;
        // Set in both halves, it turns what is below it around. The app has no such pointer: black, as on a white window.
        const bool shows = !(f.mask[i] & 1) || f.mask[i] == 3 || (f.has_color && (out.bgra[i] & 0xFFFFFF));
        if (f.has_color && (f.mask[i] & 1)) out.bgra[i] = 0;
        out.bgra[i] = shows ? out.bgra[i] | 0xFF000000 : 0;
    }
    return true;
}

bool pointer_held() {
    const Input& in = input_state();
    if (pointer_shape() != 0) return false;
    const Rect r = cursor_clip();
    if (r.width() < screen_w() || r.height() < screen_h()) return true;
    return in.warps >= 3 && now_ms() - in.warped < 2000;
}

i32 icon_pixels(u64 h, std::vector<u32>& out) {
    CurIcon* ci = resolve_step(find(h), 0);
    if (!ci || ci->frame.color.empty() || ci->frame.cx != ci->frame.cy || ci->frame.cx > 256) return 0;
    const Frame& f = ci->frame;
    out.assign(f.color.begin(), f.color.end());
    if (!f.has_alpha)
        for (size_t i = 0; i < out.size(); ++i) out[i] = (f.mask[i] & 1) ? 0 : out[i] | 0xFF000000;
    return f.cx;
}

static bool draw_icon_step(Dc& d, u64 h, i32 x, i32 y, i32 cx, i32 cy, u32 step, u32 flags, bool flip) {
    CurIcon* ci = resolve_step(find(h), step);
    if (!ci || ci->frame.color.empty() || !d.surface) return false;
    const Frame& f = ci->frame;
    if (!cx) cx = f.cx;
    if (!cy) cy = f.cy;
    if (cx <= 0 || cy <= 0) return false;
    Rect to{x, y, x + cx, y + cy}, done;
    // Scaled by averaging the source pixels each destination pixel covers.
    for (const Rect& k : d.clips) {
        Rect r = intersect(to, k);
        if (r.empty()) continue;
        done = unite(done, r);
        for (i32 py = r.top; py < r.bottom; ++py) {
            u32* row = d.surface->row(py);
            i32 y0 = (py - y) * f.cy / cy, y1 = std::max(y0 + 1, (py - y + 1) * f.cy / cy);
            for (i32 px = r.left; px < r.right; ++px) {
                i32 x0 = (px - x) * f.cx / cx, x1 = std::max(x0 + 1, (px - x + 1) * f.cx / cx);
                u32 sa = 0, sr = 0, sg = 0, sb = 0, n = 0, alpha = 0;
                u32 turn = 0;
                for (i32 j = y0; j < y1; ++j)
                    for (i32 i = x0; i < x1; ++i, ++n) {
                        size_t at = size_t(j) * f.cx + (flip ? f.cx - 1 - i : i);
                        u32 v = f.color[at], a;
                        if (f.has_alpha) {
                            a = v >> 24;
                            alpha += a;
                        } else {
                            a = (f.mask[at] & 1) ? 0 : 255;
                            if (!f.has_color) v = (f.mask[at] & 2) ? 0xFFFFFF : 0;
                            // Where the mask keeps what is below, the colour turns it around: black leaves it, white inverts it.
                            if (!a) turn |= v & 0xFFFFFF;
                        }
                        if (!(flags & 1)) a = 255;       // DI_IMAGE only
                        if (!(flags & 2)) v = a ? 0 : 0xFFFFFF, a = 255;  // DI_MASK only
                        sa += a;
                        sr += (v >> 16 & 0xFF) * a;
                        sg += (v >> 8 & 0xFF) * a;
                        sb += (v & 0xFF) * a;
                    }
                if (turn && !sa) {
                    row[px] ^= turn;
                    continue;
                }
                if (!(flags & 1) && f.has_alpha) {  // DI_IMAGE only: the picture as it is, for who keeps the transparency too
                    row[px] = alpha / n << 24 | (sr / sa) << 16 | (sg / sa) << 8 | sb / sa;
                    continue;
                }
                if (!sa) continue;
                u32 a = sa / n, dst = row[px];
                auto mix = [&](u32 s, u32 dv) { return (s / sa * a + dv * (255 - a)) / 255; };
                row[px] = (std::max(dst >> 24, a) << 24) | (mix(sr, dst >> 16 & 0xFF) << 16) |
                          (mix(sg, dst >> 8 & 0xFF) << 8) | mix(sb, dst & 0xFF);
            }
        }
    }
    touched(d, done);
    return true;
}

bool draw_icon(Dc& d, u64 h, i32 x, i32 y, i32 cx, i32 cy, u32 flags, bool flip) {
    return draw_icon_step(d, h, x, y, cx, cy, 0, flags, flip);
}

// NtUserFindExistingCursorIcon(UNICODE_STRING* module, UNICODE_STRING* resource,
//                              u32* {?, ?, type: RT_CURSOR 1 or RT_ICON 3, cx, cy})
NTSYS(NtUserFindExistingCursorIcon) {
    sstring mod = module_name(c.arg(0)), name;
    u32 id;
    read_res(c.arg(1), id, name);
    u64 want = c.arg(2);
    bool icon = want && *gp<u32>(want + 8) == 3;
    i32 cx = want ? *gp<i32>(want + 12) : 0;
    if (!id && name.empty()) return 0;
    if (!icon && id >= 32512 && id <= 32672 && !(id >= 32652 && id <= 32662) && (mod.empty() || mod == u"USER32")) {
        return system_cursor(id);
    }
    for (auto& [h, ci] : cursors().all)
        if (ci.shared && (!ci.pid || ci.pid == current_pid()) && ci.icon == icon && ci.module == mod && ci.res_id == id && ci.res_name == name &&
            (!cx || !ci.frame.cx || ci.frame.cx == cx))
            return h;
    // IDI_APPLICATION, _ERROR, _QUESTION, _WARNING, _INFORMATION, _WINLOGO, _SHIELD: Windows loads them when
    // the session starts, here they are when the first program asks.
    if (icon && id >= 32512 && id <= 32518 && mod == u"USER32") {
        static const u32 kGroups[] = {100, 103, 102, 101, 104, 105, 106};
        i32 size = cx ? cx : 32;
        std::vector<u32> pixels = user32_icon(kGroups[id - 32512], size);
        if (pixels.empty()) return 0;
        CurIcon* made = new_curicon(0, true);
        if (!made) return 0;
        CurIcon& ci = *made;
        ci.module = mod;
        ci.res_id = id;
        ci.shared = true;
        Frame& f = ci.frame;
        f.cx = f.cy = size;
        f.has_color = f.has_alpha = true;
        f.color.assign(pixels.begin(), pixels.end());
        f.mask.assign(pixels.size(), 0);
        for (size_t i = 0; i < pixels.size(); ++i) f.mask[i] = pixels[i] >> 24 ? 0 : 1;
        return ci.h;
    }
    return 0;
}

// NtUserCreateEmptyCursorObject(bIcon) -> handle
NTSYS(NtUserCreateEmptyCursorObject) {
    if (const CurIcon* ci = new_curicon(w32(c).tid, c.arg32(0) != 0)) return ci->h;
    set_last_error(c, 1158);  // ERROR_NO_MORE_USER_HANDLES
    return 0;
}

// NtUserSetCursorIconData(h, UNICODE_STRING* module, UNICODE_STRING* resource, CURSORDATA*)
static u64 set_icon_data(Call& c) {
    CurIcon* ci = find(c.arg(0));
    if (!ci) return 0;
    ci->module = module_name(c.arg(1));
    read_res(c.arg(2), ci->res_id, ci->res_name);
    u64 p = c.arg(3);
    if (!p) return 1;
    if (g_verbose >= 2) {
        std::string s;
        for (int i = 0; i < 0x90; i += 8) {
            char b[24];
            std::snprintf(b, sizeof b, " %llx", (unsigned long long)*gp<u64>(p + i));
            s += b;
        }
        logf("[win32k] cursor data:%s", s.c_str());
    }
    // Windows 10/11 64-bit CURSORDATA layout (verified against user32.dll):
    // +0x10 u16 rt (1=RT_CURSOR, 3=RT_ICON)
    // +0x18 u32 flags (0x08=CURSORF_ACON, 0x40=CURSORF_ACONFRAME, 0x80=CURSORF_LRSHARED)
    // +0x1c i16 hot_x, +0x1e i16 hot_y
    // +0x20 hbmMask, +0x28 hbmColor, +0x30 hbmAlpha
    // When CURSORF_ACON (0x08): +0x60 u32 cpcur, +0x64 u32 cicur, +0x68 u64 aspcur (HCURSOR[]),
    // +0x70 u64 aicur (offset from aspcur when < 0x100000), +0x78 u64 ajifRate (offset from aspcur when < 0x100000).
    u32 flags = *gp<u32>(p + 0x18);
    const bool is_acon = (flags & 0x0008) != 0;
    ci->shared = (flags & 0x80 /*CURSORF_LRSHARED*/) != 0;
    if (const u16 rt = *gp<u16>(p + 0x10); rt == 1 /*RT_CURSOR*/ || rt == 3 /*RT_ICON*/) ci->icon = rt == 3;
    if (ci->shared && !ci->res_id && ci->res_name.empty()) ci->shared = false;

    if (is_acon) {
        free_owned_frames(*ci);
        const u32 cpcur = std::min<u32>(*gp<u32>(p + 0x60), 256);
        const u32 cicur = std::min<u32>(*gp<u32>(p + 0x64), 512);
        const u64 aspcur = *gp<u64>(p + 0x68);
        const u64 aicur_raw = *gp<u64>(p + 0x70);
        const u64 ajif_raw = *gp<u64>(p + 0x78);
        if (cpcur > 0 && aspcur) {
            const u64* handles = gp<u64>(aspcur);
            for (u32 i = 0; i < cpcur; ++i) ci->frame_handles.push_back(handles[i] & 0xFFFFFFFF);
            const u32* seq = aicur_raw ? gp<u32>(aicur_raw < 0x100000 ? aspcur + aicur_raw : aicur_raw) : nullptr;
            const u32* rates = ajif_raw ? gp<u32>(ajif_raw < 0x100000 ? aspcur + ajif_raw : ajif_raw) : nullptr;
            const u32 nsteps = cicur ? cicur : cpcur;
            ci->total_jiffies = 0;
            for (u32 i = 0; i < nsteps; ++i) {
                const u32 fi = seq ? (seq[i] % cpcur) : (i % cpcur);
                const u32 jf = (rates && rates[i] > 0) ? rates[i] : 3;
                ci->steps.push_back({fi, jf});
                ci->total_jiffies += jf;
            }
            ci->acon = true;
            if (CurIcon* f0 = find(ci->frame_handles[0])) {
                ci->hot_x = f0->hot_x;
                ci->hot_y = f0->hot_y;
                ci->frame = f0->frame;
            }
        }
        return 1;
    }

    free_owned_frames(*ci);
    ci->hot_x = *gp<i16>(p + 0x1c);
    ci->hot_y = *gp<i16>(p + 0x1e);
    take_bitmaps(ci->frame, *gp<u64>(p + 0x20), *gp<u64>(p + 0x28));
    // They are the icon's from now on, user32 does not delete them.
    for (u64 at : {0x20, 0x28, 0x30})
        if (const u64 h = *gp<u64>(p + at); gdi_get_as<Bitmap>(h, GDI_BITMAP)) gdi_delete(h);
    return 1;
}
NTSYS(NtUserSetCursorIconData) { return set_icon_data(c); }
NTSYS(NtUserSetCursorIconDataEx) { return set_icon_data(c); }

// NtUserSetCursorContents(h, ICONINFO* {fIcon, xHot, yHot, hbmMask@0x10, hbmColor@0x18})
NTSYS(NtUserSetCursorContents) {
    CurIcon* ci = find(c.arg(0));
    u64 p = c.arg(1);
    if (!ci || !p) return 0;
    free_owned_frames(*ci);
    ci->icon = *gp<u32>(p) != 0;
    ci->hot_x = *gp<i32>(p + 4);
    ci->hot_y = *gp<i32>(p + 8);
    take_bitmaps(ci->frame, *gp<u64>(p + 0x10), *gp<u64>(p + 0x18));
    return 1;
}

// NtUserSetSystemCursor(hcur, id): replaces system cursor `id` with a copy of `hcur` (static or animated).
NTSYS(NtUserSetSystemCursor) {
    CurIcon* src = find(c.arg(0));
    const u32 id = c.arg32(1);
    if (!src || id < 32512 || id > 32672) return 0;
    ensure_scheme_loaded();
    CurIcon* dst = find_or_make_system_cursor(id);
    if (!dst || dst == src) return 1;

    free_owned_frames(*dst);
    dst->hot_x = src->hot_x;
    dst->hot_y = src->hot_y;
    dst->frame = src->frame;
    if (src->acon && !src->frame_handles.empty()) {
        dst->acon = true;
        for (u64 fh : src->frame_handles) {
            CurIcon* fsrc = find(fh);
            CurIcon* fdst = new_curicon(0, false);
            if (!fdst) break;
            if (fsrc) {
                fdst->hot_x = fsrc->hot_x;
                fdst->hot_y = fsrc->hot_y;
                fdst->frame = fsrc->frame;
            }
            dst->frame_handles.push_back(fdst->h);
        }
        dst->steps = src->steps;
        dst->total_jiffies = src->total_jiffies;
    }
    ++cursors().gen;
    if (session_has(SLOT_DISPLAY)) display().ev.notify_all();
    // Win32 SetSystemCursor consumes non-shared source cursors.
    if (!src->shared) {
        const u64 sh = src->h;
        free_owned_frames(*src);
        handle_free(sh);
        heap_free(src->obj);
        cursors().all.erase(sh);
    }
    return 1;
}

// NtUserGetIconInfo(h, ICONINFO*, UNICODE_STRING* module, UNICODE_STRING* resource, u32* bpp, bInternal)
NTSYS(NtUserGetIconInfo) {
    CurIcon* ci = find(c.arg(0));
    if (!ci) {
        set_last_error(c, 1402);  // ERROR_INVALID_CURSOR_HANDLE
        return 0;
    }
    CurIcon* src = resolve_step(ci, 0);
    const Frame& f = src->frame;
    if (u64 p = c.arg(1)) {
        auto mask = std::make_shared<Bitmap>();
        i32 cx = f.cx ? f.cx : 32, cy = f.cy ? f.cy : 32;
        bool color = f.has_color;
        mask->width = cx;
        // Inside of user32 the mask is as tall as when the icon was made, with room for both halves: it takes half of that for
        // the height as it copies an icon.
        mask->height = color && !c.arg32(5) ? cy : 2 * cy;
        mask->bpp = 1;
        mask->pixels = Pixels(size_t(cx) * mask->height);
        for (size_t i = 0; i < f.mask.size(); ++i) {
            mask->pixels[i] = (f.mask[i] & 1) ? 0xFFFFFF : 0;
            if (!color) mask->pixels[i + f.mask.size()] = (f.mask[i] & 2) ? 0xFFFFFF : 0;
        }
        *gp<u32>(p) = ci->icon;
        *gp<i32>(p + 4) = ci->icon ? cx / 2 : src->hot_x;
        *gp<i32>(p + 8) = ci->icon ? cy / 2 : src->hot_y;
        *gp<u64>(p + 0x10) = gdi_insert(mask);
        *gp<u64>(p + 0x18) = 0;
        if (color) {
            auto b = std::make_shared<Bitmap>();
            b->width = cx;
            b->height = cy;
            b->bpp = 32;
            b->pixels = Pixels(f.color.size());
            std::copy(f.color.begin(), f.color.end(), b->pixels.data());
            *gp<u64>(p + 0x18) = gdi_insert(b);
        }
    }
    auto put = [&](u64 us, const sstring& s, u32 id) {
        if (!us) return;
        u64 buf = *gp<u64>(us + 8);
        if (s.empty() && id) {
            *gp<u16>(us) = 0;
            *gp<u64>(us + 8) = id;
            return;
        }
        u32 n = std::min<u32>(static_cast<u32>(s.size()), *gp<u16>(us + 2) / 2);
        if (buf) std::memcpy(gp<void>(buf), s.data(), n * 2);
        *gp<u16>(us) = static_cast<u16>(n * 2);
    };
    put(c.arg(2), ci->module, 0);
    put(c.arg(3), ci->res_name, ci->res_id);
    if (c.arg(4)) *gp<u32>(c.arg(4)) = f.has_color ? 32 : 1;
    return 1;
}

// NtUserGetIconSize(h, step, *cx, *cy)
NTSYS(NtUserGetIconSize) {
    CurIcon* ci = resolve_step(find(c.arg(0)), c.arg32(1));
    if (!ci) return 0;
    if (c.arg(2)) *gp<i32>(c.arg(2)) = ci->frame.cx ? ci->frame.cx : 32;
    if (c.arg(3)) *gp<i32>(c.arg(3)) = 2 * (ci->frame.cy ? ci->frame.cy : 32);  // the mask's height: both halves
    return 1;
}

// NtUserGetCursorFrameInfo(h, step, *rate, *steps) -> h
NTSYS(NtUserGetCursorFrameInfo) {
    CurIcon* ci = find(c.arg(0));
    if (!ci) return 0;
    u32 rate = 0, steps = 1;
    CurIcon* frame_ci = resolve_step(ci, c.arg32(1), &rate, &steps);
    if (c.arg(2)) *gp<u32>(c.arg(2)) = rate;
    if (c.arg(3)) *gp<u32>(c.arg(3)) = steps;
    return frame_ci ? frame_ci->h : c.arg(0);
}

// NtUserDestroyCursor(h, force)
NTSYS(NtUserDestroyCursor) {
    CurIcon* ci = find(c.arg(0));
    if (!ci) return 0;
    if (ci->shared) return 1;
    const u64 h = ci->h;
    const u64 obj = ci->obj;
    free_owned_frames(*ci);
    handle_free(h);
    heap_free(obj);
    cursors().all.erase(h);
    return 1;
}

// NtUserDrawIconEx(hdc, x, y, hicon, cx, cy, step, hbrFlicker, flags, ...)
NTSYS(NtUserDrawIconEx) {
    auto d = dc_get(c.arg(0));
    if (!d) return 0;
    u32 flags = c.arg32(8);
    i32 cx = static_cast<i32>(c.arg32(4)), cy = static_cast<i32>(c.arg32(5));
    const u32 step = c.arg32(6);
    if (flags & 8 /*DI_DEFAULTSIZE*/) {
        if (!cx) cx = 32;
        if (!cy) cy = 32;
    }
    const i32 x = static_cast<i32>(c.arg32(1)), y = static_cast<i32>(c.arg32(2));
    if (d->mirrored() && (!cx || !cy)) {  // its place depends on its size
        std::vector<u32> any;
        const i32 n = icon_pixels(c.arg(3), any);
        if (!cx) cx = n;
        if (!cy) cy = n;
    }
    const Rect at = on_surface(*d, Rect{x, y, x + cx, y + cy});
    if (c.arg(7)) fill_brush(*d, at, c.arg(7));
    draw_icon_step(*d, c.arg(3), at.left, at.top, cx, cy, step, flags & 3 ? flags & 3 : 3, d->mirrored() && !(flags & 0x10 /*DI_NOMIRROR*/));
    return 1;
}

// NtUserInternalGetWindowIcon(hwnd, type) -> an icon for the window
NTSYS(NtUserInternalGetWindowIcon) {
    Window* w = window(c.arg(0));
    if (!w) return 0;
    return w->icon ? w->icon : w->cls->icon;
}

// ---- the cursor in use --------------------------------------------------------------------

// NtUserSetCursor(hcursor) -> the previous one
NTSYS(NtUserSetCursor) {
    Input& in = input_state();
    u64 old = in.cursor;
    in.cursor = c.arg(0);
    return old;
}
NTSYS(NtUserGetCursor) { return input_state().cursor; }

// NtUserGetCursorInfo(CURSORINFO* {cbSize, flags, hCursor@8, pt@0x10})
NTSYS(NtUserGetCursorInfo) {
    u64 p = c.arg(0);
    if (!p) return 0;
    Input& in = input_state();
    *gp<u32>(p + 4) = 1;
    *gp<u64>(p + 8) = in.cursor;
    gp<i32>(p + 0x10)[0] = in.x;
    gp<i32>(p + 0x10)[1] = in.y;
    return 1;
}

// NtUserShowCursor(show) -> the count
NTSYS(NtUserShowCursor) {
    Queue& q = queue_of(w32(c).tid);
    return static_cast<u64>(static_cast<i64>(c.arg32(0) ? ++q.cursor_count : --q.cursor_count));
}

// NtUserClipCursor(RECT*), none for the whole screen
NTSYS(NtUserClipCursor) {
    Input& in = input_state();
    in.clip_tid = 0;
    if (!c.arg(0)) return 1;
    in.clip = *gp<Rect>(c.arg(0));
    in.clip_tid = w32(c).tid;
    i32 x = in.x, y = in.y;
    keep_in_clip(x, y);
    set_cursor_pos(x, y);
    return 1;
}
NTSYS(NtUserGetClipCursor) {
    if (!c.arg(0)) return 0;
    *gp<Rect>(c.arg(0)) = cursor_clip();
    return 1;
}
// NtUserGetRequiredCursorSizes(cursor, ...): the sizes in which a cursor is wanted besides its own, for other displays. There
// is one display, so none; what the other parameters are is not known, and nothing is written there.
NTSYS(NtUserGetRequiredCursorSizes) { return 0; }

// Typing hides the pointer until it moves; there is none drawn.
NTSYS(NtUserHideCursorNoCapture) { return 0; }

}  // namespace pn::win32k
