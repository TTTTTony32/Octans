#include "ui_runtime.h"
#include "ui_internal.h"
#include "ui_theme.h"
#include "ui_brand.h"
#include "ui_glyphs.h"
#include "ui_fonts.h"
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace octans_ui {
namespace {

/* Persistent data structures — kept byte-for-byte compatible with battery-runtime.dat */
constexpr unsigned History = 10, Capacity = 512;
constexpr uint32_t kMinCycleDrop = 50;      /* Minimum net battery drop (%) for a valid history cycle */
constexpr int kRearmThresholdPct = 95;      /* Must drop to <= 95% before no-charge 100% fallback re-arms */
constexpr int kFlagLatched         = 1 << 0; /* Current cycle latched against 100% jitter re-trigger */
constexpr int kFlagArmedChargeFull = 1 << 1; /* Observed plugged-in 100%/full; waiting for unplug sample */
struct Cycle { uint64_t ms; uint32_t drop; };
struct Point { int64_t time; int percent; int segment; }; // 0 starts a line, 1 discharges, 2 charges
struct Record {
    char id[64]; wchar_t name[64];
    int64_t full;
    int latched, percent;
    Cycle current, history[History];
    unsigned cycles, points;
    Point curve[Capacity];
};
struct Device {
    Record record{};
    uint64_t tick = 0;
    int discharge_floor = 100;
    bool connected = false, charging = false, seen = false;
};

/* Layout constants (DIPs) */
constexpr float kWinW          = 640.0f;
constexpr float kWinH          = 516.0f;
constexpr float kPadX          = 20.0f;
constexpr float kPanelRadius   = 8.0f;
constexpr float kCardRadius    = 14.0f;
constexpr float kChartRadius   = 16.0f;
constexpr float kPillRadius    = 10.0f;

std::vector<Device> devices;
std::wstring directory;
uint64_t savedAt = 0;
bool loaded = false, dirty = false;
unsigned selected = 0;

struct RuntimeUi {
    HWND hwnd = nullptr;
    UINT dpi = 96;
    bool backdrop_supported = false;
    bool mouse_tracked = false;

    /* Interactive hover & scroll state */
    bool hover_close = false;
    int hover_pill = -1;
    int hover_scroll_btn = 0; /* 0=none, 1=left, 2=right */
    int hover_point = -1;
    float pill_scroll_x = 0.0f;
    float pill_max_scroll_x = 0.0f;

    /* Cached hit rects (DIPs) */
    D2D1_RECT_F close_rc = {};
    D2D1_RECT_F strip_rc = {};
    D2D1_RECT_F strip_left_rc = {};
    D2D1_RECT_F strip_right_rc = {};
    D2D1_RECT_F plot_rc = {};
    std::vector<D2D1_RECT_F> pill_rects;

    /* CPU Direct2D + 32-bit premultiplied DIB backbuffer */
    HDC mem_dc = nullptr;
    HBITMAP mem_bmp = nullptr;
    HGDIOBJ old_bmp = nullptr;
    UINT buf_w = 0;
    UINT buf_h = 0;

    ComPtr<ID2D1Factory> d2d_factory;
    ComPtr<ID2D1DCRenderTarget> rt;
    ComPtr<ID2D1StrokeStyle> round_stroke;
    ComPtr<ID2D1StrokeStyle> dash_stroke;

    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IDWriteTypography> tabular_typo;
    ComPtr<IDWriteTextFormat> fmt_subtitle;
    ComPtr<IDWriteTextFormat> fmt_pill;
    ComPtr<IDWriteTextFormat> fmt_pill_pct;
    ComPtr<IDWriteTextFormat> fmt_label;
    ComPtr<IDWriteTextFormat> fmt_badge;
    ComPtr<IDWriteTextFormat> fmt_value;
    ComPtr<IDWriteTextFormat> fmt_section;
    ComPtr<IDWriteTextFormat> fmt_axis_r;
    ComPtr<IDWriteTextFormat> fmt_axis_l;
    ComPtr<IDWriteTextFormat> fmt_axis_c;
    ComPtr<IDWriteTextFormat> fmt_tooltip_pri;
    ComPtr<IDWriteTextFormat> fmt_tooltip_sec;
    ComPtr<IDWriteTextFormat> fmt_empty_title;
    ComPtr<IDWriteTextFormat> fmt_empty_sub;
};

RuntimeUi g_ui;

/* -------------------------------------------------------------------------
 * Persistence & sampling (unchanged binary format and estimation math)
 * ------------------------------------------------------------------------- */

void load() {
    if (loaded) return;
    loaded = true;
    wchar_t path[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, path))) return;
    directory = std::wstring(path) + L"\\Octans";
    FILE *f = _wfopen((directory + L"\\battery-runtime.dat").c_str(), L"rb");
    if (!f) return;
    unsigned header[2];
    if (fread(header, sizeof header, 1, f) && header[0] == 0x31525442 && header[1] <= 4096) {
        for (unsigned i = 0; i < header[1]; ++i) {
            Device d;
            auto &r = d.record;
            if (!fread(&r, sizeof r, 1, f) || r.points > Capacity || r.cycles > History || r.id[63] || r.name[63]) {
                devices.clear();
                break;
            }
            /* Filter out legacy invalid cycles with < 50% battery drop */
            unsigned kept = 0;
            for (unsigned j = 0; j < r.cycles; ++j) {
                if (r.history[j].drop >= kMinCycleDrop && r.history[j].ms > 0) {
                    r.history[kept++] = r.history[j];
                }
            }
            if (kept != r.cycles) {
                r.cycles = kept;
                dirty = true;
            }
            /* Prevent immediate false reset on wakeup/restart if still above hysteresis threshold */
            if (r.full != 0 && r.percent > kRearmThresholdPct) {
                r.latched |= kFlagLatched;
            }
            /* Reconstruct discharge floor since last charging segment to prevent jitter drop inflation */
            int floor_pct = (r.percent >= 0 && r.percent <= 100) ? r.percent : 100;
            if (r.points > 0) {
                unsigned start_idx = 0;
                for (unsigned j = r.points; j > 0; --j) {
                    if (r.curve[j - 1].segment == 2) {
                        start_idx = j - 1;
                        break;
                    }
                }
                floor_pct = r.curve[start_idx].percent;
                for (unsigned j = start_idx + 1; j < r.points; ++j) {
                    if (r.curve[j].percent < floor_pct) floor_pct = r.curve[j].percent;
                }
            }
            d.discharge_floor = std::max(0, std::min(100, floor_pct));
            devices.push_back(d);
        }
    }
    fclose(f);
}

void save() {
    if (!dirty || directory.empty()) return;
    CreateDirectoryW(directory.c_str(), nullptr);
    auto tmp = directory + L"\\battery-runtime.tmp";
    FILE *f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return;
    unsigned header[] = {0x31525442, static_cast<unsigned>(devices.size())};
    bool ok = fwrite(header, sizeof header, 1, f) == 1;
    for (const auto &d : devices) ok = ok && fwrite(&d.record, sizeof(Record), 1, f) == 1;
    ok = fclose(f) == 0 && ok;
    if (ok && MoveFileExW(tmp.c_str(), (directory + L"\\battery-runtime.dat").c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        dirty = false;
    }
    savedAt = GetTickCount64();
}

void point(Record &r, Point p) {
    auto n = r.points;
    if (n >= 2 && p.segment && r.curve[n - 1].segment == p.segment && r.curve[n - 1].percent == p.percent && r.curve[n - 2].percent == p.percent) {
        r.curve[n - 1] = p;
        return;
    }
    if (n == Capacity) {
        unsigned out = 1;
        for (unsigned i = 2; i < n; i += 2) {
            Point kept = r.curve[i];
            if (kept.segment != r.curve[i - 1].segment) kept.segment = 0;
            r.curve[out++] = kept;
        }
        r.curve[out++] = r.curve[n - 1];
        r.points = out;
    }
    r.curve[r.points++] = p;
}

void observe(Device &d, const octans_device_view_t &v, int64_t now, bool &save_now) {
    Record &r = d.record;
    bool plugged = (v.power_state == OCTANS_PWR_CHARGING || v.power_state == OCTANS_PWR_FULL);
    int pct = v.battery_percent;
    bool continuous = d.connected && v.updated_ms > d.tick && v.updated_ms - d.tick <= 45000;

    bool start = false;
    if (plugged) {
        /* Armed once charging reaches 100% (or reports OCTANS_PWR_FULL) */
        if (pct == 100 || v.power_state == OCTANS_PWR_FULL) {
            r.latched |= kFlagArmedChargeFull;
        }
        d.discharge_floor = pct;
    } else {
        if (r.latched & kFlagArmedChargeFull) {
            /* Primary rule: first non-charging sample after reaching 100% while charging */
            r.latched &= ~kFlagArmedChargeFull;
            if (pct >= 98) {
                start = true;
            }
        } else if (pct == 100 && (r.full == 0 || (r.latched & kFlagLatched) == 0)) {
            /* Fallback rule: first 100% sample when no charging transition was seen
             * (only re-arms after dropping to <= 95% to ignore 100% <-> 99% voltage jitter) */
            start = true;
        }
    }

    if (start) {
        if (r.current.drop >= kMinCycleDrop && r.current.ms > 0) {
            if (r.cycles == History) {
                std::move(r.history + 1, r.history + History, r.history);
                --r.cycles;
            }
            r.history[r.cycles++] = r.current;
        }
        r.full = now;
        r.current = {};
        r.points = 0;
        r.latched = kFlagLatched;
        d.discharge_floor = pct;
        save_now = true;
    } else if (!plugged && pct <= kRearmThresholdPct) {
        r.latched &= ~kFlagLatched;
    }

    if (r.full) {
        if (!start && continuous && !plugged && !d.charging) {
            r.current.ms += v.updated_ms - d.tick;
            if (pct < d.discharge_floor) {
                r.current.drop += static_cast<uint32_t>(d.discharge_floor - pct);
                d.discharge_floor = pct;
            }
        }
        point(r, {now, pct, start || !continuous ? 0 : (plugged || pct > r.percent ? 2 : 1)});
    }

    if (plugged != d.charging) save_now = true;
    r.percent = pct;
    d.connected = true;
    d.charging = plugged;
    d.tick = v.updated_ms;
    dirty = true;
}

/* -------------------------------------------------------------------------
 * Formatting & live device lookup helpers
 * ------------------------------------------------------------------------- */

std::wstring stamp(int64_t value, const wchar_t *format) {
    time_t t = static_cast<time_t>(value);
    tm local{};
    wchar_t buf[48]{};
    if (!value || localtime_s(&local, &t) || !wcsftime(buf, 48, format, &local)) return L"\u2014";
    return buf;
}

std::wstring duration(double ms) {
    auto minutes = static_cast<uint64_t>(ms / 60000.0);
    return std::to_wstring(minutes / 60) + L" \u5c0f\u65f6 " + std::to_wstring(minutes % 60) + L" \u5206";
}

const octans_device_view_t *FindLiveDevice(const char *id) {
    const UiState &st = GetState();
    for (size_t i = 0; i < st.device_count; ++i) {
        if (strcmp(st.devices[i].id, id) == 0) {
            return &st.devices[i];
        }
    }
    return nullptr;
}

const wchar_t *FormatConnLabel(octans_conn_kind_t c) {
    switch (c) {
        case OCTANS_CONN_DONGLE_24G: return L"2.4G";
        case OCTANS_CONN_BLUETOOTH:  return L"\u84dd\u7259";
        case OCTANS_CONN_WIRED:      return L"\u6709\u7ebf";
        case OCTANS_CONN_NEARLINK:   return L"\u661f\u95ea";
        default:                     return L"";
    }
}

D2D1_COLOR_F SemanticBatteryColor(int pct, bool charging, bool online, const ThemePalette &pal) {
    if (!online || pct < 0) return pal.text_muted;
    if (charging) return pal.is_dark ? HexColor(0x38BDF8, 1.0f) : HexColor(0x0284C7, 1.0f);
    if (pct <= 10) return pal.ring_low;
    if (pct <= 40) return pal.ring_mid;
    return pal.ring_normal;
}

bool PtInR(const D2D1_RECT_F &r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

/* -------------------------------------------------------------------------
 * Graphics resource management (pure CPU D2D + 32-bit premultiplied DIB)
 * ------------------------------------------------------------------------- */

void ReleaseBackbuffer() {
    if (g_ui.mem_dc) {
        if (g_ui.old_bmp) {
            SelectObject(g_ui.mem_dc, g_ui.old_bmp);
            g_ui.old_bmp = nullptr;
        }
        DeleteDC(g_ui.mem_dc);
        g_ui.mem_dc = nullptr;
    }
    if (g_ui.mem_bmp) {
        DeleteObject(g_ui.mem_bmp);
        g_ui.mem_bmp = nullptr;
    }
    g_ui.buf_w = 0;
    g_ui.buf_h = 0;
}

void ReleaseAllResources() {
    ReleaseBackbuffer();
    g_ui.rt.Reset();
    g_ui.round_stroke.Reset();
    g_ui.dash_stroke.Reset();
    g_ui.fmt_empty_sub.Reset();
    g_ui.fmt_empty_title.Reset();
    g_ui.fmt_tooltip_sec.Reset();
    g_ui.fmt_tooltip_pri.Reset();
    g_ui.fmt_axis_c.Reset();
    g_ui.fmt_axis_l.Reset();
    g_ui.fmt_axis_r.Reset();
    g_ui.fmt_section.Reset();
    g_ui.fmt_value.Reset();
    g_ui.fmt_badge.Reset();
    g_ui.fmt_label.Reset();
    g_ui.fmt_pill_pct.Reset();
    g_ui.fmt_pill.Reset();
    g_ui.fmt_subtitle.Reset();
    g_ui.tabular_typo.Reset();
    g_ui.dwrite.Reset();
    g_ui.d2d_factory.Reset();
}

bool EnsureResources(UINT px_w, UINT px_h) {
    if (!g_ui.hwnd) return false;
    if (px_w < 2) px_w = 2;
    if (px_h < 2) px_h = 2;

    if (!g_ui.d2d_factory) {
        D2D1_FACTORY_OPTIONS fo = {};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &fo, g_ui.d2d_factory.PutVoid()))) {
            return false;
        }
    }
    if (!g_ui.round_stroke) {
        D2D1_STROKE_STYLE_PROPERTIES sp = {};
        sp.startCap = D2D1_CAP_STYLE_ROUND;
        sp.endCap = D2D1_CAP_STYLE_ROUND;
        sp.dashCap = D2D1_CAP_STYLE_ROUND;
        sp.lineJoin = D2D1_LINE_JOIN_ROUND;
        sp.miterLimit = 10.0f;
        sp.dashStyle = D2D1_DASH_STYLE_SOLID;
        g_ui.d2d_factory->CreateStrokeStyle(sp, nullptr, 0, g_ui.round_stroke.Put());
    }
    if (!g_ui.dash_stroke) {
        D2D1_STROKE_STYLE_PROPERTIES sp = {};
        sp.startCap = D2D1_CAP_STYLE_ROUND;
        sp.endCap = D2D1_CAP_STYLE_ROUND;
        sp.dashCap = D2D1_CAP_STYLE_ROUND;
        sp.lineJoin = D2D1_LINE_JOIN_ROUND;
        sp.miterLimit = 10.0f;
        sp.dashStyle = D2D1_DASH_STYLE_CUSTOM;
        const float dashes[2] = { 3.0f, 3.0f };
        g_ui.d2d_factory->CreateStrokeStyle(sp, dashes, 2, g_ui.dash_stroke.Put());
    }
    if (!g_ui.dwrite) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown **>(g_ui.dwrite.Put())))) {
            return false;
        }
        if (SUCCEEDED(g_ui.dwrite->CreateTypography(g_ui.tabular_typo.Put()))) {
            DWRITE_FONT_FEATURE feat = {};
            feat.nameTag = DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES;
            feat.parameter = 1;
            g_ui.tabular_typo->AddFontFeature(feat);
        }
        auto mk = [](ComPtr<IDWriteTextFormat> &out, DWRITE_FONT_WEIGHT w, float sz, DWRITE_TEXT_ALIGNMENT al, bool ell) {
            CreateOctansTextFormat(g_ui.dwrite.Get(), w, sz, al, DWRITE_FONT_STRETCH_NORMAL, ell, out);
        };
        mk(g_ui.fmt_subtitle,    DWRITE_FONT_WEIGHT_REGULAR,   11.5f, DWRITE_TEXT_ALIGNMENT_LEADING,  true);
        mk(g_ui.fmt_pill,        DWRITE_FONT_WEIGHT_MEDIUM,    11.8f, DWRITE_TEXT_ALIGNMENT_LEADING,  true);
        mk(g_ui.fmt_pill_pct,    DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.0f, DWRITE_TEXT_ALIGNMENT_TRAILING, false);
        mk(g_ui.fmt_label,       DWRITE_FONT_WEIGHT_REGULAR,   11.2f, DWRITE_TEXT_ALIGNMENT_LEADING,  true);
        mk(g_ui.fmt_badge,       DWRITE_FONT_WEIGHT_MEDIUM,    10.4f, DWRITE_TEXT_ALIGNMENT_TRAILING, true);
        mk(g_ui.fmt_value,       DWRITE_FONT_WEIGHT_SEMI_BOLD, 18.0f, DWRITE_TEXT_ALIGNMENT_LEADING,  true);
        mk(g_ui.fmt_section,     DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.5f, DWRITE_TEXT_ALIGNMENT_LEADING,  true);
        mk(g_ui.fmt_axis_r,      DWRITE_FONT_WEIGHT_REGULAR,   10.2f, DWRITE_TEXT_ALIGNMENT_TRAILING, false);
        mk(g_ui.fmt_axis_l,      DWRITE_FONT_WEIGHT_REGULAR,   10.2f, DWRITE_TEXT_ALIGNMENT_LEADING,  false);
        mk(g_ui.fmt_axis_c,      DWRITE_FONT_WEIGHT_REGULAR,   10.2f, DWRITE_TEXT_ALIGNMENT_CENTER,   false);
        mk(g_ui.fmt_tooltip_pri, DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.5f, DWRITE_TEXT_ALIGNMENT_LEADING,  false);
        mk(g_ui.fmt_tooltip_sec, DWRITE_FONT_WEIGHT_REGULAR,   10.2f, DWRITE_TEXT_ALIGNMENT_LEADING,  false);
        mk(g_ui.fmt_empty_title, DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.0f, DWRITE_TEXT_ALIGNMENT_CENTER,   false);
        mk(g_ui.fmt_empty_sub,   DWRITE_FONT_WEIGHT_REGULAR,   11.5f, DWRITE_TEXT_ALIGNMENT_CENTER,   false);
    }

    if (!g_ui.rt) {
        D2D1_RENDER_TARGET_PROPERTIES rtp = {};
        rtp.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
        rtp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rtp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
        rtp.dpiX = static_cast<float>(g_ui.dpi);
        rtp.dpiY = static_cast<float>(g_ui.dpi);
        if (FAILED(g_ui.d2d_factory->CreateDCRenderTarget(&rtp, g_ui.rt.Put()))) {
            return false;
        }
    } else {
        float cur_dx = 96.0f, cur_dy = 96.0f;
        g_ui.rt->GetDpi(&cur_dx, &cur_dy);
        float want_dpi = static_cast<float>(g_ui.dpi);
        if (fabsf(cur_dx - want_dpi) > 0.5f) {
            g_ui.rt->SetDpi(want_dpi, want_dpi);
        }
    }

    if (!g_ui.mem_dc || !g_ui.mem_bmp || g_ui.buf_w != px_w || g_ui.buf_h != px_h) {
        ReleaseBackbuffer();
        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(px_w);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(px_h);
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        HDC scr = GetDC(nullptr);
        g_ui.mem_dc = CreateCompatibleDC(scr);
        void *bits = nullptr;
        g_ui.mem_bmp = CreateDIBSection(scr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (scr) ReleaseDC(nullptr, scr);
        if (!g_ui.mem_dc || !g_ui.mem_bmp) {
            ReleaseBackbuffer();
            return false;
        }
        g_ui.old_bmp = SelectObject(g_ui.mem_dc, g_ui.mem_bmp);
        g_ui.buf_w = px_w;
        g_ui.buf_h = px_h;
    }

    return true;
}

void DrawTabularText(
    ID2D1RenderTarget *rt,
    IDWriteTextFormat *fmt,
    const std::wstring &txt,
    const D2D1_RECT_F &rc,
    ID2D1Brush *brush
) {
    if (!rt || !fmt || !brush || txt.empty()) return;
    float w = std::max(1.0f, rc.right - rc.left);
    float h = std::max(1.0f, rc.bottom - rc.top);
    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(g_ui.dwrite->CreateTextLayout(
            txt.c_str(), static_cast<UINT32>(txt.size()), fmt, w, h, layout.Put()))) {
        if (g_ui.tabular_typo) {
            DWRITE_TEXT_RANGE range = { 0, static_cast<UINT32>(txt.size()) };
            layout->SetTypography(g_ui.tabular_typo.Get(), range);
        }
        rt->DrawTextLayout(MakePt(rc.left, rc.top), layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
}

float MeasureTextWidth(IDWriteTextFormat *fmt, const std::wstring &txt) {
    if (!g_ui.dwrite || !fmt || txt.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(g_ui.dwrite->CreateTextLayout(
            txt.c_str(), static_cast<UINT32>(txt.size()), fmt, 400.0f, 32.0f, layout.Put()))) {
        DWRITE_TEXT_METRICS m = {};
        if (SUCCEEDED(layout->GetMetrics(&m))) {
            return m.widthIncludingTrailingWhitespace;
        }
    }
    return static_cast<float>(txt.size()) * 7.5f;
}

/* -------------------------------------------------------------------------
 * Layout computation for pill strip
 * ------------------------------------------------------------------------- */

void ComputePillLayout() {
    g_ui.close_rc = MakeRect(kWinW - kPadX - 28.0f, 15.0f, kWinW - kPadX, 43.0f);
    g_ui.strip_rc = MakeRect(kPadX, 54.0f, kWinW - kPadX, 88.0f);
    g_ui.plot_rc  = MakeRect(kPadX + 52.0f, 304.0f, kWinW - kPadX - 18.0f, 456.0f);

    g_ui.pill_rects.clear();
    if (devices.empty()) {
        g_ui.pill_scroll_x = 0.0f;
        g_ui.pill_max_scroll_x = 0.0f;
        g_ui.strip_left_rc = {};
        g_ui.strip_right_rc = {};
        return;
    }

    float cur_x = 0.0f;
    constexpr float kPillGap = 8.0f;
    for (size_t i = 0; i < devices.size(); ++i) {
        std::wstring name(devices[i].record.name);
        float name_w = MeasureTextWidth(g_ui.fmt_pill.Get(), name);
        /* icon(18) + left/right padding(22) + pct badge(36) + gaps(12) */
        float pill_w = ClampF(name_w + 84.0f, 108.0f, 196.0f);
        g_ui.pill_rects.push_back(MakeRect(cur_x, 55.0f, cur_x + pill_w, 87.0f));
        cur_x += pill_w + kPillGap;
    }
    float total_w = cur_x > kPillGap ? (cur_x - kPillGap) : 0.0f;
    float avail_w = g_ui.strip_rc.right - g_ui.strip_rc.left;
    if (total_w > avail_w) {
        /* Reserve space on right for subtle < > scroll buttons */
        float btn_area = 54.0f;
        g_ui.strip_left_rc  = MakeRect(g_ui.strip_rc.right - 50.0f, 59.0f, g_ui.strip_rc.right - 27.0f, 83.0f);
        g_ui.strip_right_rc = MakeRect(g_ui.strip_rc.right - 23.0f, 59.0f, g_ui.strip_rc.right, 83.0f);
        g_ui.pill_max_scroll_x = std::max(0.0f, total_w - (avail_w - btn_area));
        g_ui.pill_scroll_x = ClampF(g_ui.pill_scroll_x, 0.0f, g_ui.pill_max_scroll_x);
    } else {
        g_ui.strip_left_rc = {};
        g_ui.strip_right_rc = {};
        g_ui.pill_scroll_x = 0.0f;
        g_ui.pill_max_scroll_x = 0.0f;
    }
}

void EnsureSelectedPillVisible() {
    ComputePillLayout();
    if (selected >= g_ui.pill_rects.size() || g_ui.pill_max_scroll_x <= 0.0f) return;
    const auto &pr = g_ui.pill_rects[selected];
    float visible_w = (g_ui.strip_rc.right - g_ui.strip_rc.left) - 54.0f;
    if (pr.left < g_ui.pill_scroll_x) {
        g_ui.pill_scroll_x = pr.left;
    } else if (pr.right > g_ui.pill_scroll_x + visible_w) {
        g_ui.pill_scroll_x = pr.right - visible_w;
    }
    g_ui.pill_scroll_x = ClampF(g_ui.pill_scroll_x, 0.0f, g_ui.pill_max_scroll_x);
}

/* -------------------------------------------------------------------------
 * Direct2D Rendering
 * ------------------------------------------------------------------------- */

void DrawMetricCard(
    ID2D1RenderTarget *rt,
    ID2D1SolidColorBrush *brush,
    const ThemePalette &pal,
    const D2D1_RECT_F &rc,
    const std::wstring &label,
    const std::wstring &value,
    bool value_muted,
    const std::wstring &badge,
    const D2D1_COLOR_F &badge_col,
    float progress_frac = -1.0f
) {
    D2D1_ROUNDED_RECT rr = MakeRoundedRect(rc, kCardRadius, kCardRadius);
    brush->SetColor(pal.card_bg);
    rt->FillRoundedRectangle(rr, brush);

    D2D1_RECT_F br = MakeRect(rc.left + 0.5f, rc.top + 0.5f, rc.right - 0.5f, rc.bottom - 0.5f);
    brush->SetColor(pal.card_border);
    rt->DrawRoundedRectangle(MakeRoundedRect(br, kCardRadius - 0.5f, kCardRadius - 0.5f), brush, 1.0f);

    /* Top row: label (left) + optional badge/progress (right) */
    brush->SetColor(pal.text_secondary);
    DrawTabularText(rt, g_ui.fmt_label.Get(), label,
                    MakeRect(rc.left + 15.0f, rc.top + 10.0f, rc.right - 96.0f, rc.top + 26.0f), brush);

    if (!badge.empty()) {
        float badge_right = rc.right - 15.0f;
        if (progress_frac >= 0.0f) {
            /* Tiny crisp progress pill beside badge */
            float bar_w = 34.0f, bar_h = 4.0f;
            float bx = badge_right - bar_w;
            float by = rc.top + 16.0f;
            brush->SetColor(pal.ring_track);
            rt->FillRoundedRectangle(MakeRoundedRect(MakeRect(bx, by, bx + bar_w, by + bar_h), 2.0f, 2.0f), brush);
            float fill_w = ClampF(progress_frac, 0.0f, 1.0f) * bar_w;
            if (fill_w > 0.5f) {
                brush->SetColor(pal.ring_normal);
                rt->FillRoundedRectangle(MakeRoundedRect(MakeRect(bx, by, bx + fill_w, by + bar_h), 2.0f, 2.0f), brush);
            }
            badge_right = bx - 7.0f;
        }
        brush->SetColor(badge_col);
        DrawTabularText(rt, g_ui.fmt_badge.Get(), badge,
                        MakeRect(rc.left + 90.0f, rc.top + 10.5f, badge_right, rc.top + 26.0f), brush);
    }

    /* Main metric value */
    brush->SetColor(value_muted ? pal.text_muted : pal.text_primary);
    DrawTabularText(rt, g_ui.fmt_value.Get(), value,
                    MakeRect(rc.left + 15.0f, rc.top + 31.0f, rc.right - 15.0f, rc.bottom - 8.0f), brush);
}

void DrawCurveSegment(
    ID2D1RenderTarget *rt,
    const std::vector<D2D1_POINT_2F> &pts,
    float baseline_y,
    const D2D1_COLOR_F &stroke_col,
    bool is_dark
) {
    if (pts.size() < 2 || !g_ui.d2d_factory) return;

    /* 1. Soft vertical gradient area fill underneath the curve */
    ComPtr<ID2D1PathGeometry> area_geo;
    if (SUCCEEDED(g_ui.d2d_factory->CreatePathGeometry(area_geo.Put()))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(area_geo->Open(sink.Put()))) {
            sink->BeginFigure(MakePt(pts.front().x, baseline_y), D2D1_FIGURE_BEGIN_FILLED);
            for (const auto &pt : pts) {
                sink->AddLine(pt);
            }
            sink->AddLine(MakePt(pts.back().x, baseline_y));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();

            float min_y = baseline_y;
            for (const auto &pt : pts) {
                if (pt.y < min_y) min_y = pt.y;
            }
            D2D1_GRADIENT_STOP stops[2] = {};
            stops[0].position = 0.0f;
            stops[0].color = MakeColor(stroke_col.r, stroke_col.g, stroke_col.b, is_dark ? 0.24f : 0.18f);
            stops[1].position = 1.0f;
            stops[1].color = MakeColor(stroke_col.r, stroke_col.g, stroke_col.b, 0.0f);

            ComPtr<ID2D1GradientStopCollection> stop_col;
            if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, stop_col.Put()))) {
                D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES lgp = {};
                lgp.startPoint = MakePt(0.0f, min_y);
                lgp.endPoint = MakePt(0.0f, baseline_y);
                ComPtr<ID2D1LinearGradientBrush> grad_brush;
                if (SUCCEEDED(rt->CreateLinearGradientBrush(lgp, stop_col.Get(), grad_brush.Put()))) {
                    rt->FillGeometry(area_geo.Get(), grad_brush.Get());
                }
            }
        }
    }

    /* 2. Crisp anti-aliased stroke */
    ComPtr<ID2D1PathGeometry> line_geo;
    if (SUCCEEDED(g_ui.d2d_factory->CreatePathGeometry(line_geo.Put()))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(line_geo->Open(sink.Put()))) {
            sink->BeginFigure(pts.front(), D2D1_FIGURE_BEGIN_HOLLOW);
            for (size_t i = 1; i < pts.size(); ++i) {
                sink->AddLine(pts[i]);
            }
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();

            ComPtr<ID2D1SolidColorBrush> stroke_brush;
            if (SUCCEEDED(rt->CreateSolidColorBrush(stroke_col, stroke_brush.Put()))) {
                rt->DrawGeometry(line_geo.Get(), stroke_brush.Get(), 2.2f, g_ui.round_stroke.Get());
            }
        }
    }
}

void Render(HDC target_dc) {
    if (!g_ui.hwnd || !target_dc) return;

    RECT crc = {};
    GetClientRect(g_ui.hwnd, &crc);
    UINT px_w = static_cast<UINT>(std::max<LONG>(2, crc.right - crc.left));
    UINT px_h = static_cast<UINT>(std::max<LONG>(2, crc.bottom - crc.top));
    if (!EnsureResources(px_w, px_h)) return;

    ComputePillLayout();

    RECT bind_rc = { 0, 0, static_cast<LONG>(px_w), static_cast<LONG>(px_h) };
    if (FAILED(g_ui.rt->BindDC(g_ui.mem_dc, &bind_rc))) {
        ReleaseBackbuffer();
        g_ui.rt.Reset();
        return;
    }

    bool is_dark = GetState().is_dark;
    ThemePalette pal = GetThemePalette(is_dark);
    ID2D1RenderTarget *rt = g_ui.rt.Get();

    rt->BeginDraw();
    rt->SetTransform(MatrixIdentity());
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->Clear(MakeColor(0.0f, 0.0f, 0.0f, 0.0f));

    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(rt->CreateSolidColorBrush(pal.text_primary, brush.Put()))) {
        rt->EndDraw();
        return;
    }

    /* 1. Frosted panel background (1:1 with main interface Win11 Acrylic style) */
    D2D1_RECT_F full_rc = MakeRect(0.0f, 0.0f, kWinW, kWinH);
    brush->SetColor(g_ui.backdrop_supported ? pal.panel_tint : pal.panel_fallback_bg);
    rt->FillRoundedRectangle(MakeRoundedRect(full_rc, kPanelRadius, kPanelRadius), brush.Get());

    brush->SetColor(pal.panel_inner_specular);
    rt->DrawRoundedRectangle(MakeRoundedRect(MakeRect(1.0f, 1.0f, kWinW - 1.0f, kWinH - 1.0f), kPanelRadius - 1.0f, kPanelRadius - 1.0f), brush.Get(), 1.0f);

    brush->SetColor(pal.panel_outer_border);
    rt->DrawRoundedRectangle(MakeRoundedRect(MakeRect(0.5f, 0.5f, kWinW - 0.5f, kWinH - 0.5f), kPanelRadius - 0.5f, kPanelRadius - 0.5f), brush.Get(), 1.0f);

    /* 2. Header: Octans wordmark + "· 电池统计" + minimalist close button */
    D2D1_RECT_F wm_rc = MakeRect(kPadX, 17.5f, kPadX + 76.0f, 38.5f);
    DrawOctansWordmark(g_ui.d2d_factory.Get(), rt, wm_rc, is_dark, 1.0f, 1.0f);

    brush->SetColor(pal.text_secondary);
    DrawTabularText(rt, g_ui.fmt_subtitle.Get(), L"\u00b7 \u7535\u6c60\u7edf\u8ba1",
                    MakeRect(kPadX + 82.0f, 20.5f, 280.0f, 40.0f), brush.Get());

    if (g_ui.hover_close) {
        brush->SetColor(pal.btn_hover_bg);
        rt->FillRoundedRectangle(MakeRoundedRect(g_ui.close_rc, 8.0f, 8.0f), brush.Get());
    }
    {
        float cx = (g_ui.close_rc.left + g_ui.close_rc.right) * 0.5f;
        float cy = (g_ui.close_rc.top + g_ui.close_rc.bottom) * 0.5f;
        float r = 4.6f;
        brush->SetColor(g_ui.hover_close ? pal.btn_icon_hover : pal.btn_icon);
        rt->DrawLine(MakePt(cx - r, cy - r), MakePt(cx + r, cy + r), brush.Get(), 1.55f, g_ui.round_stroke.Get());
        rt->DrawLine(MakePt(cx + r, cy - r), MakePt(cx - r, cy + r), brush.Get(), 1.55f, g_ui.round_stroke.Get());
    }

    /* 3. Empty state when no devices have been sampled yet */
    if (devices.empty()) {
        float cx = kWinW * 0.5f;
        DrawOctansLogo(g_ui.d2d_factory.Get(), rt, cx, 212.0f, 28.0f, is_dark, false, 1.0f, 0.92f);

        brush->SetColor(pal.text_primary);
        DrawTabularText(rt, g_ui.fmt_empty_title.Get(), L"\u6682\u65e0\u7535\u6c60\u7edf\u8ba1\u6570\u636e",
                        MakeRect(60.0f, 258.0f, kWinW - 60.0f, 284.0f), brush.Get());

        brush->SetColor(pal.text_muted);
        DrawTabularText(rt, g_ui.fmt_empty_sub.Get(),
                        L"\u65e0\u7ebf\u5916\u8bbe\u5145\u6ee1\u7535\u540e\u5c06\u81ea\u52a8\u5f00\u59cb\u8bb0\u5f55\u7eed\u822a\u5468\u671f\u4e0e\u7535\u91cf\u66f2\u7ebf",
                        MakeRect(60.0f, 288.0f, kWinW - 60.0f, 314.0f), brush.Get());

        rt->EndDraw();
        BitBlt(target_dc, 0, 0, static_cast<int>(px_w), static_cast<int>(px_h), g_ui.mem_dc, 0, 0, SRCCOPY);
        return;
    }

    if (selected >= devices.size()) selected = 0;

    /* 4. Device selector pill strip */
    {
        float clip_right = g_ui.pill_max_scroll_x > 0.0f ? (g_ui.strip_rc.right - 56.0f) : g_ui.strip_rc.right;
        rt->PushAxisAlignedClip(MakeRect(g_ui.strip_rc.left, g_ui.strip_rc.top, clip_right, g_ui.strip_rc.bottom), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        for (size_t i = 0; i < devices.size(); ++i) {
            const auto &dev = devices[i];
            const octans_device_view_t *live = FindLiveDevice(dev.record.id);
            bool is_sel = (i == selected);
            bool is_hov = (static_cast<int>(i) == g_ui.hover_pill);

            D2D1_RECT_F pr = g_ui.pill_rects[i];
            pr.left  += g_ui.strip_rc.left - g_ui.pill_scroll_x;
            pr.right += g_ui.strip_rc.left - g_ui.pill_scroll_x;
            if (pr.right < g_ui.strip_rc.left || pr.left > clip_right) continue;

            int show_pct = (live && live->battery_percent >= 0) ? live->battery_percent : dev.record.percent;
            bool is_chg = live ? (live->power_state == OCTANS_PWR_CHARGING) : dev.charging;
            bool is_online = live ? !IsDeviceMuted(*live) : dev.connected;
            D2D1_COLOR_F sem_col = SemanticBatteryColor(show_pct, is_chg, is_online, pal);

            D2D1_ROUNDED_RECT prr = MakeRoundedRect(pr, kPillRadius, kPillRadius);
            if (is_sel) {
                brush->SetColor(is_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.13f) : MakeColor(1.0f, 1.0f, 1.0f, 0.96f));
                rt->FillRoundedRectangle(prr, brush.Get());
                D2D1_COLOR_F sel_border = is_online
                    ? MakeColor(sem_col.r, sem_col.g, sem_col.b, is_dark ? 0.55f : 0.62f)
                    : (is_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.24f) : MakeColor(0.0f, 0.0f, 0.0f, 0.16f));
                brush->SetColor(sel_border);
                rt->DrawRoundedRectangle(MakeRoundedRect(MakeRect(pr.left + 0.5f, pr.top + 0.5f, pr.right - 0.5f, pr.bottom - 0.5f), kPillRadius - 0.5f, kPillRadius - 0.5f), brush.Get(), 1.25f);
            } else {
                brush->SetColor(is_hov ? pal.card_bg_hover : (is_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.045f) : MakeColor(1.0f, 1.0f, 1.0f, 0.55f)));
                rt->FillRoundedRectangle(prr, brush.Get());
                brush->SetColor(pal.card_border);
                rt->DrawRoundedRectangle(MakeRoundedRect(MakeRect(pr.left + 0.5f, pr.top + 0.5f, pr.right - 0.5f, pr.bottom - 0.5f), kPillRadius - 0.5f, kPillRadius - 0.5f), brush.Get(), 1.0f);
            }

            /* Device glyph or status dot */
            float icon_cx = pr.left + 16.0f;
            float icon_cy = (pr.top + pr.bottom) * 0.5f;
            if (live && live->kind != OCTANS_DEV_UNKNOWN) {
                brush->SetColor(is_sel ? (is_online ? sem_col : pal.text_primary) : pal.text_secondary);
                DrawDeviceGlyph(g_ui.d2d_factory.Get(), rt, brush.Get(), live->kind, icon_cx, icon_cy, 6.2f, false);
            } else {
                brush->SetColor(is_online ? sem_col : pal.text_muted);
                rt->FillEllipse(MakeEllipse(icon_cx, icon_cy, 3.2f, 3.2f), brush.Get());
            }

            /* Device name */
            brush->SetColor(is_sel ? pal.text_primary : pal.text_secondary);
            DrawTabularText(rt, g_ui.fmt_pill.Get(), dev.record.name,
                            MakeRect(pr.left + 27.0f, pr.top + 8.0f, pr.right - 40.0f, pr.bottom - 6.0f), brush.Get());

            /* Battery percent */
            if (show_pct >= 0 && show_pct <= 100) {
                brush->SetColor(sem_col);
                DrawTabularText(rt, g_ui.fmt_pill_pct.Get(), std::to_wstring(show_pct) + L"%",
                                MakeRect(pr.right - 42.0f, pr.top + 8.5f, pr.right - 10.0f, pr.bottom - 6.0f), brush.Get());
            }
        }

        rt->PopAxisAlignedClip();

        /* Overflow scroll chevrons when many devices exist */
        if (g_ui.pill_max_scroll_x > 0.0f) {
            auto draw_chevron = [&](const D2D1_RECT_F &rc, bool is_right, bool enabled, bool hov) {
                if (hov && enabled) {
                    brush->SetColor(pal.btn_hover_bg);
                    rt->FillRoundedRectangle(MakeRoundedRect(rc, 6.0f, 6.0f), brush.Get());
                }
                float cx = (rc.left + rc.right) * 0.5f;
                float cy = (rc.top + rc.bottom) * 0.5f;
                float d = is_right ? 2.5f : -2.5f;
                brush->SetColor(enabled ? (hov ? pal.btn_icon_hover : pal.btn_icon) : pal.text_muted);
                rt->DrawLine(MakePt(cx - d, cy - 4.0f), MakePt(cx + d, cy), brush.Get(), 1.5f, g_ui.round_stroke.Get());
                rt->DrawLine(MakePt(cx + d, cy), MakePt(cx - d, cy + 4.0f), brush.Get(), 1.5f, g_ui.round_stroke.Get());
            };
            draw_chevron(g_ui.strip_left_rc,  false, g_ui.pill_scroll_x > 0.5f, g_ui.hover_scroll_btn == 1);
            draw_chevron(g_ui.strip_right_rc, true,  g_ui.pill_scroll_x < g_ui.pill_max_scroll_x - 0.5f, g_ui.hover_scroll_btn == 2);
        }
    }

    /* 5. Selected device metrics (2x2 clean frosted cards) */
    const Device &sel_dev = devices[selected];
    const Record &r = sel_dev.record;
    const octans_device_view_t *live_sel = FindLiveDevice(r.id);

    double total_ms = 0.0, total_drop = 0.0;
    for (unsigned i = 0; i < r.cycles; ++i) {
        total_ms += static_cast<double>(r.history[i].ms);
        total_drop += static_cast<double>(r.history[i].drop);
    }
    bool ready = (r.cycles == History && total_drop > 0.0);

    float card_gap = 12.0f;
    float card_w = (kWinW - kPadX * 2.0f - card_gap) * 0.5f;
    float card_h = 64.0f;
    float row1_y = 100.0f;
    float row2_y = row1_y + card_h + 10.0f;

    /* Card 1: 上次满电 */
    std::wstring badge1;
    D2D1_COLOR_F badge1_col = pal.text_muted;
    if (live_sel) {
        if (live_sel->power_state == OCTANS_PWR_CHARGING) {
            badge1 = L"\u5145\u7535\u4e2d";
            badge1_col = is_dark ? HexColor(0x38BDF8, 1.0f) : HexColor(0x0284C7, 1.0f);
        } else if (live_sel->power_state == OCTANS_PWR_FULL) {
            badge1 = L"\u5df2\u5145\u6ee1";
            badge1_col = pal.ring_normal;
        } else {
            const wchar_t *cn = FormatConnLabel(live_sel->conn);
            if (cn[0]) badge1 = cn;
        }
    }
    DrawMetricCard(
        rt, brush.Get(), pal,
        MakeRect(kPadX, row1_y, kPadX + card_w, row1_y + card_h),
        L"\u4e0a\u6b21\u6ee1\u7535",
        stamp(r.full, L"%Y-%m-%d %H:%M"),
        r.full == 0,
        badge1, badge1_col
    );

    /* Card 2: 本次在线使用 */
    std::wstring badge2;
    if (r.full && r.current.drop > 0) {
        badge2 = L"\u5df2\u8017 " + std::to_wstring(r.current.drop) + L"%";
    }
    DrawMetricCard(
        rt, brush.Get(), pal,
        MakeRect(kPadX + card_w + card_gap, row1_y, kWinW - kPadX, row1_y + card_h),
        L"\u672c\u6b21\u5728\u7ebf\u4f7f\u7528",
        r.full ? duration(static_cast<double>(r.current.ms)) : L"\u2014",
        r.full == 0,
        badge2, pal.text_muted
    );

    /* Card 3: 预计剩余续航 */
    int cur_pct = (live_sel && live_sel->battery_percent >= 0) ? live_sel->battery_percent : r.percent;
    bool cur_chg = live_sel ? (live_sel->power_state == OCTANS_PWR_CHARGING) : sel_dev.charging;
    bool cur_on  = live_sel ? !IsDeviceMuted(*live_sel) : sel_dev.connected;
    std::wstring badge3 = ready
        ? (L"\u5f53\u524d " + std::to_wstring(cur_pct) + L"%")
        : L"\u5f85\u6821\u51c6";
    D2D1_COLOR_F badge3_col = ready ? SemanticBatteryColor(cur_pct, cur_chg, cur_on, pal) : pal.text_muted;
    DrawMetricCard(
        rt, brush.Get(), pal,
        MakeRect(kPadX, row2_y, kPadX + card_w, row2_y + card_h),
        L"\u9884\u8ba1\u5269\u4f59\u7eed\u822a",
        ready ? duration(total_ms / total_drop * cur_pct) : L"\u2014",
        !ready,
        badge3, badge3_col
    );

    /* Card 4: 预计满电续航 */
    std::wstring badge4 = ready
        ? L"\u57fa\u4e8e 10 \u5468\u671f"
        : (L"\u5468\u671f " + std::to_wstring(r.cycles) + L" / 10");
    DrawMetricCard(
        rt, brush.Get(), pal,
        MakeRect(kPadX + card_w + card_gap, row2_y, kWinW - kPadX, row2_y + card_h),
        L"\u9884\u8ba1\u6ee1\u7535\u7eed\u822a",
        ready ? duration(total_ms / total_drop * 100.0) : L"\u2014",
        !ready,
        badge4, pal.text_muted,
        ready ? -1.0f : (static_cast<float>(r.cycles) / static_cast<float>(History))
    );

    /* 6. Battery curve card */
    D2D1_RECT_F chart_card = MakeRect(kPadX, 252.0f, kWinW - kPadX, kWinH - 20.0f);
    brush->SetColor(pal.card_bg);
    rt->FillRoundedRectangle(MakeRoundedRect(chart_card, kChartRadius, kChartRadius), brush.Get());
    brush->SetColor(pal.card_border);
    rt->DrawRoundedRectangle(
        MakeRoundedRect(MakeRect(chart_card.left + 0.5f, chart_card.top + 0.5f, chart_card.right - 0.5f, chart_card.bottom - 0.5f), kChartRadius - 0.5f, kChartRadius - 0.5f),
        brush.Get(), 1.0f
    );

    /* Chart card header: title + inline legend */
    brush->SetColor(pal.text_primary);
    DrawTabularText(rt, g_ui.fmt_section.Get(), L"\u672c\u5468\u671f\u7535\u91cf",
                    MakeRect(chart_card.left + 16.0f, chart_card.top + 14.0f, chart_card.left + 160.0f, chart_card.top + 34.0f), brush.Get());

    if (!ready) {
        brush->SetColor(pal.text_muted);
        DrawTabularText(rt, g_ui.fmt_axis_l.Get(),
                        L"\u6570\u636e\u79ef\u7d2f\u4e2d \u00b7 \u5b8c\u6210 10 \u4e2a\u6709\u6548\u5468\u671f\u540e\u5f00\u542f\u7eed\u822a\u9884\u4f30",
                        MakeRect(chart_card.left + 98.0f, chart_card.top + 16.5f, chart_card.right - 130.0f, chart_card.top + 34.0f), brush.Get());
    }

    D2D1_COLOR_F col_discharge = is_dark ? HexColor(0x30D158, 1.0f) : HexColor(0x34C759, 1.0f);
    D2D1_COLOR_F col_charge    = is_dark ? HexColor(0x38BDF8, 1.0f) : HexColor(0x0EA5E9, 1.0f);

    /* Legend (right-aligned): ● 放电   ● 充电 */
    {
        float ly = chart_card.top + 22.0f;
        float lx_chg = chart_card.right - 46.0f;
        float lx_dis = lx_chg - 54.0f;

        brush->SetColor(col_discharge);
        rt->FillEllipse(MakeEllipse(lx_dis, ly, 3.5f, 3.5f), brush.Get());
        brush->SetColor(pal.text_secondary);
        DrawTabularText(rt, g_ui.fmt_axis_l.Get(), L"\u653e\u7535",
                        MakeRect(lx_dis + 8.0f, ly - 7.5f, lx_dis + 42.0f, ly + 9.0f), brush.Get());

        brush->SetColor(col_charge);
        rt->FillEllipse(MakeEllipse(lx_chg, ly, 3.5f, 3.5f), brush.Get());
        brush->SetColor(pal.text_secondary);
        DrawTabularText(rt, g_ui.fmt_axis_l.Get(), L"\u5145\u7535",
                        MakeRect(lx_chg + 8.0f, ly - 7.5f, lx_chg + 42.0f, ly + 9.0f), brush.Get());
    }

    /* Plot area & horizontal gridlines */
    float pl = g_ui.plot_rc.left;
    float pr = g_ui.plot_rc.right;
    float pt = g_ui.plot_rc.top;
    float pb = g_ui.plot_rc.bottom;

    D2D1_COLOR_F grid_col = is_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.08f) : MakeColor(0.0f, 0.0f, 0.0f, 0.07f);
    for (int pct_mark : {100, 50, 0}) {
        float y = pb - (pb - pt) * static_cast<float>(pct_mark) / 100.0f;
        brush->SetColor(pal.text_muted);
        DrawTabularText(rt, g_ui.fmt_axis_r.Get(), std::to_wstring(pct_mark) + L"%",
                        MakeRect(chart_card.left + 8.0f, y - 7.0f, pl - 8.0f, y + 9.0f), brush.Get());
        brush->SetColor(grid_col);
        rt->DrawLine(MakePt(pl, y), MakePt(pr, y), brush.Get(), 1.0f, pct_mark == 0 ? nullptr : g_ui.dash_stroke.Get());
    }

    if (r.points == 0) {
        brush->SetColor(pal.text_muted);
        DrawTabularText(rt, g_ui.fmt_axis_c.Get(), L"\u7b49\u5f85\u6ee1\u7535\u540e\u5f00\u59cb\u7ed8\u5236\u672c\u5468\u671f\u7535\u91cf\u66f2\u7ebf",
                        MakeRect(pl, (pt + pb) * 0.5f - 10.0f, pr, (pt + pb) * 0.5f + 12.0f), brush.Get());
    } else {
        int64_t first = r.curve[0].time;
        int64_t last  = r.curve[r.points - 1].time;
        double span   = static_cast<double>(std::max<int64_t>(1, last - first));

        auto pt_pos = [&](unsigned idx) -> D2D1_POINT_2F {
            const auto &p = r.curve[idx];
            float x = pl + static_cast<float>((pr - pl) * static_cast<double>(p.time - first) / span);
            float y = pb - (pb - pt) * ClampF(static_cast<float>(p.percent), 0.0f, 100.0f) / 100.0f;
            return MakePt(x, y);
        };

        /* X-axis timestamps */
        brush->SetColor(pal.text_muted);
        DrawTabularText(rt, g_ui.fmt_axis_l.Get(), stamp(first, L"%m-%d %H:%M"),
                        MakeRect(pl, pb + 10.0f, pl + 110.0f, pb + 28.0f), brush.Get());
        if (last != first) {
            DrawTabularText(rt, g_ui.fmt_axis_r.Get(), stamp(last, L"%m-%d %H:%M"),
                            MakeRect(pr - 110.0f, pb + 10.0f, pr, pb + 28.0f), brush.Get());
            if (last - first >= 3600) {
                int64_t mid_t = first + (last - first) / 2;
                float mid_x = (pl + pr) * 0.5f;
                DrawTabularText(rt, g_ui.fmt_axis_c.Get(), stamp(mid_t, L"%m-%d %H:%M"),
                                MakeRect(mid_x - 55.0f, pb + 10.0f, mid_x + 55.0f, pb + 28.0f), brush.Get());
            }
        }

        /* Group into contiguous styled runs and draw gradient fill + smooth stroke */
        std::vector<D2D1_POINT_2F> run;
        int run_seg = 1;
        auto flush_run = [&]() {
            if (run.size() >= 2) {
                DrawCurveSegment(rt, run, pb, run_seg == 2 ? col_charge : col_discharge, is_dark);
            } else if (run.size() == 1) {
                D2D1_COLOR_F c = run_seg == 2 ? col_charge : col_discharge;
                brush->SetColor(MakeColor(c.r, c.g, c.b, 0.22f));
                rt->FillEllipse(MakeEllipse(run[0].x, run[0].y, 6.0f, 6.0f), brush.Get());
                brush->SetColor(c);
                rt->FillEllipse(MakeEllipse(run[0].x, run[0].y, 3.0f, 3.0f), brush.Get());
            }
            run.clear();
        };

        for (unsigned i = 0; i < r.points; ++i) {
            D2D1_POINT_2F xy = pt_pos(i);
            int seg = r.curve[i].segment;
            if (i == 0 || seg == 0) {
                flush_run();
                run_seg = (i + 1 < r.points && r.curve[i + 1].segment == 2) ? 2 : 1;
                run.push_back(xy);
            } else {
                if (!run.empty() && run.size() >= 2 && seg != run_seg) {
                    D2D1_POINT_2F prev_xy = run.back();
                    flush_run();
                    run_seg = seg;
                    run.push_back(prev_xy);
                    run.push_back(xy);
                } else {
                    if (run.size() == 1) run_seg = seg;
                    run.push_back(xy);
                }
            }
        }
        flush_run();

        /* Subtle live endpoint marker */
        {
            D2D1_POINT_2F last_xy = pt_pos(r.points - 1);
            D2D1_COLOR_F end_col = (r.curve[r.points - 1].segment == 2) ? col_charge : col_discharge;
            brush->SetColor(MakeColor(end_col.r, end_col.g, end_col.b, 0.24f));
            rt->FillEllipse(MakeEllipse(last_xy.x, last_xy.y, 6.5f, 6.5f), brush.Get());
            brush->SetColor(end_col);
            rt->FillEllipse(MakeEllipse(last_xy.x, last_xy.y, 3.2f, 3.2f), brush.Get());
        }

        /* Interactive hover crosshair & floating frosted tooltip */
        if (g_ui.hover_point >= 0 && static_cast<unsigned>(g_ui.hover_point) < r.points) {
            unsigned hi = static_cast<unsigned>(g_ui.hover_point);
            D2D1_POINT_2F hxy = pt_pos(hi);
            const auto &hp = r.curve[hi];
            bool is_chg_pt = (hp.segment == 2);
            D2D1_COLOR_F hcol = is_chg_pt ? col_charge : col_discharge;

            /* Vertical guide line */
            brush->SetColor(is_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.22f) : MakeColor(0.0f, 0.0f, 0.0f, 0.16f));
            rt->DrawLine(MakePt(hxy.x, pt), MakePt(hxy.x, pb), brush.Get(), 1.0f, g_ui.dash_stroke.Get());

            /* Highlighted node */
            brush->SetColor(MakeColor(hcol.r, hcol.g, hcol.b, 0.28f));
            rt->FillEllipse(MakeEllipse(hxy.x, hxy.y, 8.0f, 8.0f), brush.Get());
            brush->SetColor(hcol);
            rt->FillEllipse(MakeEllipse(hxy.x, hxy.y, 4.2f, 4.2f), brush.Get());
            brush->SetColor(is_dark ? HexColor(0x1C1C20, 1.0f) : HexColor(0xFFFFFF, 1.0f));
            rt->FillEllipse(MakeEllipse(hxy.x, hxy.y, 1.8f, 1.8f), brush.Get());

            /* Floating tooltip card */
            float tw = 114.0f, th = 42.0f;
            float tx = hxy.x + 12.0f;
            if (tx + tw > pr) tx = hxy.x - 12.0f - tw;
            float ty = ClampF(hxy.y - th * 0.5f, pt, pb - th);
            D2D1_RECT_F trc = MakeRect(tx, ty, tx + tw, ty + th);

            brush->SetColor(is_dark ? HexColor(0x28282E, 0.94f) : HexColor(0xFFFFFF, 0.96f));
            rt->FillRoundedRectangle(MakeRoundedRect(trc, 9.0f, 9.0f), brush.Get());
            brush->SetColor(is_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.14f) : MakeColor(0.0f, 0.0f, 0.0f, 0.09f));
            rt->DrawRoundedRectangle(MakeRoundedRect(MakeRect(trc.left + 0.5f, trc.top + 0.5f, trc.right - 0.5f, trc.bottom - 0.5f), 8.5f, 8.5f), brush.Get(), 1.0f);

            brush->SetColor(hcol);
            rt->FillEllipse(MakeEllipse(trc.left + 12.0f, trc.top + 13.5f, 3.0f, 3.0f), brush.Get());

            std::wstring line1 = std::to_wstring(hp.percent) + L"% \u00b7 " + (is_chg_pt ? L"\u5145\u7535" : L"\u653e\u7535");
            brush->SetColor(pal.text_primary);
            DrawTabularText(rt, g_ui.fmt_tooltip_pri.Get(), line1,
                            MakeRect(trc.left + 20.0f, trc.top + 6.0f, trc.right - 8.0f, trc.top + 22.0f), brush.Get());

            brush->SetColor(pal.text_secondary);
            DrawTabularText(rt, g_ui.fmt_tooltip_sec.Get(), stamp(hp.time, L"%m-%d %H:%M"),
                            MakeRect(trc.left + 10.0f, trc.top + 23.0f, trc.right - 8.0f, trc.bottom - 4.0f), brush.Get());
        }
    }

    rt->EndDraw();
    BitBlt(target_dc, 0, 0, static_cast<int>(px_w), static_cast<int>(px_h), g_ui.mem_dc, 0, 0, SRCCOPY);
}

/* -------------------------------------------------------------------------
 * Hit-testing & Window Procedure
 * ------------------------------------------------------------------------- */

int HitTestPill(float dx, float dy) {
    if (!PtInR(g_ui.strip_rc, dx, dy)) return -1;
    if (g_ui.pill_max_scroll_x > 0.0f && dx >= g_ui.strip_rc.right - 56.0f) return -1;
    for (size_t i = 0; i < g_ui.pill_rects.size(); ++i) {
        D2D1_RECT_F pr = g_ui.pill_rects[i];
        pr.left  += g_ui.strip_rc.left - g_ui.pill_scroll_x;
        pr.right += g_ui.strip_rc.left - g_ui.pill_scroll_x;
        if (PtInR(pr, dx, dy)) return static_cast<int>(i);
    }
    return -1;
}

int HitTestChartPoint(float dx, float dy) {
    if (selected >= devices.size()) return -1;
    const Record &r = devices[selected].record;
    if (r.points == 0) return -1;
    if (dx < g_ui.plot_rc.left - 8.0f || dx > g_ui.plot_rc.right + 8.0f ||
        dy < g_ui.plot_rc.top - 10.0f || dy > g_ui.plot_rc.bottom + 10.0f) {
        return -1;
    }

    int64_t first = r.curve[0].time;
    int64_t last  = r.curve[r.points - 1].time;
    double span   = static_cast<double>(std::max<int64_t>(1, last - first));
    float pl = g_ui.plot_rc.left;
    float pr = g_ui.plot_rc.right;

    int best_idx = 0;
    float best_dist = 1e9f;
    for (unsigned i = 0; i < r.points; ++i) {
        float px = pl + static_cast<float>((pr - pl) * static_cast<double>(r.curve[i].time - first) / span);
        float dist = fabsf(px - dx);
        if (dist < best_dist) {
            best_dist = dist;
            best_idx = static_cast<int>(i);
        }
    }
    return best_idx;
}

LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps = {};
            HDC dc = BeginPaint(hwnd, &ps);
            Render(dc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!g_ui.mouse_tracked) {
                TRACKMOUSEEVENT tme = {};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
                g_ui.mouse_tracked = true;
            }
            float scale = static_cast<float>(g_ui.dpi) / 96.0f;
            float dx = static_cast<float>(static_cast<short>(LOWORD(lp))) / scale;
            float dy = static_cast<float>(static_cast<short>(HIWORD(lp))) / scale;

            bool new_close = PtInR(g_ui.close_rc, dx, dy);
            int new_scroll = 0;
            if (g_ui.pill_max_scroll_x > 0.0f) {
                if (PtInR(g_ui.strip_left_rc, dx, dy)) new_scroll = 1;
                else if (PtInR(g_ui.strip_right_rc, dx, dy)) new_scroll = 2;
            }
            int new_pill = HitTestPill(dx, dy);
            int new_pt   = HitTestChartPoint(dx, dy);

            if (new_close != g_ui.hover_close || new_scroll != g_ui.hover_scroll_btn ||
                new_pill != g_ui.hover_pill || new_pt != g_ui.hover_point) {
                g_ui.hover_close = new_close;
                g_ui.hover_scroll_btn = new_scroll;
                g_ui.hover_pill = new_pill;
                g_ui.hover_point = new_pt;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            g_ui.mouse_tracked = false;
            if (g_ui.hover_close || g_ui.hover_scroll_btn || g_ui.hover_pill >= 0 || g_ui.hover_point >= 0) {
                g_ui.hover_close = false;
                g_ui.hover_scroll_btn = 0;
                g_ui.hover_pill = -1;
                g_ui.hover_point = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                bool hand = g_ui.hover_close || g_ui.hover_pill >= 0 || g_ui.hover_scroll_btn != 0;
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_LBUTTONDOWN: {
            float scale = static_cast<float>(g_ui.dpi) / 96.0f;
            float dx = static_cast<float>(static_cast<short>(LOWORD(lp))) / scale;
            float dy = static_cast<float>(static_cast<short>(HIWORD(lp))) / scale;

            if (PtInR(g_ui.close_rc, dx, dy)) {
                DestroyWindow(hwnd);
                return 0;
            }
            if (g_ui.pill_max_scroll_x > 0.0f) {
                if (PtInR(g_ui.strip_left_rc, dx, dy)) {
                    g_ui.pill_scroll_x = ClampF(g_ui.pill_scroll_x - 140.0f, 0.0f, g_ui.pill_max_scroll_x);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (PtInR(g_ui.strip_right_rc, dx, dy)) {
                    g_ui.pill_scroll_x = ClampF(g_ui.pill_scroll_x + 140.0f, 0.0f, g_ui.pill_max_scroll_x);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            int pi = HitTestPill(dx, dy);
            if (pi >= 0 && static_cast<unsigned>(pi) < devices.size()) {
                selected = static_cast<unsigned>(pi);
                g_ui.hover_point = -1;
                EnsureSelectedPillVisible();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            /* Drag frameless window from any non-interactive area */
            SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (g_ui.pill_max_scroll_x > 0.0f) {
                short delta = GET_WHEEL_DELTA_WPARAM(wp);
                g_ui.pill_scroll_x = ClampF(g_ui.pill_scroll_x - static_cast<float>(delta) * 0.65f, 0.0f, g_ui.pill_max_scroll_x);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            break;
        }

        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                DestroyWindow(hwnd);
                return 0;
            }
            if (!devices.empty()) {
                if (wp == VK_LEFT && selected > 0) {
                    --selected;
                    g_ui.hover_point = -1;
                    EnsureSelectedPillVisible();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (wp == VK_RIGHT && selected + 1 < devices.size()) {
                    ++selected;
                    g_ui.hover_point = -1;
                    EnsureSelectedPillVisible();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            break;

        case WM_DPICHANGED: {
            UINT new_dpi = HIWORD(wp);
            if (new_dpi >= 72) {
                g_ui.dpi = new_dpi;
                if (g_ui.rt) g_ui.rt->SetDpi(static_cast<float>(new_dpi), static_cast<float>(new_dpi));
                const RECT *suggested = reinterpret_cast<const RECT *>(lp);
                if (suggested) {
                    SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                                 suggested->right - suggested->left, suggested->bottom - suggested->top,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_DESTROY:
            ReleaseAllResources();
            g_ui.hwnd = nullptr;
            g_ui.mouse_tracked = false;
            g_ui.hover_close = false;
            g_ui.hover_pill = -1;
            g_ui.hover_scroll_btn = 0;
            g_ui.hover_point = -1;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

void RuntimeSample(const octans_device_view_t *views, size_t count) {
    load();
    uint64_t tick = GetTickCount64();
    auto now = std::time(nullptr);
    bool save_now = false;
    for (auto &d : devices) d.seen = false;
    for (size_t i = 0; views && i < count; ++i) {
        const auto &v = views[i];
        if (!v.id[0] || !v.updated_ms || v.updated_ms > tick || tick - v.updated_ms > 10000 ||
            v.battery_percent < 0 || v.battery_percent > 100 ||
            v.power_state == OCTANS_PWR_SLEEPING || v.power_state == OCTANS_PWR_OFFLINE) {
            continue;
        }
        auto it = std::find_if(devices.begin(), devices.end(), [&](const Device &d) {
            return strcmp(d.record.id, v.id) == 0;
        });
        if (it == devices.end()) {
            devices.emplace_back();
            it = devices.end() - 1;
            memcpy(it->record.id, v.id, sizeof v.id);
            it->discharge_floor = v.battery_percent;
        }
        if (wcscmp(it->record.name, v.name)) {
            memcpy(it->record.name, v.name, sizeof v.name);
            dirty = true;
        }
        it->seen = true;
        if (v.updated_ms != it->tick) observe(*it, v, now, save_now);
    }
    for (auto &d : devices) {
        if (!d.seen) d.connected = false;
    }
    if (dirty && (save_now || savedAt == 0 || tick < savedAt || tick - savedAt >= 15000)) {
        save();
    }
    if (g_ui.hwnd) InvalidateRect(g_ui.hwnd, nullptr, FALSE);
}

void RuntimeDisconnect() {
    for (auto &d : devices) d.connected = false;
    save();
}

void RuntimeClose() {
    RuntimeDisconnect();
    if (g_ui.hwnd) DestroyWindow(g_ui.hwnd);
}

void RuntimeOnThemeChanged(bool is_dark) {
    if (!g_ui.hwnd) return;
    g_ui.backdrop_supported = ApplyWin11Backdrop(g_ui.hwnd, is_dark);
    InvalidateRect(g_ui.hwnd, nullptr, FALSE);
}

void ShowRuntimePage() {
    load();
    if (!g_ui.hwnd) {
        static const wchar_t *kClassName = L"OctansBatteryRuntime";
        static bool registered = false;
        HINSTANCE hinst = GetModuleHandleW(nullptr);
        if (!registered) {
            WNDCLASSEXW wc = {};
            wc.cbSize = sizeof(wc);
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = wndproc;
            wc.hInstance = hinst;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kClassName;
            RegisterClassExW(&wc);
            registered = true;
        }

        POINT cur = {};
        GetCursorPos(&cur);
        HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);

        g_ui.dpi = GetMonitorDpiSafe(mon, nullptr);
        float scale = static_cast<float>(g_ui.dpi) / 96.0f;
        int px_w = static_cast<int>(ceilf(kWinW * scale));
        int px_h = static_cast<int>(ceilf(kWinH * scale));
        int x = (mi.rcWork.left + mi.rcWork.right - px_w) / 2;
        int y = (mi.rcWork.top + mi.rcWork.bottom - px_h) / 2;
        if (x + px_w > mi.rcWork.right) x = mi.rcWork.right - px_w;
        if (x < mi.rcWork.left) x = mi.rcWork.left;
        if (y + px_h > mi.rcWork.bottom) y = mi.rcWork.bottom - px_h;
        if (y < mi.rcWork.top) y = mi.rcWork.top;

        g_ui.hwnd = CreateWindowExW(
            WS_EX_APPWINDOW,
            kClassName,
            L"\u7535\u6c60\u7edf\u8ba1 \u00b7 Octans",
            WS_POPUP | WS_CLIPCHILDREN,
            x, y, px_w, px_h,
            nullptr, nullptr, hinst, nullptr
        );
        if (!g_ui.hwnd) return;
        DisableWindowIme(g_ui.hwnd);
        g_ui.backdrop_supported = ApplyWin11Backdrop(g_ui.hwnd, GetState().is_dark);
    } else {
        g_ui.backdrop_supported = ApplyWin11Backdrop(g_ui.hwnd, GetState().is_dark);
    }

    ShowWindow(g_ui.hwnd, IsIconic(g_ui.hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g_ui.hwnd);
    InvalidateRect(g_ui.hwnd, nullptr, FALSE);
}

} // namespace octans_ui
