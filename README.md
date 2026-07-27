# 开机自启管理器（AI）

一个 Windows 10/11 上的开机启动项管理工具。纯 C + Win32 API 编写，无第三方依赖，编译产物是**单个 exe**，不到 1 MB，免安装、无运行时、不联网（除非你自己开启 AI 分析）。

系统自带的「任务管理器 → 启动应用」只能看到注册表 Run 和启动文件夹里的一小部分项目，计划任务和服务完全看不到。这个工具把这些位置全部扫出来，放在一张列表里统一管理。

---

## 功能

**全面扫描**——五类启动位置一网打尽：

| 类别 | 覆盖范围 |
| --- | --- |
| 注册表 | `Run` / `RunOnce` / `RunOnceEx` / `RunServices` / `Policies\Explorer\Run`，HKCU + HKLM，同时读 64 位与 32 位视图 |
| 启动文件夹 | 当前用户与所有用户的「启动」目录（自动解析 `.lnk` 快捷方式） |
| 计划任务 | 触发条件为「登录时」/「开机时」的任务，含 Windows 系统任务 |
| 服务 | 启动类型为「自动」或「已禁用」的 Win32 服务 |
| Winlogon | `Userinit` / `Shell`（只读展示，用于排查劫持） |

**管理操作**——启用、禁用、删除、新增自启项。禁用采用与系统一致的 `StartupApproved` 机制，不会破坏原有配置，随时可以恢复。

**信息展示**——每条显示程序图标、名称、发布者（读取文件版本信息里的 CompanyName）、完整命令行和来源位置。可按类别筛选，可搜索名称/路径/发布者，可一键隐藏 Windows 系统自带项。

**AI 分析（可选）**——选中若干条目交给大模型判断，给出四种结论：可以关闭 / 建议保留 / 谨慎 / 认不出来，并附上「这是什么程序」和「为什么这么判断」。悬停某行即可查看理由。

**界面细节**——跟随系统亮/暗主题（含标题栏），Per-Monitor V2 DPI 感知，高分屏下不糊。全部控件自绘。

---

## 截图

> 建议在此处放 2～3 张截图：主界面（亮色）、主界面（暗色）、AI 分析结果。

---

## 下载与运行

到 [Releases](../../releases) 下载 `startup_manager.exe`，双击运行即可。

程序在 manifest 里声明了 `requireAdministrator`，启动时会弹 UAC——修改 HKLM、服务和系统计划任务确实需要管理员权限。如果拒绝提权，程序仍可运行，但只能改动当前用户范围内的项目，标题栏会显示「非管理员模式」。

仓库里的 `启动管理器.bat` 只是一个方便的启动器，直接运行 exe 效果相同。

---

## 从源码编译

需要 MinGW-w64（GCC）或 MSVC 任一工具链。直接运行：

```bat
compile.bat
```

脚本会自动探测 `gcc` 或 `cl`，先用 `windres` / `rc` 编译资源（嵌入 manifest），再编译链接。

手动编译（MinGW-w64）：

```bat
windres startup_manager.rc -O coff -o startup_manager.res

gcc -O2 -municode -mwindows -Wall -Wextra -Wno-unused-parameter ^
    -o startup_manager.exe ^
    startup_manager.c sm_util.c sm_theme.c sm_scan.c sm_action.c sm_ai.c sm_ui.c ^
    startup_manager.res ^
    -lcomctl32 -lcomdlg32 -lshell32 -lole32 -loleaut32 -ltaskschd -luuid ^
    -lgdi32 -luser32 -lkernel32 -ladvapi32 -lversion -luxtheme -ldwmapi ^
    -lwinhttp -lcrypt32
```

工具链安装：[MSYS2 / MinGW-w64](https://www.msys2.org/) 或 [Visual Studio 生成工具](https://visualstudio.microsoft.com/)。

> 注意：不嵌入 manifest 也能编译通过，但程序会失去管理员权限申请、视觉样式 v6 和 DPI 感知。

---

## 源码结构

```
sm.h              公共类型与接口声明
startup_manager.c 程序入口（DPI 声明、COM 初始化）
sm_util.c         字符串安全操作、权限检查、图标提取、版本信息
sm_theme.c        亮/暗主题、DPI 缩放、字体
sm_scan.c         各启动位置的枚举
sm_action.c       启用 / 禁用 / 删除 / 添加
sm_ai.c           AI 分析：配置、脱敏、WinHTTP 请求、JSON 解析
sm_ui.c           窗口创建与全部自绘逻辑
```

约 5600 行 C 代码。所有字符串操作走 `sm_strcpy` / `sm_strcat` / `sm_strfmt`，始终保证 NUL 结尾。图标列表每次扫描新建一份，随结果一起交给界面，旧的由界面销毁——避免跨线程竞争和累积泄漏。

---

## AI 分析

这是可选功能，**默认关闭**。不配置就完全不联网。

### 支持的服务商

菜单 → 「AI 分析设置」里内置了常见服务商预设，选中即自动填好接口地址、路径和默认模型：

- DeepSeek
- 通义千问（阿里云百炼）
- Kimi（月之暗面）
- 智谱 GLM
- 硅基流动
- OpenAI
- Claude（Anthropic）
- Ollama（本机，`127.0.0.1:11434`，无需密钥、不出网）

底层只实现了两种协议——OpenAI 兼容的 `/v1/chat/completions` 和 Anthropic 的 `/v1/messages`。绝大多数第三方模型服务都提供 OpenAI 兼容接口，所以你也可以手动填入任意自建服务（vLLM、LM Studio、one-api 等）。本地回环可关闭 TLS。

### 隐私

用得上 AI，就意味着要把启动项信息发出去。所以做了这几件事：

- **首次分析前弹出「确认发送内容」对话框**，逐条列出将要发送的原文，你看过并同意才会发出。
- **路径脱敏默认开启**：命令行里的用户主目录会替换成 `%USERPROFILE%`，避免把 Windows 用户名发出去。可在设置里关闭。
- **只发送必要字段**：名称、脱敏后的命令行、发布者、来源类别。不发送文件内容、不发送机器标识、不发送其他启动项以外的任何信息。
- **API 密钥用 DPAPI 加密**后存在 `HKCU\SOFTWARE\StartupManager\AI`，只有当前 Windows 用户能解开，明文不落盘。
- 每次请求打包 20 条，减少往返次数。某一批失败不影响其他批次。

如果你完全不想让数据出网，选 Ollama 本机模型即可——协议一样，走回环地址。

### AI 结论仅供参考

模型不认识你机器上所有的程序，它给「可以关闭」也可能是错的。**删除任何东西之前，先禁用观察几天**。禁用是可逆的，删除不是。

---

## 常见问题

**为什么要管理员权限？**
HKLM 下的注册表项、Windows 服务、系统计划任务都受保护。拒绝提权程序照常运行，只是这些项目会标记为「需要管理员权限」，改动时会提示。

**禁用会不会把配置弄坏？**
不会。禁用写的是 `StartupApproved` 键——和你在任务管理器里点「禁用」是同一套机制，原始的 Run 值/快捷方式原封不动。重新启用即恢复。

**杀软报毒？**
这类工具会读写注册表 Run 键、枚举服务和计划任务，行为特征与某些恶意软件重合，容易被启发式引擎误报。源码全部在仓库里，可以自行编译核对。

**能管 Windows 系统自带的项吗？**
能扫出来也能改，但工具栏有「隐藏 Windows 系统项」的开关，默认建议开着。系统任务大多有其存在理由，动它们之前请确认自己知道在做什么。

---

## 兼容性

Windows 10 / 11（manifest 也声明了 Windows 8.1）。x64 与 x86 均可编译。

---

## 许可

MIT License，详见 [LICENSE](LICENSE)。

---

## 免责声明

本工具会修改系统启动配置。禁用错误的项目可能导致某些软件功能异常，删除则不可恢复。请自行评估风险，作者不对由此造成的任何损失负责。
"# startup_manager" 
