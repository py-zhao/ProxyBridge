#ifndef PB_UI_DASHBOARD_H
#define PB_UI_DASHBOARD_H

enum { FONT_UI, FONT_TABLE, FONT_LOG, FONT_COUNT };
typedef enum { MAIN_CONNECTION_LOG, MAIN_ACTIVITY_LOG, MAIN_LIVE } MainPage;
static const int g_tabLabels[] = { S_TAB_FLOWS, S_TAB_CONN, S_TAB_ACT };
static HFONT g_mainFonts[FONT_COUNT];
static HWND g_hStatus, g_hProfile, g_hProxyInfo, g_hFlowCount, g_hTrafficRate;
static HWND g_hProxyToggle, g_hServers, g_hRules, g_hClearLogs;
static HWND g_hSearchLabel, g_hFlowSearch, g_hFlowOnly;
static HWND g_hotButton;
static int g_tabHot = -1;
static RECT g_rcToolbar, g_rcFooter, g_rcSearch, g_rcData;

static int UiSc(int px)
{
    return MulDiv(px, g_dpi * min(g_zoom, 120), 96 * 100);
}

// 保留页面标识，标签栏按实时连接、连接日志、运行日志的顺序显示。
static int MainTabIndex(MainPage page) { return page == MAIN_LIVE ? 0 : (int)page + 1; }

static MainPage CurrentMainPage(void)
{
    int tab = TabCtrl_GetCurSel(g_hTab);
    return tab == 0 ? MAIN_LIVE : tab == 2 ? MAIN_ACTIVITY_LOG : MAIN_CONNECTION_LOG;
}

static void DrawFrame(HDC dc, const RECT* r, int radius, COLORREF fill, COLORREF border)
{
    if (IsRectEmpty(r)) return;
    HGDIOBJ brush = SelectObject(dc, GetStockObject(DC_BRUSH));
    HGDIOBJ pen = SelectObject(dc, GetStockObject(DC_PEN));
    SetDCBrushColor(dc, fill);
    SetDCPenColor(dc, border);
    if (radius) RoundRect(dc, r->left, r->top, r->right, r->bottom, 2 * radius, 2 * radius);
    else Rectangle(dc, r->left, r->top, r->right, r->bottom);
    SelectObject(dc, pen);
    SelectObject(dc, brush);
}

static void UpdateMainStatus(void)
{
    wchar_t text[384];
    _snwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, L"%s  %s", T(S_UI_PROFILE), g_activeProfile);
    SetWindowTextW(g_hProfile, text);

    int status = !g_started ? S_UI_UNAVAILABLE : g_proxyEnabled ? S_UI_ACTIVE : S_UI_PAUSED;
    _snwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, L"\x25CF  %s", T(status));
    SetWindowTextW(g_hStatus, text);
    SetWindowTextW(g_hProxyToggle, T(g_proxyEnabled ? S_UI_PAUSE : S_UI_RESUME));

    if (g_profile.cfgCount == 1)
    {
        const PBConfig* config = &g_profile.cfg[0];
        const wchar_t* format = wcschr(config->host, L':') && config->host[0] != L'['
            ? L"%s  [%s]:%s" : L"%s  %s:%s";
        _snwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, format, T(S_UI_PROXY), config->host, config->port);
    }
    else if (g_profile.cfgCount)
        _snwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, T(S_UI_PROXY_COUNT), g_profile.cfgCount);
    else
        lstrcpynW(text, T(S_UI_NO_PROXY), ARRAYSIZE(text));
    SetWindowTextW(g_hProxyInfo, text);
    InvalidateRect(g_hStatus, NULL, TRUE);
    InvalidateRect(g_hProxyToggle, NULL, FALSE);
}

static void SetFlowStatusText(HWND label, const wchar_t* text)
{
    wchar_t previous[96] = L"";
    GetWindowTextW(label, previous, ARRAYSIZE(previous));
    if (wcscmp(text, previous)) SetWindowTextW(label, text);
}

static void UpdateFlowStatus(void)
{
    if (CurrentMainPage() != MAIN_LIVE) return;
    int count = 0;
    for (int i = 0; i < g_flN; i++) if (!g_fl[i].closedAt) count++;
    wchar_t text[96];
    _snwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, T(S_UI_FLOW_COUNT), count);
    SetFlowStatusText(g_hFlowCount, text);
    if (g_flTrafficRate.tick && GetTickCount64() - g_flTrafficRate.tick <= 2 * FLOW_POLL_MS)
    {
        wchar_t sent[32], received[32];
        FlowBytes(g_flTrafficRate.sent, sent, ARRAYSIZE(sent));
        FlowBytes(g_flTrafficRate.received, received, ARRAYSIZE(received));
        _snwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, L"%s  \x2191 %s/s  \x2193 %s/s", T(S_UI_TRAFFIC_RATE), sent, received);
    }
    else _snwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, L"%s  \x2014", T(S_UI_TRAFFIC_RATE));
    SetFlowStatusText(g_hTrafficRate, text);
}

static void LocalizeMainControls(void)
{
    for (int i = 0; i < ARRAYSIZE(g_tabLabels); i++)
    {
        TCITEMW ti = {0};
        ti.mask = TCIF_TEXT;
        ti.pszText = (LPWSTR)T(g_tabLabels[i]);
        if (i < TabCtrl_GetItemCount(g_hTab)) TabCtrl_SetItem(g_hTab, i, &ti);
        else TabCtrl_InsertItem(g_hTab, i, &ti);
    }
    FlowsSetColumns();
    SetWindowTextW(g_hServers, T(S_DLG_SERVERS));
    SetWindowTextW(g_hRules, T(S_DLG_RULES));
    SetWindowTextW(g_hClearLogs, T(S_UI_CLEAR));
    SetWindowTextW(g_hFlowsClear, T(S_FL_CLEAR));
    SetWindowTextW(g_hFlowOnly, T(S_UI_ONLY_ACTIVE));
    SetWindowTextW(g_hSearchLabel, T(CurrentMainPage() == MAIN_LIVE ? S_UI_PROCESS : S_UI_SEARCH));
    UpdateFlowStatus();
    InvalidateRect(g_hTab, NULL, FALSE);
}

static void PlaceControl(HWND h, int x, int y, int width, int height)
{
    MoveWindow(h, x, y, max(0, width), max(0, height), FALSE);
}

static void LayoutMain(HWND hwnd)
{
    if (!g_hTab) return;
    RECT rc;
    GetClientRect(hwnd, &rc);
    int pad = UiSc(10), gap = UiSc(8), right = max(pad, rc.right - pad);
    int width = right - pad, buttonH = UiSc(30), buttonW = UiSc(88), x = pad;
    HWND tools[] = { g_hProxyToggle, g_hServers, g_hRules, g_hClearLogs };
    for (int i = 0; i < ARRAYSIZE(tools); i++)
    {
        PlaceControl(tools[i], x, UiSc(9), buttonW, buttonH);
        x += buttonW + gap;
    }

    BOOL wrapStatus = right - x < UiSc(140);
    int toolbarH = UiSc(wrapStatus ? 68 : 48), tabH = UiSc(37);
    int statusX = wrapStatus ? pad : x;
    SetRect(&g_rcToolbar, 0, 0, rc.right, toolbarH);
    PlaceControl(g_hStatus, statusX, wrapStatus ? UiSc(43) : 0, right - statusX - gap,
                 wrapStatus ? UiSc(20) : toolbarH);
    PlaceControl(g_hTab, pad, toolbarH, width, tabH);
    TabCtrl_SetItemSize(g_hTab, min(UiSc(g_lang ? 96 : 110), max(1, (width - gap) / 3)), UiSc(33));

    BOOL live = CurrentMainPage() == MAIN_LIVE;
    int filterY = toolbarH + tabH, filterH = UiSc(36);
    int fieldX = pad + UiSc(live ? 74 : 78), fieldY = filterY + UiSc(5);
    int fieldH = UiSc(25), editH = UiSc(19);
    int clearW = UiSc(96), checkW = UiSc(132);
    int fieldW = min(UiSc(live ? 150 : 300),
                     max(0, right - fieldX - (live ? clearW + checkW + 2 * gap : 0)));
    PlaceControl(g_hSearchLabel, pad, filterY, fieldX - pad - gap, filterH);
    SetRect(&g_rcSearch, fieldX, fieldY, fieldX + fieldW, fieldY + fieldH);
    HWND edits[] = { g_hConnSearch, g_hActSearch, g_hFlowSearch };
    for (int i = 0; i < ARRAYSIZE(edits); i++)
        PlaceControl(edits[i], fieldX + UiSc(6), fieldY + (fieldH - editH) / 2, fieldW - UiSc(12), editH);
    PlaceControl(g_hFlowOnly, g_rcSearch.right + gap, filterY, checkW, filterH);
    PlaceControl(g_hFlowsClear, right - clearW, fieldY, clearW, fieldH);

    BOOL wrapFooter = live && width < UiSc(650);
    int dataY = filterY + filterH, footerRowH = UiSc(wrapFooter ? 25 : 36);
    int footerY = max(dataY, rc.bottom - footerRowH * (wrapFooter ? 2 : 1));
    int dataH = max(0, footerY - dataY - pad);
    SetRect(&g_rcData, pad, dataY, right, dataY + dataH);
    SetRect(&g_rcFooter, 0, footerY, rc.right, rc.bottom);
    PlaceControl(g_hFlows, pad + 1, dataY + 1, width - 2, dataH - 2);
    PlaceControl(g_hConnLog, pad + 1, dataY + 1, width - 2, dataH - 2);
    PlaceControl(g_hActLog, pad + 1, dataY + 1, width - 2, dataH - 2);

    int profileW = min(UiSc(194), width / 3), countW = min(UiSc(140), width / 3);
    int trafficW = wrapFooter ? width - countW : live ? UiSc(230) : 0;
    int proxyW = width - profileW - (wrapFooter ? 0 : trafficW + countW);
    int trafficY = footerY + (wrapFooter ? footerRowH : 0);
    PlaceControl(g_hProfile, pad, footerY, profileW - gap, footerRowH);
    PlaceControl(g_hProxyInfo, pad + profileW, footerY, proxyW - gap, footerRowH);
    PlaceControl(g_hTrafficRate, right - countW - trafficW, trafficY, trafficW - gap, footerRowH);
    PlaceControl(g_hFlowCount, right - countW, trafficY, countW, footerRowH);
    RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

static void DrawMainBackground(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    FillRect(dc, &ps.rcPaint, g_brPanel);
    FillRect(dc, &g_rcToolbar, g_brBg);
    FillRect(dc, &g_rcFooter, g_brBg);
    DrawFrame(dc, &g_rcData, 0, g_colors->field, g_colors->border);
    HWND focus = GetFocus();
    BOOL searching = focus == g_hConnSearch || focus == g_hActSearch || focus == g_hFlowSearch;
    DrawFrame(dc, &g_rcSearch, UiSc(2), g_colors->field, searching ? g_colors->accent : g_colors->border);

    RECT divider = { 0, g_rcToolbar.bottom + UiSc(37) - 1, g_rcToolbar.right, g_rcToolbar.bottom + UiSc(37) };
    SetDCBrushColor(dc, g_colors->border);
    FillRect(dc, &divider, (HBRUSH)GetStockObject(DC_BRUSH));
    EndPaint(hwnd, &ps);
}

static void DrawMainTabs(HWND h)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    FillRect(dc, &ps.rcPaint, g_brPanel);
    RECT client;
    GetClientRect(h, &client);
    RECT line = { 0, client.bottom - 1, client.right, client.bottom };
    HBRUSH brush = (HBRUSH)GetStockObject(DC_BRUSH);
    SetDCBrushColor(dc, g_colors->border);
    FillRect(dc, &line, brush);

    int selected = TabCtrl_GetCurSel(h);
    HGDIOBJ font = SelectObject(dc, g_mainFonts[FONT_UI]);
    SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < ARRAYSIZE(g_tabLabels); i++)
    {
        RECT r;
        if (!TabCtrl_GetItemRect(h, i, &r)) continue;
        BOOL active = i == selected;
        RECT label = { r.left + UiSc(4), r.top, r.right - UiSc(4), client.bottom - UiSc(4) };
        if (i == g_tabHot && !active) FillRect(dc, &r, g_brHot);
        SetTextColor(dc, active ? g_colors->text : g_colors->dim);
        DrawTextW(dc, T(g_tabLabels[i]), -1, &label, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        if (active)
        {
            RECT underline = { r.left, client.bottom - UiSc(3), r.right, client.bottom };
            SetDCBrushColor(dc, g_colors->accent);
            FillRect(dc, &underline, brush);
            if (GetFocus() == h && !(SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS))
            {
                InflateRect(&label, 0, -UiSc(3));
                DrawFocusRect(dc, &label);
            }
        }
    }
    SelectObject(dc, font);
    EndPaint(h, &ps);
}

// 保留系统标签控件的键盘行为，仅自绘标签与选中线。
static LRESULT CALLBACK MainTabProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    (void)id; (void)ref;
    if (m == WM_PAINT) { DrawMainTabs(h); return 0; }
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_MOUSEMOVE)
    {
        TCHITTESTINFO hit = {{ GET_X_LPARAM(l), GET_Y_LPARAM(l) }, 0};
        int hot = TabCtrl_HitTest(h, &hit);
        if (hot != g_tabHot)
        {
            g_tabHot = hot;
            TRACKMOUSEEVENT track = { sizeof(track), TME_LEAVE, h, 0 };
            TrackMouseEvent(&track);
            InvalidateRect(h, NULL, FALSE);
        }
    }
    if (m == WM_MOUSELEAVE) g_tabHot = -1;
    LRESULT result = DefSubclassProc(h, m, w, l);
    if (m == WM_MOUSELEAVE || m == WM_SETFOCUS || m == WM_KILLFOCUS || m == WM_UPDATEUISTATE)
        InvalidateRect(h, NULL, FALSE);
    return result;
}

static LRESULT CALLBACK MainButtonProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    (void)id; (void)ref;
    if (m == WM_MOUSEMOVE && g_hotButton != h)
    {
        if (g_hotButton) InvalidateRect(g_hotButton, NULL, FALSE);
        g_hotButton = h;
        TRACKMOUSEEVENT track = { sizeof(track), TME_LEAVE, h, 0 };
        TrackMouseEvent(&track);
        InvalidateRect(h, NULL, FALSE);
    }
    if ((m == WM_MOUSELEAVE || m == WM_SHOWWINDOW) && g_hotButton == h)
    {
        g_hotButton = NULL;
        InvalidateRect(h, NULL, FALSE);
    }
    return DefSubclassProc(h, m, w, l);
}

static void DrawMainButton(const DRAWITEMSTRUCT* item)
{
    HDC dc = item->hDC;
    RECT r = item->rcItem;
    FillRect(dc, &r, item->CtlID == IDC_FLOWS_CLEAR ? g_brPanel : g_brBg);
    BOOL selected = (item->itemState & ODS_SELECTED) != 0, hot = g_hotButton == item->hwndItem;
    DrawFrame(dc, &r, UiSc(3), selected ? g_colors->selected : hot ? g_colors->hover : g_colors->field,
              hot || selected ? g_colors->accent : g_colors->border);

    wchar_t text[64];
    GetWindowTextW(item->hwndItem, text, ARRAYSIZE(text));
    HGDIOBJ font = SelectObject(dc, g_mainFonts[FONT_UI]);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, g_colors->text);
    InflateRect(&r, -UiSc(4), -UiSc(3));
    DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    if ((item->itemState & (ODS_FOCUS | ODS_NOFOCUSRECT)) == ODS_FOCUS) DrawFocusRect(dc, &r);
    SelectObject(dc, font);
}

static void SelectTab(MainPage page)
{
    TabCtrl_SetCurSel(g_hTab, MainTabIndex(page));
    BOOL conn = page == MAIN_CONNECTION_LOG, act = page == MAIN_ACTIVITY_LOG, live = page == MAIN_LIVE;
    ShowWindow(g_hConnLog, conn ? SW_SHOW : SW_HIDE);
    ShowWindow(g_hConnSearch, conn ? SW_SHOW : SW_HIDE);
    ShowWindow(g_hActLog, act ? SW_SHOW : SW_HIDE);
    ShowWindow(g_hActSearch, act ? SW_SHOW : SW_HIDE);
    ShowWindow(g_hFlows, live ? SW_SHOW : SW_HIDE);
    ShowWindow(g_hFlowsClear, live ? SW_SHOW : SW_HIDE);
    ShowWindow(g_hFlowSearch, live ? SW_SHOW : SW_HIDE);
    ShowWindow(g_hFlowOnly, live ? SW_SHOW : SW_HIDE);
    ShowWindow(g_hFlowCount, live ? SW_SHOW : SW_HIDE);
    ShowWindow(g_hTrafficRate, live ? SW_SHOW : SW_HIDE);
    SetWindowTextW(g_hSearchLabel, T(live ? S_UI_PROCESS : S_UI_SEARCH));
    if (live) UpdateFlowStatus();
    FlowsActivate(g_hMain, live);
    LayoutMain(g_hMain);
}

static void ApplyZoom(HWND hwnd)
{
    HFONT old[FONT_COUNT];
    memcpy(old, g_mainFonts, sizeof(old));
    int sizes[] = { UiSc(PB_UI_FONT_PX), Sc(PB_UI_FONT_PX), Sc(PB_UI_FONT_PX) };
    for (int i = 0; i < FONT_COUNT; i++)
        g_mainFonts[i] = CreateFontW(-sizes[i], 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                    0, 0, CLEARTYPE_QUALITY, 0, i == FONT_LOG ? L"Consolas" : L"Segoe UI");
    HWND ui[] = { g_hTab, g_hProfile, g_hStatus, g_hProxyInfo, g_hFlowCount, g_hTrafficRate,
                  g_hServers, g_hRules, g_hProxyToggle, g_hClearLogs, g_hFlowsClear,
                  g_hSearchLabel, g_hConnSearch, g_hActSearch, g_hFlowSearch, g_hFlowOnly };
    for (int i = 0; i < ARRAYSIZE(ui); i++) SendMessageW(ui[i], WM_SETFONT, (WPARAM)g_mainFonts[FONT_UI], FALSE);
    SendMessageW(g_hConnLog, WM_SETFONT, (WPARAM)g_mainFonts[FONT_LOG], FALSE);
    SendMessageW(g_hActLog, WM_SETFONT, (WPARAM)g_mainFonts[FONT_LOG], FALSE);
    ApplyLogEditColors(g_hConnLog);
    ApplyLogEditColors(g_hActLog);
    SendMessageW(g_hFlows, WM_SETFONT, (WPARAM)g_mainFonts[FONT_TABLE], FALSE);
    // 用空图像列表设置行高，随字体缩放一起调整。
    HIMAGELIST rowHeight = ImageList_Create(1, Sc(24), ILC_COLOR32, 1, 0);
    if (rowHeight)
    {
        HIMAGELIST previous = ListView_SetImageList(g_hFlows, rowHeight, LVSIL_SMALL);
        if (previous) ImageList_Destroy(previous);
    }
    HWND header = ListView_GetHeader(g_hFlows);
    SendMessageW(header, WM_SETFONT, (WPARAM)g_mainFonts[FONT_UI], FALSE);
    SendMessageW(g_hConnLog, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(UiSc(6), UiSc(6)));
    SendMessageW(g_hActLog, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(UiSc(6), UiSc(6)));
    for (int i = 0; i < FONT_COUNT; i++) if (old[i]) DeleteObject(old[i]);
    LayoutMain(hwnd);
}

static void SetZoom(HWND hwnd, int pct)
{
    pct = max(60, min(pct, 300));
    if (pct == g_zoom) return;
    g_zoom = g_profile.fontZoom = pct;
    ApplyZoom(hwnd);
    SaveActive();
}

static LRESULT CALLBACK ZoomSubclass(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    (void)id;
    HWND main = (HWND)ref;
    if (m == WM_MOUSEWHEEL && (GET_KEYSTATE_WPARAM(w) & MK_CONTROL))
    {
        int d = GET_WHEEL_DELTA_WPARAM(w);
        if (d) SetZoom(main, g_zoom + (d > 0 ? 10 : -10));
        return 0;
    }
    if (m == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000))
    {
        if (w == VK_ADD || w == VK_OEM_PLUS)       { SetZoom(main, g_zoom + 10); return 0; }
        if (w == VK_SUBTRACT || w == VK_OEM_MINUS) { SetZoom(main, g_zoom - 10); return 0; }
        if (w == L'0' || w == VK_NUMPAD0)          { SetZoom(main, 100);         return 0; }
    }
    return DefSubclassProc(h, m, w, l);
}

static HWND MainChild(HWND parent, const wchar_t* cls, DWORD style, UINT id)
{
    return CreateWindowExW(0, cls, NULL, WS_CHILD | style, 0, 0, 0, 0,
                           parent, (HMENU)(UINT_PTR)id, g_hInst, NULL);
}

static void CreateMainControls(HWND hwnd)
{
    static HMODULE richEdit;
    if (!richEdit) richEdit = LoadLibraryExW(L"Msftedit.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const wchar_t* logClass = richEdit ? MSFTEDIT_CLASS : L"EDIT";
    DWORD label = WS_VISIBLE | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX;
    DWORD button = WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW;
    DWORD search = WS_TABSTOP | ES_AUTOHSCROLL;
    DWORD log = WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL;
    g_hProxyToggle = MainChild(hwnd, L"BUTTON", button, IDM_PROXY_ENABLE);
    g_hServers = MainChild(hwnd, L"BUTTON", button, IDM_PROXY_SETTINGS);
    g_hRules = MainChild(hwnd, L"BUTTON", button, IDM_PROXY_RULES);
    g_hClearLogs = MainChild(hwnd, L"BUTTON", button, IDC_CLEAR_LOGS);
    g_hStatus = MainChild(hwnd, L"STATIC", label | SS_RIGHT, 0);
    g_hTab = MainChild(hwnd, WC_TABCONTROLW, WS_VISIBLE | WS_TABSTOP | TCS_FIXEDWIDTH, 0);
    g_hSearchLabel = MainChild(hwnd, L"STATIC", label, 0);
    g_hFlowSearch = MainChild(hwnd, L"EDIT", search, IDC_FLOWS_SEARCH);
    g_hFlowOnly = MainChild(hwnd, L"BUTTON", WS_TABSTOP | BS_AUTOCHECKBOX, IDC_FLOWS_ACTIVE);
    FlowsCreate(hwnd);
    g_hConnSearch = MainChild(hwnd, L"EDIT", search, IDC_CONN_SEARCH);
    g_hConnLog = MainChild(hwnd, logClass, log, 0);
    g_hActSearch = MainChild(hwnd, L"EDIT", search, IDC_ACT_SEARCH);
    g_hActLog = MainChild(hwnd, logClass, log, 0);
    g_hProfile = MainChild(hwnd, L"STATIC", label, 0);
    g_hProxyInfo = MainChild(hwnd, L"STATIC", label, 0);
    g_hFlowCount = MainChild(hwnd, L"STATIC", label | SS_RIGHT, 0);
    g_hTrafficRate = MainChild(hwnd, L"STATIC", label & ~WS_VISIBLE, 0);

    ApplyWindowTheme(hwnd);
    SetWindowSubclass(g_hTab, MainTabProc, 1, 0);
    HWND buttons[] = { g_hServers, g_hRules, g_hProxyToggle, g_hClearLogs, g_hFlowsClear };
    for (int i = 0; i < ARRAYSIZE(buttons); i++) SetWindowSubclass(buttons[i], MainButtonProc, 1, 0);
    HWND zoom[] = { g_hConnLog, g_hActLog, g_hConnSearch, g_hActSearch, g_hFlowSearch, g_hFlows, g_hTab };
    for (int i = 0; i < ARRAYSIZE(zoom); i++) SetWindowSubclass(zoom[i], ZoomSubclass, 2, (DWORD_PTR)hwnd);
    HWND logs[] = { g_hConnLog, g_hActLog };
    for (int i = 0; i < ARRAYSIZE(logs); i++)
    {
        if (richEdit) SendMessageW(logs[i], EM_EXLIMITTEXT, 0, MAX_LOG_CHARS * 2);
        else SendMessageW(logs[i], EM_SETLIMITTEXT, MAX_LOG_CHARS * 2, 0);
    }
    LogStoreInit(&g_connStore, g_hConnLog);
    LogStoreInit(&g_actStore, g_hActLog);
    LocalizeMainControls();
    TabCtrl_SetCurSel(g_hTab, MainTabIndex(MAIN_CONNECTION_LOG));
    UpdateMainStatus();
    ApplyZoom(hwnd);
    SelectTab(MAIN_CONNECTION_LOG);
}

#endif
