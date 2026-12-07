// ChatDesk - client de bureau minimal (Win32 + WebView2)
// Principe : fenetre native + WebView2 (runtime Edge deja present dans Windows).
// Aucun moteur embarque -> executable de quelques centaines de Ko.
//
// Fonctions : tray, raccourci global, toujours au premier plan, zoom, session
// persistante par site, user-agent configurable, instance unique.

#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <commdlg.h>
#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <wctype.h>

#include "WebView2.h"
#include "WebView2GUIDs.h"  // specialisations __uuidof pour MinGW

// ------------------------------------------------------------------ constantes
static const wchar_t* kWndClass  = L"ChatDeskMainWindow";
static const wchar_t* kMutexName = L"ChatDesk.SingleInstance.v1";
static const UINT     WM_TRAY    = WM_APP + 1;
static const UINT     WM_PROMPT_PERMISSION = WM_APP + 2;  // permission differee
static const UINT     WM_PROMPT_DOWNLOAD   = WM_APP + 3;  // telechargement
static const UINT     kTrayId    = 1;
static const int      kHotkeyId  = 1;
static const int      kHotkeySuspendId = 2;
static const UINT     kHotkeyMods = MOD_CONTROL | MOD_ALT;
static const UINT     kHotkeyKey  = 'C';
static const UINT     kHotkeySuspendKey = 'S';
static const UINT_PTR kTimerSaveState = 1;
static const UINT_PTR kTimerReload    = 2;
static const UINT_PTR kTimerInit      = 3;

enum MenuId {
    kMenuToggle = 1,
    kMenuOnTop,
    kMenuReload,
    kMenuBrowser,
    kMenuZoomIn,
    kMenuZoomOut,
    kMenuZoomReset,
    kMenuQuit,
    kMenuSettings,
    kMenuSuspend,
    kMenuAdblock,
    kMenuProfileBase = 1000,
};

enum SettingsId {
    kSetUrl = 100,
    kSetTitle,
    kSetProfile,
    kSetZoom,
    kSetCloseTray,
    kSetOnTop,
    kSetMic,
    kSetCam,
    kSetNotif,
    kSetPrompt,
    kSetAdblock,
    kSetApply,
    kSetCancel,
    kSetOpenConfig,
    kSetOpenLogs,
};

struct SettingsControls {
    HWND url = nullptr;
    HWND title = nullptr;
    HWND profile = nullptr;
    HWND zoom = nullptr;
    HWND closeTray = nullptr;
    HWND onTop = nullptr;
    HWND mic = nullptr;
    HWND cam = nullptr;
    HWND notif = nullptr;
    HWND prompt = nullptr;
    HWND adblock = nullptr;
};

// ------------------------------------------------------------------ etat
struct Settings {
    std::wstring url    = L"https://chatgpt.com/";
    std::wstring title  = L"ChatDesk";
    std::wstring userAgent;   // resolu au demarrage (vide = defaut WebView2)
    std::wstring profile;     // vide = un dossier par site

    bool allowMic   = true;   // micro (mode vocal), pour le site configure
    bool allowCam   = true;   // camera
    bool allowNotif = true;   // notifications du site -> toast Windows
    bool permissionPrompt = true;  // demander confirmation pour micro/camera
    bool adblock    = true;   // bloquer les domaines publicitaires connus
    bool suspended  = false;  // page gelee, WebView masquee

    bool   closeToTray = true;
    bool   alwaysOnTop = false;
    double zoom        = 1.0;
    RECT   rect        = {0, 0, 0, 0};
    bool   maximized   = false;

    bool trayAdded = false;
    bool quitting  = false;
};

static Settings g;
static HINSTANCE g_inst = nullptr;
static HWND      g_hwnd = nullptr;
static HICON     g_icon = nullptr;
static UINT      g_taskbarCreated = 0;

static ICoreWebView2Controller* g_ctrl = nullptr;
static ICoreWebView2*           g_web  = nullptr;
static ICoreWebView2Environment* g_env = nullptr;

static bool      g_shuttingDown = false;
static bool      g_fatalShown   = false;
static std::wstring g_currentUrl;
static std::wstring g_lastTitle;
static int       g_processFailures = 0;
static DWORD     g_lastFailureTick = 0;
static std::vector<std::wstring> g_grantedOrigins;  // consentements de la session

static HWND  g_settingsHwnd = nullptr;
static HFONT g_settingsFont = nullptr;
static SettingsControls g_setCtl;
static HWND  g_suspendText   = nullptr;
static HWND  g_suspendButton = nullptr;
static HFONT g_suspendFont   = nullptr;
static std::vector<std::wstring> g_menuProfiles;
static std::vector<std::wstring> g_adblockRules;
static unsigned long long g_blockedCount = 0;

static void Fatal(const std::wstring& msg);
static void ScheduleSaveState();
static void CloseWebViewWindow(ICoreWebView2* web);
static bool SetPopupTitle(ICoreWebView2* web, const std::wstring& title);
static void ReloadWebView();
static void NavigateToConfiguredUrl();
static void ShowSettings();
static void SetSuspended(bool suspended);
static void SetProfile(const std::wstring& name);
static std::vector<std::wstring> ListProfiles();
static void UpdateTrayTip();
static void UpdateWindowTitle();
static void RaiseSuspendOverlay();
static void LayoutSuspendOverlay();
static void CallCdp(ICoreWebView2* web, const wchar_t* method, const wchar_t* params);

// ------------------------------------------------------------------ helpers COM
// Un seul template pour tous les callbacks WebView2 (Invoke + IUnknown).
template <class TIface, class... Args>
class Handler : public TIface {
public:
    explicit Handler(std::function<HRESULT(Args...)> fn) : fn_(std::move(fn)), ref_(1) {}
    virtual ~Handler() = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(TIface) || riid == __uuidof(IUnknown)) {
            *ppv = static_cast<TIface*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG n = InterlockedDecrement(&ref_);
        if (n == 0) delete this;
        return (ULONG)n;
    }
    HRESULT STDMETHODCALLTYPE Invoke(Args... args) override { return fn_(args...); }

private:
    std::function<HRESULT(Args...)> fn_;
    LONG ref_;
};

using EnvHandler  = Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,
                            HRESULT, ICoreWebView2Environment*>;
using CtrlHandler = Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,
                            HRESULT, ICoreWebView2Controller*>;
using NewWinHandler = Handler<ICoreWebView2NewWindowRequestedEventHandler,
                              ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs*>;
using PermHandler = Handler<ICoreWebView2PermissionRequestedEventHandler,
                            ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs*>;
using NotifHandler = Handler<ICoreWebView2NotificationReceivedEventHandler,
                             ICoreWebView2*, ICoreWebView2NotificationReceivedEventArgs*>;
using ProcessHandler = Handler<ICoreWebView2ProcessFailedEventHandler,
                               ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs*>;
using WinCloseHandler = Handler<ICoreWebView2WindowCloseRequestedEventHandler,
                                ICoreWebView2*, IUnknown*>;
using ZoomHandler = Handler<ICoreWebView2ZoomFactorChangedEventHandler,
                            ICoreWebView2Controller*, IUnknown*>;
using TitleHandler = Handler<ICoreWebView2DocumentTitleChangedEventHandler,
                             ICoreWebView2*, IUnknown*>;
using SourceHandler = Handler<ICoreWebView2SourceChangedEventHandler,
                              ICoreWebView2*, ICoreWebView2SourceChangedEventArgs*>;
using NavStartHandler = Handler<ICoreWebView2NavigationStartingEventHandler,
                                ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs*>;
using NavDoneHandler = Handler<ICoreWebView2NavigationCompletedEventHandler,
                               ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*>;
using CdpHandler = Handler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
                           HRESULT, LPCWSTR>;
using ResourceHandler = Handler<ICoreWebView2WebResourceRequestedEventHandler,
                                ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs*>;
using DownloadHandler = Handler<ICoreWebView2DownloadStartingEventHandler,
                                ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs*>;

// ------------------------------------------------------------------ chemins
static std::wstring ExeDir() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

static std::wstring KnownDir(REFKNOWNFOLDERID id, const wchar_t* envName) {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p)) && p) {
        std::wstring out(p);
        CoTaskMemFree(p);
        return out;
    }
    wchar_t buf[MAX_PATH]{};
    GetEnvironmentVariableW(envName, buf, MAX_PATH);
    return buf;
}

static std::wstring AppRoot() {
    std::wstring d = KnownDir(FOLDERID_LocalAppData, L"LOCALAPPDATA") + L"\\ChatDesk";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

// Le config.ini portable reste prioritaire. S'il est absent et que le dossier
// de l'exe est en lecture seule (Program Files), on bascule sur AppData.
static std::wstring ConfigPath() {
    const std::wstring portable = ExeDir() + L"\\config.ini";
    if (GetFileAttributesW(portable.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return portable;
    }

    const std::wstring probe = ExeDir() + L"\\.write-test";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        DeleteFileW(probe.c_str());
        return portable;
    }
    return AppRoot() + L"\\config.ini";
}
static std::wstring StatePath() {
    std::wstring d = KnownDir(FOLDERID_RoamingAppData, L"APPDATA") + L"\\ChatDesk";
    CreateDirectoryW(d.c_str(), nullptr);
    return d + L"\\state.ini";
}

// ------------------------------------------------------------------ journal
// Journal texte simple, sans dependance. Les URL completes ne sont pas
// ecrites : seules les origines le sont, pour ne pas laisser de jetons OAuth
// dans un fichier de log.
static std::wstring LogPath() {
    std::wstring d = AppRoot() + L"\\logs";
    CreateDirectoryW(d.c_str(), nullptr);
    return d + L"\\chatdesk.log";
}

static void Log(const std::wstring& msg) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t ts[64];
    swprintf(ts, 64, L"%04d-%02d-%02d %02d:%02d:%02d.%03d ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             st.wMilliseconds);
    const std::wstring line = std::wstring(ts) + msg + L"\r\n";
    OutputDebugStringW(line.c_str());

    const std::wstring path = LogPath();
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        const ULONGLONG size =
            ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        if (size > 1024ULL * 1024ULL) {
            const std::wstring old = path + L".1";
            MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    const int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(),
                                      nullptr, 0, nullptr, nullptr);
    if (n > 0) {
        std::string utf8((size_t)n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), &utf8[0], n,
                            nullptr, nullptr);
        DWORD written = 0;
        WriteFile(h, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
    }
    CloseHandle(h);
}

static void LogHr(const wchar_t* what, HRESULT hr) {
    wchar_t buf[32];
    swprintf(buf, 32, L"0x%08X", (unsigned)hr);
    Log(std::wstring(what) + L" (HRESULT=" + buf + L")");
}

static std::wstring IniStr(const std::wstring& file, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[4096];
    GetPrivateProfileStringW(L"app", key, def, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])),
                             file.c_str());
    return std::wstring(buf);
}
static int IniInt(const std::wstring& file, const wchar_t* key, int def) {
    return (int)GetPrivateProfileIntW(L"app", key, def, file.c_str());
}
static void IniSave(const std::wstring& file, const wchar_t* key, const std::wstring& val) {
    WritePrivateProfileStringW(L"app", key, val.c_str(), file.c_str());
}

// ------------------------------------------------------------------ configuration
static void WriteDefaultConfig(const std::wstring& cfg) {
    IniSave(cfg, L"url", L"https://chatgpt.com/");
    IniSave(cfg, L"title", L"ChatDesk");
    IniSave(cfg, L"close_to_tray", L"1");
    IniSave(cfg, L"user_agent", L"auto");
    IniSave(cfg, L"profile", L"");
    IniSave(cfg, L"allow_microphone", L"1");
    IniSave(cfg, L"allow_camera", L"1");
    IniSave(cfg, L"allow_notifications", L"1");
    IniSave(cfg, L"permission_prompt", L"1");
    IniSave(cfg, L"adblock", L"1");
}

// Version du runtime WebView2 installe (ex: 157.0.4341.60).
static std::wstring RuntimeVersion() {
    HKEY k = nullptr;
    wchar_t buf[128]{};
    DWORD sz = sizeof(buf) - sizeof(wchar_t);
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\WOW6432Node\\Microsoft\\EdgeUpdate\\Clients\\"
                      L"{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}",
                      0, KEY_READ, &k) == ERROR_SUCCESS) {
        RegQueryValueExW(k, L"pv", nullptr, nullptr, (LPBYTE)buf, &sz);
        RegCloseKey(k);
    }
    return buf;
}

// "auto"   -> on se presente comme Microsoft Edge, ce qui evite la plupart des
//             blocages reserves aux webviews.
// "mobile" -> Chrome Android : les sites servent leur version legere (Facebook
//             mbasic / m.facebook), donc peu de donnees. "" -> WebView2 par defaut.
static std::wstring ResolveUserAgent(const std::wstring& setting) {
    if (setting.empty() || setting == L"default") return L"";
    const bool mobile = (setting == L"mobile" || setting == L"lite");
    if (setting != L"auto" && !mobile) return setting;

    std::wstring ver = RuntimeVersion();
    std::wstring major = L"120";
    size_t dot = ver.find(L'.');
    if (dot != std::wstring::npos && dot > 0) major = ver.substr(0, dot);

    if (mobile) {
        return L"Mozilla/5.0 (Linux; Android 13; Pixel 7) AppleWebKit/537.36 "
               L"(KHTML, like Gecko) Chrome/" + major + L".0.0.0 Mobile Safari/537.36";
    }

    std::wstring ua =
        L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
        L"Chrome/" + major + L".0.0.0 Safari/537.36";
    if (!ver.empty()) ua += L" Edg/" + ver;
    return ua;
}

static std::wstring Lower(std::wstring s) {
    for (wchar_t& c : s) c = (wchar_t)towlower(c);
    return s;
}

// Origine normalisee : schema + autorite, sans chemin, sans identifiants,
// sans port par defaut. Sert aux controles de permission (comparaison exacte).
static std::wstring OriginOf(const std::wstring& url) {
    const size_t p = url.find(L"://");
    if (p == std::wstring::npos) return L"";

    const std::wstring scheme = Lower(url.substr(0, p));
    std::wstring rest = url.substr(p + 3);
    const size_t end = rest.find_first_of(L"/?#");
    std::wstring authority = (end == std::wstring::npos) ? rest : rest.substr(0, end);

    const size_t at = authority.rfind(L'@');
    if (at != std::wstring::npos) authority = authority.substr(at + 1);
    authority = Lower(authority);

    if (scheme == L"https" && authority.size() > 4 &&
        authority.compare(authority.size() - 4, 4, L":443") == 0) {
        authority.resize(authority.size() - 4);
    } else if (scheme == L"http" && authority.size() > 3 &&
               authority.compare(authority.size() - 3, 3, L":80") == 0) {
        authority.resize(authority.size() - 3);
    }
    return scheme + L"://" + authority;
}

static bool IsHttpUrl(const std::wstring& url) {
    const std::wstring s = Lower(url);
    return s.rfind(L"http://", 0) == 0 || s.rfind(L"https://", 0) == 0;
}

// Schemas externes sans danger, ouvrables dans l'application par defaut.
// Tout le reste (file:, javascript:, data:, ms-*) est ignore.
static bool IsExternalSchemeAllowed(const std::wstring& url) {
    const std::wstring s = Lower(url);
    return s.rfind(L"mailto:", 0) == 0 || s.rfind(L"tel:", 0) == 0 ||
           s.rfind(L"sms:", 0) == 0 || s.rfind(L"magnet:", 0) == 0;
}

static bool IsSecureOrigin(const std::wstring& origin) {
    return origin.rfind(L"https://", 0) == 0 ||
           origin.rfind(L"http://localhost", 0) == 0 ||
           origin.rfind(L"http://127.0.0.1", 0) == 0 ||
           origin.rfind(L"http://[::1]", 0) == 0;
}

static void NormalizeUrl(std::wstring& url) {
    size_t first = url.find_first_not_of(L" \t\r\n");
    size_t last  = url.find_last_not_of(L" \t\r\n");
    url = (first == std::wstring::npos) ? L"" : url.substr(first, last - first + 1);
    if (url.empty()) url = L"https://chatgpt.com/";
    if (url.find(L"://") == std::wstring::npos) url = L"https://" + url;
}

// Notepad (anciennes versions) enregistre l'UTF-8 avec un BOM. L'API INI ne
// le comprend pas : la section [app] serait ignoree et tous les reglages
// retomberaient sur les valeurs par defaut. On retire le BOM avant lecture.
static void StripUtf8Bom(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    unsigned char bom[3]{};
    DWORD got = 0;
    if (!ReadFile(h, bom, 3, &got, nullptr) || got != 3 ||
        bom[0] != 0xEF || bom[1] != 0xBB || bom[2] != 0xBF) {
        CloseHandle(h);
        return;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart > 4 * 1024 * 1024) {
        CloseHandle(h);
        return;
    }

    const DWORD rest = (DWORD)(size.QuadPart - 3);
    std::string data(rest, '\0');
    if (rest && (!ReadFile(h, &data[0], rest, &got, nullptr) || got != rest)) {
        CloseHandle(h);
        return;
    }

    SetFilePointer(h, 0, nullptr, FILE_BEGIN);
    DWORD written = 0;
    const BOOL ok = (rest == 0) || WriteFile(h, data.data(), rest, &written, nullptr);
    if (ok) SetEndOfFile(h);
    CloseHandle(h);
    Log(L"Config: BOM UTF-8 retire");
}

static void LoadConfig() {
    std::wstring cfg = ConfigPath();
    if (GetFileAttributesW(cfg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        WriteDefaultConfig(cfg);
    } else {
        StripUtf8Bom(cfg);
    }

    g.url          = IniStr(cfg, L"url", L"https://chatgpt.com/");
    g.title        = IniStr(cfg, L"title", L"ChatDesk");
    g.closeToTray  = IniInt(cfg, L"close_to_tray", 1) != 0;
    g.userAgent    = ResolveUserAgent(IniStr(cfg, L"user_agent", L"auto"));
    g.profile      = IniStr(cfg, L"profile", L"");
    g.allowMic     = IniInt(cfg, L"allow_microphone", 1) != 0;
    g.allowCam     = IniInt(cfg, L"allow_camera", 1) != 0;
    g.allowNotif   = IniInt(cfg, L"allow_notifications", 1) != 0;
    g.permissionPrompt = IniInt(cfg, L"permission_prompt", 1) != 0;
    g.adblock      = IniInt(cfg, L"adblock", 1) != 0;
    NormalizeUrl(g.url);

    // Securite : seuls http/https sont acceptes. Une config modifiee ne peut
    // donc pas charger un fichier local ou un schema exotique.
    if (!IsHttpUrl(g.url)) {
        Log(L"Config: URL non http(s) refusee, retour a ChatGPT");
        g.url = L"https://chatgpt.com/";
    }
    Log(L"Config: " + cfg + L" | origine=" + OriginOf(g.url) +
        L" | permission_prompt=" + (g.permissionPrompt ? L"1" : L"0") +
        L" | adblock=" + (g.adblock ? L"1" : L"0"));
}

static void LoadState() {
    std::wstring st = StatePath();
    g.zoom = (double)IniInt(st, L"zoom_percent", 100) / 100.0;
    g.zoom = std::max(0.25, std::min(5.0, g.zoom));
    g.alwaysOnTop = IniInt(st, L"always_on_top", 0) != 0;
    g.maximized   = IniInt(st, L"maximized", 0) != 0;

    int x = IniInt(st, L"x", 0), y = IniInt(st, L"y", 0);
    int w = IniInt(st, L"w", 0), h = IniInt(st, L"h", 0);
    if (w >= 400 && h >= 300) g.rect = {x, y, x + w, y + h};
}

static void SaveState() {
    std::wstring st = StatePath();
    wchar_t buf[32];
    swprintf(buf, 32, L"%d", (int)(g.zoom * 100.0 + 0.5));
    IniSave(st, L"zoom_percent", buf);
    IniSave(st, L"always_on_top", g.alwaysOnTop ? L"1" : L"0");

    if (!g_hwnd) return;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    GetWindowPlacement(g_hwnd, &wp);

    // g.maximized est suivi par WM_SIZE : GetWindowPlacement peut renvoyer
    // SW_HIDE quand la fenetre est cachee dans le tray.
    IniSave(st, L"maximized", g.maximized ? L"1" : L"0");

    RECT& r = wp.rcNormalPosition;
    swprintf(buf, 32, L"%d", (int)r.left);              IniSave(st, L"x", buf);
    swprintf(buf, 32, L"%d", (int)r.top);               IniSave(st, L"y", buf);
    swprintf(buf, 32, L"%d", (int)(r.right - r.left));  IniSave(st, L"w", buf);
    swprintf(buf, 32, L"%d", (int)(r.bottom - r.top));  IniSave(st, L"h", buf);
}

static void ScheduleSaveState() {
    if (!g_hwnd || g_shuttingDown) return;
    KillTimer(g_hwnd, kTimerSaveState);
    SetTimer(g_hwnd, kTimerSaveState, 500, nullptr);
}

// ------------------------------------------------------------------ profil / session
static bool IsReservedName(const std::wstring& s) {
    // Windows reserve aussi les noms dont la base avant le premier point est
    // CON, PRN, AUX, NUL, COM1-9 ou LPT1-9 (ex: "con.example").
    std::wstring base = s.substr(0, s.find(L'.'));
    while (!base.empty() && (base.back() == L' ' || base.back() == L'.')) {
        base.pop_back();
    }
    const std::wstring u = Lower(base);
    if (u == L"con" || u == L"prn" || u == L"aux" || u == L"nul") return true;
    if (u.size() == 4 &&
        (u.rfind(L"com", 0) == 0 || u.rfind(L"lpt", 0) == 0) &&
        u[3] >= L'1' && u[3] <= L'9') {
        return true;
    }
    return false;
}

static std::wstring Sanitize(const std::wstring& s) {
    std::wstring out;
    for (wchar_t c : s) {
        out += (iswalnum(c) || c == L'.' || c == L'-' || c == L'_') ? c : L'_';
    }
    while (!out.empty() && (out.front() == L'.' || out.front() == L' ')) {
        out.erase(out.begin());
    }
    while (!out.empty() && (out.back() == L'.' || out.back() == L' ')) {
        out.pop_back();
    }
    if (out.empty() || out == L"." || out == L"..") out = L"default";
    if (out.size() > 80) out.resize(80);
    if (IsReservedName(out)) out = L"_" + out;
    return out;
}

static std::wstring HostOf(const std::wstring& url) {
    size_t p = url.find(L"://");
    std::wstring rest = (p == std::wstring::npos) ? url : url.substr(p + 3);
    size_t end = rest.find_first_of(L"/?#");
    std::wstring host = (end == std::wstring::npos) ? rest : rest.substr(0, end);

    size_t at = host.rfind(L'@');            // retire user:pass@
    if (at != std::wstring::npos) host = host.substr(at + 1);

    if (!host.empty() && host[0] == L'[') {  // IPv6 : [::1]:8080
        size_t close = host.find(L']');
        if (close != std::wstring::npos) host = host.substr(0, close + 1);
    } else {
        size_t colon = host.find(L':');      // retire le port eventuel
        if (colon != std::wstring::npos) host.resize(colon);
    }
    return Lower(host);
}

// ------------------------------------------------------------------ adblock
static std::wstring ReadTextFile(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 ||
        size.QuadPart > 1024 * 1024) {
        CloseHandle(h);
        return L"";
    }

    std::string data((size_t)size.QuadPart, '\0');
    DWORD got = 0;
    const BOOL ok = ReadFile(h, &data[0], (DWORD)data.size(), &got, nullptr);
    CloseHandle(h);
    if (!ok || got == 0) return L"";

    const int n = MultiByteToWideChar(CP_UTF8, 0, data.data(), (int)got, nullptr, 0);
    if (n <= 0) return L"";
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, data.data(), (int)got, &out[0], n);
    if (!out.empty() && out[0] == 0xFEFF) out.erase(out.begin());
    return out;
}

static void LoadAdblockRules() {
    g_adblockRules.clear();

    static const wchar_t* builtins[] = {
        L"doubleclick.net",       L"googlesyndication.com",
        L"googleadservices.com",  L"googletagmanager.com",
        L"google-analytics.com",  L"adservice.google.com",
        L"amazon-adsystem.com",   L"criteo.com",
        L"taboola.com",           L"outbrain.com",
        L"scorecardresearch.com", L"quantserve.com",
        L"adnxs.com",             L"rubiconproject.com",
        L"pubmatic.com",          L"openx.net",
        L"casalemedia.com",       L"moatads.com",
        L"/ads/",                 L"/adserver/",
        L"/analytics.js",         L"/gtag/js",
    };
    for (const wchar_t* rule : builtins) g_adblockRules.push_back(rule);

    const std::wstring candidates[] = {
        ExeDir() + L"\\adblock.txt",
        AppRoot() + L"\\adblock.txt",
    };
    for (const std::wstring& path : candidates) {
        const std::wstring text = ReadTextFile(path);
        if (text.empty()) continue;

        size_t pos = 0;
        while (pos <= text.size()) {
            size_t end = text.find(L'\n', pos);
            std::wstring line =
                text.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
            pos = (end == std::wstring::npos) ? text.size() + 1 : end + 1;

            while (!line.empty() &&
                   (line.back() == L'\r' || line.back() == L' ' || line.back() == L'\t')) {
                line.pop_back();
            }
            size_t first = line.find_first_not_of(L" \t");
            line = (first == std::wstring::npos) ? L"" : line.substr(first);
            if (line.empty() || line[0] == L'#' || line[0] == L';' || line[0] == L'!') {
                continue;
            }
            if (line.rfind(L"||", 0) == 0) line = line.substr(2);
            if (!line.empty() && line.back() == L'^') line.pop_back();
            line = Lower(line);
            if (line.size() >= 3) g_adblockRules.push_back(line);
        }
        Log(L"Adblock: liste chargee depuis " + path);
        break;
    }
    Log(L"Adblock: " + std::to_wstring(g_adblockRules.size()) + L" regles");
}

static bool IsBlockedUrl(const std::wstring& url) {
    if (!g.adblock) return false;
    if (!IsHttpUrl(url)) return false;

    // Ne jamais bloquer le service configure lui-meme.
    if (OriginOf(url) == OriginOf(g.url)) return false;

    const std::wstring lower = Lower(url);
    const std::wstring host  = HostOf(url);
    for (const std::wstring& rule : g_adblockRules) {
        if (rule.empty()) continue;
        if (rule.find(L'/') != std::wstring::npos ||
            rule.find(L'*') != std::wstring::npos) {
            if (lower.find(rule) != std::wstring::npos) return true;
        } else if (host == rule ||
                   (host.size() > rule.size() &&
                    host.compare(host.size() - rule.size(), rule.size(), rule) == 0 &&
                    host[host.size() - rule.size() - 1] == L'.')) {
            return true;
        }
    }
    return false;
}

static void OnWebResourceRequested(ICoreWebView2WebResourceRequestedEventArgs* args) {
    if (!g.adblock || !args || !g_env) return;

    ICoreWebView2WebResourceRequest* req = nullptr;
    if (FAILED(args->get_Request(&req)) || !req) return;

    LPWSTR raw = nullptr;
    std::wstring uri;
    if (SUCCEEDED(req->get_Uri(&raw)) && raw) {
        uri = raw;
        CoTaskMemFree(raw);
    }
    req->Release();
    if (uri.empty() || !IsBlockedUrl(uri)) return;

    ICoreWebView2WebResourceResponse* resp = nullptr;
    if (SUCCEEDED(g_env->CreateWebResourceResponse(
            nullptr, 403, L"Blocked", L"Content-Type: text/plain", &resp)) &&
        resp) {
        args->put_Response(resp);
        resp->Release();
    }
    ++g_blockedCount;
    if (g_blockedCount <= 10 || (g_blockedCount % 500) == 0) {
        Log(L"Adblock: " + std::to_wstring(g_blockedCount) + L" requete(s), origine=" +
            OriginOf(uri));
    }
}

static bool DirWritable(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring probe = dir + L"\\.write-test";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    DeleteFileW(probe.c_str());
    return true;
}

// Un dossier de session par service : les comptes de chatgpt.com et de manus.im
// ne se melangent pas, et chaque session survit aux redemarrages.
static std::wstring ProfileDir() {
    std::wstring profiles = AppRoot() + L"\\profiles";
    CreateDirectoryW(profiles.c_str(), nullptr);

    std::wstring name = g.profile.empty() ? HostOf(g.url) : g.profile;
    std::wstring canonical = name;
    if (g.profile.empty() && canonical.rfind(L"www.", 0) == 0) {
        canonical = canonical.substr(4);  // www.example.com et example.com = meme session
    }
    std::wstring dir = profiles + L"\\" + Sanitize(canonical);

    // Reprise de l'ancien dossier brut (www.example.com) s'il existe deja.
    if (g.profile.empty()) {
        const std::wstring rawDir = profiles + L"\\" + Sanitize(name);
        if (rawDir != dir &&
            GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW(rawDir.c_str()) != INVALID_FILE_ATTRIBUTES) {
            if (!MoveFileExW(rawDir.c_str(), dir.c_str(), MOVEFILE_COPY_ALLOWED)) {
                Log(L"Profil: migration www impossible (erreur " +
                    std::to_wstring(GetLastError()) + L")");
            }
        }
    }

    // Reprise de l'ancien dossier unique (versions precedentes de ChatDesk).
    std::wstring legacy = AppRoot() + L"\\WebView2";
    if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(legacy.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (!MoveFileExW(legacy.c_str(), dir.c_str(), MOVEFILE_COPY_ALLOWED)) {
            Log(L"Profil: migration ancien dossier impossible (erreur " +
                std::to_wstring(GetLastError()) + L")");
        }
    }
    Log(L"Profil: " + dir);
    return dir;
}

// ------------------------------------------------------------------ fenetre
static void ApplyAlwaysOnTop() {
    if (!g_hwnd) return;
    SetWindowPos(g_hwnd, g.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void ResizeWebView() {
    if (!g_ctrl || !g_hwnd) return;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    g_ctrl->put_Bounds(rc);
}

static void SetZoom(double z) {
    g.zoom = std::max(0.25, std::min(5.0, z));
    if (g_ctrl) g_ctrl->put_ZoomFactor(g.zoom);
    ScheduleSaveState();
}

static void ToggleWindow() {
    if (!g_hwnd) return;

    // Si la fenetre est visible mais couverte, on la ramene au premier plan.
    // Si elle est deja au premier plan, on la masque.
    if (IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd) &&
        GetForegroundWindow() == g_hwnd) {
        ShowWindow(g_hwnd, SW_HIDE);
        return;
    }

    if (IsIconic(g_hwnd)) {
        ShowWindow(g_hwnd, SW_RESTORE);
    } else if (g.maximized) {
        ShowWindow(g_hwnd, SW_SHOWMAXIMIZED);
    } else {
        ShowWindow(g_hwnd, SW_SHOWNORMAL);
    }
    SetForegroundWindow(g_hwnd);
    if (g_ctrl) g_ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

// ------------------------------------------------------------------ tray
static void AddTrayIcon() {
    NOTIFYICONDATAW nid{};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = g_hwnd;
    nid.uID              = kTrayId;
    nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon            = g_icon ? g_icon : LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpynW(nid.szTip, g.title.c_str(), (int)(sizeof(nid.szTip) / sizeof(wchar_t)));

    g.trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (!g.trayAdded) {
        Log(L"Tray: NIM_ADD a echoue (Explorer absent ?)");
        return;
    }
    nid.uVersion = NOTIFYICON_VERSION_4;
    if (!Shell_NotifyIconW(NIM_SETVERSION, &nid)) {
        Log(L"Tray: NIM_SETVERSION a echoue");
    }
}

static void UpdateTrayTip() {
    if (!g.trayAdded || !g_hwnd) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd   = g_hwnd;
    nid.uID    = kTrayId;
    nid.uFlags = NIF_TIP;
    const std::wstring tip =
        g.suspended ? (g.title + L" (suspendu)")
                    : (g_lastTitle.empty() ? g.title : g_lastTitle);
    lstrcpynW(nid.szTip, tip.c_str(), (int)(sizeof(nid.szTip) / sizeof(wchar_t)));
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void RemoveTrayIcon() {
    if (!g.trayAdded) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd   = g_hwnd;
    nid.uID    = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g.trayAdded = false;
}

static void ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const bool visible = IsWindowVisible(g_hwnd) != FALSE;
    AppendMenuW(menu, MF_STRING, kMenuToggle, visible ? L"Masquer" : L"Afficher");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g.suspended ? MF_CHECKED : 0), kMenuSuspend,
                g.suspended ? L"Reprendre" : L"Suspendre");
    AppendMenuW(menu, MF_STRING | (g.adblock ? MF_CHECKED : 0), kMenuAdblock,
                L"Bloqueur de publicites");

    HMENU profiles = CreatePopupMenu();
    if (profiles) {
        g_menuProfiles = ListProfiles();
        AppendMenuW(profiles, MF_STRING | (g.profile.empty() ? MF_CHECKED : 0),
                    kMenuProfileBase, L"Auto (par site)");
        for (size_t i = 0; i < g_menuProfiles.size(); ++i) {
            AppendMenuW(profiles,
                        MF_STRING | (g.profile == g_menuProfiles[i] ? MF_CHECKED : 0),
                        kMenuProfileBase + 1 + (UINT)i, g_menuProfiles[i].c_str());
        }
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)profiles, L"Profil");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g.alwaysOnTop ? MF_CHECKED : 0), kMenuOnTop,
                L"Toujours au premier plan");
    AppendMenuW(menu, MF_STRING, kMenuReload, L"Recharger la page");
    AppendMenuW(menu, MF_STRING, kMenuBrowser, L"Ouvrir dans le navigateur");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuZoomIn, L"Zoom +");
    AppendMenuW(menu, MF_STRING, kMenuZoomOut, L"Zoom -");
    AppendMenuW(menu, MF_STRING, kMenuZoomReset, L"Zoom 100 %");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuSettings, L"Reglages...");
    AppendMenuW(menu, MF_STRING, kMenuQuit, L"Quitter");
    SetMenuDefaultItem(menu, kMenuToggle, FALSE);

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    const int cmd = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hwnd,
                                        nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    const std::wstring target = g_currentUrl.empty() ? g.url : g_currentUrl;
    switch (cmd) {
        case kMenuToggle:   ToggleWindow(); break;
        case kMenuSuspend:  SetSuspended(!g.suspended); break;
        case kMenuAdblock:
            g.adblock = !g.adblock;
            IniSave(ConfigPath(), L"adblock", g.adblock ? L"1" : L"0");
            Log(L"Adblock: " + std::wstring(g.adblock ? L"active" : L"desactive"));
            break;
        case kMenuOnTop:    g.alwaysOnTop = !g.alwaysOnTop; ApplyAlwaysOnTop(); SaveState(); break;
        case kMenuReload:
            if (g_web) {
                Log(L"Reload demande par le menu");
                g_web->Reload();
            }
            break;
        case kMenuBrowser:
            Log(L"Ouverture navigateur: " + OriginOf(target));
            ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case kMenuZoomIn:   SetZoom(g.zoom + 0.1); break;
        case kMenuZoomOut:  SetZoom(g.zoom - 0.1); break;
        case kMenuZoomReset: SetZoom(1.0); break;
        case kMenuSettings: ShowSettings(); break;
        case kMenuQuit:     g.quitting = true; DestroyWindow(g_hwnd); break;
        default:
            if (cmd == kMenuProfileBase) {
                SetProfile(L"");
            } else if (cmd > kMenuProfileBase) {
                const size_t idx = (size_t)(cmd - kMenuProfileBase - 1);
                if (idx < g_menuProfiles.size()) SetProfile(g_menuProfiles[idx]);
            }
            break;
    }
}

// ------------------------------------------------------------------ permissions / notifications
// Comparaison d'origine exacte : schema + hote + port, sans sous-domaine et
// sans http non local. Une page tierce ne peut donc pas recuperer le micro.
static bool SameOrigin(const std::wstring& uri) {
    const std::wstring origin = OriginOf(uri);
    const std::wstring base = OriginOf(g.url);
    return !origin.empty() && origin == base && IsSecureOrigin(origin);
}

static const wchar_t* PermissionKindName(COREWEBVIEW2_PERMISSION_KIND kind) {
    switch (kind) {
        case COREWEBVIEW2_PERMISSION_KIND_MICROPHONE:    return L"microphone";
        case COREWEBVIEW2_PERMISSION_KIND_CAMERA:        return L"camera";
        case COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS: return L"notifications";
        default:                                          return L"permission";
    }
}

static bool HasConsent(const std::wstring& key) {
    return std::find(g_grantedOrigins.begin(), g_grantedOrigins.end(), key) !=
           g_grantedOrigins.end();
}

// Demandes mises en attente le temps de rendre la main a WebView2 : une boite
// de dialogue ouverte depuis un handler d'evenement bloquerait sa boucle
// interne. On prend un deferral, on poste un message a la fenetre principale,
// puis on repond a WebView2 depuis la boucle de messages normale.
struct PendingPermission {
    ICoreWebView2PermissionRequestedEventArgs* args = nullptr;
    ICoreWebView2Deferral* deferral = nullptr;
    COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
    std::wstring origin;
};

struct PendingDownload {
    ICoreWebView2DownloadStartingEventArgs* args = nullptr;
    ICoreWebView2Deferral* deferral = nullptr;
    std::wstring suggestedPath;
};

static std::vector<PendingPermission> g_pendingPermissions;
static std::vector<PendingDownload>   g_pendingDownloads;

static bool AskPermission(const std::wstring& origin,
                          COREWEBVIEW2_PERMISSION_KIND kind) {
    if (!g.permissionPrompt) return true;

    const std::wstring key = origin + L"|" + PermissionKindName(kind);
    if (HasConsent(key)) return true;

    const std::wstring msg =
        L"Autoriser l'acces " + std::wstring(PermissionKindName(kind)) +
        L" pour :\n\n" + origin +
        L"\n\nCette autorisation ne sera pas redemandee pendant cette session.";
    const int r = MessageBoxW(g_hwnd, msg.c_str(), L"ChatDesk - Autorisation",
                              MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 |
                                  MB_SETFOREGROUND);
    if (r == IDYES) {
        g_grantedOrigins.push_back(key);
        Log(L"Permission ACCORDEE: " + key);
        return true;
    }
    Log(L"Permission REFUSEE: " + key);
    return false;
}

// Repond aux confirmations micro/camera en attente, une par une.
static void HandlePendingPermissionPrompts() {
    while (!g_pendingPermissions.empty()) {
        PendingPermission p = g_pendingPermissions.front();
        g_pendingPermissions.erase(g_pendingPermissions.begin());

        if (p.args && !g_shuttingDown) {
            const bool allow = AskPermission(p.origin, p.kind);
            p.args->put_State(allow ? COREWEBVIEW2_PERMISSION_STATE_ALLOW
                                    : COREWEBVIEW2_PERMISSION_STATE_DENY);
            p.args->Release();
        } else if (p.args) {
            p.args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
            p.args->Release();
        }

        if (p.deferral) {
            p.deferral->Complete();
            p.deferral->Release();
        }
    }
}

// Telechargements : sans handler, WebView2 enregistre le fichier dans le
// dossier par defaut sans aucune interface ni retour pour l'utilisateur.
static std::wstring DefaultDownloadPath(const std::wstring& suggested) {
    if (!suggested.empty()) return suggested;
    return KnownDir(FOLDERID_Downloads, L"USERPROFILE") + L"\\telechargement.bin";
}

static void HandlePendingDownloads() {
    while (!g_pendingDownloads.empty()) {
        PendingDownload p = g_pendingDownloads.front();
        g_pendingDownloads.erase(g_pendingDownloads.begin());

        if (!p.args) {
            if (p.deferral) {
                p.deferral->Complete();
                p.deferral->Release();
            }
            continue;
        }

        const std::wstring path = DefaultDownloadPath(p.suggestedPath);
        wchar_t file[MAX_PATH * 2]{};
        lstrcpynW(file, path.c_str(), (int)(sizeof(file) / sizeof(file[0])));

        OPENFILENAMEW ofn{};
        ofn.lStructSize  = sizeof(ofn);
        ofn.hwndOwner    = g_hwnd;
        ofn.lpstrFile    = file;
        ofn.nMaxFile     = (DWORD)(sizeof(file) / sizeof(file[0]));
        ofn.lpstrFilter  = L"Tous les fichiers\0*.*\0";
        ofn.nFilterIndex = 1;
        ofn.lpstrTitle   = L"ChatDesk - Enregistrer le fichier telecharge";
        ofn.Flags        = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST |
                           OFN_NOCHANGEDIR | OFN_EXPLORER;

        if (!g_shuttingDown && GetSaveFileNameW(&ofn)) {
            p.args->put_ResultFilePath(file);
            p.args->put_Handled(TRUE);
            Log(L"Telechargement: enregistre vers " + std::wstring(file));
        } else {
            p.args->put_Cancel(TRUE);
            Log(L"Telechargement: annule (aucune destination choisie)");
        }
        p.args->Release();

        if (p.deferral) {
            p.deferral->Complete();
            p.deferral->Release();
        }
    }
}

static void OnDownloadStarting(ICoreWebView2DownloadStartingEventArgs* args) {
    if (!args) return;

    LPWSTR raw = nullptr;
    std::wstring suggested;
    if (SUCCEEDED(args->get_ResultFilePath(&raw)) && raw) {
        suggested = raw;
        CoTaskMemFree(raw);
    }

    if (g_shuttingDown || !g_hwnd) {
        Log(L"Telechargement: laisse au comportement par defaut");
        return;
    }

    ICoreWebView2Deferral* deferral = nullptr;
    const HRESULT dhr = args->GetDeferral(&deferral);
    if (FAILED(dhr) || !deferral) {
        LogHr(L"Telechargement: GetDeferral", dhr);
        return;  // repli : WebView2 gere le telechargement comme avant
    }

    args->AddRef();
    g_pendingDownloads.push_back(PendingDownload{args, deferral, suggested});
    PostMessageW(g_hwnd, WM_PROMPT_DOWNLOAD, 0, 0);
}

// Fermeture : on repond a toutes les demandes en attente pour ne pas laisser
// WebView2 bloque sur un deferral jamais complete.
static void AbortPendingPrompts() {
    for (PendingPermission& p : g_pendingPermissions) {
        if (p.args) {
            p.args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
            p.args->Release();
        }
        if (p.deferral) {
            p.deferral->Complete();
            p.deferral->Release();
        }
    }
    g_pendingPermissions.clear();

    for (PendingDownload& p : g_pendingDownloads) {
        if (p.args) {
            p.args->put_Cancel(TRUE);
            p.args->Release();
        }
        if (p.deferral) {
            p.deferral->Complete();
            p.deferral->Release();
        }
    }
    g_pendingDownloads.clear();
}

static std::wstring Clip(const std::wstring& s, size_t maxLen) {
    return s.size() <= maxLen ? s : s.substr(0, maxLen);
}

static bool AppInForeground() {
    return g_hwnd && IsWindowVisible(g_hwnd) && GetForegroundWindow() == g_hwnd;
}

// Bulle de notification de la zone de notification : Windows 10/11 l'affiche
// comme un vrai toast (et la garde dans le centre de notifications).
static void ShowToast(const std::wstring& title, const std::wstring& body) {
    if (!g.trayAdded || !g_hwnd || body.empty()) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize      = sizeof(nid);
    nid.hWnd        = g_hwnd;
    nid.uID         = kTrayId;
    nid.uFlags      = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO;
    lstrcpynW(nid.szInfoTitle, Clip(title, 63).c_str(), 64);
    lstrcpynW(nid.szInfo, Clip(body, 255).c_str(), 256);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

// Micro / camera / notifications : uniquement sur l'origine exacte du site
// configure. Micro et camera demandent en plus une confirmation utilisateur.
static void OnPermissionRequested(ICoreWebView2PermissionRequestedEventArgs* args) {
    COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
    args->get_PermissionKind(&kind);

    bool allowed = false;
    switch (kind) {
        case COREWEBVIEW2_PERMISSION_KIND_MICROPHONE:    allowed = g.allowMic;   break;
        case COREWEBVIEW2_PERMISSION_KIND_CAMERA:        allowed = g.allowCam;   break;
        case COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS: allowed = g.allowNotif; break;
        default: return;  // les autres types gardent le comportement WebView2
    }

    LPWSTR uri = nullptr;
    std::wstring origin;
    if (SUCCEEDED(args->get_Uri(&uri)) && uri) origin = OriginOf(uri);
    if (uri) CoTaskMemFree(uri);

    if (!SameOrigin(origin)) {
        Log(L"Permission refusee (origine non autorisee): " +
            (origin.empty() ? L"<inconnue>" : origin));
        args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
        return;
    }

    if (allowed &&
        (kind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE ||
         kind == COREWEBVIEW2_PERMISSION_KIND_CAMERA) &&
        g.permissionPrompt &&
        !HasConsent(origin + L"|" + PermissionKindName(kind))) {
        // Confirmation utilisateur : on rend la main a WebView2 (deferral)
        // avant d'ouvrir la boite de dialogue, sinon le handler bloque la
        // boucle d'evenements du moteur.
        ICoreWebView2Deferral* deferral = nullptr;
        const HRESULT dhr = args->GetDeferral(&deferral);
        if (SUCCEEDED(dhr) && deferral) {
            args->AddRef();
            g_pendingPermissions.push_back(
                PendingPermission{args, deferral, kind, origin});
            if (g_hwnd) {
                PostMessageW(g_hwnd, WM_PROMPT_PERMISSION, 0, 0);
            } else {
                HandlePendingPermissionPrompts();
            }
            return;
        }
        LogHr(L"Permission: GetDeferral", dhr);  // repli : on demande aussitot
        allowed = AskPermission(origin, kind);
    }

    Log(std::wstring(L"Permission ") + (allowed ? L"ALLOW" : L"DENY") + L": " +
        PermissionKindName(kind) + L" @ " + origin);
    args->put_State(allowed ? COREWEBVIEW2_PERMISSION_STATE_ALLOW
                            : COREWEBVIEW2_PERMISSION_STATE_DENY);
}

// Notifications HTML5 de la page -> toast Windows. Sans ce handler, WebView2
// n'affiche rien : la notification est simplement perdue.
static void OnNotificationReceived(ICoreWebView2NotificationReceivedEventArgs* args) {
    ICoreWebView2Notification* notif = nullptr;
    if (FAILED(args->get_Notification(&notif)) || !notif) return;

    LPWSTR rawTitle = nullptr;
    LPWSTR rawBody  = nullptr;
    notif->get_Title(&rawTitle);
    notif->get_Body(&rawBody);

    std::wstring title = rawTitle ? rawTitle : L"";
    std::wstring body  = rawBody ? rawBody : L"";
    if (rawTitle) CoTaskMemFree(rawTitle);
    if (rawBody) CoTaskMemFree(rawBody);

    args->put_Handled(TRUE);
    const bool shown = !AppInForeground();
    if (shown) ShowToast(title.empty() ? g.title : title, body);
    if (shown) notif->ReportShown();
    Log(std::wstring(L"Notification recue (") + (shown ? L"affichee" : L"supprimee") +
        L")");
    notif->Release();
}

// ------------------------------------------------------------------ evenements WebView2
static void OnTitleChanged(ICoreWebView2* sender, IUnknown*) {
    if (!sender) return;
    LPWSTR raw = nullptr;
    if (FAILED(sender->get_DocumentTitle(&raw)) || !raw) return;
    std::wstring title = raw;
    CoTaskMemFree(raw);
    if (title.empty()) title = g.title;

    // Une popup met a jour son propre titre, pas celui de la fenetre principale.
    if (sender != g_web) {
        SetPopupTitle(sender, title);
        return;
    }

    const std::wstring windowTitle = title + L" - " + g.title;
    if (windowTitle != g_lastTitle) {
        g_lastTitle = windowTitle;
        UpdateWindowTitle();
    }

    if (g.trayAdded) {
        UpdateTrayTip();
    }
}

static void OnSourceChanged(ICoreWebView2* sender,
                            ICoreWebView2SourceChangedEventArgs*) {
    if (!sender || sender != g_web) return;
    LPWSTR raw = nullptr;
    if (SUCCEEDED(sender->get_Source(&raw)) && raw) {
        g_currentUrl = raw;
        CoTaskMemFree(raw);
        Log(L"Navigation: " + OriginOf(g_currentUrl));
    }
}

static void OnNavigationStarting(ICoreWebView2*,
                                 ICoreWebView2NavigationStartingEventArgs* args) {
    if (!args) return;
    LPWSTR raw = nullptr;
    if (FAILED(args->get_Uri(&raw)) || !raw) return;
    const std::wstring uri = raw;
    CoTaskMemFree(raw);

    const std::wstring lower = Lower(uri);
    if (IsHttpUrl(uri) || lower.rfind(L"about:", 0) == 0 ||
        lower.rfind(L"blob:", 0) == 0 ||
        lower.rfind(L"edge-error:", 0) == 0 ||
        lower.rfind(L"chrome-error:", 0) == 0) {
        return;
    }

    BOOL userInitiated = FALSE;
    args->get_IsUserInitiated(&userInitiated);
    args->put_Cancel(TRUE);
    Log(L"Navigation bloquee (schema non http): " + OriginOf(uri));

    if (userInitiated && IsExternalSchemeAllowed(uri)) {
        ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (userInitiated) {
        const size_t colon = lower.find(L':');
        Log(L"Navigation externe ignoree: " +
            (colon == std::wstring::npos ? std::wstring(L"<inconnu>")
                                         : lower.substr(0, colon)));
    }
}

static void OnNavigationCompleted(ICoreWebView2*,
                                  ICoreWebView2NavigationCompletedEventArgs* args) {
    if (!args) return;
    BOOL ok = FALSE;
    args->get_IsSuccess(&ok);
    if (ok) {
        g_processFailures = 0;
        return;
    }
    COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
    args->get_WebErrorStatus(&status);
    Log(L"Navigation echouee, statut=" + std::to_wstring((int)status));
}

static void OnProcessFailed(ICoreWebView2* sender,
                            ICoreWebView2ProcessFailedEventArgs* args) {
    if (!args) return;
    COREWEBVIEW2_PROCESS_FAILED_KIND kind =
        COREWEBVIEW2_PROCESS_FAILED_KIND_UNKNOWN_PROCESS_EXITED;
    args->get_ProcessFailedKind(&kind);
    Log(L"ProcessFailed kind=" + std::to_wstring((int)kind));

    if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
        Fatal(L"Le moteur WebView2 s'est arrete de facon inattendue.\n\n"
              L"ChatDesk va se fermer. Relancez-le pour reprendre.");
        return;
    }

    const DWORD now = GetTickCount();
    if (now - g_lastFailureTick > 60000) g_processFailures = 0;
    g_lastFailureTick = now;
    if (++g_processFailures > 3) {
        Fatal(L"Le moteur WebView2 plante de facon repetee.\n\n"
              L"Fermez ChatDesk, puis relancez-le. Si le probleme persiste, "
              L"reinstallez le runtime Microsoft Edge WebView2.");
        return;
    }

    if (sender == g_web && g_hwnd) {
        KillTimer(g_hwnd, kTimerReload);
        SetTimer(g_hwnd, kTimerReload, 1000, nullptr);
    } else if (sender) {
        sender->Reload();
    }
}

static void OnZoomFactorChanged(ICoreWebView2Controller* sender, IUnknown*) {
    if (!sender) return;
    ICoreWebView2* web = nullptr;
    if (FAILED(sender->get_CoreWebView2(&web)) || !web) return;
    if (web == g_web) {
        double zoom = 1.0;
        if (SUCCEEDED(sender->get_ZoomFactor(&zoom))) {
            g.zoom = zoom;
            ScheduleSaveState();
        }
    }
    web->Release();
}

static void OnWindowCloseRequested(ICoreWebView2* sender, IUnknown*) {
    CloseWebViewWindow(sender);
}

static void CallCdp(ICoreWebView2* web, const wchar_t* method, const wchar_t* params) {
    if (!web) return;
    auto* handler = new CdpHandler([](HRESULT hr, LPCWSTR result) -> HRESULT {
        (void)result;
        if (FAILED(hr)) LogHr(L"CDP", hr);
        return S_OK;
    });
    const HRESULT hr = web->CallDevToolsProtocolMethod(method, params, handler);
    handler->Release();
    if (FAILED(hr)) LogHr(L"CallDevToolsProtocolMethod", hr);
}

static void UpdateWindowTitle() {
    if (!g_hwnd) return;
    const std::wstring title =
        g.suspended ? (g.title + L" (suspendu)")
                    : (g_lastTitle.empty() ? g.title : g_lastTitle);
    SetWindowTextW(g_hwnd, title.c_str());
}

static void SetSuspended(bool suspended) {
    if (g.suspended == suspended) return;
    g.suspended = suspended;

    if (g_web) {
        if (suspended) {
            g_web->Stop();
            CallCdp(g_web, L"Page.setWebLifecycleState", L"{\"state\":\"frozen\"}");
        } else {
            CallCdp(g_web, L"Page.setWebLifecycleState", L"{\"state\":\"active\"}");
        }
    }
    if (g_ctrl) g_ctrl->put_IsVisible(suspended ? FALSE : TRUE);
    if (suspended) {
        RaiseSuspendOverlay();
        if (g_suspendButton && g_hwnd && IsWindowVisible(g_hwnd)) {
            SetFocus(g_suspendButton);
        }
    } else {
        if (g_suspendText) ShowWindow(g_suspendText, SW_HIDE);
        if (g_suspendButton) ShowWindow(g_suspendButton, SW_HIDE);
    }
    if (!suspended && g_ctrl) {
        g_ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    }
    UpdateWindowTitle();
    UpdateTrayTip();
    SaveState();
    Log(suspended ? L"Suspension de la page" : L"Reprise de la page");
}

static void RegisterEventHandlers(ICoreWebView2* web) {
    if (!web) return;
    EventRegistrationToken token{};

    auto* onPerm = new PermHandler(
        [](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args) -> HRESULT {
            OnPermissionRequested(args);
            return S_OK;
        });
    web->add_PermissionRequested(onPerm, &token);
    onPerm->Release();

    // Adblock : le filtre est toujours installe, le handler verifie g.adblock.
    // Le desactiver dans les reglages ne demande donc pas de recharger la page.
    const HRESULT fhr =
        web->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    if (FAILED(fhr)) LogHr(L"AddWebResourceRequestedFilter", fhr);
    auto* onRes = new ResourceHandler(
        [](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
            OnWebResourceRequested(args);
            return S_OK;
        });
    web->add_WebResourceRequested(onRes, &token);
    onRes->Release();

    auto* onProc = new ProcessHandler(
        [](ICoreWebView2* sender, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
            OnProcessFailed(sender, args);
            return S_OK;
        });
    web->add_ProcessFailed(onProc, &token);
    onProc->Release();

    auto* onWinClose = new WinCloseHandler(
        [](ICoreWebView2* sender, IUnknown* args) -> HRESULT {
            OnWindowCloseRequested(sender, args);
            return S_OK;
        });
    web->add_WindowCloseRequested(onWinClose, &token);
    onWinClose->Release();

    auto* onTitle = new TitleHandler(
        [](ICoreWebView2* sender, IUnknown* args) -> HRESULT {
            OnTitleChanged(sender, args);
            return S_OK;
        });
    web->add_DocumentTitleChanged(onTitle, &token);
    onTitle->Release();

    auto* onSource = new SourceHandler(
        [](ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs* args) -> HRESULT {
            OnSourceChanged(sender, args);
            return S_OK;
        });
    web->add_SourceChanged(onSource, &token);
    onSource->Release();

    auto* onNavStart = new NavStartHandler(
        [](ICoreWebView2* sender, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
            OnNavigationStarting(sender, args);
            return S_OK;
        });
    web->add_NavigationStarting(onNavStart, &token);
    onNavStart->Release();

    auto* onNavDone = new NavDoneHandler(
        [](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
            OnNavigationCompleted(sender, args);
            return S_OK;
        });
    web->add_NavigationCompleted(onNavDone, &token);
    onNavDone->Release();

    // ICoreWebView2_24 : ajoute en 2024, absent des runtimes anciens. Si absent,
    // l'app continue normalement (juste pas de toast).
    ICoreWebView2_24* web24 = nullptr;
    if (SUCCEEDED(web->QueryInterface(__uuidof(ICoreWebView2_24), (void**)&web24)) && web24) {
        auto* onNotif = new NotifHandler(
            [](ICoreWebView2*, ICoreWebView2NotificationReceivedEventArgs* args) -> HRESULT {
                OnNotificationReceived(args);
                return S_OK;
            });
        EventRegistrationToken notifToken{};
        web24->add_NotificationReceived(onNotif, &notifToken);
        onNotif->Release();
        web24->Release();
    }

    // ICoreWebView2_4 : telechargements. Absent des runtimes anciens, l'app
    // continue simplement sans dialogue "Enregistrer sous".
    ICoreWebView2_4* web4 = nullptr;
    if (SUCCEEDED(web->QueryInterface(__uuidof(ICoreWebView2_4), (void**)&web4)) && web4) {
        auto* onDownload = new DownloadHandler(
            [](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) -> HRESULT {
                OnDownloadStarting(args);
                return S_OK;
            });
        EventRegistrationToken downloadToken{};
        web4->add_DownloadStarting(onDownload, &downloadToken);
        onDownload->Release();
        web4->Release();
    }
}

// ------------------------------------------------------------------ WebView2
typedef HRESULT(STDAPICALLTYPE* PFN_CreateEnv)(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);

static void Fatal(const std::wstring& msg) {
    Log(L"FATAL: " + msg);
    if (g_hwnd) KillTimer(g_hwnd, kTimerInit);
    if (!g_fatalShown) {
        g_fatalShown = true;
        MessageBoxW(g_hwnd, msg.c_str(), L"ChatDesk", MB_ICONERROR | MB_OK);
    }
    g.quitting = true;
    if (g_hwnd && IsWindow(g_hwnd)) {
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    } else {
        PostQuitMessage(0);
    }
}

static void ApplyWebSettingsFor(ICoreWebView2* web) {
    if (!web) return;
    ICoreWebView2Settings* settings = nullptr;
    if (FAILED(web->get_Settings(&settings)) || !settings) return;

    settings->put_IsStatusBarEnabled(FALSE);
    settings->put_AreDevToolsEnabled(FALSE);
    settings->put_AreDefaultContextMenusEnabled(TRUE);
    settings->put_IsZoomControlEnabled(TRUE);
    settings->put_IsBuiltInErrorPageEnabled(TRUE);
    settings->put_AreHostObjectsAllowed(FALSE);
    settings->put_IsWebMessageEnabled(FALSE);
    settings->Release();

    if (g.userAgent.empty()) return;
    ICoreWebView2Settings2* settings2 = nullptr;
    if (SUCCEEDED(web->QueryInterface(__uuidof(ICoreWebView2Settings2),
                                      (void**)&settings2)) &&
        settings2) {
        settings2->put_UserAgent(g.userAgent.c_str());
        settings2->Release();
    }
}

static void ApplyWebSettings() { ApplyWebSettingsFor(g_web); }

// ------------------------------------------------------------------ popups
// Facebook (et la plupart des sites) ouvre des fenetres : connexion "Continuer
// avec Facebook", visionneuse de photos, chat... Les faire naviguer a la place
// de la page principale casserait le parcours. On cree donc une vraie fenetre
// WebView2, dans le meme profil (memes cookies, meme session).
struct PopupWin {
    HWND hwnd = nullptr;
    ICoreWebView2Controller* ctrl = nullptr;
    ICoreWebView2* web = nullptr;
};

static const wchar_t* kPopupClass = L"ChatDeskPopupWindow";
static std::vector<std::shared_ptr<PopupWin>> g_popups;

static bool SetPopupTitle(ICoreWebView2* web, const std::wstring& title) {
    for (auto& p : g_popups) {
        if (p->web == web) {
            if (p->hwnd && IsWindow(p->hwnd)) {
                SetWindowTextW(p->hwnd, title.c_str());
            }
            return true;
        }
    }
    return false;
}

static void CleanupPopup(PopupWin* p) {
    if (!p) return;
    if (p->ctrl) {
        p->ctrl->Close();
        p->ctrl->Release();
        p->ctrl = nullptr;
    }
    if (p->web) {
        p->web->Release();
        p->web = nullptr;
    }
    p->hwnd = nullptr;
}

// Appele par window.close() cote page. La fenetre principale quitte ; une
// popup est detruite proprement, sans laisser de HWND vide.
static void CloseWebViewWindow(ICoreWebView2* web) {
    if (!web) return;
    if (web == g_web) {
        g.quitting = true;
        if (g_hwnd && IsWindow(g_hwnd)) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        return;
    }
    std::shared_ptr<PopupWin> target;
    for (auto& p : g_popups) {
        if (p->web == web) {
            target = p;
            break;
        }
    }
    if (target && target->hwnd && IsWindow(target->hwnd)) {
        DestroyWindow(target->hwnd);
    }
}

static LRESULT CALLBACK PopupProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* p = (PopupWin*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_SIZE:
            if (p && p->ctrl) {
                RECT rc;
                GetClientRect(hwnd, &rc);
                p->ctrl->put_Bounds(rc);
            }
            return 0;
        case WM_SETFOCUS:
            if (p && p->ctrl) p->ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (p) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                // Garde une reference pendant le nettoyage : sinon erase()
                // peut detruire l'objet avant CleanupPopup(p).
                std::shared_ptr<PopupWin> keep;
                for (size_t i = 0; i < g_popups.size(); ++i) {
                    if (g_popups[i].get() == p) {
                        keep = g_popups[i];
                        g_popups.erase(g_popups.begin() + (long)i);
                        break;
                    }
                }
                CleanupPopup(p);
                Log(L"Popup: fermee");
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void EnsurePopupClass() {
    static bool done = false;
    if (done) return;
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = PopupProc;
    wc.hInstance     = g_inst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(32, 33, 36));
    wc.lpszClassName = kPopupClass;
    wc.hIcon         = g_icon;
    wc.hIconSm       = g_icon;
    RegisterClassExW(&wc);
    done = true;
}

static void OpenPopupWindow(ICoreWebView2* sender,
                            ICoreWebView2NewWindowRequestedEventArgs* args);

// Popups + micro/camera/notifications : cable pour la fenetre principale comme
// pour chaque fenetre secondaire.
static void AttachWebHandlers(ICoreWebView2* web) {
    if (!web) return;
    EventRegistrationToken token{};
    auto* onNew = new NewWinHandler(
        [](ICoreWebView2* sender, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
            OpenPopupWindow(sender, args);
            return S_OK;
        });
    web->add_NewWindowRequested(onNew, &token);
    onNew->Release();
    RegisterEventHandlers(web);
}

// Repli : si la fenetre n'a pas pu etre creee, on garde l'ancien comportement
// (la page courante navigue vers le lien).
static void PopupFallback(ICoreWebView2* sender, ICoreWebView2NewWindowRequestedEventArgs* args) {
    LPWSTR uri = nullptr;
    if (SUCCEEDED(args->get_Uri(&uri)) && uri && sender) {
        args->put_Handled(TRUE);
        sender->Navigate(uri);
    }
    if (uri) CoTaskMemFree(uri);
}

static void OpenPopupWindow(ICoreWebView2* sender,
                            ICoreWebView2NewWindowRequestedEventArgs* args) {
    if (!g_env) {
        PopupFallback(sender, args);
        return;
    }

    EnsurePopupClass();
    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, kPopupClass, g.title.c_str(), WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, 1000, 780, nullptr, nullptr, g_inst,
                                nullptr);
    if (!hwnd) {
        PopupFallback(sender, args);
        return;
    }

    auto p = std::make_shared<PopupWin>();
    p->hwnd = hwnd;
    g_popups.push_back(p);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)p.get());
    ShowWindow(hwnd, SW_SHOWNORMAL);
    Log(L"Popup: fenetre creee");

    ICoreWebView2Deferral* deferral = nullptr;
    const HRESULT dhr = args->GetDeferral(&deferral);
    if (FAILED(dhr) || !deferral) {
        LogHr(L"Popup: GetDeferral", dhr);
        PopupFallback(sender, args);
        DestroyWindow(hwnd);
        return;
    }
    args->AddRef();

    // Un seul chemin de fin : evite double Complete/Release si le runtime
    // appelle le handler apres un echec synchrone de CreateController.
    auto finished = std::make_shared<bool>(false);
    auto finish = [deferral, args, finished]() {
        if (*finished) return;
        *finished = true;
        deferral->Complete();
        deferral->Release();
        args->Release();
    };

    auto* onCtrl = new CtrlHandler([p, args, finished, finish](
                                       HRESULT hr, ICoreWebView2Controller* ctrl) -> HRESULT {
        if (*finished) {
            if (ctrl) {
                ctrl->Close();
                ctrl->Release();
            }
            return S_OK;
        }
        if (FAILED(hr) || !ctrl) {
            LogHr(L"Popup: CreateCoreWebView2Controller", hr);
            if (ctrl) {
                ctrl->Close();
                ctrl->Release();
            }
            finish();
            if (p->hwnd && IsWindow(p->hwnd)) DestroyWindow(p->hwnd);
            return hr;
        }

        // La fenetre a ete fermee pendant l'initialisation : on ne garde pas
        // un controleur orphelin et on ne touche plus au HWND.
        if (!p->hwnd || !IsWindow(p->hwnd)) {
            Log(L"Popup: fenetre fermee pendant l'initialisation");
            ctrl->Close();
            ctrl->Release();
            finish();
            return S_OK;
        }

        ctrl->AddRef();
        p->ctrl = ctrl;
        if (FAILED(ctrl->get_CoreWebView2(&p->web)) || !p->web) {
            LogHr(L"Popup: get_CoreWebView2", E_FAIL);
            finish();
            if (p->hwnd && IsWindow(p->hwnd)) DestroyWindow(p->hwnd);
            return E_FAIL;
        }

        ApplyWebSettingsFor(p->web);
        AttachWebHandlers(p->web);

        ctrl->put_IsVisible(TRUE);
        RECT rc;
        GetClientRect(p->hwnd, &rc);
        ctrl->put_Bounds(rc);

        args->put_NewWindow(p->web);
        args->put_Handled(TRUE);
        finish();
        return S_OK;
    });

    const HRESULT chr = g_env->CreateCoreWebView2Controller(hwnd, onCtrl);
    onCtrl->Release();
    if (FAILED(chr)) {
        LogHr(L"Popup: CreateCoreWebView2Controller (sync)", chr);
        finish();
        if (IsWindow(hwnd)) DestroyWindow(hwnd);
    }
}

static void CloseAllPopups() {
    while (!g_popups.empty()) {
        auto p = g_popups.back();
        HWND ph = p->hwnd;
        if (ph && IsWindow(ph)) {
            const size_t before = g_popups.size();
            DestroyWindow(ph);
            if (g_popups.size() == before) {
                g_popups.pop_back();
                CleanupPopup(p.get());
            }
        } else {
            g_popups.pop_back();
            CleanupPopup(p.get());
        }
    }
}

static void InitWebView() {
    HMODULE loader = LoadLibraryW(L"WebView2Loader.dll");
    PFN_CreateEnv createEnv =
        loader ? (PFN_CreateEnv)GetProcAddress(loader, "CreateCoreWebView2EnvironmentWithOptions")
               : nullptr;
    if (!createEnv) {
        Fatal(L"WebView2Loader.dll est introuvable ou invalide.\n\n"
              L"Gardez-le dans le meme dossier que ChatDesk.exe.");
        return;
    }

    const std::wstring profileDir = ProfileDir();
    if (!DirWritable(profileDir)) {
        Fatal(L"Le dossier de session n'est pas accessible en ecriture :\n\n" + profileDir +
              L"\n\nSans lui, les comptes ne seraient pas enregistres. "
              L"L'app s'arrete pour eviter de perdre la connexion.");
        g.quitting = true;  // ne pas se retrouver cache dans le tray
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        return;
    }

    auto* onEnv = new EnvHandler([profileDir](HRESULT hr, ICoreWebView2Environment* env)
                                     -> HRESULT {
        if (FAILED(hr) || !env) {
            Fatal(L"Impossible d'initialiser WebView2.\n\n"
                  L"Installez le runtime Microsoft Edge WebView2.");
            return hr;
        }

        auto* onCtrl = new CtrlHandler([](HRESULT hr2, ICoreWebView2Controller* ctrl) -> HRESULT {
            if (FAILED(hr2) || !ctrl) {
                Fatal(L"Impossible de creer la vue WebView2.");
                return hr2;
            }
            g_ctrl = ctrl;
            g_ctrl->AddRef();

            if (FAILED(g_ctrl->get_CoreWebView2(&g_web)) || !g_web) {
                Fatal(L"WebView2 : CoreWebView2 indisponible.");
                return E_FAIL;
            }

            // Fond sombre pendant le chargement.
            ICoreWebView2Controller2* ctrl2 = nullptr;
            if (SUCCEEDED(g_ctrl->QueryInterface(__uuidof(ICoreWebView2Controller2),
                                                 (void**)&ctrl2)) && ctrl2) {
                ctrl2->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{255, 32, 33, 36});
                ctrl2->Release();
            }

            ApplyWebSettings();
            AttachWebHandlers(g_web);

            auto* onZoom = new ZoomHandler(
                [](ICoreWebView2Controller* sender, IUnknown* args) -> HRESULT {
                    OnZoomFactorChanged(sender, args);
                    return S_OK;
                });
            EventRegistrationToken zoomToken{};
            g_ctrl->add_ZoomFactorChanged(onZoom, &zoomToken);
            onZoom->Release();

            g_ctrl->put_IsVisible(TRUE);
            ResizeWebView();
            g_ctrl->put_ZoomFactor(g.zoom);
            g_web->Navigate(g.url.c_str());
            if (g_hwnd) KillTimer(g_hwnd, kTimerInit);

            if (g.suspended) {
                g_ctrl->put_IsVisible(FALSE);
                CallCdp(g_web, L"Page.setWebLifecycleState", L"{\"state\":\"frozen\"}");
                RaiseSuspendOverlay();
                UpdateWindowTitle();
            }
            return S_OK;
        });
        if (g_env) g_env->Release();
        g_env = env;
        g_env->AddRef();
        const HRESULT chr = env->CreateCoreWebView2Controller(g_hwnd, onCtrl);
        onCtrl->Release();
        if (FAILED(chr)) {
            LogHr(L"CreateCoreWebView2Controller", chr);
            Fatal(L"Impossible de creer la vue WebView2.");
        }
        return S_OK;
    });

    const HRESULT ehr = createEnv(nullptr, profileDir.c_str(), nullptr, onEnv);
    onEnv->Release();
    if (FAILED(ehr)) {
        LogHr(L"CreateCoreWebView2EnvironmentWithOptions", ehr);
        Fatal(L"Impossible de demarrer le moteur WebView2.\n\n"
              L"Verifiez que le runtime Microsoft Edge WebView2 est installe.");
        return;
    }

    // Filet de securite : si le runtime ne repond jamais (installation
    // corrompue, blocage), l'app ne reste pas indefiniment sur une fenetre vide.
    if (g_hwnd) SetTimer(g_hwnd, kTimerInit, 45000, nullptr);
}

static std::vector<std::wstring> ListProfiles() {
    std::vector<std::wstring> out;
    const std::wstring dir = AppRoot() + L"\\profiles";
    CreateDirectoryW(dir.c_str(), nullptr);

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                fd.cFileName[0] != L'.') {
                out.push_back(fd.cFileName);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Un seul WebView actif : on ferme proprement l'ancien avant d'en creer un
// nouveau. Les popups et l'ancien profil sont liberes.
static void ReloadWebView() {
    if (g_shuttingDown) return;
    Log(L"Reload WebView (profil/url)");

    CloseAllPopups();
    if (g_web) { g_web->Release(); g_web = nullptr; }
    if (g_ctrl) { g_ctrl->Close(); g_ctrl->Release(); g_ctrl = nullptr; }
    if (g_env) { g_env->Release(); g_env = nullptr; }

    g_currentUrl.clear();
    g_lastTitle.clear();
    g_processFailures = 0;
    g_grantedOrigins.clear();
    g.suspended = false;
    if (g_suspendText) ShowWindow(g_suspendText, SW_HIDE);
    if (g_suspendButton) ShowWindow(g_suspendButton, SW_HIDE);
    if (g_hwnd) SetWindowTextW(g_hwnd, g.title.c_str());
    UpdateTrayTip();

    InitWebView();
}

// Changement d'URL dans le meme profil : on garde la session et on navigue.
static void NavigateToConfiguredUrl() {
    if (!g_web) {
        InitWebView();
        return;
    }
    if (g.suspended) SetSuspended(false);

    g_currentUrl = g.url;
    g_lastTitle.clear();
    UpdateWindowTitle();
    UpdateTrayTip();
    Log(L"Navigation vers la nouvelle URL");
    g_web->Navigate(g.url.c_str());
}

static void SetProfile(const std::wstring& name) {
    const std::wstring profile =
        (name.empty() || name == L"auto") ? L"" : Sanitize(name);
    if (profile == g.profile) return;

    g.profile = profile;
    IniSave(ConfigPath(), L"profile", g.profile);
    Log(L"Profil actif: " + (g.profile.empty() ? L"auto" : g.profile));
    ReloadWebView();
}

// ------------------------------------------------------------------ reglages
static const wchar_t* kSettingsClass = L"ChatDeskSettingsWindow";

static HWND MakeControl(HWND parent, const wchar_t* cls, const wchar_t* text,
                        DWORD style, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h,
                             parent, (HMENU)(INT_PTR)id, g_inst, nullptr);
    if (c && g_settingsFont) {
        SendMessageW(c, WM_SETFONT, (WPARAM)g_settingsFont, TRUE);
    }
    return c;
}

static void ApplySettingsFromUi() {
    if (!g_settingsHwnd) return;

    wchar_t buf[4096];
    auto text = [&](HWND h) {
        buf[0] = 0;
        GetWindowTextW(h, buf, (int)(sizeof(buf) / sizeof(buf[0])));
        return std::wstring(buf);
    };
    auto checked = [](HWND h) {
        return SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED;
    };

    std::wstring url = text(g_setCtl.url);
    NormalizeUrl(url);
    if (!IsHttpUrl(url)) {
        MessageBoxW(g_settingsHwnd,
                    L"L'URL doit commencer par http:// ou https://.",
                    L"ChatDesk - Reglages", MB_ICONWARNING | MB_OK);
        return;
    }

    std::wstring title = text(g_setCtl.title);
    if (title.empty()) title = L"ChatDesk";

    std::wstring profile = text(g_setCtl.profile);
    if (profile == L"auto") {
        profile.clear();
    } else {
        profile = Sanitize(profile);
    }

    int zoomPct = (int)wcstol(text(g_setCtl.zoom).c_str(), nullptr, 10);
    zoomPct = std::max(25, std::min(500, zoomPct));

    // En mode "auto", le dossier de session suit l'hote : changer de service
    // doit donc recreer le WebView, sinon deux sites partageraient la meme
    // session. Avec un profil nomme, l'URL peut changer sans rechargement.
    const bool hostChanged = profile.empty() && (HostOf(url) != HostOf(g.url));
    const bool profileChanged = (profile != g.profile) || hostChanged;
    const bool urlChanged = (url != g.url);

    g.url = url;
    g.title = title;
    g.profile = profile;
    g.closeToTray = checked(g_setCtl.closeTray);
    g.alwaysOnTop = checked(g_setCtl.onTop);
    g.allowMic = checked(g_setCtl.mic);
    g.allowCam = checked(g_setCtl.cam);
    g.allowNotif = checked(g_setCtl.notif);
    g.permissionPrompt = checked(g_setCtl.prompt);
    g.adblock = checked(g_setCtl.adblock);

    const std::wstring cfg = ConfigPath();
    IniSave(cfg, L"url", g.url);
    IniSave(cfg, L"title", g.title);
    IniSave(cfg, L"profile", g.profile);
    IniSave(cfg, L"close_to_tray", g.closeToTray ? L"1" : L"0");
    IniSave(cfg, L"allow_microphone", g.allowMic ? L"1" : L"0");
    IniSave(cfg, L"allow_camera", g.allowCam ? L"1" : L"0");
    IniSave(cfg, L"allow_notifications", g.allowNotif ? L"1" : L"0");
    IniSave(cfg, L"permission_prompt", g.permissionPrompt ? L"1" : L"0");
    IniSave(cfg, L"adblock", g.adblock ? L"1" : L"0");

    SetZoom((double)zoomPct / 100.0);
    ApplyAlwaysOnTop();
    UpdateWindowTitle();
    UpdateTrayTip();
    SaveState();

    Log(L"Reglages appliques | profil=" + (g.profile.empty() ? L"auto" : g.profile) +
        L" | adblock=" + (g.adblock ? L"1" : L"0"));

    HWND old = g_settingsHwnd;
    DestroyWindow(old);

    // Changer de profil impose une nouvelle session (dossier de donnees
    // distinct). Changer seulement l'URL garde la session et recharge la page :
    // c'est plus leger et cela evite de recreer le moteur WebView2.
    if (profileChanged) {
        ReloadWebView();
    } else if (urlChanged) {
        NavigateToConfiguredUrl();
    }
}

static LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case kSetApply:
                case IDOK:
                    ApplySettingsFromUi();
                    return 0;
                case kSetCancel:
                case IDCANCEL:
                    DestroyWindow(hwnd);
                    return 0;
                case kSetOpenConfig:
                    ShellExecuteW(nullptr, L"open", ConfigPath().c_str(), nullptr,
                                  nullptr, SW_SHOWNORMAL);
                    return 0;
                case kSetOpenLogs:
                    ShellExecuteW(nullptr, L"open", LogPath().c_str(), nullptr,
                                  nullptr, SW_SHOWNORMAL);
                    return 0;
                default:
                    break;
            }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (g_settingsHwnd == hwnd) g_settingsHwnd = nullptr;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void CreateSettingsControls(HWND hwnd) {
    const int xLabel = 16;
    const int xCtrl  = 180;
    const int wCtrl  = 340;
    const int hEdit  = 24;
    const int row    = 30;
    int y = 16;

    auto label = [&](const wchar_t* text, int yy) {
        MakeControl(hwnd, L"STATIC", text, SS_LEFT, xLabel, yy + 4, 155, 20, 0);
    };
    auto edit = [&](const wchar_t* value, int yy, int id, DWORD extra = 0) {
        HWND h = MakeControl(hwnd, L"EDIT", value,
                             WS_TABSTOP | ES_AUTOHSCROLL | extra, xCtrl, yy, wCtrl,
                             hEdit, id);
        return h;
    };

    label(L"URL du service", y);
    g_setCtl.url = edit(g.url.c_str(), y, kSetUrl);
    y += row;

    label(L"Titre", y);
    g_setCtl.title = edit(g.title.c_str(), y, kSetTitle);
    y += row;

    label(L"Profil", y);
    g_setCtl.profile = MakeControl(
        hwnd, L"COMBOBOX", L"",
        WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWN | CBS_AUTOHSCROLL, xCtrl, y, wCtrl,
        200, kSetProfile);
    SendMessageW(g_setCtl.profile, CB_ADDSTRING, 0, (LPARAM)L"auto");
    for (const std::wstring& p : ListProfiles()) {
        SendMessageW(g_setCtl.profile, CB_ADDSTRING, 0, (LPARAM)p.c_str());
    }
    SetWindowTextW(g_setCtl.profile, g.profile.empty() ? L"auto" : g.profile.c_str());
    y += row;

    label(L"Zoom (%)", y);
    wchar_t zoomBuf[16];
    swprintf(zoomBuf, 16, L"%d", (int)(g.zoom * 100.0 + 0.5));
    g_setCtl.zoom = edit(zoomBuf, y, kSetZoom, ES_NUMBER);
    y += row + 6;

    auto check = [&](const wchar_t* text, bool value, int id) {
        HWND h = MakeControl(hwnd, L"BUTTON", text,
                             WS_TABSTOP | BS_AUTOCHECKBOX, xLabel, y, 500, 22, id);
        SendMessageW(h, BM_SETCHECK, value ? BST_CHECKED : BST_UNCHECKED, 0);
        y += 26;
        return h;
    };

    g_setCtl.closeTray = check(L"Fermer dans la zone de notification", g.closeToTray, kSetCloseTray);
    g_setCtl.onTop = check(L"Toujours au premier plan", g.alwaysOnTop, kSetOnTop);
    g_setCtl.mic = check(L"Autoriser le microphone", g.allowMic, kSetMic);
    g_setCtl.cam = check(L"Autoriser la camera", g.allowCam, kSetCam);
    g_setCtl.notif = check(L"Autoriser les notifications", g.allowNotif, kSetNotif);
    g_setCtl.prompt = check(L"Demander confirmation pour micro/camera", g.permissionPrompt, kSetPrompt);
    g_setCtl.adblock = check(L"Bloqueur de publicites", g.adblock, kSetAdblock);

    MakeControl(hwnd, L"STATIC",
                L"Profil : tape un nom pour le creer. Un seul service est actif a la fois.",
                SS_LEFT, xLabel, y, 520, 20, 0);
    y += 26;
    MakeControl(hwnd, L"STATIC", L"Adblock : liste optionnelle adblock.txt a cote de l'exe.",
                SS_LEFT, xLabel, y, 520, 20, 0);
    y += 30;

    MakeControl(hwnd, L"BUTTON", L"Appliquer",
                WS_TABSTOP | BS_DEFPUSHBUTTON, xLabel, y, 100, 30, kSetApply);
    MakeControl(hwnd, L"BUTTON", L"Annuler",
                WS_TABSTOP | BS_PUSHBUTTON, xLabel + 110, y, 100, 30, kSetCancel);
    MakeControl(hwnd, L"BUTTON", L"Ouvrir config",
                WS_TABSTOP | BS_PUSHBUTTON, xLabel + 220, y, 120, 30, kSetOpenConfig);
    MakeControl(hwnd, L"BUTTON", L"Ouvrir journal",
                WS_TABSTOP | BS_PUSHBUTTON, xLabel + 350, y, 120, 30, kSetOpenLogs);
}

static void ShowSettings() {
    if (g_settingsHwnd && IsWindow(g_settingsHwnd)) {
        SetForegroundWindow(g_settingsHwnd);
        return;
    }

    static bool classReady = false;
    if (!classReady) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = SettingsProc;
        wc.hInstance = g_inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = kSettingsClass;
        wc.hIcon = g_icon;
        wc.hIconSm = g_icon;
        RegisterClassExW(&wc);
        classReady = true;
    }

    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        g_settingsFont = CreateFontIndirectW(&ncm.lfMessageFont);
    }

    RECT rc{0, 0, 540, 440};
    AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE,
                       WS_EX_CONTROLPARENT);
    const int ww = rc.right - rc.left;
    const int wh = rc.bottom - rc.top;

    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    if (g_hwnd) {
        RECT pr{};
        GetWindowRect(g_hwnd, &pr);
        x = pr.left + ((pr.right - pr.left) - ww) / 2;
        y = pr.top + ((pr.bottom - pr.top) - wh) / 2;
    }

    HWND hwnd = CreateWindowExW(
        WS_EX_CONTROLPARENT, kSettingsClass, L"ChatDesk - Reglages",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, x, y, ww, wh,
        g_hwnd, nullptr, g_inst, nullptr);
    if (!hwnd) {
        if (g_settingsFont) {
            DeleteObject(g_settingsFont);
            g_settingsFont = nullptr;
        }
        MessageBoxW(g_hwnd, L"Impossible d'ouvrir les reglages.", L"ChatDesk",
                    MB_ICONERROR | MB_OK);
        return;
    }

    g_settingsHwnd = hwnd;
    CreateSettingsControls(hwnd);
    EnableWindow(g_hwnd, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);

    MSG msg;
    while (IsWindow(hwnd)) {
        const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
        if (got <= 0) {
            // Quitter depuis le tray pendant que les reglages sont ouverts :
            // on ne doit pas avaler WM_QUIT, sinon la boucle principale
            // attendrait un message qui n'arrivera jamais.
            if (got == 0) PostQuitMessage((int)msg.wParam);
            break;
        }
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (g_hwnd) {
        EnableWindow(g_hwnd, TRUE);
        SetForegroundWindow(g_hwnd);
    }
    if (g_settingsFont) {
        DeleteObject(g_settingsFont);
        g_settingsFont = nullptr;
    }
    g_settingsHwnd = nullptr;
}

static void LayoutSuspendOverlay() {
    if (!g_hwnd) return;
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    const int tw = std::max(320, (w * 3) / 4);
    const int th = 120;
    const int tx = (w - tw) / 2;
    const int ty = std::max(20, (h - th) / 2 - 30);
    if (g_suspendText) MoveWindow(g_suspendText, tx, ty, tw, th, TRUE);
    if (g_suspendButton) {
        MoveWindow(g_suspendButton, (w - 150) / 2, ty + th + 14, 150, 38, TRUE);
    }
}

// La WebView est un enfant de la fenetre principale, creee apres l'overlay :
// il faut la remettre au premier plan pour que le message de suspension soit
// visible au-dessus de la page (qui est masquee pendant la suspension).
static void RaiseSuspendOverlay() {
    if (g_suspendText) {
        SetWindowPos(g_suspendText, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        ShowWindow(g_suspendText, SW_SHOW);
    }
    if (g_suspendButton) {
        SetWindowPos(g_suspendButton, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        ShowWindow(g_suspendButton, SW_SHOW);
    }
}

static void CreateSuspendOverlay() {
    if (!g_hwnd) return;

    g_suspendFont = CreateFontW(
        -22, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    g_suspendText = CreateWindowExW(
        0, L"STATIC",
        L"ChatDesk est suspendu.\n\n"
        L"La page est gelee pour economiser le processeur et les donnees.",
        WS_CHILD | SS_CENTER | SS_CENTERIMAGE, 0, 0, 0, 0, g_hwnd, nullptr, g_inst,
        nullptr);
    if (g_suspendText && g_suspendFont) {
        SendMessageW(g_suspendText, WM_SETFONT, (WPARAM)g_suspendFont, TRUE);
    }

    g_suspendButton = CreateWindowExW(
        0, L"BUTTON", L"Reprendre", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0,
        g_hwnd, (HMENU)(INT_PTR)kMenuSuspend, g_inst, nullptr);
    if (g_suspendButton && g_suspendFont) {
        SendMessageW(g_suspendButton, WM_SETFONT, (WPARAM)g_suspendFont, TRUE);
    }

    if (g_suspendText) ShowWindow(g_suspendText, SW_HIDE);
    if (g_suspendButton) ShowWindow(g_suspendButton, SW_HIDE);
    LayoutSuspendOverlay();
}

// ------------------------------------------------------------------ fenetre : proc
static bool SystemUsesDarkTheme() {
    HKEY k = nullptr;
    DWORD light = 1, sz = sizeof(light);
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0,
                      KEY_READ, &k) == ERROR_SUCCESS) {
        RegQueryValueExW(k, L"AppsUseLightTheme", nullptr, nullptr, (LPBYTE)&light, &sz);
        RegCloseKey(k);
    }
    return light == 0;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            BOOL dark = SystemUsesDarkTheme() ? TRUE : FALSE;
            DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
            return 0;
        }
        case WM_SIZE:
            if (wp == SIZE_MAXIMIZED) g.maximized = true;
            else if (wp == SIZE_RESTORED) g.maximized = false;
            ResizeWebView();
            LayoutSuspendOverlay();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = (MINMAXINFO*)lp;
            mmi->ptMinTrackSize.x = 640;
            mmi->ptMinTrackSize.y = 480;
            return 0;
        }
        case WM_DPICHANGED: {
            RECT* r = (RECT*)lp;
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left,
                         r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            ResizeWebView();
            LayoutSuspendOverlay();
            return 0;
        }
        case WM_SETTINGCHANGE: {
            BOOL dark = SystemUsesDarkTheme() ? TRUE : FALSE;
            DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
            return 0;
        }
        case WM_TIMER:
            if (wp == kTimerSaveState) {
                KillTimer(hwnd, kTimerSaveState);
                SaveState();
                return 0;
            }
            if (wp == kTimerReload) {
                KillTimer(hwnd, kTimerReload);
                if (g_web) {
                    Log(L"Reload apres ProcessFailed");
                    g_web->Reload();
                }
                return 0;
            }
            if (wp == kTimerInit) {
                KillTimer(hwnd, kTimerInit);
                if (!g_web && !g.quitting) {
                    Fatal(L"WebView2 n'a pas demarre dans le delai imparti.\n\n"
                          L"Fermez ChatDesk, verifiez que le runtime Microsoft Edge "
                          L"WebView2 est installe, puis relancez l'application.");
                }
                return 0;
            }
            break;
        case WM_SETFOCUS:
            if (g_ctrl) g_ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
            return 0;
        case WM_TRAY:
            switch (LOWORD(lp)) {
                case WM_LBUTTONUP:
                case NIN_SELECT:
                case NIN_KEYSELECT:
                    ToggleWindow();
                    break;
                case WM_RBUTTONUP:
                case WM_CONTEXTMENU:
                    ShowTrayMenu();
                    break;
                case NIN_BALLOONUSERCLICK:  // clic sur le toast de notification
                    ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE
                                                   : (g.maximized ? SW_SHOWMAXIMIZED
                                                                  : SW_SHOWNORMAL));
                    SetForegroundWindow(hwnd);
                    if (g_ctrl) {
                        g_ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
                    }
                    break;
                default: break;
            }
            return 0;
        case WM_HOTKEY:
            if ((int)wp == kHotkeyId) ToggleWindow();
            else if ((int)wp == kHotkeySuspendId) SetSuspended(!g.suspended);
            return 0;
        case WM_COMMAND:
            if (LOWORD(wp) == kMenuSuspend) {
                SetSuspended(!g.suspended);
                return 0;
            }
            if (LOWORD(wp) == kMenuSettings) {
                ShowSettings();
                return 0;
            }
            break;
        case WM_CTLCOLORSTATIC:
            if ((HWND)lp == g_suspendText) {
                HDC dc = (HDC)wp;
                SetTextColor(dc, RGB(235, 235, 235));
                SetBkColor(dc, RGB(32, 33, 36));
                return (LRESULT)GetStockObject(BLACK_BRUSH);
            }
            break;
        case WM_PROMPT_PERMISSION:
            HandlePendingPermissionPrompts();
            return 0;
        case WM_PROMPT_DOWNLOAD:
            HandlePendingDownloads();
            return 0;
        case WM_QUERYENDSESSION:
            SaveState();
            return TRUE;
        case WM_CLOSE:
            // Si l'icone tray n'existe pas, masquer la fenetre la rendrait
            // inaccessible : on quitte.
            if (g.closeToTray && !g.quitting && g.trayAdded) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            g_shuttingDown = true;
            SaveState();
            KillTimer(hwnd, kTimerSaveState);
            KillTimer(hwnd, kTimerReload);
            KillTimer(hwnd, kTimerInit);
            UnregisterHotKey(hwnd, kHotkeyId);
            UnregisterHotKey(hwnd, kHotkeySuspendId);
            RemoveTrayIcon();
            AbortPendingPrompts();
            CloseAllPopups();
            if (g_web) { g_web->Release(); g_web = nullptr; }
            if (g_ctrl) { g_ctrl->Close(); g_ctrl->Release(); g_ctrl = nullptr; }
            if (g_env) { g_env->Release(); g_env = nullptr; }
            if (g_suspendFont) {
                DeleteObject(g_suspendFont);
                g_suspendFont = nullptr;
            }
            g_suspendText = nullptr;
            g_suspendButton = nullptr;
            if (g_blockedCount) {
                Log(L"Adblock: " + std::to_wstring(g_blockedCount) +
                    L" requete(s) bloquee(s) sur la session");
            }
            Log(L"Arret propre");
            PostQuitMessage(0);
            return 0;
        default:
            if (g_taskbarCreated && msg == g_taskbarCreated) {
                g.trayAdded = false;
                AddTrayIcon();
                return 0;
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------ main
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    g_inst = inst;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Instance unique : on reveille la fenetre existante.
    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(kWndClass, nullptr)) {
            ShowWindow(existing, IsIconic(existing) ? SW_RESTORE : SW_SHOW);
            SetForegroundWindow(existing);
        }
        return 0;
    }

    LoadConfig();
    LoadState();
    LoadAdblockRules();

    g_icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = inst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(32, 33, 36));
    wc.lpszClassName = kWndClass;
    wc.hIcon         = g_icon;
    wc.hIconSm       = g_icon;
    RegisterClassExW(&wc);

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    int w = 1280, h = 860;
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (g.rect.right > g.rect.left) {
        x = g.rect.left;
        y = g.rect.top;
        w = g.rect.right - g.rect.left;
        h = g.rect.bottom - g.rect.top;

        // Ecran debranche / resolution changee : on ramene la fenetre dans la
        // zone de travail du moniteur le plus proche.
        HMONITOR mon = MonitorFromRect(&g.rect, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            const int maxW = mi.rcWork.right - mi.rcWork.left;
            const int maxH = mi.rcWork.bottom - mi.rcWork.top;
            w = std::min(w, maxW);
            h = std::min(h, maxH);
            x = std::max<int>(mi.rcWork.left, std::min<int>(x, mi.rcWork.right - w));
            y = std::max<int>(mi.rcWork.top, std::min<int>(y, mi.rcWork.bottom - h));
        }
    } else {
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        w = std::min<int>(w, work.right - work.left - 80);
        h = std::min<int>(h, work.bottom - work.top - 80);
        x = work.left + ((work.right - work.left) - w) / 2;
        y = work.top + ((work.bottom - work.top) - h) / 2;
    }

    g_hwnd = CreateWindowExW(0, kWndClass, g.title.c_str(), WS_OVERLAPPEDWINDOW, x, y, w, h,
                             nullptr, nullptr, inst, nullptr);
    if (!g_hwnd) {
        MessageBoxW(nullptr, L"Creation de la fenetre impossible.", L"ChatDesk", MB_ICONERROR);
        return 1;
    }

    AddTrayIcon();  // apres CreateWindowEx : g_hwnd est desormais valide
    CreateSuspendOverlay();
    if (!RegisterHotKey(g_hwnd, kHotkeyId, kHotkeyMods | MOD_NOREPEAT, kHotkeyKey)) {
        Log(L"Hotkey Ctrl+Alt+C indisponible (deja utilisee par une autre app)");
    }
    if (!RegisterHotKey(g_hwnd, kHotkeySuspendId,
                        kHotkeyMods | MOD_NOREPEAT, kHotkeySuspendKey)) {
        Log(L"Hotkey Ctrl+Alt+S indisponible (deja utilisee par une autre app)");
    }

    ApplyAlwaysOnTop();
    ShowWindow(g_hwnd, g.maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
    SetForegroundWindow(g_hwnd);
    InitWebView();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Laisse a WebView2 le temps d'ecrire cookies et sessions sur le disque.
    DWORD deadline = GetTickCount() + 400;
    while (GetTickCount() < deadline && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (mutex) CloseHandle(mutex);
    CoUninitialize();
    return 0;
}
