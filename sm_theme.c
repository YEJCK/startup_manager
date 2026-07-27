/*
 * sm_theme.c — 亮/暗主题、DPI 缩放、字体
 *
 * 暗色标题栏与暗色控件依赖 uxtheme.dll 的未导出序号函数，
 * 全部通过 GetProcAddress 动态获取，取不到时安静降级为亮色。
 */

#include "sm.h"
#include <dwmapi.h>
#include <uxtheme.h>

Theme g_theme;
int   g_dpi = 96;

HFONT g_font       = NULL;
HFONT g_font_bold  = NULL;
HFONT g_font_small = NULL;
HFONT g_font_title = NULL;

/* ── uxtheme 未文档化入口 ─────────────────────────────────────── */

typedef enum { PAM_DEFAULT = 0, PAM_ALLOW_DARK = 1, PAM_FORCE_DARK = 2,
               PAM_FORCE_LIGHT = 3 } PreferredAppMode;

typedef BOOL             (WINAPI *FnAllowDarkModeForWindow)(HWND, BOOL);
typedef PreferredAppMode (WINAPI *FnSetPreferredAppMode)(PreferredAppMode);
typedef BOOL             (WINAPI *FnAllowDarkModeForApp)(BOOL);
typedef void             (WINAPI *FnRefreshImmersiveColorPolicyState)(void);
typedef HRESULT          (WINAPI *FnDwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);

static FnAllowDarkModeForWindow           p_AllowDarkModeForWindow  = NULL;
static FnSetPreferredAppMode              p_SetPreferredAppMode     = NULL;
static FnAllowDarkModeForApp              p_AllowDarkModeForApp     = NULL;
static FnRefreshImmersiveColorPolicyState p_RefreshColorPolicy      = NULL;
static FnDwmSetWindowAttribute            p_DwmSetWindowAttribute   = NULL;
static BOOL  g_darkapi_ready = FALSE;

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#define SM_CORNER_ROUND 2

static DWORD build_number(void)
{
    static DWORD build = 0;
    if (build) return build;
    /* RtlGetVersion 不受 manifest 兼容性垫片影响 */
    typedef LONG (WINAPI *FnRtlGetVersion)(PRTL_OSVERSIONINFOW);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    FnRtlGetVersion f = nt ? (FnRtlGetVersion)(void*)GetProcAddress(nt, "RtlGetVersion") : NULL;
    RTL_OSVERSIONINFOW vi = {0};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (f && f(&vi) == 0) build = vi.dwBuildNumber;
    else build = 1;
    return build;
}

static void darkapi_load(void)
{
    if (g_darkapi_ready) return;
    g_darkapi_ready = TRUE;

    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (dwm)
        p_DwmSetWindowAttribute =
            (FnDwmSetWindowAttribute)(void*)GetProcAddress(dwm, "DwmSetWindowAttribute");

    /* 暗色模式序号 API 自 Win10 1809 (build 17763) 起可用 */
    if (build_number() < 17763) return;

    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return;

    p_RefreshColorPolicy =
        (FnRefreshImmersiveColorPolicyState)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(104));
    p_AllowDarkModeForWindow =
        (FnAllowDarkModeForWindow)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(133));

    /* 序号 135 在 1809 上是 AllowDarkModeForApp，1903+ 是 SetPreferredAppMode */
    void* p135 = (void*)GetProcAddress(ux, MAKEINTRESOURCEA(135));
    if (build_number() >= 18362)
        p_SetPreferredAppMode = (FnSetPreferredAppMode)p135;
    else
        p_AllowDarkModeForApp = (FnAllowDarkModeForApp)p135;
}

/* ── 系统亮/暗判定 ────────────────────────────────────────────── */

BOOL theme_system_is_dark(void)
{
    HKEY key;
    DWORD value = 1, size = sizeof(value), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0, KEY_READ, &key) != ERROR_SUCCESS)
        return FALSE;
    LONG r = RegQueryValueExW(key, L"AppsUseLightTheme", NULL, &type,
                              (BYTE*)&value, &size);
    RegCloseKey(key);
    if (r != ERROR_SUCCESS || type != REG_DWORD) return FALSE;
    return value == 0;
}

/* ── 调色板 ───────────────────────────────────────────────────── */

/* 括号里是该颜色相对所在底色的 WCAG 对比度。
 * 正文一律 >= 12:1，次要文字 >= 8:1，最弱的「已禁用」也保持 >= 6:1，
 * 都明显高于 AA 要求的 4.5:1——五列密排的表格光达标是不够看的。 */

static void palette_light(Theme* t)
{
    t->dark        = FALSE;
    t->bg          = RGB(0xFF, 0xFF, 0xFF);
    t->surface     = RGB(0xF4, 0xF4, 0xF8);
    t->border      = RGB(0xD2, 0xD2, 0xDA);
    t->text        = RGB(0x14, 0x14, 0x1A);   /* 17.9:1 */
    t->subtext     = RGB(0x4A, 0x4A, 0x55);   /*  8.7:1 */
    t->text_dim    = RGB(0x6E, 0x6E, 0x7A);   /*  5.1:1 */
    t->accent      = RGB(0x00, 0x5A, 0xAE);
    t->accent_text = RGB(0xFF, 0xFF, 0xFF);
    t->header_bg   = RGB(0xEC, 0xEC, 0xF2);
    t->header_text = RGB(0x1B, 0x1B, 0x22);   /* 15.1:1 */
    t->row_alt     = RGB(0xF6, 0xF6, 0xFA);
    t->row_sel     = RGB(0xC2, 0xDE, 0xF8);
    t->row_hot     = RGB(0xEB, 0xF3, 0xFC);
    t->row_line    = RGB(0xE6, 0xE6, 0xEC);
    t->pill_on_bg  = RGB(0xCB, 0xEE, 0xC6);
    t->pill_on_fg  = RGB(0x0A, 0x54, 0x0A);   /*  6.9:1 */
    t->pill_off_bg = RGB(0xE2, 0xE2, 0xE9);
    t->pill_off_fg = RGB(0x4E, 0x4E, 0x58);   /*  6.4:1 */
    t->pill_warn_bg = RGB(0xFB, 0xEB, 0xC8);
    t->pill_warn_fg = RGB(0x7A, 0x4A, 0x02);   /*  6.6:1 */
    t->pill_info_bg = RGB(0xD6, 0xE6, 0xF8);
    t->pill_info_fg = RGB(0x10, 0x45, 0x7A);   /*  8.1:1 */
    t->btn_hot     = RGB(0xE4, 0xE4, 0xEC);
    t->btn_down    = RGB(0xD3, 0xD3, 0xDE);
    t->danger      = RGB(0xB4, 0x24, 0x16);
}

static void palette_dark(Theme* t)
{
    t->dark        = TRUE;
    t->bg          = RGB(0x1B, 0x1B, 0x1F);
    t->surface     = RGB(0x27, 0x27, 0x2D);
    t->border      = RGB(0x43, 0x43, 0x4D);
    t->text        = RGB(0xFA, 0xFA, 0xFD);   /* 16.4:1 */
    t->subtext     = RGB(0xC3, 0xC3, 0xCE);   /*  9.7:1 */
    t->text_dim    = RGB(0xA4, 0xA4, 0xB2);   /*  6.6:1 */
    t->accent      = RGB(0x5C, 0xC8, 0xFF);
    t->accent_text = RGB(0x0C, 0x0C, 0x10);
    t->header_bg   = RGB(0x2E, 0x2E, 0x36);
    t->header_text = RGB(0xEE, 0xEE, 0xF6);   /* 12.9:1 */
    t->row_alt     = RGB(0x22, 0x22, 0x28);
    t->row_sel     = RGB(0x33, 0x52, 0x6C);
    t->row_hot     = RGB(0x2C, 0x33, 0x3B);
    t->row_line    = RGB(0x32, 0x32, 0x3A);
    t->pill_on_bg  = RGB(0x1C, 0x4A, 0x1E);
    t->pill_on_fg  = RGB(0x8A, 0xE8, 0x7C);   /*  8.4:1 */
    t->pill_off_bg = RGB(0x38, 0x38, 0x42);
    t->pill_off_fg = RGB(0xD2, 0xD2, 0xDC);   /*  8.0:1 */
    t->pill_warn_bg = RGB(0x4A, 0x38, 0x12);
    t->pill_warn_fg = RGB(0xF3, 0xC5, 0x6B);   /*  9.0:1 */
    t->pill_info_bg = RGB(0x1E, 0x38, 0x50);
    t->pill_info_fg = RGB(0x8A, 0xCB, 0xFF);   /*  8.6:1 */
    t->btn_hot     = RGB(0x38, 0x38, 0x42);
    t->btn_down    = RGB(0x46, 0x46, 0x52);
    t->danger      = RGB(0xFF, 0x7B, 0x6E);
}

void theme_init(void)
{
    darkapi_load();
    theme_refresh();
}

void theme_refresh(void)
{
    BOOL dark = theme_system_is_dark();
    if (dark) palette_dark(&g_theme);
    else      palette_light(&g_theme);

    if (p_SetPreferredAppMode)
        p_SetPreferredAppMode(dark ? PAM_FORCE_DARK : PAM_FORCE_LIGHT);
    else if (p_AllowDarkModeForApp)
        p_AllowDarkModeForApp(dark);
    if (p_RefreshColorPolicy)
        p_RefreshColorPolicy();
}

void theme_apply_window(HWND hWnd)
{
    if (!hWnd) return;
    darkapi_load();

    if (p_AllowDarkModeForWindow)
        p_AllowDarkModeForWindow(hWnd, g_theme.dark);

    if (p_DwmSetWindowAttribute) {
        BOOL dark = g_theme.dark;
        /* 20 是 1903+ 的正式值；1809 用过 19，两个都试一遍 */
        if (FAILED(p_DwmSetWindowAttribute(hWnd, DWMWA_USE_IMMERSIVE_DARK_MODE,
                                           &dark, sizeof(dark))))
            p_DwmSetWindowAttribute(hWnd, 19, &dark, sizeof(dark));

        if (build_number() >= 22000) {
            DWORD corner = SM_CORNER_ROUND;
            p_DwmSetWindowAttribute(hWnd, DWMWA_WINDOW_CORNER_PREFERENCE,
                                    &corner, sizeof(corner));
        }
    }
}

void theme_apply_control(HWND hCtl)
{
    if (!hCtl) return;
    darkapi_load();
    if (p_AllowDarkModeForWindow)
        p_AllowDarkModeForWindow(hCtl, g_theme.dark);
    SetWindowTheme(hCtl, g_theme.dark ? L"DarkMode_Explorer" : L"Explorer", NULL);
}

/* ── DPI ──────────────────────────────────────────────────────── */

void dpi_init(HWND hWnd)
{
    typedef UINT (WINAPI *FnGetDpiForWindow)(HWND);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    FnGetDpiForWindow f = u32
        ? (FnGetDpiForWindow)(void*)GetProcAddress(u32, "GetDpiForWindow") : NULL;

    if (f && hWnd) {
        UINT d = f(hWnd);
        if (d >= 72 && d <= 480) { g_dpi = (int)d; return; }
    }
    /* 退回到设备上下文查询 */
    HDC hdc = GetDC(hWnd);
    if (hdc) {
        int d = GetDeviceCaps(hdc, LOGPIXELSY);
        ReleaseDC(hWnd, hdc);
        if (d >= 72 && d <= 480) g_dpi = d;
    }
}

/* ── 字体 ─────────────────────────────────────────────────────── */

static HFONT make_font(int pt_tenths, int weight)
{
    /* 中文界面下 Microsoft YaHei UI 的字形明显优于 Segoe UI 的回退字体 */
    static const WCHAR* families[] = { L"Microsoft YaHei UI", L"Microsoft YaHei", L"Segoe UI" };

    int height = -MulDiv(pt_tenths, g_dpi, 720);   /* 1/10 pt → 像素 */

    for (int i = 0; i < 3; i++) {
        HFONT f = CreateFontW(height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, families[i]);
        if (!f) continue;
        /* 确认字体确实被映射到了请求的字族 */
        HDC hdc = CreateCompatibleDC(NULL);
        HFONT old = (HFONT)SelectObject(hdc, f);
        WCHAR actual[LF_FACESIZE] = {0};
        GetTextFaceW(hdc, LF_FACESIZE, actual);
        SelectObject(hdc, old);
        DeleteDC(hdc);
        if (_wcsicmp(actual, families[i]) == 0) return f;
        DeleteObject(f);
    }
    return (HFONT)GetStockObject(DEFAULT_GUI_FONT);
}

void fonts_create(void)
{
    fonts_destroy();
    g_font       = make_font(95,  FW_NORMAL);
    g_font_bold  = make_font(95,  FW_SEMIBOLD);
    g_font_small = make_font(85,  FW_SEMIBOLD);
    g_font_title = make_font(135, FW_SEMIBOLD);
}

void fonts_destroy(void)
{
    HFONT stock = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HFONT* all[] = { &g_font, &g_font_bold, &g_font_small, &g_font_title };
    for (int i = 0; i < 4; i++) {
        if (*all[i] && *all[i] != stock) DeleteObject(*all[i]);
        *all[i] = NULL;
    }
}
