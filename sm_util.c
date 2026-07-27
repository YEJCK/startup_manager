/*
 * sm_util.c — 通用工具：字符串、权限、图标、版本信息、进程执行
 */

#include "sm.h"
#include <winver.h>
#include <stdarg.h>

/* ── 动态数组 ─────────────────────────────────────────────────── */

void il_init(ItemList* l)
{
    l->items = NULL;
    l->count = 0;
    l->capacity = 0;
    l->icons = NULL;
}

void il_free(ItemList* l)
{
    free(l->items);
    l->items = NULL;
    l->count = 0;
    l->capacity = 0;
    if (l->icons) {
        ImageList_Destroy(l->icons);
        l->icons = NULL;
    }
}

StartupItem* il_add(ItemList* l)
{
    if (l->count == l->capacity) {
        int cap = l->capacity ? l->capacity * 2 : 128;
        StartupItem* p = (StartupItem*)realloc(l->items, (size_t)cap * sizeof(StartupItem));
        if (!p) return NULL;
        l->items = p;
        l->capacity = cap;
    }
    StartupItem* it = &l->items[l->count++];
    memset(it, 0, sizeof(*it));
    it->icon = -1;
    it->enabled = TRUE;
    return it;
}

/* ── 安全字符串 ───────────────────────────────────────────────── */

void sm_strcpy(WCHAR* dst, size_t cch, const WCHAR* src)
{
    if (!dst || cch == 0) return;
    if (!src) { dst[0] = L'\0'; return; }
    size_t i = 0;
    for (; i + 1 < cch && src[i]; i++)
        dst[i] = src[i];
    dst[i] = L'\0';
}

void sm_strcat(WCHAR* dst, size_t cch, const WCHAR* src)
{
    if (!dst || cch == 0 || !src) return;
    size_t len = 0;
    while (len < cch && dst[len]) len++;
    if (len >= cch) return;
    sm_strcpy(dst + len, cch - len, src);
}

void sm_strfmt(WCHAR* dst, size_t cch, const WCHAR* fmt, ...)
{
    if (!dst || cch == 0) return;
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnwprintf(dst, cch - 1, fmt, ap);
    va_end(ap);
    /* _vsnwprintf 在截断时不补 NUL */
    if (n < 0 || (size_t)n >= cch - 1)
        dst[cch - 1] = L'\0';
}

/* ── 管理员权限 ───────────────────────────────────────────────── */

BOOL sm_is_admin(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;

    BOOL admin = FALSE;
    PSID group = NULL;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &group)) {
        CheckTokenMembership(NULL, group, &admin);
        FreeSid(group);
    }
    cached = admin ? 1 : 0;
    return admin;
}

void sm_relaunch_as_admin(void)
{
    WCHAR path[MAX_PATH];
    if (!GetModuleFileNameW(NULL, path, MAX_PATH)) return;
    if ((INT_PTR)ShellExecuteW(NULL, L"runas", path, NULL, NULL, SW_SHOWNORMAL) > 32)
        PostQuitMessage(0);
}

/* ── 从命令行提取 exe 路径 ────────────────────────────────────── */

void sm_extract_exe(const WCHAR* cmd, WCHAR* out, size_t cch)
{
    if (!out || cch == 0) return;
    out[0] = L'\0';
    if (!cmd || !cmd[0]) return;

    WCHAR raw[SM_CMD_LEN];

    /* 跳过前导空白 */
    while (*cmd == L' ' || *cmd == L'\t') cmd++;

    if (*cmd == L'"') {
        const WCHAR* end = wcschr(cmd + 1, L'"');
        if (end) {
            size_t len = (size_t)(end - cmd - 1);
            if (len >= SM_CMD_LEN) len = SM_CMD_LEN - 1;
            memcpy(raw, cmd + 1, len * sizeof(WCHAR));
            raw[len] = L'\0';
        } else {
            sm_strcpy(raw, SM_CMD_LEN, cmd + 1);
        }
    } else {
        /* 未加引号：优先在第一个空格处断开；若该路径不存在，则继续向后
         * 尝试更长的前缀，以兼容 "C:\Program Files\x\y.exe -arg" 这种写法 */
        const WCHAR* p = cmd;
        raw[0] = L'\0';
        for (;;) {
            while (*p && *p != L' ') p++;
            size_t len = (size_t)(p - cmd);
            if (len >= SM_CMD_LEN) len = SM_CMD_LEN - 1;
            memcpy(raw, cmd, len * sizeof(WCHAR));
            raw[len] = L'\0';
            if (!raw[0]) break;

            WCHAR probe[SM_CMD_LEN];
            ExpandEnvironmentStringsW(raw, probe, SM_CMD_LEN);
            if (GetFileAttributesW(probe) != INVALID_FILE_ATTRIBUTES) break;
            if (!*p) break;
            p++;                      /* 跨过这个空格再试 */
            if (!*p) break;
        }
        /* 若上面的循环把整串都吃掉了但都不存在，退回到第一个空格前 */
        if (raw[0] && GetFileAttributesW(raw) == INVALID_FILE_ATTRIBUTES) {
            const WCHAR* sp = wcschr(cmd, L' ');
            size_t len = sp ? (size_t)(sp - cmd) : wcslen(cmd);
            if (len >= SM_CMD_LEN) len = SM_CMD_LEN - 1;
            memcpy(raw, cmd, len * sizeof(WCHAR));
            raw[len] = L'\0';
        }
    }

    /* 展开 %VAR% */
    if (wcschr(raw, L'%')) {
        WCHAR expanded[SM_CMD_LEN];
        if (ExpandEnvironmentStringsW(raw, expanded, SM_CMD_LEN))
            sm_strcpy(raw, SM_CMD_LEN, expanded);
    }

    /* 去掉 rundll32 之类的尾随逗号参数不在此处理，保持原样 */
    sm_strcpy(out, cch, raw);
}

/* ── 图标列表 ─────────────────────────────────────────────────── */

#define ICON_CACHE_MAX 512
typedef struct {
    WCHAR key[SM_PATH_LEN];
    int   index;
} IconEntry;

static HIMAGELIST g_iml         = NULL;   /* 当前正在填充的图像列表 */
static IconEntry  g_icon_cache[ICON_CACHE_MAX];
static int        g_icon_count  = 0;
static int        g_iml_cx      = 16;
static int        g_iml_cy      = 24;

HIMAGELIST sm_icons_begin(void)
{
    /* 小图标尺寸本身已经随进程 DPI 缩放；再加一点上下留白撑开行距 */
    g_iml_cx = GetSystemMetrics(SM_CXSMICON);
    g_iml_cy = GetSystemMetrics(SM_CYSMICON) + MulDiv(9, g_dpi, 96);
    if (g_iml_cx <= 0) g_iml_cx = 16;
    if (g_iml_cy <= 0) g_iml_cy = 24;

    g_icon_count = 0;
    g_iml = ImageList_Create(g_iml_cx, g_iml_cy, ILC_COLOR32, 64, 128);
    return g_iml;
}

/* 把 16x16 (或 32x32) 的图标垂直居中画进一张更高的 32 位位图 */
static int iml_add_icon(HICON icon)
{
    if (!g_iml || !icon) return -1;

    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = g_iml_cx;
    bi.bmiHeader.biHeight      = -g_iml_cy;      /* 自上而下 */
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC hdc = CreateCompatibleDC(NULL);
    if (!hdc) return -1;

    void*   bits = NULL;
    HBITMAP bmp  = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp) { DeleteDC(hdc); return -1; }

    /* 全透明起手，DrawIconEx 会写入预乘 alpha，ILC_COLOR32 直接认这份数据 */
    memset(bits, 0, (size_t)g_iml_cx * g_iml_cy * 4);

    HBITMAP old = (HBITMAP)SelectObject(hdc, bmp);
    int y = (g_iml_cy - g_iml_cx) / 2;
    DrawIconEx(hdc, 0, y < 0 ? 0 : y, icon, g_iml_cx, g_iml_cx, 0, NULL, DI_NORMAL);
    SelectObject(hdc, old);

    int index = ImageList_Add(g_iml, bmp, NULL);

    DeleteObject(bmp);
    DeleteDC(hdc);
    return index;
}

int sm_icon_index(const WCHAR* path)
{
    if (!path || !path[0] || !g_iml) return -1;

    for (int i = 0; i < g_icon_count; i++)
        if (_wcsicmp(g_icon_cache[i].key, path) == 0)
            return g_icon_cache[i].index;

    SHFILEINFOW fi = {0};
    HICON icon = NULL;

    /* 文件存在 → 取真实图标（含 exe 内嵌图标） */
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
        if (SHGetFileInfoW(path, 0, &fi, sizeof(fi), SHGFI_ICON | SHGFI_SMALLICON))
            icon = fi.hIcon;
    }
    /* 否则按扩展名取通用图标，不触碰磁盘 */
    if (!icon) {
        memset(&fi, 0, sizeof(fi));
        if (SHGetFileInfoW(path, FILE_ATTRIBUTE_NORMAL, &fi, sizeof(fi),
                           SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES))
            icon = fi.hIcon;
    }
    if (!icon) return -1;

    int index = iml_add_icon(icon);
    DestroyIcon(icon);

    if (index >= 0 && g_icon_count < ICON_CACHE_MAX) {
        sm_strcpy(g_icon_cache[g_icon_count].key, SM_PATH_LEN, path);
        g_icon_cache[g_icon_count].index = index;
        g_icon_count++;
    }
    return index;
}

/* ── %SystemRoot% 判定 ────────────────────────────────────────── */

BOOL sm_is_system_path(const WCHAR* path)
{
    if (!path || !path[0]) return FALSE;
    static WCHAR winroot[MAX_PATH];
    static int   rootlen = 0;
    if (!rootlen) {
        UINT n = GetWindowsDirectoryW(winroot, MAX_PATH);
        rootlen = (int)n;
    }
    if (rootlen <= 0) return FALSE;
    return _wcsnicmp(path, winroot, (size_t)rootlen) == 0;
}

/* ── 发布者 (CompanyName) ─────────────────────────────────────── */

#define PUB_CACHE_MAX 512
typedef struct {
    WCHAR key[SM_PATH_LEN];
    WCHAR value[SM_LABEL_LEN];
} PubEntry;

static PubEntry g_pub_cache[PUB_CACHE_MAX];
static int      g_pub_count = 0;

void sm_publisher_reset_cache(void)
{
    g_pub_count = 0;
}

static BOOL pub_lookup(const WCHAR* key, WCHAR* out, size_t cch)
{
    for (int i = 0; i < g_pub_count; i++) {
        if (_wcsicmp(g_pub_cache[i].key, key) == 0) {
            sm_strcpy(out, cch, g_pub_cache[i].value);
            return TRUE;
        }
    }
    return FALSE;
}

static void pub_store(const WCHAR* key, const WCHAR* value)
{
    if (g_pub_count >= PUB_CACHE_MAX) return;
    sm_strcpy(g_pub_cache[g_pub_count].key, SM_PATH_LEN, key);
    sm_strcpy(g_pub_cache[g_pub_count].value, SM_LABEL_LEN, value);
    g_pub_count++;
}

void sm_publisher(const WCHAR* exe, WCHAR* out, size_t cch)
{
    if (!out || cch == 0) return;
    out[0] = L'\0';
    if (!exe || !exe[0]) return;
    if (pub_lookup(exe, out, cch)) return;

    DWORD dummy = 0;
    DWORD size = GetFileVersionInfoSizeW(exe, &dummy);
    if (size == 0 || size > (1u << 20)) { pub_store(exe, L""); return; }

    void* buf = malloc(size);
    if (!buf) return;

    if (GetFileVersionInfoW(exe, 0, size, buf)) {
        struct { WORD lang, cp; } *tr = NULL;
        UINT tr_len = 0;
        if (VerQueryValueW(buf, L"\\VarFileInfo\\Translation",
                           (void**)&tr, &tr_len) && tr_len >= 4) {
            WCHAR sub[128];
            sm_strfmt(sub, 128, L"\\StringFileInfo\\%04x%04x\\CompanyName",
                      tr[0].lang, tr[0].cp);
            WCHAR* val = NULL;
            UINT val_len = 0;
            if (VerQueryValueW(buf, sub, (void**)&val, &val_len) && val && val_len)
                sm_strcpy(out, cch, val);
        }
    }
    free(buf);
    pub_store(exe, out);
}

/* ── 隐藏窗口执行命令 ─────────────────────────────────────────── */

int sm_run_hidden(const WCHAR* cmdline, DWORD timeout_ms)
{
    WCHAR buf[2048];
    sm_strcpy(buf, 2048, cmdline);   /* CreateProcessW 会修改该缓冲区 */

    STARTUPINFOW si = {0};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi = {0};
    if (!CreateProcessW(NULL, buf, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        return -1;

    DWORD code = (DWORD)-1;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0)
        GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}
