// pb_service.c - ProxyBridgeSvc.exe
//
// LocalSystem Windows service that owns ProxyBridgeCore.dll (and so the WinDivert driver).
// The installer registers it once (admin); after that the GUI runs as a normal user and
// drives the engine over two named pipes (see pb_proto.h). This is why ProxyBridge.exe no
// longer needs "Run as administrator".
//
// 服务持有引擎和活动配置，客户端可主动请求停止服务并卸载驱动。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <aclapi.h>
#include <shlobj.h>
#include <sddl.h>
#include <lm.h>
#include <wtsapi32.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>
#include "pb_proto.h"
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "netapi32.lib")
#pragma comment(lib, "wtsapi32.lib")
#define PB_NO_SEARCH_FALLBACK   // SYSTEM service: load the engine only from our own directory
#include "../../gui/api/pb_api.h"

// Who may drive the engine: SYSTEM and Administrators, plus members of the local group below
// (the installer adds the installing user; an administrator can add or remove others with the
// normal Windows tools). Everyone else gets "access denied" on the pipe. Network logons are
// never allowed (PIPE_REJECT_REMOTE_CLIENTS). The group is looked up every time a pipe is
// created, so membership/SID changes need no service restart (members must sign in again).
#define PB_USERS_GROUP L"ProxyBridge Users"
// A group membership only reaches a user's token at the next sign-in, so the user who ran the
// installer is also remembered by SID (one value name per SID) and gets access immediately.
#define PB_SIDS_KEY L"SOFTWARE\\ProxyBridge\\AllowedSids"

static SERVICE_STATUS_HANDLE g_ssh = NULL;
enum { STOP_REQUESTED = 1, STOP_WITH_DRIVER };
static volatile LONG         g_stop = 0;
static HANDLE                g_worker = NULL;     // thread running the accept/serve loop

static HANDLE   g_ctl = INVALID_HANDLE_VALUE;
static HANDLE   g_evt = INVALID_HANDLE_VALUE;
static PBApi    g_api;
static CRITICAL_SECTION g_evt_lock;               // serialises event writes from engine threads
static volatile LONG g_evt_live = 0;              // 1 while an event pipe client is attached
static volatile UINT32 g_evt_serial;
static ULONGLONG g_evt_dropped;
static BOOL g_engine_running, g_engine_enabled = TRUE;
static PBProfileIds g_profile_ids;

static void SetState(DWORD state, DWORD exitCode)
{
    SERVICE_STATUS status = {0};
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwControlsAccepted = (state == SERVICE_RUNNING) ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    status.dwWin32ExitCode = exitCode;
    status.dwWaitHint = (state == SERVICE_STOP_PENDING || state == SERVICE_START_PENDING) ? 10000 : 0;
    if (g_ssh) SetServiceStatus(g_ssh, &status);
}

static BOOL WriteEvent(const BYTE *buf, DWORD len)
{
    DWORD written = 0;
    if (WriteFile(g_evt, buf, len, &written, NULL)) return written == len;
    DWORD error = GetLastError();
    if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA || error == ERROR_PIPE_NOT_CONNECTED)
        InterlockedExchange(&g_evt_live, 0);
    return FALSE;
}

static BOOL SendEvent(const BYTE *buf, DWORD len, UINT32 serial)
{
    if (!g_evt_live) return FALSE;
    EnterCriticalSection(&g_evt_lock);
    BOOL sent = FALSE;
    if (g_evt_live && (!serial || serial == g_evt_serial))
    {
        // 消息管道使用非阻塞写，GUI 来不及读时只丢日志。
        if (!serial && g_evt_dropped)
        {
            char notice[96];
            BYTE msg[128]; PbW w; PbW_Init(&w, msg, sizeof(msg));
            snprintf(notice, sizeof(notice), "[LOG] GUI event pipe full, dropped=%llu", g_evt_dropped);
            PbW_U32(&w, PBEVT_LOG); PbW_Str(&w, notice);
            if (WriteEvent(msg, w.len)) g_evt_dropped = 0;
        }
        sent = g_evt_live && WriteEvent(buf, len);
        if (!sent && !serial) g_evt_dropped++;
    }
    LeaveCriticalSection(&g_evt_lock);
    return sent;
}

static void OnLog(const char *msg)
{
    BYTE b[8192]; PbW w; PbW_Init(&w, b, sizeof(b));
    PbW_U32(&w, PBEVT_LOG); PbW_Str(&w, msg);
    if (w.ok) SendEvent(b, w.len, 0);
}

static void OnConn(const char *proc, DWORD pid, const char *ip, unsigned short port, const char *info)
{
    BYTE b[8192]; PbW w; PbW_Init(&w, b, sizeof(b));
    PbW_U32(&w, PBEVT_CONN); PbW_Str(&w, proc); PbW_U32(&w, pid);
    PbW_Str(&w, ip); PbW_U32(&w, port); PbW_Str(&w, info);
    if (w.ok) SendEvent(b, w.len, 0);
}

// proxy test runs on its own thread so the request that started it returns immediately
static volatile LONG g_test_busy = 0;
static HANDLE g_test_thread;
typedef struct { UINT32 id, serial; char host[512]; unsigned short port; } TestJob;

static void TestLineCb(const char *line, void *user)
{
    TestJob *job = (TestJob *)user;
    BYTE b[8192]; PbW w; PbW_Init(&w, b, sizeof(b));
    PbW_U32(&w, PBEVT_TEST_LINE); PbW_Str(&w, line);
    if (w.ok) SendEvent(b, w.len, job->serial);
}

static DWORD WINAPI TestThread(LPVOID arg)
{
    TestJob *j = (TestJob *)arg;
    int rc = g_api.TestProxyConfigEx ? g_api.TestProxyConfigEx(j->id, j->host, j->port, TestLineCb, j) : -1;
    BYTE b[16]; PbW w; PbW_Init(&w, b, sizeof(b));
    PbW_U32(&w, PBEVT_TEST_DONE); PbW_U32(&w, (UINT32)rc);
    for (int i = 0; i < 100 && !g_stop && g_evt_live && j->serial == g_evt_serial; i++)
    {
        if (SendEvent(b, w.len, j->serial)) break;
        Sleep(20);
    }
    free(j);
    InterlockedExchange(&g_test_busy, 0);
    return 0;
}

// request dispatch. Returns FALSE if the request was malformed.
static BOOL Dispatch(const BYTE *req, DWORD reqLen, PbW *resp)
{
    PbR r; PbR_Init(&r, req, reqLen);
    UINT32 op = PbR_U32(&r);
    UINT32 ret = 0;

    // scratch for string args
    static char proc[PB_STR_MAX + 1], hosts[PB_STR_MAX + 1], ports[4096], domains[PB_STR_MAX + 1];
    static char ip[512], user[512], pass[512], host[512];
    BOOL nUser = FALSE, nPass = FALSE, nHosts = FALSE, nPorts = FALSE, nDomains = FALSE, nProc = FALSE;

    switch (op)
    {
    case PBOP_HELLO: ret = PB_PROTO_VERSION; break;

    case PBOP_ADD_PROXY: {
        UINT32 type = PbR_U32(&r); PbR_Str(&r, ip, sizeof(ip), NULL); UINT32 port = PbR_U32(&r);
        PbR_Str(&r, user, sizeof(user), &nUser); PbR_Str(&r, pass, sizeof(pass), &nPass);
        UINT32 sd = PbR_U32(&r);
        if (!r.ok || type > 1 || port > 65535) return FALSE;
        ret = g_api.AddProxyConfig((PBProxyType)type, ip, (unsigned short)port, nUser ? NULL : user, nPass ? NULL : pass, sd != 0);
        break; }
    case PBOP_EDIT_PROXY: {
        UINT32 id = PbR_U32(&r), type = PbR_U32(&r); PbR_Str(&r, ip, sizeof(ip), NULL); UINT32 port = PbR_U32(&r);
        PbR_Str(&r, user, sizeof(user), &nUser); PbR_Str(&r, pass, sizeof(pass), &nPass);
        UINT32 sd = PbR_U32(&r);
        if (!r.ok || type > 1 || port > 65535) return FALSE;
        ret = g_api.EditProxyConfig(id, (PBProxyType)type, ip, (unsigned short)port, nUser ? NULL : user, nPass ? NULL : pass, sd != 0);
        break; }
    case PBOP_DELETE_PROXY: { UINT32 id = PbR_U32(&r); if (!r.ok) return FALSE; ret = g_api.DeleteProxyConfig(id); break; }

    case PBOP_TEST_PROXY_START: {
        UINT32 id = PbR_U32(&r); PbR_Str(&r, host, sizeof(host), NULL); UINT32 port = PbR_U32(&r);
        if (!r.ok || port > 65535) return FALSE;
        if (InterlockedCompareExchange(&g_test_busy, 1, 0) != 0) { ret = 0; break; }
        TestJob *j = (TestJob *)calloc(1, sizeof(*j));
        if (!j) { InterlockedExchange(&g_test_busy, 0); ret = 0; break; }
        j->id = id; j->serial = g_evt_serial; j->port = (unsigned short)port;
        strncpy_s(j->host, sizeof(j->host), host, _TRUNCATE);
        HANDLE t = CreateThread(NULL, 0, TestThread, j, 0, NULL);
        if (!t) { free(j); InterlockedExchange(&g_test_busy, 0); ret = 0; break; }
        if (g_test_thread) CloseHandle(g_test_thread);
        g_test_thread = t; ret = 1;
        break; }

    case PBOP_ADD_RULE: case PBOP_EDIT_RULE: {
        UINT32 id = (op == PBOP_EDIT_RULE) ? PbR_U32(&r) : 0;
        PbR_Str(&r, proc, sizeof(proc), &nProc); PbR_Str(&r, hosts, sizeof(hosts), &nHosts);
        PbR_Str(&r, ports, sizeof(ports), &nPorts); PbR_Str(&r, domains, sizeof(domains), &nDomains);
        UINT32 proto = PbR_U32(&r), action = PbR_U32(&r), cfg = PbR_U32(&r), localhost = PbR_U32(&r);
        if (!r.ok || proto > 2 || action > 2) return FALSE;
        if (op == PBOP_ADD_RULE)
            ret = g_api.AddRule(nProc ? NULL : proc, nHosts ? NULL : hosts, nPorts ? NULL : ports, nDomains ? NULL : domains,
                                (PBRuleProtocol)proto, (PBRuleAction)action, cfg, localhost != 0);
        else
            ret = g_api.EditRule(id, nProc ? NULL : proc, nHosts ? NULL : hosts, nPorts ? NULL : ports, nDomains ? NULL : domains,
                                 (PBRuleProtocol)proto, (PBRuleAction)action, cfg, localhost != 0);
        break; }
    case PBOP_ENABLE_RULE:  { UINT32 id = PbR_U32(&r); if (!r.ok) return FALSE; ret = g_api.EnableRule(id);  break; }
    case PBOP_DISABLE_RULE: { UINT32 id = PbR_U32(&r); if (!r.ok) return FALSE; ret = g_api.DisableRule(id); break; }
    case PBOP_DELETE_RULE:  { UINT32 id = PbR_U32(&r); if (!r.ok) return FALSE; ret = g_api.DeleteRule(id);  break; }
    case PBOP_MOVE_RULE:    { UINT32 id = PbR_U32(&r), pos = PbR_U32(&r); if (!r.ok) return FALSE; ret = g_api.MoveRuleToPosition(id, pos); break; }
    case PBOP_GET_RULE_POS: { UINT32 id = PbR_U32(&r); if (!r.ok) return FALSE; ret = g_api.GetRulePosition(id); break; }

    case PBOP_SET_TRAFFIC_LOG:  { UINT32 v = PbR_U32(&r); if (!r.ok) return FALSE; g_profile_ids.stamp = 0; g_api.SetTrafficLoggingEnabled(v != 0); break; }
    case PBOP_CLEAR_CONN_LOGS:  g_api.ClearConnectionLogs(); break;
    case PBOP_SET_LOG_ALL:      { UINT32 v = PbR_U32(&r); if (!r.ok) return FALSE; g_profile_ids.stamp = 0; g_api.SetLogEveryConnection(v != 0); break; }
    case PBOP_SET_ENABLED:      { UINT32 v = PbR_U32(&r); if (!r.ok) return FALSE; g_engine_enabled = v != 0; g_api.SetEnabled(g_engine_enabled); break; }
    case PBOP_GET_PROFILE:
        PbW_U32(resp, g_engine_running);
        PbW_U32(resp, g_engine_enabled);
        PbW_Profile(resp, &g_profile_ids);
        return resp->ok;
    case PBOP_SAVE_PROFILE: {
        PBProfileIds ids = {0};
        if (!PbR_Profile(&r, &ids) || r.pos != r.len) return FALSE;
        g_profile_ids = ids;
        ret = 1;
        break; }
    case PBOP_RESET_PROFILE:
        if (g_api.ResetProfile)
        {
            ZeroMemory(&g_profile_ids, sizeof(g_profile_ids));
            g_api.ResetProfile();
            ret = 1;
        }
        break;
    case PBOP_GET_FLOWS: {
        UINT32 max = PbR_U32(&r);
        if (!r.ok) return FALSE;
        BOOL withTotals = r.len - r.pos >= 4 && PbR_U32(&r) != 0;
        if (max > PB_FLOWS_MAX_GUI) max = PB_FLOWS_MAX_GUI;
        static PBFlow flows[PB_FLOWS_MAX_GUI];
        UINT32 n = (g_api.GetFlows != NULL && max > 0) ? g_api.GetFlows(flows, max) : 0;
        UINT64 sent, received;
        withTotals = withTotals && g_api.GetTrafficTotals && g_api.GetTrafficTotals(&sent, &received);
        UINT32 overhead = 4 + (withTotals ? 16 : 0);
        if (resp->cap - resp->len < overhead) return FALSE;
        UINT32 rowCap = (resp->cap - resp->len - overhead) / PB_FLOW_ROW_MAX;
        if (n > max) n = max;
        if (n > rowCap) n = rowCap;
        PbW_U32(resp, n);
        for (UINT32 i = 0; i < n; i++)
        {
            PBFlow *f = &flows[i];
            f->name[sizeof(f->name) - 1] = '\0'; f->host[sizeof(f->host) - 1] = '\0';     // never trust a terminator
            PbW_U64(resp, f->id);
            PbW_U32(resp, f->pid); PbW_U32(resp, (f->is_udp ? 1u : 0u) | (f->is_ipv6 ? 2u : 0u));
            PbW_U32(resp, f->port); PbW_U32(resp, f->proxy_config_id); PbW_U32(resp, f->rule_id); PbW_U32(resp, f->age_ms);
            PbW_U64(resp, f->sent); PbW_U64(resp, f->received);
            PbW_Str(resp, f->name); PbW_Str(resp, f->host);
        }
        if (withTotals) { PbW_U64(resp, sent); PbW_U64(resp, received); }
        return resp->ok;
    }
    case PBOP_START:
        if (!g_engine_running) g_engine_running = g_api.Start();
        ret = g_engine_running;
        break;
    case PBOP_STOP:
        ret = g_api.Stop();
        if (ret) g_engine_running = FALSE;
        break;
    case PBOP_EXIT_SERVICE:
        if (!r.ok || r.pos != r.len) return FALSE;
        ret = InterlockedCompareExchange(&g_stop, STOP_WITH_DRIVER, 0) == 0;
        break;
    default: return FALSE;
    }
    if (ret && ((op >= PBOP_ADD_PROXY && op <= PBOP_DELETE_PROXY) ||
                (op >= PBOP_ADD_RULE && op <= PBOP_MOVE_RULE)))
        g_profile_ids.stamp = 0;
    PbW_U32(resp, ret);
    return TRUE;
}

static void ClosePipes(void)
{
    InterlockedExchange(&g_evt_live, 0);
    EnterCriticalSection(&g_evt_lock);
    if (g_evt != INVALID_HANDLE_VALUE) { DisconnectNamedPipe(g_evt); CloseHandle(g_evt); g_evt = INVALID_HANDLE_VALUE; }
    LeaveCriticalSection(&g_evt_lock);
    if (g_ctl != INVALID_HANDLE_VALUE)
    {
        // 主动退出时保留管道里尚未读取的退出回执。
        if (g_stop != STOP_WITH_DRIVER) DisconnectNamedPipe(g_ctl);
        CloseHandle(g_ctl);
        g_ctl = INVALID_HANDLE_VALUE;
    }
}

static BOOL LooksLikeSid(const wchar_t *p)
{
    if (p[0] != L'S' || p[1] != L'-' || wcslen(p) > 80) return FALSE;
    for (; *p; p++) if (!((*p >= L'0' && *p <= L'9') || *p == L'-' || *p == L'S')) return FALSE;
    return TRUE;
}

static void BuildAccessSddl(wchar_t *out, size_t cap, BOOL logs)
{
    const wchar_t *access = logs ? L"(A;OICI;GRGX;;;" : L"(A;;GRGW;;;";
    wcscpy_s(out, cap, logs ? L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)" : L"D:(A;;GA;;;SY)(A;;GA;;;BA)");
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, PB_SIDS_KEY, 0, KEY_READ, &k) == ERROR_SUCCESS)
    {
        wchar_t nm[128];
        for (DWORD i = 0, n = 128; i < 8 && RegEnumValueW(k, i, nm, &n, NULL, NULL, NULL, NULL) == ERROR_SUCCESS; i++, n = 128)
            if (LooksLikeSid(nm)) { wcscat_s(out, cap, access); wcscat_s(out, cap, nm); wcscat_s(out, cap, L")"); }
        RegCloseKey(k);
    }
    BYTE sid[SECURITY_MAX_SID_SIZE]; DWORD sidLen = sizeof(sid);
    wchar_t dom[256]; DWORD domLen = 256; SID_NAME_USE use;
    if (!LookupAccountNameW(NULL, PB_USERS_GROUP, sid, &sidLen, dom, &domLen, &use) || use != SidTypeAlias)
        return;                                            // no group: administrators only
    LPWSTR str = NULL;
    if (ConvertSidToStringSidW(sid, &str))
    {
        wcscat_s(out, cap, access);
        wcscat_s(out, cap, str);
        wcscat_s(out, cap, L")");
        LocalFree(str);
    }
}

static void BuildPipeSddl(wchar_t *out, size_t cap) { BuildAccessSddl(out, cap, FALSE); }

static BOOL IsSystemOrAdmin(PSID sid)
{
    return sid && (IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid));
}

static BOOL IsProtectedLogDirectory(HANDLE folder)
{
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(folder, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return FALSE;

    PSID owner = NULL;
    PACL acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetSecurityInfo(folder, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                        &owner, NULL, &acl, NULL, &sd) != ERROR_SUCCESS) return FALSE;
    BOOL safe = IsSystemOrAdmin(owner) && acl != NULL;
    for (DWORD i = 0; safe && i < acl->AceCount; i++)
    {
        ACCESS_ALLOWED_ACE *ace;
        const DWORD readonly = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE | GENERIC_READ | GENERIC_EXECUTE;
        safe = GetAce(acl, i, (void **)&ace) && ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
               (!(ace->Mask & ~readonly) || IsSystemOrAdmin(&ace->SidStart));
    }
    LocalFree(sd);
    return safe;
}

static HANDLE OpenServiceLogDirectory(wchar_t *dir, size_t cap)
{
    wchar_t root[MAX_PATH], sddl[1024];
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_COMMON_APPDATA, NULL, SHGFP_TYPE_CURRENT, root)) ||
        swprintf(dir, cap, L"%ls\\ProxyBridgeLogs", root) < 0) return INVALID_HANDLE_VALUE;
    BuildAccessSddl(sddl, ARRAYSIZE(sddl), TRUE);
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL))
        return INVALID_HANDLE_VALUE;

    HANDLE folder = INVALID_HANDLE_VALUE;
    if (CreateDirectoryW(dir, &sa) || GetLastError() == ERROR_ALREADY_EXISTS)
    {
        // 固定目录句柄，拒绝链接及普通用户可以写入的既有目录。
        folder = CreateFileW(dir, READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (folder != INVALID_HANDLE_VALUE)
        {
            PACL acl;
            BOOL present, defaulted;
            if (!IsProtectedLogDirectory(folder) ||
                !GetSecurityDescriptorDacl(sa.lpSecurityDescriptor, &present, &acl, &defaulted) || !present || !acl ||
                SetSecurityInfo(folder, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                NULL, NULL, acl, NULL) != ERROR_SUCCESS)
            {
                CloseHandle(folder);
                folder = INVALID_HANDLE_VALUE;
            }
        }
    }
    LocalFree(sa.lpSecurityDescriptor);
    return folder;
}

static void CopyLegacyRuntimeLog(const wchar_t *source, const wchar_t *dest)
{
    HANDLE input = CreateFileW(source, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (input == INVALID_HANDLE_VALUE) return;
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileInformationByHandle(input, &info) && !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
    {
        // 新文件继承新目录的权限，已有日志保留。
        HANDLE output = CreateFileW(dest, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (output != INVALID_HANDLE_VALUE)
        {
            char buffer[16384];
            DWORD read, written;
            BOOL ok;
            while ((ok = ReadFile(input, buffer, sizeof(buffer), &read, NULL)) && read)
            {
                ok = WriteFile(output, buffer, read, &written, NULL) && written == read;
                if (!ok) break;
            }
            CloseHandle(output);
            if (!ok) DeleteFileW(dest);
        }
    }
    CloseHandle(input);
}

static void ImportLegacyRuntimeLogs(const wchar_t *dest_dir)
{
    wchar_t root[MAX_PATH], legacy[MAX_PATH], path[MAX_PATH + 64], dest[MAX_PATH + 64];
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, SHGFP_TYPE_CURRENT, root)) ||
        swprintf(legacy, ARRAYSIZE(legacy), L"%ls\\ProxyBridge\\logs", root) < 0) return;
    swprintf(path, ARRAYSIZE(path), L"%ls\\runtime-????????-??.log", legacy);
    WIN32_FIND_DATAW entry;
    HANDLE files = FindFirstFileW(path, &entry);
    if (files == INVALID_HANDLE_VALUE) return;
    FILETIME time;
    GetSystemTimeAsFileTime(&time);
    ULONGLONG now = ((ULONGLONG)time.dwHighDateTime << 32) | time.dwLowDateTime;
    do
    {
        if (entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        ULONGLONG changed = ((ULONGLONG)entry.ftLastWriteTime.dwHighDateTime << 32) | entry.ftLastWriteTime.dwLowDateTime;
        if (changed < now && now - changed > 25ull * 36000000000ull) continue;
        if (swprintf(path, ARRAYSIZE(path), L"%ls\\%ls", legacy, entry.cFileName) < 0 ||
            swprintf(dest, ARRAYSIZE(dest), L"%ls\\%ls", dest_dir, entry.cFileName) < 0) continue;
        CopyLegacyRuntimeLog(path, dest);
    } while (FindNextFileW(files, &entry));
    FindClose(files);
}

static HANDLE MakePipe(const wchar_t *name, BOOL first, DWORD openMode)
{
    wchar_t sddl[1024]; BuildPipeSddl(sddl, 1024);
    SECURITY_ATTRIBUTES sa; ZeroMemory(&sa, sizeof(sa)); sa.nLength = sizeof(sa);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL))
        return INVALID_HANDLE_VALUE;
    HANDLE h = CreateNamedPipeW(name,
        openMode | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1,                       // single instance: one client at a time
        PB_MSG_MAX, PB_MSG_MAX, 0, &sa);
    LocalFree(sa.lpSecurityDescriptor);
    return h;
}

// ConnectNamedPipe on a helper thread so a client that opens the control pipe but never
// opens the event pipe cannot wedge the service.
typedef struct { HANDLE pipe; BOOL ok; } ConnJob;
static DWORD WINAPI ConnThread(LPVOID a)
{
    ConnJob *c = (ConnJob *)a;
    c->ok = ConnectNamedPipe(c->pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
    return 0;
}

static void ServeClient(void)
{
    BYTE req[PB_MSG_MAX], rsp[PB_MSG_MAX];

    DWORD mode = PIPE_READMODE_MESSAGE | PIPE_NOWAIT;
    if (!SetNamedPipeHandleState(g_evt, &mode, NULL, NULL)) return;
    EnterCriticalSection(&g_evt_lock);
    if (++g_evt_serial == 0) g_evt_serial++;
    g_evt_dropped = 0;
    InterlockedExchange(&g_evt_live, 1);
    LeaveCriticalSection(&g_evt_lock);
    g_api.SetLogCallback(OnLog);
    g_api.SetConnectionCallback(OnConn);

    for (;;)
    {
        DWORD n = 0;
        if (!ReadFile(g_ctl, req, sizeof(req), &n, NULL) || g_stop) break;
        PbW w; PbW_Init(&w, rsp, sizeof(rsp));
        if (!Dispatch(req, n, &w) || !w.ok) break;       // malformed -> drop the client
        DWORD wr = 0;
        if (!WriteFile(g_ctl, rsp, w.len, &wr, NULL) || g_stop) break;
    }

    InterlockedExchange(&g_evt_live, 0);
    g_api.SetLogCallback(NULL);
    g_api.SetConnectionCallback(NULL);
}

static DWORD WINAPI WorkerMain(LPVOID arg)
{
    (void)arg;
    // Every pipe instance is created with FILE_FLAG_FIRST_PIPE_INSTANCE: if another process already
    // owns the pipe name (squatting), creation fails and we retry instead of serving next to it.
    const BOOL first = TRUE;
    while (!g_stop)
    {
        g_ctl = MakePipe(PB_PIPE_CTL, first, PIPE_ACCESS_DUPLEX);
        g_evt = MakePipe(PB_PIPE_EVT, first, PIPE_ACCESS_OUTBOUND);
        if (g_ctl == INVALID_HANDLE_VALUE || g_evt == INVALID_HANDLE_VALUE) { ClosePipes(); Sleep(1000); continue; }

        if (!ConnectNamedPipe(g_ctl, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) { ClosePipes(); continue; }
        if (g_stop) { ClosePipes(); break; }

        ConnJob cj = { g_evt, FALSE };
        HANDLE ct = CreateThread(NULL, 0, ConnThread, &cj, 0, NULL);
        if (ct)
        {
            if (WaitForSingleObject(ct, 5000) == WAIT_TIMEOUT)
            {
                CancelSynchronousIo(ct);
                WaitForSingleObject(ct, INFINITE);
            }
            CloseHandle(ct);
        }
        if (cj.ok && !g_stop) ServeClient();
        if (g_stop == STOP_WITH_DRIVER) SetState(SERVICE_STOP_PENDING, 0);
        ClosePipes();
    }
    return 0;
}

static void WINAPI SvcCtrl(DWORD code)
{
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_SHUTDOWN)
    {
        if (g_stop) return;
        SetState(SERVICE_STOP_PENDING, 0);
        if (InterlockedCompareExchange(&g_stop, STOP_REQUESTED, 0) != 0) return;
        if (g_worker) CancelSynchronousIo(g_worker);          // unblock ReadFile / ConnectNamedPipe
        // wake a ConnectNamedPipe that has not started yet
        HANDLE h = CreateFileW(PB_PIPE_CTL, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
}

static BOOL IsInstalledWinDivert(SC_HANDLE driver)
{
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, path, ARRAYSIZE(path));
    if (!len || len >= ARRAYSIZE(path)) return FALSE;
    wchar_t *name = wcsrchr(path, L'\\');
    if (!name) return FALSE;
    ++name;
    if (wcscpy_s(name, ARRAYSIZE(path) - (size_t)(name - path), L"WinDivert64.sys")) return FALSE;

    union { QUERY_SERVICE_CONFIGW info; BYTE buffer[8192]; } config;
    DWORD needed;
    if (!QueryServiceConfigW(driver, &config.info, sizeof(config), &needed) ||
        config.info.dwServiceType != SERVICE_KERNEL_DRIVER) return FALSE;

    // 驱动服务名是共享的，只处理安装目录内的驱动。
    wchar_t *image = config.info.lpBinaryPathName;
    if (!image) return FALSE;
    if (*image == L'"')
    {
        wchar_t *end = wcschr(++image, L'"');
        if (!end || end[1]) return FALSE;
        *end = L'\0';
    }
    if (wcsncmp(image, L"\\??\\", 4) == 0 || wcsncmp(image, L"\\\\?\\", 4) == 0) image += 4;
    return CompareStringOrdinal(path, -1, image, -1, TRUE) == CSTR_EQUAL;
}

static void UnloadWinDivert(void)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return;
    SC_HANDLE driver = OpenServiceW(scm, L"WinDivert", SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | SERVICE_STOP | DELETE);
    if (driver)
    {
        if (IsInstalledWinDivert(driver))
        {
            SERVICE_STATUS status;
            ControlService(driver, SERVICE_CONTROL_STOP, &status);
            if (QueryServiceStatus(driver, &status) && status.dwCurrentState == SERVICE_STOPPED)
                DeleteService(driver);
        }
        CloseServiceHandle(driver);
    }
    CloseServiceHandle(scm);
}

static void WINAPI SvcMain(DWORD argc, LPWSTR *argv)
{
    (void)argc; (void)argv;
    g_ssh = RegisterServiceCtrlHandlerW(PB_SERVICE_NAME, SvcCtrl);
    if (!g_ssh) return;
    SetState(SERVICE_START_PENDING, 0);
    if (!PB_LoadDirect(&g_api) || !g_api.ResetProfile)
    {
        PB_UnloadDirect(&g_api);
        SetState(SERVICE_STOPPED, ERROR_PROC_NOT_FOUND);
        return;
    }
    wchar_t log_dir[MAX_PATH];
    HANDLE log_folder = g_api.SetLogDirectory ? OpenServiceLogDirectory(log_dir, ARRAYSIZE(log_dir)) : INVALID_HANDLE_VALUE;
    if (log_folder != INVALID_HANDLE_VALUE)
    {
        ImportLegacyRuntimeLogs(log_dir);
        g_api.SetLogDirectory(log_dir);
    }
    InitializeCriticalSection(&g_evt_lock);

    g_worker = CreateThread(NULL, 0, WorkerMain, NULL, 0, NULL);
    if (!g_worker)
    {
        DWORD error = GetLastError();
        if (log_folder != INVALID_HANDLE_VALUE) CloseHandle(log_folder);
        DeleteCriticalSection(&g_evt_lock);
        PB_UnloadDirect(&g_api);
        SetState(SERVICE_STOPPED, error);
        return;
    }
    SetState(SERVICE_RUNNING, 0);

    WaitForSingleObject(g_worker, INFINITE);
    CloseHandle(g_worker); g_worker = NULL;
    if (g_engine_running) g_api.Stop();
    if (g_stop == STOP_WITH_DRIVER) UnloadWinDivert();
    if (log_folder != INVALID_HANDLE_VALUE) CloseHandle(log_folder);
    if (g_test_thread) CloseHandle(g_test_thread);
    DeleteCriticalSection(&g_evt_lock);
    // SCM 退出后进程统一回收模块，避免卸载仍有检测线程执行的 DLL。
    SetState(SERVICE_STOPPED, 0);
}

// "ProxyBridgeSvc.exe --setup-users" (run by the installer, elevated): create the local group
// and add the user who is signed in at the console. Returns 0 on success.
static int SetupUsers(void)
{
    LOCALGROUP_INFO_1 gi; gi.lgrpi1_name = (LPWSTR)PB_USERS_GROUP;
    gi.lgrpi1_comment = L"Users allowed to control the ProxyBridge engine service";
    NET_API_STATUS st = NetLocalGroupAdd(NULL, 1, (LPBYTE)&gi, NULL);
    if (st != NERR_Success && st != NERR_GroupExists && st != ERROR_ALIAS_EXISTS) return 2;

    DWORD sess = WTSGetActiveConsoleSessionId();
    if (sess == 0xFFFFFFFF) return 0;                      // nobody signed in: group only
    LPWSTR user = NULL, domain = NULL; DWORD n = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sess, WTSUserName, &user, &n) || !user || !user[0])
        { if (user) WTSFreeMemory(user); return 0; }
    WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sess, WTSDomainName, &domain, &n);
    wchar_t full[512];
    if (domain && domain[0]) swprintf(full, 512, L"%s\\%s", domain, user); else wcscpy_s(full, 512, user);
    if (domain) WTSFreeMemory(domain);
    WTSFreeMemory(user);

    // remember the user by SID so access works before the next sign-in (see PB_SIDS_KEY)
    {
        BYTE sid[SECURITY_MAX_SID_SIZE]; DWORD sl = sizeof(sid); wchar_t d2[256]; DWORD dl = 256; SID_NAME_USE use;
        LPWSTR str = NULL;
        if (LookupAccountNameW(NULL, full, sid, &sl, d2, &dl, &use) && use == SidTypeUser && ConvertSidToStringSidW(sid, &str))
        {
            HKEY k;
            if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, PB_SIDS_KEY, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS)
            {
                DWORD one = 1; RegSetValueExW(k, str, 0, REG_DWORD, (const BYTE *)&one, sizeof(one));
                RegCloseKey(k);
            }
            LocalFree(str);
        }
    }

    LOCALGROUP_MEMBERS_INFO_3 mi; mi.lgrmi3_domainandname = full;
    st = NetLocalGroupAddMembers(NULL, PB_USERS_GROUP, 3, (LPBYTE)&mi, 1);
    return (st == NERR_Success || st == ERROR_MEMBER_IN_ALIAS) ? 0 : 3;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc >= 2 && wcscmp(argv[1], L"--setup-users") == 0)
        return SetupUsers();
    // The engine DLL is loaded from our own directory by absolute path (PB_LoadDirect), and the
    // service must never search the CWD / PATH for it.
    SetDllDirectoryW(L"");
    SERVICE_TABLE_ENTRYW table[] = { { (LPWSTR)PB_SERVICE_NAME, SvcMain }, { NULL, NULL } };
    if (!StartServiceCtrlDispatcherW(table))
    {
        fwprintf(stderr, L"ProxyBridgeSvc is a Windows service; it is started by the Service Control Manager.\n");
        return 1;
    }
    return 0;
}
