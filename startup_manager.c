/*
 * startup_manager.c — 程序入口
 *
 * 开机自启管理器 (Windows 10/11)
 * 纯 C + Win32 API，无第三方依赖，编译产物为单个 .exe。
 *
 * 管理范围:
 *   注册表   Run / RunOnce / RunOnceEx / RunServices / Policies\Explorer\Run
 *            （HKCU + HKLM，64 位与 32 位视图）
 *   文件夹   当前用户 / 所有用户的「启动」目录
 *   计划任务 登录 / 开机触发的任务，含 Windows 系统任务
 *   服务     启动类型为「自动」或「已禁用」的 Win32 服务
 *   Winlogon Userinit / Shell（只读展示）
 *
 * 源码结构:
 *   sm.h        公共类型与接口
 *   sm_util.c   字符串、权限、图标、版本信息
 *   sm_theme.c  亮/暗主题、DPI、字体
 *   sm_scan.c   各启动位置的枚举
 *   sm_action.c 启用/禁用/删除/添加
 *   sm_ui.c     窗口与全部自绘逻辑
 *
 * 编译方法见 compile.bat
 */

#include "sm.h"

/* 在创建任何窗口之前声明 DPI 感知。
 * manifest 里已经声明过一次，这里是对旧系统 / 无 manifest 场景的兜底。 */
static void enable_dpi_awareness(void)
{
    typedef BOOL (WINAPI *FnSetCtx)(HANDLE);
    typedef BOOL (WINAPI *FnSetV1)(void);

    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        FnSetCtx set_ctx =
            (FnSetCtx)(void*)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (set_ctx) {
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4 */
            if (set_ctx((HANDLE)-4)) return;
            if (set_ctx((HANDLE)-3)) return;   /* PER_MONITOR_AWARE */
        }
        FnSetV1 set_v1 = (FnSetV1)(void*)GetProcAddress(u32, "SetProcessDPIAware");
        if (set_v1) set_v1();
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmdLine, int nShow)
{
    (void)hPrev;
    (void)lpCmdLine;

    enable_dpi_awareness();

    /* 解析快捷方式与枚举计划任务都要用到 COM */
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hr)) {
        MessageBoxW(NULL, L"COM 初始化失败，程序无法启动。", APP_TITLE,
                    MB_OK | MB_ICONERROR);
        return 1;
    }

    int rc = sm_run_ui(hInst, nShow);

    CoUninitialize();
    return rc;
}
