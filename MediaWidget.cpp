#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <initguid.h>
#include <knownfolders.h>
#include <propkey.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <wincodec.h>

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wf = winrt::Windows::Foundation;
namespace wmc = winrt::Windows::Media::Control;
namespace wss = winrt::Windows::Storage::Streams;

namespace {

constexpr wchar_t kWndClass[] = L"MediaDesktopSquareCardWnd";
constexpr wchar_t kRunRegPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"MediaWidget";
constexpr UINT_PTR kTimerAnim = 1;
constexpr UINT kMsgMediaUpdate = WM_APP + 1;
constexpr UINT kMsgReattach = WM_APP + 2;
constexpr int kMinSize = 100;
constexpr int kMaxSize = 600;
constexpr int kResizeBorder = 10;

enum MenuCmd : UINT {
    kCmdOpenPlayer = 1001,
    kCmdShowBorder = 1002,
    kCmdHideWhenIdle = 1003,
    kCmdLock = 1004,
    kCmdAutoStart = 1005,
    kCmdExit = 1006,
    kCmdSizeSmall = 1101,
    kCmdSizeMed = 1102,
    kCmdSizeLarge = 1103,
    kCmdSizeXL = 1104,
};

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

struct MediaSnapshot {
    bool hasSession = false;
    std::wstring appId;
    std::wstring title;
    std::wstring artist;
    bool isPlaying = false;
    double positionSec = 0.0;
    double durationSec = 0.0;
    std::chrono::steady_clock::time_point capturedAt{};
    std::vector<uint8_t> thumbBytes;
    uint64_t thumbVersion = 0;
};

struct WidgetState {
    HWND hwnd = nullptr;
    int x = 100;
    int y = 100;
    int size = 180;
    bool locked = false;
    bool showBorder = false;
    bool hideWhenIdle = false;

    bool dragging = false;
    bool movedDuringPress = false;
    int pressBtn = -1;
    int hoverBtn = -1;
    bool isHovered = false;
    bool trackingMouse = false;
    POINT dragStartScreen{};
    POINT dragStartWnd{};

    float controlsAlpha = 1.0f;
    bool timerRunning = false;

    IWICBitmap* artBitmap = nullptr;
    UINT artW = 0;
    UINT artH = 0;
    uint64_t loadedThumbVersion = 0;
    bool hasArt = false;

    ~WidgetState() { SafeRelease(artBitmap); }
};

HINSTANCE g_hInst = nullptr;
HWND g_desktopOwner = nullptr;
UINT g_msgTaskbarCreated = 0;
HWINEVENTHOOK g_fgHook = nullptr;
bool g_reattaching = false;

IWICImagingFactory* g_wicFactory = nullptr;
ID2D1Factory* g_d2dFactory = nullptr;

std::wstring g_iniPath;
std::wstring g_exePath;
WidgetState g_card;

std::mutex g_mediaMtx;
MediaSnapshot g_mediaState;
uint64_t g_thumbCounter = 1;
std::wstring g_lastTrackKey;
std::wstring g_lastAimpTrackKey;
double g_aimpDurationSec = 0.0;
double g_aimpElapsedSec = 0.0;
auto g_lastMediaPoll = std::chrono::steady_clock::now();
std::atomic<int> g_pendingAction{0};  // 1=play/pause, 2=next, 3=prev
std::atomic<bool> g_unloading{false};
std::thread g_mediaThread;
HANDLE g_mediaStopEvent = nullptr;
HANDLE g_mediaActionEvent = nullptr;

using FnAllowDarkModeForWindow = BOOL(WINAPI*)(HWND, BOOL);
using FnSetPreferredAppMode = int(WINAPI*)(int);
using FnFlushMenuThemes = void(WINAPI*)();
using FnSetWindowTheme = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);

FnAllowDarkModeForWindow g_allowDarkWnd = nullptr;
FnSetWindowTheme g_setWindowTheme = nullptr;

void InitDarkMenus() {
    HMODULE ux = LoadLibraryW(L"uxtheme.dll");
    if (!ux) return;
    g_allowDarkWnd = reinterpret_cast<FnAllowDarkModeForWindow>(
        reinterpret_cast<void*>(GetProcAddress(ux, MAKEINTRESOURCEA(133))));
    g_setWindowTheme = reinterpret_cast<FnSetWindowTheme>(
        reinterpret_cast<void*>(GetProcAddress(ux, "SetWindowTheme")));
    if (auto setMode = reinterpret_cast<FnSetPreferredAppMode>(
            reinterpret_cast<void*>(GetProcAddress(ux, MAKEINTRESOURCEA(135))))) {
        setMode(2);
    }
    if (auto flush = reinterpret_cast<FnFlushMenuThemes>(
            reinterpret_cast<void*>(GetProcAddress(ux, MAKEINTRESOURCEA(136))))) {
        flush();
    }
}

std::wstring GetExeDirPath() {
    WCHAR buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    g_exePath.assign(buf, n);
    PathRemoveFileSpecW(buf);
    return buf;
}

HWND FindDesktopOwnerWindow() {
    HWND progman = FindWindowW(L"Progman", L"Program Manager");
    if (!progman) progman = FindWindowW(L"Progman", nullptr);
    if (progman && FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr)) {
        return progman;
    }
    HWND worker = nullptr;
    while ((worker = FindWindowExW(nullptr, worker, L"WorkerW", nullptr)) != nullptr) {
        if (FindWindowExW(worker, nullptr, L"SHELLDLL_DefView", nullptr)) {
            return worker;
        }
    }
    return progman;
}

bool IsDesktopWindow(HWND hwnd) {
    if (!hwnd) return false;
    WCHAR cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) <= 0) return false;
    return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0;
}

bool IsAutoStartEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0, size = 0;
    bool exists = (RegQueryValueExW(hKey, kRunValueName, nullptr, &type, nullptr, &size) == ERROR_SUCCESS);
    RegCloseKey(hKey);
    return exists;
}

void SetAutoStartEnabled(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_WRITE, &hKey) != ERROR_SUCCESS) {
        return;
    }
    if (enable && !g_exePath.empty()) {
        std::wstring quoted = L"\"" + g_exePath + L"\"";
        RegSetValueExW(hKey, kRunValueName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(quoted.c_str()),
                       static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(hKey, kRunValueName);
    }
    RegCloseKey(hKey);
}

void SaveConfig() {
    if (g_iniPath.empty()) return;
    WritePrivateProfileStringW(L"Widget", L"X", std::to_wstring(g_card.x).c_str(), g_iniPath.c_str());
    WritePrivateProfileStringW(L"Widget", L"Y", std::to_wstring(g_card.y).c_str(), g_iniPath.c_str());
    WritePrivateProfileStringW(L"Widget", L"Size", std::to_wstring(g_card.size).c_str(), g_iniPath.c_str());
    WritePrivateProfileStringW(L"Widget", L"Locked", g_card.locked ? L"1" : L"0", g_iniPath.c_str());
    WritePrivateProfileStringW(L"Widget", L"ShowBorder", g_card.showBorder ? L"1" : L"0", g_iniPath.c_str());
    WritePrivateProfileStringW(L"Widget", L"HideWhenIdle", g_card.hideWhenIdle ? L"1" : L"0", g_iniPath.c_str());
}

void TrimProcessMemory() {
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

// ---------------------------------------------------------------------------
// Player focus & SMTC / AIMP background worker
// ---------------------------------------------------------------------------
bool IsAimpApp(std::wstring const& appId) {
    return appId.find(L"AIMP") != std::wstring::npos ||
           appId.find(L"aimp") != std::wstring::npos;
}

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() && _wcsnicmp(a.data(), b.data(), a.size()) == 0;
}

bool LaunchShellNoUi(LPCWSTR target) {
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = target;
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

bool FocusProcessByExeName(std::wstring const& exeName) {
    if (exeName.empty()) return false;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;

    std::vector<DWORD> pids;
    std::wstring exePath;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (EqualsIgnoreCase(pe.szExeFile, exeName)) {
                pids.push_back(pe.th32ProcessID);
                if (exePath.empty()) {
                    if (HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                        WCHAR pathBuf[MAX_PATH];
                        DWORD pathLen = MAX_PATH;
                        if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &pathLen)) {
                            exePath.assign(pathBuf, pathLen);
                        }
                        CloseHandle(hProc);
                    }
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    if (pids.empty()) return false;

    struct EnumCtx {
        std::vector<DWORD> const* pids;
        HWND found = nullptr;
        DWORD foundPid = 0;
    } ctx{&pids};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr ||
                (GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) {
                return TRUE;
            }
            RECT rc{};
            if (!IsIconic(hwnd) &&
                (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 50 || (rc.bottom - rc.top) < 50)) {
                return TRUE;
            }
            DWORD wpid = 0;
            GetWindowThreadProcessId(hwnd, &wpid);
            if (std::find(c->pids->begin(), c->pids->end(), wpid) != c->pids->end()) {
                c->found = hwnd;
                c->foundPid = wpid;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (ctx.found) {
        AllowSetForegroundWindow(ctx.foundPid);
        if (IsIconic(ctx.found)) ShowWindow(ctx.found, SW_RESTORE);
        SetForegroundWindow(ctx.found);
        if (GetForegroundWindow() != ctx.found) SwitchToThisWindow(ctx.found, TRUE);
        return true;
    }

    return !exePath.empty() && LaunchShellNoUi(exePath.c_str());
}

bool ActivateUwpAppId(std::wstring const& appId) {
    winrt::com_ptr<IApplicationActivationManager> aam;
    HRESULT hr = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER,
                                  IID_PPV_ARGS(aam.put()));
    if (SUCCEEDED(hr) && aam) {
        DWORD pid = 0;
        if (SUCCEEDED(aam->ActivateApplication(appId.c_str(), nullptr, AO_NONE, &pid))) {
            return true;
        }
    }
    return false;
}

void FocusPlayerByAppId(std::wstring const& appId) {
    if (appId.empty()) return;

    if (appId.find(L'!') != std::wstring::npos && ActivateUwpAppId(appId)) {
        return;
    }

    size_t slash = appId.find_last_of(L"\\/");
    std::wstring candidate = (slash != std::wstring::npos) ? appId.substr(slash + 1) : appId;
    if (FocusProcessByExeName(candidate)) return;
    if (candidate.find(L'.') == std::wstring::npos &&
        FocusProcessByExeName(candidate + L".exe")) {
        return;
    }

    winrt::com_ptr<IShellItem2> item;
    std::wstring parseName = L"shell:AppsFolder\\" + appId;
    if (SUCCEEDED(SHCreateItemFromParsingName(parseName.c_str(), nullptr, IID_PPV_ARGS(item.put()))) && item) {
        PWSTR rawTarget = nullptr;
        if (SUCCEEDED(item->GetString(PKEY_Link_TargetParsingPath, &rawTarget)) && rawTarget) {
            std::wstring target(rawTarget);
            CoTaskMemFree(rawTarget);
            size_t tSlash = target.find_last_of(L"\\/");
            std::wstring targetExe = (tSlash != std::wstring::npos) ? target.substr(tSlash + 1) : target;
            if (FocusProcessByExeName(targetExe) || LaunchShellNoUi(target.c_str())) {
                return;
            }
        }
        if (LaunchShellNoUi(parseName.c_str())) return;
    }

    if (ActivateUwpAppId(appId)) return;
    if (IsAimpApp(appId)) {
        LaunchShellNoUi(L"C:\\Program Files\\AIMP\\AIMP.exe");
    } else if (appId.find(L"Spotify") != std::wstring::npos ||
               appId.find(L"spotify") != std::wstring::npos) {
        LaunchShellNoUi(L"spotify:");
    }
}

double ResolveAimpDurationFromPlaylist(std::wstring const& title) {
    if (title.empty()) return 210.0;
    try {
        PWSTR appDataPath = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appDataPath))) {
            std::filesystem::path plsDir = std::filesystem::path(appDataPath) / L"AIMP" / L"PLS";
            CoTaskMemFree(appDataPath);

            if (std::filesystem::exists(plsDir)) {
                std::vector<std::filesystem::directory_entry> files;
                for (auto const& entry : std::filesystem::directory_iterator(plsDir)) {
                    if (entry.is_regular_file() && entry.path().extension() == L".aimppl4") {
                        files.push_back(entry);
                    }
                }
                std::sort(files.begin(), files.end(), [](auto const& a, auto const& b) {
                    return a.last_write_time() > b.last_write_time();
                });

                std::string utf8Title;
                int len = WideCharToMultiByte(CP_UTF8, 0, title.c_str(), -1, nullptr, 0, nullptr, nullptr);
                if (len > 1) {
                    utf8Title.resize(len - 1);
                    WideCharToMultiByte(CP_UTF8, 0, title.c_str(), -1, utf8Title.data(), len, nullptr, nullptr);
                }

                auto icontains = [](std::string const& hay, std::string const& needle) {
                    if (needle.empty()) return false;
                    auto it = std::search(
                        hay.begin(), hay.end(), needle.begin(), needle.end(),
                        [](unsigned char a, unsigned char b) {
                            return std::tolower(a) == std::tolower(b);
                        });
                    return it != hay.end();
                };

                size_t maxFiles = std::min<size_t>(files.size(), 8);
                for (size_t i = 0; i < maxFiles; ++i) {
                    std::ifstream in(files[i].path());
                    std::string line;
                    while (std::getline(in, line)) {
                        if (!utf8Title.empty() && icontains(line, utf8Title)) {
                            size_t pos = 0;
                            int fieldIdx = 0;
                            while (fieldIdx < 15) {
                                size_t next = line.find('|', pos);
                                if (next == std::string::npos) {
                                    pos = std::string::npos;
                                    break;
                                }
                                pos = next + 1;
                                fieldIdx++;
                            }
                            if (pos != std::string::npos) {
                                size_t end = line.find('|', pos);
                                std::string durStr = line.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                                try {
                                    long long durMs = std::stoll(durStr);
                                    if (durMs > 1000) return durMs / 1000.0;
                                } catch (...) {}
                            }
                        }
                    }
                }
            }
        }
    } catch (...) {}

    return 210.0;
}

void QueryAimpLiveProgress(
    bool isAimp,
    std::wstring const& title,
    std::wstring const& artist,
    bool playing,
    double dt,
    double& outPosSec,
    double& outDurSec) {
    double mmfDurSec = 0.0;
    if (isAimp) {
        if (HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, L"AIMP2_RemoteInfo")) {
            if (const auto* hdr = static_cast<const uint32_t*>(
                    MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(uint32_t) * 8))) {
                if (hdr[0] >= 20 && hdr[1] != 0 && hdr[4] > 0) {
                    mmfDurSec = static_cast<double>(hdr[4]) / 1000.0;
                }
                UnmapViewOfFile(hdr);
            }
            CloseHandle(hMap);
        }
    }

    std::wstring aimpKey = title + L"|" + artist;
    if (aimpKey != g_lastAimpTrackKey) {
        g_lastAimpTrackKey = aimpKey;
        g_aimpElapsedSec = 0.0;
        g_aimpDurationSec = !isAimp ? 0.0
                                    : ((mmfDurSec > 0.0) ? mmfDurSec : ResolveAimpDurationFromPlaylist(title));
    } else if (mmfDurSec > 0.0) {
        g_aimpDurationSec = mmfDurSec;
    }

    bool gotLivePos = false;
    if (isAimp) {
        HWND aimpWnd = FindWindowW(L"AIMP2_RemoteInfo", nullptr);
        if (!aimpWnd) aimpWnd = FindWindowExW(HWND_MESSAGE, nullptr, L"AIMP2_RemoteInfo", nullptr);
        if (aimpWnd) {
            DWORD_PTR posMs = 0;
            constexpr UINT WM_AIMP_PROPERTY = WM_USER + 0x77;
            constexpr WPARAM AIMP_RA_PROPERTY_PLAYER_POSITION_GET = 0x20;
            if (SendMessageTimeoutW(aimpWnd, WM_AIMP_PROPERTY, AIMP_RA_PROPERTY_PLAYER_POSITION_GET,
                                    0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 100, &posMs)) {
                g_aimpElapsedSec = static_cast<double>(posMs) / 1000.0;
                gotLivePos = true;
            }
        }
    }

    if (!gotLivePos && playing && dt > 0.0 && dt < 2.0) {
        g_aimpElapsedSec += dt;
    }

    outDurSec = g_aimpDurationSec;
    outPosSec = (outDurSec > 0.0) ? std::clamp(g_aimpElapsedSec, 0.0, outDurSec) : g_aimpElapsedSec;
}

wmc::GlobalSystemMediaTransportControlsSession PickActiveSession(
    wmc::GlobalSystemMediaTransportControlsSessionManager const& mgr,
    std::wstring const& preferredAppId) {
    try {
        auto sessions = mgr.GetSessions();
        for (auto const& s : sessions) {
            auto info = s.GetPlaybackInfo();
            if (info && info.PlaybackStatus() ==
                            wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing) {
                return s;
            }
        }
        if (!preferredAppId.empty()) {
            for (auto const& s : sessions) {
                if (std::wstring_view(s.SourceAppUserModelId()) == preferredAppId) {
                    return s;
                }
            }
        }
        return mgr.GetCurrentSession();
    } catch (...) {
        return nullptr;
    }
}

std::vector<uint8_t> ReadThumbnailBytes(wss::IRandomAccessStreamReference const& thumbRef) {
    std::vector<uint8_t> bytes;
    if (!thumbRef) return bytes;
    try {
        auto stream = thumbRef.OpenReadAsync().get();
        if (!stream) return bytes;
        stream.Seek(0);
        constexpr uint64_t kMaxThumbBytes = 32ULL * 1024 * 1024;
        uint64_t size = stream.Size();
        if (size == 0 || size > kMaxThumbBytes) size = kMaxThumbBytes;
        bytes.reserve(static_cast<size_t>(std::min<uint64_t>(size, 16ULL * 1024 * 1024)));

        wss::Buffer buf(65536);
        while (bytes.size() < size) {
            auto readBuf = stream.ReadAsync(buf, 65536, wss::InputStreamOptions::Partial).get();
            uint32_t actual = readBuf.Length();
            if (actual == 0) break;
            size_t oldSize = bytes.size();
            bytes.resize(oldSize + actual);
            std::memcpy(bytes.data() + oldSize, readBuf.data(), actual);
        }
    } catch (...) {}
    return bytes;
}

void MediaWorkerProc() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    wmc::GlobalSystemMediaTransportControlsSessionManager mgr{nullptr};
    try {
        mgr = wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
    } catch (...) {}

    std::wstring preferredAppId;
    constexpr int kThumbRecheckDelaysMs[3] = {450, 750, 1300};  // 450ms, 1.2s, 2.5s
    int thumbRecheckStep = 3;
    auto thumbRecheckAt = std::chrono::steady_clock::now();
    HANDLE waitHandles[2] = {g_mediaStopEvent, g_mediaActionEvent};

    while (!g_unloading) {
        if (mgr) {
            try {
                auto session = PickActiveSession(mgr, preferredAppId);

                int act = g_pendingAction.exchange(0);
                if (act != 0 && session) {
                    try {
                        auto info = session.GetPlaybackInfo();
                        bool playing = info && info.PlaybackStatus() ==
                                                   wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                        if (act == 1) {
                            bool ok = false;
                            if (info && info.Controls() && info.Controls().IsPlayPauseToggleEnabled()) {
                                ok = session.TryTogglePlayPauseAsync().get();
                            }
                            if (!ok) {
                                if (playing) session.TryPauseAsync().get();
                                else session.TryPlayAsync().get();
                            }
                        } else if (act == 2) {
                            g_aimpElapsedSec = 0.0;
                            session.TrySkipNextAsync().get();
                        } else if (act == 3) {
                            g_aimpElapsedSec = 0.0;
                            session.TrySkipPreviousAsync().get();
                        }
                    } catch (...) {}
                }

                auto now = std::chrono::steady_clock::now();
                double dt = std::chrono::duration<double>(now - g_lastMediaPoll).count();
                g_lastMediaPoll = now;

                bool notifyUi = false;
                if (session) {
                    preferredAppId = session.SourceAppUserModelId().c_str();
                    auto info = session.GetPlaybackInfo();
                    bool playing = info && info.PlaybackStatus() ==
                                               wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;

                    auto props = session.TryGetMediaPropertiesAsync().get();
                    std::wstring title = props ? std::wstring(props.Title()) : L"";
                    std::wstring artist = props ? std::wstring(props.Artist()) : L"";
                    std::wstring trackKey = preferredAppId + L"|" + title + L"|" + artist;

                    bool trackChanged = (trackKey != g_lastTrackKey);
                    if (trackChanged) {
                        g_lastTrackKey = trackKey;
                        thumbRecheckStep = 0;
                        thumbRecheckAt = now + std::chrono::milliseconds(kThumbRecheckDelaysMs[0]);
                    }
                    bool needThumb = trackChanged;
                    if (!needThumb && thumbRecheckStep < 3 && now >= thumbRecheckAt) {
                        needThumb = true;
                        thumbRecheckStep++;
                        if (thumbRecheckStep < 3) {
                            thumbRecheckAt = now + std::chrono::milliseconds(kThumbRecheckDelaysMs[thumbRecheckStep]);
                        }
                    }
                    if (!needThumb) {
                        std::lock_guard<std::mutex> lk(g_mediaMtx);
                        needThumb = g_mediaState.thumbBytes.empty();
                    }
                    std::vector<uint8_t> newThumb;
                    bool thumbUpdated = false;
                    if (needThumb && props && props.Thumbnail()) {
                        newThumb = ReadThumbnailBytes(props.Thumbnail());
                        if (trackChanged) {
                            thumbUpdated = true;
                        } else if (!newThumb.empty()) {
                            std::lock_guard<std::mutex> lk(g_mediaMtx);
                            thumbUpdated = (newThumb != g_mediaState.thumbBytes);
                            if (thumbUpdated) thumbRecheckStep = 3;
                        }
                    } else if (trackChanged) {
                        thumbUpdated = true;
                    }

                    bool isAimp = IsAimpApp(preferredAppId);
                    bool hasNativeTimeline = false;
                    double posSec = 0.0;
                    double durSec = 0.0;

                    auto tl = session.GetTimelineProperties();
                    if (!isAimp && tl) {
                        double startS = std::chrono::duration<double>(tl.StartTime()).count();
                        double endS = std::chrono::duration<double>(tl.EndTime()).count();
                        double durS = endS - startS;
                        if (durS > 1.0) {
                            hasNativeTimeline = true;
                            durSec = durS;
                            posSec = std::chrono::duration<double>(tl.Position()).count() - startS;
                            if (playing) {
                                auto lastUpd = tl.LastUpdatedTime();
                                auto age = wf::TimeSpan{wf::DateTime::clock::now().time_since_epoch()} -
                                           wf::TimeSpan{lastUpd.time_since_epoch()};
                                double elapsedS = std::chrono::duration<double>(age).count();
                                if (elapsedS > 0.0) posSec += elapsedS;
                            }
                            posSec = std::clamp(posSec, 0.0, durSec);
                        }
                    }

                    if (!hasNativeTimeline) {
                        QueryAimpLiveProgress(isAimp, title, artist, playing, dt, posSec, durSec);
                    }

                    {
                        std::lock_guard<std::mutex> lk(g_mediaMtx);
                        g_mediaState.hasSession = true;
                        g_mediaState.appId = preferredAppId;
                        g_mediaState.title = std::move(title);
                        g_mediaState.artist = std::move(artist);
                        g_mediaState.isPlaying = playing;
                        g_mediaState.positionSec = posSec;
                        g_mediaState.durationSec = durSec;
                        g_mediaState.capturedAt = now;
                        if (thumbUpdated) {
                            g_mediaState.thumbBytes = std::move(newThumb);
                            g_mediaState.thumbBytes.shrink_to_fit();
                            g_mediaState.thumbVersion = ++g_thumbCounter;
                        }
                    }
                    notifyUi = true;
                } else {
                    std::lock_guard<std::mutex> lk(g_mediaMtx);
                    if (g_mediaState.hasSession) {
                        g_mediaState = MediaSnapshot{};
                        g_mediaState.thumbVersion = ++g_thumbCounter;
                        g_lastTrackKey.clear();
                        g_lastAimpTrackKey.clear();
                        notifyUi = true;
                    }
                }
                if (notifyUi && g_card.hwnd) {
                    PostMessageW(g_card.hwnd, kMsgMediaUpdate, 0, 0);
                }
            } catch (...) {}
        }

        DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 250);
        if (waitRes == WAIT_OBJECT_0) break;
    }

    mgr = nullptr;
    winrt::uninit_apartment();
}

// ---------------------------------------------------------------------------
// Direct2D 1:1 square UI rendering & hover fade
// ---------------------------------------------------------------------------
struct ControlLayout {
    float cx[3]{};
    float cy{};
    float r[3]{};
};

ControlLayout GetControlLayout(int size) {
    float fs = static_cast<float>(size);
    float scale = std::clamp(fs / 180.0f, 0.72f, 1.85f);
    float mid = fs * 0.5f;
    float gap = 42.0f * scale;
    ControlLayout l{};
    l.cy = mid;
    l.cx[0] = mid - gap;
    l.cx[1] = mid;
    l.cx[2] = mid + gap;
    l.r[0] = 14.0f * scale;
    l.r[1] = 20.0f * scale;
    l.r[2] = 14.0f * scale;
    return l;
}

int HitTestControlButton(POINT ptClient) {
    if (g_card.controlsAlpha < 0.25f) return -1;
    ControlLayout l = GetControlLayout(g_card.size);
    for (int i = 0; i < 3; ++i) {
        float dx = static_cast<float>(ptClient.x) - l.cx[i];
        float dy = static_cast<float>(ptClient.y) - l.cy;
        if (dx * dx + dy * dy <= l.r[i] * l.r[i]) return i;
    }
    return -1;
}

void DecodeThumbnailToBitmap(std::vector<uint8_t> const& bytes) {
    SafeRelease(g_card.artBitmap);
    g_card.artW = 0;
    g_card.artH = 0;
    g_card.hasArt = false;

    if (bytes.empty() || !g_wicFactory) return;

    IStream* memStream = SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size()));
    if (!memStream) return;

    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    IWICBitmapScaler* scaler = nullptr;

    HRESULT hr = g_wicFactory->CreateDecoderFromStream(
        memStream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
    if (SUCCEEDED(hr) && decoder) {
        hr = decoder->GetFrame(0, &frame);
    }
    if (SUCCEEDED(hr) && frame) {
        UINT ow = 0, oh = 0;
        frame->GetSize(&ow, &oh);
        IWICBitmapSource* src = frame;

        constexpr UINT kMaxArtDim = 720;  // 1:1 desktop cards max 600px; cap RAM while keeping retina clarity
        if (ow > kMaxArtDim || oh > kMaxArtDim) {
            UINT tw = ow, th = oh;
            if (ow >= oh) {
                tw = kMaxArtDim;
                th = std::max<UINT>(1, static_cast<UINT>(static_cast<double>(oh) * kMaxArtDim / ow));
            } else {
                th = kMaxArtDim;
                tw = std::max<UINT>(1, static_cast<UINT>(static_cast<double>(ow) * kMaxArtDim / oh));
            }
            if (SUCCEEDED(g_wicFactory->CreateBitmapScaler(&scaler)) &&
                SUCCEEDED(scaler->Initialize(frame, tw, th, WICBitmapInterpolationModeFant))) {
                src = scaler;
            }
        }

        if (SUCCEEDED(g_wicFactory->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA,
                                       WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeCustom))) {
            if (SUCCEEDED(g_wicFactory->CreateBitmapFromSource(
                    conv, WICBitmapCacheOnLoad, &g_card.artBitmap)) &&
                g_card.artBitmap) {
                g_card.artBitmap->GetSize(&g_card.artW, &g_card.artH);
                g_card.hasArt = (g_card.artW > 0 && g_card.artH > 0);
            }
        }
    }

    SafeRelease(conv);
    SafeRelease(scaler);
    SafeRelease(frame);
    SafeRelease(decoder);
    memStream->Release();
    TrimProcessMemory();
}

void DrawFilledPoly(ID2D1DCRenderTarget* rt, ID2D1Brush* brush,
                    std::initializer_list<D2D1_POINT_2F> pts) {
    if (!g_d2dFactory || pts.size() < 3) return;
    ID2D1PathGeometry* geo = nullptr;
    if (FAILED(g_d2dFactory->CreatePathGeometry(&geo)) || !geo) return;
    ID2D1GeometrySink* sink = nullptr;
    if (SUCCEEDED(geo->Open(&sink)) && sink) {
        auto it = pts.begin();
        sink->BeginFigure(*it, D2D1_FIGURE_BEGIN_FILLED);
        for (++it; it != pts.end(); ++it) {
            sink->AddLine(*it);
        }
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        sink->Release();
        rt->FillGeometry(geo, brush);
    }
    geo->Release();
}

void DrawProgressArc(ID2D1DCRenderTarget* rt, ID2D1Brush* brush,
                     float cx, float cy, float r, float strokeW, double progress) {
    if (!g_d2dFactory || progress <= 0.002) return;
    double clamped = std::clamp(progress, 0.0, 0.9985);
    double angleDeg = clamped * 360.0;
    double rad = (angleDeg - 90.0) * (3.14159265358979323846 / 180.0);
    D2D1_POINT_2F startPt{cx, cy - r};
    D2D1_POINT_2F endPt{
        cx + r * static_cast<float>(std::cos(rad)),
        cy + r * static_cast<float>(std::sin(rad)),
    };

    ID2D1PathGeometry* geo = nullptr;
    if (FAILED(g_d2dFactory->CreatePathGeometry(&geo)) || !geo) return;
    ID2D1GeometrySink* sink = nullptr;
    if (SUCCEEDED(geo->Open(&sink)) && sink) {
        sink->BeginFigure(startPt, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment(
            endPt, D2D1::SizeF(r, r), 0.0f,
            D2D1_SWEEP_DIRECTION_CLOCKWISE,
            angleDeg > 180.0 ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        sink->Release();

        ID2D1StrokeStyle* strokeStyle = nullptr;
        D2D1_STROKE_STYLE_PROPERTIES ssp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND);
        g_d2dFactory->CreateStrokeStyle(&ssp, nullptr, 0, &strokeStyle);
        rt->DrawGeometry(geo, brush, strokeW, strokeStyle);
        SafeRelease(strokeStyle);
    }
    geo->Release();
}

void UpdateAnimTimer(bool isPlaying, double durationSec) {
    if (!g_card.hwnd) return;
    bool shouldShow = g_card.isHovered || !g_card.hasArt;
    float targetAlpha = shouldShow ? 1.0f : 0.0f;
    bool fading = std::fabs(g_card.controlsAlpha - targetAlpha) > 0.01f;

    if (fading) {
        SetTimer(g_card.hwnd, kTimerAnim, 16, nullptr);
        g_card.timerRunning = true;
    } else if (isPlaying && durationSec > 0.5 && g_card.controlsAlpha > 0.02f) {
        SetTimer(g_card.hwnd, kTimerAnim, 100, nullptr);
        g_card.timerRunning = true;
    } else if (g_card.timerRunning) {
        KillTimer(g_card.hwnd, kTimerAnim);
        g_card.timerRunning = false;
    }
}

void RenderCard(bool checkMediaThumb = true) {
    if (!g_card.hwnd || !g_d2dFactory || g_card.size < 1) return;

    MediaSnapshot snap;
    {
        std::lock_guard<std::mutex> lk(g_mediaMtx);
        snap.hasSession = g_mediaState.hasSession;
        snap.appId = g_mediaState.appId;
        snap.title = g_mediaState.title;
        snap.artist = g_mediaState.artist;
        snap.isPlaying = g_mediaState.isPlaying;
        snap.positionSec = g_mediaState.positionSec;
        snap.durationSec = g_mediaState.durationSec;
        snap.capturedAt = g_mediaState.capturedAt;
        if (checkMediaThumb && g_mediaState.thumbVersion != g_card.loadedThumbVersion) {
            g_card.loadedThumbVersion = g_mediaState.thumbVersion;
            snap.thumbBytes = g_mediaState.thumbBytes;
            checkMediaThumb = true;
        } else {
            checkMediaThumb = false;
        }
    }

    if (checkMediaThumb) {
        DecodeThumbnailToBitmap(snap.thumbBytes);
    }

    if (g_card.hideWhenIdle && !snap.hasSession) {
        if (IsWindowVisible(g_card.hwnd)) ShowWindow(g_card.hwnd, SW_HIDE);
        UpdateAnimTimer(false, 0.0);
        return;
    }
    if (!IsWindowVisible(g_card.hwnd)) {
        ShowWindow(g_card.hwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(g_card.hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    double progress = 0.0;
    if (snap.hasSession && snap.durationSec > 0.5) {
        double pos = snap.positionSec;
        if (snap.isPlaying) {
            double dtSinceSnap =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - snap.capturedAt).count();
            if (dtSinceSnap > 0.0 && dtSinceSnap < 2.0) pos += dtSinceSnap;
        }
        progress = pos / snap.durationSec;
    }

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = g_card.size;
    bmi.bmiHeader.biHeight = -g_card.size;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib) {
        HGDIOBJ oldBmp = SelectObject(memDc, dib);

        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        ID2D1DCRenderTarget* rt = nullptr;
        if (SUCCEEDED(g_d2dFactory->CreateDCRenderTarget(&props, &rt)) && rt) {
            RECT rc{0, 0, g_card.size, g_card.size};
            if (SUCCEEDED(rt->BindDC(memDc, &rc))) {
                rt->BeginDraw();
                rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                rt->Clear(D2D1::ColorF(0, 0.0f));

                float fs = static_cast<float>(g_card.size);
                float radius = std::clamp(fs * 0.14f, 14.0f, 36.0f);
                D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, fs, fs), radius, radius);

                // 1. Base dark frosted card (#2A2A2E) + album art aspect-fill cover
                ID2D1SolidColorBrush* baseBrush = nullptr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(
                        D2D1::ColorF(42.0f / 255.0f, 42.0f / 255.0f, 46.0f / 255.0f, 1.0f), &baseBrush))) {
                    rt->FillRoundedRectangle(rrect, baseBrush);
                    baseBrush->Release();
                }

                if (g_card.hasArt && g_card.artBitmap) {
                    ID2D1Bitmap* d2dBmp = nullptr;
                    if (SUCCEEDED(rt->CreateBitmapFromWicBitmap(g_card.artBitmap, nullptr, &d2dBmp)) && d2dBmp) {
                        float scaleX = fs / static_cast<float>(g_card.artW);
                        float scaleY = fs / static_cast<float>(g_card.artH);
                        float scale = std::max(scaleX, scaleY);
                        float drawW = static_cast<float>(g_card.artW) * scale;
                        float drawH = static_cast<float>(g_card.artH) * scale;
                        float offX = (fs - drawW) * 0.5f;
                        float offY = (fs - drawH) * 0.5f;

                        ID2D1BitmapBrush* artBrush = nullptr;
                        D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
                            D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                        D2D1_BRUSH_PROPERTIES bp = D2D1::BrushProperties(
                            1.0f,
                            D2D1::Matrix3x2F::Scale(scale, scale) *
                                D2D1::Matrix3x2F::Translation(offX, offY));
                        if (SUCCEEDED(rt->CreateBitmapBrush(d2dBmp, bbp, bp, &artBrush)) && artBrush) {
                            rt->FillRoundedRectangle(rrect, artBrush);
                            artBrush->Release();
                        }
                        d2dBmp->Release();
                    }
                }

                // 2. Optional 1px border (disabled by default)
                if (g_card.showBorder) {
                    ID2D1SolidColorBrush* borderBrush = nullptr;
                    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &borderBrush))) {
                        D2D1_ROUNDED_RECT inset = D2D1::RoundedRect(
                            D2D1::RectF(0.5f, 0.5f, fs - 0.5f, fs - 0.5f), radius - 0.5f, radius - 0.5f);
                        rt->DrawRoundedRectangle(inset, borderBrush, 1.0f);
                        borderBrush->Release();
                    }
                }

                // 3. Centered 3 buttons + circular progress ring (with hover fade)
                float alpha = g_card.controlsAlpha;
                if (alpha > 0.01f) {
                    ControlLayout l = GetControlLayout(g_card.size);
                    float scale = std::clamp(fs / 180.0f, 0.72f, 1.85f);

                    ID2D1SolidColorBrush* whiteBrush = nullptr;
                    ID2D1SolidColorBrush* ringTrackBrush = nullptr;
                    rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, alpha), &whiteBrush);
                    rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * alpha), &ringTrackBrush);

                    for (int i = 0; i < 3; ++i) {
                        float bgOpacity = ((g_card.hoverBtn == i) ? 0.55f : 0.36f) * alpha;
                        ID2D1SolidColorBrush* btnBg = nullptr;
                        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, bgOpacity), &btnBg))) {
                            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(l.cx[i], l.cy), l.r[i], l.r[i]), btnBg);
                            btnBg->Release();
                        }
                    }

                    if (ringTrackBrush && whiteBrush) {
                        float ringR = l.r[1] - 1.5f * scale;
                        float strokeW = 2.5f * scale;
                        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(l.cx[1], l.cy), ringR, ringR),
                                        ringTrackBrush, strokeW);
                        DrawProgressArc(rt, whiteBrush, l.cx[1], l.cy, ringR, strokeW, progress);

                        // Prev icon (|<)
                        float pw = 9.0f * scale;
                        float ph = 10.0f * scale;
                        float px = l.cx[0] - pw * 0.5f;
                        float py = l.cy - ph * 0.5f;
                        float barW = 2.0f * scale;
                        rt->FillRectangle(D2D1::RectF(px, py, px + barW, py + ph), whiteBrush);
                        DrawFilledPoly(rt, whiteBrush, {
                            {px + pw, py},
                            {px + barW, l.cy},
                            {px + pw, py + ph},
                        });

                        // Play or Pause icon
                        if (snap.isPlaying) {
                            float bw = 2.6f * scale;
                            float bh = 11.0f * scale;
                            float gapBars = 3.2f * scale;
                            float totalW = bw * 2.0f + gapBars;
                            float sx = l.cx[1] - totalW * 0.5f;
                            float sy = l.cy - bh * 0.5f;
                            rt->FillRectangle(D2D1::RectF(sx, sy, sx + bw, sy + bh), whiteBrush);
                            rt->FillRectangle(D2D1::RectF(sx + bw + gapBars, sy, sx + totalW, sy + bh), whiteBrush);
                        } else {
                            float iw = 9.5f * scale;
                            float ih = 12.0f * scale;
                            float ix = l.cx[1] - iw * 0.38f;
                            float iy = l.cy - ih * 0.5f;
                            DrawFilledPoly(rt, whiteBrush, {
                                {ix, iy},
                                {ix + iw, l.cy},
                                {ix, iy + ih},
                            });
                        }

                        // Next icon (>|)
                        float nx = l.cx[2] - pw * 0.5f;
                        float ny = l.cy - ph * 0.5f;
                        DrawFilledPoly(rt, whiteBrush, {
                            {nx, ny},
                            {nx + pw - barW, l.cy},
                            {nx, ny + ph},
                        });
                        rt->FillRectangle(D2D1::RectF(nx + pw - barW, ny, nx + pw, ny + ph), whiteBrush);
                    }

                    SafeRelease(ringTrackBrush);
                    SafeRelease(whiteBrush);
                }

                rt->EndDraw();
            }
            rt->Release();
        }

        POINT ptDst{g_card.x, g_card.y};
        SIZE sz{g_card.size, g_card.size};
        POINT ptSrc{0, 0};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(g_card.hwnd, screenDc, &ptDst, &sz, memDc, &ptSrc, 0, &bf, ULW_ALPHA);

        SelectObject(memDc, oldBmp);
        DeleteObject(dib);
    }

    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    UpdateAnimTimer(snap.isPlaying, snap.durationSec);
}

void ResizeCard(int newSize) {
    g_card.size = std::clamp(newSize, kMinSize, kMaxSize);
    SetWindowPos(g_card.hwnd, HWND_BOTTOM, g_card.x, g_card.y, g_card.size, g_card.size, SWP_NOACTIVATE);
    RenderCard(false);
    SaveConfig();
}

void ShowCardMenu(int screenX, int screenY) {
    std::wstring trackLabel;
    std::wstring appId;
    {
        std::lock_guard<std::mutex> lk(g_mediaMtx);
        appId = g_mediaState.appId;
        trackLabel = g_mediaState.title;
        if (!g_mediaState.artist.empty()) {
            if (!trackLabel.empty()) trackLabel += L" • ";
            trackLabel += g_mediaState.artist;
        }
    }
    if (trackLabel.empty()) trackLabel = L"Sin reproducción";
    if (trackLabel.size() > 42) trackLabel = trackLabel.substr(0, 41) + L"…";

    MENUINFO mi{};
    mi.cbSize = sizeof(mi);
    mi.fMask = MIM_STYLE | MIM_APPLYTOSUBMENUS;
    mi.dwStyle = MNS_NOCHECK;

    HMENU sizeMenu = CreatePopupMenu();
    SetMenuInfo(sizeMenu, &mi);
    AppendMenuW(sizeMenu, MF_STRING, kCmdSizeSmall, L"Chico (140 x 140)");
    AppendMenuW(sizeMenu, MF_STRING, kCmdSizeMed, L"Mediano (180 x 180)");
    AppendMenuW(sizeMenu, MF_STRING, kCmdSizeLarge, L"Grande (240 x 240)");
    AppendMenuW(sizeMenu, MF_STRING, kCmdSizeXL, L"Extra grande (320 x 320)");

    HMENU menu = CreatePopupMenu();
    SetMenuInfo(menu, &mi);
    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, trackLabel.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdOpenPlayer, L"Abrir reproductor");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(sizeMenu), L"Tamaño (1:1)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdShowBorder,
                g_card.showBorder ? L"\u2713 Mostrar borde" : L"Mostrar borde");
    AppendMenuW(menu, MF_STRING, kCmdHideWhenIdle,
                g_card.hideWhenIdle ? L"\u2713 Ocultar si no hay reproducción" : L"Ocultar si no hay reproducción");
    AppendMenuW(menu, MF_STRING, kCmdLock,
                g_card.locked ? L"\u2713 Bloquear posición y tamaño" : L"Bloquear posición y tamaño");
    AppendMenuW(menu, MF_STRING, kCmdAutoStart,
                IsAutoStartEnabled() ? L"\u2713 Iniciar con Windows" : L"Iniciar con Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, L"Cerrar");

    SetForegroundWindow(g_card.hwnd);
    UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenX, screenY, g_card.hwnd, nullptr);
    DestroyMenu(menu);

    SetWindowPos(g_card.hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    switch (cmd) {
        case kCmdOpenPlayer:
            FocusPlayerByAppId(appId);
            break;
        case kCmdSizeSmall: ResizeCard(140); break;
        case kCmdSizeMed: ResizeCard(180); break;
        case kCmdSizeLarge: ResizeCard(240); break;
        case kCmdSizeXL: ResizeCard(320); break;
        case kCmdShowBorder:
            g_card.showBorder = !g_card.showBorder;
            RenderCard(false);
            SaveConfig();
            break;
        case kCmdHideWhenIdle:
            g_card.hideWhenIdle = !g_card.hideWhenIdle;
            RenderCard(false);
            SaveConfig();
            break;
        case kCmdLock:
            g_card.locked = !g_card.locked;
            SaveConfig();
            break;
        case kCmdAutoStart:
            SetAutoStartEnabled(!IsAutoStartEnabled());
            break;
        case kCmdExit:
            PostQuitMessage(0);
            break;
        default:
            break;
    }
}

HWND CreateCardHwnd() {
    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kWndClass, L"", WS_POPUP | WS_VISIBLE,
        g_card.x, g_card.y, g_card.size, g_card.size,
        g_desktopOwner, nullptr, g_hInst, nullptr);
    if (!hwnd) return nullptr;

    if (g_allowDarkWnd) g_allowDarkWnd(hwnd, TRUE);
    if (g_setWindowTheme) g_setWindowTheme(hwnd, L"DarkMode_Explorer", nullptr);
    return hwnd;
}

void ReattachToDesktopIfNeeded(bool forceZOrder) {
    if (g_reattaching || !g_card.hwnd) return;
    g_reattaching = true;

    HWND currentOwner = FindDesktopOwnerWindow();
    bool ownerLost = (g_desktopOwner && !IsWindow(g_desktopOwner));
    bool ownerChanged = currentOwner && (currentOwner != g_desktopOwner);
    if (ownerLost || ownerChanged) {
        g_desktopOwner = currentOwner;
        HWND oldHwnd = g_card.hwnd;
        KillTimer(oldHwnd, kTimerAnim);
        g_card.timerRunning = false;

        HWND newHwnd = CreateCardHwnd();
        if (newHwnd) {
            g_card.hwnd = newHwnd;
            RenderCard(false);
            SetWindowPos(newHwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            DestroyWindow(oldHwnd);
        }
    } else if (forceZOrder && IsWindowVisible(g_card.hwnd)) {
        SetWindowPos(g_card.hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    g_reattaching = false;
}

void CALLBACK ForegroundWinEventProc(
    HWINEVENTHOOK, DWORD, HWND hwnd, LONG idObject, LONG, DWORD, DWORD) {
    if (idObject != OBJID_WINDOW) return;
    if ((g_desktopOwner && !IsWindow(g_desktopOwner)) || !g_desktopOwner || IsDesktopWindow(hwnd)) {
        ReattachToDesktopIfNeeded(IsDesktopWindow(hwnd));
    }
}

LRESULT CALLBACK CardWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_WINDOWPOSCHANGING: {
            auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
            if (!(wp->flags & SWP_NOZORDER)) {
                wp->hwndInsertAfter = HWND_BOTTOM;
            }
            return 0;
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize = {kMinSize, kMinSize};
            mmi->ptMaxTrackSize = {kMaxSize, kMaxSize};
            return 0;
        }

        case WM_NCHITTEST: {
            if (g_card.locked) return HTCLIENT;
            RECT rc{};
            GetWindowRect(hwnd, &rc);
            int x = GET_X_LPARAM(lParam);
            int y = GET_Y_LPARAM(lParam);
            bool left = (x - rc.left) < kResizeBorder;
            bool right = (rc.right - x) < kResizeBorder;
            bool top = (y - rc.top) < kResizeBorder;
            bool bottom = (rc.bottom - y) < kResizeBorder;

            if (top && left) return HTTOPLEFT;
            if (top && right) return HTTOPRIGHT;
            if (bottom && left) return HTBOTTOMLEFT;
            if (bottom && right) return HTBOTTOMRIGHT;
            if (left) return HTLEFT;
            if (right) return HTRIGHT;
            if (top) return HTTOP;
            if (bottom) return HTBOTTOM;
            return HTCLIENT;
        }

        case WM_SIZING: {
            auto* r = reinterpret_cast<RECT*>(lParam);
            int w = r->right - r->left;
            int h = r->bottom - r->top;
            int side = (wParam == WMSZ_LEFT || wParam == WMSZ_RIGHT) ? w
                     : (wParam == WMSZ_TOP || wParam == WMSZ_BOTTOM) ? h
                     : std::max(w, h);
            side = std::clamp(side, kMinSize, kMaxSize);

            if (wParam == WMSZ_LEFT || wParam == WMSZ_TOPLEFT || wParam == WMSZ_BOTTOMLEFT) {
                r->left = r->right - side;
            } else {
                r->right = r->left + side;
            }
            if (wParam == WMSZ_TOP || wParam == WMSZ_TOPLEFT || wParam == WMSZ_TOPRIGHT) {
                r->top = r->bottom - side;
            } else {
                r->bottom = r->top + side;
            }
            return TRUE;
        }

        case WM_WINDOWPOSCHANGED: {
            auto const* wp = reinterpret_cast<WINDOWPOS const*>(lParam);
            if (!(wp->flags & SWP_NOMOVE)) {
                g_card.x = wp->x;
                g_card.y = wp->y;
            }
            if (!(wp->flags & SWP_NOSIZE)) {
                int newSide = std::clamp(std::max(wp->cx, wp->cy), kMinSize, kMaxSize);
                if (newSide != g_card.size) {
                    g_card.size = newSide;
                    RenderCard(false);
                }
            }
            return 0;
        }

        case WM_EXITSIZEMOVE: {
            RECT rc{};
            GetWindowRect(hwnd, &rc);
            g_card.x = rc.left;
            g_card.y = rc.top;
            g_card.size = std::clamp<int>(rc.right - rc.left, kMinSize, kMaxSize);
            RenderCard(false);
            SaveConfig();
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!g_card.trackingMouse) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                g_card.trackingMouse = true;
            }
            if (!g_card.isHovered) {
                g_card.isHovered = true;
                RenderCard(false);
            }

            POINT ptClient{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            int hb = g_card.dragging ? -1 : HitTestControlButton(ptClient);
            if (hb != g_card.hoverBtn) {
                g_card.hoverBtn = hb;
                RenderCard(false);
            }

            if (g_card.dragging && g_card.pressBtn < 0 && !g_card.locked && (wParam & MK_LBUTTON)) {
                POINT cur{};
                GetCursorPos(&cur);
                int dx = cur.x - g_card.dragStartScreen.x;
                int dy = cur.y - g_card.dragStartScreen.y;
                if (std::abs(dx) > 4 || std::abs(dy) > 4) {
                    g_card.movedDuringPress = true;
                }
                if (g_card.movedDuringPress) {
                    g_card.x = g_card.dragStartWnd.x + dx;
                    g_card.y = g_card.dragStartWnd.y + dy;
                    SetWindowPos(hwnd, HWND_BOTTOM, g_card.x, g_card.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                }
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            g_card.trackingMouse = false;
            g_card.isHovered = false;
            g_card.hoverBtn = -1;
            RenderCard(false);
            return 0;

        case WM_LBUTTONDOWN: {
            POINT ptClient{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            g_card.pressBtn = HitTestControlButton(ptClient);
            g_card.movedDuringPress = false;
            g_card.dragging = !g_card.locked || g_card.pressBtn >= 0;
            GetCursorPos(&g_card.dragStartScreen);
            g_card.dragStartWnd = {g_card.x, g_card.y};
            if (g_card.dragging) SetCapture(hwnd);
            return 0;
        }

        case WM_CAPTURECHANGED:
            g_card.dragging = false;
            g_card.pressBtn = -1;
            g_card.movedDuringPress = false;
            return 0;

        case WM_LBUTTONUP: {
            if (g_card.dragging) {
                g_card.dragging = false;
                ReleaseCapture();
                if (g_card.movedDuringPress) {
                    SaveConfig();
                } else if (g_card.pressBtn >= 0) {
                    POINT ptClient{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    if (HitTestControlButton(ptClient) == g_card.pressBtn) {
                        int act = (g_card.pressBtn == 0) ? 3
                                : (g_card.pressBtn == 1) ? 1
                                                         : 2;
                        g_pendingAction.store(act);
                        if (g_mediaActionEvent) SetEvent(g_mediaActionEvent);
                    }
                }
                g_card.pressBtn = -1;
                g_card.movedDuringPress = false;
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            POINT ptClient{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            int btn = HitTestControlButton(ptClient);
            if (btn >= 0) {
                g_card.pressBtn = btn;
                g_card.movedDuringPress = false;
                g_card.dragging = true;
                SetCapture(hwnd);
            } else {
                std::wstring appId;
                {
                    std::lock_guard<std::mutex> lk(g_mediaMtx);
                    appId = g_mediaState.appId;
                }
                FocusPlayerByAppId(appId);
            }
            return 0;
        }

        case WM_RBUTTONUP: {
            POINT pt{};
            GetCursorPos(&pt);
            ShowCardMenu(pt.x, pt.y);
            return 0;
        }

        case WM_TIMER:
            if (wParam == kTimerAnim) {
                bool shouldShow = g_card.isHovered || !g_card.hasArt;
                float targetAlpha = shouldShow ? 1.0f : 0.0f;
                if (g_card.controlsAlpha < targetAlpha) {
                    g_card.controlsAlpha = std::min(targetAlpha, g_card.controlsAlpha + 0.12f);
                } else if (g_card.controlsAlpha > targetAlpha) {
                    g_card.controlsAlpha = std::max(targetAlpha, g_card.controlsAlpha - 0.09f);
                }
                RenderCard(false);
            }
            return 0;

        case kMsgMediaUpdate:
            RenderCard(true);
            return 0;

        case kMsgReattach:
            ReattachToDesktopIfNeeded(true);
            return 0;

        default:
            if (g_msgTaskbarCreated && msg == g_msgTaskbarCreated) {
                PostMessageW(hwnd, kMsgReattach, 0, 0);
                return 0;
            }
            break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void LoadConfigAndCreate() {
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int defX = std::max(40, sw - 240);
    g_card.x = GetPrivateProfileIntW(L"Widget", L"X", defX, g_iniPath.c_str());
    g_card.y = GetPrivateProfileIntW(L"Widget", L"Y", 60, g_iniPath.c_str());
    g_card.size = std::clamp<int>(GetPrivateProfileIntW(L"Widget", L"Size", 180, g_iniPath.c_str()),
                                  kMinSize, kMaxSize);
    g_card.locked = GetPrivateProfileIntW(L"Widget", L"Locked", 0, g_iniPath.c_str()) != 0;
    g_card.showBorder = GetPrivateProfileIntW(L"Widget", L"ShowBorder", 0, g_iniPath.c_str()) != 0;
    g_card.hideWhenIdle = GetPrivateProfileIntW(L"Widget", L"HideWhenIdle", 0, g_iniPath.c_str()) != 0;

    g_desktopOwner = FindDesktopOwnerWindow();
    g_card.hwnd = CreateCardHwnd();
    if (g_card.hwnd) {
        RenderCard(true);
        SetWindowPos(g_card.hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    SaveConfig();
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    HANDLE singleInst = CreateMutexW(nullptr, FALSE, L"Local\\MediaWidgetSingleInstance");
    if (singleInst && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(singleInst);
        return 0;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_hInst = hInst;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    InitDarkMenus();

    g_iniPath = GetExeDirPath() + L"\\MediaWidget.ini";
    if (IsAutoStartEnabled()) SetAutoStartEnabled(true);

    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&g_wicFactory));
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2dFactory);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = CardWndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);

    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_fgHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                               nullptr, ForegroundWinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);

    LoadConfigAndCreate();

    g_mediaStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_mediaActionEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_mediaThread = std::thread(MediaWorkerProc);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_unloading = true;
    if (g_mediaStopEvent) SetEvent(g_mediaStopEvent);
    if (g_mediaThread.joinable()) g_mediaThread.join();
    if (g_mediaStopEvent) { CloseHandle(g_mediaStopEvent); g_mediaStopEvent = nullptr; }
    if (g_mediaActionEvent) { CloseHandle(g_mediaActionEvent); g_mediaActionEvent = nullptr; }

    if (g_fgHook) {
        UnhookWinEvent(g_fgHook);
        g_fgHook = nullptr;
    }

    SaveConfig();
    if (g_card.hwnd) DestroyWindow(g_card.hwnd);

    SafeRelease(g_d2dFactory);
    SafeRelease(g_wicFactory);
    CoUninitialize();
    if (singleInst) CloseHandle(singleInst);
    return 0;
}
