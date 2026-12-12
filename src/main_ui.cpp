// Native Win32 + GDI+ Floating Dock Panel v1.1.0 (Zero Python, Zero Qt)
// Features:
// - Global single-instance Named Mutex (activates existing panel if launched twice)
// - Multi-mode hot-switching: 2-stem Fast / 2-stem HQ (or MelBand Roformer) / 6-stem Mixer
// - Live input level meter + smart diagnostics (no-signal & wrong default playback warnings)
// - Built-in offline file separation (drag-and-drop or browse MP3 / WAV / FLAC -> WAV)
// - System tray residency + global hotkeys (Ctrl+Alt+S / 1 / 2 / 3)
// - Optional manual playback headphone/speaker selection via '...' / right-click menu
// - Per-pixel alpha frosted translucent card rendered with GDI+

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <objidl.h>
#include <gdiplus.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../third_party/json.hpp"
#include "stem_engine.h"

using json = nlohmann::json;

namespace {

constexpr wchar_t kMutexName[] = L"Global\\CompanionPanel_Stem6_Native_SingleInstance_v1";
constexpr wchar_t kWndClass[]  = L"CompanionPanel_Stem6_NativeWndClass";

constexpr UINT WM_APP_WAKEUP        = WM_APP + 1;
constexpr UINT WM_APP_BOOT_OK       = WM_APP + 2;
constexpr UINT WM_APP_BOOT_FAIL     = WM_APP + 3;
constexpr UINT WM_APP_TRAY          = WM_APP + 4;
constexpr UINT WM_APP_OFFLINE_PROG  = WM_APP + 5;
constexpr UINT WM_APP_OFFLINE_DONE  = WM_APP + 6;

constexpr UINT TIMER_FOLLOW = 1;
constexpr UINT TIMER_METER  = 2;

constexpr UINT TRAY_ICON_ID = 1;

constexpr int HK_TOGGLE = 101;
constexpr int HK_VOCAL  = 102;
constexpr int HK_ORIG   = 103;
constexpr int HK_INST   = 104;

// Logical card dimensions (scaled by system DPI)
constexpr int LOG_W          = 384;
constexpr int LOG_H_COMPACT  = 156;
constexpr int LOG_H_EXPANDED = 424;
constexpr int SHADOW_PAD     = 8;

struct MusicApp {
    std::wstring name;
    std::wstring exe;
};

struct StemDef {
    int engine_idx;
    const wchar_t* label;
};

// Display order in 6-stem panel
constexpr StemDef kUiStems[6] = {
    { engine::STEM_VOCALS, L"人声" },
    { engine::STEM_PIANO,  L"钢琴" },
    { engine::STEM_GUITAR, L"吉他" },
    { engine::STEM_DRUMS,  L"鼓"   },
    { engine::STEM_BASS,   L"贝斯" },
    { engine::STEM_OTHER,  L"其他" },
};

struct HitRect {
    int id = 0;
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const {
        return px >= x && px <= x + w && py >= y && py <= y + h;
    }
};

enum HitId {
    HIT_NONE = 0,
    HIT_MODE_BTN = 1,
    HIT_APP_BTN = 2,
    HIT_EXPAND_BTN = 3,
    HIT_MORE_BTN = 4,
    HIT_CLOSE_BTN = 5,
    HIT_PRIMARY_BTN = 6,
    HIT_MAIN_SLIDER = 7,
    HIT_DIAG_BAR = 8,
    HIT_PRESET_BASE = 10,      // 10..14
    HIT_STEM_SLIDER_BASE = 20, // 20..25
    HIT_STEM_MUTE_BASE   = 30, // 30..35
    HIT_STEM_SOLO_BASE   = 40, // 40..45
};

enum MenuCmd {
    CMD_APP_AUTO = 1000,
    CMD_APP_REATTACH = 1001,
    CMD_APP_CUSTOM = 1002,
    CMD_APP_ITEM_BASE = 2000,

    CMD_MORE_OFFLINE = 3001,
    CMD_MORE_HOTKEYS = 3002,
    CMD_MORE_TRAY    = 3003,
    CMD_MORE_EXIT    = 3004,
    CMD_MORE_SHOW    = 3005,
    CMD_MORE_TOGGLE  = 3006,
    CMD_MORE_VOCAL   = 3007,
    CMD_MORE_ORIG    = 3008,
    CMD_MORE_INST    = 3009,
    CMD_DEV_AUTO     = 3100,
    CMD_DEV_ITEM_BASE = 3200,
};

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

std::wstring to_lower_w(std::wstring s) {
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

bool is_supported_audio_ext(const std::wstring& path) {
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = to_lower_w(path.substr(dot));
    return ext == L".mp3" || ext == L".wav" || ext == L".flac" ||
           ext == L".m4a" || ext == L".aac" || ext == L".mp4" ||
           ext == L".wma" || ext == L".mov";
}

std::wstring get_exe_dir() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    size_t pos = p.find_last_of(L"\\/");
    return (pos != std::wstring::npos) ? p.substr(0, pos) : L".";
}

// ---------------- Simple modal input dialog for adding custom music app exe ----------------

struct InputDialogState {
    std::wstring result;
    bool accepted = false;
    HWND hEdit = nullptr;
};

LRESULT CALLBACK InputDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<InputDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<InputDialogState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            HFONT hf = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
            HWND hLbl = CreateWindowW(L"STATIC", L"输入音乐软件进程名（如 SodaMusic.exe）：",
                                      WS_CHILD | WS_VISIBLE, 16, 14, 310, 22, hwnd, nullptr, nullptr, nullptr);
            st->hEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 16, 42, 310, 26, hwnd, (HMENU)101, nullptr, nullptr);
            HWND hOk = CreateWindowW(L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                     168, 82, 74, 28, hwnd, (HMENU)IDOK, nullptr, nullptr);
            HWND hCan = CreateWindowW(L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE,
                                      252, 82, 74, 28, hwnd, (HMENU)IDCANCEL, nullptr, nullptr);
            SendMessageW(hLbl, WM_SETFONT, (WPARAM)hf, TRUE);
            SendMessageW(st->hEdit, WM_SETFONT, (WPARAM)hf, TRUE);
            SendMessageW(hOk, WM_SETFONT, (WPARAM)hf, TRUE);
            SendMessageW(hCan, WM_SETFONT, (WPARAM)hf, TRUE);
            SetFocus(st->hEdit);
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK && st) {
                wchar_t buf[256] = {};
                GetWindowTextW(st->hEdit, buf, 256);
                st->result = buf;
                st->accepted = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (LOWORD(wp) == IDCANCEL) {
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool show_custom_app_dialog(HWND owner, std::wstring& out_exe) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = InputDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = L"Stem6InputDlgClass";
        RegisterClassW(&wc);
        registered = true;
    }
    InputDialogState st;
    RECT rc{};
    GetWindowRect(owner, &rc);
    int x = (rc.left + rc.right) / 2 - 175;
    int y = (rc.top + rc.bottom) / 2 - 75;
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"Stem6InputDlgClass", L"添加自定义音乐软件",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                               x, y, 356, 156, owner, nullptr, GetModuleHandleW(nullptr), &st);
    EnableWindow(owner, FALSE);
    MSG msg{};
    while (IsWindow(dlg) && GetMessageW(&msg, nullptr, 0, 0)) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            SendMessageW(dlg, WM_COMMAND, IDOK, 0);
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    if (st.accepted) {
        std::wstring s = st.result;
        while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
        while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
        if (!s.empty()) {
            out_exe = s;
            return true;
        }
    }
    return false;
}

// ---------------- GDI+ Rounded Rect Helper ----------------

void add_rounded_rect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    float rr = std::min(r, std::min(w, h) * 0.5f);
    float d = rr * 2.0f;
    if (d < 0.5f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void fill_rounded_rect(Gdiplus::Graphics& g, const Gdiplus::Brush& br, float x, float y, float w, float h, float r) {
    Gdiplus::GraphicsPath path;
    add_rounded_rect(path, x, y, w, h, r);
    g.FillPath(&br, &path);
}

void draw_rounded_rect(Gdiplus::Graphics& g, const Gdiplus::Pen& pen, float x, float y, float w, float h, float r) {
    Gdiplus::GraphicsPath path;
    add_rounded_rect(path, x, y, w, h, r);
    g.DrawPath(&pen, &path);
}

// ---------------- Async Result Payloads ----------------

struct BootResult {
    engine::Mode mode = engine::Mode::TwoStemFast;
    double latency = 0.0;
    bool default_is_cable = false;
    std::wstring out_dev;
    std::wstring err_title;
    std::wstring err_msg;
};

struct OfflineProgMsg {
    float progress = 0.0f;
    std::wstring stage;
};

struct OfflineDoneMsg {
    bool ok = false;
    bool cancelled = false;
    engine::OfflineResult res;
    std::wstring err_msg;
};

// ---------------- Main Panel Controller ----------------

class PanelApp {
public:
    explicit PanelApp(const std::wstring& base_dir)
        : base_dir_(base_dir), engine_(base_dir) {
        stem_vals_.fill(100);
        stem_muted_.fill(false);
        stem_solo_.fill(false);
        load_music_apps();
        load_state();
    }

    ~PanelApp() {
        offline_cancel_.store(true);
        if (offline_thread_.joinable()) offline_thread_.join();
        unregister_hotkeys();
        remove_tray_icon();
        engine_.stop();
    }

    bool create_window(HINSTANCE hInst) {
        hinst_ = hInst;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProcStatic;
        wc.hInstance = hInst;
        wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
        wc.hIconSm = wc.hIcon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kWndClass;
        if (!RegisterClassExW(&wc)) return false;

        UINT dpi = GetDpiForSystem();
        dpi_scale_ = static_cast<float>(dpi) / 96.0f;

        int pw = px_w();
        int ph = px_h();
        RECT wa{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        int init_x = wa.right - pw - 40;
        int init_y = wa.bottom - ph - 80;

        hwnd_ = CreateWindowExW(
            WS_EX_LAYERED,
            kWndClass,
            L"伴唱分轨",
            WS_POPUP | WS_VISIBLE,
            init_x, init_y, pw, ph,
            nullptr, nullptr, hInst, this);
        if (!hwnd_) return false;

        // Enable drag-and-drop of MP3 / WAV / FLAC directly onto the floating card
        DragAcceptFiles(hwnd_, TRUE);
        add_tray_icon();
        if (hotkeys_enabled_) register_hotkeys();

        render();
        SetTimer(hwnd_, TIMER_FOLLOW, 500, nullptr);
        follow_host(true);
        return true;
    }

    HWND hwnd() const { return hwnd_; }

private:
    int log_h() const {
        return (mode_ == engine::Mode::SixStem && expanded_) ? LOG_H_EXPANDED : LOG_H_COMPACT;
    }
    int px_w() const { return static_cast<int>(std::round((LOG_W + SHADOW_PAD * 2) * dpi_scale_)); }
    int px_h() const { return static_cast<int>(std::round((log_h() + SHADOW_PAD * 2) * dpi_scale_)); }

    // ---------------- Tray Icon & Global Hotkeys ----------------

    void add_tray_icon() {
        if (tray_added_ || !hwnd_) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = TRAY_ICON_ID;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_APP_TRAY;
        nid.hIcon = LoadIconW(hinst_, MAKEINTRESOURCEW(1));
        wcsncpy(nid.szTip, L"伴唱分轨（左键唤醒 / 右键菜单）", ARRAYSIZE(nid.szTip) - 1);
        if (Shell_NotifyIconW(NIM_ADD, &nid)) tray_added_ = true;
    }

    void remove_tray_icon() {
        if (!tray_added_ || !hwnd_) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = TRAY_ICON_ID;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        tray_added_ = false;
    }

    void show_from_tray() {
        tray_hidden_ = false;
        was_hidden_ = false;
        ShowWindow(hwnd_, SW_SHOW);
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(hwnd_);
        render();
    }

    void hide_to_tray() {
        tray_hidden_ = true;
        ShowWindow(hwnd_, SW_HIDE);
    }

    void register_hotkeys() {
        if (!hwnd_ || hotkeys_registered_) return;
        RegisterHotKey(hwnd_, HK_TOGGLE, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'S');
        RegisterHotKey(hwnd_, HK_VOCAL,  MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, '1');
        RegisterHotKey(hwnd_, HK_ORIG,   MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, '2');
        RegisterHotKey(hwnd_, HK_INST,   MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, '3');
        hotkeys_registered_ = true;
    }

    void unregister_hotkeys() {
        if (!hwnd_ || !hotkeys_registered_) return;
        UnregisterHotKey(hwnd_, HK_TOGGLE);
        UnregisterHotKey(hwnd_, HK_VOCAL);
        UnregisterHotKey(hwnd_, HK_ORIG);
        UnregisterHotKey(hwnd_, HK_INST);
        hotkeys_registered_ = false;
    }

    // ---------------- Config JSON ----------------

    std::wstring apps_json_path() const { return base_dir_ + L"\\music_apps.json"; }
    std::wstring state_json_path() const { return base_dir_ + L"\\app_state.json"; }

    void load_music_apps() {
        apps_.clear();
        FILE* f = _wfopen(apps_json_path().c_str(), L"rb");
        if (f) {
            std::fseek(f, 0, SEEK_END);
            long sz = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            if (sz > 0 && sz < 1024 * 1024) {
                std::string buf(sz, '\0');
                std::fread(&buf[0], 1, sz, f);
                try {
                    auto j = json::parse(buf);
                    if (j.is_array()) {
                        for (auto& it : j) {
                            if (it.contains("exe")) {
                                MusicApp a;
                                a.exe = utf8_to_wide(it.value("exe", ""));
                                a.name = utf8_to_wide(it.value("name", it.value("exe", "")));
                                if (!a.exe.empty()) apps_.push_back(std::move(a));
                            }
                        }
                    }
                } catch (...) {}
            }
            std::fclose(f);
        }
        if (apps_.empty()) {
            apps_ = {
                {L"网易云音乐", L"cloudmusic.exe"},
                {L"QQ音乐",     L"QQMusic.exe"},
                {L"汽水音乐",   L"SodaMusic.exe"},
                {L"酷狗音乐",   L"KuGou.exe"},
                {L"酷我音乐",   L"kwmusic.exe"},
                {L"咪咕音乐",   L"migu.exe"},
            };
        }
    }

    void save_music_apps() {
        json j = json::array();
        for (auto& a : apps_) {
            j.push_back({{"name", wide_to_utf8(a.name)}, {"exe", wide_to_utf8(a.exe)}});
        }
        std::string s = j.dump(2);
        FILE* f = _wfopen(apps_json_path().c_str(), L"wb");
        if (f) { std::fwrite(s.data(), 1, s.size(), f); std::fclose(f); }
    }

    void load_state() {
        FILE* f = _wfopen(state_json_path().c_str(), L"rb");
        if (!f) return;
        std::fseek(f, 0, SEEK_END);
        long sz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (sz > 0 && sz < 65536) {
            std::string buf(sz, '\0');
            std::fread(&buf[0], 1, sz, f);
            try {
                auto j = json::parse(buf);
                std::string m = j.value("mode", "2stem_fast");
                if (m == "6stem" && engine_.has_6stem()) mode_ = engine::Mode::SixStem;
                else if (m == "2stem_hq") mode_ = engine::Mode::TwoStemHQ;
                else mode_ = engine::Mode::TwoStemFast;
                expanded_ = (mode_ == engine::Mode::SixStem) && j.value("expanded", false);
                if (j.contains("selected_app") && j["selected_app"].is_string()) {
                    active_app_exe_ = utf8_to_wide(j["selected_app"].get<std::string>());
                }
                if (j.contains("preferred_output") && j["preferred_output"].is_string()) {
                    engine_.set_preferred_output_device(utf8_to_wide(j["preferred_output"].get<std::string>()));
                }
                hotkeys_enabled_ = j.value("hotkeys_enabled", true);
            } catch (...) {}
        }
        std::fclose(f);
    }

    void save_state() {
        json j;
        if (mode_ == engine::Mode::SixStem) j["mode"] = "6stem";
        else if (mode_ == engine::Mode::TwoStemHQ) j["mode"] = "2stem_hq";
        else j["mode"] = "2stem_fast";
        j["expanded"] = expanded_;
        if (active_app_exe_.empty()) j["selected_app"] = nullptr;
        else j["selected_app"] = wide_to_utf8(active_app_exe_);
        std::wstring pref_dev = engine_.preferred_output_device();
        if (pref_dev.empty()) j["preferred_output"] = nullptr;
        else j["preferred_output"] = wide_to_utf8(pref_dev);
        j["hotkeys_enabled"] = hotkeys_enabled_;
        std::string s = j.dump(2);
        FILE* f = _wfopen(state_json_path().c_str(), L"wb");
        if (f) { std::fwrite(s.data(), 1, s.size(), f); std::fclose(f); }
    }

    std::wstring current_app_label() const {
        if (active_app_exe_.empty()) return L"自动";
        std::wstring low = to_lower_w(active_app_exe_);
        for (auto& a : apps_) {
            if (to_lower_w(a.exe) == low) return a.name;
        }
        if (active_app_exe_.size() > 4) return active_app_exe_.substr(0, active_app_exe_.size() - 4);
        return active_app_exe_;
    }

    // ---------------- Host Music Window Tracking ----------------

    std::set<DWORD> find_music_pids() {
        std::set<std::wstring> target_exes;
        if (!active_app_exe_.empty()) {
            target_exes.insert(to_lower_w(active_app_exe_));
        } else {
            for (auto& a : apps_) target_exes.insert(to_lower_w(a.exe));
        }
        std::set<DWORD> pids;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return pids;
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (target_exes.count(to_lower_w(pe.szExeFile))) {
                    pids.insert(pe.th32ProcessID);
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        return pids;
    }

    HWND find_music_window() {
        if (host_hwnd_ && IsWindow(host_hwnd_) && (IsWindowVisible(host_hwnd_) || IsIconic(host_hwnd_))) {
            return host_hwnd_;
        }
        host_hwnd_ = nullptr;
        auto pids = find_music_pids();
        if (pids.empty()) return nullptr;

        struct EnumCtx {
            const std::set<DWORD>* pids;
            HWND best = nullptr;
            long long best_area = 0;
        } ctx{ &pids };

        EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(hw, &pid);
            if (!c->pids->count(pid) || !IsWindowVisible(hw)) return TRUE;

            wchar_t title[256] = {};
            GetWindowTextW(hw, title, 256);
            std::wstring t(title);
            if (t.empty()) return TRUE;
            static const wchar_t* kIgnore[] = {
                L"桌面歌词", L"歌词", L"迷你播放器", L"GDI+", L"IME",
                L"HintWnd", L"SystemHint", L"SMTC", L"TSF", L"MSCTFIME",
            };
            for (auto* ig : kIgnore) {
                if (t.find(ig) != std::wstring::npos) return TRUE;
            }
            RECT r{};
            GetWindowRect(hw, &r);
            long long w = std::max<long long>(0, r.right - r.left);
            long long h = std::max<long long>(0, r.bottom - r.top);
            long long area = w * h;
            bool iconic = IsIconic(hw) != FALSE;
            if ((w >= 400 && h >= 300 && area > 120000) || (iconic && t.size() >= 2)) {
                long long score = iconic ? 1 : area;
                if (score > c->best_area) {
                    c->best_area = score;
                    c->best = hw;
                }
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));

        host_hwnd_ = ctx.best;
        return host_hwnd_;
    }

    void follow_host(bool initial = false) {
        if (tray_hidden_ || dragging_window_ || dragging_slider_ != HIT_NONE) return;
        HWND hw = find_music_window();
        if (!hw) return;

        if (IsIconic(hw) || !IsWindowVisible(hw)) {
            if (IsWindowVisible(hwnd_)) {
                was_hidden_ = true;
                ShowWindow(hwnd_, SW_HIDE);
            }
            return;
        }
        if (was_hidden_) {
            was_hidden_ = false;
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        }
        if (!follow_mode_) return;

        RECT r{};
        if (!GetWindowRect(hw, &r)) return;
        if ((r.right - r.left) < 400 || (r.bottom - r.top) < 300) return;

        HMONITOR mon = MonitorFromWindow(hw, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{}; mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);
        RECT wa = mi.rcWork;

        int w = px_w(), h = px_h();
        int pad_r = static_cast<int>(20 * dpi_scale_);
        int pad_b = static_cast<int>(90 * dpi_scale_);
        int x = std::clamp<int>(r.right - w - pad_r, wa.left, wa.right - w);
        int y = std::clamp<int>(r.bottom - h - pad_b, wa.top, wa.bottom - h);

        RECT cur{};
        GetWindowRect(hwnd_, &cur);
        if (initial || cur.left != x || cur.top != y) {
            SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    void resize_keep_bottom() {
        RECT cur{};
        GetWindowRect(hwnd_, &cur);
        int old_bottom = cur.bottom;
        int nw = px_w(), nh = px_h();
        HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{}; mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);
        RECT wa = mi.rcWork;
        int ny = std::clamp<int>(old_bottom - nh, wa.top, wa.bottom - nh);
        int nx = std::clamp<int>(cur.left, wa.left, wa.right - nw);
        SetWindowPos(hwnd_, nullptr, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
        render();
        if (follow_mode_) follow_host();
    }

    // ---------------- Gain & Preset Logic ----------------

    void push_gains() {
        if (mode_ != engine::Mode::SixStem) {
            float gv = (main_mix_ <= 0) ? 1.0f : (1.0f - main_mix_ / 100.0f);
            float ga = (main_mix_ <= 0) ? (1.0f + main_mix_ / 100.0f) : 1.0f;
            engine_.set_2stem_gains(gv, ga);
        } else {
            bool has_solo = false;
            for (bool s : stem_solo_) if (s) has_solo = true;
            std::array<float, 6> g{};
            for (int ui = 0; ui < 6; ++ui) {
                float base = stem_vals_[ui] / 100.0f;
                float val = 0.0f;
                if (has_solo) {
                    val = (stem_solo_[ui] && !stem_muted_[ui]) ? base : 0.0f;
                } else {
                    val = stem_muted_[ui] ? 0.0f : base;
                }
                g[kUiStems[ui].engine_idx] = val;
            }
            engine_.set_6stem_gains(g);
        }
    }

    void set_main_mix(int val) {
        main_mix_ = std::clamp(val, -100, 100);
        int gv = (main_mix_ <= 0) ? 100 : (100 - main_mix_);
        int ga = (main_mix_ <= 0) ? (100 + main_mix_) : 100;
        stem_muted_.fill(false);
        stem_solo_.fill(false);
        for (int ui = 0; ui < 6; ++ui) {
            stem_vals_[ui] = (kUiStems[ui].engine_idx == engine::STEM_VOCALS) ? gv : ga;
        }
        push_gains();
        if (!booting_ && !offline_running_) {
            if (main_mix_ <= -85) status_text_ = L"纯人声";
            else if (main_mix_ >= 85) status_text_ = L"纯伴奏";
            else if (main_mix_ < -10) status_text_ = L"人声增强";
            else if (main_mix_ > 10) status_text_ = L"伴奏增强";
            else status_text_ = L"原唱";
        }
    }

    void apply_preset(int idx) {
        // Order: 0=vocals, 1=piano, 2=guitar, 3=drums, 4=bass, 5=other
        static const int kPresets[5][6] = {
            {100, 100, 100, 100, 100, 100}, // 原唱(重置)
            {  0, 100, 100, 100, 100, 100}, // 纯伴奏
            {100,   0,   0,   0,   0,   0}, // 纯人声
            {100, 100, 100,   0,   0, 100}, // 去鼓贝
            {  0, 105, 105,   0,   0,   0}, // 钢琴吉他
        };
        static const wchar_t* kNames[5] = {L"已重置原唱", L"纯伴奏", L"纯人声", L"去鼓贝", L"钢琴吉他"};
        stem_muted_.fill(false);
        stem_solo_.fill(false);
        for (int i = 0; i < 6; ++i) stem_vals_[i] = kPresets[idx][i];
        if (idx == 0) main_mix_ = 0;
        else if (idx == 1) main_mix_ = 100;
        else if (idx == 2) main_mix_ = -100;
        push_gains();
        if (!booting_ && !offline_running_) status_text_ = kNames[idx];
        render();
    }

    // ---------------- Engine Start / Stop / Hot Mode Switch ----------------

    void toggle_engine() {
        if (offline_running_) {
            offline_cancel_.store(true);
            offline_stage_ = L"正在取消…";
            render();
            return;
        }
        if (booting_) return;
        if (engine_.is_running()) {
            engine_.stop();
            KillTimer(hwnd_, TIMER_METER);
            default_is_cable_ = false;
            meter_level_ = 0.0f;
            silent_sec_ = 0.0;
            dot_color_ = Gdiplus::Color(255, 185, 192, 200);
            status_text_ = L"已停止";
            render();
            return;
        }
        start_engine_async();
    }

    void start_engine_async() {
        booting_ = true;
        default_is_cable_ = false;
        dot_color_ = Gdiplus::Color(255, 240, 173, 78);
        status_text_ = L"加载中…";
        render();

        engine::Mode req_mode = mode_;
        push_gains();
        HWND hw = hwnd_;
        std::thread([this, req_mode, hw]() {
            auto* res = new BootResult();
            res->mode = req_mode;
            std::string err;
            if (engine_.start(req_mode, err)) {
                auto st = engine_.get_stats();
                res->latency = st.latency_sec;
                res->default_is_cable = st.default_is_cable;
                res->out_dev = st.output_device_name;
                PostMessageW(hw, WM_APP_BOOT_OK, 0, reinterpret_cast<LPARAM>(res));
            } else {
                res->err_title = L"启动失败";
                res->err_msg = utf8_to_wide(err);
                PostMessageW(hw, WM_APP_BOOT_FAIL, 0, reinterpret_cast<LPARAM>(res));
            }
        }).detach();
    }

    void toggle_mode() {
        if (booting_ || offline_running_) return;
        auto modes = engine_.available_modes();
        if (modes.size() < 2) return;
        size_t idx = 0;
        for (size_t i = 0; i < modes.size(); ++i) {
            if (modes[i] == mode_) { idx = i; break; }
        }
        engine::Mode next_mode = modes[(idx + 1) % modes.size()];
        bool was_running = engine_.is_running();
        if (was_running) {
            engine_.stop();
            KillTimer(hwnd_, TIMER_METER);
        }

        mode_ = next_mode;
        expanded_ = (mode_ == engine::Mode::SixStem);
        save_state();
        resize_keep_bottom();

        if (was_running) {
            start_engine_async();
        } else {
            status_text_ = L"已切至 " + engine_.mode_display_name(mode_);
            render();
        }
    }

    void toggle_expand() {
        if (mode_ != engine::Mode::SixStem) return;
        expanded_ = !expanded_;
        save_state();
        resize_keep_bottom();
    }

    // ---------------- Built-in Offline Audio File Separation ----------------

    void browse_and_separate_file() {
        if (booting_ || offline_running_) return;
        wchar_t file_buf[MAX_PATH * 2] = {};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hwnd_;
        ofn.lpstrFilter = L"音视频文件 (*.mp3;*.wav;*.flac;*.m4a;*.aac;*.mp4;*.wma)\0*.mp3;*.wav;*.flac;*.m4a;*.aac;*.mp4;*.wma\0所有文件 (*.*)\0*.*\0";
        ofn.lpstrFile = file_buf;
        ofn.nMaxFile = ARRAYSIZE(file_buf);
        ofn.lpstrTitle = L"选择要离线精分导出的音视频文件";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            start_offline_separation(file_buf);
        }
    }

    void start_offline_separation(const std::wstring& path) {
        if (booting_ || offline_running_) return;
        if (!is_supported_audio_ext(path)) {
            MessageBoxW(hwnd_, L"目前离线精分支持 MP3 / WAV / FLAC / M4A / AAC / MP4 / WMA 文件。", L"格式不支持", MB_ICONINFORMATION | MB_OK);
            return;
        }
        if (offline_thread_.joinable()) offline_thread_.join();

        if (engine_.is_running()) {
            engine_.stop();
            KillTimer(hwnd_, TIMER_METER);
        }

        offline_running_ = true;
        offline_cancel_.store(false);
        offline_progress_ = 0.02f;
        offline_stage_ = L"准备精分…";
        dot_color_ = Gdiplus::Color(255, 77, 163, 255);
        status_text_ = L"离线精分中";
        render();

        engine::Mode req_mode = mode_;
        HWND hw = hwnd_;
        offline_thread_ = std::thread([this, path, req_mode, hw]() {
            auto* done = new OfflineDoneMsg();
            std::string err;
            auto cb = [hw](float p, const std::wstring& stg) {
                auto* pm = new OfflineProgMsg{ p, stg };
                PostMessageW(hw, WM_APP_OFFLINE_PROG, 0, reinterpret_cast<LPARAM>(pm));
            };
            done->ok = engine_.separate_audio_file(path, req_mode, offline_cancel_, cb, done->res, err);
            done->cancelled = done->res.cancelled;
            if (!done->ok && !done->cancelled) done->err_msg = utf8_to_wide(err);
            PostMessageW(hw, WM_APP_OFFLINE_DONE, 0, reinterpret_cast<LPARAM>(done));
        });
    }

    // ---------------- Popup Menus ----------------

    void show_app_popup(int screen_x, int screen_y) {
        HMENU menu = CreatePopupMenu();
        UINT flags_auto = MF_STRING | (active_app_exe_.empty() ? MF_CHECKED : MF_UNCHECKED);
        AppendMenuW(menu, flags_auto, CMD_APP_AUTO, L"自动检测（跟随已打开的音乐软件）");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        std::wstring low_act = to_lower_w(active_app_exe_);
        for (size_t i = 0; i < apps_.size(); ++i) {
            UINT fl = MF_STRING | ((!low_act.empty() && to_lower_w(apps_[i].exe) == low_act) ? MF_CHECKED : MF_UNCHECKED);
            AppendMenuW(menu, fl, CMD_APP_ITEM_BASE + i, apps_[i].name.c_str());
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, CMD_APP_REATTACH, L"重新吸附到音乐窗口");
        AppendMenuW(menu, MF_STRING, CMD_APP_CUSTOM, L"＋ 自定义软件（输入进程名）...");

        SetForegroundWindow(hwnd_);
        int cmd = TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD, screen_x, screen_y, hwnd_, nullptr);
        DestroyMenu(menu);

        if (cmd == CMD_APP_AUTO) {
            active_app_exe_.clear();
            host_hwnd_ = nullptr;
            follow_mode_ = true;
            save_state();
            follow_host();
            render();
        } else if (cmd == CMD_APP_REATTACH) {
            host_hwnd_ = nullptr;
            follow_mode_ = true;
            follow_host();
        } else if (cmd == CMD_APP_CUSTOM) {
            std::wstring exe;
            if (show_custom_app_dialog(hwnd_, exe)) {
                if (to_lower_w(exe).size() < 4 || to_lower_w(exe).substr(exe.size() - 4) != L".exe") {
                    exe += L".exe";
                }
                std::wstring low = to_lower_w(exe);
                bool exists = false;
                for (auto& a : apps_) if (to_lower_w(a.exe) == low) exists = true;
                if (!exists) {
                    apps_.push_back({ exe.substr(0, exe.size() - 4), exe });
                    save_music_apps();
                }
                active_app_exe_ = exe;
                host_hwnd_ = nullptr;
                follow_mode_ = true;
                save_state();
                follow_host();
                render();
            }
        } else if (cmd >= CMD_APP_ITEM_BASE && cmd < CMD_APP_ITEM_BASE + static_cast<int>(apps_.size())) {
            active_app_exe_ = apps_[cmd - CMD_APP_ITEM_BASE].exe;
            host_hwnd_ = nullptr;
            follow_mode_ = true;
            save_state();
            follow_host();
            render();
        }
    }

    void show_more_popup(int screen_x, int screen_y, bool from_tray = false) {
        HMENU menu = CreatePopupMenu();

        if (from_tray) {
            AppendMenuW(menu, MF_STRING, CMD_MORE_SHOW, tray_hidden_ ? L"显示悬浮面板" : L"唤醒悬浮面板");
            AppendMenuW(menu, MF_STRING, CMD_MORE_TOGGLE, engine_.is_running() ? L"■ 停止实时分离" : L"▶ 启动实时分离");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, CMD_MORE_VOCAL, L"快捷切：纯人声 (Ctrl+Alt+1)");
            AppendMenuW(menu, MF_STRING, CMD_MORE_ORIG,  L"快捷切：原唱 (Ctrl+Alt+2)");
            AppendMenuW(menu, MF_STRING, CMD_MORE_INST,  L"快捷切：纯伴奏 (Ctrl+Alt+3)");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }

        UINT off_fl = MF_STRING | ((booting_ || offline_running_) ? MF_GRAYED : 0);
        AppendMenuW(menu, off_fl, CMD_MORE_OFFLINE, L"离线精分音频 / MP4 文件...");

        // Output playback device submenu
        std::vector<std::wstring> devs = engine_.list_playback_devices();
        std::wstring pref = engine_.preferred_output_device();
        HMENU dev_sub = CreatePopupMenu();
        AppendMenuW(dev_sub, MF_STRING | (pref.empty() ? MF_CHECKED : MF_UNCHECKED),
                    CMD_DEV_AUTO, L"自动（跟随系统默认耳机/音箱）");
        if (!devs.empty()) AppendMenuW(dev_sub, MF_SEPARATOR, 0, nullptr);
        for (size_t i = 0; i < devs.size(); ++i) {
            UINT fl = MF_STRING | (devs[i] == pref ? MF_CHECKED : MF_UNCHECKED);
            AppendMenuW(dev_sub, fl, CMD_DEV_ITEM_BASE + i, devs[i].c_str());
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(dev_sub), L"指定听音耳机 / 扬声器");

        AppendMenuW(menu, MF_STRING | (hotkeys_enabled_ ? MF_CHECKED : MF_UNCHECKED),
                    CMD_MORE_HOTKEYS, L"全局快捷键 (Ctrl+Alt+S / 1 / 2 / 3)");

        if (!from_tray) {
            AppendMenuW(menu, MF_STRING, CMD_MORE_TRAY, L"隐藏到右下角系统托盘");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, CMD_MORE_EXIT, L"退出伴唱分轨");

        SetForegroundWindow(hwnd_);
        int cmd = TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD, screen_x, screen_y, hwnd_, nullptr);
        DestroyMenu(menu);

        if (cmd == CMD_MORE_SHOW) {
            show_from_tray();
        } else if (cmd == CMD_MORE_TOGGLE) {
            toggle_engine();
        } else if (cmd == CMD_MORE_VOCAL) {
            set_main_mix(-100); render();
        } else if (cmd == CMD_MORE_ORIG) {
            set_main_mix(0); render();
        } else if (cmd == CMD_MORE_INST) {
            set_main_mix(100); render();
        } else if (cmd == CMD_MORE_OFFLINE) {
            browse_and_separate_file();
        } else if (cmd == CMD_MORE_HOTKEYS) {
            hotkeys_enabled_ = !hotkeys_enabled_;
            if (hotkeys_enabled_) register_hotkeys();
            else unregister_hotkeys();
            save_state();
            status_text_ = hotkeys_enabled_ ? L"热键已开启" : L"热键已关闭";
            render();
        } else if (cmd == CMD_MORE_TRAY) {
            hide_to_tray();
        } else if (cmd == CMD_MORE_EXIT) {
            DestroyWindow(hwnd_);
        } else if (cmd == CMD_DEV_AUTO || (cmd >= CMD_DEV_ITEM_BASE && cmd < CMD_DEV_ITEM_BASE + static_cast<int>(devs.size()))) {
            std::wstring new_dev = (cmd == CMD_DEV_AUTO) ? L"" : devs[cmd - CMD_DEV_ITEM_BASE];
            engine_.set_preferred_output_device(new_dev);
            save_state();
            if (engine_.is_running() && !booting_ && !offline_running_) {
                engine_.stop();
                KillTimer(hwnd_, TIMER_METER);
                start_engine_async();
            } else {
                status_text_ = new_dev.empty() ? L"输出: 自动" : L"已指定耳机";
                render();
            }
        }
    }

    // ---------------- Per-Pixel Alpha GDI+ Rendering ----------------

    void render() {
        if (!hwnd_) return;
        const int W = px_w();
        const int H = px_h();

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = W;
        bmi.bmiHeader.biHeight = -H;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        HDC screen_dc = GetDC(nullptr);
        HDC mem_dc = CreateCompatibleDC(screen_dc);
        void* bits = nullptr;
        HBITMAP hbmp = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old_bmp = SelectObject(mem_dc, hbmp);
        std::memset(bits, 0, static_cast<size_t>(W) * H * 4);

        {
            Gdiplus::Graphics g(mem_dc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
            g.ScaleTransform(dpi_scale_, dpi_scale_);

            hits_.clear();
            const float ox = static_cast<float>(SHADOW_PAD);
            const float oy = static_cast<float>(SHADOW_PAD);
            const float cw = static_cast<float>(LOG_W);
            const float ch = static_cast<float>(log_h());

            // Soft layered drop shadow
            for (int i = 4; i >= 1; --i) {
                Gdiplus::SolidBrush sb(Gdiplus::Color(static_cast<BYTE>(14 - i * 2), 18, 24, 38));
                fill_rounded_rect(g, sb, ox - i * 1.1f, oy + i * 1.2f, cw + i * 2.2f, ch + i * 1.6f, 12.0f + i);
            }

            // Main frosted translucent card
            Gdiplus::SolidBrush card_bg(Gdiplus::Color(228, 250, 251, 253));
            fill_rounded_rect(g, card_bg, ox, oy, cw, ch, 12.0f);
            Gdiplus::Pen card_border(Gdiplus::Color(175, 255, 255, 255), 1.2f);
            draw_rounded_rect(g, card_border, ox + 0.6f, oy + 0.6f, cw - 1.2f, ch - 1.2f, 12.0f);

            Gdiplus::FontFamily ff(L"Microsoft YaHei UI");
            Gdiplus::Font f_title(&ff, 12.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::Font f_chip(&ff, 11.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::Font f_chip_b(&ff, 11.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::Font f_small(&ff, 10.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::Font f_tiny(&ff, 9.8f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::Font f_btn(&ff, 12.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

            Gdiplus::StringFormat sf_center;
            sf_center.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf_center.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            Gdiplus::StringFormat sf_left;
            sf_left.SetAlignment(Gdiplus::StringAlignmentNear);
            sf_left.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            Gdiplus::StringFormat sf_right;
            sf_right.SetAlignment(Gdiplus::StringAlignmentFar);
            sf_right.SetLineAlignment(Gdiplus::StringAlignmentCenter);

            // --- 1. Top bar ---
            const float top_y = oy + 12.0f;
            const bool is6 = (mode_ == engine::Mode::SixStem);
            Gdiplus::SolidBrush br_dark(Gdiplus::Color(255, 26, 28, 32));
            Gdiplus::RectF title_rc(ox + 16.0f, top_y, 82.0f, 22.0f);
            g.DrawString(is6 ? L"伴唱 · 6轨" : L"伴唱 · 2轨", -1, &f_title, title_rc, &sf_left, &br_dark);

            float rx = ox + cw - 14.0f;
            auto draw_chip = [&](int id, const std::wstring& text, float w, Gdiplus::Color bg, Gdiplus::Color fg, bool bold = false) {
                rx -= w;
                bool hov = (hover_id_ == id);
                Gdiplus::Color c = hov ? Gdiplus::Color(std::min(255, (int)bg.GetA() + 28), bg.GetR(), bg.GetG(), bg.GetB()) : bg;
                Gdiplus::SolidBrush b(c);
                fill_rounded_rect(g, b, rx, top_y, w, 22.0f, 5.0f);
                Gdiplus::SolidBrush tf(fg);
                Gdiplus::RectF tr(rx, top_y, w, 22.0f);
                g.DrawString(text.c_str(), -1, bold ? &f_chip_b : &f_chip, tr, &sf_center, &tf);
                hits_.push_back({id, rx, top_y, w, 22.0f});
                rx -= 5.0f;
            };

            draw_chip(HIT_CLOSE_BTN, L"✕", 22.0f, Gdiplus::Color(20, 0, 0, 0), Gdiplus::Color(255, 74, 79, 88));
            draw_chip(HIT_MORE_BTN,  L"⋯", 24.0f, Gdiplus::Color(20, 0, 0, 0), Gdiplus::Color(255, 62, 67, 76), true);
            if (is6) {
                draw_chip(HIT_EXPAND_BTN, expanded_ ? L"收起▴" : L"推子▾", 44.0f,
                          Gdiplus::Color(20, 0, 0, 0), Gdiplus::Color(255, 62, 67, 76));
            }
            std::wstring app_lbl = current_app_label();
            if (app_lbl.size() > 4) app_lbl = app_lbl.substr(0, 4);
            float app_w = std::max(40.0f, 14.0f + app_lbl.size() * 11.0f);
            draw_chip(HIT_APP_BTN, app_lbl, app_w, Gdiplus::Color(20, 0, 0, 0), Gdiplus::Color(255, 62, 67, 76));

            std::wstring m_lbl = engine_.mode_display_name(mode_);
            if (mode_ == engine::Mode::SixStem) {
                draw_chip(HIT_MODE_BTN, m_lbl, 56.0f,
                          Gdiplus::Color(38, 255, 106, 61), Gdiplus::Color(255, 200, 70, 28), true);
            } else if (mode_ == engine::Mode::TwoStemHQ) {
                draw_chip(HIT_MODE_BTN, m_lbl, 56.0f,
                          Gdiplus::Color(38, 138, 63, 252), Gdiplus::Color(255, 106, 36, 198), true);
            } else {
                draw_chip(HIT_MODE_BTN, m_lbl, 56.0f,
                          Gdiplus::Color(38, 77, 163, 255), Gdiplus::Color(255, 29, 93, 179), true);
            }

            Gdiplus::SolidBrush dot_br(dot_color_);
            g.FillEllipse(&dot_br, rx - 9.0f, top_y + 7.0f, 8.0f, 8.0f);

            // --- 2. Main Mix Slider ---
            const float sl_x = ox + 20.0f;
            const float sl_w = cw - 40.0f;
            const float sl_y = oy + 52.0f;
            {
                Gdiplus::LinearGradientBrush grad(
                    Gdiplus::PointF(sl_x, sl_y), Gdiplus::PointF(sl_x + sl_w, sl_y),
                    Gdiplus::Color(255, 77, 163, 255), Gdiplus::Color(255, 63, 185, 80));
                Gdiplus::Color colors[3] = {
                    Gdiplus::Color(255, 77, 163, 255),
                    Gdiplus::Color(255, 208, 212, 218),
                    Gdiplus::Color(255, 63, 185, 80),
                };
                Gdiplus::REAL pos[3] = {0.0f, 0.5f, 1.0f};
                grad.SetInterpolationColors(colors, pos, 3);
                fill_rounded_rect(g, grad, sl_x, sl_y, sl_w, 5.0f, 2.5f);

                float frac = (main_mix_ + 100.0f) / 200.0f;
                float hx = sl_x + frac * sl_w;
                Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
                Gdiplus::Pen blue_pen(Gdiplus::Color(255, 77, 163, 255), 2.0f);
                g.FillEllipse(&white, hx - 7.5f, sl_y - 5.0f, 15.0f, 15.0f);
                g.DrawEllipse(&blue_pen, hx - 7.5f, sl_y - 5.0f, 15.0f, 15.0f);
                hits_.push_back({HIT_MAIN_SLIDER, sl_x - 6.0f, sl_y - 8.0f, sl_w + 12.0f, 22.0f});
            }

            Gdiplus::SolidBrush br_muted(Gdiplus::Color(255, 134, 140, 150));
            g.DrawString(L"纯人声", -1, &f_small, Gdiplus::RectF(sl_x, sl_y + 13.0f, 60.0f, 16.0f), &sf_left, &br_muted);
            g.DrawString(L"原唱",   -1, &f_small, Gdiplus::RectF(sl_x + sl_w / 2 - 30.0f, sl_y + 13.0f, 60.0f, 16.0f), &sf_center, &br_muted);
            g.DrawString(L"纯伴奏", -1, &f_small, Gdiplus::RectF(sl_x + sl_w - 60.0f, sl_y + 13.0f, 60.0f, 16.0f), &sf_right, &br_muted);

            // --- 3. Expandable 6-Stem Mixer Box ---
            float bottom_y = oy + 92.0f;
            if (is6 && expanded_) {
                const float bx = ox + 16.0f;
                const float by = oy + 86.0f;
                const float bw = cw - 32.0f;
                const float bh = 266.0f;
                Gdiplus::SolidBrush box_bg(Gdiplus::Color(168, 255, 255, 255));
                fill_rounded_rect(g, box_bg, bx, by, bw, bh, 8.0f);
                Gdiplus::Pen box_bd(Gdiplus::Color(22, 0, 0, 0), 1.0f);
                draw_rounded_rect(g, box_bd, bx, by, bw, bh, 8.0f);

                static const wchar_t* kPreLabels[5] = {L"重置", L"纯伴奏", L"纯人声", L"去鼓贝", L"钢琴吉他"};
                const float pw_btn = (bw - 16.0f - 4 * 5.0f) / 5.0f;
                for (int p = 0; p < 5; ++p) {
                    float px = bx + 8.0f + p * (pw_btn + 5.0f);
                    float py = by + 9.0f;
                    bool hov = (hover_id_ == HIT_PRESET_BASE + p);
                    Gdiplus::SolidBrush pb(Gdiplus::Color(hov ? 55 : 28, 77, 163, 255));
                    fill_rounded_rect(g, pb, px, py, pw_btn, 23.0f, 4.0f);
                    Gdiplus::SolidBrush pt(Gdiplus::Color(255, 42, 104, 184));
                    g.DrawString(kPreLabels[p], -1, &f_small, Gdiplus::RectF(px, py, pw_btn, 23.0f), &sf_center, &pt);
                    hits_.push_back({HIT_PRESET_BASE + p, px, py, pw_btn, 23.0f});
                }

                const float row_start_y = by + 42.0f;
                const float row_step = 36.0f;
                for (int i = 0; i < 6; ++i) {
                    float ry = row_start_y + i * row_step;
                    Gdiplus::SolidBrush slbl(Gdiplus::Color(255, 44, 48, 56));
                    g.DrawString(kUiStems[i].label, -1, &f_chip, Gdiplus::RectF(bx + 10.0f, ry, 34.0f, 22.0f), &sf_left, &slbl);

                    float fx = bx + 48.0f;
                    float fw = bw - 146.0f;
                    float fy = ry + 9.0f;
                    Gdiplus::SolidBrush track_bg(Gdiplus::Color(255, 220, 223, 230));
                    fill_rounded_rect(g, track_bg, fx, fy, fw, 4.0f, 2.0f);

                    float frac = stem_vals_[i] / 200.0f;
                    Gdiplus::SolidBrush fill_br(Gdiplus::Color(255, 77, 163, 255));
                    fill_rounded_rect(g, fill_br, fx, fy, std::max(4.0f, frac * fw), 4.0f, 2.0f);

                    float hx = fx + frac * fw;
                    Gdiplus::SolidBrush wh(Gdiplus::Color(255, 255, 255, 255));
                    Gdiplus::Pen bp(Gdiplus::Color(255, 77, 163, 255), 1.8f);
                    g.FillEllipse(&wh, hx - 6.0f, fy - 4.0f, 12.0f, 12.0f);
                    g.DrawEllipse(&bp, hx - 6.0f, fy - 4.0f, 12.0f, 12.0f);
                    hits_.push_back({HIT_STEM_SLIDER_BASE + i, fx - 4.0f, ry, fw + 8.0f, 22.0f});

                    wchar_t vtxt[16];
                    swprintf(vtxt, 16, L"%d%%", stem_vals_[i]);
                    Gdiplus::SolidBrush vbr(Gdiplus::Color(255, 108, 114, 124));
                    g.DrawString(vtxt, -1, &f_small, Gdiplus::RectF(fx + fw + 6.0f, ry, 36.0f, 22.0f), &sf_right, &vbr);

                    float mx = bx + bw - 54.0f;
                    bool m_on = stem_muted_[i];
                    Gdiplus::SolidBrush mb(m_on ? Gdiplus::Color(255, 255, 106, 61) : Gdiplus::Color(18, 0, 0, 0));
                    fill_rounded_rect(g, mb, mx, ry + 1.0f, 21.0f, 20.0f, 4.0f);
                    Gdiplus::SolidBrush mt(m_on ? Gdiplus::Color(255, 255, 255, 255) : Gdiplus::Color(255, 85, 85, 85));
                    g.DrawString(L"M", -1, &f_chip_b, Gdiplus::RectF(mx, ry + 1.0f, 21.0f, 20.0f), &sf_center, &mt);
                    hits_.push_back({HIT_STEM_MUTE_BASE + i, mx, ry + 1.0f, 21.0f, 20.0f});

                    float sx = bx + bw - 29.0f;
                    bool s_on = stem_solo_[i];
                    Gdiplus::SolidBrush sb(s_on ? Gdiplus::Color(255, 255, 106, 61) : Gdiplus::Color(18, 0, 0, 0));
                    fill_rounded_rect(g, sb, sx, ry + 1.0f, 21.0f, 20.0f, 4.0f);
                    Gdiplus::SolidBrush stxt(s_on ? Gdiplus::Color(255, 255, 255, 255) : Gdiplus::Color(255, 85, 85, 85));
                    g.DrawString(L"S", -1, &f_chip_b, Gdiplus::RectF(sx, ry + 1.0f, 21.0f, 20.0f), &sf_center, &stxt);
                    hits_.push_back({HIT_STEM_SOLO_BASE + i, sx, ry + 1.0f, 21.0f, 20.0f});
                }

                bottom_y = by + bh + 10.0f;
            }

            // --- 4. Bottom Start/Stop button + status ---
            const float btn_x = ox + 16.0f;
            const float btn_w = cw - 124.0f;
            const float btn_h = 30.0f;
            Gdiplus::Color pri_col = offline_running_
                ? Gdiplus::Color(255, 92, 118, 232)
                : (booting_
                    ? Gdiplus::Color(255, 240, 168, 146)
                    : (hover_id_ == HIT_PRIMARY_BTN ? Gdiplus::Color(255, 255, 125, 85) : Gdiplus::Color(255, 255, 106, 61)));
            Gdiplus::SolidBrush pri_br(pri_col);
            fill_rounded_rect(g, pri_br, btn_x, bottom_y, btn_w, btn_h, 6.0f);
            Gdiplus::SolidBrush white_br(Gdiplus::Color(255, 255, 255, 255));
            std::wstring btn_txt = offline_running_
                ? (L"✕ 取消 (" + offline_stage_ + L")")
                : (booting_
                    ? (L"加载 " + engine_.mode_display_name(mode_) + L"…")
                    : (engine_.is_running() ? L"■ 停止" : L"▶ 启动分离"));
            g.DrawString(btn_txt.c_str(), -1, &f_btn, Gdiplus::RectF(btn_x, bottom_y, btn_w, btn_h), &sf_center, &white_br);
            hits_.push_back({HIT_PRIMARY_BTN, btn_x, bottom_y, btn_w, btn_h});

            Gdiplus::SolidBrush st_br(Gdiplus::Color(255, 118, 124, 134));
            g.DrawString(status_text_.c_str(), -1, &f_small,
                         Gdiplus::RectF(btn_x + btn_w + 8.0f, bottom_y, 84.0f, btn_h), &sf_right, &st_br);

            // --- 5. Bottom live input level meter / smart diagnostics / offline progress bar ---
            const float bar_x = ox + 16.0f;
            const float bar_y = bottom_y + btn_h + 7.0f;
            const float bar_w = cw - 32.0f;
            const float bar_h = 16.0f;

            if (offline_running_) {
                Gdiplus::SolidBrush trk(Gdiplus::Color(30, 77, 163, 255));
                fill_rounded_rect(g, trk, bar_x, bar_y + 4.0f, bar_w, 7.0f, 3.5f);
                float pw_fill = std::max(7.0f, bar_w * std::clamp(offline_progress_, 0.0f, 1.0f));
                Gdiplus::LinearGradientBrush pg(
                    Gdiplus::PointF(bar_x, bar_y), Gdiplus::PointF(bar_x + bar_w, bar_y),
                    Gdiplus::Color(255, 77, 163, 255), Gdiplus::Color(255, 148, 85, 252));
                fill_rounded_rect(g, pg, bar_x, bar_y + 4.0f, pw_fill, 7.0f, 3.5f);
            } else if (engine_.is_running()) {
                if (default_is_cable_) {
                    Gdiplus::SolidBrush warn_bg(Gdiplus::Color(28, 229, 83, 75));
                    fill_rounded_rect(g, warn_bg, bar_x, bar_y, bar_w, bar_h, 4.0f);
                    Gdiplus::SolidBrush warn_fg(Gdiplus::Color(255, 200, 52, 46));
                    g.DrawString(L"⚠ 系统默认播放误设为CABLE · 请改回你的耳机", -1, &f_tiny,
                                 Gdiplus::RectF(bar_x + 4.0f, bar_y, bar_w - 8.0f, bar_h), &sf_center, &warn_fg);
                    hits_.push_back({HIT_DIAG_BAR, bar_x, bar_y, bar_w, bar_h});
                } else if (silent_sec_ >= 3.0) {
                    Gdiplus::SolidBrush warn_bg(Gdiplus::Color(28, 240, 155, 45));
                    fill_rounded_rect(g, warn_bg, bar_x, bar_y, bar_w, bar_h, 4.0f);
                    Gdiplus::SolidBrush warn_fg(Gdiplus::Color(255, 185, 102, 12));
                    g.DrawString(L"未收到声音 · 请把音乐软件输出设为 CABLE Input", -1, &f_tiny,
                                 Gdiplus::RectF(bar_x + 4.0f, bar_y, bar_w - 8.0f, bar_h), &sf_center, &warn_fg);
                    hits_.push_back({HIT_DIAG_BAR, bar_x, bar_y, bar_w, bar_h});
                } else {
                    // Live input level meter + active speaker name
                    Gdiplus::SolidBrush lbl_br(Gdiplus::Color(255, 128, 134, 144));
                    g.DrawString(L"输入", -1, &f_tiny, Gdiplus::RectF(bar_x, bar_y, 26.0f, bar_h), &sf_left, &lbl_br);
                    const float mx = bar_x + 28.0f;
                    const float mw = bar_w - 134.0f;
                    Gdiplus::SolidBrush trk(Gdiplus::Color(24, 0, 0, 0));
                    fill_rounded_rect(g, trk, mx, bar_y + 5.0f, mw, 6.0f, 3.0f);
                    if (meter_level_ > 0.01f) {
                        float lw = std::max(6.0f, mw * std::clamp(meter_level_, 0.0f, 1.0f));
                        Gdiplus::LinearGradientBrush mg(
                            Gdiplus::PointF(mx, bar_y), Gdiplus::PointF(mx + mw, bar_y),
                            Gdiplus::Color(255, 63, 185, 80), Gdiplus::Color(255, 77, 163, 255));
                        fill_rounded_rect(g, mg, mx, bar_y + 5.0f, lw, 6.0f, 3.0f);
                    }
                    std::wstring dev_short = active_out_dev_;
                    if (dev_short.size() > 12) dev_short = dev_short.substr(0, 11) + L"…";
                    g.DrawString(dev_short.c_str(), -1, &f_tiny,
                                 Gdiplus::RectF(mx + mw + 6.0f, bar_y, 100.0f, bar_h), &sf_right, &lbl_br);
                }
            } else {
                Gdiplus::SolidBrush hint_br(Gdiplus::Color(255, 148, 154, 164));
                g.DrawString(L"支持拖入 MP3/M4A/WAV/MP4 离线精分 · 点 ⋯ 设置", -1, &f_tiny,
                             Gdiplus::RectF(bar_x, bar_y, bar_w, bar_h), &sf_center, &hint_br);
            }
        }

        POINT pt_src{0, 0};
        SIZE sz_wnd{W, H};
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(hwnd_, screen_dc, nullptr, &sz_wnd, mem_dc, &pt_src, 0, &bf, ULW_ALPHA);

        SelectObject(mem_dc, old_bmp);
        DeleteObject(hbmp);
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, screen_dc);
    }

    // ---------------- Mouse & Window Message Handling ----------------

    int hit_test_logical(float lx, float ly, HitRect* out_rc = nullptr) const {
        for (const auto& hr : hits_) {
            if (hr.contains(lx, ly)) {
                if (out_rc) *out_rc = hr;
                return hr.id;
            }
        }
        return HIT_NONE;
    }

    void update_slider_from_x(int hit_id, float lx) {
        if (hit_id == HIT_MAIN_SLIDER) {
            const float sl_x = static_cast<float>(SHADOW_PAD) + 20.0f;
            const float sl_w = static_cast<float>(LOG_W) - 40.0f;
            float frac = std::clamp((lx - sl_x) / sl_w, 0.0f, 1.0f);
            set_main_mix(static_cast<int>(std::round(frac * 200.0f - 100.0f)));
            render();
        } else if (hit_id >= HIT_STEM_SLIDER_BASE && hit_id < HIT_STEM_SLIDER_BASE + 6) {
            int idx = hit_id - HIT_STEM_SLIDER_BASE;
            const float bx = static_cast<float>(SHADOW_PAD) + 16.0f;
            const float bw = static_cast<float>(LOG_W) - 32.0f;
            const float fx = bx + 48.0f;
            const float fw = bw - 146.0f;
            float frac = std::clamp((lx - fx) / fw, 0.0f, 1.0f);
            stem_vals_[idx] = static_cast<int>(std::round(frac * 200.0f));
            push_gains();
            if (!booting_ && !offline_running_) status_text_ = L"自定义 6 轨";
            render();
        }
    }

    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        PanelApp* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = reinterpret_cast<PanelApp*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        } else {
            self = reinterpret_cast<PanelApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->handle_msg(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT handle_msg(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_APP_WAKEUP:
                show_from_tray();
                return 0;

            case WM_APP_TRAY:
                if (LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_LBUTTONDBLCLK) {
                    show_from_tray();
                } else if (LOWORD(lp) == WM_RBUTTONUP) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    show_more_popup(pt.x, pt.y, true);
                }
                return 0;

            case WM_HOTKEY:
                if (wp == HK_TOGGLE) toggle_engine();
                else if (wp == HK_VOCAL) { set_main_mix(-100); render(); }
                else if (wp == HK_ORIG)  { set_main_mix(0);    render(); }
                else if (wp == HK_INST)  { set_main_mix(100);  render(); }
                return 0;

            case WM_DROPFILES: {
                HDROP hdrop = reinterpret_cast<HDROP>(wp);
                wchar_t path_buf[MAX_PATH * 2] = {};
                if (DragQueryFileW(hdrop, 0, path_buf, ARRAYSIZE(path_buf)) > 0) {
                    start_offline_separation(path_buf);
                }
                DragFinish(hdrop);
                return 0;
            }

            case WM_APP_BOOT_OK: {
                auto* res = reinterpret_cast<BootResult*>(lp);
                booting_ = false;
                default_is_cable_ = res->default_is_cable;
                active_out_dev_ = res->out_dev;
                dot_color_ = default_is_cable_
                    ? Gdiplus::Color(255, 240, 155, 45)
                    : Gdiplus::Color(255, 63, 185, 80);
                wchar_t buf[64];
                std::wstring mtag = engine_.mode_display_name(res->mode);
                swprintf(buf, 64, L"%ls · %.1fs", mtag.c_str(), res->latency);
                status_text_ = buf;
                delete res;
                SetTimer(hwnd_, TIMER_METER, 66, nullptr); // ~15Hz smooth live meter while running
                render();
                return 0;
            }

            case WM_APP_BOOT_FAIL: {
                auto* res = reinterpret_cast<BootResult*>(lp);
                booting_ = false;
                KillTimer(hwnd_, TIMER_METER);
                dot_color_ = Gdiplus::Color(255, 229, 83, 75);
                status_text_ = L"启动失败";
                render();
                MessageBoxW(hwnd_, res->err_msg.c_str(), res->err_title.c_str(), MB_ICONWARNING | MB_OK);
                delete res;
                return 0;
            }

            case WM_APP_OFFLINE_PROG: {
                auto* pm = reinterpret_cast<OfflineProgMsg*>(lp);
                offline_progress_ = pm->progress;
                offline_stage_ = pm->stage;
                delete pm;
                render();
                return 0;
            }

            case WM_APP_OFFLINE_DONE: {
                auto* dm = reinterpret_cast<OfflineDoneMsg*>(lp);
                if (offline_thread_.joinable()) offline_thread_.join();
                offline_running_ = false;
                if (dm->ok) {
                    dot_color_ = Gdiplus::Color(255, 63, 185, 80);
                    status_text_ = L"导出完成";
                    render();
                    wchar_t info[512];
                    swprintf(info, 512,
                             L"离线精分已完成（耗时 %.1f 秒，共生成 %zu 个 WAV 文件）！\n\n输出目录：\n%ls\n\n是否立即打开输出文件夹？",
                             dm->res.elapsed_sec, dm->res.created_files.size(), dm->res.out_dir.c_str());
                    if (MessageBoxW(hwnd_, info, L"离线精分完成", MB_ICONINFORMATION | MB_YESNO) == IDYES) {
                        ShellExecuteW(nullptr, L"open", dm->res.out_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                } else if (dm->cancelled) {
                    dot_color_ = Gdiplus::Color(255, 185, 192, 200);
                    status_text_ = L"已取消";
                    render();
                } else {
                    dot_color_ = Gdiplus::Color(255, 229, 83, 75);
                    status_text_ = L"导出失败";
                    render();
                    MessageBoxW(hwnd_, dm->err_msg.c_str(), L"离线精分失败", MB_ICONWARNING | MB_OK);
                }
                delete dm;
                return 0;
            }

            case WM_TIMER:
                if (wp == TIMER_FOLLOW) {
                    follow_host();
                } else if (wp == TIMER_METER && engine_.is_running()) {
                    float lvl = engine_.get_input_level();
                    double sil = engine_.get_silent_seconds();
                    bool need_redraw = std::fabs(lvl - meter_level_) > 0.015f ||
                                       ((sil >= 3.0) != (silent_sec_ >= 3.0));
                    meter_level_ = lvl;
                    silent_sec_ = sil;
                    if (need_redraw && !tray_hidden_ && IsWindowVisible(hwnd_)) render();
                }
                return 0;

            case WM_RBUTTONUP: {
                POINT pt{};
                GetCursorPos(&pt);
                show_more_popup(pt.x, pt.y, false);
                return 0;
            }

            case WM_LBUTTONDOWN: {
                float lx = static_cast<float>(GET_X_LPARAM(lp)) / dpi_scale_;
                float ly = static_cast<float>(GET_Y_LPARAM(lp)) / dpi_scale_;
                HitRect hr{};
                int id = hit_test_logical(lx, ly, &hr);

                if (id == HIT_CLOSE_BTN) {
                    DestroyWindow(hwnd_);
                    return 0;
                }
                if (id == HIT_PRIMARY_BTN) { toggle_engine(); return 0; }
                if (id == HIT_MODE_BTN)    { toggle_mode();   return 0; }
                if (id == HIT_EXPAND_BTN)  { toggle_expand(); return 0; }
                if (id == HIT_APP_BTN) {
                    POINT pt{ static_cast<LONG>(hr.x * dpi_scale_), static_cast<LONG>((hr.y + hr.h + 2) * dpi_scale_) };
                    ClientToScreen(hwnd_, &pt);
                    show_app_popup(pt.x, pt.y);
                    return 0;
                }
                if (id == HIT_MORE_BTN) {
                    POINT pt{ static_cast<LONG>(hr.x * dpi_scale_), static_cast<LONG>((hr.y + hr.h + 2) * dpi_scale_) };
                    ClientToScreen(hwnd_, &pt);
                    show_more_popup(pt.x, pt.y, false);
                    return 0;
                }
                if (id == HIT_DIAG_BAR) {
                    const wchar_t* tip = default_is_cable_
                        ? L"检测到你的 Windows 系统默认播放设备被设成了 CABLE Input！\n\n正确设置方法：\n1. 把右下角 Windows 喇叭改回你正在戴的耳机/扬声器；\n2. 仅在音乐软件（网易云/QQ/汽水音乐）的设置里把输出改为 CABLE Input。"
                        : L"当前未检测到来自 CABLE Output 的音乐信号。\n\n请确认：\n1. 音乐软件正在播放歌曲；\n2. 音乐软件设置里的音频输出已选为 CABLE Input (VB-Audio Virtual Cable)。";
                    MessageBoxW(hwnd_, tip, L"音频路由诊断提示", MB_ICONINFORMATION | MB_OK);
                    return 0;
                }
                if (id >= HIT_PRESET_BASE && id < HIT_PRESET_BASE + 5) {
                    apply_preset(id - HIT_PRESET_BASE);
                    return 0;
                }
                if (id >= HIT_STEM_MUTE_BASE && id < HIT_STEM_MUTE_BASE + 6) {
                    int idx = id - HIT_STEM_MUTE_BASE;
                    stem_muted_[idx] = !stem_muted_[idx];
                    push_gains();
                    if (!booting_ && !offline_running_) status_text_ = L"自定义 6 轨";
                    render();
                    return 0;
                }
                if (id >= HIT_STEM_SOLO_BASE && id < HIT_STEM_SOLO_BASE + 6) {
                    int idx = id - HIT_STEM_SOLO_BASE;
                    stem_solo_[idx] = !stem_solo_[idx];
                    if (stem_solo_[idx]) stem_muted_[idx] = false;
                    push_gains();
                    bool any_s = false;
                    for (bool s : stem_solo_) if (s) any_s = true;
                    if (!booting_ && !offline_running_) status_text_ = any_s ? L"独奏模式" : L"自定义 6 轨";
                    render();
                    return 0;
                }
                if (id == HIT_MAIN_SLIDER || (id >= HIT_STEM_SLIDER_BASE && id < HIT_STEM_SLIDER_BASE + 6)) {
                    dragging_slider_ = id;
                    SetCapture(hwnd_);
                    update_slider_from_x(id, lx);
                    return 0;
                }

                // Drag card background
                dragging_window_ = true;
                follow_mode_ = false;
                POINT cur{};
                GetCursorPos(&cur);
                RECT wr{};
                GetWindowRect(hwnd_, &wr);
                drag_off_x_ = cur.x - wr.left;
                drag_off_y_ = cur.y - wr.top;
                SetCapture(hwnd_);
                return 0;
            }

            case WM_MOUSEMOVE: {
                if (dragging_window_) {
                    POINT cur{};
                    GetCursorPos(&cur);
                    SetWindowPos(hwnd_, nullptr, cur.x - drag_off_x_, cur.y - drag_off_y_,
                                 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                    return 0;
                }
                float lx = static_cast<float>(GET_X_LPARAM(lp)) / dpi_scale_;
                float ly = static_cast<float>(GET_Y_LPARAM(lp)) / dpi_scale_;
                if (dragging_slider_ != HIT_NONE) {
                    update_slider_from_x(dragging_slider_, lx);
                    return 0;
                }
                int id = hit_test_logical(lx, ly);
                if (id != hover_id_) {
                    hover_id_ = id;
                    SetCursor(LoadCursorW(nullptr, id != HIT_NONE ? IDC_HAND : IDC_ARROW));
                    render();
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                return 0;
            }

            case WM_MOUSELEAVE:
                if (hover_id_ != HIT_NONE) {
                    hover_id_ = HIT_NONE;
                    render();
                }
                return 0;

            case WM_LBUTTONUP:
                if (dragging_window_ || dragging_slider_ != HIT_NONE) {
                    dragging_window_ = false;
                    dragging_slider_ = HIT_NONE;
                    ReleaseCapture();
                }
                return 0;

            case WM_DESTROY:
                KillTimer(hwnd_, TIMER_FOLLOW);
                KillTimer(hwnd_, TIMER_METER);
                offline_cancel_.store(true);
                if (offline_thread_.joinable()) offline_thread_.join();
                unregister_hotkeys();
                remove_tray_icon();
                engine_.stop();
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

    HINSTANCE hinst_ = nullptr;
    std::wstring base_dir_;
    engine::StemEngine engine_;
    HWND hwnd_ = nullptr;
    HWND host_hwnd_ = nullptr;
    float dpi_scale_ = 1.0f;

    engine::Mode mode_ = engine::Mode::TwoStemFast;
    bool expanded_ = false;
    bool booting_ = false;
    bool follow_mode_ = true;
    bool was_hidden_ = false;
    bool tray_hidden_ = false;
    bool tray_added_ = false;
    bool hotkeys_enabled_ = true;
    bool hotkeys_registered_ = false;

    bool default_is_cable_ = false;
    float meter_level_ = 0.0f;
    double silent_sec_ = 0.0;
    std::wstring active_out_dev_;

    bool offline_running_ = false;
    std::atomic<bool> offline_cancel_{false};
    float offline_progress_ = 0.0f;
    std::wstring offline_stage_;
    std::thread offline_thread_;

    int main_mix_ = 0;
    std::array<int, 6> stem_vals_;
    std::array<bool, 6> stem_muted_;
    std::array<bool, 6> stem_solo_;

    std::vector<MusicApp> apps_;
    std::wstring active_app_exe_;

    Gdiplus::Color dot_color_{255, 185, 192, 200};
    std::wstring status_text_ = L"未启动";

    std::vector<HitRect> hits_;
    int hover_id_ = HIT_NONE;
    int dragging_slider_ = HIT_NONE;
    bool dragging_window_ = false;
    int drag_off_x_ = 0;
    int drag_off_y_ = 0;
};

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(kWndClass, nullptr);
        if (existing) {
            PostMessageW(existing, WM_APP_WAKEUP, 0, 0);
        }
        CloseHandle(hMutex);
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetCurrentProcessExplicitAppUserModelID(L"CompanionPanel.Stem6.Native.2026");

    Gdiplus::GdiplusStartupInput gdip_in;
    ULONG_PTR gdip_tok = 0;
    Gdiplus::GdiplusStartup(&gdip_tok, &gdip_in, nullptr);

    {
        PanelApp app(get_exe_dir());
        if (!app.create_window(hInst)) {
            Gdiplus::GdiplusShutdown(gdip_tok);
            if (hMutex) CloseHandle(hMutex);
            return 1;
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    Gdiplus::GdiplusShutdown(gdip_tok);
    if (hMutex) CloseHandle(hMutex);
    ExitProcess(0);
}
