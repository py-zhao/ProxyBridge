// 实时连接页按进程名聚合引擎快照，用虚拟列表按需生成单元格文本。

#define FLOW_ROWS_MAX   1200
#define FLOW_POLL_MS    1000
#define FLOW_CLOSED_MS  3000
#define IDC_FLOWS       3010
#define IDC_FLOWS_CLEAR 3011
#define IDC_FLOWS_SEARCH 3012
#define IDC_FLOWS_ACTIVE 3013
#define TIMER_FLOWS     2
#define TIMER_FLOWS_EXPIRE 3

enum {
    FLOW_COL_APP, FLOW_COL_TARGET, FLOW_COL_PROTO, FLOW_COL_STATUS,
    FLOW_COL_RULE, FLOW_COL_SENT, FLOW_COL_RECV, FLOW_COL_PROXY, FLOW_COL_COUNT
};

typedef struct {
    UINT64    id;
    DWORD     pid;
    UINT32    proxyId;
    UINT32    ruleId;             // engine id of the rule that matched (0 = not known)
    ULONGLONG firstSeen;          // tick when the connection started (engine age when known, else first poll that saw it)
    ULONGLONG closedAt;           // 0 = still alive
    UINT64    sent, received;
    UINT16    port;
    UINT8     udp, v6;
    BOOL      expanded;           // 同名组存在期间保留展开状态
    wchar_t   name[40];
    char      host[64];           // UTF-8
} FlowRow;

static FlowRow* g_fl = NULL;      // rows, in the order they appeared
static int      g_flN = 0, g_flCap = 0;
// 负数为汇总行，普通索引为单条连接，加上 FLOW_ROWS_MAX 表示缩进的子行。
static int*     g_flView = NULL;
static int      g_flViewN;
static wchar_t  g_flSearch[128];
static BOOL     g_flOnlyActive;
static int      g_flSortCol = FLOW_COL_STATUS, g_flSortAsc = 0;
static ULONGLONG g_flNow = 0;     // tick of the last poll (cell text is computed against it)
static HWND     g_hFlows = NULL, g_hFlowsClear = NULL;
static PBFlow*  g_flSnap = NULL;  // snapshot buffer, allocated only while the tab is open
typedef struct { UINT64 sent, received; ULONGLONG tick; } FlowTraffic;
static FlowTraffic g_flPrevTraffic, g_flSnapTraffic, g_flTrafficRate;

typedef struct {
    int first, count, active, protocols;
    UINT64 sent, received;
    BOOL sameTarget, sameRule, sameProxy, expanded;
} FlowGroup;

static FlowGroup g_flGroups[FLOW_ROWS_MAX];
static int g_flMembers[FLOW_ROWS_MAX], g_flGroupOrder[FLOW_ROWS_MAX];

static void FlowsClear(void)
{
    free(g_fl); free(g_flView);
    g_fl = NULL; g_flView = NULL; g_flN = g_flCap = g_flViewN = 0;
}

// 引擎的代理 ID 为 0 时，实际使用第一条代理配置。
static UINT32 FlowProxyId(UINT32 id)
{
    return id == 0 && g_profile.cfgCount > 0 ? g_profile.cfg[0].nativeId : id;
}

static int FlowCmp(const void* a, const void* b)
{
    const FlowRow* x = &g_fl[*(const int*)a]; const FlowRow* y = &g_fl[*(const int*)b];
    int c = 0;
    switch (g_flSortCol)
    {
    case FLOW_COL_APP:
        c = CompareStringOrdinal(x->name, -1, y->name, -1, TRUE) - CSTR_EQUAL;
        if (!c) c = (x->pid > y->pid) - (x->pid < y->pid);
        break;
    case FLOW_COL_TARGET:
        c = _stricmp(x->host, y->host);
        if (!c) c = (x->port > y->port) - (x->port < y->port);
        break;
    case FLOW_COL_PROTO:  c = (x->udp > y->udp) - (x->udp < y->udp); break;
    case FLOW_COL_STATUS: c = (x->firstSeen > y->firstSeen) - (x->firstSeen < y->firstSeen); break;
    case FLOW_COL_RULE:   c = (x->ruleId > y->ruleId) - (x->ruleId < y->ruleId); break;
    case FLOW_COL_SENT:   c = (x->sent > y->sent) - (x->sent < y->sent); break;
    case FLOW_COL_RECV:   c = (x->received > y->received) - (x->received < y->received); break;
    case FLOW_COL_PROXY:
    {
        UINT32 left = FlowProxyId(x->proxyId), right = FlowProxyId(y->proxyId);
        c = (left > right) - (left < right);
        break;
    }
    }
    if (c == 0) c = (x->id > y->id) - (x->id < y->id);                 // stable
    return g_flSortAsc ? c : -c;
}
static void FlowUtf8(const char* s, wchar_t* out, int cch);

static int FlowCmpByName(const void* a, const void* b)
{
    const wchar_t* x = g_fl[*(const int*)a].name;
    const wchar_t* y = g_fl[*(const int*)b].name;
    int c = CompareStringOrdinal(x, -1, y, -1, TRUE) - CSTR_EQUAL;
    return c ? c : FlowCmp(a, b);
}

static int FlowGroupCmp(const void* a, const void* b)
{
    const FlowGroup* x = &g_flGroups[*(const int*)a];
    const FlowGroup* y = &g_flGroups[*(const int*)b];
    if (g_flSortCol == FLOW_COL_SENT || g_flSortCol == FLOW_COL_RECV)
    {
        UINT64 left = g_flSortCol == FLOW_COL_SENT ? x->sent : x->received;
        UINT64 right = g_flSortCol == FLOW_COL_SENT ? y->sent : y->received;
        if (left != right) return g_flSortAsc == (left < right) ? -1 : 1;
    }
    return FlowCmp(&g_flMembers[x->first], &g_flMembers[y->first]);
}

static void FlowsSortView(void)
{
    g_flViewN = 0;
    int memberCount = 0, groupCount = 0;
    for (int i = 0; i < g_flN; i++)
    {
        if (g_flOnlyActive && g_fl[i].closedAt) continue;
        if (g_flSearch[0] && !ContainsCI(g_fl[i].name, g_flSearch)) continue;
        g_flMembers[memberCount++] = i;
    }
    qsort(g_flMembers, (size_t)memberCount, sizeof(int), FlowCmpByName);
    for (int i = 0; i < memberCount;)
    {
        const FlowRow* first = &g_fl[g_flMembers[i]];
        FlowGroup* group = &g_flGroups[groupCount];
        ZeroMemory(group, sizeof(*group));
        group->first = i;
        group->sameTarget = group->sameRule = group->sameProxy = TRUE;
        UINT32 proxyId = FlowProxyId(first->proxyId);
        do
        {
            const FlowRow* row = &g_fl[g_flMembers[i++]];
            group->count++;
            group->active += row->closedAt == 0;
            group->protocols |= row->udp ? 2 : 1;
            group->sent += min(~(UINT64)0 - group->sent, row->sent);
            group->received += min(~(UINT64)0 - group->received, row->received);
            group->sameTarget &= row->port == first->port && !_stricmp(row->host, first->host);
            group->sameRule &= row->ruleId == first->ruleId;
            group->sameProxy &= FlowProxyId(row->proxyId) == proxyId;
            group->expanded |= row->expanded;
        } while (i < memberCount && first->name[0] &&
                 CompareStringOrdinal(first->name, -1, g_fl[g_flMembers[i]].name, -1, TRUE) == CSTR_EQUAL);
        g_flGroupOrder[groupCount] = groupCount;
        groupCount++;
    }
    qsort(g_flGroupOrder, (size_t)groupCount, sizeof(int), FlowGroupCmp);
    for (int i = 0; i < groupCount; i++)
    {
        int index = g_flGroupOrder[i];
        const FlowGroup* group = &g_flGroups[index];
        if (group->count == 1)
            g_flView[g_flViewN++] = g_flMembers[group->first];
        else
        {
            g_flView[g_flViewN++] = ~index;
            if (group->expanded)
                for (int j = 0; j < group->count; j++)
                {
                    int member = g_flMembers[group->first + j];
                    g_fl[member].expanded = TRUE;
                    g_flView[g_flViewN++] = FLOW_ROWS_MAX + member;
                }
        }
    }
}

// ---- keeping the rows ----
static void FlowSet(FlowRow* r, const PBFlow* s)
{
    if (s->name[0] || r->pid != s->pid)
    {
        char name[sizeof(s->name)];
        memcpy(name, s->name, sizeof(name));
        name[sizeof(name) - 1] = 0;
        FlowUtf8(name, r->name, ARRAYSIZE(r->name));
    }
    r->pid = s->pid; r->proxyId = s->proxy_config_id; r->ruleId = s->rule_id; r->port = s->port; r->udp = s->is_udp; r->v6 = s->is_ipv6;
    r->sent = s->sent; r->received = s->received;
    memcpy(r->host, s->host, sizeof(r->host)); r->host[sizeof(r->host) - 1] = 0;
}

static BOOL FlowsRemoveClosed(ULONGLONG now, BOOL all)
{
    int kept = 0;
    for (int i = 0; i < g_flN; i++)
    {
        ULONGLONG closed = g_fl[i].closedAt;
        if (closed && (all || (now >= closed && now - closed >= FLOW_CLOSED_MS))) continue;
        if (kept != i) g_fl[kept] = g_fl[i];
        kept++;
    }
    BOOL changed = kept != g_flN;
    g_flN = kept;
    return changed;
}

// Merges one snapshot (n flows) into the rows. `truncated` = the engine had more flows than it returned, so a flow
// that is missing from the snapshot may still be alive and must not be marked finished.
static void FlowsApply(const PBFlow* snap, int n, BOOL truncated, ULONGLONG now)
{
    BOOL removed = FlowsRemoveClosed(now, FALSE);
    int oldN = g_flN;
    unsigned char* seen = oldN > 0 ? (unsigned char*)calloc((size_t)oldN, 1) : NULL;
    if (oldN > 0 && seen == NULL)
    {
        if (removed) FlowsSortView();
        return;
    }

    for (int i = 0; i < n; i++)
    {
        const PBFlow* s = &snap[i];
        int j = 0;
        while (j < oldN && g_fl[j].id != s->id) j++;                   // a few hundred rows at most, once a second
        ULONGLONG start = (s->age_ms != 0xFFFFFFFFu && s->age_ms <= now) ? now - s->age_ms : now;
        if (j < oldN)
        {
            seen[j] = 1;
            FlowRow* r = &g_fl[j];
            if (r->closedAt) { r->closedAt = 0; r->firstSeen = start; } // an idle UDP flow that woke up again
            FlowSet(r, s);
        }
        else if (g_flN < FLOW_ROWS_MAX)
        {
            if (g_flN == g_flCap)
            {
                int nc = g_flCap ? g_flCap * 2 : 64;
                FlowRow* g = (FlowRow*)realloc(g_fl, (size_t)nc * sizeof(FlowRow));
                if (!g) continue;
                g_fl = g; g_flCap = nc;
            }
            FlowRow* r = &g_fl[g_flN++];
            ZeroMemory(r, sizeof(*r));
            r->id = s->id; r->firstSeen = start;
            FlowSet(r, s);
        }
        else                                                           // full: the oldest finished row makes room
        {
            int e = -1;
            for (int q = 0; q < oldN; q++)
                if (g_fl[q].closedAt && (e < 0 || g_fl[q].closedAt < g_fl[e].closedAt)) e = q;
            if (e >= 0)
            {
                seen[e] = 1;                                           // the new flow lives in this slot now
                FlowRow* r = &g_fl[e];
                ZeroMemory(r, sizeof(*r));
                r->id = s->id; r->firstSeen = start;
                FlowSet(r, s);
            }
        }
    }
    if (!truncated)
        for (int j = 0; j < oldN; j++)
            if (!seen[j] && g_fl[j].closedAt == 0) g_fl[j].closedAt = now;
    free(seen);

    // 展开时每组多一行汇总，每组至少包含两条连接。
    int* v = (int*)realloc(g_flView, (size_t)max(1, g_flN + g_flN / 2) * sizeof(int));
    if (!v) { g_flN = g_flViewN = 0; return; }
    g_flView = v;
    g_flNow = now;
    FlowsSortView();
}

// ---- cell text ----
static void FlowDuration(ULONGLONG ms, wchar_t* out, int cch)
{
    ULONGLONG s = ms / 1000;
    if (s >= 3600) _snwprintf_s(out, cch, _TRUNCATE, L"%llu:%02llu:%02llu", s / 3600, (s / 60) % 60, s % 60);
    else           _snwprintf_s(out, cch, _TRUNCATE, L"%llu:%02llu", s / 60, s % 60);
}
static void FlowBytes(UINT64 b, wchar_t* out, int cch)
{
    if (b < 1024)                  _snwprintf_s(out, cch, _TRUNCATE, L"%llu B", b);
    else if (b < 1024ull * 1024)   _snwprintf_s(out, cch, _TRUNCATE, L"%.1f KB", (double)b / 1024.0);
    else if (b < 1024ull << 20)    _snwprintf_s(out, cch, _TRUNCATE, L"%.1f MB", (double)b / (1024.0 * 1024.0));
    else                           _snwprintf_s(out, cch, _TRUNCATE, L"%.2f GB", (double)b / (1024.0 * 1024.0 * 1024.0));
}
static void FlowUtf8(const char* s, wchar_t* out, int cch)
{
    if (cch <= 0) return;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cch) == 0) out[0] = 0;
}
static void FlowRuleText(UINT32 id, wchar_t* out, int cch)
{
    for (int i = 0; id && i < g_profile.ruleCount; i++)
    {
        const PBRule* rule = &g_profile.rule[i];
        if (rule->nativeId != id) continue;
        lstrcpynW(out, rule->name[0] ? rule->name : rule->proc, cch);
        return;
    }
    lstrcpynW(out, L"\x2014", cch);
}

static void FlowProxyText(UINT32 id, wchar_t* out, int cch)
{
    id = FlowProxyId(id);
    for (int i = 0; id && i < g_profile.cfgCount; i++)
    {
        const PBConfig* proxy = &g_profile.cfg[i];
        if (proxy->nativeId != id) continue;
        if (proxy->name[0])
        {
            lstrcpynW(out, proxy->name, cch);
            return;
        }
        if (proxy->storedId) id = proxy->storedId;
        break;
    }
    if (id) _snwprintf_s(out, cch, _TRUNCATE, L"#%lu", (unsigned long)id);
    else lstrcpynW(out, L"\x2014", cch);
}

static void FlowText(const FlowRow* r, int col, ULONGLONG now, wchar_t* out, int cch)
{
    wchar_t a[96], b[64];
    if (cch <= 0) return;
    out[0] = 0;
    switch (col)
    {
    case FLOW_COL_APP:
        if (r->name[0]) _snwprintf_s(out, cch, _TRUNCATE, L"%s (%lu)", r->name, (unsigned long)r->pid);
        else            _snwprintf_s(out, cch, _TRUNCATE, L"PID %lu", (unsigned long)r->pid);
        break;
    case FLOW_COL_TARGET:
        FlowUtf8(r->host, a, 96);
        if (wcschr(a, L':')) _snwprintf_s(out, cch, _TRUNCATE, L"[%s]:%u", a, r->port);       // an IPv6 literal
        else                 _snwprintf_s(out, cch, _TRUNCATE, L"%s:%u", a, r->port);
        break;
    case FLOW_COL_PROTO: lstrcpynW(out, r->udp ? L"UDP" : L"TCP", cch); break;
    case FLOW_COL_STATUS:
        if (r->closedAt) { FlowDuration(r->closedAt - r->firstSeen, b, 64); _snwprintf_s(out, cch, _TRUNCATE, L"%s %s", T(S_FL_CLOSED), b); }
        else             FlowDuration(now > r->firstSeen ? now - r->firstSeen : 0, out, cch);
        break;
    case FLOW_COL_RULE: FlowRuleText(r->ruleId, out, cch); break;
    case FLOW_COL_PROXY: FlowProxyText(r->proxyId, out, cch); break;
    case FLOW_COL_SENT: FlowBytes(r->sent, out, cch); break;
    case FLOW_COL_RECV: FlowBytes(r->received, out, cch); break;
    }
}

static void FlowGroupText(const FlowGroup* group, int col, wchar_t* out, int cch)
{
    const FlowRow* first = &g_fl[g_flMembers[group->first]];
    switch (col)
    {
    case FLOW_COL_APP:
        _snwprintf_s(out, cch, _TRUNCATE, L"%s %s (%d)",
                     group->expanded ? L"\x25BE" : L"\x25B8", first->name, group->count);
        break;
    case FLOW_COL_TARGET:
        if (group->sameTarget) FlowText(first, col, g_flNow, out, cch);
        else if (cch > 0) out[0] = 0;
        break;
    case FLOW_COL_PROTO: lstrcpynW(out, group->protocols == 3 ? L"TCP/UDP" : first->udp ? L"UDP" : L"TCP", cch); break;
    case FLOW_COL_STATUS:
        _snwprintf_s(out, cch, _TRUNCATE, T(S_FL_GROUP_STATUS), group->active);
        break;
    case FLOW_COL_RULE:
        if (group->sameRule) FlowRuleText(first->ruleId, out, cch);
        else lstrcpynW(out, T(S_FL_GROUP_RULES), cch);
        break;
    case FLOW_COL_PROXY:
        if (group->sameProxy) FlowProxyText(first->proxyId, out, cch);
        else lstrcpynW(out, T(S_FL_GROUP_PROXIES), cch);
        break;
    case FLOW_COL_SENT: FlowBytes(group->sent, out, cch); break;
    case FLOW_COL_RECV: FlowBytes(group->received, out, cch); break;
    }
}

static void FlowViewText(int index, int col, wchar_t* out, int cch)
{
    int item = g_flView[index];
    if (item < 0)
        FlowGroupText(&g_flGroups[~item], col, out, cch);
    else if (item >= FLOW_ROWS_MAX && col == FLOW_COL_APP)
    {
        wchar_t text[64];
        FlowText(&g_fl[item - FLOW_ROWS_MAX], col, g_flNow, text, ARRAYSIZE(text));
        _snwprintf_s(out, cch, _TRUNCATE, L"    %s", text);
    }
    else
        FlowText(&g_fl[item % FLOW_ROWS_MAX], col, g_flNow, out, cch);
}

// ---- the window ----
static void StyleListView(HWND lv, DWORD extraExStyle);        // dialogs.h

static const int g_flColStr[FLOW_COL_COUNT] = {
    S_FL_COL_APP, S_FL_COL_TARGET, S_FL_COL_PROTO, S_FL_COL_STATUS,
    S_FL_COL_RULE, S_FL_COL_SENT, S_FL_COL_RECV, S_FL_COL_PROXY
};

static void FlowsSetColumns(void)
{
    for (int i = 0; i < FLOW_COL_COUNT; i++)
    {
        LVCOLUMNW c; c.mask = LVCF_TEXT; c.pszText = (LPWSTR)T(g_flColStr[i]);
        ListView_SetColumn(g_hFlows, i, &c);
    }
}

static HWND FlowsCreate(HWND parent)
{
    g_hFlows = CreateWindowExW(0, WC_LISTVIEWW, NULL,
                               WS_CHILD | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS | LVS_SINGLESEL,
                               0, 0, 0, 0, parent, (HMENU)(UINT_PTR)IDC_FLOWS, g_hInst, NULL);
    if (!g_hFlows) return NULL;
    StyleListView(g_hFlows, LVS_EX_LABELTIP);
    static const int w[FLOW_COL_COUNT] = { 134, 146, 54, 104, 78, 56, 62, 76 };
    LVCOLUMNW c; c.mask = LVCF_TEXT | LVCF_WIDTH;
    for (int i = 0; i < FLOW_COL_COUNT; i++) { c.pszText = (LPWSTR)T(g_flColStr[i]); c.cx = Sc(w[i]); ListView_InsertColumn(g_hFlows, i, &c); }
    int order[] = { FLOW_COL_APP, FLOW_COL_TARGET, FLOW_COL_PROTO, FLOW_COL_RULE, FLOW_COL_PROXY,
                    FLOW_COL_SENT, FLOW_COL_RECV, FLOW_COL_STATUS };
    ListView_SetColumnOrderArray(g_hFlows, ARRAYSIZE(order), order);
    g_hFlowsClear = CreateWindowExW(0, L"BUTTON", T(S_FL_CLEAR), WS_CHILD | BS_OWNERDRAW | WS_TABSTOP,
                                    0, 0, 0, 0, parent, (HMENU)(UINT_PTR)IDC_FLOWS_CLEAR, g_hInst, NULL);
    return g_hFlows;
}

static void FlowsRefreshList(DWORD flags)
{
    if (!g_hFlows) return;
    ListView_SetItemCountEx(g_hFlows, g_flViewN, flags);
    InvalidateRect(g_hFlows, NULL, FALSE);
}

static void FlowsSetExpanded(int row, int expand)
{
    if (row < 0 || row >= g_flViewN || g_flView[row] >= 0) return;
    const FlowGroup* group = &g_flGroups[~g_flView[row]];
    BOOL expanded = expand < 0 ? !group->expanded : expand != 0;
    if (group->expanded == expanded) return;
    const wchar_t* name = g_fl[g_flMembers[group->first]].name;
    for (int i = 0; i < g_flN; i++)
        if (CompareStringOrdinal(name, -1, g_fl[i].name, -1, TRUE) == CSTR_EQUAL)
            g_fl[i].expanded = expanded;
    FlowsSortView();
    FlowsRefreshList(LVSICF_NOINVALIDATEALL | LVSICF_NOSCROLL);
}

static void FlowsSetFilter(const wchar_t* name, BOOL onlyActive)
{
    lstrcpynW(g_flSearch, name, ARRAYSIZE(g_flSearch));
    g_flOnlyActive = onlyActive;
    FlowsSortView();
    FlowsRefreshList(0);
}

static void FlowsClearClosed(void)
{
    if (FlowsRemoveClosed(0, TRUE))
    {
        FlowsSortView();
        FlowsRefreshList(LVSICF_NOINVALIDATEALL);
    }
    KillTimer(g_hMain, TIMER_FLOWS_EXPIRE);
}

// 到最早一条关闭记录的到期时间再唤醒，避免每次刷新重新计时。
static void FlowsScheduleExpiry(ULONGLONG now)
{
    if (!g_hMain) return;
    ULONGLONG next = 0;
    for (int i = 0; i < g_flN; i++)
    {
        if (!g_fl[i].closedAt) continue;
        ULONGLONG expires = g_fl[i].closedAt + FLOW_CLOSED_MS;
        if (!next || expires < next) next = expires;
    }
    if (next) SetTimer(g_hMain, TIMER_FLOWS_EXPIRE, (UINT)(next > now ? next - now : 1), NULL);
    else KillTimer(g_hMain, TIMER_FLOWS_EXPIRE);
}

static void FlowsExpireClosed(void)
{
    ULONGLONG now = GetTickCount64();
    if (FlowsRemoveClosed(now, FALSE))
    {
        FlowsSortView();
        FlowsRefreshList(LVSICF_NOINVALIDATEALL | LVSICF_NOSCROLL);
    }
    FlowsScheduleExpiry(GetTickCount64());
}

// Merges the snapshot sitting in g_flSnap (n flows) into the rows and refreshes the list. UI thread.
static void FlowsShowSnapshot(UINT32 n)
{
    if (n > PB_FLOWS_MAX_GUI) n = PB_FLOWS_MAX_GUI;
    const FlowTraffic sample = g_flSnapTraffic, prev = g_flPrevTraffic;
    g_flPrevTraffic = sample;
    g_flTrafficRate.tick = 0;
    // 用相邻采样的字节差和实际间隔换算每秒速率，跳过断开的采样。
    ULONGLONG elapsed = sample.tick - prev.tick;
    if (prev.tick && sample.tick > prev.tick && elapsed <= 2 * FLOW_POLL_MS &&
        sample.sent >= prev.sent && sample.received >= prev.received)
    {
        g_flTrafficRate.sent = (sample.sent - prev.sent) * 1000 / elapsed;
        g_flTrafficRate.received = (sample.received - prev.received) * 1000 / elapsed;
        g_flTrafficRate.tick = sample.tick;
    }
    ULONGLONG now = GetTickCount64();
    FlowsApply(g_flSnap, (int)n, n >= PB_FLOWS_MAX_GUI, now);
    FlowsRefreshList(LVSICF_NOINVALIDATEALL | LVSICF_NOSCROLL);
    FlowsScheduleExpiry(GetTickCount64());
}

// Asking the engine goes over a pipe to the service. The timer must never freeze the window if the service is slow,
// so the call runs on a short-lived worker thread and posts the result back; a poll that is still waiting is not
// started twice. (FlowsPoll is the same thing done in place, for the tests.)
#define WM_APP_FLOWS (WM_APP + 20)
static volatile LONG g_flBusy = 0;        // 1 while a worker owns g_flSnap
static BOOL          g_flActive = FALSE;  // the tab is open
static HWND          g_flMain = NULL;

static UINT32 FlowsReadSnapshot(void)
{
    UINT32 n = g_api.GetFlows(g_flSnap, PB_FLOWS_MAX_GUI);
    g_flSnapTraffic.tick = g_api.GetTrafficTotals &&
        g_api.GetTrafficTotals(&g_flSnapTraffic.sent, &g_flSnapTraffic.received) ? GetTickCount64() : 0;
    return n;
}

static void FlowsPoll(void)
{
    if (!g_hFlows || !g_api.GetFlows || g_flBusy) return;
    if (!g_flSnap) g_flSnap = (PBFlow*)malloc(sizeof(PBFlow) * PB_FLOWS_MAX_GUI);
    if (!g_flSnap) return;
    FlowsShowSnapshot(FlowsReadSnapshot());
}

static DWORD WINAPI FlowsWorker(LPVOID arg)
{
    (void)arg;
    UINT32 n = FlowsReadSnapshot();
    PostMessageW(g_flMain, WM_APP_FLOWS, (WPARAM)n, 0);
    return 0;
}

static void FlowsPollAsync(void)
{
    if (!g_hFlows || !g_api.GetFlows || !g_flActive) return;
    if (InterlockedCompareExchange(&g_flBusy, 1, 0) != 0) return;     // the last call has not come back yet
    if (!g_flSnap) g_flSnap = (PBFlow*)malloc(sizeof(PBFlow) * PB_FLOWS_MAX_GUI);
    HANDLE t = g_flSnap ? CreateThread(NULL, 0, FlowsWorker, NULL, 0, NULL) : NULL;
    if (!t) { InterlockedExchange(&g_flBusy, 0); return; }
    CloseHandle(t);
}

// WM_APP_FLOWS: the worker is done and g_flSnap holds `n` flows.
static void FlowsOnResult(UINT32 n)
{
    if (g_flActive && g_flSnap) FlowsShowSnapshot(n);
    if (!g_flActive) { free(g_flSnap); g_flSnap = NULL; }              // the tab was closed while the call was out
    InterlockedExchange(&g_flBusy, 0);
}

// 离开页面只暂停取快照，连接是否关闭由下一次完整快照确认。
static void FlowsActivate(HWND main, BOOL on)
{
    if (!g_hFlows) return;
    g_flMain = main;
    g_flActive = on;
    if (on)
    {
        SetTimer(main, TIMER_FLOWS, FLOW_POLL_MS, NULL);
        FlowsPollAsync();
    }
    else
    {
        g_flPrevTraffic.tick = g_flTrafficRate.tick = 0;
        KillTimer(main, TIMER_FLOWS);
        if (!g_flBusy) { free(g_flSnap); g_flSnap = NULL; }            // a worker still using it frees it in FlowsOnResult
    }
}

// 表头的位置随列宽和水平滚动而变化，分割线跟随列边界。
static void FlowsDrawDividers(HDC dc)
{
    HWND header = ListView_GetHeader(g_hFlows);
    RECT head, client;
    if (!GetWindowRect(header, &head) || !GetClientRect(g_hFlows, &client)) return;
    MapWindowPoints(NULL, g_hFlows, (POINT*)&head, 2);
    HBRUSH brush = (HBRUSH)GetStockObject(DC_BRUSH);
    SetDCBrushColor(dc, g_colors->border);
    for (int order = 0; order < FLOW_COL_COUNT - 1; order++)
    {
        RECT col;
        if (!Header_GetItemRect(header, Header_OrderToIndex(header, order), &col)) continue;
        int x = head.left + col.right;
        RECT line = { x - 1, head.bottom, x, client.bottom };
        if (x > 0 && x <= client.right) FillRect(dc, &line, brush);
    }
}

// 处理单元格文本、排序、展开和列表绘制。
static LRESULT FlowsNotify(LPARAM lp)
{
    LPNMHDR nh = (LPNMHDR)lp;
    switch (nh->code)
    {
    case LVN_GETDISPINFOW:
    {
        NMLVDISPINFOW* di = (NMLVDISPINFOW*)lp;
        if ((di->item.mask & LVIF_TEXT) && di->item.pszText && di->item.cchTextMax > 0)
        {
            di->item.pszText[0] = 0;
            if (di->item.iItem >= 0 && di->item.iItem < g_flViewN && di->item.iSubItem >= 0 && di->item.iSubItem < FLOW_COL_COUNT)
                FlowViewText(di->item.iItem, di->item.iSubItem, di->item.pszText, di->item.cchTextMax);
        }
        return 0;
    }
    case LVN_COLUMNCLICK:
    {
        int c = ((NMLISTVIEW*)lp)->iSubItem;
        if (c == g_flSortCol) g_flSortAsc = !g_flSortAsc;
        else
        {
            g_flSortCol = c;
            g_flSortAsc = c <= FLOW_COL_PROTO || c == FLOW_COL_RULE || c == FLOW_COL_PROXY;
        }
        if (g_flN > 0) { FlowsSortView(); InvalidateRect(g_hFlows, NULL, FALSE); }
        return 0;
    }
    case NM_CLICK:
    {
        const NMITEMACTIVATE* item = (const NMITEMACTIVATE*)lp;
        RECT label;
        if (item->iItem >= 0 && item->iSubItem == FLOW_COL_APP &&
            ListView_GetItemRect(g_hFlows, item->iItem, &label, LVIR_LABEL) &&
            item->ptAction.x < label.left + Sc(20))
            FlowsSetExpanded(item->iItem, -1);
        return 0;
    }
    case LVN_KEYDOWN:
    {
        WORD key = ((const NMLVKEYDOWN*)lp)->wVKey;
        if (key == VK_SPACE || key == VK_LEFT || key == VK_RIGHT)
            FlowsSetExpanded(ListView_GetNextItem(g_hFlows, -1, LVNI_FOCUSED),
                             key == VK_SPACE ? -1 : key == VK_RIGHT);
        return 0;
    }
    case NM_CUSTOMDRAW:
    {
        NMLVCUSTOMDRAW* cd = (NMLVCUSTOMDRAW*)lp;
        DWORD stage = cd->nmcd.dwDrawStage;
        if (stage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW | CDRF_NOTIFYPOSTPAINT;
        if (stage == CDDS_POSTPAINT) { FlowsDrawDividers(cd->nmcd.hdc); return CDRF_DODEFAULT; }
        int i = (int)cd->nmcd.dwItemSpec;
        if (i < 0 || i >= g_flViewN || (cd->nmcd.uItemState & CDIS_SELECTED)) return CDRF_DODEFAULT;
        int item = g_flView[i];
        BOOL closed = item < 0 ? g_flGroups[~item].active == 0 : g_fl[item % FLOW_ROWS_MAX].closedAt != 0;
        BOOL striped = (i & 1) != 0;
        cd->clrTextBk = striped ? g_colors->bg : g_colors->panel;
        if (closed) cd->clrText = g_colors->dim;
        if (stage == CDDS_ITEMPREPAINT)
        {
            if (striped && cd->nmcd.hdc)
            {
                RECT client, row = cd->nmcd.rc;
                GetClientRect(g_hFlows, &client);
                row.left = client.left;
                row.right = client.right;
                FillRect(cd->nmcd.hdc, &row, g_brBg);
            }
            return CDRF_NOTIFYSUBITEMDRAW | CDRF_NEWFONT;
        }
        if (stage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM))
        {
            if (!closed && cd->iSubItem == FLOW_COL_STATUS) cd->clrText = g_colors->success;
            return CDRF_NEWFONT;
        }
        return CDRF_DODEFAULT;
    }
    }
    return 0;
}
