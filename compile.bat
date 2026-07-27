@echo off
chcp 65001 >nul 2>&1
setlocal enabledelayedexpansion
cd /d "%~dp0"

echo.
echo ==========================================
echo   编译 开机自启管理器 (C + Win32 API)
echo ==========================================
echo.

set SOURCES=startup_manager.c sm_util.c sm_theme.c sm_scan.c sm_action.c sm_ai.c sm_ui.c
set LIBS=-lcomctl32 -lcomdlg32 -lshell32 -lole32 -loleaut32 -ltaskschd -luuid ^
 -lgdi32 -luser32 -lkernel32 -ladvapi32 -lversion -luxtheme -ldwmapi -lwinhttp -lcrypt32

REM ── MinGW-w64 / GCC ────────────────────────────────────────────
where gcc >nul 2>&1
if %errorlevel%==0 (
    echo [1/2] 编译资源 ^(manifest^)...
    windres startup_manager.rc -O coff -o startup_manager.res
    if !errorlevel! neq 0 (
        echo [警告] windres 失败，将不嵌入 manifest（程序会失去管理员权限和视觉样式）
        set RESFILE=
    ) else (
        set RESFILE=startup_manager.res
    )

    echo [2/2] 编译并链接...
    gcc -O2 -municode -mwindows -Wall -Wextra -Wno-unused-parameter ^
        -o startup_manager.exe %SOURCES% !RESFILE! %LIBS%

    if !errorlevel!==0 (
        echo.
        echo 编译成功 -^> startup_manager.exe
        echo.
        set /p run=是否立即运行? ^(Y/N^):
        if /i "!run!"=="Y" start "" startup_manager.exe
    ) else (
        echo.
        echo 编译失败，请查看上面的错误信息。
    )
    goto :end
)

REM ── MSVC / cl ──────────────────────────────────────────────────
where cl >nul 2>&1
if %errorlevel%==0 (
    echo [1/2] 编译资源 ^(manifest^)...
    rc /nologo startup_manager.rc

    echo [2/2] 编译并链接...
    cl /nologo /O2 /W3 /utf-8 /DUNICODE /D_UNICODE %SOURCES% ^
       /Fe:startup_manager.exe ^
       /link /SUBSYSTEM:WINDOWS /ENTRY:wWinMainCRTStartup ^
       comctl32.lib comdlg32.lib shell32.lib ole32.lib oleaut32.lib taskschd.lib ^
       uuid.lib gdi32.lib user32.lib kernel32.lib advapi32.lib version.lib ^
       uxtheme.lib dwmapi.lib winhttp.lib crypt32.lib startup_manager.res

    if !errorlevel!==0 (
        echo.
        echo 编译成功 -^> startup_manager.exe
        echo.
        set /p run=是否立即运行? ^(Y/N^):
        if /i "!run!"=="Y" start "" startup_manager.exe
    ) else (
        echo.
        echo 编译失败，请查看上面的错误信息。
    )
    goto :end
)

echo 错误: 未找到 gcc 或 cl 编译器。
echo.
echo 请安装以下任一工具链后重试:
echo   - MSYS2 / MinGW-w64:  https://www.msys2.org/
echo   - Visual Studio ^(含 C++ 生成工具^): https://visualstudio.microsoft.com/
echo.

:end
pause
