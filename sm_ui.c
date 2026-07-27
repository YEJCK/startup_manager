/*
 * sm_ui.c — 主窗口、自绘工具栏 / 分类标签 / 状态栏，以及列表自绘
 *
 * 界面结构:
 *   顶栏    标题 + 搜索框
 *   标签行  全部 / 注册表 / 启动文件夹 / 计划任务 / 服务 / Winlogon（带计数）
 *   工具栏  启用 / 禁用 / 删除 / 添加 / 打开位置 / 刷新 + 「隐藏系统项」开关
 *   列表    名称 · 状态 · 命令 · 发布者 · 来源
 *   状态栏  统计信息 + 权限提示
 *
 * 扫描在后台线程完成，界面不会因为枚举服务和计划任务而卡住。
 */

#include "sm.h"

/* ── 控件 ID / 自定义消息 ─────────────────────────────────────── */

#define IDC_LISTVIEW    1001
#define IDC_SEARCH      1002

#define ID_ENABLE       2001
#define ID_DISABLE      2002
#define ID_DELETE       2003
#define ID_ADD          2004
#define ID_REVEAL       2005
#define ID_REFRESH      2006
#define ID_HIDESYS      2007
#define ID_COPY         2008
#define ID_AI           2009
#define ID_AI_SETUP     2010

#define WM_SCAN_DONE    (WM_APP + 1)

/* 布局尺寸（96dpi 设计值，实际使用时经 DP() 缩放） */
#define L_HEADER_H      54
#define L_TABS_H        42
#define L_TOOLBAR_H     46
#define L_STATUS_H      30
#define L_PAD           14
#define L_BTN_H         30
#define L_TAB_H         28

/* ── 全局状态 ─────────────────────────────────────────────────── */

static HWND     g_hwnd    = NULL;
static HWND     g_list    = NULL;
static HWND     g_search  = NULL;
static HINSTANCE g_inst   = NULL;

static ItemList g_all;              /* 全部扫描结果                   */
static int*     g_view    = NULL;   /* 当前可见行 → g_all 下标        */
static int      g_view_count = 0;
static int      g_view_cap   = 0;

static Category g_tab      = CAT_ALL;
static BOOL     g_hide_sys = FALSE;
static int      g_sort_col = 0;
static BOOL     g_sort_asc = TRUE;

static BOOL     g_scanning = FALSE;
static BOOL     g_rescan_pending = FALSE;
static WCHAR    g_status_text[256] = L"正在扫描…";

/* 弹出模态对话框时，Windows 会跑一个嵌套消息循环，WM_SCAN_DONE 可能在
 * 操作进行到一半时被派发，把 g_all 整个换掉——而操作函数手里还攥着指向
 * 旧数组的下标。这个计数器让扫描结果推迟到操作结束后再生效。 */
static int      g_op_depth = 0;
static ItemList* g_pending_result = NULL;

static void apply_scan_result(ItemList* fresh);   /* 前向声明 */
static void ai_rebuild_results(void);

static void op_enter(void) { g_op_depth++; }

static void op_leave(void)
{
    if (--g_op_depth > 0) return;
    if (g_pending_result) {
        ItemList* p = g_pending_result;
        g_pending_result = NULL;
        apply_scan_result(p);
    }
}

static HFONT    g_font_icon = NULL;
static BOOL     g_has_icons = FALSE;

static int      g_hot_btn = -1, g_down_btn = -1, g_hot_tab = -1;
static BOOL     g_tracking = FALSE;

/* ── 工具栏 / 标签定义 ────────────────────────────────────────── */

typedef struct {
    int          id;
    const WCHAR* glyph;
    const WCHAR* text;
    BOOL         danger;
    RECT         rc;
} TbBtn;

static TbBtn g_btns[] = {
    { ID_ENABLE,  L"\xE73E", L"启用",     FALSE, {0,0,0,0} },
    { ID_DISABLE, L"\xE711", L"禁用",     FALSE, {0,0,0,0} },
    { ID_DELETE,  L"\xE74D", L"删除",     TRUE,  {0,0,0,0} },
    { ID_ADD,     L"\xE710", L"添加",     FALSE, {0,0,0,0} },
    { ID_REVEAL,  L"\xE838", L"打开位置", FALSE, {0,0,0,0} },
    { ID_REFRESH, L"\xE72C", L"刷新",     FALSE, {0,0,0,0} },
    { ID_AI,      L"\xE945", L"AI 分析",  FALSE, {0,0,0,0} },
};
#define BTN_COUNT ((int)(sizeof(g_btns) / sizeof(g_btns[0])))

typedef struct {
    Category     cat;
    const WCHAR* text;
    int          count;
    RECT         rc;
} TabDef;

static TabDef g_tabs[] = {
    { CAT_ALL,      L"全部",       0, {0,0,0,0} },
    { CAT_REG,      L"注册表",     0, {0,0,0,0} },
    { CAT_FOLDER,   L"启动文件夹", 0, {0,0,0,0} },
    { CAT_TASK,     L"计划任务",   0, {0,0,0,0} },
    { CAT_SERVICE,  L"服务",       0, {0,0,0,0} },
    { CAT_WINLOGON, L"Winlogon",   0, {0,0,0,0} },
};
#define TAB_COUNT ((int)(sizeof(g_tabs) / sizeof(g_tabs[0])))

static RECT g_rc_hidesys;   /* 「隐藏系统项」开关的命中区域 */
static RECT g_rc_search;    /* 搜索框外框                   */

/* ── 绘图小工具 ───────────────────────────────────────────────── */

static void fill_rect(HDC hdc, const RECT* rc, COLORREF color)
{
    HBRUSH b = CreateSolidBrush(color);
    FillRect(hdc, rc, b);
    DeleteObject(b);
}

static void fill_round(HDC hdc, const RECT* rc, int radius, COLORREF color)
{
    HRGN rgn = CreateRoundRectRgn(rc->left, rc->top, rc->right + 1, rc->bottom + 1,
                                  radius * 2, radius * 2);
    HBRUSH b = CreateSolidBrush(color);
    FillRgn(hdc, rgn, b);
    DeleteObject(b);
    DeleteObject(rgn);
}

static void draw_text(HDC hdc, const WCHAR* s, RECT rc, HFONT font,
                      COLORREF color, UINT flags)
{
    HFONT old = (HFONT)SelectObject(hdc, font);
    SetTextColor(hdc, color);
    SetBkMode(hdc, TRANSPARENT);
    DrawTextW(hdc, s, -1, &rc, flags);
    SelectObject(hdc, old);
}

static int text_width(HDC hdc, const WCHAR* s, HFONT font)
{
    HFONT old = (HFONT)SelectObject(hdc, font);
    SIZE sz = {0, 0};
    GetTextExtentPoint32W(hdc, s, (int)wcslen(s), &sz);
    SelectObject(hdc, old);
    return sz.cx;
}

static BOOL pt_in(const RECT* rc, int x, int y)
{
    return x >= rc->left && x < rc->right && y >= rc->top && y < rc->bottom;
}

/* ── 图标字体 ─────────────────────────────────────────────────── */

static void icon_font_create(void)
{
    if (g_font_icon) { DeleteObject(g_font_icon); g_font_icon = NULL; }
    g_has_icons = FALSE;

    static const WCHAR* names[] = { L"Segoe Fluent Icons", L"Segoe MDL2 Assets" };
    int height = -MulDiv(100, g_dpi, 720);

    for (int i = 0; i < 2; i++) {
        HFONT f = CreateFontW(height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH, names[i]);
        if (!f) continue;
        HDC hdc = CreateCompatibleDC(NULL);
        HFONT old = (HFONT)SelectObject(hdc, f);
        WCHAR actual[LF_FACESIZE] = {0};
        GetTextFaceW(hdc, LF_FACESIZE, actual);
        SelectObject(hdc, old);
        DeleteDC(hdc);
        if (_wcsicmp(actual, names[i]) == 0) {
            g_font_icon = f;
            g_has_icons = TRUE;
            return;
        }
        DeleteObject(f);
    }
}

/* ── 视图（过滤 + 排序） ──────────────────────────────────────── */

static BOOL view_reserve(int n)
{
    if (n <= g_view_cap) return TRUE;
    int cap = g_view_cap ? g_view_cap : 128;
    while (cap < n) cap *= 2;
    int* p = (int*)realloc(g_view, (size_t)cap * sizeof(int));
    if (!p) return FALSE;
    g_view = p;
    g_view_cap = cap;
    return TRUE;
}

static void lower_copy(WCHAR* dst, size_t cch, const WCHAR* src)
{
    sm_strcpy(dst, cch, src);
    _wcslwr(dst);
}

static int compare_items(const void* a, const void* b)
{
    const StartupItem* x = &g_all.items[*(const int*)a];
    const StartupItem* y = &g_all.items[*(const int*)b];

    int r = 0;
    switch (g_sort_col) {
    case 0: r = _wcsicmp(x->name, y->name);           break;
    case 1: r = (int)y->enabled - (int)x->enabled;    break;
    case 2: r = _wcsicmp(x->command, y->command);     break;
    case 3: r = _wcsicmp(x->publisher, y->publisher); break;
    case 4: r = _wcsicmp(x->source, y->source);       break;
    case 5: r = (int)x->ai.verdict - (int)y->ai.verdict; break;
    }
    if (r == 0) r = _wcsicmp(x->name, y->name);
    return g_sort_asc ? r : -r;
}

static void view_rebuild(void)
{
    WCHAR needle[128] = {0};
    if (g_search) {
        GetWindowTextW(g_search, needle, 128);
        _wcslwr(needle);
    }

    for (int i = 0; i < TAB_COUNT; i++) g_tabs[i].count = 0;
    if (!view_reserve(g_all.count)) return;
    g_view_count = 0;

    int enabled_total = 0;

    for (int i = 0; i < g_all.count; i++) {
        StartupItem* it = &g_all.items[i];

        if (g_hide_sys && it->is_system) continue;

        /* 计数只统计通过「隐藏系统项」过滤后的条目 */
        g_tabs[0].count++;
        for (int t = 1; t < TAB_COUNT; t++)
            if (g_tabs[t].cat == it->cat) g_tabs[t].count++;
        if (it->enabled) enabled_total++;

        if (g_tab != CAT_ALL && it->cat != g_tab) continue;

        if (needle[0]) {
            WCHAR a[SM_NAME_LEN], b[SM_CMD_LEN], c[SM_LABEL_LEN];
            lower_copy(a, SM_NAME_LEN,  it->name);
            lower_copy(b, SM_CMD_LEN,   it->command);
            lower_copy(c, SM_LABEL_LEN, it->publisher);
            if (!wcsstr(a, needle) && !wcsstr(b, needle) && !wcsstr(c, needle))
                continue;
        }

        g_view[g_view_count++] = i;
    }

    if (g_view_count > 1)
        qsort(g_view, (size_t)g_view_count, sizeof(int), compare_items);

    int shown_total = g_tabs[0].count;
    if (g_scanning) {
        sm_strcpy(g_status_text, 256, L"正在扫描启动项…");
    } else if (needle[0] || g_tab != CAT_ALL) {
        sm_strfmt(g_status_text, 256,
                  L"共 %d 项（启用 %d · 禁用 %d）　│　当前显示 %d 项",
                  shown_total, enabled_total, shown_total - enabled_total, g_view_count);
    } else {
        sm_strfmt(g_status_text, 256, L"共 %d 项（启用 %d · 禁用 %d）",
                  shown_total, enabled_total, shown_total - enabled_total);
    }
}

/* ── 填充 ListView ────────────────────────────────────────────── */

static void list_fill(void)
{
    if (!g_list) return;

    SendMessageW(g_list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(g_list);

    for (int row = 0; row < g_view_count; row++) {
        StartupItem* it = &g_all.items[g_view[row]];

        LVITEMW lvi = {0};
        lvi.mask     = LVIF_TEXT | LVIF_PARAM | LVIF_IMAGE;
        lvi.iItem    = row;
        lvi.pszText  = it->name;
        lvi.lParam   = (LPARAM)g_view[row];
        lvi.iImage   = it->icon;
        int idx = (int)SendMessageW(g_list, LVM_INSERTITEMW, 0, (LPARAM)&lvi);
        if (idx < 0) continue;

        /* ListView_SetItemText 要求可写指针，所以占位符也用可写缓冲区 */
        static WCHAR dash[] = L"—";

        /* 第 1 列（状态）由自绘负责，这里留空 */
        ListView_SetItemText(g_list, idx, 2, it->command);
        ListView_SetItemText(g_list, idx, 3, it->publisher[0] ? it->publisher : dash);
        ListView_SetItemText(g_list, idx, 4, it->source);

        /* AI 建议列同样写入真实文本。徽章是自绘上去的，但把文本也设好
         * 有两个好处：控件把它当成内容来跟踪，重绘时不会漏掉；万一自绘
         * 没被调用，用户至少还能看到文字结论。 */
        {
            static WCHAR blank[] = L"";
            ListView_SetItemText(g_list, idx, 5,
                                 it->ai.verdict == AI_NONE
                                     ? blank
                                     : (LPWSTR)sm_ai_verdict_label(it->ai.verdict));
        }
    }

    SendMessageW(g_list, WM_SETREDRAW, TRUE, 0);
    /* WM_SETREDRAW 关掉再打开之后，光靠 InvalidateRect 不一定能让控件
     * 完整重画——实测最上面若干行会停留在旧内容上。RedrawWindow 带
     * RDW_UPDATENOW 才能立刻、完整地重绘整个控件（含表头）。 */
    RedrawWindow(g_list, NULL, NULL,
                 RDW_INVALIDATE | RDW_ERASE | RDW_FRAME |
                 RDW_ALLCHILDREN | RDW_UPDATENOW);
}

/* 条目的稳定标识。重新扫描后 g_all 是全新数组，行号和下标都会变，
 * 只有内容本身能用来找回原来的位置。 */
static void item_key(const StartupItem* it, WCHAR* out, size_t cch)
{
    sm_strfmt(out, cch, L"%s|%s", it->name, it->command);
}

#define ANCHOR_SEL_MAX 64

typedef struct {
    WCHAR top_key[512];                       /* 原先置顶的那一项 */
    int   top_index;                          /* 找不到时的退路   */
    WCHAR focus_key[512];
    WCHAR sel_keys[ANCHOR_SEL_MAX][512];
    int   sel_count;
} ViewAnchor;

static void view_save_anchor(ViewAnchor* a)
{
    memset(a, 0, sizeof(*a));
    a->top_index = -1;
    if (!g_list || g_view_count <= 0) return;

    int top = ListView_GetTopIndex(g_list);
    a->top_index = top;
    if (top >= 0 && top < g_view_count)
        item_key(&g_all.items[g_view[top]], a->top_key, 512);

    int focus = ListView_GetNextItem(g_list, -1, LVNI_FOCUSED);
    if (focus >= 0 && focus < g_view_count)
        item_key(&g_all.items[g_view[focus]], a->focus_key, 512);

    int row = -1;
    while ((row = ListView_GetNextItem(g_list, row, LVNI_SELECTED)) >= 0
           && a->sel_count < ANCHOR_SEL_MAX) {
        if (row < g_view_count)
            item_key(&g_all.items[g_view[row]], a->sel_keys[a->sel_count++], 512);
    }
}

static void view_restore_anchor(const ViewAnchor* a)
{
    if (!g_list || g_view_count <= 0) return;

    int want = -1, focus_row = -1;

    for (int row = 0; row < g_view_count; row++) {
        WCHAR key[512];
        item_key(&g_all.items[g_view[row]], key, 512);

        if (want < 0 && a->top_key[0] && wcscmp(key, a->top_key) == 0)
            want = row;
        if (focus_row < 0 && a->focus_key[0] && wcscmp(key, a->focus_key) == 0)
            focus_row = row;

        for (int i = 0; i < a->sel_count; i++) {
            if (wcscmp(key, a->sel_keys[i]) == 0) {
                ListView_SetItemState(g_list, row, LVIS_SELECTED, LVIS_SELECTED);
                break;
            }
        }
    }

    if (focus_row >= 0)
        ListView_SetItemState(g_list, focus_row, LVIS_FOCUSED, LVIS_FOCUSED);

    /* 原来置顶的那一项可能已经被删掉了，退回到原来的行号 */
    if (want < 0) want = a->top_index;
    if (want < 0) return;
    if (want > g_view_count - 1) want = g_view_count - 1;

    int cur = ListView_GetTopIndex(g_list);
    if (cur == want) return;

    RECT rc;
    if (!ListView_GetItemRect(g_list, 0, &rc, LVIR_BOUNDS)) return;
    int h = rc.bottom - rc.top;
    if (h > 0) ListView_Scroll(g_list, 0, (want - cur) * h);
}

/* 重新扫描会在 refresh_view 之前就清空列表并换掉 g_all，那时再取锚点
 * 已经晚了。所以扫描路径会提前把锚点存到这里。 */
static ViewAnchor g_pending_anchor;
static BOOL       g_have_anchor = FALSE;

/* 重建列表，并尽量把滚动位置和选中项留在原处 */
static void refresh_view(void)
{
    ViewAnchor anchor;
    if (g_have_anchor) {
        anchor = g_pending_anchor;
        g_have_anchor = FALSE;
    } else {
        view_save_anchor(&anchor);
    }

    view_rebuild();
    list_fill();
    view_restore_anchor(&anchor);

    InvalidateRect(g_hwnd, NULL, FALSE);
}

/* 用户主动改变了列表内容（切分类/搜索/排序）时回到顶部 */
static void refresh_view_to_top(void)
{
    view_rebuild();
    list_fill();
    if (g_list && g_view_count > 0)
        ListView_EnsureVisible(g_list, 0, FALSE);
    InvalidateRect(g_hwnd, NULL, FALSE);
}

static void apply_scan_result(ItemList* fresh)
{
    /* 必须赶在清空列表、替换 g_all 之前记录位置 */
    view_save_anchor(&g_pending_anchor);
    g_have_anchor = TRUE;

    if (fresh) {
        /* 顺序很关键：列表里的行仍然引用着旧的图像列表，
         * 必须先清空行、换上新列表，最后才能销毁旧列表。 */
        if (g_list) {
            ListView_DeleteAllItems(g_list);
            ListView_SetImageList(g_list, fresh->icons, LVSIL_SMALL);
        }
        il_free(&g_all);          /* 这一步会销毁上一轮的图像列表 */
        g_all = *fresh;
        free(fresh);
    }
    ai_rebuild_results();
    refresh_view();
}

/* ── 后台扫描 ─────────────────────────────────────────────────── */

static DWORD WINAPI scan_thread(LPVOID param)
{
    (void)param;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    ItemList* fresh = (ItemList*)calloc(1, sizeof(ItemList));
    if (fresh) {
        il_init(fresh);
        sm_scan_all(fresh);
    }

    CoUninitialize();
    PostMessageW(g_hwnd, WM_SCAN_DONE, 0, (LPARAM)fresh);
    return 0;
}

static void start_scan(void)
{
    /* 已有扫描在跑时不并发再开一个，改为记下「结束后再扫一遍」，
     * 否则操作刚做完就发起的刷新会被丢掉，界面显示的还是旧状态 */
    if (g_scanning) { g_rescan_pending = TRUE; return; }
    g_scanning = TRUE;
    sm_strcpy(g_status_text, 256, L"正在扫描启动项…");
    InvalidateRect(g_hwnd, NULL, FALSE);

    HANDLE h = CreateThread(NULL, 0, scan_thread, NULL, 0, NULL);
    if (h) {
        CloseHandle(h);
    } else {
        /* 线程创建失败则退回同步扫描，功能不受影响 */
        g_scanning = FALSE;
        sm_scan_all(&g_all);
        refresh_view();
    }
}

/* ── 选中项收集 ───────────────────────────────────────────────── */

static int selected_indices(int* out, int max)
{
    int n = 0, row = -1;
    while ((row = ListView_GetNextItem(g_list, row, LVNI_SELECTED)) >= 0 && n < max) {
        LVITEMW lvi = {0};
        lvi.mask  = LVIF_PARAM;
        lvi.iItem = row;
        if (SendMessageW(g_list, LVM_GETITEMW, 0, (LPARAM)&lvi)) {
            int i = (int)lvi.lParam;
            if (i >= 0 && i < g_all.count) out[n++] = i;
        }
    }
    return n;
}

#define MAX_SEL 512

static BOOL ensure_selection(int* buf, int* count)
{
    *count = selected_indices(buf, MAX_SEL);
    if (*count == 0) {
        MessageBoxW(g_hwnd, L"请先在列表中选择要操作的启动项。\n\n"
                            L"提示：可以按住 Ctrl 或 Shift 多选。",
                    L"未选择项目", MB_OK | MB_ICONINFORMATION);
        return FALSE;
    }
    return TRUE;
}

/* 检查是否有需要管理员权限、而当前又不是管理员的项 */
static BOOL check_admin(const int* sel, int count)
{
    if (sm_is_admin()) return TRUE;
    for (int i = 0; i < count; i++) {
        if (sm_needs_admin(&g_all.items[sel[i]])) {
            if (MessageBoxW(g_hwnd,
                    L"所选项目需要管理员权限才能修改。\n\n是否以管理员身份重新启动本程序？",
                    L"需要管理员权限", MB_YESNO | MB_ICONQUESTION) == IDYES)
                sm_relaunch_as_admin();
            return FALSE;
        }
    }
    return TRUE;
}

/* 把失败信息汇总后一次性提示，避免逐条弹窗 */
static void report_errors(const WCHAR* title, const WCHAR* errors, int fail, int total)
{
    if (fail == 0) return;
    WCHAR msg[4096];
    sm_strfmt(msg, 4096, L"%d / %d 项操作失败：\n\n", fail, total);
    sm_strcat(msg, 4096, errors);
    MessageBoxW(g_hwnd, msg, title, MB_OK | MB_ICONWARNING);
}

/* ── 操作：启用 / 禁用 ────────────────────────────────────────── */

static void do_toggle(BOOL enable)
{
    int sel[MAX_SEL], count;
    if (!ensure_selection(sel, &count)) return;
    if (!check_admin(sel, count)) return;

    WCHAR errors[3072] = {0};
    int fail = 0;

    for (int i = 0; i < count; i++) {
        WCHAR err[256];
        if (!sm_set_enabled(&g_all.items[sel[i]], enable, err, 256)) {
            fail++;
            if (wcslen(errors) < 2600) {
                WCHAR line[512];
                sm_strfmt(line, 512, L"· %s：%s\n", g_all.items[sel[i]].name, err);
                sm_strcat(errors, 3072, line);
            }
        }
    }

    report_errors(enable ? L"启用未完全成功" : L"禁用未完全成功", errors, fail, count);
    start_scan();
}

/* ── 操作：删除 ───────────────────────────────────────────────── */

static void do_delete(void)
{
    int sel[MAX_SEL], count;
    if (!ensure_selection(sel, &count)) return;
    if (!check_admin(sel, count)) return;

    /* 组织确认文案 */
    WCHAR msg[4096];
    sm_strcpy(msg, 4096,
              L"以下启动项将被删除（程序本身不会被卸载）：\n\n");

    int listed = 0, has_service = 0;
    for (int i = 0; i < count && listed < 12; i++) {
        StartupItem* it = &g_all.items[sel[i]];
        if (it->cat == CAT_SERVICE) has_service = 1;
        WCHAR line[512];
        sm_strfmt(line, 512, L"    · %s  (%s)\n", it->name, it->source);
        sm_strcat(msg, 4096, line);
        listed++;
    }
    if (count > listed) {
        WCHAR more[128];
        sm_strfmt(more, 128, L"    …以及其余 %d 项\n", count - listed);
        sm_strcat(msg, 4096, more);
    }
    if (has_service)
        sm_strcat(msg, 4096,
                  L"\n注意：所选内容包含 Windows 服务，删除服务不可撤销。\n"
                  L"如果只是不想让它开机启动，请改用「禁用」。");
    sm_strcat(msg, 4096, L"\n确定要删除吗？");

    if (MessageBoxW(g_hwnd, msg, L"确认删除",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
        return;

    WCHAR errors[3072] = {0};
    int fail = 0;
    for (int i = 0; i < count; i++) {
        WCHAR err[256];
        if (!sm_delete(&g_all.items[sel[i]], err, 256)) {
            fail++;
            if (wcslen(errors) < 2600) {
                WCHAR line[512];
                sm_strfmt(line, 512, L"· %s：%s\n", g_all.items[sel[i]].name, err);
                sm_strcat(errors, 3072, line);
            }
        }
    }

    report_errors(L"删除未完全成功", errors, fail, count);
    start_scan();
}

/* ── 操作：复制命令行 ─────────────────────────────────────────── */

static void do_copy(void)
{
    int sel[MAX_SEL], count = selected_indices(sel, MAX_SEL);
    if (count == 0) return;

    size_t cch = 1;
    for (int i = 0; i < count; i++)
        cch += wcslen(g_all.items[sel[i]].name) +
               wcslen(g_all.items[sel[i]].command) + 8;

    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, cch * sizeof(WCHAR));
    if (!h) return;
    WCHAR* p = (WCHAR*)GlobalLock(h);
    if (!p) { GlobalFree(h); return; }

    p[0] = L'\0';
    for (int i = 0; i < count; i++) {
        sm_strcat(p, cch, g_all.items[sel[i]].name);
        sm_strcat(p, cch, L"\t");
        sm_strcat(p, cch, g_all.items[sel[i]].command);
        sm_strcat(p, cch, L"\r\n");
    }
    GlobalUnlock(h);

    if (OpenClipboard(g_hwnd)) {
        EmptyClipboard();
        if (!SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
        CloseClipboard();
    } else {
        GlobalFree(h);
    }
}

/* ── 添加对话框 ───────────────────────────────────────────────── */

#define IDC_ADD_NAME    3001
#define IDC_ADD_CMD     3002
#define IDC_ADD_BROWSE  3003
#define IDC_ADD_CU      3004
#define IDC_ADD_LM      3005
#define IDC_ADD_OK      3006
#define IDC_ADD_CANCEL  3007

static HWND  g_dlg = NULL, g_ed_name = NULL, g_ed_cmd = NULL;
static HWND  g_rb_cu = NULL, g_rb_lm = NULL;
static int   g_dlg_ok = 0;
static WCHAR g_new_name[SM_NAME_LEN], g_new_cmd[SM_CMD_LEN];
static BOOL  g_new_allusers = FALSE;

/* 对话框用到的两支画刷，随主题创建一次，销毁时释放。
 * 原来的写法是每收到一次 WM_CTLCOLOR* 就新建一支并删掉上一支，
 * 既浪费也容易把还在用的画刷删掉。 */
static HBRUSH   g_br_dlg  = NULL;   /* 对话框底色 */
static HBRUSH   g_br_edit = NULL;   /* 输入框底色 */
static COLORREF g_br_theme_bg = CLR_INVALID;

static void dlg_brushes_sync(void)
{
    if (g_br_theme_bg == g_theme.bg && g_br_dlg && g_br_edit) return;
    if (g_br_dlg)  DeleteObject(g_br_dlg);
    if (g_br_edit) DeleteObject(g_br_edit);
    g_br_dlg  = CreateSolidBrush(g_theme.bg);
    g_br_edit = CreateSolidBrush(g_theme.surface);
    g_br_theme_bg = g_theme.bg;
}

static void dlg_brushes_free(void)
{
    if (g_br_dlg)  { DeleteObject(g_br_dlg);  g_br_dlg  = NULL; }
    if (g_br_edit) { DeleteObject(g_br_edit); g_br_edit = NULL; }
    g_br_theme_bg = CLR_INVALID;
}

/* 输入框自己不画边框（没有 WS_BORDER），边框由对话框统一描，
 * 这样在暗色下也不会出现系统那圈发白的凹陷边 */
static void dlg_frame_edit(HDC hdc, HWND edit, HWND dlg)
{
    if (!edit) return;
    RECT r;
    GetWindowRect(edit, &r);
    MapWindowPoints(NULL, dlg, (POINT*)&r, 2);
    InflateRect(&r, DP(4), DP(4));

    HRGN rgn = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1,
                                  DP(8), DP(8));
    HBRUSH fill = CreateSolidBrush(g_theme.surface);
    FillRgn(hdc, rgn, fill);
    HBRUSH edge = CreateSolidBrush(g_theme.border);
    FrameRgn(hdc, rgn, edge, DP(1), DP(1));
    DeleteObject(fill);
    DeleteObject(edge);
    DeleteObject(rgn);
}

/* 系统的按钮控件即使套上 DarkMode_Explorer 主题也还是浅色，
 * 在暗色对话框里非常刺眼，所以三个按钮一律自绘，风格和工具栏保持一致。 */
static void draw_dlg_button(const DRAWITEMSTRUCT* di, BOOL primary)
{
    RECT r = di->rcItem;
    BOOL pressed  = (di->itemState & ODS_SELECTED) != 0;
    BOOL hot      = (di->itemState & ODS_HOTLIGHT) != 0;
    BOOL disabled = (di->itemState & ODS_DISABLED) != 0;

    COLORREF fill, fg;
    if (primary) {
        fill = pressed ? g_theme.btn_down : g_theme.accent;
        if (hot && !pressed) fill = g_theme.accent;
        fg = g_theme.accent_text;
    } else {
        fill = pressed ? g_theme.btn_down : (hot ? g_theme.btn_hot : g_theme.surface);
        fg   = g_theme.text;
    }
    if (disabled) fg = g_theme.text_dim;

    HRGN rgn = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1,
                                  DP(8), DP(8));
    HBRUSH b = CreateSolidBrush(fill);
    FillRgn(di->hDC, rgn, b);
    DeleteObject(b);

    if (!primary) {
        HBRUSH edge = CreateSolidBrush(g_theme.border);
        FrameRgn(di->hDC, rgn, edge, DP(1), DP(1));
        DeleteObject(edge);
    }
    DeleteObject(rgn);

    WCHAR text[64] = {0};
    GetWindowTextW(di->hwndItem, text, 64);
    draw_text(di->hDC, text, r, primary ? g_font_bold : g_font, fg,
              DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    /* 键盘焦点提示：ODS_NOFOCUSRECT 表示当前应隐藏焦点框
     * （鼠标操作时系统会置上它，只有用键盘导航后才显示） */
    if ((di->itemState & ODS_FOCUS) && !(di->itemState & ODS_NOFOCUSRECT)) {
        RECT f = r;
        InflateRect(&f, -DP(4), -DP(4));
        SetTextColor(di->hDC, fg);
        DrawFocusRect(di->hDC, &f);
    }
}

/* 单选按钮同理：带主题的 BUTTON 控件是由主题引擎自己画标签的，
 * 它用的不是 WM_CTLCOLORSTATIC 里设的颜色，暗色底上容易糊成一片；
 * 禁用态更是直接用系统灰，几乎看不见。所以圆圈和文字全部自绘。 */
static void draw_dlg_radio(const DRAWITEMSTRUCT* di, BOOL checked)
{
    RECT r = di->rcItem;
    BOOL disabled = (di->itemState & ODS_DISABLED) != 0;
    BOOL hot      = (di->itemState & ODS_HOTLIGHT) != 0;

    /* 底色跟对话框一致 */
    fill_rect(di->hDC, &r, g_theme.bg);

    int d = DP(16);
    RECT c;
    c.left   = r.left;
    c.top    = r.top + ((r.bottom - r.top) - d) / 2;
    c.right  = c.left + d;
    c.bottom = c.top + d;

    COLORREF ring = disabled ? g_theme.border
                             : (checked ? g_theme.accent
                                        : (hot ? g_theme.text : g_theme.subtext));

    HRGN outer = CreateEllipticRgn(c.left, c.top, c.right + 1, c.bottom + 1);
    HBRUSH ring_br = CreateSolidBrush(ring);
    if (checked && !disabled) {
        FillRgn(di->hDC, outer, ring_br);
        /* 中心留一个底色小圆，形成实心环 */
        int inset = DP(5);
        HRGN dot = CreateEllipticRgn(c.left + inset, c.top + inset,
                                     c.right - inset + 1, c.bottom - inset + 1);
        HBRUSH dot_br = CreateSolidBrush(g_theme.bg);
        FillRgn(di->hDC, dot, dot_br);
        DeleteObject(dot_br);
        DeleteObject(dot);
    } else {
        FrameRgn(di->hDC, outer, ring_br, DP(2), DP(2));
    }
    DeleteObject(ring_br);
    DeleteObject(outer);

    WCHAR text[64] = {0};
    GetWindowTextW(di->hwndItem, text, 64);

    RECT tr = r;
    tr.left = c.right + DP(9);
    draw_text(di->hDC, text, tr, g_font,
              disabled ? g_theme.text_dim : g_theme.text,
              DT_SINGLELINE | DT_VCENTER | DT_LEFT);

    if ((di->itemState & ODS_FOCUS) && !(di->itemState & ODS_NOFOCUSRECT)) {
        RECT f = r;
        f.left = c.right + DP(5);
        InflateRect(&f, 0, -DP(2));
        DrawFocusRect(di->hDC, &f);
    }
}

static LRESULT CALLBACK AddDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {

    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT* di = (const DRAWITEMSTRUCT*)lp;
        if (di->CtlType != ODT_BUTTON) break;
        if (di->CtlID == IDC_ADD_CU || di->CtlID == IDC_ADD_LM) {
            draw_dlg_radio(di, g_new_allusers == (di->CtlID == IDC_ADD_LM));
            return TRUE;
        }
        draw_dlg_button(di, di->CtlID == IDC_ADD_OK);
        return TRUE;
    }

    /* 窗口类的 hbrBackground 是 NULL，且 WM_CTLCOLORDLG 只发给真正的对话框，
     * 不会发给 CreateWindowEx 建的普通窗口——所以底色必须自己擦，
     * 否则整个对话框就是一块没画过的区域。 */
    case WM_ERASEBKGND: {
        HDC hdc = (HDC)wp;
        RECT rc;
        GetClientRect(hDlg, &rc);
        dlg_brushes_sync();
        FillRect(hdc, &rc, g_br_dlg);
        return 1;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hDlg, &ps);
        dlg_frame_edit(hdc, g_ed_name, hDlg);
        dlg_frame_edit(hdc, g_ed_cmd,  hDlg);
        EndPaint(hDlg, &ps);
        return 0;
    }

    /* 静态文本、复选/单选按钮走 WM_CTLCOLORSTATIC；透明底 + 主题字色 */
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wp;
        dlg_brushes_sync();
        SetTextColor(hdc, g_theme.text);
        SetBkMode(hdc, TRANSPARENT);
        return (LRESULT)g_br_dlg;
    }

    case WM_CTLCOLOREDIT: {
        HDC hdc = (HDC)wp;
        dlg_brushes_sync();
        SetTextColor(hdc, g_theme.text);
        SetBkColor(hdc, g_theme.surface);
        return (LRESULT)g_br_edit;
    }

    case WM_COMMAND:
        switch (LOWORD(wp)) {

        /* 自绘按钮不再自动维护选中状态，这里自己记 */
        case IDC_ADD_CU:
        case IDC_ADD_LM: {
            BOOL want_all = (LOWORD(wp) == IDC_ADD_LM);
            if (want_all && !IsWindowEnabled(g_rb_lm)) return 0;
            if (g_new_allusers != want_all) {
                g_new_allusers = want_all;
                InvalidateRect(g_rb_cu, NULL, FALSE);
                InvalidateRect(g_rb_lm, NULL, FALSE);
            }
            return 0;
        }

        case IDC_ADD_BROWSE: {
            WCHAR file[SM_PATH_LEN] = {0};
            OPENFILENAMEW ofn = {0};
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner   = hDlg;
            ofn.lpstrFilter = L"程序 (*.exe;*.bat;*.cmd)\0*.exe;*.bat;*.cmd\0所有文件\0*.*\0";
            ofn.lpstrFile   = file;
            ofn.nMaxFile    = SM_PATH_LEN;
            ofn.lpstrTitle  = L"选择要开机启动的程序";
            ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
            if (GetOpenFileNameW(&ofn)) {
                SetWindowTextW(g_ed_cmd, file);
                WCHAR cur[SM_NAME_LEN] = {0};
                GetWindowTextW(g_ed_name, cur, SM_NAME_LEN);
                if (!cur[0]) {
                    const WCHAR* base = wcsrchr(file, L'\\');
                    base = base ? base + 1 : file;
                    WCHAR auto_name[SM_NAME_LEN];
                    sm_strcpy(auto_name, SM_NAME_LEN, base);
                    WCHAR* dot = wcsrchr(auto_name, L'.');
                    if (dot) *dot = L'\0';
                    SetWindowTextW(g_ed_name, auto_name);
                }
            }
            return 0;
        }

        case IDC_ADD_OK: {
            GetWindowTextW(g_ed_name, g_new_name, SM_NAME_LEN);
            GetWindowTextW(g_ed_cmd,  g_new_cmd,  SM_CMD_LEN);

            if (!g_new_name[0] || !g_new_cmd[0]) {
                MessageBoxW(hDlg, L"名称和程序路径都不能为空。", L"信息不完整",
                            MB_OK | MB_ICONWARNING);
                return 0;
            }
            /* 含空格且未加引号时补上引号，否则 Windows 会截断路径 */
            if (wcschr(g_new_cmd, L' ') && g_new_cmd[0] != L'"') {
                WCHAR quoted[SM_CMD_LEN];
                sm_strfmt(quoted, SM_CMD_LEN, L"\"%s\"", g_new_cmd);
                sm_strcpy(g_new_cmd, SM_CMD_LEN, quoted);
            }
            /* g_new_allusers 已由单选按钮的 WM_COMMAND 维护 */
            g_dlg_ok = 1;
            DestroyWindow(hDlg);
            return 0;
        }

        case IDC_ADD_CANCEL:
            g_dlg_ok = 0;
            DestroyWindow(hDlg);
            return 0;
        }
        break;

    case WM_CLOSE:
        g_dlg_ok = 0;
        DestroyWindow(hDlg);
        return 0;

    case WM_DESTROY:
        if (hDlg == g_dlg) g_dlg = NULL;
        EnableWindow(g_hwnd, TRUE);
        SetForegroundWindow(g_hwnd);
        return 0;
    }
    return DefWindowProcW(hDlg, msg, wp, lp);
}

static void do_add(void)
{
    static BOOL registered = FALSE;
    if (!registered) {
        WNDCLASSEXW wc = {0};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = AddDlgProc;
        wc.hInstance     = g_inst;
        wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = NULL;
        wc.lpszClassName = L"SMAddDialog";
        if (!RegisterClassExW(&wc)) return;
        registered = TRUE;
    }

    g_dlg_ok = 0;
    g_new_name[0] = g_new_cmd[0] = L'\0';

    /* 下面这些都是「客户区」尺寸。之前直接把它们当窗口尺寸传给
     * CreateWindowEx，标题栏和边框会白白吃掉几十像素，控件因此挤在上半部分。 */
    const int pad     = DP(20);
    const int label_w = DP(78);
    const int row_h   = DP(26);
    const int gap     = DP(42);
    const int btn_w   = DP(84);
    const int btn_h   = DP(30);

    int cw = DP(460);
    int field_x = pad + label_w + DP(10);
    int field_w = cw - field_x - pad;

    int cy = pad;
    int y_name  = cy;                cy += gap;
    int y_cmd   = cy;                cy += gap;
    int y_scope = cy;                cy += DP(46);
    int y_btn   = cy;
    int ch      = y_btn + btn_h + pad;

    /* 由客户区尺寸反推窗口尺寸 */
    DWORD style    = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    DWORD ex_style = WS_EX_DLGMODALFRAME;
    RECT need = { 0, 0, cw, ch };
    AdjustWindowRectEx(&need, style, FALSE, ex_style);
    int w = need.right - need.left;
    int h = need.bottom - need.top;

    RECT wr;
    GetWindowRect(g_hwnd, &wr);
    int x = wr.left + ((wr.right - wr.left) - w) / 2;
    int y = wr.top  + ((wr.bottom - wr.top) - h) / 2;

    g_dlg = CreateWindowExW(ex_style, L"SMAddDialog", L"添加开机自启项",
                            style, x, y, w, h, g_hwnd, NULL, g_inst, NULL);
    if (!g_dlg) return;
    theme_apply_window(g_dlg);

    /* 输入框不带任何边框样式，外框由 WM_PAINT 里的 dlg_frame_edit 统一描 */
    const DWORD edit_style = WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP;
    int browse_w = DP(76);

    CreateWindowW(L"STATIC", L"名称：", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                  pad, y_name + DP(5), label_w, row_h, g_dlg, NULL, g_inst, NULL);
    g_ed_name = CreateWindowExW(0, L"EDIT", L"", edit_style,
                  field_x + DP(6), y_name + DP(4), field_w - DP(12), row_h - DP(4),
                  g_dlg, (HMENU)(INT_PTR)IDC_ADD_NAME, g_inst, NULL);

    CreateWindowW(L"STATIC", L"程序路径：", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                  pad, y_cmd + DP(5), label_w, row_h, g_dlg, NULL, g_inst, NULL);
    g_ed_cmd = CreateWindowExW(0, L"EDIT", L"", edit_style,
                  field_x + DP(6), y_cmd + DP(4),
                  field_w - browse_w - DP(20), row_h - DP(4),
                  g_dlg, (HMENU)(INT_PTR)IDC_ADD_CMD, g_inst, NULL);
    CreateWindowW(L"BUTTON", L"浏览…", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                  field_x + field_w - browse_w, y_cmd, browse_w, row_h, g_dlg,
                  (HMENU)(INT_PTR)IDC_ADD_BROWSE, g_inst, NULL);

    CreateWindowW(L"STATIC", L"作用范围：", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                  pad, y_scope + DP(4), label_w, row_h, g_dlg, NULL, g_inst, NULL);
    g_rb_cu = CreateWindowW(L"BUTTON", L"仅当前用户",
                  WS_CHILD | WS_VISIBLE | WS_GROUP | WS_TABSTOP | BS_OWNERDRAW,
                  field_x, y_scope + DP(2), DP(150), DP(26), g_dlg,
                  (HMENU)(INT_PTR)IDC_ADD_CU, g_inst, NULL);
    g_rb_lm = CreateWindowW(L"BUTTON", L"所有用户",
                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                  field_x + DP(160), y_scope + DP(2), DP(150), DP(26), g_dlg,
                  (HMENU)(INT_PTR)IDC_ADD_LM, g_inst, NULL);
    g_new_allusers = FALSE;                 /* 默认「仅当前用户」 */
    if (!sm_is_admin()) EnableWindow(g_rb_lm, FALSE);

    CreateWindowW(L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                  cw - pad - btn_w * 2 - DP(10), y_btn, btn_w, btn_h, g_dlg,
                  (HMENU)(INT_PTR)IDC_ADD_OK, g_inst, NULL);
    CreateWindowW(L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                  cw - pad - btn_w, y_btn, btn_w, btn_h, g_dlg,
                  (HMENU)(INT_PTR)IDC_ADD_CANCEL, g_inst, NULL);

    for (HWND c = GetWindow(g_dlg, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
        theme_apply_control(c);
    }

    EnableWindow(g_hwnd, FALSE);
    ShowWindow(g_dlg, SW_SHOW);
    SetFocus(g_ed_name);

    MSG msg;
    while (g_dlg && GetMessageW(&msg, NULL, 0, 0)) {
        if (g_dlg && msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_RETURN) {
                SendMessageW(g_dlg, WM_COMMAND, IDC_ADD_OK, 0);
                continue;
            }
            if (msg.wParam == VK_ESCAPE) {
                SendMessageW(g_dlg, WM_COMMAND, IDC_ADD_CANCEL, 0);
                continue;
            }
        }
        if (!g_dlg || !IsDialogMessageW(g_dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (!g_dlg_ok) return;

    if (g_new_allusers && !sm_is_admin()) {
        MessageBoxW(g_hwnd, L"写入「所有用户」需要管理员权限。", L"权限不足",
                    MB_OK | MB_ICONWARNING);
        return;
    }

    WCHAR err[256];
    if (!sm_add_run_entry(g_new_name, g_new_cmd, g_new_allusers, err, 256)) {
        MessageBoxW(g_hwnd, err, L"添加失败", MB_OK | MB_ICONERROR);
        return;
    }
    start_scan();
}

/* ── 打开位置 ─────────────────────────────────────────────────── */

static void do_reveal(void)
{
    int row = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    if (row < 0) {
        MessageBoxW(g_hwnd, L"请先选择一个启动项。", L"未选择项目",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    LVITEMW lvi = {0};
    lvi.mask  = LVIF_PARAM;
    lvi.iItem = row;
    if (!SendMessageW(g_list, LVM_GETITEMW, 0, (LPARAM)&lvi)) return;
    int i = (int)lvi.lParam;
    if (i >= 0 && i < g_all.count)
        sm_reveal(&g_all.items[i], g_hwnd);
}

/* ── AI 分析 ──────────────────────────────────────────────────── */

#define WM_AI_DONE      (WM_APP + 2)
#define WM_AI_PROGRESS  (WM_APP + 3)
#define WM_AI_REFRESH   (WM_APP + 4)
#define SM_TIMER_AI_PAINT 1

static BOOL      g_ai_running   = FALSE;
static WCHAR     g_ai_summary[256] = {0};   /* 分析结果摘要，刷新后要贴回状态栏 */
static volatile LONG g_ai_cancel = 0;

/* 结果按「名称|命令」缓存，这样刷新或启停之后结论不会丢 */
typedef struct { WCHAR key[512]; AiResult r; } AiCacheEntry;
static AiCacheEntry* g_ai_cache = NULL;
static int g_ai_cache_count = 0, g_ai_cache_cap = 0;

static void ai_key_of(const StartupItem* it, WCHAR* out, size_t cch)
{
    sm_strfmt(out, cch, L"%s|%s", it->name, it->command);
}

static void ai_cache_put(const WCHAR* key, const AiResult* r)
{
    for (int i = 0; i < g_ai_cache_count; i++)
        if (wcscmp(g_ai_cache[i].key, key) == 0) { g_ai_cache[i].r = *r; return; }

    if (g_ai_cache_count == g_ai_cache_cap) {
        int cap = g_ai_cache_cap ? g_ai_cache_cap * 2 : 128;
        AiCacheEntry* p = (AiCacheEntry*)realloc(g_ai_cache, (size_t)cap * sizeof(*p));
        if (!p) return;
        g_ai_cache = p;
        g_ai_cache_cap = cap;
    }
    sm_strcpy(g_ai_cache[g_ai_cache_count].key, 512, key);
    g_ai_cache[g_ai_cache_count].r = *r;
    g_ai_cache_count++;
}

static BOOL ai_cache_get(const WCHAR* key, AiResult* out)
{
    for (int i = 0; i < g_ai_cache_count; i++)
        if (wcscmp(g_ai_cache[i].key, key) == 0) { *out = g_ai_cache[i].r; return TRUE; }
    return FALSE;
}

/* 每次扫描之后按缓存重建结果数组 */
static void ai_rebuild_results(void)
{
    for (int i = 0; i < g_all.count; i++) {
        WCHAR key[512];
        ai_key_of(&g_all.items[i], key, 512);
        ai_cache_get(key, &g_all.items[i].ai);
    }
}

/* ── 后台任务 ── */

typedef struct {
    StartupItem*  copies;    /* g_all 可能在分析途中被替换，这里持有副本 */
    StartupItem** ptrs;
    AiResult*     results;
    WCHAR       (*keys)[512];
    int           count;
    WCHAR         err[512];
    BOOL          ok;
} AiJob;

static void ai_job_free(AiJob* j)
{
    if (!j) return;
    free(j->copies);
    free(j->ptrs);
    free(j->results);
    free(j->keys);
    free(j);
}

static BOOL ai_progress(int done, int total, void* ctx)
{
    (void)ctx;
    PostMessageW(g_hwnd, WM_AI_PROGRESS, (WPARAM)done, (LPARAM)total);
    return InterlockedCompareExchange(&g_ai_cancel, 0, 0) == 0;
}

static DWORD WINAPI ai_thread(LPVOID param)
{
    AiJob* j = (AiJob*)param;
    j->ok = sm_ai_analyze((const StartupItem* const*)j->ptrs, j->count,
                          j->results, ai_progress, NULL, j->err, 512);
    PostMessageW(g_hwnd, WM_AI_DONE, 0, (LPARAM)j);
    return 0;
}

/* ── 设置对话框 ── */

#define IDC_AI_PRESET 4001
#define IDC_AI_HOST   4002
#define IDC_AI_PATH   4003
#define IDC_AI_MODEL  4004
#define IDC_AI_KEY    4005
#define IDC_AI_REDACT 4006
#define IDC_AI_OK     4007
#define IDC_AI_CANCEL 4008
#define IDC_AI_HINT   4009

static HWND g_aidlg = NULL, g_ai_preset = NULL, g_ai_host = NULL;
static HWND g_ai_path = NULL, g_ai_model = NULL, g_ai_key = NULL, g_ai_hint = NULL;
static int  g_aidlg_ok = 0;
static BOOL g_ai_redact_tmp = TRUE;

static void ai_apply_preset(int idx)
{
    int n = 0;
    const AiPreset* ps = sm_ai_presets(&n);
    if (idx < 0 || idx >= n) return;

    /* 「自定义」不覆盖用户已填的地址和模型 */
    if (ps[idx].host[0]) {
        SetWindowTextW(g_ai_host,  ps[idx].host);
        SetWindowTextW(g_ai_model, ps[idx].model);
    }
    SetWindowTextW(g_ai_path, ps[idx].path);
    SetWindowTextW(g_ai_hint, ps[idx].hint);

    g_ai.provider = ps[idx].provider;
    g_ai.port     = ps[idx].port;
    g_ai.use_tls  = ps[idx].use_tls;
}

static LRESULT CALLBACK AiDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {

    case WM_ERASEBKGND: {
        HDC hdc = (HDC)wp;
        RECT rc;
        GetClientRect(hDlg, &rc);
        dlg_brushes_sync();
        FillRect(hdc, &rc, g_br_dlg);
        return 1;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hDlg, &ps);
        dlg_frame_edit(hdc, g_ai_host,  hDlg);
        dlg_frame_edit(hdc, g_ai_path,  hDlg);
        dlg_frame_edit(hdc, g_ai_model, hDlg);
        dlg_frame_edit(hdc, g_ai_key,   hDlg);
        EndPaint(hDlg, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wp;
        dlg_brushes_sync();
        SetTextColor(hdc, (HWND)lp == g_ai_hint ? g_theme.subtext : g_theme.text);
        SetBkMode(hdc, TRANSPARENT);
        return (LRESULT)g_br_dlg;
    }

    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC hdc = (HDC)wp;
        dlg_brushes_sync();
        SetTextColor(hdc, g_theme.text);
        SetBkColor(hdc, g_theme.surface);
        return (LRESULT)g_br_edit;
    }

    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT* di = (const DRAWITEMSTRUCT*)lp;
        if (di->CtlType != ODT_BUTTON) break;

        if (di->CtlID == IDC_AI_REDACT) {
            RECT r = di->rcItem;
            fill_rect(di->hDC, &r, g_theme.bg);

            int size = DP(15);
            RECT chk;
            chk.left   = r.left;
            chk.top    = r.top + ((r.bottom - r.top) - size) / 2;
            chk.right  = chk.left + size;
            chk.bottom = chk.top + size;

            if (g_ai_redact_tmp) {
                fill_round(di->hDC, &chk, DP(3), g_theme.accent);
                if (g_has_icons)
                    draw_text(di->hDC, L"\xE73E", chk, g_font_icon, g_theme.accent_text,
                              DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOCLIP);
            } else {
                fill_round(di->hDC, &chk, DP(3), g_theme.border);
                RECT in = chk;
                InflateRect(&in, -DP(1), -DP(1));
                fill_round(di->hDC, &in, DP(2), g_theme.bg);
            }

            WCHAR t[128] = {0};
            GetWindowTextW(di->hwndItem, t, 128);
            RECT tr = r;
            tr.left = chk.right + DP(8);
            draw_text(di->hDC, t, tr, g_font, g_theme.text,
                      DT_SINGLELINE | DT_VCENTER | DT_LEFT);
            return TRUE;
        }
        draw_dlg_button(di, di->CtlID == IDC_AI_OK);
        return TRUE;
    }

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_AI_PRESET:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                int idx = (int)SendMessageW(g_ai_preset, CB_GETCURSEL, 0, 0);
                ai_apply_preset(idx);
                InvalidateRect(hDlg, NULL, TRUE);
            }
            return 0;

        case IDC_AI_REDACT:
            g_ai_redact_tmp = !g_ai_redact_tmp;
            InvalidateRect(GetDlgItem(hDlg, IDC_AI_REDACT), NULL, FALSE);
            return 0;

        case IDC_AI_OK: {
            WCHAR host[SM_AI_HOST_LEN], path[SM_AI_PATH_LEN];
            WCHAR model[SM_AI_MODEL_LEN], key[SM_AI_KEY_LEN];
            GetWindowTextW(g_ai_host,  host,  SM_AI_HOST_LEN);
            GetWindowTextW(g_ai_path,  path,  SM_AI_PATH_LEN);
            GetWindowTextW(g_ai_model, model, SM_AI_MODEL_LEN);
            GetWindowTextW(g_ai_key,   key,   SM_AI_KEY_LEN);

            if (!host[0] || !path[0] || !model[0]) {
                MessageBoxW(hDlg, L"接口地址、接口路径和模型名都不能为空。",
                            L"信息不完整", MB_OK | MB_ICONWARNING);
                return 0;
            }
            sm_strcpy(g_ai.host,    SM_AI_HOST_LEN,  host);
            sm_strcpy(g_ai.path,    SM_AI_PATH_LEN,  path);
            sm_strcpy(g_ai.model,   SM_AI_MODEL_LEN, model);
            sm_strcpy(g_ai.api_key, SM_AI_KEY_LEN,   key);
            g_ai.redact_paths = g_ai_redact_tmp;
            sm_ai_save_config();

            SecureZeroMemory(key, sizeof(key));
            g_aidlg_ok = 1;
            DestroyWindow(hDlg);
            return 0;
        }

        case IDC_AI_CANCEL:
            g_aidlg_ok = 0;
            DestroyWindow(hDlg);
            return 0;
        }
        break;

    case WM_CLOSE:
        g_aidlg_ok = 0;
        DestroyWindow(hDlg);
        return 0;

    case WM_DESTROY:
        if (hDlg == g_aidlg) g_aidlg = NULL;
        EnableWindow(g_hwnd, TRUE);
        SetForegroundWindow(g_hwnd);
        return 0;
    }
    return DefWindowProcW(hDlg, msg, wp, lp);
}

static BOOL do_ai_settings(void)
{
    static BOOL registered = FALSE;
    if (!registered) {
        WNDCLASSEXW wc = {0};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = AiDlgProc;
        wc.hInstance     = g_inst;
        wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = NULL;
        wc.lpszClassName = L"SMAiDialog";
        if (!RegisterClassExW(&wc)) return FALSE;
        registered = TRUE;
    }

    g_aidlg_ok = 0;
    g_ai_redact_tmp = g_ai.redact_paths;

    const int pad = DP(20), label_w = DP(88), row_h = DP(26), gap = DP(40);
    const int btn_w = DP(84), btn_h = DP(30);
    int cw = DP(520);
    int fx = pad + label_w + DP(10);
    int fw = cw - fx - pad;

    int cy = pad;
    int y_preset = cy;  cy += gap;
    int y_host   = cy;  cy += gap;
    int y_path   = cy;  cy += gap;
    int y_model  = cy;  cy += gap;
    int y_key    = cy;  cy += DP(34);
    int y_hint   = cy;  cy += DP(30);
    int y_redact = cy;  cy += DP(42);
    int y_btn    = cy;
    int ch = y_btn + btn_h + pad;

    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU, ex = WS_EX_DLGMODALFRAME;
    RECT need = { 0, 0, cw, ch };
    AdjustWindowRectEx(&need, style, FALSE, ex);
    int w = need.right - need.left, h = need.bottom - need.top;

    RECT wr;
    GetWindowRect(g_hwnd, &wr);
    g_aidlg = CreateWindowExW(ex, L"SMAiDialog", L"AI 分析设置", style,
                              wr.left + ((wr.right - wr.left) - w) / 2,
                              wr.top  + ((wr.bottom - wr.top) - h) / 2,
                              w, h, g_hwnd, NULL, g_inst, NULL);
    if (!g_aidlg) return FALSE;
    theme_apply_window(g_aidlg);

    const DWORD est = WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP;

    CreateWindowW(L"STATIC", L"服务商：", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                  pad, y_preset + DP(5), label_w, row_h, g_aidlg, NULL, g_inst, NULL);
    g_ai_preset = CreateWindowW(L"COMBOBOX", L"",
                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                  fx, y_preset, fw, DP(280), g_aidlg,
                  (HMENU)(INT_PTR)IDC_AI_PRESET, g_inst, NULL);

    CreateWindowW(L"STATIC", L"接口地址：", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                  pad, y_host + DP(5), label_w, row_h, g_aidlg, NULL, g_inst, NULL);
    g_ai_host = CreateWindowExW(0, L"EDIT", L"", est,
                  fx + DP(6), y_host + DP(4), fw - DP(12), row_h - DP(4),
                  g_aidlg, (HMENU)(INT_PTR)IDC_AI_HOST, g_inst, NULL);

    CreateWindowW(L"STATIC", L"接口路径：", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                  pad, y_path + DP(5), label_w, row_h, g_aidlg, NULL, g_inst, NULL);
    g_ai_path = CreateWindowExW(0, L"EDIT", L"", est,
                  fx + DP(6), y_path + DP(4), fw - DP(12), row_h - DP(4),
                  g_aidlg, (HMENU)(INT_PTR)IDC_AI_PATH, g_inst, NULL);

    CreateWindowW(L"STATIC", L"模型名：", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                  pad, y_model + DP(5), label_w, row_h, g_aidlg, NULL, g_inst, NULL);
    g_ai_model = CreateWindowExW(0, L"EDIT", L"", est,
                  fx + DP(6), y_model + DP(4), fw - DP(12), row_h - DP(4),
                  g_aidlg, (HMENU)(INT_PTR)IDC_AI_MODEL, g_inst, NULL);

    CreateWindowW(L"STATIC", L"API 密钥：", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                  pad, y_key + DP(5), label_w, row_h, g_aidlg, NULL, g_inst, NULL);
    g_ai_key = CreateWindowExW(0, L"EDIT", L"", est | ES_PASSWORD,
                  fx + DP(6), y_key + DP(4), fw - DP(12), row_h - DP(4),
                  g_aidlg, (HMENU)(INT_PTR)IDC_AI_KEY, g_inst, NULL);

    g_ai_hint = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT,
                  fx, y_hint, fw, DP(24), g_aidlg,
                  (HMENU)(INT_PTR)IDC_AI_HINT, g_inst, NULL);

    CreateWindowW(L"BUTTON", L"发送前把用户名替换成 %USERPROFILE%",
                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                  fx, y_redact, fw, DP(26), g_aidlg,
                  (HMENU)(INT_PTR)IDC_AI_REDACT, g_inst, NULL);

    CreateWindowW(L"BUTTON", L"保存", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                  cw - pad - btn_w * 2 - DP(10), y_btn, btn_w, btn_h, g_aidlg,
                  (HMENU)(INT_PTR)IDC_AI_OK, g_inst, NULL);
    CreateWindowW(L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                  cw - pad - btn_w, y_btn, btn_w, btn_h, g_aidlg,
                  (HMENU)(INT_PTR)IDC_AI_CANCEL, g_inst, NULL);

    for (HWND c = GetWindow(g_aidlg, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
        theme_apply_control(c);
    }
    /* 下拉框在暗色下要用这个主题类，否则是白底 */
    SetWindowTheme(g_ai_preset, g_theme.dark ? L"DarkMode_CFD" : L"CFD", NULL);

    /* 填充预设，并选中与当前配置匹配的一项 */
    {
        int n = 0, sel = -1;
        const AiPreset* ps = sm_ai_presets(&n);
        for (int i = 0; i < n; i++) {
            SendMessageW(g_ai_preset, CB_ADDSTRING, 0, (LPARAM)ps[i].label);
            if (sel < 0 && ps[i].host[0] && _wcsicmp(ps[i].host, g_ai.host) == 0)
                sel = i;
        }
        if (sel < 0) sel = n - 1;            /* 落到「自定义」 */
        SendMessageW(g_ai_preset, CB_SETCURSEL, (WPARAM)sel, 0);
        SetWindowTextW(g_ai_hint, ps[sel].hint);
    }
    SetWindowTextW(g_ai_host,  g_ai.host);
    SetWindowTextW(g_ai_path,  g_ai.path);
    SetWindowTextW(g_ai_model, g_ai.model);
    SetWindowTextW(g_ai_key,   g_ai.api_key);

    EnableWindow(g_hwnd, FALSE);
    ShowWindow(g_aidlg, SW_SHOW);
    SetFocus(g_ai_key);

    MSG msg;
    while (g_aidlg && GetMessageW(&msg, NULL, 0, 0)) {
        if (g_aidlg && msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(g_aidlg, WM_COMMAND, IDC_AI_CANCEL, 0);
            continue;
        }
        if (!g_aidlg || !IsDialogMessageW(g_aidlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return g_aidlg_ok == 1;
}

/* ── 发起分析 ── */

static BOOL ai_confirm_sending(int count)
{
    if (g_ai.consented) return TRUE;

    WCHAR msg[3072];
    sm_strfmt(msg, 3072,
        L"接下来会把 %d 条启动项发送给你配置的大模型服务：\n\n"
        L"    %s　模型 %s\n\n"
        L"每条发送的内容仅包括：名称、发布者、来源位置、命令行。\n"
        L"不会发送注册表其他内容、文件内容或任何账号信息。\n\n"
        L"示例（即实际发送的格式）：\n",
        count, g_ai.host, g_ai.model);

    int shown = 0;
    for (int r = 0; r < g_view_count && shown < 3; r++) {
        WCHAR line[SM_CMD_LEN + 256];
        sm_ai_preview_item(&g_all.items[g_view[r]], line, SM_CMD_LEN + 256);
        sm_strcat(msg, 3072, L"    ");
        sm_strcat(msg, 3072, line);
        sm_strcat(msg, 3072, L"\n");
        shown++;
    }

    sm_strcat(msg, 3072,
        g_ai.redact_paths
            ? L"\n路径中的用户名已替换为 %USERPROFILE%。\n"
            : L"\n注意：当前未开启用户名替换，路径中会包含你的用户名。\n");
    sm_strcat(msg, 3072,
        L"\n这些数据会离开本机发往上述服务商，并可能被其留存。\n确定继续吗？");

    if (MessageBoxW(g_hwnd, msg, L"确认发送内容",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
        return FALSE;

    g_ai.consented = TRUE;
    sm_ai_save_config();
    return TRUE;
}

static void do_ai_analyze(void)
{
    if (g_ai_running) {
        MessageBoxW(g_hwnd, L"正在分析中，请等待本轮结束。", L"AI 分析",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (g_scanning) {
        MessageBoxW(g_hwnd, L"正在扫描启动项，请稍候再试。", L"AI 分析",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }

    if (!g_ai.configured) {
        if (MessageBoxW(g_hwnd,
                L"还没有配置大模型服务。现在去设置吗？\n\n"
                L"内置预设：DeepSeek、通义千问、Kimi、智谱 GLM、硅基流动、"
                L"OpenAI、Claude，以及本机 Ollama。\n"
                L"也可以填任意 OpenAI 兼容接口。",
                L"AI 分析", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return;
        if (!do_ai_settings() || !g_ai.configured) return;
    }

    /* 有选中就只分析选中的，否则分析当前筛选出来的全部 */
    int  sel[MAX_SEL];
    int  n = selected_indices(sel, MAX_SEL);
    int* idx = sel;
    int* alloc = NULL;

    if (n == 0) {
        n = g_view_count;
        if (n > MAX_SEL) n = MAX_SEL;
        alloc = (int*)malloc((size_t)(n > 0 ? n : 1) * sizeof(int));
        if (!alloc) return;
        for (int i = 0; i < n; i++) alloc[i] = g_view[i];
        idx = alloc;
    }
    if (n <= 0) {
        free(alloc);
        MessageBoxW(g_hwnd, L"当前没有可分析的启动项。", L"AI 分析",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }

    if (!ai_confirm_sending(n)) { free(alloc); return; }

    /* 复制一份，避免分析途中重新扫描导致悬空指针 */
    AiJob* job = (AiJob*)calloc(1, sizeof(AiJob));
    if (!job) { free(alloc); return; }

    job->count   = n;
    job->copies  = (StartupItem*)calloc((size_t)n, sizeof(StartupItem));
    job->ptrs    = (StartupItem**)calloc((size_t)n, sizeof(StartupItem*));
    job->results = (AiResult*)calloc((size_t)n, sizeof(AiResult));
    job->keys    = (WCHAR(*)[512])calloc((size_t)n, sizeof(*job->keys));
    if (!job->copies || !job->ptrs || !job->results || !job->keys) {
        ai_job_free(job);
        free(alloc);
        return;
    }
    for (int i = 0; i < n; i++) {
        job->copies[i] = g_all.items[idx[i]];
        job->ptrs[i]   = &job->copies[i];
        ai_key_of(&job->copies[i], job->keys[i], 512);
    }
    free(alloc);

    InterlockedExchange(&g_ai_cancel, 0);
    g_ai_running = TRUE;
    sm_strfmt(g_status_text, 256, L"AI 分析中…　0 / %d", n);
    InvalidateRect(g_hwnd, NULL, FALSE);

    HANDLE h = CreateThread(NULL, 0, ai_thread, job, 0, NULL);
    if (h) {
        CloseHandle(h);
    } else {
        g_ai_running = FALSE;
        ai_job_free(job);
        MessageBoxW(g_hwnd, L"无法创建分析线程。", L"AI 分析", MB_OK | MB_ICONERROR);
    }
}

/* ── 命令分发 ─────────────────────────────────────────────────── */

static void dispatch(int id)
{
    /* 下面这些操作都可能弹出模态框，期间必须冻结 g_all 的替换 */
    switch (id) {
    case ID_ENABLE:
    case ID_DISABLE:
    case ID_DELETE:
    case ID_ADD:
    case ID_REVEAL:
    case ID_AI:
    case ID_AI_SETUP:
        op_enter();
        switch (id) {
        case ID_ENABLE:  do_toggle(TRUE);  break;
        case ID_DISABLE: do_toggle(FALSE); break;
        case ID_DELETE:  do_delete();      break;
        case ID_ADD:     do_add();         break;
        case ID_REVEAL:   do_reveal();      break;
        case ID_AI:       do_ai_analyze();  break;
        case ID_AI_SETUP: do_ai_settings(); break;
        }
        op_leave();
        return;

    case ID_REFRESH: start_scan(); return;
    case ID_COPY:    do_copy();    return;
    case ID_HIDESYS:
        g_hide_sys = !g_hide_sys;
        refresh_view_to_top();
        return;
    }
}

/* ── 布局 ─────────────────────────────────────────────────────── */

static void layout(HWND hWnd)
{
    RECT rc;
    GetClientRect(hWnd, &rc);
    int width = rc.right;

    HDC hdc = GetDC(hWnd);
    int pad = DP(L_PAD);

    /* 搜索框：顶栏右侧 */
    int search_w = DP(260), search_h = DP(28);
    g_rc_search.right  = width - pad;
    g_rc_search.left   = g_rc_search.right - search_w;
    g_rc_search.top    = (DP(L_HEADER_H) - search_h) / 2;
    g_rc_search.bottom = g_rc_search.top + search_h;
    if (g_search) {
        int inner = DP(26);
        MoveWindow(g_search,
                   g_rc_search.left + inner,
                   g_rc_search.top + DP(4),
                   search_w - inner - DP(10),
                   search_h - DP(8), TRUE);
    }

    /* 标签行 */
    int tab_y = DP(L_HEADER_H) + (DP(L_TABS_H) - DP(L_TAB_H)) / 2;
    int tx = pad;
    for (int i = 0; i < TAB_COUNT; i++) {
        WCHAR label[64];
        sm_strfmt(label, 64, L"%s %d", g_tabs[i].text, g_tabs[i].count);
        int w = text_width(hdc, label, g_font) + DP(26);
        g_tabs[i].rc.left   = tx;
        g_tabs[i].rc.top    = tab_y;
        g_tabs[i].rc.right  = tx + w;
        g_tabs[i].rc.bottom = tab_y + DP(L_TAB_H);
        tx += w + DP(6);
    }

    /* 工具栏 */
    int bar_y = DP(L_HEADER_H) + DP(L_TABS_H);
    int by = bar_y + (DP(L_TOOLBAR_H) - DP(L_BTN_H)) / 2;
    int bx = pad;
    for (int i = 0; i < BTN_COUNT; i++) {
        int w = text_width(hdc, g_btns[i].text, g_font) + DP(24);
        if (g_has_icons) w += DP(20);
        g_btns[i].rc.left   = bx;
        g_btns[i].rc.top    = by;
        g_btns[i].rc.right  = bx + w;
        g_btns[i].rc.bottom = by + DP(L_BTN_H);
        bx += w + DP(4);
    }

    /* 「隐藏系统项」开关，靠右 */
    {
        const WCHAR* label = L"隐藏 Windows 系统项";
        int w = text_width(hdc, label, g_font) + DP(30);
        g_rc_hidesys.right  = width - pad;
        g_rc_hidesys.left   = g_rc_hidesys.right - w;
        g_rc_hidesys.top    = by;
        g_rc_hidesys.bottom = by + DP(L_BTN_H);
    }

    ReleaseDC(hWnd, hdc);

    /* 列表 */
    int list_top = bar_y + DP(L_TOOLBAR_H);
    int list_h   = rc.bottom - list_top - DP(L_STATUS_H);
    if (list_h < DP(60)) list_h = DP(60);
    if (g_list)
        MoveWindow(g_list, 0, list_top, width, list_h, TRUE);

    /* 列宽：命令列吸收剩余宽度 */
    if (g_list) {
        int w_name = DP(240), w_state = DP(80), w_pub = DP(150);
        int w_src = DP(170), w_ai = DP(110);
        int w_cmd = width - w_name - w_state - w_pub - w_src - w_ai - DP(24);
        if (w_cmd < DP(120)) w_cmd = DP(120);
        ListView_SetColumnWidth(g_list, 0, w_name);
        ListView_SetColumnWidth(g_list, 1, w_state);
        ListView_SetColumnWidth(g_list, 2, w_cmd);
        ListView_SetColumnWidth(g_list, 3, w_pub);
        ListView_SetColumnWidth(g_list, 4, w_src);
        ListView_SetColumnWidth(g_list, 5, w_ai);
    }
}

/* ── 绘制 ─────────────────────────────────────────────────────── */

static void draw_toggle(HDC hdc, const RECT* rc, BOOL on, BOOL hot, const WCHAR* label)
{
    RECT box = *rc;
    if (hot) fill_round(hdc, &box, DP(6), g_theme.btn_hot);

    int size = DP(15);
    RECT chk;
    chk.left   = box.left + DP(9);
    chk.top    = box.top + ((box.bottom - box.top) - size) / 2;
    chk.right  = chk.left + size;
    chk.bottom = chk.top + size;

    if (on) {
        fill_round(hdc, &chk, DP(3), g_theme.accent);
        if (g_has_icons)
            draw_text(hdc, L"\xE73E", chk, g_font_icon, g_theme.accent_text,
                      DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOCLIP);
    } else {
        fill_round(hdc, &chk, DP(3), g_theme.border);
        RECT inner = chk;
        InflateRect(&inner, -DP(1), -DP(1));
        fill_round(hdc, &inner, DP(2), g_theme.bg);
    }

    RECT tr = box;
    tr.left = chk.right + DP(7);
    draw_text(hdc, label, tr, g_font, g_theme.text,
              DT_SINGLELINE | DT_VCENTER | DT_LEFT);
}

static void paint(HWND hWnd)
{
    PAINTSTRUCT ps;
    HDC screen = BeginPaint(hWnd, &ps);

    RECT rc;
    GetClientRect(hWnd, &rc);

    /* 只重画失效的那一块：后台位图按 rcPaint 的大小分配，再把视口原点平移
     * 到 rcPaint 左上角，这样下面所有绘制代码仍然可以用客户区坐标书写，
     * 超出范围的部分由 GDI 自动裁掉。 */
    int bw = ps.rcPaint.right  - ps.rcPaint.left;
    int bh = ps.rcPaint.bottom - ps.rcPaint.top;
    if (bw <= 0 || bh <= 0) { EndPaint(hWnd, &ps); return; }

    HDC     hdc = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, bw, bh);
    if (!hdc || !bmp) {
        if (bmp) DeleteObject(bmp);
        if (hdc) DeleteDC(hdc);
        EndPaint(hWnd, &ps);
        return;
    }
    HBITMAP old = (HBITMAP)SelectObject(hdc, bmp);
    SetViewportOrgEx(hdc, -ps.rcPaint.left, -ps.rcPaint.top, NULL);

    int pad = DP(L_PAD);

    /* ── 顶栏 ── */
    RECT header = { 0, 0, rc.right, DP(L_HEADER_H) };
    fill_rect(hdc, &header, g_theme.surface);

    int tx = pad;
    if (g_has_icons) {
        RECT ir = { tx, 0, tx + DP(24), DP(L_HEADER_H) };
        draw_text(hdc, L"\xE7E8", ir, g_font_icon, g_theme.accent,
                  DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOCLIP);
        tx += DP(28);
    }
    {
        RECT tr = { tx, 0, rc.right, DP(L_HEADER_H) };
        draw_text(hdc, APP_TITLE, tr, g_font_title, g_theme.text,
                  DT_SINGLELINE | DT_VCENTER | DT_LEFT);
    }

    /* 搜索框 */
    fill_round(hdc, &g_rc_search, DP(6), g_theme.bg);
    {
        RECT br = g_rc_search;
        HRGN outer = CreateRoundRectRgn(br.left, br.top, br.right + 1, br.bottom + 1,
                                        DP(12), DP(12));
        HBRUSH pen = CreateSolidBrush(g_theme.border);
        FrameRgn(hdc, outer, pen, DP(1), DP(1));
        DeleteObject(pen);
        DeleteObject(outer);

        if (g_has_icons) {
            RECT sr = { br.left + DP(8), br.top, br.left + DP(24), br.bottom };
            draw_text(hdc, L"\xE721", sr, g_font_icon, g_theme.subtext,
                      DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOCLIP);
        }
    }

    /* ── 标签行 ── */
    RECT tabs_rc = { 0, DP(L_HEADER_H), rc.right, DP(L_HEADER_H) + DP(L_TABS_H) };
    fill_rect(hdc, &tabs_rc, g_theme.surface);

    for (int i = 0; i < TAB_COUNT; i++) {
        BOOL active = (g_tabs[i].cat == g_tab);
        if (active)
            fill_round(hdc, &g_tabs[i].rc, DP(14), g_theme.accent);
        else if (i == g_hot_tab)
            fill_round(hdc, &g_tabs[i].rc, DP(14), g_theme.btn_hot);

        WCHAR label[64];
        sm_strfmt(label, 64, L"%s %d", g_tabs[i].text, g_tabs[i].count);
        draw_text(hdc, label, g_tabs[i].rc, active ? g_font_bold : g_font,
                  active ? g_theme.accent_text : g_theme.subtext,
                  DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    }

    /* ── 工具栏 ── */
    int bar_y = DP(L_HEADER_H) + DP(L_TABS_H);
    RECT bar = { 0, bar_y, rc.right, bar_y + DP(L_TOOLBAR_H) };
    fill_rect(hdc, &bar, g_theme.bg);

    for (int i = 0; i < BTN_COUNT; i++) {
        RECT br = g_btns[i].rc;
        if (i == g_down_btn)     fill_round(hdc, &br, DP(6), g_theme.btn_down);
        else if (i == g_hot_btn) fill_round(hdc, &br, DP(6), g_theme.btn_hot);

        COLORREF fg = g_btns[i].danger ? g_theme.danger : g_theme.text;

        int text_left = br.left + DP(12);
        if (g_has_icons) {
            RECT gr = { br.left + DP(11), br.top, br.left + DP(29), br.bottom };
            draw_text(hdc, g_btns[i].glyph, gr, g_font_icon,
                      g_btns[i].danger ? g_theme.danger : g_theme.accent,
                      DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOCLIP);
            text_left = br.left + DP(32);
        }
        RECT tr = { text_left, br.top, br.right - DP(8), br.bottom };
        draw_text(hdc, g_btns[i].text, tr, g_font, fg,
                  DT_SINGLELINE | DT_VCENTER | DT_LEFT);
    }

    draw_toggle(hdc, &g_rc_hidesys, g_hide_sys, g_hot_btn == -2,
                L"隐藏 Windows 系统项");

    /* 工具栏与列表之间的分隔线 */
    RECT sep = { 0, bar.bottom - DP(1), rc.right, bar.bottom };
    fill_rect(hdc, &sep, g_theme.border);

    /* ── 状态栏 ── */
    RECT status = { 0, rc.bottom - DP(L_STATUS_H), rc.right, rc.bottom };
    fill_rect(hdc, &status, g_theme.surface);
    RECT status_line = { 0, status.top, rc.right, status.top + DP(1) };
    fill_rect(hdc, &status_line, g_theme.border);

    RECT st = status;
    st.left += pad;
    draw_text(hdc, g_status_text, st, g_font, g_theme.subtext,
              DT_SINGLELINE | DT_VCENTER | DT_LEFT);

    {
        const WCHAR* right = sm_is_admin() ? L"管理员权限" : L"⚠ 非管理员，部分项不可修改";
        RECT rr = status;
        rr.right -= pad;
        draw_text(hdc, right, rr, g_font,
                  sm_is_admin() ? g_theme.subtext : g_theme.danger,
                  DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    }

    /* 取回原点，再把后台位图整块贴到失效区域 */
    SetViewportOrgEx(hdc, 0, 0, NULL);
    BitBlt(screen, ps.rcPaint.left, ps.rcPaint.top, bw, bh, hdc, 0, 0, SRCCOPY);

    SelectObject(hdc, old);
    DeleteObject(bmp);
    DeleteDC(hdc);
    EndPaint(hWnd, &ps);
}

/* ── ListView 自绘 ────────────────────────────────────────────── */

/* 列表刚重建时，最上面几行的子项矩形有可能还没算好，LVM_GETSUBITEMRECT
 * 会返回失败。此时不能放弃绘制（那样徽章就空了），改用整行矩形按列宽
 * 累加推算出该列的位置。 */
static BOOL subitem_rect(int row, int sub, RECT* out)
{
    RECT r;
    r.left = LVIR_BOUNDS;
    r.top  = sub;
    if (SendMessageW(g_list, LVM_GETSUBITEMRECT, row, (LPARAM)&r)
        && r.right > r.left) {
        *out = r;
        return TRUE;
    }

    RECT item;
    item.left = LVIR_BOUNDS;
    if (!SendMessageW(g_list, LVM_GETITEMRECT, row, (LPARAM)&item))
        return FALSE;

    int x = item.left;
    for (int c = 0; c < sub; c++)
        x += (int)SendMessageW(g_list, LVM_GETCOLUMNWIDTH, (WPARAM)c, 0);
    int w = (int)SendMessageW(g_list, LVM_GETCOLUMNWIDTH, (WPARAM)sub, 0);
    if (w <= 0) return FALSE;

    out->left   = x;
    out->right  = x + w;
    out->top    = item.top;
    out->bottom = item.bottom;
    return TRUE;
}

static LRESULT on_customdraw(NMLVCUSTOMDRAW* cd)
{
    switch (cd->nmcd.dwDrawStage) {

    case CDDS_PREPAINT:
        return CDRF_NOTIFYITEMDRAW;

    case CDDS_ITEMPREPAINT: {
        int row = (int)cd->nmcd.dwItemSpec;
        UINT state = ListView_GetItemState(g_list, row, LVIS_SELECTED);

        COLORREF bg = (row & 1) ? g_theme.row_alt : g_theme.bg;
        if (state & LVIS_SELECTED) bg = g_theme.row_sel;

        fill_rect(cd->nmcd.hdc, &cd->nmcd.rc, bg);

        /* 底部一条细分隔线，五列横向对齐时眼睛好跟 */
        if (!(state & LVIS_SELECTED)) {
            RECT line = cd->nmcd.rc;
            line.top = line.bottom - 1;
            fill_rect(cd->nmcd.hdc, &line, g_theme.row_line);
        }

        cd->clrTextBk = bg;
        cd->clrText   = g_theme.text;

        int i = (int)cd->nmcd.lItemlParam;
        if (i >= 0 && i < g_all.count && !g_all.items[i].enabled)
            cd->clrText = g_theme.text_dim;

        return CDRF_NOTIFYSUBITEMDRAW;
    }

    case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
        int row = (int)cd->nmcd.dwItemSpec;
        int i   = (int)cd->nmcd.lItemlParam;
        if (i < 0 || i >= g_all.count) return CDRF_DODEFAULT;
        StartupItem* it = &g_all.items[i];

        UINT state = ListView_GetItemState(g_list, row, LVIS_SELECTED);
        COLORREF bg = (row & 1) ? g_theme.row_alt : g_theme.bg;
        if (state & LVIS_SELECTED) bg = g_theme.row_sel;

        /* 状态列画成胶囊徽章 */
        if (cd->iSubItem == 1) {
            RECT cell;
            if (!subitem_rect(row, 1, &cell))
                return CDRF_DODEFAULT;

            fill_rect(cd->nmcd.hdc, &cell, bg);

            const WCHAR* label = it->enabled ? L"已启用" : L"已禁用";
            HDC hdc = cd->nmcd.hdc;
            int tw = text_width(hdc, label, g_font_small);

            RECT pill;
            int pw = tw + DP(16), ph = DP(19);
            pill.left   = cell.left + ((cell.right - cell.left) - pw) / 2;
            pill.top    = cell.top + ((cell.bottom - cell.top) - ph) / 2;
            pill.right  = pill.left + pw;
            pill.bottom = pill.top + ph;

            fill_round(hdc, &pill, ph / 2,
                       it->enabled ? g_theme.pill_on_bg : g_theme.pill_off_bg);
            draw_text(hdc, label, pill, g_font_small,
                      it->enabled ? g_theme.pill_on_fg : g_theme.pill_off_fg,
                      DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOCLIP);
            return CDRF_SKIPDEFAULT;
        }

        /* AI 建议列：同样画成胶囊徽章 */
        /* AI 建议列：文本已经在 list_fill 里写好，这里只按结论上色。
         * 之前这里是自绘胶囊，但自绘分支在列表重建后有一部分行不会
         * 被调用，单元格就空着；走常规文本渲染跟发布者/来源两列一样
         * 稳定。 */
        if (cd->iSubItem == 5) {
            cd->clrTextBk = bg;
            switch (it->ai.verdict) {
            case AI_SAFE:    cd->clrText = g_theme.pill_on_fg;   break;
            case AI_KEEP:    cd->clrText = g_theme.pill_info_fg; break;
            case AI_CAUTION: cd->clrText = g_theme.pill_warn_fg; break;
            case AI_FAILED:  cd->clrText = g_theme.danger;       break;
            default:         cd->clrText = g_theme.subtext;      break;
            }
            return CDRF_NEWFONT;
        }

        cd->clrTextBk = bg;
        /* 发布者/来源是次要信息，用 subtext 弱化——但仍保持 ~9:1 对比度，
         * 层次感靠色阶差异体现，不靠把字调淡到看不清 */
        if (cd->iSubItem == 3 || cd->iSubItem == 4)
            cd->clrText = it->enabled ? g_theme.subtext : g_theme.text_dim;
        else
            cd->clrText = it->enabled ? g_theme.text : g_theme.text_dim;
        return CDRF_NEWFONT;
    }
    }
    return CDRF_DODEFAULT;
}

/* ── 表头自绘 ─────────────────────────────────────────────────── */

/* 表头的 NM_CUSTOMDRAW 是发给 ListView 的（不是发给主窗口），所以要在
 * ListView 上挂子类化把它截下来。系统自带的 DarkMode_ItemsView 表头字色
 * 偏灰，和正文放一起会显得糊，这里全部自己画。 */
static LRESULT header_customdraw(HWND header, NMCUSTOMDRAW* cd)
{
    switch (cd->dwDrawStage) {

    case CDDS_PREPAINT: {
        /* 先铺满整条表头，包括最后一列右边那块空白。
         * PREPAINT 阶段 cd->rc 在部分系统上是空的，所以直接取控件客户区。 */
        RECT all;
        if (!GetClientRect(header, &all)) all = cd->rc;
        fill_rect(cd->hdc, &all, g_theme.header_bg);

        RECT bottom = all;
        bottom.top = bottom.bottom - 1;
        fill_rect(cd->hdc, &bottom, g_theme.border);
        return CDRF_NOTIFYITEMDRAW;
    }

    case CDDS_ITEMPREPAINT: {
        int col = (int)cd->dwItemSpec;

        RECT r = cd->rc;
        fill_rect(cd->hdc, &r, (cd->uItemState & CDIS_SELECTED)
                               ? g_theme.btn_down : g_theme.header_bg);

        /* 右侧一条竖分隔线 */
        RECT sep = r;
        sep.left = sep.right - 1;
        fill_rect(cd->hdc, &sep, g_theme.border);

        /* 底边线，和列表内容分开 */
        RECT bottom = r;
        bottom.top = bottom.bottom - 1;
        fill_rect(cd->hdc, &bottom, g_theme.border);

        WCHAR text[128] = {0};
        HDITEMW hi = {0};
        hi.mask       = HDI_TEXT | HDI_FORMAT;
        hi.pszText    = text;
        hi.cchTextMax = 128;
        SendMessageW(header, HDM_GETITEMW, col, (LPARAM)&hi);

        RECT tr = r;
        tr.left  += DP(9);
        tr.right -= DP(9);

        UINT align = DT_LEFT;
        if (hi.fmt & HDF_CENTER)     align = DT_CENTER;
        else if (hi.fmt & HDF_RIGHT) align = DT_RIGHT;

        draw_text(cd->hdc, text, tr, g_font_bold, g_theme.header_text,
                  DT_SINGLELINE | DT_VCENTER | align | DT_END_ELLIPSIS);

        /* 排序箭头 */
        if (col == g_sort_col && g_has_icons) {
            RECT ar = r;
            ar.right -= DP(4);
            ar.left   = ar.right - DP(16);
            draw_text(cd->hdc, g_sort_asc ? L"\xE70E" : L"\xE70D", ar,
                      g_font_icon, g_theme.accent,
                      DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOCLIP);
        }
        return CDRF_SKIPDEFAULT;
    }
    }
    return CDRF_DODEFAULT;
}

static LRESULT CALLBACK ListSubclass(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp,
                                     UINT_PTR id, DWORD_PTR ref)
{
    (void)id; (void)ref;

    if (msg == WM_NOTIFY) {
        NMHDR* nh = (NMHDR*)lp;
        if (nh->code == NM_CUSTOMDRAW && nh->hwndFrom == ListView_GetHeader(hWnd))
            return header_customdraw(nh->hwndFrom, (NMCUSTOMDRAW*)lp);
    }
    if (msg == WM_NCDESTROY)
        RemoveWindowSubclass(hWnd, ListSubclass, 1);

    return DefSubclassProc(hWnd, msg, wp, lp);
}

/* ── 列表列与排序标记 ─────────────────────────────────────────── */

/* 排序箭头由 header_customdraw 自己画，这里只需要让表头重绘 */
static void update_sort_arrow(void)
{
    HWND hdr = ListView_GetHeader(g_list);
    if (hdr) InvalidateRect(hdr, NULL, FALSE);
}

static void create_list(HWND hWnd)
{
    g_list = CreateWindowExW(0, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SHOWSELALWAYS,
        0, 0, 10, 10, hWnd, (HMENU)(INT_PTR)IDC_LISTVIEW, g_inst, NULL);
    if (!g_list) return;

    ListView_SetExtendedListViewStyle(g_list,
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER |
        LVS_EX_INFOTIP | LVS_EX_HEADERDRAGDROP | LVS_EX_LABELTIP);

    SendMessageW(g_list, WM_SETFONT, (WPARAM)g_font, TRUE);
    ListView_SetBkColor(g_list, g_theme.bg);
    ListView_SetTextBkColor(g_list, g_theme.bg);
    ListView_SetTextColor(g_list, g_theme.text);

    theme_apply_control(g_list);
    /* 表头交给 header_customdraw 全权接管，这里只是让滚动条等跟随暗色 */
    SetWindowTheme(ListView_GetHeader(g_list),
                   g_theme.dark ? L"DarkMode_ItemsView" : L"ItemsView", NULL);
    SetWindowSubclass(g_list, ListSubclass, 1, 0);

    /* 图像列表在首次扫描结束时才挂上（见 WM_SCAN_DONE） */

    static const struct { const WCHAR* text; int width; int fmt; } cols[] = {
        { L"名称",        260, LVCFMT_LEFT   },
        { L"状态",         80, LVCFMT_CENTER },
        { L"命令 / 路径", 340, LVCFMT_LEFT   },
        { L"发布者",      150, LVCFMT_LEFT   },
        { L"来源",        180, LVCFMT_LEFT   },
        { L"AI 建议",     110, LVCFMT_CENTER },
    };
    for (int i = 0; i < 6; i++) {
        LVCOLUMNW c = {0};
        c.mask     = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        c.fmt      = cols[i].fmt;
        c.cx       = DP(cols[i].width);
        c.pszText  = (LPWSTR)cols[i].text;
        SendMessageW(g_list, LVM_INSERTCOLUMNW, i, (LPARAM)&c);
    }
    update_sort_arrow();
}

static void create_search(HWND hWnd)
{
    g_search = CreateWindowExW(0, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
        0, 0, 10, 10, hWnd, (HMENU)(INT_PTR)IDC_SEARCH, g_inst, NULL);
    if (!g_search) return;
    SendMessageW(g_search, WM_SETFONT, (WPARAM)g_font, TRUE);
    SendMessageW(g_search, EM_SETCUEBANNER, TRUE,
                 (LPARAM)L"搜索名称、路径或发布者…");
    theme_apply_control(g_search);
}

/* ── 主题重建 ─────────────────────────────────────────────────── */

static void rebuild_visuals(HWND hWnd)
{
    theme_refresh();
    fonts_create();
    icon_font_create();

    theme_apply_window(hWnd);
    if (g_search) {
        SendMessageW(g_search, WM_SETFONT, (WPARAM)g_font, TRUE);
        theme_apply_control(g_search);
    }
    if (g_list) {
        SendMessageW(g_list, WM_SETFONT, (WPARAM)g_font, TRUE);
        ListView_SetBkColor(g_list, g_theme.bg);
        ListView_SetTextBkColor(g_list, g_theme.bg);
        ListView_SetTextColor(g_list, g_theme.text);
        theme_apply_control(g_list);
        SetWindowTheme(ListView_GetHeader(g_list),
                       g_theme.dark ? L"DarkMode_ItemsView" : L"ItemsView", NULL);
    }
    layout(hWnd);
    InvalidateRect(hWnd, NULL, TRUE);
}

/* ── 右键菜单 ─────────────────────────────────────────────────── */

static void show_context_menu(int x, int y)
{
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, ID_ENABLE,  L"启用(&E)");
    AppendMenuW(menu, MF_STRING, ID_DISABLE, L"禁用(&D)");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, ID_REVEAL,  L"打开文件位置(&O)");
    AppendMenuW(menu, MF_STRING, ID_COPY,    L"复制命令行(&C)");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, ID_AI,       L"用 AI 分析所选(&A)");
    AppendMenuW(menu, MF_STRING, ID_AI_SETUP, L"AI 分析设置(&S)…");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, ID_DELETE,  L"删除(&R)");

    if (ListView_GetSelectedCount(g_list) == 0) {
        EnableMenuItem(menu, ID_ENABLE,  MF_BYCOMMAND | MF_GRAYED);
        EnableMenuItem(menu, ID_DISABLE, MF_BYCOMMAND | MF_GRAYED);
        EnableMenuItem(menu, ID_REVEAL,  MF_BYCOMMAND | MF_GRAYED);
        EnableMenuItem(menu, ID_COPY,    MF_BYCOMMAND | MF_GRAYED);
        EnableMenuItem(menu, ID_DELETE,  MF_BYCOMMAND | MF_GRAYED);
    }

    /* 键盘唤出菜单时坐标是 (-1,-1)，改用选中行的位置 */
    if (x == -1 && y == -1) {
        RECT rc;
        GetWindowRect(g_list, &rc);
        x = rc.left + DP(40);
        y = rc.top + DP(40);
    }

    int cmd = (int)TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD,
                                  x, y, 0, g_hwnd, NULL);
    DestroyMenu(menu);
    if (cmd) dispatch(cmd);
}

/* ── 鼠标命中 ─────────────────────────────────────────────────── */

/* 悬停索引 → 对应矩形。-2 是「隐藏系统项」开关，-1 表示没有 */
static const RECT* btn_hot_rect(int idx)
{
    if (idx == -2) return &g_rc_hidesys;
    if (idx >= 0 && idx < BTN_COUNT) return &g_btns[idx].rc;
    return NULL;
}

static const RECT* tab_hot_rect(int idx)
{
    if (idx >= 0 && idx < TAB_COUNT) return &g_tabs[idx].rc;
    return NULL;
}

/* 只让变化的那一小块失效，避免整条工具栏跟着重画 */
static void invalidate_part(const RECT* r)
{
    if (r && g_hwnd) InvalidateRect(g_hwnd, r, FALSE);
}

static void update_hover(int x, int y)
{
    int old_btn = g_hot_btn, old_tab = g_hot_tab;

    g_hot_btn = -1;
    for (int i = 0; i < BTN_COUNT; i++)
        if (pt_in(&g_btns[i].rc, x, y)) { g_hot_btn = i; break; }
    if (g_hot_btn == -1 && pt_in(&g_rc_hidesys, x, y))
        g_hot_btn = -2;

    g_hot_tab = -1;
    for (int i = 0; i < TAB_COUNT; i++)
        if (pt_in(&g_tabs[i].rc, x, y)) { g_hot_tab = i; break; }

    if (old_btn != g_hot_btn) {
        invalidate_part(btn_hot_rect(old_btn));
        invalidate_part(btn_hot_rect(g_hot_btn));
    }
    if (old_tab != g_hot_tab) {
        invalidate_part(tab_hot_rect(old_tab));
        invalidate_part(tab_hot_rect(g_hot_tab));
    }

    if (!g_tracking) {
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, g_hwnd, 0 };
        TrackMouseEvent(&tme);
        g_tracking = TRUE;
    }
}

/* ── 窗口过程 ─────────────────────────────────────────────────── */

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {

    case WM_CREATE:
        g_hwnd = hWnd;
        dpi_init(hWnd);
        theme_init();
        sm_ai_load_config();
        fonts_create();
        icon_font_create();
        theme_apply_window(hWnd);
        create_search(hWnd);
        create_list(hWnd);
        layout(hWnd);
        start_scan();
        return 0;

    case WM_SIZE:
        layout(hWnd);
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;

    case WM_GETMINMAXINFO: {
        /* WM_GETMINMAXINFO 会在 WM_CREATE 之前到达，那时 g_dpi 还是默认值，
         * 所以这里不能依赖窗口已经完成初始化 */
        MINMAXINFO* mmi = (MINMAXINFO*)lp;
        mmi->ptMinTrackSize.x = DP(760);
        mmi->ptMinTrackSize.y = DP(420);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;                       /* 全部由 WM_PAINT 双缓冲绘制 */

    case WM_PAINT:
        paint(hWnd);
        return 0;

    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        RECT* suggested = (RECT*)lp;
        SetWindowPos(hWnd, NULL, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        rebuild_visuals(hWnd);
        start_scan();          /* 图标尺寸随 DPI 变化，需要重新生成 */
        return 0;
    }

    case WM_SETTINGCHANGE:
        /* 系统在亮/暗主题切换时广播 ImmersiveColorSet */
        if (lp && wcscmp((const WCHAR*)lp, L"ImmersiveColorSet") == 0)
            rebuild_visuals(hWnd);
        return 0;

    case WM_MOUSEMOVE:
        update_hover(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;

    case WM_MOUSELEAVE: {
        /* 鼠标移入列表时这里也会触发，只清掉原先高亮的那一块即可，
         * 千万不要整窗失效——那正是列表闪烁的来源 */
        const RECT* pb = btn_hot_rect(g_hot_btn);
        const RECT* pt = tab_hot_rect(g_hot_tab);
        g_tracking = FALSE;
        g_hot_btn = g_hot_tab = -1;
        invalidate_part(pb);
        invalidate_part(pt);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        update_hover(x, y);
        if (g_hot_btn >= 0) {
            g_down_btn = g_hot_btn;
            SetCapture(hWnd);
            invalidate_part(btn_hot_rect(g_down_btn));
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        if (g_down_btn >= 0) {
            int pressed = g_down_btn;
            g_down_btn = -1;
            ReleaseCapture();
            invalidate_part(btn_hot_rect(pressed));
            if (pt_in(&g_btns[pressed].rc, x, y))
                dispatch(g_btns[pressed].id);
            return 0;
        }
        if (pt_in(&g_rc_hidesys, x, y)) { dispatch(ID_HIDESYS); return 0; }
        for (int i = 0; i < TAB_COUNT; i++) {
            if (pt_in(&g_tabs[i].rc, x, y)) {
                if (g_tab != g_tabs[i].cat) {
                    g_tab = g_tabs[i].cat;
                    refresh_view_to_top();
                }
                return 0;
            }
        }
        return 0;
    }

    case WM_COMMAND:
        if (LOWORD(wp) == IDC_SEARCH && HIWORD(wp) == EN_CHANGE) {
            refresh_view_to_top();
            return 0;
        }
        dispatch(LOWORD(wp));
        return 0;

    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wp;
        SetTextColor(hdc, g_theme.text);
        SetBkColor(hdc, g_theme.bg);
        static HBRUSH br = NULL;
        static COLORREF cached = 0;
        if (!br || cached != g_theme.bg) {
            if (br) DeleteObject(br);
            br = CreateSolidBrush(g_theme.bg);
            cached = g_theme.bg;
        }
        return (LRESULT)br;
    }

    case WM_NOTIFY: {
        NMHDR* nh = (NMHDR*)lp;
        if (nh->hwndFrom != g_list) break;

        if (nh->code == NM_CUSTOMDRAW)
            return on_customdraw((NMLVCUSTOMDRAW*)lp);

        if (nh->code == LVN_COLUMNCLICK) {
            NMLISTVIEW* nlv = (NMLISTVIEW*)lp;
            if (nlv->iSubItem == g_sort_col) g_sort_asc = !g_sort_asc;
            else { g_sort_col = nlv->iSubItem; g_sort_asc = TRUE; }
            update_sort_arrow();
            refresh_view_to_top();
            return 0;
        }

        if (nh->code == LVN_GETINFOTIP) {
            NMLVGETINFOTIPW* tip = (NMLVGETINFOTIPW*)lp;
            LVITEMW lvi = {0};
            lvi.mask  = LVIF_PARAM;
            lvi.iItem = tip->iItem;
            if (SendMessageW(g_list, LVM_GETITEMW, 0, (LPARAM)&lvi)) {
                int i = (int)lvi.lParam;
                if (i >= 0 && i < g_all.count) {
                    const AiResult* r = &g_all.items[i].ai;
                    if (r->verdict != AI_NONE && r->what[0]) {
                        sm_strfmt(tip->pszText, (size_t)tip->cchTextMax,
                                  L"%s\n\n是什么：%s\n\nAI 建议：%s —— %s",
                                  g_all.items[i].name, r->what,
                                  sm_ai_verdict_label(r->verdict), r->reason);
                    } else {
                        sm_strfmt(tip->pszText, (size_t)tip->cchTextMax,
                                  L"%s\n%s",
                                  g_all.items[i].name, g_all.items[i].command);
                    }
                }
            }
            return 0;
        }

        if (nh->code == NM_DBLCLK) {
            do_reveal();
            return 0;
        }
        break;
    }

    case WM_CONTEXTMENU:
        if ((HWND)wp == g_list) {
            show_context_menu(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        }
        break;

    case WM_AI_PROGRESS:
        sm_strfmt(g_status_text, 256, L"AI 分析中…　%d / %d",
                  (int)wp, (int)lp);
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;

    case WM_AI_DONE: {
        AiJob* j = (AiJob*)lp;
        g_ai_running = FALSE;
        if (!j) return 0;

        int n_safe = 0, n_keep = 0, n_caution = 0, n_other = 0;
        for (int i = 0; i < j->count; i++) {
            ai_cache_put(j->keys[i], &j->results[i]);
            switch (j->results[i].verdict) {
            case AI_SAFE:    n_safe++;    break;
            case AI_KEEP:    n_keep++;    break;
            case AI_CAUTION: n_caution++; break;
            default:         n_other++;   break;
            }
        }
        ai_rebuild_results();
        refresh_view();

        if (!j->ok) {
            sm_strcpy(g_status_text, 256, L"AI 分析失败");
            InvalidateRect(hWnd, NULL, FALSE);
            MessageBoxW(hWnd, j->err[0] ? j->err : L"分析失败。",
                        L"AI 分析", MB_OK | MB_ICONWARNING);
        } else {
            /* 结果写状态栏，不弹框——弹框会打断列表重绘 */
            sm_strfmt(g_ai_summary, 256,
                      L"AI 已分析 %d 项：可关闭 %d · 建议保留 %d · 谨慎 %d · 未知 %d"
                      L"　（悬停某行可看理由）",
                      j->count, n_safe, n_keep, n_caution, n_other);
            sm_strcpy(g_status_text, 256, g_ai_summary);
            InvalidateRect(hWnd, NULL, FALSE);
            if (j->err[0])
                MessageBoxW(hWnd, j->err, L"部分批次未完成", MB_OK | MB_ICONWARNING);
        }
        ai_job_free(j);
        /* 再排一次刷新：本次消息处理期间列表可能仍在旧的绘制周期里，
         * 等当前消息处理完再重建一遍，结论才一定会显示出来。 */
        PostMessageW(hWnd, WM_AI_REFRESH, 0, 0);
        return 0;
    }

    case WM_AI_REFRESH:
        /* 立刻重建一次，再排一个短定时器做二次强制重绘。列表在本轮
         * 消息里刚被重建，此时的重绘请求有时不会落到屏幕上；等下一个
         * 空闲时刻再 Invalidate + UpdateWindow 一次才稳定。 */
        refresh_view();
        if (g_ai_summary[0]) {          /* refresh_view 会重写状态栏 */
            sm_strcpy(g_status_text, 256, g_ai_summary);
            InvalidateRect(hWnd, NULL, FALSE);
        }
        SetTimer(hWnd, SM_TIMER_AI_PAINT, 150, NULL);
        return 0;

    case WM_TIMER:
        if (wp == SM_TIMER_AI_PAINT) {
            KillTimer(hWnd, SM_TIMER_AI_PAINT);
            if (g_list) {
                /* 单纯 Invalidate 对最上面若干行不生效（内容区被控件
                 * 认为无需重画）。上下各滚动一像素能强制它重新渲染整个
                 * 内容区，视觉上没有任何跳动。 */
                ListView_Scroll(g_list, 0, 1);
                ListView_Scroll(g_list, 0, -1);
                InvalidateRect(g_list, NULL, TRUE);
                UpdateWindow(g_list);
            }
        }
        return 0;

    case WM_SCAN_DONE: {
        ItemList* fresh = (ItemList*)lp;
        g_scanning = FALSE;

        /* 有操作正在进行（对话框的嵌套消息循环）→ 先存着，等它结束再换 */
        if (g_op_depth > 0) {
            if (g_pending_result) {
                il_free(g_pending_result);
                free(g_pending_result);
            }
            g_pending_result = fresh;
            return 0;
        }

        apply_scan_result(fresh);

        if (g_rescan_pending) {
            g_rescan_pending = FALSE;
            start_scan();
        }
        return 0;
    }

    case WM_DESTROY:
        /* 子窗口在父窗口的 WM_DESTROY 之后才销毁，先摘掉图像列表的引用 */
        if (g_list) ListView_SetImageList(g_list, NULL, LVSIL_SMALL);
        fonts_destroy();
        if (g_font_icon) { DeleteObject(g_font_icon); g_font_icon = NULL; }
        dlg_brushes_free();
        free(g_ai_cache);
        g_ai_cache = NULL;
        free(g_view);
        g_view = NULL;
        il_free(&g_all);
        if (g_pending_result) {
            il_free(g_pending_result);
            free(g_pending_result);
            g_pending_result = NULL;
        }
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hWnd, msg, wp, lp);
}

/* ── 入口 ─────────────────────────────────────────────────────── */

int sm_run_ui(HINSTANCE hInst, int nShow)
{
    g_inst = hInst;
    il_init(&g_all);

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc = {0};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = APP_CLASS;
    wc.hIcon         = LoadIconW(NULL, IDI_APPLICATION);
    wc.hIconSm       = LoadIconW(NULL, IDI_APPLICATION);
    if (!RegisterClassExW(&wc)) return 1;

    WCHAR title[256];
    sm_strfmt(title, 256, L"%s%s", APP_TITLE,
              sm_is_admin() ? L"" : L"　—　非管理员模式");

    /* WS_CLIPCHILDREN 是必须的：没有它，父窗口每次重绘都会把整块客户区
     * （含列表所在区域）盖掉，列表随后再自己画回来，就表现为鼠标划过
     * 列表时不停闪烁。 */
    HWND hWnd = CreateWindowExW(0, APP_CLASS, title,
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                CW_USEDEFAULT, CW_USEDEFAULT, 1120, 660,
                                NULL, NULL, hInst, NULL);
    if (!hWnd) return 1;

    /* 真实的 DPI 要等到 WM_CREATE 里 dpi_init() 之后才知道，
     * 所以窗口尺寸在这里按 DPI 重算一次，并在工作区内居中。 */
    {
        int want_w = DP(1120), want_h = DP(680);

        RECT work = {0};
        HMONITOR mon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {0};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) work = mi.rcWork;
        else SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);

        int avail_w = work.right - work.left;
        int avail_h = work.bottom - work.top;
        if (avail_w > 0 && want_w > avail_w - DP(40)) want_w = avail_w - DP(40);
        if (avail_h > 0 && want_h > avail_h - DP(40)) want_h = avail_h - DP(40);

        SetWindowPos(hWnd, NULL,
                     work.left + (avail_w - want_w) / 2,
                     work.top  + (avail_h - want_h) / 2,
                     want_w, want_h, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    /* SW_SHOWDEFAULT 会让 Windows 套用创建进程时 STARTUPINFO 里的位置和大小，
     * 把上面算好的居中结果覆盖掉，所以这里归一成 SW_SHOWNORMAL */
    if (nShow == SW_SHOWDEFAULT) nShow = SW_SHOWNORMAL;
    ShowWindow(hWnd, nShow);
    UpdateWindow(hWnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        /* 快捷键：F5 刷新、Ctrl+F 定位搜索框、Delete 删除、Esc 清空搜索 */
        if (msg.message == WM_KEYDOWN) {
            BOOL ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (msg.wParam == VK_F5) { dispatch(ID_REFRESH); continue; }
            if (ctrl && (msg.wParam == 'F')) { SetFocus(g_search); continue; }
            if (ctrl && (msg.wParam == 'C') && msg.hwnd == g_list) {
                dispatch(ID_COPY);
                continue;
            }
            if (msg.wParam == VK_DELETE && msg.hwnd == g_list) {
                dispatch(ID_DELETE);
                continue;
            }
            if (msg.wParam == VK_ESCAPE && msg.hwnd == g_search) {
                SetWindowTextW(g_search, L"");
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}
