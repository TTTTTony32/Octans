#include "ui_runtime.h"
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace octans_ui {
namespace {
constexpr unsigned History = 10, Capacity = 512;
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
    bool connected = false, charging = false, seen = false;
};
std::vector<Device> devices;
std::wstring directory;
HWND page, picker;
uint64_t savedAt;
bool loaded, dirty;
unsigned selected;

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
            if (!fread(&r, sizeof r, 1, f) || r.points > Capacity || r.cycles > History || r.id[63] || r.name[63]) { devices.clear(); break; }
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
    if (ok && MoveFileExW(tmp.c_str(), (directory + L"\\battery-runtime.dat").c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) dirty = false;
    savedAt = GetTickCount64();
}
void point(Record &r, Point p) {
    auto n = r.points;
    if (n >= 2 && p.segment && r.curve[n-1].segment == p.segment && r.curve[n-1].percent == p.percent && r.curve[n-2].percent == p.percent) {
        r.curve[n-1] = p;
        return;
    }
    if (n == Capacity) {
        unsigned out = 1;
        for (unsigned i = 2; i < n; i += 2) {
            Point kept = r.curve[i];
            if (kept.segment != r.curve[i-1].segment) kept.segment = 0;
            r.curve[out++] = kept;
        }
        r.curve[out++] = r.curve[n-1];
        r.points = out;
    }
    r.curve[r.points++] = p;
}
void observe(Device &d, const octans_device_view_t &v, int64_t now) {
    Record &r = d.record;
    bool charge = v.power_state == OCTANS_PWR_CHARGING;
    int pct = v.battery_percent;
    bool continuous = d.connected && v.updated_ms > d.tick && v.updated_ms - d.tick <= 45000;
    bool start = pct == 100 && !charge && !r.latched;
    if (start) {
        if (r.current.drop && r.current.ms) {
            if (r.cycles == History) { std::move(r.history + 1, r.history + History, r.history); --r.cycles; }
            r.history[r.cycles++] = r.current;
        }
        r.full = now; r.current = {}; r.points = 0; r.latched = 1;
    } else if (pct < 100 || charge) r.latched = 0;
    if (r.full) {
        if (!start && continuous && !charge && !d.charging && pct <= r.percent) {
            r.current.ms += v.updated_ms - d.tick;
            r.current.drop += r.percent - pct;
        }
        point(r, {now, pct, start || !continuous ? 0 : (charge || pct > r.percent ? 2 : 1)});
    }
    r.percent = pct; d.connected = true; d.charging = charge; d.tick = v.updated_ms;
    dirty = true;
}
void syncPicker() {
    if (!picker) return;
    SendMessageW(picker, CB_RESETCONTENT, 0, 0);
    for (const auto &d : devices) SendMessageW(picker, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(d.record.name));
    SendMessageW(picker, CB_SETCURSEL, selected, 0);
}
std::wstring stamp(int64_t value, const wchar_t *format) {
    time_t t = static_cast<time_t>(value); tm local{}; wchar_t buf[48]{};
    if (!value || localtime_s(&local, &t) || !wcsftime(buf, 48, format, &local)) return L"—";
    return buf;
}
std::wstring duration(double ms) {
    auto minutes = static_cast<uint64_t>(ms / 60000);
    return std::to_wstring(minutes / 60) + L" 小时 " + std::to_wstring(minutes % 60) + L" 分";
}
void paint(HWND hwnd, HDC dc) {
    RECT bounds; GetClientRect(hwnd, &bounds);
    SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT)); SetBkMode(dc, TRANSPARENT);
    auto text = [&](int x, int y, const std::wstring &s) { TextOutW(dc, x, y, s.c_str(), static_cast<int>(s.size())); };
    const Record empty{};
    const Record &r = selected < devices.size() ? devices[selected].record : empty;
    double ms = 0, drop = 0;
    for (unsigned i = 0; i < r.cycles; ++i) { ms += r.history[i].ms; drop += r.history[i].drop; }
    bool ready = r.cycles == History && drop > 0;
    int col = bounds.right / 2;
    text(24, 64, L"上次满电"); text(24, 85, stamp(r.full, L"%Y-%m-%d %H:%M"));
    text(col, 64, L"本次在线使用"); text(col, 85, r.full ? duration(r.current.ms) : L"—");
    text(24, 126, L"预计剩余续航"); text(24, 147, ready ? duration(ms / drop * r.percent) : L"—");
    text(col, 126, L"预计满电续航"); text(col, 147, ready ? duration(ms / drop * 100) : L"—");
    if (!ready) text(24, 181, L"数据不足 · 有效周期 " + std::to_wstring(r.cycles) + L" / 10");
    text(24, 224, L"本周期电量");
    int left = 66, right = bounds.right - 34, top = 260, bottom = bounds.bottom - 48;
    if (bottom <= top || right <= left) return;
    auto oldPen = SelectObject(dc, GetStockObject(DC_PEN));
    for (int pct : {100, 50, 0}) {
        int y = bottom - (bottom-top)*pct/100;
        text(24, y-8, std::to_wstring(pct) + L"%"); SetDCPenColor(dc, RGB(210,215,220)); MoveToEx(dc,left,y,nullptr); LineTo(dc,right,y);
    }
    if (r.points) {
        auto first = r.curve[0].time, last = r.curve[r.points-1].time;
        text(left, bottom+10, stamp(first,L"%m-%d %H:%M"));
        if (last != first) text(right-76,bottom+10,stamp(last,L"%m-%d %H:%M"));
        for (unsigned i = 0; i < r.points; ++i) {
            auto p = r.curve[i]; int x = left + static_cast<int>((right-left) * double(p.time-first) / std::max<int64_t>(1,last-first));
            int y = bottom - (bottom-top)*p.percent/100;
            COLORREF color = p.segment == 2 ? RGB(25,143,86) : RGB(30,101,176);
            SetDCPenColor(dc,color);
            if (p.segment && i) LineTo(dc,x,y); else MoveToEx(dc,x,y,nullptr);
            SetPixelV(dc,x,y,color);
        }
    }
    SelectObject(dc,oldPen);
}
LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        picker = CreateWindowW(L"COMBOBOX", L"", WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST|WS_VSCROLL,24,16,320,280,hwnd,nullptr,GetModuleHandleW(nullptr),nullptr);
        SendMessageW(picker, WM_SETFONT,reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),0); syncPicker(); return 0;
    case WM_COMMAND:
        if (HIWORD(wp) == CBN_SELCHANGE) { selected = static_cast<unsigned>(SendMessageW(picker,CB_GETCURSEL,0,0)); InvalidateRect(hwnd,nullptr,TRUE); } return 0;
    case WM_PAINT: { PAINTSTRUCT ps; auto dc = BeginPaint(hwnd,&ps); paint(hwnd,dc); EndPaint(hwnd,&ps); return 0; }
    case WM_DESTROY: page = picker = nullptr; return 0;
    }
    return DefWindowProcW(hwnd,msg,wp,lp);
}
} // namespace
void RuntimeSample(const octans_device_view_t *views, size_t count) {
    load(); bool labels = false;
    uint64_t tick = GetTickCount64(); auto now = std::time(nullptr);
    for (auto &d : devices) d.seen = false;
    for (size_t i = 0; views && i < count; ++i) {
        const auto &v = views[i];
        if (!v.id[0] || !v.updated_ms || v.updated_ms > tick || tick-v.updated_ms > 10000 || v.battery_percent < 0 || v.battery_percent > 100 || v.power_state == OCTANS_PWR_SLEEPING || v.power_state == OCTANS_PWR_OFFLINE) continue;
        auto it = std::find_if(devices.begin(),devices.end(),[&](const Device &d){return strcmp(d.record.id,v.id)==0;});
        if (it == devices.end()) { devices.emplace_back(); it = devices.end()-1; memcpy(it->record.id,v.id,sizeof v.id); labels = true; }
        if (wcscmp(it->record.name,v.name)) { memcpy(it->record.name,v.name,sizeof v.name); labels = dirty = true; }
        it->seen = true;
        if (v.updated_ms != it->tick) observe(*it,v,now);
    }
    for (auto &d : devices) if (!d.seen) d.connected = false;
    if (tick-savedAt >= 60000) save();
    if (labels) syncPicker();
    if (page) InvalidateRect(page,nullptr,TRUE);
}
void RuntimeDisconnect() { for (auto &d : devices) d.connected = false; save(); }
void RuntimeClose() { RuntimeDisconnect(); if (page) DestroyWindow(page); }
void ShowRuntimePage() {
    load();
    if (!page) {
        WNDCLASSW wc{}; wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"OctansBatteryRuntime";
        wc.hCursor = LoadCursorW(nullptr,IDC_ARROW); wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW); wc.style = CS_HREDRAW|CS_VREDRAW;
        RegisterClassW(&wc);
        page = CreateWindowW(wc.lpszClassName,L"电池统计 · Octans",WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN,CW_USEDEFAULT,CW_USEDEFAULT,600,480,nullptr,nullptr,wc.hInstance,nullptr);
    }
    ShowWindow(page,IsIconic(page) ? SW_RESTORE : SW_SHOW); SetForegroundWindow(page);
}
}
