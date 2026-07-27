/*
 * sm_scan.c — 枚举全部开机启动位置
 *
 *   注册表  Run / RunOnce / RunOnceEx / RunServices / Policies\Explorer\Run
 *           (HKCU + HKLM，64 位与 32 位视图各一份)
 *   文件夹  当前用户 / 所有用户 的「启动」目录
 *   计划任务 登录 / 开机触发，通过 Task Scheduler COM 枚举（含系统任务）
 *   服务    启动类型为「自动」或「已禁用」的 Win32 服务
 *   Winlogon Userinit / Shell（只读展示，被篡改是典型的驻留手法）
 */

#include "sm.h"
#include <taskschd.h>

/* ── StartupApproved：Windows 任务管理器记录启用/禁用状态的位置 ── */

#define APPROVED_RUN     L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"
#define APPROVED_RUNONCE L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\RunOnce"
#define APPROVED_FOLDER  L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder"
#define WINLOGON_PATH    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon"

/* ── 注册表位置表 ─────────────────────────────────────────────── */

typedef struct {
    const WCHAR* path;
    const WCHAR* approved;   /* NULL 表示该位置没有启用/禁用记录 */
    const WCHAR* label;
    BOOL         once;       /* RunOnce 语义，仅用于文案 */
} RegLoc;

static const RegLoc g_reg_locs[] = {
    { L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
      APPROVED_RUN,     L"启动",       FALSE },
    { L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\RunOnce",
      APPROVED_RUNONCE, L"启动一次",   TRUE  },
    { L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer\\Run",
      NULL,             L"策略",       FALSE },
    { L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\RunServices",
      NULL,             L"服务式启动", FALSE },
    { L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\RunServicesOnce",
      NULL,             L"服务式启动一次", TRUE },
};
#define REG_LOC_COUNT ((int)(sizeof(g_reg_locs) / sizeof(g_reg_locs[0])))

/* ── StartupApproved 状态读取 ─────────────────────────────────── */

static BOOL approved_is_enabled(HKEY hive, const WCHAR* approved,
                                const WCHAR* name, DWORD access)
{
    if (!approved) return TRUE;

    HKEY key;
    if (RegOpenKeyExW(hive, approved, 0, KEY_READ | access, &key) != ERROR_SUCCESS)
        return TRUE;                       /* 没有记录 → 默认启用 */

    BYTE data[16] = {0};
    DWORD size = sizeof(data), type = 0;
    BOOL enabled = TRUE;
    if (RegQueryValueExW(key, name, NULL, &type, data, &size) == ERROR_SUCCESS && size > 0)
        enabled = (data[0] & 1) == 0;      /* 奇数（3/5/9…）表示已禁用 */
    RegCloseKey(key);
    return enabled;
}

/* ── 公共填充逻辑 ─────────────────────────────────────────────── */

static void finish_item(StartupItem* it)
{
    WCHAR exe[SM_CMD_LEN];
    sm_extract_exe(it->command, exe, SM_CMD_LEN);
    it->icon = sm_icon_index(exe);
    sm_publisher(exe, it->publisher, SM_LABEL_LEN);
    if (!it->is_system && sm_is_system_path(exe))
        it->is_system = TRUE;
}

/* ── 注册表扫描 ───────────────────────────────────────────────── */

static void scan_reg_key(ItemList* out, HKEY hive, const RegLoc* loc,
                         DWORD wow, const WCHAR* hive_label, const WCHAR* bits_label)
{
    HKEY key;
    if (RegOpenKeyExW(hive, loc->path, 0, KEY_READ | wow, &key) != ERROR_SUCCESS)
        return;

    /* 先查出该键下最长的名称/数据，避免固定缓冲区截断 */
    WCHAR name[SM_NAME_LEN];
    WCHAR data[SM_CMD_LEN];

    for (DWORD i = 0; ; i++) {
        DWORD name_len = SM_NAME_LEN;
        DWORD data_len = sizeof(data) - sizeof(WCHAR);   /* 预留结尾 NUL */
        DWORD type = 0;

        LONG r = RegEnumValueW(key, i, name, &name_len, NULL, &type,
                               (BYTE*)data, &data_len);
        if (r == ERROR_MORE_DATA) continue;              /* 过长的项跳过 */
        if (r != ERROR_SUCCESS) break;
        if (type != REG_SZ && type != REG_EXPAND_SZ) continue;

        /* RegEnumValueW 不保证数据以 NUL 结尾 */
        data[data_len / sizeof(WCHAR)] = L'\0';
        if (!name[0] || !data[0]) continue;

        StartupItem* it = il_add(out);
        if (!it) break;

        sm_strcpy(it->name, SM_NAME_LEN, name);
        sm_strcpy(it->value_name, SM_NAME_LEN, name);
        sm_strcpy(it->command, SM_CMD_LEN, data);
        sm_strfmt(it->source, SM_LABEL_LEN, L"注册表 · %s%s · %s",
                  hive_label, bits_label, loc->label);

        it->cat             = CAT_REG;
        it->hive            = hive;
        it->key_path        = loc->path;
        it->approved_path   = loc->approved;
        it->access          = wow;
        /* HKCU 下的 StartupApproved 只有 64 位视图 */
        it->approved_access = (hive == HKEY_LOCAL_MACHINE) ? wow : 0;
        it->enabled = approved_is_enabled(hive, loc->approved, name, it->approved_access);
        finish_item(it);
    }
    RegCloseKey(key);
}

/* RunOnceEx 的结构是 键\分组\值，需要多下一层 */
static void scan_runonceex(ItemList* out, HKEY hive, DWORD wow,
                           const WCHAR* hive_label, const WCHAR* bits_label)
{
    static const WCHAR* base =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\RunOnceEx";

    HKEY root;
    if (RegOpenKeyExW(hive, base, 0, KEY_READ | wow, &root) != ERROR_SUCCESS)
        return;

    WCHAR group[SM_NAME_LEN];
    for (DWORD gi = 0; ; gi++) {
        DWORD glen = SM_NAME_LEN;
        if (RegEnumKeyExW(root, gi, group, &glen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            break;

        HKEY gkey;
        if (RegOpenKeyExW(root, group, 0, KEY_READ | wow, &gkey) != ERROR_SUCCESS)
            continue;

        WCHAR name[SM_NAME_LEN], data[SM_CMD_LEN];
        for (DWORD i = 0; ; i++) {
            DWORD name_len = SM_NAME_LEN;
            DWORD data_len = sizeof(data) - sizeof(WCHAR);
            DWORD type = 0;
            LONG r = RegEnumValueW(gkey, i, name, &name_len, NULL, &type,
                                   (BYTE*)data, &data_len);
            if (r == ERROR_MORE_DATA) continue;
            if (r != ERROR_SUCCESS) break;
            if (type != REG_SZ && type != REG_EXPAND_SZ) continue;
            data[data_len / sizeof(WCHAR)] = L'\0';
            if (!data[0]) continue;

            StartupItem* it = il_add(out);
            if (!it) break;
            sm_strcpy(it->name, SM_NAME_LEN, name[0] ? name : group);
            sm_strcpy(it->value_name, SM_NAME_LEN, name);
            sm_strcpy(it->command, SM_CMD_LEN, data);
            sm_strfmt(it->source, SM_LABEL_LEN, L"注册表 · %s%s · 启动一次(Ex)",
                      hive_label, bits_label);
            it->cat      = CAT_REG;
            it->hive     = hive;
            it->key_path = NULL;    /* 子键路径不是静态串，删除时按 task_path 兜底 */
            sm_strfmt(it->task_path, SM_PATH_LEN, L"%s\\%s", base, group);
            it->access   = wow;
            finish_item(it);
        }
        RegCloseKey(gkey);
    }
    RegCloseKey(root);
}

/* ── 启动文件夹 ───────────────────────────────────────────────── */

static void resolve_lnk(const WCHAR* lnk, WCHAR* out, size_t cch)
{
    out[0] = L'\0';

    IShellLinkW*  psl = NULL;
    IPersistFile* ppf = NULL;
    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IShellLinkW, (void**)&psl)))
        return;

    if (SUCCEEDED(IShellLinkW_QueryInterface(psl, &IID_IPersistFile, (void**)&ppf))) {
        if (SUCCEEDED(IPersistFile_Load(ppf, lnk, STGM_READ))) {
            WCHAR target[MAX_PATH] = {0}, args[MAX_PATH] = {0};
            /* SLGP_RAWPATH 保留 %VAR%，避免 64 位进程被重定向到 SysWOW64 */
            IShellLinkW_GetPath(psl, target, MAX_PATH, NULL, SLGP_RAWPATH);
            IShellLinkW_GetArguments(psl, args, MAX_PATH);
            if (target[0]) {
                if (args[0]) sm_strfmt(out, cch, L"%s %s", target, args);
                else         sm_strcpy(out, cch, target);
            }
        }
        IPersistFile_Release(ppf);
    }
    IShellLinkW_Release(psl);
}

static void scan_folder(ItemList* out, const WCHAR* folder,
                        const WCHAR* label, HKEY hive)
{
    if (!folder || !folder[0]) return;

    WCHAR pattern[SM_PATH_LEN];
    sm_strfmt(pattern, SM_PATH_LEN, L"%s\\*", folder);

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (_wcsicmp(fd.cFileName, L"desktop.ini") == 0)     continue;

        WCHAR full[SM_PATH_LEN];
        sm_strfmt(full, SM_PATH_LEN, L"%s\\%s", folder, fd.cFileName);

        StartupItem* it = il_add(out);
        if (!it) break;

        /* 显示名去掉扩展名 */
        WCHAR display[SM_NAME_LEN];
        sm_strcpy(display, SM_NAME_LEN, fd.cFileName);
        WCHAR* dot = wcsrchr(display, L'.');
        if (dot) *dot = L'\0';
        sm_strcpy(it->name, SM_NAME_LEN, display);

        size_t len = wcslen(fd.cFileName);
        if (len > 4 && _wcsicmp(fd.cFileName + len - 4, L".lnk") == 0) {
            WCHAR target[SM_CMD_LEN];
            resolve_lnk(full, target, SM_CMD_LEN);
            sm_strcpy(it->command, SM_CMD_LEN, target[0] ? target : full);
        } else {
            sm_strcpy(it->command, SM_CMD_LEN, full);
        }

        sm_strcpy(it->source,        SM_LABEL_LEN, label);
        sm_strcpy(it->file_path,     SM_PATH_LEN,  full);
        sm_strcpy(it->value_name,    SM_NAME_LEN,  fd.cFileName);  /* 含扩展名 */
        it->cat             = CAT_FOLDER;
        it->hive            = hive;
        it->approved_path   = APPROVED_FOLDER;
        it->approved_access = 0;
        it->enabled = approved_is_enabled(hive, APPROVED_FOLDER, fd.cFileName, 0);
        finish_item(it);
    } while (FindNextFileW(h, &fd));

    FindClose(h);
}

/* ── 计划任务 (Task Scheduler COM) ───────────────────────────── */

static BOOL task_has_startup_trigger(ITaskDefinition* def, const WCHAR** trig_label)
{
    ITriggerCollection* trigs = NULL;
    if (FAILED(ITaskDefinition_get_Triggers(def, &trigs)) || !trigs) return FALSE;

    LONG count = 0;
    ITriggerCollection_get_Count(trigs, &count);

    BOOL found = FALSE;
    for (LONG i = 1; i <= count && !found; i++) {
        ITrigger* t = NULL;
        if (FAILED(ITriggerCollection_get_Item(trigs, i, &t)) || !t) continue;
        TASK_TRIGGER_TYPE2 type = 0;
        if (SUCCEEDED(ITrigger_get_Type(t, &type))) {
            if (type == TASK_TRIGGER_LOGON) { *trig_label = L"登录时"; found = TRUE; }
            else if (type == TASK_TRIGGER_BOOT) { *trig_label = L"开机时"; found = TRUE; }
        }
        ITrigger_Release(t);
    }
    ITriggerCollection_Release(trigs);
    return found;
}

static void task_first_exec_action(ITaskDefinition* def, WCHAR* out, size_t cch)
{
    out[0] = L'\0';

    IActionCollection* acts = NULL;
    if (FAILED(ITaskDefinition_get_Actions(def, &acts)) || !acts) return;

    LONG count = 0;
    IActionCollection_get_Count(acts, &count);

    for (LONG i = 1; i <= count && !out[0]; i++) {
        IAction* a = NULL;
        if (FAILED(IActionCollection_get_Item(acts, i, &a)) || !a) continue;

        TASK_ACTION_TYPE type = 0;
        if (SUCCEEDED(IAction_get_Type(a, &type)) && type == TASK_ACTION_EXEC) {
            IExecAction* ex = NULL;
            if (SUCCEEDED(IAction_QueryInterface(a, &IID_IExecAction, (void**)&ex)) && ex) {
                BSTR path = NULL, args = NULL;
                IExecAction_get_Path(ex, &path);
                IExecAction_get_Arguments(ex, &args);
                if (path && *path) {
                    if (args && *args) sm_strfmt(out, cch, L"%s %s", path, args);
                    else               sm_strcpy(out, cch, path);
                }
                if (path) SysFreeString(path);
                if (args) SysFreeString(args);
                IExecAction_Release(ex);
            }
        }
        IAction_Release(a);
    }
    IActionCollection_Release(acts);
}

static void scan_task_folder(ItemList* out, ITaskFolder* folder, int depth)
{
    if (depth > 8) return;   /* 防御性递归深度上限 */

    /* 本层任务 */
    IRegisteredTaskCollection* tasks = NULL;
    if (SUCCEEDED(ITaskFolder_GetTasks(folder, TASK_ENUM_HIDDEN, &tasks)) && tasks) {
        LONG count = 0;
        IRegisteredTaskCollection_get_Count(tasks, &count);

        for (LONG i = 1; i <= count; i++) {
            VARIANT idx;
            VariantInit(&idx);
            idx.vt = VT_I4;
            idx.lVal = i;

            IRegisteredTask* task = NULL;
            HRESULT hr = IRegisteredTaskCollection_get_Item(tasks, idx, &task);
            VariantClear(&idx);
            if (FAILED(hr) || !task) continue;

            ITaskDefinition* def = NULL;
            if (SUCCEEDED(IRegisteredTask_get_Definition(task, &def)) && def) {
                const WCHAR* trig_label = NULL;
                if (task_has_startup_trigger(def, &trig_label)) {
                    BSTR name = NULL, path = NULL;
                    IRegisteredTask_get_Name(task, &name);
                    IRegisteredTask_get_Path(task, &path);

                    VARIANT_BOOL enabled = VARIANT_TRUE;
                    IRegisteredTask_get_Enabled(task, &enabled);

                    WCHAR action[SM_CMD_LEN];
                    task_first_exec_action(def, action, SM_CMD_LEN);

                    StartupItem* it = il_add(out);
                    if (it) {
                        sm_strcpy(it->name, SM_NAME_LEN, name ? name : L"(未命名任务)");
                        sm_strcpy(it->command, SM_CMD_LEN,
                                  action[0] ? action : L"(非程序类操作)");
                        sm_strcpy(it->task_path, SM_PATH_LEN, path ? path : L"");
                        sm_strfmt(it->source, SM_LABEL_LEN, L"计划任务 · %s",
                                  trig_label ? trig_label : L"启动");
                        it->cat       = CAT_TASK;
                        it->enabled   = (enabled != VARIANT_FALSE);
                        it->is_system = path && _wcsnicmp(path, L"\\Microsoft\\", 11) == 0;
                        finish_item(it);
                    }
                    if (name) SysFreeString(name);
                    if (path) SysFreeString(path);
                }
                ITaskDefinition_Release(def);
            }
            IRegisteredTask_Release(task);
        }
        IRegisteredTaskCollection_Release(tasks);
    }

    /* 递归子文件夹 */
    ITaskFolderCollection* subs = NULL;
    if (SUCCEEDED(ITaskFolder_GetFolders(folder, 0, &subs)) && subs) {
        LONG count = 0;
        ITaskFolderCollection_get_Count(subs, &count);
        for (LONG i = 1; i <= count; i++) {
            VARIANT idx;
            VariantInit(&idx);
            idx.vt = VT_I4;
            idx.lVal = i;

            ITaskFolder* sub = NULL;
            HRESULT hr = ITaskFolderCollection_get_Item(subs, idx, &sub);
            VariantClear(&idx);
            if (SUCCEEDED(hr) && sub) {
                scan_task_folder(out, sub, depth + 1);
                ITaskFolder_Release(sub);
            }
        }
        ITaskFolderCollection_Release(subs);
    }
}

static void scan_tasks(ItemList* out)
{
    ITaskService* svc = NULL;
    if (FAILED(CoCreateInstance(&CLSID_TaskScheduler, NULL, CLSCTX_INPROC_SERVER,
                                &IID_ITaskService, (void**)&svc)) || !svc)
        return;

    VARIANT empty;
    VariantInit(&empty);   /* VT_EMPTY = 连接本机、当前用户 */

    if (SUCCEEDED(ITaskService_Connect(svc, empty, empty, empty, empty))) {
        BSTR root_path = SysAllocString(L"\\");
        ITaskFolder* root = NULL;
        if (root_path && SUCCEEDED(ITaskService_GetFolder(svc, root_path, &root)) && root) {
            scan_task_folder(out, root, 0);
            ITaskFolder_Release(root);
        }
        if (root_path) SysFreeString(root_path);
    }
    ITaskService_Release(svc);
}

/* ── Windows 服务 ─────────────────────────────────────────────── */

static void scan_services(ItemList* out)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ENUMERATE_SERVICE);
    if (!scm) return;

    DWORD needed = 0, returned = 0, resume = 0;
    /* 先探测所需缓冲区大小 */
    EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL,
                          NULL, 0, &needed, &returned, &resume, NULL);
    if (needed == 0) { CloseServiceHandle(scm); return; }

    BYTE* buf = (BYTE*)malloc(needed);
    if (!buf) { CloseServiceHandle(scm); return; }

    resume = 0;
    if (!EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL,
                               buf, needed, &needed, &returned, &resume, NULL)) {
        free(buf);
        CloseServiceHandle(scm);
        return;
    }

    ENUM_SERVICE_STATUS_PROCESSW* list = (ENUM_SERVICE_STATUS_PROCESSW*)buf;

    /* 绝大多数服务的配置都远小于 8KB，复用一块缓冲区即可；
     * 个别超长的（依赖项很多）再按需扩容，不能直接跳过 */
    DWORD cfg_size = 8192;
    BYTE* cfg_buf = (BYTE*)malloc(cfg_size);
    if (!cfg_buf) { free(buf); CloseServiceHandle(scm); return; }

    for (DWORD i = 0; i < returned; i++) {
        SC_HANDLE h = OpenServiceW(scm, list[i].lpServiceName, SERVICE_QUERY_CONFIG);
        if (!h) continue;

        QUERY_SERVICE_CONFIGW* cfg = (QUERY_SERVICE_CONFIGW*)cfg_buf;
        DWORD cfg_needed = 0;
        if (!QueryServiceConfigW(h, cfg, cfg_size, &cfg_needed)) {
            if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || cfg_needed == 0) {
                CloseServiceHandle(h);
                continue;
            }
            BYTE* bigger = (BYTE*)realloc(cfg_buf, cfg_needed);
            if (!bigger) { CloseServiceHandle(h); continue; }
            cfg_buf  = bigger;
            cfg_size = cfg_needed;
            cfg      = (QUERY_SERVICE_CONFIGW*)cfg_buf;
            if (!QueryServiceConfigW(h, cfg, cfg_size, &cfg_needed)) {
                CloseServiceHandle(h);
                continue;
            }
        }

        /* 只关心开机自动启动的、以及被禁用过的（便于恢复） */
        if (cfg->dwStartType != SERVICE_AUTO_START &&
            cfg->dwStartType != SERVICE_DISABLED) {
            CloseServiceHandle(h);
            continue;
        }

        /* 延迟自动启动 */
        BOOL delayed = FALSE;
        {
            SERVICE_DELAYED_AUTO_START_INFO dasi = {0};
            DWORD n = 0;
            if (QueryServiceConfig2W(h, SERVICE_CONFIG_DELAYED_AUTO_START_INFO,
                                     (BYTE*)&dasi, sizeof(dasi), &n))
                delayed = dasi.fDelayedAutostart;
        }
        CloseServiceHandle(h);

        StartupItem* it = il_add(out);
        if (!it) break;

        const WCHAR* display = (list[i].lpDisplayName && list[i].lpDisplayName[0])
                             ? list[i].lpDisplayName : list[i].lpServiceName;
        sm_strcpy(it->name,     SM_NAME_LEN, display);
        sm_strcpy(it->svc_name, SM_NAME_LEN, list[i].lpServiceName);
        sm_strcpy(it->command,  SM_CMD_LEN,
                  cfg->lpBinaryPathName ? cfg->lpBinaryPathName : L"");
        sm_strfmt(it->source, SM_LABEL_LEN, L"服务 · %s",
                  cfg->dwStartType == SERVICE_DISABLED ? L"已禁用"
                                    : (delayed ? L"自动(延迟)" : L"自动"));

        it->cat            = CAT_SERVICE;
        it->svc_start_type = cfg->dwStartType;
        it->enabled        = (cfg->dwStartType != SERVICE_DISABLED);
        finish_item(it);
    }

    free(cfg_buf);
    free(buf);
    CloseServiceHandle(scm);
}

/* ── Winlogon（只读展示） ─────────────────────────────────────── */

/* 不区分大小写的子串查找（避免为一个调用引入 shlwapi） */
static BOOL contains_nocase(const WCHAR* hay, const WCHAR* needle)
{
    size_t n = wcslen(needle);
    if (n == 0) return TRUE;
    for (const WCHAR* p = hay; *p; p++)
        if (_wcsnicmp(p, needle, n) == 0) return TRUE;
    return FALSE;
}

static void scan_winlogon(ItemList* out)
{
    static const struct { const WCHAR* value; const WCHAR* expect; const WCHAR* desc; }
    entries[] = {
        { L"Userinit", L"userinit.exe",  L"用户初始化程序" },
        { L"Shell",    L"explorer.exe",  L"外壳程序"       },
    };

    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, WINLOGON_PATH, 0,
                      KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
        return;

    for (int i = 0; i < 2; i++) {
        WCHAR data[SM_CMD_LEN];
        DWORD len = sizeof(data) - sizeof(WCHAR), type = 0;
        if (RegQueryValueExW(key, entries[i].value, NULL, &type,
                             (BYTE*)data, &len) != ERROR_SUCCESS)
            continue;
        if (type != REG_SZ && type != REG_EXPAND_SZ) continue;
        data[len / sizeof(WCHAR)] = L'\0';
        if (!data[0]) continue;

        StartupItem* it = il_add(out);
        if (!it) break;

        sm_strcpy(it->name,       SM_NAME_LEN, entries[i].value);
        sm_strcpy(it->value_name, SM_NAME_LEN, entries[i].value);
        sm_strcpy(it->command,    SM_CMD_LEN,  data);

        /* 与默认值不符时提示，便于发现被篡改的情况 */
        BOOL modified = !contains_nocase(data, entries[i].expect);
        sm_strfmt(it->source, SM_LABEL_LEN, L"Winlogon · %s%s",
                  entries[i].desc, modified ? L" ⚠已修改" : L"");

        it->cat           = CAT_WINLOGON;
        it->hive          = HKEY_LOCAL_MACHINE;
        it->key_path      = WINLOGON_PATH;
        it->access        = KEY_WOW64_64KEY;
        it->approved_path = NULL;
        it->enabled       = TRUE;
        it->is_system     = TRUE;
        finish_item(it);
    }
    RegCloseKey(key);
}

/* ── 入口 ─────────────────────────────────────────────────────── */

void sm_scan_all(ItemList* out)
{
    il_free(out);
    il_init(out);
    sm_publisher_reset_cache();
    out->icons = sm_icons_begin();

    static const DWORD wow_views[]  = { KEY_WOW64_64KEY, KEY_WOW64_32KEY };
    static const WCHAR* bits_label[] = { L"", L" (32位)" };

    /* 注册表：两个 hive × 两种位数视图 × 全部位置 */
    for (int v = 0; v < 2; v++) {
        for (int k = 0; k < REG_LOC_COUNT; k++) {
            scan_reg_key(out, HKEY_CURRENT_USER,  &g_reg_locs[k],
                         wow_views[v], L"当前用户", bits_label[v]);
            scan_reg_key(out, HKEY_LOCAL_MACHINE, &g_reg_locs[k],
                         wow_views[v], L"所有用户", bits_label[v]);
        }
        scan_runonceex(out, HKEY_CURRENT_USER,  wow_views[v], L"当前用户", bits_label[v]);
        scan_runonceex(out, HKEY_LOCAL_MACHINE, wow_views[v], L"所有用户", bits_label[v]);
    }

    /* 启动文件夹 */
    WCHAR user_dir[SM_PATH_LEN] = {0}, common_dir[SM_PATH_LEN] = {0};
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_STARTUP, NULL, SHGFP_TYPE_CURRENT, user_dir)))
        scan_folder(out, user_dir, L"启动文件夹 · 当前用户", HKEY_CURRENT_USER);
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_COMMON_STARTUP, NULL, SHGFP_TYPE_CURRENT, common_dir)))
        scan_folder(out, common_dir, L"启动文件夹 · 所有用户", HKEY_LOCAL_MACHINE);

    /* 计划任务与服务 */
    scan_tasks(out);
    scan_services(out);
    scan_winlogon(out);
}
