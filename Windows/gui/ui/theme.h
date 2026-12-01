#ifndef PB_UI_THEME_H
#define PB_UI_THEME_H

typedef struct {
    COLORREF bg, panel, field, text, dim, border;
    COLORREF hover, selected, accent;
    COLORREF success, warning, error;
} ThemeColors;

static const ThemeColors g_darkColors = {
    RGB(14, 21, 33), RGB(23, 33, 49), RGB(17, 26, 40),
    RGB(235, 241, 250), RGB(169, 184, 206), RGB(53, 70, 96),
    RGB(38, 53, 75), RGB(33, 57, 88), RGB(151, 196, 255),
    RGB(114, 218, 175), RGB(245, 191, 109), RGB(255, 154, 161)
};

static const ThemeColors g_lightColors = {
    RGB(244, 246, 248), RGB(255, 255, 255), RGB(255, 255, 255),
    RGB(26, 32, 40), RGB(73, 87, 105), RGB(198, 206, 215),
    RGB(239, 244, 251), RGB(225, 237, 252), RGB(40, 116, 195),
    RGB(20, 110, 70), RGB(129, 84, 11), RGB(164, 38, 58)
};

static const ThemeColors* g_colors = &g_darkColors;
static HBRUSH g_brBg, g_brPanel, g_brField, g_brHot;

static BOOL IsLightTheme(void) { return g_colors == &g_lightColors; }

static void FreeThemeBrushes(void)
{
    if (g_brBg) DeleteObject(g_brBg);
    if (g_brPanel) DeleteObject(g_brPanel);
    if (g_brField) DeleteObject(g_brField);
    if (g_brHot) DeleteObject(g_brHot);
    g_brBg = g_brPanel = g_brField = g_brHot = NULL;
}

static BOOL SetThemeColors(BOOL light)
{
    const ThemeColors* colors = light ? &g_lightColors : &g_darkColors;
    HBRUSH bg = CreateSolidBrush(colors->bg);
    HBRUSH panel = CreateSolidBrush(colors->panel);
    HBRUSH field = CreateSolidBrush(colors->field);
    HBRUSH hot = CreateSolidBrush(colors->hover);
    if (!bg || !panel || !field || !hot)
    {
        if (bg) DeleteObject(bg);
        if (panel) DeleteObject(panel);
        if (field) DeleteObject(field);
        if (hot) DeleteObject(hot);
        return FALSE;
    }
    FreeThemeBrushes();
    g_brBg = bg;
    g_brPanel = panel;
    g_brField = field;
    g_brHot = hot;
    g_colors = colors;
    return TRUE;
}

static BOOL CreateDarkBrushes(void)
{
    return SetThemeColors(FALSE);
}

// 自绘分组标题和边框，使它们和对话框配色一致。
static LRESULT CALLBACK GroupSubProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    (void)id; (void)ref;
    if (m == WM_PAINT)
    {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        wchar_t txt[64] = {0}; GetWindowTextW(h, txt, 64);
        FillRect(dc, &rc, g_brBg);
        HFONT f = (HFONT)SendMessageW(h, WM_GETFONT, 0, 0);
        HFONT of = f ? (HFONT)SelectObject(dc, f) : NULL;
        SIZE ts; GetTextExtentPoint32W(dc, txt, lstrlenW(txt), &ts);
        HPEN pen = CreatePen(PS_SOLID, 1, g_colors->border), op = (HPEN)SelectObject(dc, pen);
        HBRUSH ob = (HBRUSH)SelectObject(dc, GetStockObject(NULL_BRUSH));
        RoundRect(dc, rc.left, rc.top + ts.cy / 2, rc.right - 1, rc.bottom - 1, 6, 6);
        SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(pen);
        RECT tr = { rc.left + 8, rc.top, rc.left + 14 + ts.cx, rc.top + ts.cy };
        FillRect(dc, &tr, g_brBg);                       // break the frame line behind the caption
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, g_colors->text);
        TextOutW(dc, rc.left + 11, rc.top, txt, lstrlenW(txt));
        if (of) SelectObject(dc, of);
        EndPaint(h, &ps);
        return 0;
    }
    return DefSubclassProc(h, m, w, l);
}

static void ApplyListTheme(HWND lv)
{
    SetWindowTheme(lv, IsLightTheme() ? NULL : L"DarkMode_Explorer", NULL);
    ListView_SetBkColor(lv, g_colors->panel);
    ListView_SetTextBkColor(lv, g_colors->panel);
    ListView_SetTextColor(lv, g_colors->text);
}

static void ApplyLogEditColors(HWND edit)
{
    CHARFORMATW format = {0};
    format.cbSize = sizeof(format);
    format.dwMask = CFM_COLOR;
    format.crTextColor = g_colors->text;
    SendMessageW(edit, EM_SETBKGNDCOLOR, FALSE, g_colors->field);
    SendMessageW(edit, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&format);
}

// 切换时清除控件之前的主题覆盖，列表同时更新自身缓存的颜色。
static BOOL CALLBACK ApplyChildTheme(HWND h, LPARAM lp)
{
    (void)lp;
    BOOL light = IsLightTheme();
    const wchar_t* explorer = light ? NULL : L"DarkMode_Explorer";
    wchar_t cls[48];
    if (!GetClassNameW(h, cls, ARRAYSIZE(cls))) return TRUE;
    if (!_wcsicmp(cls, MSFTEDIT_CLASS))
    {
        SetWindowTheme(h, explorer, NULL);
        ApplyLogEditColors(h);
    }
    else if (!_wcsicmp(cls, L"Edit") || !_wcsicmp(cls, L"ComboBox"))
    {
        BOOL scrolling = !_wcsicmp(cls, L"Edit") && (GetWindowLongW(h, GWL_STYLE) & WS_VSCROLL);
        SetWindowTheme(h, scrolling ? explorer : light ? NULL : L"DarkMode_CFD", NULL);
    }
    else if (!_wcsicmp(cls, L"Button"))
    {
        if ((GetWindowLongW(h, GWL_STYLE) & BS_TYPEMASK) == BS_GROUPBOX)
            SetWindowSubclass(h, GroupSubProc, 7, 0);
        else
            SetWindowTheme(h, explorer, NULL);
    }
    else if (!_wcsicmp(cls, WC_LISTVIEWW))
        ApplyListTheme(h);
    else if (!_wcsicmp(cls, L"ListBox") || !_wcsicmp(cls, WC_TABCONTROLW))
        SetWindowTheme(h, explorer, NULL);
    return TRUE;
}

// 切换 Windows 标题栏和原生菜单的外观。
typedef enum { APPMODE_DEFAULT, APPMODE_ALLOWDARK, APPMODE_FORCEDARK, APPMODE_FORCELIGHT, APPMODE_MAX } PreferredAppMode;
typedef PreferredAppMode (WINAPI *fnSetPreferredAppMode)(PreferredAppMode);
typedef BOOL (WINAPI *fnAllowDarkModeForWindow)(HWND, BOOL);
typedef void (WINAPI *fnFlushMenuThemes)(void);

static void ApplyWindowTheme(HWND hwnd)
{
    BOOL dark = !IsLightTheme();
    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (ux)
    {
        fnSetPreferredAppMode setMode = (fnSetPreferredAppMode)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(135));
        fnAllowDarkModeForWindow allow = (fnAllowDarkModeForWindow)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(133));
        fnFlushMenuThemes flush = (fnFlushMenuThemes)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(136));
        if (setMode) setMode(dark ? APPMODE_FORCEDARK : APPMODE_FORCELIGHT);
        if (allow)   allow(hwnd, dark);
        if (flush)   flush();
        FreeLibrary(ux);   // ordinals were called; release our loader ref (called per dialog)
    }
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    EnumChildWindows(hwnd, ApplyChildTheme, 0);
}

// 系统重绘后补齐菜单栏空白，保留菜单项自身的悬停和选中样式。
static void PaintMenuBackground(HWND hwnd)
{
    MENUBARINFO mbi; mbi.cbSize = sizeof(mbi);
    if (!GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi)) return;
    RECT window, client;
    POINT origin = {0};
    if (!GetWindowRect(hwnd, &window) || !GetClientRect(hwnd, &client) || !ClientToScreen(hwnd, &origin)) return;
    RECT band = { origin.x, mbi.rcBar.top, origin.x + client.right, min(mbi.rcBar.bottom, origin.y) };
    if (IsRectEmpty(&band)) return;
    OffsetRect(&band, -window.left, -window.top);

    HDC dc = GetWindowDC(hwnd);
    if (!dc) return;
    int count = GetMenuItemCount(mbi.hMenu);
    for (int i = 0; i < count; i++)
    {
        RECT item;
        if (!GetMenuItemRect(hwnd, mbi.hMenu, (UINT)i, &item)) continue;
        OffsetRect(&item, -window.left, -window.top);
        ExcludeClipRect(dc, item.left, item.top, item.right, item.bottom);
    }
    FillRect(dc, &band, g_brPanel);

    RECT seam = { band.left, band.bottom, band.right, origin.y - window.top };
    if (!IsRectEmpty(&seam)) FillRect(dc, &seam, g_brBg);
    ReleaseDC(hwnd, dc);
}

// 对话框共用的文字和背景配色。
static INT_PTR DlgCtlColor(WPARAM wp)
{
    HDC dc = (HDC)wp;
    SetTextColor(dc, g_colors->text);
    SetBkColor(dc, g_colors->bg);
    return (INT_PTR)g_brBg;
}

#define PB_THEME_CTLCOLORS                                                  \
    case WM_CTLCOLORDLG: case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX:       \
    case WM_CTLCOLORBTN: case WM_CTLCOLORSTATIC: return DlgCtlColor(wp)

#endif // PB_UI_THEME_H
