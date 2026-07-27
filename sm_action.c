/*
 * sm_action.c — 启用 / 禁用 / 删除 / 添加 / 定位
 *
 * 安全约束:
 *   - Winlogon 的 Userinit / Shell 只读。删除它们会导致系统无法登录，
 *     这里只展示不修改。
 *   - 服务的「禁用」写入 SERVICE_DISABLED（与 services.msc 一致，可逆）；
 *     位于 %SystemRoot% 的系统服务禁止删除，只允许禁用。
 */

#include "sm.h"

#define APPROVED_RUN     L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"

/* ── 权限判定 ─────────────────────────────────────────────────── */

BOOL sm_needs_admin(const StartupItem* it)
{
    if (!it) return FALSE;
    if (it->cat == CAT_SERVICE)  return TRUE;
    if (it->cat == CAT_WINLOGON) return TRUE;
    if (it->cat == CAT_TASK)     return it->is_system;
    return it->hive == HKEY_LOCAL_MACHINE;
}

/* ── StartupApproved 写入 ─────────────────────────────────────── */

static BOOL approved_write(HKEY hive, const WCHAR* path, const WCHAR* name,
                           BOOL enabled, DWORD access)
{
    if (!path) return TRUE;   /* 该位置没有启用/禁用记录，视为成功 */

    HKEY key;
    if (RegCreateKeyExW(hive, path, 0, NULL, 0,
                        KEY_SET_VALUE | access, NULL, &key, NULL) != ERROR_SUCCESS)
        return FALSE;

    /* 12 字节：首字节 2=启用 / 3=禁用，其余为时间戳，置零即可 */
    BYTE data[12] = {0};
    data[0] = enabled ? 2 : 3;
    LONG r = RegSetValueExW(key, name, 0, REG_BINARY, data, sizeof(data));
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

static void approved_clear(HKEY hive, const WCHAR* path, const WCHAR* name, DWORD access)
{
    if (!path) return;
    HKEY key;
    if (RegOpenKeyExW(hive, path, 0, KEY_SET_VALUE | access, &key) != ERROR_SUCCESS)
        return;
    RegDeleteValueW(key, name);
    RegCloseKey(key);
}

/* ── 服务操作 ─────────────────────────────────────────────────── */

static BOOL service_set_start(const WCHAR* svc, DWORD start_type,
                              WCHAR* err, size_t err_cch)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        sm_strfmt(err, err_cch, L"无法连接服务控制管理器 (错误 %lu)", GetLastError());
        return FALSE;
    }

    SC_HANDLE h = OpenServiceW(scm, svc, SERVICE_CHANGE_CONFIG);
    if (!h) {
        sm_strfmt(err, err_cch, L"无法打开服务 (错误 %lu)", GetLastError());
        CloseServiceHandle(scm);
        return FALSE;
    }

    BOOL ok = ChangeServiceConfigW(h, SERVICE_NO_CHANGE, start_type, SERVICE_NO_CHANGE,
                                   NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    if (!ok)
        sm_strfmt(err, err_cch, L"修改启动类型失败 (错误 %lu)", GetLastError());

    CloseServiceHandle(h);
    CloseServiceHandle(scm);
    return ok;
}

static BOOL service_delete(const WCHAR* svc, WCHAR* err, size_t err_cch)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        sm_strfmt(err, err_cch, L"无法连接服务控制管理器 (错误 %lu)", GetLastError());
        return FALSE;
    }

    SC_HANDLE h = OpenServiceW(scm, svc, DELETE);
    if (!h) {
        sm_strfmt(err, err_cch, L"无法打开服务 (错误 %lu)", GetLastError());
        CloseServiceHandle(scm);
        return FALSE;
    }

    BOOL ok = DeleteService(h);
    if (!ok)
        sm_strfmt(err, err_cch, L"删除服务失败 (错误 %lu)", GetLastError());

    CloseServiceHandle(h);
    CloseServiceHandle(scm);
    return ok;
}

/* ── 启用 / 禁用 ─────────────────────────────────────────────── */

BOOL sm_set_enabled(StartupItem* it, BOOL enable, WCHAR* err, size_t err_cch)
{
    if (err && err_cch) err[0] = L'\0';
    if (!it) return FALSE;

    switch (it->cat) {

    case CAT_WINLOGON:
        sm_strcpy(err, err_cch,
                  L"Winlogon 项是系统登录的必要组成部分，本程序只展示不修改。");
        return FALSE;

    case CAT_SERVICE: {
        DWORD target = enable ? SERVICE_AUTO_START : SERVICE_DISABLED;
        if (!service_set_start(it->svc_name, target, err, err_cch)) return FALSE;
        it->svc_start_type = target;
        it->enabled = enable;
        return TRUE;
    }

    case CAT_TASK: {
        WCHAR cmd[SM_PATH_LEN + 64];
        sm_strfmt(cmd, SM_PATH_LEN + 64, L"schtasks /change /tn \"%s\" /%s",
                  it->task_path, enable ? L"enable" : L"disable");
        int rc = sm_run_hidden(cmd, 15000);
        if (rc != 0) {
            sm_strfmt(err, err_cch, L"schtasks 返回 %d", rc);
            return FALSE;
        }
        it->enabled = enable;
        return TRUE;
    }

    case CAT_REG:
    case CAT_FOLDER:
    default: {
        if (!it->approved_path) {
            sm_strcpy(err, err_cch,
                      L"该位置不支持「禁用」，只能删除。");
            return FALSE;
        }
        if (!approved_write(it->hive, it->approved_path, it->value_name,
                            enable, it->approved_access)) {
            sm_strfmt(err, err_cch, L"写入注册表失败 (错误 %lu)", GetLastError());
            return FALSE;
        }
        it->enabled = enable;
        return TRUE;
    }
    }
}

/* ── 删除 ─────────────────────────────────────────────────────── */

BOOL sm_delete(StartupItem* it, WCHAR* err, size_t err_cch)
{
    if (err && err_cch) err[0] = L'\0';
    if (!it) return FALSE;

    switch (it->cat) {

    case CAT_WINLOGON:
        sm_strcpy(err, err_cch,
                  L"拒绝删除：清空 Winlogon 的 Userinit / Shell 会导致无法登录系统。");
        return FALSE;

    case CAT_SERVICE:
        if (it->is_system) {
            sm_strcpy(err, err_cch,
                      L"拒绝删除：这是位于 Windows 目录下的系统服务，请改用「禁用」。");
            return FALSE;
        }
        return service_delete(it->svc_name, err, err_cch);

    case CAT_TASK: {
        WCHAR cmd[SM_PATH_LEN + 64];
        sm_strfmt(cmd, SM_PATH_LEN + 64, L"schtasks /delete /tn \"%s\" /f", it->task_path);
        int rc = sm_run_hidden(cmd, 15000);
        if (rc != 0) {
            sm_strfmt(err, err_cch, L"schtasks 返回 %d", rc);
            return FALSE;
        }
        return TRUE;
    }

    case CAT_FOLDER: {
        if (!DeleteFileW(it->file_path)) {
            sm_strfmt(err, err_cch, L"删除文件失败 (错误 %lu)", GetLastError());
            return FALSE;
        }
        approved_clear(it->hive, it->approved_path, it->value_name, it->approved_access);
        return TRUE;
    }

    case CAT_REG:
    default: {
        /* RunOnceEx 的子键路径存在 task_path 里，其余位置用静态的 key_path */
        const WCHAR* path = it->key_path ? it->key_path : it->task_path;
        if (!path || !path[0]) {
            sm_strcpy(err, err_cch, L"内部错误：缺少注册表路径");
            return FALSE;
        }

        HKEY key;
        LONG r = RegOpenKeyExW(it->hive, path, 0, KEY_SET_VALUE | it->access, &key);
        if (r != ERROR_SUCCESS) {
            sm_strfmt(err, err_cch, L"打开注册表键失败 (错误 %ld)", r);
            return FALSE;
        }
        r = RegDeleteValueW(key, it->value_name);
        RegCloseKey(key);

        if (r != ERROR_SUCCESS) {
            sm_strfmt(err, err_cch, L"删除注册表值失败 (错误 %ld)", r);
            return FALSE;
        }
        approved_clear(it->hive, it->approved_path, it->value_name, it->approved_access);
        return TRUE;
    }
    }
}

/* ── 添加 ─────────────────────────────────────────────────────── */

BOOL sm_add_run_entry(const WCHAR* name, const WCHAR* cmd, BOOL all_users,
                      WCHAR* err, size_t err_cch)
{
    if (err && err_cch) err[0] = L'\0';
    if (!name || !name[0] || !cmd || !cmd[0]) {
        sm_strcpy(err, err_cch, L"名称和命令都不能为空");
        return FALSE;
    }

    HKEY hive = all_users ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    HKEY key;
    LONG r = RegCreateKeyExW(hive,
                L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
                0, NULL, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, NULL, &key, NULL);
    if (r != ERROR_SUCCESS) {
        sm_strfmt(err, err_cch, L"打开注册表键失败 (错误 %ld)", r);
        return FALSE;
    }

    DWORD bytes = (DWORD)((wcslen(cmd) + 1) * sizeof(WCHAR));
    r = RegSetValueExW(key, name, 0, REG_SZ, (const BYTE*)cmd, bytes);
    RegCloseKey(key);

    if (r != ERROR_SUCCESS) {
        sm_strfmt(err, err_cch, L"写入注册表失败 (错误 %ld)", r);
        return FALSE;
    }

    /* 明确标记为启用，避免继承同名旧项的禁用状态 */
    approved_write(hive, APPROVED_RUN, name, TRUE,
                   all_users ? KEY_WOW64_64KEY : 0);
    return TRUE;
}

/* ── 定位文件 ─────────────────────────────────────────────────── */

void sm_reveal(const StartupItem* it, HWND owner)
{
    if (!it) return;

    WCHAR target[SM_CMD_LEN];
    if (it->cat == CAT_FOLDER && it->file_path[0])
        sm_strcpy(target, SM_CMD_LEN, it->file_path);
    else
        sm_extract_exe(it->command, target, SM_CMD_LEN);

    if (!target[0] || GetFileAttributesW(target) == INVALID_FILE_ATTRIBUTES) {
        WCHAR msg[SM_CMD_LEN + 64];
        sm_strfmt(msg, SM_CMD_LEN + 64,
                  L"找不到对应的文件：\n\n%s\n\n该启动项可能指向已被删除的程序。",
                  target[0] ? target : it->command);
        MessageBoxW(owner, msg, L"无法定位", MB_OK | MB_ICONINFORMATION);
        return;
    }

    WCHAR param[SM_CMD_LEN + 16];
    sm_strfmt(param, SM_CMD_LEN + 16, L"/select,\"%s\"", target);
    ShellExecuteW(NULL, L"open", L"explorer.exe", param, NULL, SW_SHOWNORMAL);
}
