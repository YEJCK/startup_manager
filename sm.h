/*
 * sm.h — 开机自启管理器 共享声明
 *
 * 纯 C + Win32 API，无第三方依赖。
 */

#ifndef SM_H
#define SM_H

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commdlg.h>
#include <windowsx.h>
#include <winsvc.h>
#include <uxtheme.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── 尺寸常量 ─────────────────────────────────────────────────── */

#define APP_TITLE       L"开机自启管理器"
#define APP_CLASS       L"StartupManagerWnd"

#define SM_NAME_LEN     256
#define SM_CMD_LEN      1024
#define SM_PATH_LEN     512
#define SM_LABEL_LEN    96

/* ── 启动项类别 ───────────────────────────────────────────────── */

typedef enum {
    CAT_ALL = -1,
    CAT_REG = 0,      /* 注册表 Run / RunOnce / Policies …  */
    CAT_FOLDER,       /* 启动文件夹                          */
    CAT_TASK,         /* 计划任务                            */
    CAT_SERVICE,      /* 自动启动的 Windows 服务             */
    CAT_WINLOGON,     /* Winlogon Userinit / Shell           */
    CAT_COUNT
} Category;

/* ── AI 结论 ──────────────────────────────────────────────────── */

/* 模型给出的处置建议 */
typedef enum {
    AI_NONE = 0,      /* 尚未分析          */
    AI_SAFE,          /* 可以关闭          */
    AI_KEEP,          /* 建议保留          */
    AI_CAUTION,       /* 谨慎，需要自己判断 */
    AI_UNKNOWN,       /* 模型也认不出来    */
    AI_FAILED         /* 该条分析失败      */
} AiVerdict;

#define SM_AI_REASON_LEN 512

typedef struct {
    AiVerdict verdict;
    WCHAR     what[SM_AI_REASON_LEN];    /* 这个程序是做什么的 */
    WCHAR     reason[SM_AI_REASON_LEN];  /* 为什么给出这个结论 */
} AiResult;

/* ── 单条启动项 ───────────────────────────────────────────────── */

typedef struct {
    WCHAR    name[SM_NAME_LEN];      /* 显示名称                     */
    WCHAR    command[SM_CMD_LEN];    /* 命令行 / 目标路径            */
    WCHAR    publisher[SM_LABEL_LEN];/* 发布者 (来自版本信息)        */
    WCHAR    source[SM_LABEL_LEN];   /* 来源描述，用于「来源」列     */
    Category cat;
    BOOL     enabled;
    BOOL     is_system;              /* Windows 自带项，可被过滤隐藏 */
    int      icon;                   /* 系统图像列表索引             */

    /* 注册表类 —— key_path / approved_path 指向静态字符串 */
    HKEY         hive;
    const WCHAR* key_path;
    const WCHAR* approved_path;
    DWORD        access;             /* KEY_WOW64_xxKEY              */
    DWORD        approved_access;
    WCHAR        value_name[SM_NAME_LEN];

    /* 启动文件夹类 */
    WCHAR file_path[SM_PATH_LEN];

    /* 计划任务类：完整路径，如 \Microsoft\Windows\Defrag\ScheduledDefrag */
    WCHAR task_path[SM_PATH_LEN];

    /* 服务类 */
    WCHAR svc_name[SM_NAME_LEN];
    DWORD svc_start_type;

    /* AI 结论直接存在条目里，避免并行数组的下标对应问题 */
    AiResult ai;
} StartupItem;

/* ── 扫描结果集 ───────────────────────────────────────────────── */

typedef struct {
    StartupItem* items;
    int          count;
    int          capacity;
    HIMAGELIST   icons;      /* 本次扫描专用的图标列表，随结果一起交给界面 */
} ItemList;

void  il_init(ItemList* l);
void  il_free(ItemList* l);
/* 追加一条并返回指针；容量不足时自动扩容，失败返回 NULL */
StartupItem* il_add(ItemList* l);

/* ── 主题 / 配色 ──────────────────────────────────────────────── */

typedef struct {
    BOOL     dark;
    COLORREF bg;          /* 窗口底色           */
    COLORREF surface;     /* 工具栏 / 状态栏底色 */
    COLORREF border;
    COLORREF text;        /* 主要文字，对比度 >= 12:1 */
    COLORREF subtext;     /* 次要文字（发布者/来源），>= 8:1 */
    COLORREF text_dim;    /* 已禁用项的文字，>= 6:1  */
    COLORREF accent;
    COLORREF accent_text;
    COLORREF header_bg;   /* 列表表头 */
    COLORREF header_text;
    COLORREF row_alt;     /* 隔行底色           */
    COLORREF row_sel;
    COLORREF row_hot;
    COLORREF row_line;    /* 行分隔线，便于横向对齐五列 */
    COLORREF pill_on_bg,   pill_on_fg;
    COLORREF pill_off_bg,  pill_off_fg;
    COLORREF pill_warn_bg, pill_warn_fg;   /* AI「谨慎」 */
    COLORREF pill_info_bg, pill_info_fg;   /* AI「建议保留」 */
    COLORREF btn_hot;
    COLORREF btn_down;
    COLORREF danger;
} Theme;

extern Theme g_theme;

void theme_init(void);
void theme_refresh(void);              /* 重新读取系统亮/暗设置       */
BOOL theme_system_is_dark(void);
void theme_apply_window(HWND hWnd);    /* 标题栏暗色 + 圆角           */
void theme_apply_control(HWND hCtl);   /* 子控件暗色主题              */

/* ── DPI ──────────────────────────────────────────────────────── */

extern int g_dpi;
void dpi_init(HWND hWnd);
#define DP(x) MulDiv((x), g_dpi, 96)   /* 96dpi 设计值 → 实际像素     */

/* ── 字体 ─────────────────────────────────────────────────────── */

extern HFONT g_font;        /* 正文     */
extern HFONT g_font_bold;   /* 强调     */
extern HFONT g_font_small;  /* 徽章/状态 */
extern HFONT g_font_title;  /* 标题     */

void fonts_create(void);
void fonts_destroy(void);

/* ── 工具函数 (sm_util.c) ─────────────────────────────────────── */

BOOL  sm_is_admin(void);
void  sm_relaunch_as_admin(void);

/* 始终以 NUL 结尾的复制 */
void  sm_strcpy(WCHAR* dst, size_t dst_cch, const WCHAR* src);
void  sm_strcat(WCHAR* dst, size_t dst_cch, const WCHAR* src);
void  sm_strfmt(WCHAR* dst, size_t dst_cch, const WCHAR* fmt, ...);

/* 从命令行取出可执行文件路径，并展开环境变量 */
void  sm_extract_exe(const WCHAR* cmd, WCHAR* out, size_t out_cch);
/* 取文件版本信息里的 CompanyName，带路径缓存 */
void  sm_publisher(const WCHAR* exe_path, WCHAR* out, size_t out_cch);
void  sm_publisher_reset_cache(void);
/* 图标：每次扫描新建一份图像列表，扫描结束后连同结果一起交给界面，
 * 旧的那份由界面负责销毁——这样既没有跨线程竞争，也不会累积泄漏。
 * 图像高度比图标本身高，用来撑开列表行距。 */
HIMAGELIST sm_icons_begin(void);          /* 新建并设为当前，返回句柄 */
int        sm_icon_index(const WCHAR* path);  /* 加入当前列表，返回索引 */
/* 路径是否位于 %SystemRoot% 之下 */
BOOL  sm_is_system_path(const WCHAR* path);

/* 同步执行命令行，返回退出码；失败返回 -1 */
int   sm_run_hidden(const WCHAR* cmdline, DWORD timeout_ms);

/* ── 扫描 (sm_scan.c) ─────────────────────────────────────────── */

void  sm_scan_all(ItemList* out);

/* ── 操作 (sm_action.c) ───────────────────────────────────────── */

/* 返回 TRUE 表示成功；失败时把原因写入 err */
BOOL  sm_set_enabled(StartupItem* it, BOOL enable, WCHAR* err, size_t err_cch);
BOOL  sm_delete(StartupItem* it, WCHAR* err, size_t err_cch);
BOOL  sm_add_run_entry(const WCHAR* name, const WCHAR* cmd, BOOL all_users,
                       WCHAR* err, size_t err_cch);
BOOL  sm_needs_admin(const StartupItem* it);
void  sm_reveal(const StartupItem* it, HWND owner);

/* ── AI 分析 (sm_ai.c) ────────────────────────────────────────── */

/* 接口协议。绝大多数第三方大模型（DeepSeek、通义、Kimi、智谱、
 * 硅基流动、Ollama、vLLM…）都提供 OpenAI 兼容接口，所以两种协议
 * 就足以覆盖常见服务商。 */
typedef enum {
    AI_PROV_OPENAI = 0,    /* POST /v1/chat/completions, Authorization: Bearer */
    AI_PROV_ANTHROPIC = 1  /* POST /v1/messages,          x-api-key            */
} AiProvider;

/* 配置。api_key 在注册表里用 DPAPI 加密存放，只有当前用户能解开。 */
#define SM_AI_KEY_LEN   256
#define SM_AI_MODEL_LEN 96
#define SM_AI_HOST_LEN  128
#define SM_AI_PATH_LEN  128

typedef struct {
    BOOL       configured;             /* 已填过密钥（本地模型可留空） */
    BOOL       consented;              /* 用户已确认发送内容           */
    BOOL       redact_paths;           /* 把用户名替换成 %USERPROFILE% */
    AiProvider provider;
    WCHAR      api_key[SM_AI_KEY_LEN];
    WCHAR      model[SM_AI_MODEL_LEN];
    WCHAR      host[SM_AI_HOST_LEN];   /* 例如 api.deepseek.com        */
    WCHAR      path[SM_AI_PATH_LEN];   /* 例如 /v1/chat/completions    */
    int        port;                   /* 443；本地模型常用 11434      */
    BOOL       use_tls;                /* 本地回环可关掉               */
} AiConfig;

/* 常见服务商预设，供设置界面下拉选择 */
typedef struct {
    const WCHAR* label;
    AiProvider   provider;
    const WCHAR* host;
    const WCHAR* path;
    int          port;
    BOOL         use_tls;
    const WCHAR* model;
    const WCHAR* hint;     /* 去哪儿拿密钥 */
} AiPreset;

const AiPreset* sm_ai_presets(int* count);

extern AiConfig g_ai;

void  sm_ai_load_config(void);
BOOL  sm_ai_save_config(void);

/* 把一条启动项脱敏成将要发送的文本，供「发送内容预览」使用 */
void  sm_ai_preview_item(const StartupItem* it, WCHAR* out, size_t cch);

/* 分析一批启动项。results 由调用方分配，长度与 count 相同。
 * progress 回调用于更新界面（可为 NULL），返回 FALSE 表示请求取消。
 * 失败时把原因写入 err。 */
typedef BOOL (*AiProgressFn)(int done, int total, void* ctx);

BOOL  sm_ai_analyze(const StartupItem* const* items, int count,
                    AiResult* results,
                    AiProgressFn progress, void* ctx,
                    WCHAR* err, size_t err_cch);

const WCHAR* sm_ai_verdict_label(AiVerdict v);

/* ── 界面 (sm_ui.c) ───────────────────────────────────────────── */

int   sm_run_ui(HINSTANCE hInst, int nShow);

#endif /* SM_H */
