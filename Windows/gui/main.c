// ProxyBridge GUI.
//
// Drives ProxyBridgeCore.dll and reads/writes %APPDATA%\ProxyBridge settings.json +
// *.pbprofile files.
//
// Threading: DLL log/connection callbacks fire on native threads; each formats a line and
// PostMessage()s a heap wide-string to the UI thread, which appends it and frees it.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <windowsx.h>
#include <tlhelp32.h>
#include <commctrl.h>
#include <commdlg.h>
#include <richedit.h>
#define COBJMACROS
#include <shlobj.h>
#include <shobjidl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "res/resource.h"
#include "api/pb_api.h"
#include "api/pb_ipc.h"
#include "profile/profile.h"
#include "loc/loc.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "uxtheme.lib")

#include "ui/theme.h"

// Undocumented immersive-menu messages (as used by Windows Terminal's dark-mode shim).
#define WM_UAHDRAWMENU     0x0091
#define WM_UAHDRAWMENUITEM 0x0092
typedef union { struct { DWORD cx, cy; } rgsizeBar[2]; struct { DWORD cx, cy; } rgsizePopup[4]; } UAHMENUITEMMETRICS;
typedef struct { DWORD rgcx[4]; DWORD fUpdateMaxWidths : 2; } UAHMENUPOPUPMETRICS;
typedef struct { HMENU hmenu; HDC hdc; DWORD dwFlags; } UAHMENU;
typedef struct { int iPosition; UAHMENUITEMMETRICS umim; UAHMENUPOPUPMETRICS umpm; } UAHMENUITEM;
typedef struct { DRAWITEMSTRUCT dis; UAHMENU um; UAHMENUITEM umi; } UAHDRAWMENUITEM;

#define WM_APP_LOG   (WM_APP + 1)
#define WM_APP_CONN  (WM_APP + 2)
#define WM_APP_TRAY  (WM_APP + 3)
#define WM_APP_TESTLINE (WM_APP + 4)   // proxy-checker worker -> one log line
#define WM_APP_TESTDONE (WM_APP + 5)   // proxy-checker worker -> testing finished

#define APP_TITLE     L"ProxyBridge"
#define WND_CLASS     L"ProxyBridgeNativeMainWnd"
#define MAX_LOG_CHARS 60000

// globals
static PBApi     g_api;
static HWND      g_hMain, g_hTab, g_hConnLog, g_hActLog;
static HWND      g_hConnSearch, g_hActSearch;
static HFONT     g_hMenuFont;
#define IDC_CONN_SEARCH 3001
#define IDC_CLEAR_LOGS  3002
#define IDC_ACT_SEARCH  3003

// Per-log line store so the search box can filter without losing lines. New lines append to
// the edit only when they match the active filter; changing the filter re-renders from here.
#define LOG_MAX_LINES 4000
#define LOG_PEND_MAX  8000
typedef struct {
    HWND     edit;
    wchar_t* lines[LOG_MAX_LINES];
    int      count;
    wchar_t  filter[128];
    wchar_t* pend[LOG_PEND_MAX];   // queued by native callback threads, drained by the UI timer
    int      pendCount;
    CRITICAL_SECTION lock;
} LogStore;
static LogStore g_connStore, g_actStore;
#define TIMER_LOG 1                // batched log-flush timer
static int g_idleTicks = 0;        // consecutive idle flushes (for working-set trim)

// Text scale. g_dpi is the system DPI (the app is system-DPI aware, so nothing is scaled for
// us); g_zoom is the user's extra text-size percentage (Settings > Text Size, Ctrl+wheel,
// Ctrl +/-/0). Fonts and the main-window layout metrics go through Sc() so the UI stays
// readable on high-DPI screens and can be enlarged on any screen.
static int g_dpi = 96, g_zoom = 100;
static int Sc(int px) { return MulDiv(px, g_dpi * g_zoom, 96 * 100); }
static HINSTANCE g_hInst;
static NOTIFYICONDATAW g_tray;
static BOOL      g_trayAdded = FALSE;
static UINT      g_wmTaskbarCreated = 0;   // shell broadcast when the taskbar reappear
static BOOL      g_reallyExit = FALSE;
static BOOL      g_started = FALSE;

static PBProfile g_profile;
static wchar_t   g_activeProfile[PB_NAME_MAX] = L"Default";
static BOOL      g_trafficLog = TRUE, g_closeToTray = TRUE;
static BOOL      g_proxyEnabled = TRUE;   // main switch; not saved: ProxyBridge always starts enabled
static BOOL      g_startup = FALSE;   // "Run at Startup" (schtasks logon task)
static BOOL      g_logEvery = FALSE;   // log every new connection (no de-duplication); saved per profile
static BOOL      g_autoClear = TRUE;  // auto-clear logs past a line threshold to save memory
#define AUTO_CLEAR_LINES 500
static PBFilter  g_flt[PB_MAX_FILTER];  // connection-log filter snapshot (read by native cb)
static int       g_fltCount = 0;

static wchar_t   g_profNames[64][PB_NAME_MAX];
static int       g_profCount = 0;
static wchar_t   g_nameResult[PB_NAME_MAX];
static HMENU     g_switchMenu = NULL;   // the Profile > Switch submenu (rebuilt on demand)

// small helpers
static void W2Ux(const wchar_t* w, char* out, int cch)
{
    if (cch <= 0) return;
    out[0] = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, w ? w : L"", -1, out, cch, NULL, NULL)) out[0] = 0;   // too small: empty, never unterminated
}

static wchar_t* U2Wdup(const char* s)
{
    if (!s) s = "";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static int ProtoIdx(const wchar_t* s)  { if (!_wcsicmp(s, L"UDP")) return 1; if (!_wcsicmp(s, L"BOTH")) return 2; return 0; }
static int ActionIdx(const wchar_t* s) { if (!_wcsicmp(s, L"DIRECT")) return 1; if (!_wcsicmp(s, L"BLOCK")) return 2; return 0; }
static const wchar_t* ProtoName(int i)  { return i == 1 ? L"UDP" : i == 2 ? L"BOTH" : L"TCP"; }

// log panel + connection filters (split out)
#include "ui/logview.h"
#include "ui/flows.h"

// forward decls
static void SaveActive(void);
static UINT32 ResolveNativeCfg(UINT32 storedId);
static void ApplyConfigs(void);
static void ApplyRules(void);
static void UnapplyProfile(void);
static void SwitchToProfile(const wchar_t* name);
static void RebuildProfileMenu(HWND hwnd);
static void UpdateTitle(void);
static void UpdateMainStatus(void);
static void LocalizeMainControls(void);
static void SyncMenuChecks(HWND hwnd);
static void BuildMainMenu(HWND hwnd);
static void ApplyZoom(HWND hwnd);
static void LayoutMain(HWND hwnd);
static void RelocalizeUI(HWND hwnd);
static UINT32 EngineAddRule(PBRule* r);
static BOOL EngineEditRule(PBRule* r);
INT_PTR CALLBACK ServersDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK ServerEditDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK RulesDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK RuleEditDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK FiltersDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK FilterEditDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK NameDlgProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK AboutDlgProc(HWND, UINT, WPARAM, LPARAM);

// DLL callbacks (native thread)
static void PBLogCb(const char* message)
{
    if (!g_hMain) return;
    wchar_t* body = U2Wdup(message);
    if (!body) return;
    wchar_t ts[16]; GetTimePrefix(ts, 16);
    size_t n = wcslen(ts) + wcslen(body) + 3;
    wchar_t* line = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (line) { _snwprintf_s(line, n, _TRUNCATE, L"%s%s\r\n", ts, body); LogStoreQueue(&g_actStore, line); }
    free(body);
}

static void PBConnCb(const char* proc, DWORD pid, const char* ip, unsigned short port, const char* info)
{
    if (!g_hMain || !g_trafficLog) return;
    wchar_t *wp = U2Wdup(proc), *wi = U2Wdup(ip), *wf = U2Wdup(info);
    // Connection-log filters: derive protocol/action from the proxy_info and drop non-matches.
    if (g_fltCount > 0)
    {
        wchar_t wport[16]; _snwprintf_s(wport, 16, _TRUNCATE, L"%u", port);
        const wchar_t* proto  = (info && strstr(info, "(UDP)")) ? L"UDP" : L"TCP";
        const wchar_t* action = (info && _strnicmp(info, "Direct", 6) == 0) ? L"Direct"
                              : (info && _strnicmp(info, "Block",  5) == 0) ? L"Blocked" : L"Proxy";
        if (!PassesLogFilters(wp ? wp : L"", wi ? wi : L"", wport, proto, action))
        { free(wp); free(wi); free(wf); return; }
    }
    wchar_t ts[16]; GetTimePrefix(ts, 16);
    size_t n = 64 + (wp ? wcslen(wp) : 0) + (wi ? wcslen(wi) : 0) + (wf ? wcslen(wf) : 0);
    wchar_t* line = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (line)
    {
        _snwprintf_s(line, n, _TRUNCATE, L"%s%s (PID:%lu) -> %s:%u  via %s\r\n",
                   ts, wp ? wp : L"?", pid, wi ? wi : L"?", port, wf ? wf : L"?");
        LogStoreQueue(&g_connStore, line);
    }
    free(wp); free(wi); free(wf);
}

static void RememberServiceProfile(UINT64 stamp)
{
    if (g_api.dll || !stamp) return;
    PBProfileIds ids = {0};
    ids.stamp = stamp;
    ids.cfgCount = g_profile.cfgCount;
    ids.ruleCount = g_profile.ruleCount;
    for (UINT32 i = 0; i < ids.cfgCount; i++)
    {
        ids.cfg[i] = g_profile.cfg[i].nativeId;
        if (!ids.cfg[i]) return;
    }
    for (UINT32 i = 0; i < ids.ruleCount; i++)
    {
        ids.rule[i] = g_profile.rule[i].nativeId;
        if (!ids.rule[i]) return;
    }
    IpcSaveProfile(&ids);
}

static void SaveActive(void)
{
    if (PB_ProfileSave(g_activeProfile, &g_profile) && !g_api.dll)
        RememberServiceProfile(PB_ProfileStamp(g_activeProfile));
}

static UINT32 ResolveNativeCfg(UINT32 storedId)
{
    for (int i = 0; i < g_profile.cfgCount; i++)
        if (g_profile.cfg[i].storedId == storedId) return g_profile.cfg[i].nativeId;
    return 0; // 0 => DLL uses first available config
}

static void ApplyConfigs(void)
{
    for (int i = 0; i < g_profile.cfgCount; i++)
    {
        PBConfig* c = &g_profile.cfg[i];
        int type = (_wcsicmp(c->type, L"HTTP") == 0) ? PB_PROXY_HTTP : PB_PROXY_SOCKS5;
        char h[256], u[256], p[256];
        W2Ux(c->host, h, sizeof(h)); W2Ux(c->user, u, sizeof(u)); W2Ux(c->pass, p, sizeof(p));
        c->nativeId = g_api.AddProxyConfig((PBProxyType)type, h, (unsigned short)_wtoi(c->port), u, p, c->sendDomain ? TRUE : FALSE);
        if (c->storedId == 0) c->storedId = PB_AllocConfigId(&g_profile);
    }
}

// The UTF-8 strings of one rule, in a single heap block (worst case 3 bytes per UTF-16 unit, so nothing is
// ever cut). The GUI keeps IPs and domain names in one list; the engine takes them as two.
typedef struct { char proc[PB_APPS_MAX * 3 + 4]; char ports[128 * 3 + 4]; char ips[PB_HOSTS_MAX * 3 + 4]; char doms[PB_HOSTS_MAX * 3 + 4]; } EngineStr;

static EngineStr* EngineStrings(const PBRule* r)
{
    EngineStr* s = (EngineStr*)malloc(sizeof(*s));
    size_t n = wcslen(r->hosts) + 2;
    wchar_t* wi = (wchar_t*)malloc(n * sizeof(wchar_t));
    wchar_t* wd = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (!s || !wi || !wd) { free(s); free(wi); free(wd); return NULL; }
    PB_HostsSplit(r->hosts, wi, n, wd, n);
    W2Ux(r->proc, s->proc, sizeof(s->proc)); W2Ux(r->ports, s->ports, sizeof(s->ports));
    W2Ux(wi, s->ips, sizeof(s->ips)); W2Ux(wd, s->doms, sizeof(s->doms));
    free(wi); free(wd);
    return s;
}

static void ApplyRules(void)
{
    for (int i = 0; i < g_profile.ruleCount; i++)
    {
        PBRule* r = &g_profile.rule[i];
        EngineStr* s = EngineStrings(r);
        if (!s) continue;
        r->nativeId = g_api.AddRule(s->proc, s->ips, s->ports, s->doms,
                                    (PBRuleProtocol)ProtoIdx(r->proto), (PBRuleAction)ActionIdx(r->action),
                                    ResolveNativeCfg(r->cfgStoredId), r->localhost != 0);
        if (r->nativeId && !r->enabled) g_api.DisableRule(r->nativeId);
        free(s);
    }
}

static BOOL StartOrAttachEngine(UINT64 stamp)
{
    if (!g_api.dll)
    {
        PBProfileIds ids = {0};
        BOOL active, enabled;
        if (!IpcGetProfile(&ids, &active, &enabled)) return FALSE;
        if (stamp && ids.stamp == stamp && ids.cfgCount == (UINT32)g_profile.cfgCount &&
            ids.ruleCount == (UINT32)g_profile.ruleCount)
        {
            // 配置一致时恢复编号，继续使用服务已有的转发连接。
            for (UINT32 i = 0; i < ids.cfgCount; i++) g_profile.cfg[i].nativeId = ids.cfg[i];
            for (UINT32 i = 0; i < ids.ruleCount; i++) g_profile.rule[i].nativeId = ids.rule[i];
            g_proxyEnabled = enabled;
            return active || g_api.Start();
        }
        if (!IpcResetProfile()) return FALSE;
        if (active) g_proxyEnabled = enabled;
    }
    g_api.SetTrafficLoggingEnabled(g_trafficLog);
    g_api.SetLogEveryConnection(g_logEvery);
    g_api.SetEnabled(g_proxyEnabled);
    ApplyConfigs();
    ApplyRules();
    RememberServiceProfile(stamp);
    return g_api.Start();
}

// Add one rule to the engine, returning its (stable) native id. Enable state applied too.
static UINT32 EngineAddRule(PBRule* r)
{
    EngineStr* s = EngineStrings(r);
    if (!s) return 0;
    UINT32 id = g_api.AddRule(s->proc, s->ips, s->ports, s->doms,
                              (PBRuleProtocol)ProtoIdx(r->proto), (PBRuleAction)ActionIdx(r->action),
                              ResolveNativeCfg(r->cfgStoredId), r->localhost != 0);
    if (id && !r->enabled) g_api.DisableRule(id);
    free(s);
    return id;
}
// Edit an existing rule in place - keeps the same native id and list position.
static BOOL EngineEditRule(PBRule* r)
{
    if (!r->nativeId) return TRUE;
    EngineStr* s = EngineStrings(r);
    if (!s) return FALSE;
    BOOL edited = g_api.EditRule(r->nativeId, s->proc, s->ips, s->ports, s->doms,
                                (PBRuleProtocol)ProtoIdx(r->proto), (PBRuleAction)ActionIdx(r->action),
                                ResolveNativeCfg(r->cfgStoredId), r->localhost != 0);
    free(s);
    return edited && (r->enabled ? g_api.EnableRule(r->nativeId) : g_api.DisableRule(r->nativeId));
}

static void UnapplyProfile(void)
{
    for (int i = 0; i < g_profile.ruleCount; i++) if (g_profile.rule[i].nativeId) g_api.DeleteRule(g_profile.rule[i].nativeId);
    for (int i = 0; i < g_profile.cfgCount; i++) if (g_profile.cfg[i].nativeId) g_api.DeleteProxyConfig(g_profile.cfg[i].nativeId);
}

static void SwitchToProfile(const wchar_t* name)
{
    UnapplyProfile();
    PB_SetActiveProfile(name);
    lstrcpynW(g_activeProfile, name, PB_NAME_MAX);
    UINT64 stamp = g_api.dll ? 0 : PB_ProfileStamp(name);
    PB_ProfileLoad(name, &g_profile);
    g_trafficLog = g_profile.trafficLogging;
    g_closeToTray = g_profile.closeToTray;
    g_autoClear = g_profile.autoClearLogs;
    g_logEvery = g_profile.logEveryConnection != 0;
    if (g_profile.fontZoom != g_zoom) { g_zoom = g_profile.fontZoom; ApplyZoom(g_hMain); }
    ApplyFilterSnapshot();
    g_api.SetTrafficLoggingEnabled(g_trafficLog);
    g_api.SetLogEveryConnection(g_logEvery);
    ApplyConfigs();
    ApplyRules();
    RememberServiceProfile(stamp);
    SyncMenuChecks(g_hMain);
    RebuildProfileMenu(g_hMain);
    UpdateTitle();
}

static void UpdateTitle(void)
{
    wchar_t t[160]; _snwprintf_s(t, 160, _TRUNCATE, L"%s - %s%s", APP_TITLE, g_activeProfile, g_proxyEnabled ? L"" : T(S_TITLE_PAUSED));
    SetWindowTextW(g_hMain, t);
    UpdateMainStatus();
}

// Add an owner-drawn top-level menu item (so the menu row can be taller). The label pointer
// (a stable T() string) is kept as item data (for WM_DRAWITEM) and as the string (so Alt
// mnemonics still work).
static void OpenLogFolder(HWND hwnd)
{
    wchar_t root[MAX_PATH], path[MAX_PATH];
    int folder = g_api.dll ? CSIDL_LOCAL_APPDATA : CSIDL_COMMON_APPDATA;
    const wchar_t *suffix = g_api.dll ? L"ProxyBridge\\logs" : L"ProxyBridgeLogs";
    if (SUCCEEDED(SHGetFolderPathW(NULL, folder, NULL, SHGFP_TYPE_CURRENT, root)) &&
        swprintf(path, ARRAYSIZE(path), L"%ls\\%ls", root, suffix) > 0)
    {
        DWORD attrs = GetFileAttributesW(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
            (INT_PTR)ShellExecuteW(hwnd, L"open", path, NULL, NULL, SW_SHOWNORMAL) > 32) return;
    }
    MessageBoxW(hwnd, T(S_ERR_LOG_FOLDER), APP_TITLE, MB_OK | MB_ICONWARNING);
}

static void AppendTopMenu(HMENU bar, HMENU sub, const wchar_t* label)
{
    MENUITEMINFOW mii; ZeroMemory(&mii, sizeof(mii)); mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_FTYPE | MIIM_SUBMENU | MIIM_DATA | MIIM_STRING;
    mii.fType = MFT_OWNERDRAW;
    mii.hSubMenu = sub;
    mii.dwItemData = (ULONG_PTR)label;
    mii.dwTypeData = (LPWSTR)label;
    mii.cch = (UINT)lstrlenW(label);
    InsertMenuItemW(bar, GetMenuItemCount(bar), TRUE, &mii);
}

// Builds the whole menu bar from the string table so a language switch can rebuild it live.
static void BuildMainMenu(HWND hwnd)
{
    HMENU bar = CreateMenu();

    HMENU profile = CreatePopupMenu();
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_NEW,    T(S_M_NEWPROFILE));
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_RENAME, T(S_M_RENAME));
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_DELETE, T(S_M_DELPROFILE));
    AppendMenuW(profile, MF_SEPARATOR, 0, NULL);
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_IMPORT, T(S_M_IMPORT));
    AppendMenuW(profile, MF_STRING, IDM_PROFILE_EXPORT, T(S_M_EXPORT));
    AppendMenuW(profile, MF_SEPARATOR, 0, NULL);
    g_switchMenu = CreatePopupMenu();
    AppendMenuW(profile, MF_POPUP, (UINT_PTR)g_switchMenu, T(S_M_SWITCH));
    AppendTopMenu(bar, profile, T(S_M_FILE));

    HMENU proxy = CreatePopupMenu();
    AppendMenuW(proxy, MF_STRING, IDM_PROXY_ENABLE, T(S_M_ENABLE));
    AppendMenuW(proxy, MF_STRING, IDM_PROXY_SETTINGS, T(S_M_PROXY_SETTINGS));
    AppendTopMenu(bar, proxy, T(S_M_PROXY));

    HMENU rules = CreatePopupMenu();
    AppendMenuW(rules, MF_STRING, IDM_PROXY_RULES, T(S_M_PROXY_RULES));
    AppendMenuW(rules, MF_STRING, IDM_LOG_FILTERS, T(S_M_LOGFILTERS));
    AppendTopMenu(bar, rules, T(S_M_RULES));

    HMENU settings = CreatePopupMenu();
    AppendMenuW(settings, MF_STRING, IDM_SET_TRAFFICLOG,  T(S_M_TRAFFIC));
    AppendMenuW(settings, MF_STRING, IDM_SET_CLOSETOTRAY, T(S_M_TRAY));
    AppendMenuW(settings, MF_STRING, IDM_SET_STARTUP,     T(S_M_STARTUP));
    AppendMenuW(settings, MF_STRING, IDM_SET_AUTOCLEAR,   T(S_M_AUTOCLEAR));
    AppendMenuW(settings, MF_STRING, IDM_SET_LOGALL,      T(S_M_LOGALL));
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
    AppendMenuW(settings, MF_STRING, IDM_ZOOM_IN,    T(S_M_ZOOM_IN));
    AppendMenuW(settings, MF_STRING, IDM_ZOOM_OUT,   T(S_M_ZOOM_OUT));
    AppendMenuW(settings, MF_STRING, IDM_ZOOM_RESET, T(S_M_ZOOM_RESET));
    AppendMenuW(settings, MF_SEPARATOR, 0, NULL);
    HMENU appearance = CreatePopupMenu();
    AppendMenuW(appearance, MF_STRING, IDM_THEME_DARK, T(S_M_THEME_DARK));
    AppendMenuW(appearance, MF_STRING, IDM_THEME_LIGHT, T(S_M_THEME_LIGHT));
    AppendMenuW(settings, MF_POPUP, (UINT_PTR)appearance, T(S_M_APPEARANCE));
    HMENU lang = CreatePopupMenu();
    AppendMenuW(lang, MF_STRING, IDM_LANG_EN, T(S_M_LANG_EN));
    AppendMenuW(lang, MF_STRING, IDM_LANG_ZH, T(S_M_LANG_ZH));
    AppendMenuW(settings, MF_POPUP, (UINT_PTR)lang, T(S_M_LANG));
    AppendTopMenu(bar, settings, T(S_M_SETTINGS));

    HMENU help = CreatePopupMenu();
    AppendMenuW(help, MF_STRING, IDM_HELP_DOCS,   T(S_M_DOCS));
    AppendMenuW(help, MF_STRING, IDM_HELP_LOG_FOLDER, T(S_M_LOG_FOLDER));
    AppendMenuW(help, MF_STRING, IDM_HELP_UPDATE, T(S_M_UPDATE));
    AppendMenuW(help, MF_SEPARATOR, 0, NULL);
    AppendMenuW(help, MF_STRING, IDM_HELP_ABOUT,  T(S_M_ABOUT));
    AppendTopMenu(bar, help, T(S_M_HELP));

    HMENU old = GetMenu(hwnd);
    SetMenu(hwnd, bar);
    if (old) DestroyMenu(old);
}

static void RebuildProfileMenu(HWND hwnd)
{
    if (!g_switchMenu) return;
    while (GetMenuItemCount(g_switchMenu) > 0) DeleteMenu(g_switchMenu, 0, MF_BYPOSITION);
    g_profCount = PB_ProfileList(g_profNames, 64);
    for (int i = 0; i < g_profCount; i++)
    {
        UINT flags = MF_STRING | (_wcsicmp(g_profNames[i], g_activeProfile) == 0 ? MF_CHECKED : 0);
        AppendMenuW(g_switchMenu, flags, (UINT_PTR)(IDM_PROFILE_SWITCH_BASE + i), g_profNames[i]);
    }
    if (g_profCount == 0) AppendMenuW(g_switchMenu, MF_STRING | MF_GRAYED, IDM_PROFILE_SWITCH_BASE, L"-");
    DrawMenuBar(hwnd);
}

// Rebuild everything that carries text after a language change.
static void RelocalizeUI(HWND hwnd)
{
    BuildMainMenu(hwnd);
    RebuildProfileMenu(hwnd);
    SyncMenuChecks(hwnd);
    LocalizeMainControls();
    UpdateTitle();
    DrawMenuBar(hwnd);
    LayoutMain(hwnd);
}

// single-instance + Run at Startup (split out)
#include "ui/startup.h"

// tray / layout / menu-checks
static void TrayAdd(HWND hwnd)
{
    ZeroMemory(&g_tray, sizeof(g_tray));
    g_tray.cbSize = sizeof(g_tray);
    g_tray.hWnd = hwnd; g_tray.uID = 1;
    g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_tray.uCallbackMessage = WM_APP_TRAY;
    g_tray.hIcon = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                     GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    lstrcpynW(g_tray.szTip, APP_TITLE, ARRAYSIZE(g_tray.szTip));
    // NIM_ADD fails if the shell's tray is not ready yet
    // broadcast re-adds the icon once the taskbar actually appears
    g_trayAdded = Shell_NotifyIconW(NIM_ADD, &g_tray);
}
static void TrayUpdateTip(void)
{
    if (!g_trayAdded) return;
    _snwprintf_s(g_tray.szTip, ARRAYSIZE(g_tray.szTip), _TRUNCATE, L"%s%s", APP_TITLE, g_proxyEnabled ? L"" : T(S_TITLE_PAUSED));
    g_tray.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_tray);
    g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
}
static void TrayRemove(void) { if (g_trayAdded) { Shell_NotifyIconW(NIM_DELETE, &g_tray); g_trayAdded = FALSE; } }
static void ShowMainWindow(HWND hwnd) { ShowWindow(hwnd, SW_SHOW); ShowWindow(hwnd, SW_RESTORE); SetForegroundWindow(hwnd); }

static void SyncMenuChecks(HWND hwnd)
{
    HMENU m = GetMenu(hwnd);
    CheckMenuItem(m, IDM_PROXY_ENABLE,    MF_BYCOMMAND | (g_proxyEnabled ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_TRAFFICLOG,  MF_BYCOMMAND | (g_trafficLog ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_CLOSETOTRAY, MF_BYCOMMAND | (g_closeToTray? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_STARTUP,     MF_BYCOMMAND | (g_startup    ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_AUTOCLEAR,   MF_BYCOMMAND | (g_autoClear  ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, IDM_SET_LOGALL,      MF_BYCOMMAND | (g_logEvery   ? MF_CHECKED : MF_UNCHECKED));
    BOOL light = IsLightTheme();
    CheckMenuItem(m, IDM_THEME_DARK,  MF_BYCOMMAND | (light ? MF_UNCHECKED : MF_CHECKED));
    CheckMenuItem(m, IDM_THEME_LIGHT, MF_BYCOMMAND | (light ? MF_CHECKED : MF_UNCHECKED));
    int zh = (_wcsicmp(g_profile.language, L"zh") == 0);
    CheckMenuItem(m, IDM_LANG_EN, MF_BYCOMMAND | (zh ? MF_UNCHECKED : MF_CHECKED));
    CheckMenuItem(m, IDM_LANG_ZH, MF_BYCOMMAND | (zh ? MF_CHECKED : MF_UNCHECKED));
}

// file dialogs
static BOOL PickFile(HWND owner, BOOL save, wchar_t* path, int cch)
{
    OPENFILENAMEW ofn; ZeroMemory(&ofn, sizeof(ofn));
    path[0] = 0;
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"ProxyBridge Profile (*.pbprofile)\0*.pbprofile\0All Files\0*.*\0";
    ofn.lpstrFile = path; ofn.nMaxFile = cch;
    ofn.lpstrDefExt = L"pbprofile";
    ofn.Flags = save ? (OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST)
                     : (OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST);
    return save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
}

#include "ui/dashboard.h"
// update checker (split out)
#include "ui/update.h"

// main window proc
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g_wmTaskbarCreated && g_wmTaskbarCreated) { TrayAdd(hwnd); return 0; }

    switch (msg)
    {
    case WM_CREATE:
    {
        g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        ChangeWindowMessageFilterEx(hwnd, g_wmTaskbarCreated, MSGFLT_ALLOW, NULL);
        g_hMain = hwnd;
        g_hMenuFont = CreateFontW(-MulDiv(PB_UI_FONT_PX, g_dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                                  DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        CreateMainControls(hwnd);
        SetTimer(hwnd, TIMER_LOG, 200, NULL);
        return 0;
    }
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) LayoutMain(hwnd);
        return 0;
    case WM_GETMINMAXINFO:
    {
        MINMAXINFO* limits = (MINMAXINFO*)lp;
        limits->ptMinTrackSize.x = MulDiv(520, g_dpi, 96);
        limits->ptMinTrackSize.y = MulDiv(360, g_dpi, 96);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: DrawMainBackground(hwnd); return 0;
    case WM_MOUSEWHEEL:
        if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL)
        {
            int d = GET_WHEEL_DELTA_WPARAM(wp);
            if (d != 0) SetZoom(hwnd, g_zoom + (d > 0 ? 10 : -10));
            return 0;
        }
        break;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    {
        HDC dc = (HDC)wp;
        HWND control = (HWND)lp;
        if (control == g_hStatus || control == g_hProfile || control == g_hProxyInfo ||
            control == g_hFlowCount || control == g_hTrafficRate)
        {
            COLORREF statusColor = !g_started ? g_colors->error : g_proxyEnabled ? g_colors->success : g_colors->warning;
            SetTextColor(dc, control == g_hStatus ? statusColor : g_colors->text);
            SetBkColor(dc, g_colors->bg);
            return (LRESULT)g_brBg;
        }
        if (control == g_hSearchLabel || control == g_hFlowOnly)
        {
            SetTextColor(dc, g_colors->text);
            SetBkColor(dc, g_colors->panel);
            return (LRESULT)g_brPanel;
        }
        SetTextColor(dc, g_colors->text);
        SetBkColor(dc, g_colors->field);
        return (LRESULT)g_brField;
    }
    case WM_MEASUREITEM:
    {
        MEASUREITEMSTRUCT* mis = (MEASUREITEMSTRUCT*)lp;
        if (mis->CtlType == ODT_MENU)
        {
            const wchar_t* s = (const wchar_t*)mis->itemData;
            wchar_t clean[64]; int j = 0;                 // measure visible text (drop '&')
            for (const wchar_t* p = s; p && *p && j < 63; p++) if (*p != L'&') clean[j++] = *p;
            clean[j] = 0;
            HDC dc = GetDC(hwnd);
            HFONT of = (HFONT)SelectObject(dc, g_hMenuFont ? g_hMenuFont : GetStockObject(DEFAULT_GUI_FONT));
            SIZE sz = {0}; GetTextExtentPoint32W(dc, clean, j, &sz);
            TEXTMETRICW tm; GetTextMetricsW(dc, &tm);
            SelectObject(dc, of); ReleaseDC(hwnd, dc);
            mis->itemWidth = sz.cx + MulDiv(20, g_dpi, 96);
            mis->itemHeight = tm.tmHeight + MulDiv(10, g_dpi, 96);
            return TRUE;
        }
        break;
    }
    case WM_DRAWITEM:
    {
        LPDRAWITEMSTRUCT d = (LPDRAWITEMSTRUCT)lp;
        if (d->CtlType == ODT_MENU)   // hover state while a top menu is highlighted
        {
            const wchar_t* txt = (const wchar_t*)d->itemData;
            BOOL hot = (d->itemState & (ODS_SELECTED | ODS_HOTLIGHT)) != 0;
            FillRect(d->hDC, &d->rcItem, hot ? g_brHot : g_brPanel);
            SetBkMode(d->hDC, TRANSPARENT);
            SetTextColor(d->hDC, g_colors->text);
            HFONT of = (HFONT)SelectObject(d->hDC, g_hMenuFont ? g_hMenuFont : GetStockObject(DEFAULT_GUI_FONT));
            UINT f = DT_CENTER | DT_VCENTER | DT_SINGLELINE;
            if (d->itemState & ODS_NOACCEL) f |= DT_HIDEPREFIX;
            DrawTextW(d->hDC, txt ? txt : L"", -1, &d->rcItem, f);
            SelectObject(d->hDC, of);
            return TRUE;
        }
        if (d->CtlType == ODT_BUTTON)
        {
            DrawMainButton(d);
            return TRUE;
        }
        break;
    }
    case WM_UAHDRAWMENU:
    {
        UAHMENU* pum = (UAHMENU*)lp;
        MENUBARINFO mbi; mbi.cbSize = sizeof(mbi);
        if (!GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi)) break;
        RECT wr; GetWindowRect(hwnd, &wr);
        RECT r = mbi.rcBar; OffsetRect(&r, -wr.left, -wr.top);
        FillRect(pum->hdc, &r, g_brPanel);
        return TRUE;
    }
    case WM_UAHDRAWMENUITEM:
    {
        UAHDRAWMENUITEM* pmi = (UAHDRAWMENUITEM*)lp;
        wchar_t txt[128] = {0};
        MENUITEMINFOW mii; mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_STRING; mii.dwTypeData = txt; mii.cch = 128;
        GetMenuItemInfoW(pmi->um.hmenu, (UINT)pmi->umi.iPosition, TRUE, &mii);
        BOOL hot = (pmi->dis.itemState & (ODS_HOTLIGHT | ODS_SELECTED)) != 0;
        FillRect(pmi->um.hdc, &pmi->dis.rcItem, hot ? g_brHot : g_brPanel);
        SetBkMode(pmi->um.hdc, TRANSPARENT);
        SetTextColor(pmi->um.hdc,
                     (pmi->dis.itemState & (ODS_GRAYED | ODS_DISABLED)) ? g_colors->dim : g_colors->text);
        DrawTextW(pmi->um.hdc, txt, -1, &pmi->dis.rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return TRUE;
    }
    case WM_NCACTIVATE:
    case WM_NCPAINT:
    {
        LRESULT r = DefWindowProcW(hwnd, msg, wp, lp);
        PaintMenuBackground(hwnd);
        return r;
    }
    case WM_NOTIFY:
    {
        LPNMHDR nh = (LPNMHDR)lp;
        if (nh->hwndFrom == g_hFlows) return FlowsNotify(lp);
        if (nh->hwndFrom == g_hTab && nh->code == TCN_SELCHANGE) SelectTab(CurrentMainPage());
        return 0;
    }
    case WM_TIMER:
        if (wp == TIMER_FLOWS)
        {
            if (IsWindowVisible(hwnd) && !IsIconic(hwnd))
            {
                FlowsPollAsync();
                UpdateFlowStatus();
            }
            return 0;
        }
        if (wp == TIMER_FLOWS_EXPIRE) { FlowsExpireClosed(); return 0; }
        if (wp == TIMER_LOG)
        {
            int processed = LogStoreFlush(&g_connStore) + LogStoreFlush(&g_actStore);
            // When traffic has been idle for a couple of seconds, hand freed pages back to the
            // OS so memory drops after a burst instead of staying pinned in the working set.
            if (processed == 0) { if (++g_idleTicks == 10) SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1); }
            else g_idleTicks = 0;
        }
        return 0;
    case WM_APP_UPDATE:
    {
        UpdInfo* info = (UpdInfo*)lp;
        BOOL ok = (wp & 1) != 0, manual = (wp & 2) != 0;
        if (info)
        {
            if (ok && info->available)
                DialogBoxParamW(g_hInst, MAKEINTRESOURCEW(IDD_UPDATE), hwnd, UpdateDlgProc, (LPARAM)info);
            else if (manual)
                MessageBoxW(hwnd, ok ? T(S_UPD_LATEST) : T(S_UPD_ERR), T(S_UPD_TITLE), MB_OK | MB_ICONINFORMATION);
            free(info);
        }
        return 0;
    }
    case WM_APP_FLOWS:
        FlowsOnResult((UINT32)wp);
        UpdateFlowStatus();
        return 0;
    case WM_APP_TRAY:
        if (LOWORD(lp) == WM_LBUTTONDBLCLK) ShowMainWindow(hwnd);
        else if (LOWORD(lp) == WM_RBUTTONUP)
        {
            POINT pt; GetCursorPos(&pt);
            HMENU pm = CreatePopupMenu();
            AppendMenuW(pm, MF_STRING, IDM_TRAY_SHOW, T(S_TRAY_SHOW));
            AppendMenuW(pm, MF_STRING | (g_proxyEnabled ? MF_CHECKED : MF_UNCHECKED), IDM_PROXY_ENABLE, T(S_M_ENABLE));
            AppendMenuW(pm, MF_SEPARATOR, 0, NULL);
            AppendMenuW(pm, MF_STRING, IDM_TRAY_EXIT, T(S_TRAY_EXIT));
            SetForegroundWindow(hwnd);
            TrackPopupMenu(pm, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
            DestroyMenu(pm);
        }
        return 0;

    case WM_COMMAND:
    {
        WORD id = LOWORD(wp);
        if (id >= IDM_PROFILE_SWITCH_BASE && id < IDM_PROFILE_SWITCH_BASE + g_profCount)
        {
            int i = id - IDM_PROFILE_SWITCH_BASE;
            if (_wcsicmp(g_profNames[i], g_activeProfile) != 0) SwitchToProfile(g_profNames[i]);
            return 0;
        }
        switch (id)
        {
        case IDC_FLOWS_CLEAR:    FlowsClearClosed(); return 0;
        case IDM_PROXY_SETTINGS:
            DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_SERVERS), hwnd, ServersDlgProc);
            UpdateMainStatus();
            return 0;
        case IDM_PROXY_RULES:    DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_RULES),   hwnd, RulesDlgProc);   return 0;
        case IDM_PROXY_ENABLE:
            g_proxyEnabled = !g_proxyEnabled;
            g_api.SetEnabled(g_proxyEnabled);
            UpdateTitle(); TrayUpdateTip(); SyncMenuChecks(hwnd);
            return 0;
        case IDM_SET_TRAFFICLOG:
            g_trafficLog = !g_trafficLog; g_profile.trafficLogging = g_trafficLog;
            g_api.SetTrafficLoggingEnabled(g_trafficLog); SaveActive(); SyncMenuChecks(hwnd); return 0;
        case IDM_SET_CLOSETOTRAY:
            g_closeToTray = !g_closeToTray; g_profile.closeToTray = g_closeToTray;
            SaveActive(); SyncMenuChecks(hwnd); return 0;
        case IDM_SET_STARTUP:
            g_startup = !g_startup; StartupSet(g_startup);
            g_startup = StartupIsEnabled();   // reflect the real state
            SyncMenuChecks(hwnd); return 0;
        case IDM_SET_LOGALL:
            g_logEvery = !g_logEvery; g_profile.logEveryConnection = g_logEvery;
            g_api.SetLogEveryConnection(g_logEvery); SaveActive(); SyncMenuChecks(hwnd); return 0;
        case IDM_SET_AUTOCLEAR:
            g_autoClear = !g_autoClear; g_profile.autoClearLogs = g_autoClear;
            SaveActive(); SyncMenuChecks(hwnd); return 0;
        case IDM_ZOOM_IN:    SetZoom(hwnd, g_zoom + 10); return 0;
        case IDM_ZOOM_OUT:   SetZoom(hwnd, g_zoom - 10); return 0;
        case IDM_ZOOM_RESET: SetZoom(hwnd, 100);         return 0;
        case IDM_THEME_DARK:
        case IDM_THEME_LIGHT:
        {
            BOOL light = id == IDM_THEME_LIGHT;
            if (light == IsLightTheme() || !SetThemeColors(light)) return 0;
            ApplyWindowTheme(hwnd);
            SyncMenuChecks(hwnd);
            DrawMenuBar(hwnd);
            RedrawWindow(hwnd, NULL, NULL, RDW_FRAME | RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
            PB_SetLightTheme(light);
            return 0;
        }
        case IDM_LOG_FILTERS:
            if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_FILTERS), hwnd, FiltersDlgProc))
            {
                ApplyFilterSnapshot(); SaveActive();
                LogStoreClear(&g_connStore);   // re-populate under the new filter set
            }
            return 0;
        case IDM_PROFILE_RENAME:
            if (_wcsicmp(g_activeProfile, L"Default") == 0)
            { MessageBoxW(hwnd, T(S_INFO_NORENAMEDEFAULT), APP_TITLE, MB_OK | MB_ICONINFORMATION); return 0; }
            if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_NAME), hwnd, NameDlgProc) && g_nameResult[0])
            {
                for (wchar_t* q = g_nameResult; *q; q++) if (wcschr(L"<>:\"/\\|?*", *q)) *q = L'_';
                if (_wcsicmp(g_nameResult, g_activeProfile) != 0)
                {
                    if (PB_ProfileRename(g_activeProfile, g_nameResult))
                    {
                        lstrcpynW(g_activeProfile, g_nameResult, PB_NAME_MAX);
                        if (!g_api.dll) RememberServiceProfile(PB_ProfileStamp(g_activeProfile));
                        RebuildProfileMenu(hwnd); UpdateTitle();
                    }
                    else MessageBoxW(hwnd, T(S_ERR_IMPORT), APP_TITLE, MB_OK | MB_ICONERROR);
                }
            }
            return 0;
        case IDM_LANG_EN: g_lang = 0; lstrcpynW(g_profile.language, L"en", 8); SaveActive(); RelocalizeUI(hwnd); return 0;
        case IDM_LANG_ZH: g_lang = 1; lstrcpynW(g_profile.language, L"zh", 8); SaveActive(); RelocalizeUI(hwnd); return 0;
        case IDC_CLEAR_LOGS:
            if (CurrentMainPage() != MAIN_CONNECTION_LOG) LogStoreClear(&g_actStore);
            if (CurrentMainPage() != MAIN_ACTIVITY_LOG)
            {
                LogStoreClear(&g_connStore);
                if (g_api.ClearConnectionLogs) g_api.ClearConnectionLogs();
            }
            return 0;
        case IDC_FLOWS_SEARCH:
        case IDC_FLOWS_ACTIVE:
            if ((id == IDC_FLOWS_SEARCH && HIWORD(wp) == EN_CHANGE) ||
                (id == IDC_FLOWS_ACTIVE && HIWORD(wp) == BN_CLICKED))
            {
                wchar_t text[128];
                GetWindowTextW(g_hFlowSearch, text, ARRAYSIZE(text));
                FlowsSetFilter(text, Button_GetCheck(g_hFlowOnly) == BST_CHECKED);
            }
            else if (id == IDC_FLOWS_SEARCH && (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS))
                InvalidateRect(hwnd, &g_rcSearch, FALSE);
            return 0;
        case IDC_CONN_SEARCH:
        case IDC_ACT_SEARCH:
            if (HIWORD(wp) == EN_CHANGE)
            {
                LogStore* store = id == IDC_CONN_SEARCH ? &g_connStore : &g_actStore;
                HWND search = id == IDC_CONN_SEARCH ? g_hConnSearch : g_hActSearch;
                GetWindowTextW(search, store->filter, ARRAYSIZE(store->filter));
                LogStoreRebuild(store);
            }
            else if (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS)
                InvalidateRect(hwnd, &g_rcSearch, FALSE);
            return 0;
        case IDM_PROFILE_NEW:
            if (DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_NAME), hwnd, NameDlgProc) && g_nameResult[0])
            {
                for (wchar_t* q = g_nameResult; *q; q++) if (wcschr(L"<>:\"/\\|?*", *q)) *q = L'_';
                PBProfile* np = (PBProfile*)malloc(sizeof(PBProfile));  // too big for the stack
                if (np) { PB_ProfileDefaults(np, g_nameResult); PB_ProfileSave(g_nameResult, np); free(np); }
                SwitchToProfile(g_nameResult);
            }
            return 0;
        case IDM_PROFILE_DELETE:
            if (_wcsicmp(g_activeProfile, L"Default") == 0)
            { MessageBoxW(hwnd, T(S_INFO_NODELDEFAULT), APP_TITLE, MB_OK | MB_ICONINFORMATION); return 0; }
            {
                wchar_t toDel[PB_NAME_MAX]; lstrcpynW(toDel, g_activeProfile, PB_NAME_MAX);
                SwitchToProfile(L"Default");
                PB_ProfileDelete(toDel);
                RebuildProfileMenu(hwnd);
            }
            return 0;
        case IDM_PROFILE_IMPORT:
        {
            wchar_t src[MAX_PATH];
            if (PickFile(hwnd, FALSE, src, MAX_PATH))
            {
                wchar_t assigned[PB_NAME_MAX];
                if (PB_ProfileImport(src, assigned, PB_NAME_MAX)) SwitchToProfile(assigned);
                else MessageBoxW(hwnd, T(S_ERR_IMPORT), APP_TITLE, MB_OK | MB_ICONERROR);
            }
            return 0;
        }
        case IDM_PROFILE_EXPORT:
        {
            wchar_t dst[MAX_PATH];
            if (PickFile(hwnd, TRUE, dst, MAX_PATH))
            {
                if (!PB_ProfileExport(g_activeProfile, dst))
                    MessageBoxW(hwnd, T(S_ERR_EXPORT), APP_TITLE, MB_OK | MB_ICONERROR);
            }
            return 0;
        }
        case IDM_HELP_DOCS:
            ShellExecuteW(hwnd, L"open", L"https://proxybridge.interceptsuite.com/docs/", NULL, NULL, SW_SHOWNORMAL);
            return 0;
        case IDM_HELP_LOG_FOLDER:
            OpenLogFolder(hwnd);
            return 0;
        case IDM_HELP_UPDATE:
            UpdStartCheck(hwnd, TRUE);   // manual: also reports "up to date" / errors
            return 0;
        case IDM_HELP_ABOUT:
            DialogBoxW(g_hInst, MAKEINTRESOURCEW(IDD_ABOUT), hwnd, AboutDlgProc);
            return 0;
        case IDM_TRAY_SHOW: ShowMainWindow(hwnd); return 0;
        case IDM_TRAY_EXIT: g_reallyExit = TRUE; SendMessageW(hwnd, WM_CLOSE, 0, 0); return 0;
        }
        return 0;
    }

    case WM_CLOSE:
        if (g_closeToTray && !g_reallyExit) { ShowWindow(hwnd, SW_HIDE); return 0; }
        if (!g_api.dll) PB_RequestServiceExit();
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        FlowsActivate(hwnd, FALSE);
        KillTimer(hwnd, TIMER_FLOWS_EXPIRE);
        FlowsClear();
        if (!g_api.dll) PB_CloseService();
        else
        {
            if (g_api.Stop) g_api.Stop();
            if (g_api.SetLogCallback) g_api.SetLogCallback(NULL);
            if (g_api.SetConnectionCallback) g_api.SetConnectionCallback(NULL);
        }
        TrayRemove();
        KillTimer(hwnd, TIMER_LOG);
        LogStoreFree(&g_connStore);    // release buffered + pending log lines + the lock
        LogStoreFree(&g_actStore);
        for (int i = 0; i < FONT_COUNT; i++) if (g_mainFonts[i]) DeleteObject(g_mainFonts[i]);
        if (g_hMenuFont) DeleteObject(g_hMenuFont);
        FreeThemeBrushes();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
// all dialogs (split out)
#include "ui/dialogs.h"


// Connects to the engine. Normal path: the ProxyBridgeSvc service (installed once by setup)
// so this process stays unprivileged. Fallback for a portable/unzipped copy with no service:
// load ProxyBridgeCore.dll in-process, which needs elevation - relaunch elevated once.
static BOOL IsElevated(void)
{
    BOOL elevated = FALSE; HANDLE tok = NULL;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
    {
        TOKEN_ELEVATION te; DWORD n = 0;
        if (GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &n)) elevated = te.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    return elevated;
}

static BOOL ConnectEngine(void)
{
    int rc = PB_LoadService(&g_api);
    if (rc == PB_IPC_OK) return TRUE;

    if (rc == PB_IPC_BUSY)
    {
        MessageBoxW(NULL, L"Another ProxyBridge window (possibly in a different user session) is already "
                          L"connected to the ProxyBridge service.\nClose it and try again.",
                    APP_TITLE, MB_OK | MB_ICONWARNING);
        return FALSE;
    }
    if (rc == PB_IPC_BAD_VERSION)
    {
        MessageBoxW(NULL, L"The installed ProxyBridge service is a different version than this program.\n"
                          L"Re-run the ProxyBridge installer.", APP_TITLE, MB_OK | MB_ICONERROR);
        return FALSE;
    }

    if (rc == PB_IPC_DENIED)
    {
        // The service refuses this account. Offer the elevated stand-alone mode as a fallback.
        if (MessageBoxW(NULL, L"This account is not allowed to use the ProxyBridge service.\n"
                              L"Ask an administrator to add you to the \"ProxyBridge Users\" group, then sign out and in.\n"
                              L"Run as administrator instead?",
                        APP_TITLE, MB_YESNO | MB_ICONWARNING) != IDYES)
            return FALSE;
    }

    // No service: portable mode.
    if (!IsElevated())
    {
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(NULL, exe, MAX_PATH);
        SHELLEXECUTEINFOW sei; ZeroMemory(&sei, sizeof(sei));
        sei.cbSize = sizeof(sei); sei.lpVerb = L"runas"; sei.lpFile = exe; sei.nShow = SW_SHOWNORMAL;
        ShellExecuteExW(&sei);   // on UAC cancel just exit
        return FALSE;
    }
    if (!PB_LoadDirect(&g_api))
    {
        MessageBoxW(NULL, L"Could not load ProxyBridgeCore.dll.\n"
                          L"Make sure it is in the same folder as this executable.",
                    APP_TITLE, MB_OK | MB_ICONERROR);
        return FALSE;
    }
    return TRUE;
}

// entry point
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, PWSTR cmd, int show)
{
    (void)hPrev;
    g_hInst = hInst;
    BOOL startMinimized = (cmd && wcsstr(cmd, L"--minimized") != NULL);

    {
        HDC sdc = GetDC(NULL);
        if (sdc) { int d = GetDeviceCaps(sdc, LOGPIXELSY); if (d >= 96) g_dpi = d; ReleaseDC(NULL, sdc); }
    }
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_LINK_CLASS | ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&icc);

    // Load the active profile.
    PB_GetActiveProfile(g_activeProfile, PB_NAME_MAX);
    UINT64 profile_stamp = PB_ProfileStamp(g_activeProfile);
    PB_ProfileLoad(g_activeProfile, &g_profile);
    g_trafficLog  = g_profile.trafficLogging;
    g_closeToTray = g_profile.closeToTray;
    g_zoom        = g_profile.fontZoom;
    g_lang        = (_wcsicmp(g_profile.language, L"zh") == 0) ? 1 : 0;

    // Refuse to start if another GUI or the CLI is already running - they'd both drive the
    // same engine (the service accepts one client at a time) and the same relay ports.
    if (AnotherInstanceRunning())
    {
        MessageBoxW(NULL, T(S_ERR_RUNNING), APP_TITLE, MB_OK | MB_ICONWARNING);
        return 0;
    }

    if (!ConnectEngine())
        return 1;

    g_autoClear   = g_profile.autoClearLogs;
    g_logEvery    = g_profile.logEveryConnection != 0;
    g_startup     = StartupIsEnabled();
    ApplyFilterSnapshot();

    BOOL light = PB_GetLightTheme();
    if (!(light ? SetThemeColors(TRUE) : CreateDarkBrushes())) return 1;

    WNDCLASSEXW wc; ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = WND_CLASS;
    wc.lpszMenuName = NULL;   // menu is built programmatically (localizable)
    if (!RegisterClassExW(&wc)) return 1;

    // 按截图的可见尺寸启动，补上两侧和底部的系统调整边框。
    int padding = GetSystemMetrics(SM_CXPADDEDBORDER);
    int winW = MulDiv(744, g_dpi, 96) + 2 * (GetSystemMetrics(SM_CXSIZEFRAME) + padding);
    int winH = MulDiv(600, g_dpi, 96) + GetSystemMetrics(SM_CYSIZEFRAME) + padding;
    {
        RECT wa;
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0))
        {
            int maxW = (wa.right - wa.left) * 9 / 10, maxH = (wa.bottom - wa.top) * 9 / 10;
            if (winW > maxW) winW = maxW;
            if (winH > maxH) winH = maxH;
        }
    }
    g_hMain = CreateWindowExW(0, WND_CLASS, APP_TITLE, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                              CW_USEDEFAULT, CW_USEDEFAULT, winW, winH, NULL, NULL, hInst, NULL);
    if (!g_hMain) return 1;

    // Center on the working area of the monitor the window landed on (CW_USEDEFAULT places
    // it top-left otherwise).
    {
        RECT wr; GetWindowRect(g_hMain, &wr);
        int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
        HMONITOR mon = MonitorFromWindow(g_hMain, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi; mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi))
        {
            int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - ww) / 2;
            int y = mi.rcWork.top  + (mi.rcWork.bottom - mi.rcWork.top - wh) / 2;
            SetWindowPos(g_hMain, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    BuildMainMenu(g_hMain);
    DrawMenuBar(g_hMain);
    TrayAdd(g_hMain);
    SyncMenuChecks(g_hMain);
    RebuildProfileMenu(g_hMain);
    UpdateTitle();

    // 先订阅事件，再复用服务中的配置或启动引擎。
    g_api.SetLogCallback(PBLogCb);
    g_api.SetConnectionCallback(PBConnCb);
    g_started = StartOrAttachEngine(profile_stamp);
    LogStoreAdd(&g_actStore, T(g_started ? S_STARTED : S_STARTFAIL));
    SyncMenuChecks(g_hMain);
    UpdateTitle();

    if (startMinimized) ShowWindow(g_hMain, SW_HIDE);   // launched by the logon task
    else
    {
        SelectTab(g_started ? MAIN_LIVE : MAIN_ACTIVITY_LOG);
        ShowWindow(g_hMain, show);
        UpdateWindow(g_hMain);
    }

    // Silent update check on startup (opt-out via the notification's "Don't Ask Again").
    if (PB_GetCheckUpdates()) UpdStartCheck(g_hMain, FALSE);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0)
    {
        if (IsDialogMessageW(g_hMain, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}
