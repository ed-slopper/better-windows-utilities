// BetterVolume: a faster, calmer replacement for the Windows volume mixer (SndVol.exe).
// One file, plain Win32 + GDI + Core Audio. Build with build.ps1.

#define UNICODE
#define _UNICODE
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <appmodel.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <initguid.h>   // last, so it only applies to the property keys below
#include <functiondiscoverykeys_devpkey.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using std::vector;
using std::wstring;

static const wchar_t* kClass = L"BetterVolumeWindow";
static const wchar_t* kTitle = L"BetterVolume";
static const wchar_t* kRegKey = L"Software\\BetterVolume";

enum { WM_APP_LOOK = WM_APP + 1 };
enum { TIMER_TICK = 1 };
enum { CMD_TOPMOST = 1, CMD_SETTINGS, CMD_OUTPUT = 1000, CMD_INPUT = 2000 };

// How sound decides the order. An app has to be heard for a moment before it is bumped to
// the front, and stays "live" through short gaps, so pings and pauses don't move anything.
static const double kBumpAfterMs = 500, kGapMs = 1000, kQuietAfterMs = 5000;
static const float kAudible = 0.0005f;

// ---------------------------------------------------------------- audio types

// Undocumented but stable since Windows 7: the only way to set the default device from code.
MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};
static const CLSID CLSID_PolicyConfigClient =
    { 0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 } };

struct Session {
    ComPtr<IAudioSessionControl2> control;
    ComPtr<ISimpleAudioVolume> volume;
    ComPtr<IAudioMeterInformation> meter;
    AudioSessionState state = AudioSessionStateInactive;
};

// One column in the window. strips[0] is always the master.
struct Strip {
    int uid = 0;
    DWORD pid = 0;
    bool master = false, system = false;
    bool dead = false;             // app closed while the mouse was here; removed once it leaves
    vector<Session> sessions;
    wstring name;
    HBITMAP icon = nullptr;
    float vol = 1;
    bool mute = false;
    float level = 0;               // what the meter shows, 0..1 of the slider
    int drawnLevelPx = -1;
    double heardFor = 0, lastHeard = -1e12;
    bool live = false;
};

struct Device {
    ComPtr<IMMDevice> device;
    ComPtr<IAudioSessionManager2> manager;
};

struct LookJob { int uid; DWORD pid; int size; };
struct LookResult { int uid; int size; wstring name; HBITMAP icon; };

// ---------------------------------------------------------------- state

static HWND g_wnd;
static int g_dpi = 96;
static bool g_dark = true;
static vector<Strip> g_strips;
static int g_nextUid = 1;

static ComPtr<IMMDeviceEnumerator> g_enum;
static ComPtr<IAudioEndpointVolume> g_masterVol;
static ComPtr<IAudioMeterInformation> g_masterMeter;
static vector<Device> g_devices;
static std::atomic<bool> g_devicesDirty{ false }, g_sessionsDirty{ false };
static double g_nextRetry = 0, g_lastTick = 0, g_nextSlowPoll = 0;

static HDC g_mem;
static HBITMAP g_memBmp;
static uint32_t* g_px;
static int g_w, g_h;
static HFONT g_fontName, g_fontNum, g_fontGlyph, g_fontGlyphBig, g_fontTiny;

static int g_stripW = 88;          // in 96-dpi units; shrinks when the screen gets full
static int g_scroll = 0;
static bool g_needFit = false, g_dockRight = true, g_topmost = false, g_menuOpen = false;
static int g_hoverUid = -1, g_hoverPart = 0;
static int g_dragUid = -1, g_dragOffset = 0;
static int g_keyUid = -1;
static bool g_showKeys = false;

static std::mutex g_jobLock;
static std::condition_variable g_jobReady;
static std::deque<LookJob> g_jobs;

static double Now() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / f.QuadPart;
}
static int S(int v) { return MulDiv(v, g_dpi, 96); }

// ---------------------------------------------------------------- layout (96-dpi units)

static const int kPad = 8, kMasterW = 112, kStripMax = 88, kStripMin = 60;
static const int kIconY = 14, kIcon = 32, kNameY = 52, kNameH = 32;
static const int kChanY = 98, kChanH = 150, kChanW = 14, kThumbW = 26, kThumbH = 8;
static const int kNumY = 256, kNumH = 18, kMuteY = 278, kMuteH = 30, kMuteW = 40;
static const int kHeight = 318;

enum Part { PartNone, PartHead, PartChannel, PartMute };

static int StripsLeft() { return S(kPad + kMasterW + 4); }
static RECT StripRect(int i) {
    if (i == 0) return { S(kPad), S(kPad), S(kPad + kMasterW), S(kHeight - kPad) };
    int x = StripsLeft() + (i - 1) * S(g_stripW) - g_scroll;
    return { x, S(kPad), x + S(g_stripW), S(kHeight - kPad) };
}
static RECT ChannelRect(int i) {
    RECT r = StripRect(i);
    int c = (r.left + r.right) / 2;
    return { c - S(kThumbW) / 2 - 1, S(kChanY) - S(kThumbH), c + S(kThumbW) / 2 + 2, S(kChanY + kChanH) + S(kThumbH) };
}
static int MaxScroll() {
    int content = StripsLeft() + (int)(g_strips.size() - 1) * S(g_stripW) + S(kPad);
    return std::max(0, content - g_w);
}
static int IndexOf(int uid) {
    for (size_t i = 0; i < g_strips.size(); i++)
        if (g_strips[i].uid == uid) return (int)i;
    return -1;
}
static int HitTest(POINT p, Part& part) {
    part = PartNone;
    for (int i = 0; i < (int)g_strips.size(); i++) {
        if (i > 0 && p.x < StripsLeft()) break;
        RECT r = StripRect(i);
        if (p.x < r.left || p.x >= r.right || p.y < 0 || p.y >= g_h) continue;
        if (p.y < S(kChanY) - S(kThumbH)) part = PartHead;
        else if (p.y < S(kNumY)) part = PartChannel;
        else if (p.y >= S(kMuteY)) part = PartMute;
        return i;
    }
    return -1;
}

// ---------------------------------------------------------------- drawing

struct Theme { COLORREF bg, panel, hover, text, dim, groove, fill, level, muted, thumb; };
static const Theme kDark = { RGB(32,32,32), RGB(43,43,43), RGB(61,61,61), RGB(245,245,245), RGB(160,160,160),
                             RGB(62,62,62), RGB(38,84,112), RGB(96,205,255), RGB(96,96,96), RGB(255,255,255) };
static const Theme kLight = { RGB(243,243,243), RGB(255,255,255), RGB(226,226,226), RGB(27,27,27), RGB(96,96,96),
                              RGB(214,214,214), RGB(163,204,238), RGB(0,103,192), RGB(165,165,165), RGB(40,40,40) };
static const Theme& T() { return g_dark ? kDark : kLight; }

// Anti-aliased rounded rectangle straight into the back buffer.
static void Round(float x, float y, float w, float h, float rad, COLORREF c, int clipLeft) {
    if (w <= 0 || h <= 0) return;
    GdiFlush();
    rad = std::min(rad, std::min(w, h) / 2);
    int x0 = std::max(clipLeft, (int)std::floor(x)), x1 = std::min(g_w, (int)std::ceil(x + w));
    int y0 = std::max(0, (int)std::floor(y)), y1 = std::min(g_h, (int)std::ceil(y + h));
    float cx = x + w / 2, cy = y + h / 2, hx = w / 2 - rad, hy = h / 2 - rad;
    int cr = GetRValue(c), cg = GetGValue(c), cb = GetBValue(c);
    for (int py = y0; py < y1; py++) {
        uint32_t* row = g_px + (size_t)py * g_w;
        for (int px = x0; px < x1; px++) {
            float dx = std::max(std::fabs(px + 0.5f - cx) - hx, 0.0f);
            float dy = std::max(std::fabs(py + 0.5f - cy) - hy, 0.0f);
            float a = rad + 0.5f - std::sqrt(dx * dx + dy * dy);
            if (a <= 0) continue;
            if (a >= 1) { row[px] = (cr << 16) | (cg << 8) | cb; continue; }
            int k = (int)(a * 256);
            uint32_t d = row[px];
            int r = (d >> 16) & 255, g = (d >> 8) & 255, b = d & 255;
            r += ((cr - r) * k) >> 8; g += ((cg - g) * k) >> 8; b += ((cb - b) * k) >> 8;
            row[px] = (r << 16) | (g << 8) | b;
        }
    }
}
static void Fill(RECT r, COLORREF c) {
    SetDCBrushColor(g_mem, c);
    FillRect(g_mem, &r, (HBRUSH)GetStockObject(DC_BRUSH));
}
static void Text(HFONT f, const wchar_t* s, RECT r, COLORREF c, UINT flags) {
    SelectObject(g_mem, f);
    SetTextColor(g_mem, c);
    DrawTextW(g_mem, s, -1, &r, flags | DT_NOPREFIX);
}

// Up to two centred lines, cut off with "..." (DrawText can only do that on one line).
static void DrawName(const wstring& s, RECT r, COLORREF c) {
    SelectObject(g_mem, g_fontName);
    int fit = 0, len = (int)s.size(), width = r.right - r.left;
    SIZE sz;
    GetTextExtentExPointW(g_mem, s.c_str(), len, width, &fit, nullptr, &sz);
    int split = len;
    if (fit < len) {
        size_t space = s.rfind(L' ', fit);
        if (space != wstring::npos && space > 0) split = (int)space;
    }
    RECT line = r;
    line.bottom = r.top + (r.bottom - r.top) / 2;
    Text(g_fontName, s.substr(0, split).c_str(), line, c, DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOCLIP);
    if (split >= len) return;
    line.top = line.bottom;
    line.bottom = r.bottom;
    Text(g_fontName, s.c_str() + split + 1, line, c, DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOCLIP);
}

static int LevelPx(const Strip& s) { return (int)(s.level * S(kChanH) + 0.5f); }

static void DrawChannel(int i) {
    Strip& s = g_strips[i];
    int clip = i ? StripsLeft() : 0;
    RECT r = ChannelRect(i);
    RECT bg = r;
    bg.left = std::max<LONG>(bg.left, clip);
    if (bg.left < bg.right) Fill(bg, i ? T().bg : T().panel);
    float cx = (r.left + r.right) / 2.0f, w = (float)S(kChanW), h = (float)S(kChanH), top = (float)S(kChanY);
    float x = std::floor(cx - w / 2), bottom = top + h, rad = w / 2;
    Round(x, top, w, h, rad, T().groove, clip);
    s.drawnLevelPx = LevelPx(s);
    if (s.dead) return;
    // The fill has to keep the groove's rounded bottom, so very low values are drawn at least
    // as tall as they are wide and hidden behind the thumb.
    float volH = s.vol * h;
    if (volH >= 1) Round(x, bottom - std::max(volH, w), w, std::max(volH, w), rad, s.mute ? T().muted : T().fill, clip);
    if (!s.mute && s.drawnLevelPx > 0) {
        float in = (float)S(3), lw = w - 2 * in;
        float lh = std::max((float)s.drawnLevelPx - in, lw);
        Round(x + in, bottom - in - lh, lw, lh, lw / 2, T().level, clip);
    }
    float tw = (float)S(kThumbW), th = (float)S(kThumbH);
    Round(std::floor(cx - tw / 2), bottom - volH - th / 2, tw, th, th / 2, s.mute ? T().dim : T().thumb, clip);
}

static void DrawStrip(int i) {
    Strip& s = g_strips[i];
    RECT r = StripRect(i);
    int clip = i ? StripsLeft() : 0;
    if (r.right <= clip || r.left >= g_w) return;
    int save = SaveDC(g_mem);
    if (i) IntersectClipRect(g_mem, clip, 0, g_w, g_h);

    bool hover = s.uid == g_hoverUid && g_dragUid < 0;
    if (i == 0) {
        Round((float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top), (float)S(8), T().panel, 0);
        if ((hover && g_hoverPart == PartHead) || g_menuOpen)
            Round((float)r.left + S(4), (float)r.top + S(2), (float)(r.right - r.left) - S(8), (float)S(kChanY - kPad - 14), (float)S(6), T().hover, 0);
    } else {
        RECT all = { std::max<LONG>(r.left, clip), 0, r.right, g_h };
        Fill(all, T().bg);
    }

    int cx = (r.left + r.right) / 2;
    COLORREF text = s.dead ? T().muted : T().text;
    RECT ico = { cx - S(kIcon) / 2, S(kIconY), cx - S(kIcon) / 2 + S(kIcon), S(kIconY + kIcon) };
    if (s.master || s.system) {
        const wchar_t* glyph = s.master ? L"\uE7F5" : L"\uEA8F";
        Text(g_fontGlyphBig, glyph, ico, text, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
        if (s.master) {
            RECT chev = { ico.right + S(4), ico.top, ico.right + S(20), ico.bottom };
            Text(g_fontTiny, L"\uE70D", chev, T().dim, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
        }
    } else if (s.icon) {
        BITMAP b;
        GetObject(s.icon, sizeof b, &b);
        HDC dc = CreateCompatibleDC(g_mem);
        HGDIOBJ old = SelectObject(dc, s.icon);
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, (BYTE)(s.dead ? 80 : 255), AC_SRC_ALPHA };
        AlphaBlend(g_mem, ico.left, ico.top, S(kIcon), S(kIcon), dc, 0, 0, b.bmWidth, std::abs(b.bmHeight), bf);
        SelectObject(dc, old);
        DeleteDC(dc);
    }
    RECT name = { r.left + S(5), S(kNameY), r.right - S(5), S(kNameY + kNameH) };
    DrawName(s.name, name, text);

    DrawChannel(i);

    RECT num = { r.left, S(kNumY), r.right, S(kNumY + kNumH) };
    wchar_t buf[16];
    wsprintfW(buf, L"%d", (int)(s.vol * 100 + 0.5f));
    if (!s.dead) Text(g_fontNum, buf, num, s.mute ? T().dim : T().text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    RECT mute = { cx - S(kMuteW) / 2, S(kMuteY), cx + S(kMuteW) / 2, S(kMuteY + kMuteH) };
    if (hover && g_hoverPart == PartMute && !s.dead)
        Round((float)mute.left, (float)mute.top, (float)(mute.right - mute.left), (float)(mute.bottom - mute.top), (float)S(5), T().hover, clip);
    if (!s.dead)
        Text(g_fontGlyph, s.mute ? L"\uE74F" : L"\uE767", mute, s.mute ? T().level : T().dim, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    if (g_showKeys && s.uid == g_keyUid)
        Round((float)r.left + S(16), (float)S(kHeight - 7), (float)(r.right - r.left) - S(32), (float)S(3), (float)S(2), T().level, clip);
    RestoreDC(g_mem, save);
}

static void DrawAll() {
    if (!g_px) return;
    Fill({ 0, 0, g_w, g_h }, T().bg);
    for (int i = 0; i < (int)g_strips.size(); i++) DrawStrip(i);
    int max = MaxScroll();
    if (max > 0) {   // thin position bar when there are more apps than fit
        float track = (float)(g_w - StripsLeft() - S(kPad)), len = std::max(track * track / (track + max), (float)S(24));
        Round(StripsLeft() + (track - len) * g_scroll / max, (float)g_h - S(4), len, (float)S(3), (float)S(2), T().dim, StripsLeft());
    }
    InvalidateRect(g_wnd, nullptr, FALSE);
}
static void Redraw(int i) {
    if (i < 0 || !g_px) return;
    DrawStrip(i);
    RECT r = StripRect(i);
    r.top = 0; r.bottom = g_h;
    InvalidateRect(g_wnd, &r, FALSE);
}
static void RedrawChannel(int i) {
    if (!g_px) return;
    DrawChannel(i);
    RECT r = ChannelRect(i);
    if (i) r.left = std::max<LONG>(r.left, StripsLeft());
    InvalidateRect(g_wnd, &r, FALSE);
}

static void ResizeBuffer(int w, int h) {
    if (w <= 0 || h <= 0 || (w == g_w && h == g_h && g_px)) return;
    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB };
    HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, (void**)&g_px, nullptr, 0);
    if (!g_mem) { g_mem = CreateCompatibleDC(nullptr); SetBkMode(g_mem, TRANSPARENT); }
    SelectObject(g_mem, bmp);
    if (g_memBmp) DeleteObject(g_memBmp);
    g_memBmp = bmp;
    g_w = w; g_h = h;
    g_scroll = std::min(g_scroll, MaxScroll());
}

static HFONT MakeFont(int px, int weight, const wchar_t* face) {
    return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
}
static void MakeFonts() {
    for (HFONT f : { g_fontName, g_fontNum, g_fontGlyph, g_fontGlyphBig, g_fontTiny }) if (f) DeleteObject(f);
    // Windows 11 ships Segoe Fluent Icons; Windows 10 has the same symbols in MDL2 Assets.
    static const wchar_t* icons = [] {
        bool found = false;
        LOGFONTW lf = {};
        lf.lfCharSet = DEFAULT_CHARSET;
        wcscpy_s(lf.lfFaceName, L"Segoe Fluent Icons");
        HDC dc = GetDC(nullptr);
        EnumFontFamiliesExW(dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) { *(bool*)p = true; return 0; }, (LPARAM)&found, 0);
        ReleaseDC(nullptr, dc);
        return found ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
    }();
    g_fontName = MakeFont(12, FW_NORMAL, L"Segoe UI");
    g_fontNum = MakeFont(13, FW_SEMIBOLD, L"Segoe UI");
    g_fontGlyph = MakeFont(16, FW_NORMAL, icons);
    g_fontGlyphBig = MakeFont(28, FW_NORMAL, icons);
    g_fontTiny = MakeFont(10, FW_NORMAL, icons);
}

static void ReadTheme() {
    DWORD light = 1, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    g_dark = !light;
    if (g_wnd) {
        BOOL d = g_dark;
        DwmSetWindowAttribute(g_wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &d, sizeof d);
    }
}

// ---------------------------------------------------------------- app names and icons (worker thread)

static wstring ProcessPath(HANDLE h) {
    wchar_t buf[1024];
    DWORD n = _countof(buf);
    return QueryFullProcessImageNameW(h, 0, buf, &n) ? wstring(buf, n) : L"";
}
static wstring FileName(const wstring& path) {
    size_t p = path.find_last_of(L'\\');
    return p == wstring::npos ? path : path.substr(p + 1);
}
static wstring Stem(const wstring& path) {
    wstring f = FileName(path);
    size_t p = f.find_last_of(L'.');
    return p == wstring::npos ? f : f.substr(0, p);
}
static wstring PathOfPid(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wstring p = ProcessPath(h);
    CloseHandle(h);
    return p;
}
static wstring FileDescription(const wstring& path) {
    DWORD dummy, n = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!n) return L"";
    vector<BYTE> data(n);
    if (!GetFileVersionInfoW(path.c_str(), 0, n, data.data())) return L"";
    struct { WORD lang, cp; }* tr;
    UINT len;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", (void**)&tr, &len) || len < sizeof *tr) return L"";
    wchar_t key[64];
    wsprintfW(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
    wchar_t* text;
    if (!VerQueryValueW(data.data(), key, (void**)&text, &len) || !len) return L"";
    wstring s = text;
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    return s;
}

// The shell hands back some icons with plain alpha, but AlphaBlend wants it premultiplied.
static void Premultiply(HBITMAP bmp) {
    DIBSECTION d;
    if (GetObject(bmp, sizeof d, &d) != sizeof d || d.dsBm.bmBitsPixel != 32) return;
    BYTE* px = (BYTE*)d.dsBm.bmBits;
    size_t n = (size_t)d.dsBm.bmWidth * std::abs(d.dsBm.bmHeight);
    bool plain = false;
    for (size_t i = 0; i < n && !plain; i++) plain = std::max({ px[i * 4], px[i * 4 + 1], px[i * 4 + 2] }) > px[i * 4 + 3];
    if (!plain) return;
    for (size_t i = 0; i < n; i++)
        for (int c = 0; c < 3; c++) px[i * 4 + c] = (BYTE)(px[i * 4 + c] * px[i * 4 + 3] / 255);
}

static LookResult* Look(const LookJob& job) {
    auto* res = new LookResult{ job.uid, job.size, L"", nullptr };
    DWORD pid = job.pid;
    wstring path = PathOfPid(pid);
    // Apps built on WebView2 play sound from a helper; walk up to the app that owns it.
    if (_wcsicmp(FileName(path).c_str(), L"msedgewebview2.exe") == 0) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            for (int hop = 0; hop < 4 && _wcsicmp(FileName(path).c_str(), L"msedgewebview2.exe") == 0; hop++) {
                PROCESSENTRY32W pe = { sizeof pe };
                DWORD parent = 0;
                for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
                    if (pe.th32ProcessID == pid) { parent = pe.th32ParentProcessID; break; }
                wstring up = parent ? PathOfPid(parent) : L"";
                if (up.empty()) break;
                pid = parent;
                path = up;
            }
            CloseHandle(snap);
        }
    }

    ComPtr<IShellItem> item;
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {   // Store apps
        wchar_t aumid[256];
        UINT32 n = _countof(aumid);
        if (GetApplicationUserModelId(h, &n, aumid) == ERROR_SUCCESS &&
            SUCCEEDED(SHCreateItemFromParsingName((wstring(L"shell:AppsFolder\\") + aumid).c_str(), nullptr, IID_PPV_ARGS(&item)))) {
            PWSTR name;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &name))) { res->name = name; CoTaskMemFree(name); }
        }
        CloseHandle(h);
    }
    if (res->name.empty() && !path.empty()) res->name = FileDescription(path);
    if (res->name.empty()) res->name = Stem(path);
    if (!item && !path.empty()) SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item));
    ComPtr<IShellItemImageFactory> img;
    if (item && SUCCEEDED(item.As(&img)) && SUCCEEDED(img->GetImage({ job.size, job.size }, SIIGBF_ICONONLY, &res->icon)))
        Premultiply(res->icon);
    return res;
}
static void LookThread() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    for (;;) {
        LookJob job;
        {
            std::unique_lock<std::mutex> l(g_jobLock);
            g_jobReady.wait(l, [] { return !g_jobs.empty(); });
            job = g_jobs.front();
            g_jobs.pop_front();
        }
        LookResult* r = Look(job);
        if (!PostMessageW(g_wnd, WM_APP_LOOK, 0, (LPARAM)r)) delete r;
    }
}
static void RequestLook(const Strip& s) {
    if (s.master || s.system) return;
    { std::lock_guard<std::mutex> l(g_jobLock); g_jobs.push_back({ s.uid, s.pid, S(kIcon) }); }
    g_jobReady.notify_one();
}

// ---------------------------------------------------------------- audio

// Windows calls these on its own threads, so they only raise a flag for the next tick.
class DeviceEvents : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMMNotificationClient> {
public:
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { g_devicesDirty = true; return S_OK; }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { g_devicesDirty = true; return S_OK; }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { g_devicesDirty = true; return S_OK; }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override { g_devicesDirty = true; return S_OK; }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
class SessionEvents : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IAudioSessionNotification> {
public:
    STDMETHODIMP OnSessionCreated(IAudioSessionControl*) override { g_sessionsDirty = true; return S_OK; }
};
static ComPtr<DeviceEvents> g_deviceEvents;
static ComPtr<SessionEvents> g_sessionEvents;

static wstring DeviceName(IMMDevice* d) {
    ComPtr<IPropertyStore> store;
    wstring out;
    if (d && SUCCEEDED(d->OpenPropertyStore(STGM_READ, &store))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) out = v.pwszVal;
        PropVariantClear(&v);
    }
    return out;
}
static wstring DeviceId(IMMDevice* d) {
    PWSTR id;
    if (!d || FAILED(d->GetId(&id))) return L"";
    wstring s = id;
    CoTaskMemFree(id);
    return s;
}

static void LoadSessions() {
    struct Found { DWORD pid; bool system; Session s; wstring label; };
    vector<Found> found;
    for (Device& d : g_devices) {
        ComPtr<IAudioSessionEnumerator> list;
        int n = 0;
        if (!d.manager || FAILED(d.manager->GetSessionEnumerator(&list)) || FAILED(list->GetCount(&n))) continue;
        for (int i = 0; i < n; i++) {
            ComPtr<IAudioSessionControl> c;
            Found f = {};
            if (FAILED(list->GetSession(i, &c)) || FAILED(c.As(&f.s.control)) || FAILED(c.As(&f.s.volume)) || FAILED(c.As(&f.s.meter))) continue;
            if (FAILED(c->GetState(&f.s.state)) || f.s.state == AudioSessionStateExpired) continue;
            f.system = f.s.control->IsSystemSoundsSession() == S_OK;
            if (!f.system) f.s.control->GetProcessId(&f.pid);
            if (!f.system && f.pid == GetCurrentProcessId()) continue;
            found.push_back(std::move(f));
        }
    }
    for (size_t i = 1; i < g_strips.size(); i++) g_strips[i].sessions.clear();
    for (Found& f : found) {
        Strip* s = nullptr;
        for (size_t i = 1; i < g_strips.size(); i++)
            if (g_strips[i].system == f.system && g_strips[i].pid == f.pid) { s = &g_strips[i]; break; }
        if (!s) {
            Strip n;
            n.uid = g_nextUid++;
            n.pid = f.pid;
            n.system = f.system;
            n.name = f.system ? L"System sounds" : Stem(PathOfPid(f.pid));
            g_strips.push_back(std::move(n));
            s = &g_strips.back();
            RequestLook(*s);
        }
        // The one that is playing speaks for the app when it has several.
        if (f.s.state == AudioSessionStateActive) s->sessions.insert(s->sessions.begin(), std::move(f.s));
        else s->sessions.push_back(std::move(f.s));
    }
    for (size_t i = 1; i < g_strips.size(); i++) {
        Strip& s = g_strips[i];
        s.dead = s.sessions.empty();
        if (s.dead) { s.level = 0; s.live = false; s.heardFor = 0; continue; }
        BOOL m = FALSE;
        s.sessions[0].volume->GetMasterVolume(&s.vol);
        s.sessions[0].volume->GetMute(&m);
        s.mute = m;
    }
    g_needFit = true;
}

static void LoadDevices() {
    for (Device& d : g_devices) if (d.manager) d.manager->UnregisterSessionNotification(g_sessionEvents.Get());
    g_devices.clear();
    g_masterVol.Reset();
    g_masterMeter.Reset();

    ComPtr<IMMDevice> def;
    g_enum->GetDefaultAudioEndpoint(eRender, eMultimedia, &def);
    Strip& m = g_strips[0];
    if (def) {
        def->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)g_masterVol.GetAddressOf());
        def->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr, (void**)g_masterMeter.GetAddressOf());
        m.name = DeviceName(def.Get());
    } else m.name = L"No output device";
    if (g_masterVol) {
        BOOL mu = FALSE;
        g_masterVol->GetMasterVolumeLevelScalar(&m.vol);
        g_masterVol->GetMute(&mu);
        m.mute = mu;
    }

    // Every connected output, not just the default, so apps sent elsewhere still show up.
    ComPtr<IMMDeviceCollection> all;
    UINT n = 0;
    if (SUCCEEDED(g_enum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &all))) all->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        Device d;
        if (FAILED(all->Item(i, &d.device))) continue;
        if (FAILED(d.device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)d.manager.GetAddressOf()))) continue;
        d.manager->RegisterSessionNotification(g_sessionEvents.Get());
        g_devices.push_back(std::move(d));
    }
    LoadSessions();
}

static void SetVolume(int i, float v) {
    Strip& s = g_strips[i];
    if (s.dead) return;
    v = std::min(1.0f, std::max(0.0f, v));
    s.vol = v;
    if (s.master) {
        if (g_masterVol) {
            g_masterVol->SetMasterVolumeLevelScalar(v, nullptr);
            if (s.mute) g_masterVol->SetMute(FALSE, nullptr);
        }
    } else for (Session& x : s.sessions) {
        x.volume->SetMasterVolume(v, nullptr);
        if (s.mute) x.volume->SetMute(FALSE, nullptr);
    }
    s.mute = false;
    Redraw(i);
}
static void ToggleMute(int i) {
    Strip& s = g_strips[i];
    if (s.dead) return;
    s.mute = !s.mute;
    if (s.master) { if (g_masterVol) g_masterVol->SetMute(s.mute, nullptr); }
    else for (Session& x : s.sessions) x.volume->SetMute(s.mute, nullptr);
    Redraw(i);
}

// ---------------------------------------------------------------- order and size

static bool MouseOver() {
    POINT p;
    return GetCursorPos(&p) && WindowFromPoint(p) == g_wnd;
}
static bool LayoutFrozen() { return g_menuOpen || g_dragUid >= 0 || MouseOver(); }
static bool OrderFrozen() { return GetForegroundWindow() == g_wnd || LayoutFrozen(); }

// Live apps go first; everyone keeps their place relative to the rest.
static bool SortLiveFirst() {
    auto live = [](const Strip& s) { return s.live && !s.system; };
    auto begin = g_strips.begin() + 1;
    if (std::is_partitioned(begin, g_strips.end(), live)) return false;
    std::stable_partition(begin, g_strips.end(), live);
    return true;
}
// Used once, before the window is shown: heard now, then playing, then the rest.
static void SortAtOpen() {
    for (size_t i = 1; i < g_strips.size(); i++) {
        Strip& s = g_strips[i];
        for (Session& x : s.sessions) {
            float p = 0;
            if (x.state == AudioSessionStateActive && SUCCEEDED(x.meter->GetPeakValue(&p)) && p > kAudible) s.live = true;
        }
        if (s.live) { s.lastHeard = Now(); s.heardFor = kBumpAfterMs; }
    }
    auto rank = [](const Strip& s) {
        return s.system ? 3 : s.live ? 0 : !s.sessions.empty() && s.sessions[0].state == AudioSessionStateActive ? 1 : 2;
    };
    std::stable_sort(g_strips.begin() + 1, g_strips.end(), [&](const Strip& a, const Strip& b) { return rank(a) < rank(b); });
}

// Stretch the window to the number of apps, staying on screen.
static void FitWindow(bool first = false) {
    if (!first && IsIconic(g_wnd)) return;
    bool frozen = !first && LayoutFrozen();
    if (!frozen) {
        for (size_t i = g_strips.size(); i-- > 1;)
            if (g_strips[i].dead) {
                if (g_strips[i].icon) DeleteObject(g_strips[i].icon);
                g_strips.erase(g_strips.begin() + i);
            }
    }
    MONITORINFO mi = { sizeof mi };
    GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &mi);
    RECT win;
    GetWindowRect(g_wnd, &win);
    DWORD style = (DWORD)GetWindowLongPtrW(g_wnd, GWL_STYLE);
    RECT frame = { 0, 0, 0, 0 };
    AdjustWindowRectExForDpi(&frame, style, FALSE, 0, g_dpi);
    int extraW = frame.right - frame.left, extraH = frame.bottom - frame.top;

    int count = std::max(1, (int)g_strips.size() - 1);
    int room = mi.rcWork.right - mi.rcWork.left - extraW - S(24);
    int fixed = StripsLeft() + S(kPad);
    int stripW = std::max(kStripMin, std::min(kStripMax, MulDiv((room - fixed) / count, 96, g_dpi)));
    int w = std::min(room, fixed + count * S(stripW)) + extraW, h = S(kHeight) + extraH;

    int x = g_dockRight ? win.right - w : win.left, y = win.top;
    x = std::max<int>(mi.rcWork.left, std::min<int>(x, mi.rcWork.right - w));
    y = std::max<int>(mi.rcWork.top, std::min<int>(y, mi.rcWork.bottom - h));
    // Never slide things out from under the mouse; finish when it leaves.
    if (frozen && (x != win.left || stripW != g_stripW || w < win.right - win.left)) { DrawAll(); return; }
    g_needFit = std::any_of(g_strips.begin(), g_strips.end(), [](const Strip& s) { return s.dead; });
    g_stripW = stripW;
    SetWindowPos(g_wnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    g_scroll = std::min(g_scroll, MaxScroll());
    DrawAll();
}

// ---------------------------------------------------------------- the tick: meters, changes, order

static void Tick() {
    double now = Now(), dt = std::min(now - g_lastTick, 300.0);
    g_lastTick = now;
    if (g_devicesDirty.exchange(false)) { g_sessionsDirty = false; LoadDevices(); }
    if (g_sessionsDirty.exchange(false)) LoadSessions();

    // Volume keys should feel instant, so the master is read every tick. Apps rarely change
    // their own volume, so those are read a few times a second.
    Strip& m = g_strips[0];
    if (g_masterVol) {
        float v = m.vol;
        BOOL mu = m.mute;
        if (FAILED(g_masterVol->GetMasterVolumeLevelScalar(&v))) {
            if (now > g_nextRetry) { g_devicesDirty = true; g_nextRetry = now + 1000; }
        } else {
            g_masterVol->GetMute(&mu);
            if ((std::fabs(v - m.vol) > 0.001f && g_dragUid != m.uid) || !!mu != m.mute) { m.vol = v; m.mute = mu; Redraw(0); }
        }
    } else if (now > g_nextRetry) { g_devicesDirty = true; g_nextRetry = now + 2000; }

    if (now > g_nextSlowPoll) {
        g_nextSlowPoll = now + 150;
        for (int i = 1; i < (int)g_strips.size(); i++) {
            Strip& s = g_strips[i];
            for (Session& x : s.sessions) {
                AudioSessionState st;
                if (FAILED(x.control->GetState(&st)) || st == AudioSessionStateExpired) { g_sessionsDirty = true; st = AudioSessionStateInactive; }
                x.state = st;
            }
            // An app that moved to another output has a new session doing the playing.
            for (size_t k = 1; k < s.sessions.size(); k++)
                if (s.sessions[0].state != AudioSessionStateActive && s.sessions[k].state == AudioSessionStateActive) std::swap(s.sessions[0], s.sessions[k]);
            if (s.sessions.empty() || s.uid == g_dragUid) continue;
            float v = s.vol;
            BOOL mu = s.mute;
            s.sessions[0].volume->GetMasterVolume(&v);
            s.sessions[0].volume->GetMute(&mu);
            if (std::fabs(v - s.vol) > 0.001f || !!mu != s.mute) { s.vol = v; s.mute = mu; Redraw(i); }
        }
    }

    bool visible = !IsIconic(g_wnd);
    for (int i = 0; i < (int)g_strips.size(); i++) {
        Strip& s = g_strips[i];
        float peak = 0;
        if (s.master) { if (g_masterMeter) g_masterMeter->GetPeakValue(&peak); }
        else for (Session& x : s.sessions) {
            float p = 0;
            if (x.state == AudioSessionStateActive && SUCCEEDED(x.meter->GetPeakValue(&p))) peak = std::max(peak, p);
        }
        if (peak > kAudible) {
            s.heardFor += dt;
            s.lastHeard = now;
            if (s.heardFor >= kBumpAfterMs) s.live = true;
        } else {
            if (now - s.lastHeard > kGapMs) s.heardFor = 0;
            if (now - s.lastHeard > kQuietAfterMs) s.live = false;
        }
        float target = s.mute ? 0 : std::min(1.0f, peak) * s.vol;
        s.level = std::max(target, s.level - (float)(dt / 600));
        if (visible && LevelPx(s) != s.drawnLevelPx) RedrawChannel(i);
    }

    if (!OrderFrozen() && SortLiveFirst()) { g_scroll = 0; DrawAll(); }
    if (g_needFit) FitWindow();
}

static void StartTimer() { SetTimer(g_wnd, TIMER_TICK, IsIconic(g_wnd) ? 250 : 15, nullptr); }

// ---------------------------------------------------------------- device menu

static void SetDefaultDevice(const wstring& id) {
    ComPtr<IPolicyConfig> policy;
    if (FAILED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig), (void**)policy.GetAddressOf()))) { MessageBeep(MB_ICONERROR); return; }
    HRESULT hr = S_OK;
    for (ERole r : { eConsole, eMultimedia, eCommunications }) {
        HRESULT h = policy->SetDefaultEndpoint(id.c_str(), r);
        if (FAILED(h)) hr = h;
    }
    if (FAILED(hr)) MessageBoxW(g_wnd, L"Windows wouldn't switch to that device.", kTitle, MB_ICONWARNING);
}
static vector<wstring> AddDevices(HMENU menu, EDataFlow flow, UINT base) {
    vector<wstring> ids;
    ComPtr<IMMDevice> def;
    g_enum->GetDefaultAudioEndpoint(flow, eMultimedia, &def);
    wstring defId = DeviceId(def.Get());
    ComPtr<IMMDeviceCollection> all;
    UINT n = 0;
    if (SUCCEEDED(g_enum->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &all))) all->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        ComPtr<IMMDevice> d;
        if (FAILED(all->Item(i, &d))) continue;
        wstring id = DeviceId(d.Get()), label = L"    ";
        for (wchar_t c : DeviceName(d.Get())) { label += c; if (c == L'&') label += c; }
        AppendMenuW(menu, MF_STRING, base + ids.size(), label.c_str());
        if (id == defId) CheckMenuRadioItem(menu, base + (UINT)ids.size(), base + (UINT)ids.size(), base + (UINT)ids.size(), MF_BYCOMMAND);
        ids.push_back(id);
    }
    if (ids.empty()) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"    None connected");
    return ids;
}
static void DeviceMenu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"Output (speakers, headphones)");
    vector<wstring> outs = AddDevices(menu, eRender, CMD_OUTPUT);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"Input (microphone)");
    vector<wstring> ins = AddDevices(menu, eCapture, CMD_INPUT);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_topmost ? MF_CHECKED : 0), CMD_TOPMOST, L"Always on top");
    AppendMenuW(menu, MF_STRING, CMD_SETTINGS, L"Windows sound settings");

    POINT p = { S(kPad + 4), S(kChanY - 10) };
    ClientToScreen(g_wnd, &p);
    g_menuOpen = true;
    Redraw(0);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, p.x, p.y, 0, g_wnd, nullptr);
    g_menuOpen = false;
    DestroyMenu(menu);
    Redraw(0);
    if (cmd == CMD_TOPMOST) {
        g_topmost = !g_topmost;
        SetWindowPos(g_wnd, g_topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (cmd == CMD_SETTINGS) ShellExecuteW(nullptr, nullptr, L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL);
    else if (cmd >= CMD_INPUT) SetDefaultDevice(ins[cmd - CMD_INPUT]);
    else if (cmd >= CMD_OUTPUT) SetDefaultDevice(outs[cmd - CMD_OUTPUT]);
}

// ---------------------------------------------------------------- settings

static DWORD ReadSetting(const wchar_t* name, DWORD fallback) {
    DWORD v = 0, size = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, kRegKey, name, RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS ? v : fallback;
}
static void WriteSetting(const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, name, REG_DWORD, &v, sizeof v);
}
static void SaveSettings() {
    RECT r;
    GetWindowRect(g_wnd, &r);
    if (!IsIconic(g_wnd)) {
        WriteSetting(L"X", (DWORD)(g_dockRight ? r.right : r.left));
        WriteSetting(L"Y", (DWORD)r.top);
        WriteSetting(L"DockRight", g_dockRight);
    }
    WriteSetting(L"Topmost", g_topmost);
}

// ---------------------------------------------------------------- window

static void SetHover(int uid, int part) {
    if (uid == g_hoverUid && part == g_hoverPart) return;
    int old = IndexOf(g_hoverUid);
    g_hoverUid = uid;
    g_hoverPart = part;
    Redraw(old);
    Redraw(IndexOf(uid));
}
static void DragTo(int y) {
    int i = IndexOf(g_dragUid);
    if (i >= 0) SetVolume(i, 1.0f - (float)(y - g_dragOffset - S(kChanY)) / S(kChanH));
}
static void ScrollBy(int px) {
    int s = std::max(0, std::min(MaxScroll(), g_scroll + px));
    if (s != g_scroll) { g_scroll = s; DrawAll(); }
}
static void OnKey(WPARAM k) {
    int i = std::max(0, IndexOf(g_keyUid)), last = (int)g_strips.size() - 1;
    switch (k) {
    case VK_ESCAPE: DestroyWindow(g_wnd); return;
    case VK_LEFT: if (g_showKeys) i = std::max(0, i - 1); break;
    case VK_RIGHT: if (g_showKeys) i = std::min(last, i + 1); break;
    case VK_HOME: i = 0; break;
    case VK_END: i = last; break;
    case VK_UP: SetVolume(i, g_strips[i].vol + 0.02f); break;
    case VK_DOWN: SetVolume(i, g_strips[i].vol - 0.02f); break;
    case 'M': case VK_SPACE: ToggleMute(i); break;
    case VK_RETURN: case VK_APPS: DeviceMenu(); return;
    default: return;
    }
    g_keyUid = g_strips[i].uid;
    g_showKeys = true;
    if (i) {
        RECT r = StripRect(i);
        if (r.right > g_w) g_scroll += r.right - g_w;
        if (r.left < StripsLeft()) g_scroll -= StripsLeft() - r.left;
        g_scroll = std::max(0, std::min(MaxScroll(), g_scroll));
    }
    DrawAll();
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        Tick();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r = ps.rcPaint;
        BitBlt(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, g_mem, r.left, r.top, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) { ResizeBuffer(LOWORD(lp), HIWORD(lp)); DrawAll(); }
        if (IsWindowVisible(h)) StartTimer();
        return 0;
    case WM_ACTIVATE:
        // Alt-tabbing here: settle the order now, and it stays put until you leave.
        if (LOWORD(wp) == WA_ACTIVE && g_strips.size() > 1 && !LayoutFrozen()) {
            double now = Now();
            for (Strip& s : g_strips) s.live = now - s.lastHeard < kGapMs && s.heardFor >= kBumpAfterMs / 2;
            if (SortLiveFirst()) { g_scroll = 0; DrawAll(); }
        }
        return 0;
    case WM_EXITSIZEMOVE: {
        MONITORINFO mi = { sizeof mi };
        GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
        RECT r;
        GetWindowRect(h, &r);
        g_dockRight = mi.rcWork.right - r.right < S(40);   // parked at the right edge: grow leftwards
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (g_dragUid >= 0) { DragTo(p.y); return 0; }
        Part part;
        int i = HitTest(p, part);
        SetHover(i < 0 ? -1 : g_strips[i].uid, part);
        TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, h, 0 };
        TrackMouseEvent(&t);
        return 0;
    }
    case WM_MOUSELEAVE:
        SetHover(-1, 0);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        Part part;
        int i = HitTest(p, part);
        if (i < 0) return 0;
        if (g_showKeys) { g_showKeys = false; DrawAll(); }
        g_keyUid = g_strips[i].uid;
        if (part == PartHead && i == 0) DeviceMenu();
        else if (part == PartMute) ToggleMute(i);
        else if (part == PartChannel && !g_strips[i].dead) {
            int thumb = S(kChanY) + (int)((1 - g_strips[i].vol) * S(kChanH));
            g_dragOffset = std::abs(p.y - thumb) <= S(kThumbH) ? p.y - thumb : 0;   // grabbing the thumb doesn't nudge it
            g_dragUid = g_strips[i].uid;
            SetCapture(h);
            if (!g_dragOffset) DragTo(p.y);
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (g_dragUid >= 0) ReleaseCapture();
        return 0;
    case WM_CAPTURECHANGED:
        g_dragUid = -1;
        return 0;
    case WM_CONTEXTMENU:
        DeviceMenu();
        return 0;
    case WM_MOUSEWHEEL: {
        float notches = GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA;
        if (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) { ScrollBy((int)(-notches * S(g_stripW))); return 0; }
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(h, &p);
        Part part;
        int i = HitTest(p, part);
        if (i >= 0) SetVolume(i, g_strips[i].vol + notches * 0.02f);
        return 0;
    }
    case WM_MOUSEHWHEEL:
        ScrollBy(GET_WHEEL_DELTA_WPARAM(wp) * S(g_stripW) / WHEEL_DELTA);
        return 0;
    case WM_KEYDOWN:
        OnKey(wp);
        return 0;
    case WM_APP_LOOK: {
        LookResult* r = (LookResult*)lp;
        int i = IndexOf(r->uid);
        if (i >= 0 && r->size == S(kIcon)) {
            Strip& s = g_strips[i];
            if (!r->name.empty()) s.name = r->name;
            if (s.icon) DeleteObject(s.icon);
            s.icon = r->icon;
            Redraw(i);
        } else if (r->icon) DeleteObject(r->icon);
        delete r;
        return 0;
    }
    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        MakeFonts();
        RECT* r = (RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        for (Strip& s : g_strips) RequestLook(s);
        g_needFit = true;
        DrawAll();
        return 0;
    }
    case WM_DISPLAYCHANGE:
        g_needFit = true;
        return 0;
    case WM_SETTINGCHANGE:
        if (lp && wcscmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) { ReadTheme(); DrawAll(); }
        return 0;
    case WM_DESTROY:
        SaveSettings();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    // Opening it again just brings up the one that's already running.
    CreateMutexW(nullptr, FALSE, L"Local\\BetterVolume");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND w = FindWindowW(kClass, nullptr)) {
            if (IsIconic(w)) ShowWindow(w, SW_RESTORE);
            SetForegroundWindow(w);
            return 0;
        }
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&g_enum)))) {
        MessageBoxW(nullptr, L"Windows audio isn't available.", kTitle, MB_ICONERROR);
        return 1;
    }
    ReadTheme();
    // Dark popup menus: undocumented uxtheme export (SetPreferredAppMode), harmless if missing.
    if (HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        if (auto fn = (int(WINAPI*)(int))GetProcAddress(ux, MAKEINTRESOURCEA(135))) fn(1 /*follow the system*/);

    WNDCLASSEXW wc = { sizeof wc };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);

    Strip master;
    master.master = true;
    master.uid = g_nextUid++;
    g_strips.push_back(master);
    g_keyUid = master.uid;

    g_dockRight = ReadSetting(L"DockRight", 1) != 0;
    g_topmost = ReadSetting(L"Topmost", 0) != 0;
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int x = (int)ReadSetting(L"X", (DWORD)(work.right - 12)), y = (int)ReadSetting(L"Y", (DWORD)work.bottom);
    if (g_dockRight) x -= 300;
    g_wnd = CreateWindowExW(g_topmost ? WS_EX_TOPMOST : 0, kClass, kTitle, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                            x, y, 300, 300, nullptr, nullptr, inst, nullptr);
    if (!g_wnd) return 1;
    g_dpi = GetDpiForWindow(g_wnd);
    ReadTheme();
    MakeFonts();

    std::thread(LookThread).detach();
    g_deviceEvents = Microsoft::WRL::Make<DeviceEvents>();
    g_sessionEvents = Microsoft::WRL::Make<SessionEvents>();
    LoadDevices();
    g_enum->RegisterEndpointNotificationCallback(g_deviceEvents.Get());
    SortAtOpen();
    FitWindow(true);

    ShowWindow(g_wnd, SW_SHOWNORMAL);
    UpdateWindow(g_wnd);
    g_lastTick = Now();
    StartTimer();

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    g_enum->UnregisterEndpointNotificationCallback(g_deviceEvents.Get());
    for (Device& d : g_devices) d.manager->UnregisterSessionNotification(g_sessionEvents.Get());
    ExitProcess(0);
}
