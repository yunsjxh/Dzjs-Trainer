# 开发者说明

[README](README.md) 介绍下载、使用和常见问题。本文供想编译、修改代码或发布自己版本的人阅读。

第一次参与开发，建议先看[构建](#构建)，再根据[代码结构](#代码结构)找到要改的模块。验证方法见[调试](#调试)，提交前看[提交约定](#提交约定)。要分发自己的版本，还需要准备[发布构建](#发布构建)所需的签名和令牌。

请确认检出的提交与目标版本一致。分支名不代表版本号，也不要默认 `main` 包含最新发布代码。本文保留了实现细节和历史排错记录；当前设置以源码和 [README 的配置说明](README.md#配置)为准。

历史故障段落中的异常地址、样本路径和验证结果来自当时的测试，不表示当前版本仍会出现同样故障。钩子数量、发布者数量等容易变化的信息，请以对应源码中的表为准。

## 代码结构

| 目录 | 内容 |
| --- | --- |
| `DzjsTrainer/` | 主程序（x86）。`App.cpp` 负责装配，`TrainerWorker.cpp` 是后台工作线程，`DriverLoader.cpp` / `DriverGuard.cpp` 管驱动，`KernelUtils.cpp` 封装 IOCTL，`DllInjector/` 是注入器，`EduProducts.h` 是其他电子教室的目标表 |
| `DzjsTrainerUI/` | 界面静态库，链进主程序。`MainWindow.cpp` 是自绘主窗口，`DriverServiceActions.cpp` 管驱动服务启停 |
| `DzjsTrainerDriver/` | x64 WDM 驱动。`IoCtl.h` 是与用户态共享的协议定义 |
| `DzjsTrainerHooks/` | 注入到目标进程的兼容层（Win32 / x64 两个配置）。`HookEngine.*` 是引擎，`HookRegistry.cpp` 是钩子表 |
| `DzjsTrainerUpdater/` | `DzjsTrainerUpdater.vcxproj` 是静态库，`DzjsTrainerUpdaterExe.vcxproj` 是真正去联网的子进程 |
| `GuardTerminator/` | 兜底结束进程的小工具 |
| `JiYuAvKernel/`、`JiYuAvCtl/`、`JiYuAvShared/` | 辅助 AV 驱动及其控制端 |
| `CaptureProbe/` | 抓屏路径验证器，不进解决方案，见下面的「验证工具」 |
| `tools/` | 驱动签名、令牌生成、发布打包脚本 |
| `update-server/` | 本地更新服务相关材料；正式服务端的部署与签发材料不随开源源码完整提供 |
| `website/` | 站点静态资源 |

依赖是单向的：`DzjsTrainer` 依赖 `DzjsTrainerUI` 和 `DzjsTrainerHooks`，反过来不成立。UI 通过 `TrainerWorkerCallback` 拿状态，不直接碰驱动。

从整体上看，主程序负责协调，UI 负责显示和交互，驱动提供内核能力，Hooks 兼容层处理目标进程里的窗口、输入和显示行为。UI 是链接进主程序的静态库，不是独立运行的应用。

```mermaid
flowchart TD
    UI[桌面界面] <--> App[主程序与工作线程]
    App --> Driver[x64 主驱动]
    App --> Hooks32[32 位兼容模块]
    App --> Helper[64 位注入助手]
    Helper --> Hooks64[64 位兼容模块]
    App --> AV[辅助 AV 驱动]
    App --> Updater[独立更新子进程]
```

排查启动和资源释放，从 `App.cpp` 看起；排查检测、接管和状态同步，从 `TrainerWorker.cpp` 看起；修改产品匹配规则看 `EduProducts.h`；页面和系统修复主要在 `DzjsTrainerUI/MainWindow.cpp`。本地可能有历史源码副本，先确认文件是否被当前工程引用。

## 三条运行路径

理解这个项目最关键的一点：**驱动、注入层、主程序是三条可以独立失败的路径。**

1. **主程序**：装不上驱动也照常起。`PrepareAndStartProtectionEarly` 失败只写一条 warn，后面继续安装、继续开界面。
2. **驱动**：主驱动和辅助 AV 驱动提供各自的内核能力。缺少对应驱动时，相关进程操作、自我保护或扫描不可用。
3. **注入层**：由主程序按目标进程释放并注入，跟驱动是否存在无关。

所以排查问题先问「哪一条路径坏了」，不要一上来就当整体故障。

## 构建

只想使用软件，请下载发布包。下面介绍源码构建：**编译通过、程序能运行、驱动能加载、能接收正式更新，需要分别检查。** 仓库使用示例卸载令牌和更新公钥，普通构建不能直接当作正式发行版分发。

以下命令在包含 `DzjsTrainer.sln` 的仓库根目录执行，根据工程文件整理。首次构建请按[完整准备顺序](#换一台电脑时的完整准备顺序)补齐内嵌资源。本次文档整理未执行完整构建或干净机器验证。

### 环境

构建环境需要以下组件。

- **Visual Studio 与 C++ 桌面开发组件**：用户态工程指定 `v143`。使用较新的 VS 时，也要安装 v143，不能只装默认工具集。
- **Windows SDK 与 WDK**：主驱动、辅助 AV 驱动和部分测试工程指定 `10.0.28000.0`。驱动需要 WDK 提供的 `WindowsKernelModeDriver10.0` 工具集。
- **Boost 头文件**：仓库不附带 Boost，通过 `BoostIncludeDir` 指向包含 `boost/asio.hpp` 的目录。
- **其他工具按需安装**：独立探针使用 CMake 或 Git Bash；密钥生成和发布脚本可能使用 Python、OpenSSL、SignTool 和 UPX。

完整构建包含驱动，建议使用已完成 WDK 集成的 Visual Studio 环境。只安装 C++ Build Tools 不代表驱动工具链已经可用；遇到工具集缺失时，先检查安装和集成状态。

部分用户态工程使用 `10.0`，由工具链选择已安装版本。如果要改用其他 SDK，需要检查主驱动、AV 和测试工程中的固定版本，并重新验证兼容性。

确认装在哪：

```powershell
# VS
& "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
# Kits
(Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots').KitsRoot10
```

下面的 PowerShell 构建命令使用 VS 附带的「开发者 PowerShell」。普通终端找不到 `MSBuild.exe` 时，可根据 `vswhere.exe` 返回的安装目录定位它。

### 构建约束

- **32 位平台在主解决方案中叫 `x86`，在工程中叫 `Win32`。** 单独构建 32 位工程使用 `Platform=Win32`，64 位工程使用 `Platform=x64`。
- **单工程构建显式传入 `SolutionDir`。** 它应指向带结尾反斜杠的仓库根目录，避免资源和输出路径偏移。
- **`-p:BuildProjectReferences=false` 不会重建 `DzjsTrainerUI` 静态库。** 只改 UI 时先单独编 UI，再编主程序；判据是新符号真的进了 `Release/DzjsTrainerUI.lib`（`dumpbin /symbols` 或直接 grep），不是构建返回 0。
- **发版时重建主程序会把压好的 `DzjsTrainerUpdater.exe` 覆盖回未压缩版。** 主工程对它有 ProjectReference，`-t:Rebuild` 会连带重建依赖，`upx -9` 白做，内嵌进主程序的是 275 KB 的胖版。压完只能 `-t:Build -p:BuildProjectReferences=false` 重链；判据是内嵌资源的 size（压缩后约 130 KB），不是"构建成功"。
- **`C1060` 表示编译器内存不足。** 先释放内存，检查编译器架构和工具集版本。维护记录中曾通过临时调整 `/Zm` 完成编译，具体处理仍应以完整错误和当前环境为准。
- **`/t:Build` 会跳过它认为已经最新的工程。** 除了检查退出码，还要核对构建日志、产物时间戳和内嵌资源，确认没有复用旧产物。
- **保留源文件现有编码。** 部分工程依赖 UTF-8 BOM，部分文件使用 `/utf-8`。修改中文注释时不要顺手去掉 BOM。
- **Boost 只能外部提供。** `DzjsTrainerUI` 的 `TeacherEndpoint/` 用 asio，仓库不含 Boost 本体，通过 `-p:BoostIncludeDir=` 传入；路径不对会在编译前直接报错，不会编到一半才炸。
- **`MSB6001` 要看完整错误。** 如果内层异常提到重复的 `Path` / `PATH`，换一个干净的开发者终端再试。可用 `[Environment]::GetEnvironmentVariables().Keys | Where-Object { $_ -match '(?i)^path$' }` 检查；其他情况按实际错误排查。

构建顺序（手工分步时）：主驱动 x64、辅助 AV 驱动 → `DzjsTrainerHooks`（两个位数）→ `DzjsTrainerInjector64` → `DzjsTrainerUpdaterExe` → `DzjsTrainerUI` → `DzjsTrainer`。解决方案会处理其中已声明的工程依赖。

上面的解决方案依赖只覆盖已加入的工程。干净环境仍要先准备 x64 Hooks、独立的 64 位注入助手，以及 `JiYuAvRelease/JiYuAvKernel.sys`，否则主程序内嵌资源不齐。

主驱动单独构建时使用 `x64`：

```powershell
$repoRoot = (Get-Location).Path + '\'
MSBuild.exe DzjsTrainerDriver\DzjsTrainerDriver.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64 "/p:SolutionDir=$repoRoot" /m
```

注意 `DzjsTrainerInjector64` 不在解决方案里，用 `cl.exe` + `build.sh` 单独出。同理 `CaptureProbe`。

### 换一台电脑时的完整准备顺序

先获取包含目标版本的源码并记录提交。复现发行版时，使用与该版本对应的源码引用。

准备 Boost，找到包含 `boost` 文件夹的那一级目录。工程默认值是维护者本机路径，换机器要通过参数覆盖：

```powershell
$boostInclude = 'C:\deps\boost'
Test-Path "$boostInclude\boost\asio.hpp"
```

返回 `True` 后，在 VS 开发者 PowerShell 的仓库根目录先构建额外资源：

```powershell
$repoRoot = (Get-Location).Path + '\'
MSBuild.exe DzjsTrainerHooks\DzjsTrainerHooks.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64 "/p:SolutionDir=$repoRoot" /m
MSBuild.exe JiYuAv.sln /t:Build /p:Configuration=Release /p:Platform=x64 /m
```

64 位注入助手的 `build.sh` 包含本机绝对路径。换机器时，可以在 **x64 Native Tools Command Prompt for VS** 中切到仓库根目录，运行下面的 CMD 命令，沿用脚本的编译参数：

```bat
if not exist x64\Release mkdir x64\Release
cl.exe /nologo /W3 /O2 /MT /EHsc /utf-8 /DUNICODE /D_UNICODE /DWIN32 /Fe:x64\Release\DzjsTrainerInjector64.exe /Fo:x64\Release\DzjsTrainerInjector64.obj DzjsTrainerInjector64\DzjsTrainerInjector64.cpp /link /SUBSYSTEM:CONSOLE kernel32.lib shell32.lib
```

确认以下文件存在：

| 文件 | 来源 |
| --- | --- |
| `x64\Release\DzjsTrainerHooks.dll` | x64 Hooks 工程 |
| `x64\Release\DzjsTrainerInjector64.exe` | 上面的独立编译命令 |
| `JiYuAvRelease\JiYuAvKernel.sys` | `JiYuAv.sln` |
| `Release\TeacherEndpoint\JiYuTeacherGui.exe` | 外部教师端工程（见下） |

`JiYuTeacherGui.exe` 是「网络工具」页里反控用的教师端界面，单独的 Ksword/FLTK 工程，源码不在本仓库。它和其它 BIN 资源一样被编进主程序（`IDR_TEACHER_GUI`），第一次点进去时释放到 `<exe目录>\TeacherEndpoint\`；磁盘上已经有一份就不再覆盖，换新版直接替换那个文件即可。这个文件缺失时 rc 会直接报找不到，和缺驱动、缺 hooks 一个性质。


再回到开发者 PowerShell，构建主解决方案：

```powershell
$boostInclude = 'C:\deps\boost'
MSBuild.exe DzjsTrainer.sln /t:Build /p:Configuration=Release /p:Platform=x86 "/p:BoostIncludeDir=$boostInclude" /m
```

主程序常用发布配置为 x86，解决方案会把主驱动映射到 x64。完成后检查 `Release\DzjsTrainer.exe` 的时间戳和内嵌资源，确认没有误用旧产物。

当前主工程引用仓库内的 `DzjsTrainer\DllInjector\DllInjector.cpp`，不需要另行复制工作区旁边的注入器目录。

### 常见构建问题

| 错误 | 处理方向 |
| --- | --- |
| 找不到 `MSBuild.exe` | 使用 VS 开发者 PowerShell，或通过 `vswhere.exe` 找安装位置 |
| 找不到 `v143` | 在 VS Installer 中补装对应 C++ 工具集 |
| 找不到驱动工具集 | 检查 WDK 是否安装并与 VS 集成 |
| 缺少指定 SDK | 安装匹配版本，或统一调整相关工程后重新验证 |
| 找不到 `boost/asio.hpp` | 指定包含 `boost` 文件夹的 `BoostIncludeDir` |
| 资源编译找不到 DLL、EXE 或 SYS | 检查上面三项额外资源及其输出路径 |
| `MSB4126` | 检查解决方案的 `x86` 与工程的 `Win32` 是否混用 |

发布脚本依赖已经准备好的工具链和签名材料，不是从零安装依赖的一键脚本。

## 驱动

### 用户态接口

IOCTL 号是 `0x800`–`0x80D` 连续一段，全部 `METHOD_BUFFERED`，定义在 `DzjsTrainerDriver/IoCtl.h`，主程序侧走 `KernelUtils.cpp`。加新功能就在这段后面续号，不要重排——用户态和驱动可能不是同一版编译出来的。

`METHOD_BUFFERED` 的请求和响应共用同一块 `SystemBuffer`。处理函数里如果要先 `RtlZeroMemory` 响应，**必须先把请求字段取到局部变量**。心跳踩过这个坑：清零把 `Request->version` / `sequence` 一并抹掉，每次心跳都返回 `STATUS_REVISION_MISMATCH`，客户端 5 秒后停掉心跳，看门狗也跟着关了。

`JiYuAvKernel` 的 `MajorFunction` 要整表填兜底处理函数，再覆盖已实现的三个。I/O 管理器不检查空槽位，`ReadFile` / `WriteFile` 打过来就是空指针调用，直接 bugcheck；主驱动用 `JdrvDispatchUnsupported` 兜底，AV 驱动别漏。

### 加载与校验

- 发布者按**证书 CN** 判定，白名单在 `DriverPublisherAllowlist.h`；`DriverSignerPin.h` 是构建期生成的名字 pin。**换签名证书必须重新生成 `DriverSignerPin.h`**，否则新证书签的驱动会被自己拦下。
- 驱动内置镜像加载回调，按「文件名 + SHA-256」比对白名单。不匹配就把 `DriverEntry` 的返回值改写成 `0xC0000022`。所以**换驱动而不更新哈希表，等于把驱动变成加载不上的废文件**。
- 驱动要求 Windows 10 2004（19041）起，因为用了 `ExAllocatePool2`。更早的系统没有这个导入，签名再对也加载不了。
- 不要引入 SSDT hook、inline hook 或 DKOM。老版本踩过 PatchGuard，现在的实现靠官方回调 + 对象回调。

### 卸载令牌（两把钥匙，别搞混）

| 用途 | 算法 | 存哪 |
| --- | --- | --- |
| 卸载授权 | ECDSA P-256 | 公钥编进 `.sys`（`UnlockPublicKey.h`），私钥不进仓库 |
| 版本身份校验 | AES-256 | 令牌加密后作为 `IDR_DRIVER_UNLOCK_TOKEN` 资源嵌进主程序 |

卸载令牌是 144 字节，对前 80 字节做 SHA-256，签名格式是 IEEE P1363 的 `r||s`。

**因为公钥编在 `.sys` 里，换密钥就必须重编并重签驱动。** 反过来，驱动重签了但令牌没重生成，主程序就会拒绝卸载——「发布构建」开头那段日志说的就是这个。

AES 那半边的拆分明文（partA / partB 异或还原）**硬编码在三处，改一处等于全坏**：`tools/Protect-DriverUnlockToken.ps1`、`tools/Test-DriverUnlockToken.ps1`、`DzjsTrainer/KernelUtils.cpp`。

顺带一个坑：解密时不要用「先问长度再分配」的写法。`BCryptDecrypt(..., NULL, 0, &len, BCRYPT_BLOCK_PADDING)` 返回的是密文长度，不是明文长度，拿它跟 `sizeof(JDRV_UNLOAD_TOKEN)` 比会恒假，结果是解密一次都不执行。按密文长度分配，一次解完。

## 用户态 Hook 层

### 钩子表

`HookRegistry.cpp` 里是一张按 `seq` 升序排列的有序表（条数以 `kFullSetCount` 为准，别信注释里的数字），按域分给四个 guard 模块（Window / Process / Input / Display）。

- **表必须保持 `seq` 升序。** `HooksLimit=N` 是靠全局序号做二分的，顺序动了语义就变了。
- 每项有 `Install` / `InstallIfOriginal` / `SkipWithLog` / `Action` 四种形态。只有 `useLimit=true` 的项消耗一次 `HooksLimit` 计数，`Action` 和 `SkipWithLog` 不消耗。
- 历史保留位（`hk12`–`hk15`、`hk20`/`hk21`、`hk32`）不要复用去装新钩子，序号是排查现场的历史坐标。
- 改完表和旧版对拍总数，别凭感觉。

引擎是内嵌源码的 MinHook（`minhook/`），不要换成预编译 `.lib`，CRT 不匹配会 C1047。对外导出只有三个：`TDAjustCreateInstance`、`VLoad`、`VUnloadAll`。

**卸载有硬约束**：`DllMain(DLL_PROCESS_DETACH)` 里不能清理 detour。必须先远程调用 `VUnloadAll()`，再 `FreeLibrary`。顺序反了就是卸载即崩。

`VUnloadAll()` 返回 `0x564F4B31`（`'VOK1'`）才算「钩子已停、trampoline 已释放」，远程调用方读线程退出码判断，别的值一律不许 `FreeLibrary`。这条链路每一环都有超时和「不确定」的分支：

- **不能只看 `loaded`**。它在 `VLoad` 最后一行才置位，而 `VRunMain` 中途就起了消息线程、初始化线程和重试线程。用 `g_loadState`（正在 Load / 已结束）和 `g_started`（走过起线程装钩子的分支）两个状态，卸载进来先等 Load 跑完再动手。
- **Thread handle 早已 `CloseHandle` 的后台线程要自己登记**。`g_workers` + `VWorkerScope` 包在长生命周期线程外层，卸载先置 `g_Unloading`（后台循环条件里都读它），再等计数归零。
- **在飞 detour 靠 `HookEngine::DetourScope` 计数**。全部 detour 都要包，不是只包热路径那几个 —— 漏一个，`WaitForDrain` 就是空的承诺。排空失败时不调 `MH_Uninitialize`：trampoline 留在进程里不痛，收早了必崩。
- **64 位侧同理**，`DzjsTrainerInjector64` 的 `DoInject` / `DoUnload` 都要看 `WaitForSingleObject` 的结果：超时后远程线程仍在读那块路径字符串（不能 `VirtualFreeEx`），或者仍在跑 detour（不能 `FreeLibrary`）。`DoUnload` 还会先比对内存模块与磁盘文件的 PE 时间戳，不同构建的同名 DLL 在同一 RVA 上是别人的代码。

### 内嵌模块的落盘文件名

hooks 以资源形式编在主程序里，注入前必须先有磁盘路径。常规位置被已注入的宿主占着时（它把旧 DLL 映射成了映像节），覆盖固定名一律 `ERROR_ACCESS_DENIED`。这时改在同一目录里换一个 12 位小写十六进制的随机名落盘（`StageEmbeddedModule`）。

两条不能变的：

- **目录必须是安装目录**。hooks 用自己所在目录找 `DzjsTrainer.ini`，挪进子目录就读不到配置（早期按内容指纹建子目录的写法踩过这个）。
- **模块名要跟着路径走**。卸载、远程 `VUnloadAll`、注入前的残留检查都从 `GetPartFullPath(PART_HOOKER)` 取 basename，不能写死 `DzjsTrainerHooks.dll`。

换名之后，「同名模块复用」这条陷阱就变成了「别名模块共存」：宿主里挂着上次换名注进去的旧模块时，再注入一份就是两套 detour 同时挂。`ClearStaleHookModule` 的扫描因此认三种名字——两个固定名，加上 12 位十六进制的形状；发现别名残留就跳过注入、要求重启宿主。启动和卸载都会把上次换名留下的文件清一遍，仍被映射的那个删不掉，它就是占用者。

### 替换画面

判据只认「屏幕 DC → 内存 DC 的整块 SRCCOPY」。屏幕 DC 分三档（`ClassifyScreenDc`）：

- `None`：普通 DC，放行。
- `Window`：`WindowFromDC` 拿到桌面窗口。
- `Display`：`WindowFromDC` 返回 NULL，但对象是 `OBJ_DC` 且 `TECHNOLOGY == DT_RASDISPLAY`。

第三档是给 `CreateDCW(L"DISPLAY")` 用的。**只判 `WindowFromDC` 会漏掉这条路径**，看起来像漏画面，其实是判据不全。也不要退回 `GetObjectType(hdcSrc) == OBJ_DC` 这种写法，那会把宿主自己的窗口绘制一起贴图。

16bpp 可以贴（555 `BI_RGB` / 565 `BITFIELDS`，掩码 F800-07E0-001F），8bpp 只能纯色兜底。DXGI 桌面复制由 `DxgiCapture.cpp` 接管（见下节）；WGC（Windows.Graphics.Capture）和内核态抓屏仍未覆盖——会议软件、浏览器共享、镜像驱动抓屏走的就是这些路径。

**替换视频的可见帧率 = 宿主自己的取帧率，我们改不了这个上限。** 极域 V6.0 的「打开看」是 10fps 一帧（日志里 `GetScreenUpdate` 间隔约 100ms），学生列表缩略图更是 8 秒一次。替换视频在本机按 30fps 解码，但教师端只在那 100ms 一次的问询里取走最新一张，所以看上去就是 10fps。想更顺只能换走 H.264 的那个产品，不是这里调参数能解决的。

能改的是「别让帧白丢」和「别让捕获线程白干」，两处都在 `DzjsTrainerHooks.cpp`：

- **整屏脏区要续期，不能一次性**（`g_DispDXGIFullRefreshUntil`）。宿主取一帧不是只问一次：日志里同一帧会出现三次 `GetScreenUpdate`（`count=0` 的探询、真正取帧那次、复查）。以前是每个解码帧把一次性标志置 1、谁先读到谁清零，于是探询那次把标志吃掉，真正取帧那次拿到的还是真实桌面的几个小脏矩形——教师端只更新那几小块，替换画面看着像卡住。现在存的是到期时刻，有效期 400ms（是取帧周期的 4 倍），期内每次调用都返回整屏；视频停了不再续期，静态画面没必要每帧重发整屏。
- **同一帧别画两遍**。极域一帧里会先 `BitBlt` 整屏、再走 `libTDDesk2` 的 `GdiFlush` 收尾，两处都会调 `VRenderSelectedCaptureBitmap` 做一次整张位图的 `StretchDIBits`。实测 640×360 铺到 1718×918 每次约 2ms，两次就是白扔一倍。现在抓屏那次画完记下 DC 和时间戳，15ms 内的收尾那次直接跳过——中间能写这块位图的路径全走我们的钩子，写完都会重画并刷新时间戳。
- `FrameStore::Publish` 换下来的旧缓冲改到**锁外释放**。一块 1080p 缓冲 6 MB，堆还给系统时会 `VirtualFree` + TLB 刷新，几百微秒到几毫秒；放在锁里就是每三帧让捕获线程在 `Acquire` 上等一次，单帧看不出来，累积起来就是一顿一顿的。

### 通用 DXGI 桌面复制（DxgiCapture.cpp）

帧替换原来只有两个落点：极域 `DispFilter.dll` 的序号导出，和 GDI32 的 `BitBlt`/`StretchBlt`。走「自己封装 DXGI Desktop Duplication」的产品两条都不命中——它们调的是 `IDXGIOutputDuplication` 接口，中间没有任何能按模块名或导出名找到的函数。

所以改接口表：

- `IDXGIOutput1..6` 的 `DuplicateOutput` / `DuplicateOutput1` 槽。接口继承只在末尾追加，`DuplicateOutput` 的位置对所有派生接口一样；派生接口各有自己的 vtable 表，六张都要过一遍（宿主可能只 QI 到 `IDXGIOutput1`，也可能直接上 `IDXGIOutput5`）。
- 拿到 `IDXGIOutputDuplication` 之后再改它那张表：`AcquireNextFrame`（写替换帧）和 `GetFrameDirtyRects`（报整屏）。

槽偏移不硬编码：`VVtblOffset` 取虚拟成员函数指针的第四个字（MSVC 下就是 vtable 字节偏移），算出来不像话才退回「接口索引 × 指针大小」。逆向里 `vtable+0x20` 是 `AcquireNextFrame`、`+0x24` 是 `GetFrameDirtyRects`，与接口定义一致，可用来核对。

写帧的路径：`IDXGIResource` → `ID3D11Texture2D` → 取 device → 按尺寸缓存一张 `B8G8R8A8` staging → `Map(WRITE)` 先铺不透明黑、再贴替换帧 → `CopyResource` 回 duplication 纹理。**先铺黑是必须的**：取不到画面（视频还没开播、静态图尺寸对不上）时不能留在宿主真实帧上，否则教师端看到的是真实桌面。

替换帧有两条来源，按优先级取：`g_frames`（视频帧，RGB24 直接缩放）→ `g_surface`（自定义图片的 HDC，`StretchBlt` 进缓存的 32bpp 顶向下 DIB 再拷）。后者是 GDI 对象，DXGI 拿不到像素，只能绕这一圈。

三个已知边界：

- **只认 `B8G8R8A8_UNORM`**。duplication 纹理基本就这一种，别的格式记一行日志跳过。
- **写纹理用的是宿主 device 的 immediate context**，而 D3D11 的 immediate context 不是线程安全的。宿主若在另一线程同时用它编码，理论上会撞；目前用一把自己的 SRW 锁把「Map → 填 → CopyResource」串起来，宿主那边串不了。
- **`DxgiRewrite` 默认 0**：不安装通用 DXGI 钩子；`1` 安装并记录日志，`2` 安装并改写像素。确认目标使用这条路径后再选择相应档位。

进程里没有 `dxgi.dll` 时不主动 `LoadLibraryW`：宿主不加载就说明它不走 DXGI，硬拉进来只会改模块列表。后台线程每 1.5 秒看一次 `GetModuleHandleW`，出现才装。

卸载走自己的计数（`g_inflight`），语义与 `DetourScope` 一致：先置卸载标记让新调用直接透传，等计数归零，再逐个把函数指针写回。`VUnInstallHooks` 里排在 `HookEngine::BeginUnload()` 之前——vtable 槽是我们自己改的，引擎的 `DisableAll` 管不到。


## 其他电子教室

伽卡他卡、红蜘蛛、联想传奇、Veyon 走的是**另一条路**，不碰极域那套单进程语义。

极域这条线写死了：`StudentMain.exe` 一个 PID，注入状态、握手、`hkb:` 协议全绑在一起，主程序按 2 秒一次的定时器盯着它。这些产品没有这套东西，所以复用「进程注入」的通用宿主路径（`g_customHost`），装同一张 34 项钩子表。

目标表在 `DzjsTrainer/EduProducts.h`，主程序和 Hooks 共用一份。每条规则是「进程名 + 路径特征」，两个都命中才作数。路径特征不是保险，是必要条件：`Student.exe` 这种名字满地都是，只按名字匹配等于给无关进程装钩子。

**伽卡他卡是这条规则的例外，也是它起初整个没被认出来的原因。** 它在国内基本装在中文目录下（`D:\咖卡他卡安装\Student\`），`gakataka` 一个字母都匹配不上；主程序又叫 `Student.exe`，跟联想传奇撞名，不能放宽成只认名字。折中办法是「伴生文件」：`EduProcessRule` 多一个 `companion` 字段，路径特征留空时改看同目录（或上一级）里有没有另一个进程 —— `Student.exe` 和 `Smonitor.exe` 装在一起，认出其中一个就等于认出这一款。两个字段都为空表示只认名字，留给 `Smonitor.exe` 这种本身够独特的名字。

守护那条规则现在自带 `isHost`：它是不是学生端本身，写在表里，不再靠「这个名字在不在 rules 里」推。伽卡他卡把 `Student.exe` 登记进来之后，`Smonitor.exe` 会被那个旧判据算成宿主，结束就变成杀守护进程 —— 正好是红蜘蛛那段要避免的事。

Veyon 是这套表里第一个「只有一半进程该注入」的：`veyon-server.exe` 跑在 session 0，没有窗口，注进去没有任何可做的事，所以它只当守护（`guards` 里 `isHost = false`，按 exe 反查服务）；`veyon-worker.exe` 才是会话侧那个画广播画面的进程。`veyon-master.exe` 是讲台上的教师端控制台，不属于学生机，故意不登记。

它的路径特征写的是 `\Veyon\`，不是 `veyon`。判据是「整条路径含这一串」，而路径必然含它自己的文件名，`veyon` 配 `veyon-worker.exe` 等于任何位置复制一份都能命中，路径检查整个作废。广播窗口标题只认 `Veyon Demo`（`plugins/demo/DemoClient.cpp` 里 `tr("Veyon Demo")`），写宽到 `Veyon` 会把它的其他小窗口也算成广播窗口，那些窗口会被补上 `WS_OVERLAPPEDWINDOW` 并被接管窗口过程。

**这台机器上没有 Veyon 样本**，规则是按安装布局和源码写的。第一次在真机上跑，先看日志里那行「已自动注入 Veyon [PID …]」注到的是哪个进程；如果标题被翻译过、窗口化没生效，改 `VWindowTextIsGb` 里那串字就行。

**命中产品表的宿主（`g_eduHost`）显示域与极域同口径，泛化的注入宿主不是。** 这条区别是整套适配的核心：

- 泛化宿主强制 `allowMonitor = true`，装钩子但不拦；
- 电子教室宿主按 ini 的 `AllowMonitor` / `EnableVideoModify` 走，`whitePreviewOnly` 生效，假桌面窗口会在屏幕外（`-screenWidth, -screenHeight`）show 出来，给 `hk26/27/33` 提供取 DC 的真窗口；
- 也只在这条路径上，`hk41`（BitBlt）在「禁止教师看屏」时跟着装。极域不装是因为它的抓屏走 LibDeskMonitor / DispFilter，而这三款的抓屏就是裸 BitBlt，不装等于没拦。拦截范围仍由 `IsScreenCaptureInto` 限死在「屏幕 → 内存 DC」，宿主自己的双缓冲和 UI 绘制不受影响。
- 白屏同样只对电子教室宿主生效。极域 `blackFill` 分支画的是黑或替换图，改颜色属于行为变更，没顺手统一。

**注入的实例用独立窗口标题**（`EDZU_CUSTOM_HOST_WINDOW_TITLE`）。主程序靠 `FindWindow("JiYu Trainer Virus Window")` 找极域消息中心，注入进程要是同名，`hk:` 命令会投给错误的进程。标题分开之后，要给它们同步设置得走 `MsgCenterSendToCustomHosts()` —— `InitSettings()` 每次保存设置都会发一条 `hk:reset`，对端重读 ini 并按新开关补装钩子。

自动注入在 `TrainerWorker::RunEduCompatInject()`，扫描 10 秒一次（`RunResetPid` 是 2 秒一次的定时器，直接挂上去太密），失败的目标压 10 分钟再试。

**开关在「进程注入」页顶部**（「自动接管其他电子教室」）。点一下会写 ini 的 `[JTSettings] EduCompatAutoInject`，同时调用 `SetEduCompatAutoInject` 让工作线程立刻改状态、把下一次扫描提前到本轮；只改 ini 的话要重启程序才生效。关掉只停止注入新进程，已经注进去的宿主保持原样。

界面上有三处跟着这个状态走，改后端时别漏：

- 宿主数量由 `NotifyEduHosts()` 推给界面（`TrainerWorkerCallback::OnUpdateEduHosts`），只在注入成功、卸载成功、清理死进程三处触发。界面不轮询 `_CustomInjected` —— 那是工作线程的数据。
- 概览页的徽标和「受控宿主」卡片。极域没跑但其他教室已经接管时显示「已接管 / 其他教室 N 个」，卡片下面一行列产品名；原来固定写「待检测 / 进程未运行」，装了别的教室也像没生效。
- 概览页「防护状态」那一格点开是块只读信息面板（`PaintProtectDialog`）：总体状态、受控宿主、已接管教室、主驱动、自我保护、拦截项数、版本、构建时间，一行一项。数据在打开那一刻采一次，不跟着后面刷新 —— 用户是来看「现在什么情况」的，数字在眼前跳反而看不明白。采集段在 `stateMutex` 里，采完立刻放锁；之后才碰窗口，因为 `SetForegroundWindow` / `SetFocus` 会同步回调窗口过程，那些路径也走这把锁。

**「构建」那行精确到分钟**（`2026-11-21 16:14`），来自本进程 PE 头里的 `TimeDateStamp`，也就是链接时刻，增量构建也准。打包器把时间戳清零时退回 `BuildStamp.cpp` 的 `__DATE__` + `__TIME__` —— 那一档停在它自己被重编的时刻，会旧一些，但不至于空着。
- 注入列表里，命中产品表的目标带 `· 红蜘蛛` 这样的后缀，手动注入的普通进程不带。

`SyncCustomHosts()` 是给「界面改了显示开关」用的。`ApplyTemporaryVideoProtection()` 改完媒体和 `EnableVideoModify` 之后要广播一次 `hk:reset`，否则宿主还按旧的 ini 值拦或放 —— 极域那几条 `hk:` 命令它们不认。

**伽卡他卡会在注入后几十秒内死一次。** 异常地址固定在 `Student.exe` 自己的 `.text`（`0x66B4A`，`0xC0000005`），指令是 `call [eax+0x18C]`，而 `eax` 是 0。崩溃现场里那条链给了解释：`DzjsTrainerHooks!hkSetWindowLongA` → `GetWindowTextW` → `SendMessageW` → `KiUserCallbackDispatcher` → 宿主的窗口过程（连着五层 `SendMessage` 嵌套）→ 空对象。它的守护进程会把 `Student.exe` 拉起来，所以看起来像"一直崩"。

`GetWindowText` 对**本进程**的窗口不是"读一下"，是 `SendMessage(WM_GETTEXT)`。它原先在 `SetWindowLong` / `SetWindowPos` 钩子的最前面，用来判"是不是广播窗口"，等于在宿主给新窗口设样式的中途往那个窗口里塞一条消息 —— 窗口对象还没挂上，消息先到了。现在 `VWindowTitle` 按进程分路：别的进程照用 `GetWindowText`（那边读的是缓存文本，不投递），本进程一律走 `InternalGetWindowText`（`user32` 的导出，直接取 win32k 里那份文本，不经过窗口过程）。结果按 hwnd 缓存 3 秒，钩子里不再有系统调用。

同一批还收了三处：`hkSetWindowPos` / `hkDeferWindowPos` 里补的 `WM_SIZE` 从同步 `SendMessage` 改成 `PostMessage`；五个窗口钩子加了线程级重入闸 `VWinHookGate`，里层一律透传（日志里出现 `window hook re-entry` 就是闸在起作用）；`VEduEnsureResizable` 改样式改走原始入口 `faSetWindowLongW`，不再绕回自己的钩子。

`DzjsTrainerHooks-crash.log` 留着：寄存器、出错指令的原始字节、栈上落在可执行页里的值（等于一份粗栈）、最近 32 次钩子调用。句柄在初始化时就开着，崩溃路径上只 `WriteFile`，不碰 `CreateFile` 和日志锁。

两个 ini 开关用来切范围，不用重编：`SkipFrameHooks=1` 让 BitBlt / GetDIBits / StretchBlt / PrintWindow 只透传，`SkipDisplayHooks=1` 连整个显示域都不装。

### 强制窗口化

当前默认直接窗口化，`AskFullScreen=FALSE`。防护策略页的尺寸按钮为 50/60/70/80/90%，广播菜单为 40/55/70/85%。本节保留实现调整的原因，询问框说明只在开启询问模式时适用。

其他教室的「全屏」都是 `SetWindowPos(0, 0, 屏宽, 屏高)` 加一个 TOPMOST。以前的做法是把请求整个吞掉，问题在于宿主那边仍然以为自己是全屏：底下的绘制层照旧按整屏铺，屏幕上就只剩一片黑，中间嵌一个窗口化的小窗。现在的做法是**把请求改小再放行**，宿主收到的是真实的小窗口，画面跟着重排。

- 判据在 `VEduCoversMonitor`：只有尺寸达到**监视器**（±2px）才算全屏请求，多显示器按窗口所在那块算。**工作区（扣掉任务栏）的尺寸不算** —— 那是最大化的尺寸，用户自己要放大的时候拦下来，表现就是「点最大化没反应」。电子教室的广播画面用的是整块屏，高度连任务栏那块一起占，和最大化分得很清楚。
- 改写后的矩形是工作区的百分比，默认 70%，`[JTSettings] WindowedPercent` 可调（25..95）。界面上是「强制窗口化」那张卡片里的百分比胶囊，点一下 50/60/70/80/90 循环。
- **询问模式由 `[JTSettings] AskFullScreen` 控制，默认 FALSE。** 点击「询问 / 直改」切换。开启后通过 `MessageBoxW` 询问：答「是」放行全屏并保留置顶，答「否」改成窗口。答案按窗口缓存 10 分钟；30 秒无人响应时按「否」处理。弹框发生在宿主调用线程，会阻塞该次调用，排查卡顿时需要考虑这一点。
- **框开着的时候只给它自己放行**（`VEduIsAskBox`：`#32770` + 标题都匹配）。以前这里是「一律放行」，结果宿主趁这段时间继续 `SetWindowPos(整屏)` + `HWND_TOPMOST`，广播层把框压在底下，用户只看到屏幕铺满、根本不知道有东西在等他回；退出广播才看见框。现在询问期间宿主的新请求照常改小、摘置顶，框自己重新加 TOPMOST 也不拦。框建出来之后还会主动 `SetWindowPos(HWND_TOPMOST)` 抬一次 —— `MB_TOPMOST` 在广播层已经置顶时不稳。询问期间再来全屏请求直接改小，不叠第二层框。
- **改小之后还得能拖**（`VEduInstallDragProxy`）。广播窗口是自绘/分层窗口，命中测试把整块都当客户区，点在边上不进系统的缩放循环。这里用 `SetWindowSubclass`（comctl32 动态取，宿主没加载 v6 就跳过）挂一层：`WM_NCHITTEST` 自己按 `SM_CXSIZEFRAME` 认四边四角并返回缩放方向。卸载时 `VEduResetWindowedState` 逐个摘掉子类过程 —— DLL 一卸，窗口过程里那一跳就指向不存在的代码，宿主下次收到鼠标消息直接崩。
- 同一处还把 `WS_EX_TRANSPARENT` 摘掉。分层窗口带这一位时鼠标整个穿透过去，点在窗口上消息落到后面那层，表现同样是「拖不动」。
- **巡查不再按「有标题栏就不碰」跳过**（`VEduSweepProc`）。本进程就是电子教室本身，铺满显示器的窗口都是它的广播层/遮罩层，不存在「用户自己的普通窗口」。之前那条保守规则漏掉了宿主带标题栏的全屏黑底窗口 —— 画面改成小窗之后，后面那块黑一直在原地。工作区大小的窗口进不来，判据在 `VEduCoversMonitor` 只认监视器。
- **极域走单独一条判据，请求阶段就改小**（`VEduJiYuFullScreenRequest`，`SetWindowPos` / `DeferWindowPos` / `MoveWindow` 三个入口共用）。早期版本对极域就是单开的：`hkSetWindowPos` 一进来判 `x==0 && y==0 && cx==屏宽 && cy==屏高`，命中就把尺寸改写掉，认不出来的干脆整条吞掉，宿主窗口从头到尾没到过整屏。通用化之后这条被并进 `VEduShouldWindow`，判据变成「看得见」「标题像广播」—— 极域恰好是先把窗口藏着按整屏摆好、最后才 show，标题也常常是摆完才写，判据一条都不成立，整屏请求原样执行，它那套「铺满屏幕就锁键鼠」跑完了我们才在 show 之前缩窗口。**画面是小窗、键盘是死的，就是这么来的。**
- 现在的判据只看「谁在请求」和「请求的是什么」：本进程的顶层窗口（桌面、任务栏、训练器自己的窗口不算）、坐标是 `(0,0)`、尺寸铺满所在监视器、记录里不是「全屏」、不是黑屏窗口（`BlackScreen Window` 本来就该铺满）、没开询问模式。认人分三条 —— 主程序登记过的 `jiYuWnds`、标题带广播/演示/共享、或者窗口还藏着。第三条是为「先摆尺寸再露脸」那一步留的：那个时刻标题往往还没写上去，早期版本在这里是直接吞请求，我们只改小，画面不会像吞请求那样整块黑掉。
- **show 的那一刻补刀，也是真正问的地方**（`VEduWindowIfFullScreen`，挂在 `hkShowWindow` 上）。窗口本来就是整屏尺寸、这会儿才让它出现，光靠 1.2 秒后的巡查会先铺满一下再缩回来。这条走的是宿主自己的线程，所以可以问 —— `VEduShrinkFullScreenWindow` 里认的是「这条路允不允许问」，不再看 `IsWindowVisible`：ShowWindow 发生在窗口变成可见**之前**，拿可见性当门槛，问句永远弹不出来。
- **标题条自己画，非客户区一律不要**（`VEduCaptionProc`）。这是「怎么成两个重叠窗口了」的根：广播画面不是画在客户区里的，宿主拿**整个窗口矩形**当画布。补上 `WS_CAPTION` 之后客户区下移了一个标题栏高度，同一幅桌面就被画了两遍 —— 上面一份留在非客户区、下面一份在客户区，错开三十来像素；右上角没画到的地方还露出一块黑。所以 `WM_NCCALCSIZE` 直接把整个窗口当客户区（`return 0`），标题条改成客户区顶部的子窗口：底色、标题、最小化/全屏/关闭全自绘，拖动也在它上面，渲染子窗口从它下面开始摆。
- 两个已经踩过的坑记在这里：**接 `WM_NCPAINT` 会画成经典主题**（灰底、立体方块按钮，像 Win95），因为 `DefWindowProcW` 走的是非主题画法；**有非客户区就一定有两份画面**，DWM 画的标题栏和宿主画的内容互不认账，拖动后重绘才露馅。
- **边框能拖靠 `WM_NCHITTEST`**：宿主的命中测试把整块都当客户区，这里自己按 `SM_CXSIZEFRAME` 认边缘、返回缩放方向。`WS_THICKFRAME` 是 `SC_SIZE` 的前提，由 `VEduEnsureResizable` 补上 —— 但**不补 `WS_CAPTION`**。
- **拖边框时锁宽高比**（`WM_SIZING` → `VEduConstrainAspect`）。广播画面是按客户区拉伸渲染的，窗口一扁一长画面就变形。比例用窗口化之前的整屏尺寸（`VEduTrackedWindow.srcW/srcH`），算高度时要把标题条那一截加回去 —— 锁的是客户区比例，不是外框比例。
- **画面得靠渲染子窗口跟着缩**（`VEduNoteRenderChildren` / `VEduFitRenderChildren`）。广播画面不是父窗口自己画的：宿主在客户区里摊了一个子窗口（极域叫 `TDDesk Render Window`），尺寸按整屏画进去。只把父窗口改小，等于拿它当裁剪框 —— 左上角还在，右下角被切掉。所以改父窗口**之前**先趁它还铺满整屏，把「铺满客户区」的子窗口认下来，缩进按子窗口自己的位置算（`cw-kw-tl.x`），父窗口一变尺寸就把它摆到标题条下面、按同样的缩进缩放。子类里收到 `WM_SIZE` 只投递一条 `RegisterWindowMessage`，等宿主自己的 `WM_SIZE` 跑完再摆 —— 子类过程跑在宿主之前，当场摆会被它覆盖回去。巡查每秒再校一次，广播重启换了子窗口就清空记录重认。
- **被控窗口的右键菜单**（`VEduShowMenuAt` / `VEduMenuCommand`）。窗口化之后宿主自带的菜单基本够不着了：极域 4.0 只在自己左上角 60×20 那一小块认右键，别的产品干脆没有。统一在子类里接管 `WM_RBUTTONUP` / `WM_NCRBUTTONUP` / Ctrl+左键，弹同一份菜单：全屏显示（勾选）、窗口置顶（勾选）、窗口大小（40/55/70/85%）、关闭广播窗口、DzjsTrainer 帮助。菜单里的动作全走 `raSetWindowPos` 绕开钩子 —— 否则点「全屏」会被自己的窗口化判据当场改回来；点「全屏」还会 `VEduRememberAnswer(hWnd, true)`，10 分钟内巡查不再把窗口缩回去。**画面上的右键落在渲染子窗口上**（极域老代码也是在子窗口里转给父窗口的），所以 `VEduNoteRenderChildren` 顺手给每个渲染子窗口挂一层薄壳 `VEduKidSubclassProc`，把右键和 Ctrl+左键转给父窗口；卸载时这两层子类都要摘（`VEduResetWindowedState`）。标题条上右键也弹同一份菜单。
- 标题条是子窗口，客户区顶部那条自绘拖动带就多余了 —— 点全落在标题条上，父窗口根本收不到。
- 巡查每秒顺手校一次被跟踪窗口的样式：**要 `WS_THICKFRAME` 在、`WS_CAPTION` 不在**、`WS_EX_APPWINDOW` 在（宿主可能把 `WS_POPUP | WS_EX_TOOLWINDOW` 写回去），顺便把标题条按当前客户区重摆。日志 `window style restored`。
- 样式上是 `WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX` 补上、`WS_CAPTION | WS_MAXIMIZE` 摘掉，`WS_EX_TOOLWINDOW` 换成 `WS_EX_APPWINDOW`。广播窗口多半是 `WS_POPUP | WS_EX_TOOLWINDOW`：工具窗口在任务栏和 Alt+Tab 里看不见 —— 「最小化去哪了」就是这么来的；`WS_MAXIMIZE` 留着的话，窗口被改小之后状态一直对不上。
- **用户拖过的尺寸会按窗口类记住**：`TIMER_WINDOWED_SAMPLE` 每 1.2 秒采样一次被改写过的窗口，尺寸与上次摆的差超过 16px 就换算成工作区百分比存进 `g_eduClassSizes`。宿主每次广播新建窗口时直接沿用，用户不用每节课重调。换算用 `min(宽比, 高比)`，因为拉宽不拉高时窗口偏扁。**铺满工作区的那种不记**（那就是用户按了最大化），记成 95% 的话下次广播会铺得更大。
- **置顶：广播窗口默认保留，其它窗口照旧摘**。窗口化之后小窗是「普通置顶」（`WS_EX_TOPMOST`）—— 底下那层黑底、遮罩窗口都摘掉置顶，只有标题里带广播/演示/共享的那个留在置顶带里，小窗才压得住它们，又不会像训练器的超级置顶那样盖到训练器头上。`[JTSettings] BlockTopmost` 默认 **FALSE**，界面上跟着「允许广播窗口置顶」走（默认开）；关掉就全部摘。询问框开着的那几秒也要摘，否则宿主再置顶一次就把问句框压到广播层后面。实现上 `SetWindowPos` 的 `HWND_TOPMOST` 保留在广播窗口上，`SetWindowLong(GWL_EXSTYLE)` 里带 `WS_EX_TOPMOST` 的按同一个判据放行或掩掉，每次 `SetWindowPos` 再顺手检查一遍（`SetWindowLongPtr` 那条路拦不到样式，靠这一步兜）。
- **创建时就铺满的窗口另有巡查**（`VEduSweepFullScreenWindows`，跟着同一个定时器跑）。这类窗口不经过 `SetWindowPos`，钩子看不见。**询问模式下也照跑，只是不弹框** —— 它跑在消息中心线程上，从那里弹框会把消息中心卡住（上一轮「连原来能用的都用不了了」就是这么来的），所以这一路直接按窗口摆好。不碰的有两类：用户自己的普通窗口（有标题栏、不置顶、也不是我们改过的），和用户刚在框里答了「是」的窗口（`VEduFullScreenAllowed`）。改过的窗口靠 `VEduIsTracked` 认出来 —— 它们有标题栏了，只按「有标题栏就不碰」会被宿主后来重新撑开的窗口一直放过。
- 这条路径**不依赖 `BlockWindowOps`**。那个开关管的是极域那套「吞掉窗口操作」，默认关；强制窗口化是行为策略，默认开，两个开关各管各的。极域的 `fakeFull`（用户主动开假全屏）仍然优先放行。

日志走 `hkb:windowed:<窗口类>:<原尺寸>:<新尺寸>`，主日志里是 `Windowed window class=... 1920x1080 -> 1344x722`。宿主每次广播会连着请求好几次，钩子侧按窗口 2 秒节流，不会刷屏。问过的另有一条 `hkb:ask:<结论>:<窗口类>:<请求尺寸>`（主日志 `Full screen request allow/windowed class=...`）—— 「到底问没问、答的是什么」是「全屏还是铺满」这类反馈里最先要确认的事，钩子自己的 debug 日志在宿主目录里，用户不一定会翻。

**广播时的本地光标**（2026-11-27）。极域画面里本来就有教师端的假光标，学生机这侧就把本地光标藏掉 —— `ShowCursor(FALSE)`，或者 `SetCursor(NULL)` 把形状清空。光标不是窗口的一部分，窗口被改小之后它不会自己回来，用户看到的就是「鼠标在广播窗口上不见了」。

- `hk53..hk62` 分三刀。光标可见性（`ShowCursor` / `SetCursor`）只看 `[JTSettings] KeepCursorVisible`，**默认开** —— 教师控制的是键鼠输入，不是让指针消失；键盘封锁（`WH_KEYBOARD` / `WH_KEYBOARD_LL` 钩子、`BlockInput`）只看 `[JTSettings] BlockKeyboardLock`，**默认开**，跟 `AllowControl` 和窗口化都无关；鼠标封锁（`ClipCursor` / `SetCursorPos`）跟着 `AllowControl` 走，窗口化之后失效。`AllowControl` 出厂是 TRUE，早期版本里鼠标那几条实际上全在放行，用户看到的就是「广播一开始光标就没了」。
- **键盘为什么单独一刀**（2026-12-12）。锁键盘不必伴随广播：教师端可以在没有广播窗口的情况下单独下发一条锁定命令，那时 `VIsWindowedActive()` 是假的，窗口化那套判据一条都不成立，键盘就被吃干净。何况锁键盘不属于「控制」—— 远程操作是教师能动这台机器，锁键盘是让这台机器没法用，两种语义不能共用一个开关。`BlockInput` 一并归到这一刀：它同时封键盘和鼠标，没有「只封键盘」的用法。
- **解锁要真放行**。`BlockInput(FALSE)` 以前被吞掉（返回 TRUE 了事），堵着的状态若是注入之前就设上的，就再也解不开 —— 表现是「广播结束键盘还是死的」。现在 `FALSE` 原样透传。
- **还有一条用户态管不着的路，现在也堵上了**：极域有键盘过滤驱动 `\\.\TDKeybd`，学生端对它发 IOCTL 就能在内核里吞键，钩子和 `BlockInput` 都拦不住。`hkDeviceIoControl` 按对象名认这个设备（`GetFinalPathNameByHandle` 认不了设备句柄，得走 `NtQueryObject(ObjectNameInformation)`），认出来就把 IOCTL 吞掉。返回成功而不是失败 —— 失败会让宿主反复重试甚至弹框。这条不看 `blockDriverAccess`，跟钩子和 `BlockInput` 一起由 `BlockKeyboardLock` 决定。
- **已经压上的锁要清，而且不能在收尾时也拦着**。窗口化那一刻调一次极域自己的 `UnLockLocalInput`（`VUnHookKeyBoard`），定时器里**每 2 秒**再调一次（`VEnsureKeyboardUnlocked`）—— 原来写的是 6 秒，中间那几秒用户就是「打不了字」，反馈里说的「还是能锁住」多半就是这个空档。解锁自己也要发 IOCTL，所以调之前做两件事：本线程记个深度（同步调用够用），再开一个 500 毫秒的全局放行窗口（`UnLockLocalInput` 可能把活派到别的线程去发）。
- **广播收完要松手**。宿主收尾时也要给 `TDKeybd` 发一条解锁，那条要是被「锁键盘一律吞掉」一起吞了，键盘就锁到下次广播 —— 比广播期间锁着更像故障。所以跟踪表从「有窗口」变成「没有」的那一跳，`VKeyboardRelax(8000)` 开一个 8 秒放行窗口（`hkDeviceIoControl` 里查 `VKeyboardRelaxed()`）。只在那一跳开，不是整段时间都关着这道防线。
- Win10 起 `user32` 的这五个入口都是 `jmp win32u!NtUser*` 的转发壳，直接拿 win32u 地址（或者 Win7 上 `user32` 的未文档化 `NtUser*` 导出）调用就绕过去了，所以 `hk58..hk62` 在底层再钩一遍，同一套判据。导出不存在时那一项跳过。
- 显示计数器**按线程**存，光挡掉当前这一次不够：注入常常发生在广播开始之后，计数器早被压成负数，之后它不再调用，光标就一直看不见。所以拦到隐藏请求时顺手把计数拉回非负；返回值给 -1 而不是 0 —— `while (ShowCursor(FALSE) >= 0);` 是隐藏光标的常见写法，返回 0 会把宿主卡死在这个循环里。
- 还有一路：计数在宿主的线程里，我们的定时器线程拉不动。`VEnsureCursorVisible()` 每 1.2 秒看一次 `GetCursorInfo`，`CURSOR_SHOWING` 不在就 `QueueUserAPC` 到**指针底下那个本进程窗口**的线程，借它的手复位（APC 在它 `GetMessage` 的可警报等待里执行），按 3 秒节流。拿前台窗口复位是错的 —— 前台经常是训练器自己，APC 排到那边等于对着空气使劲。
- 只挡新调用救不回已经藏掉的状态。注入发生在广播开始之后的话，`SetCursor(NULL)` 早就执行完了，宿主之后只在它自己的 `WM_SETCURSOR` 里补，不一定会再调。所以 `hkSetCursor(NULL)` 挡下来之后顺手换回箭头（返回值仍按「原光标」给），APC 里也一样：计数器拉回非负只是「允许显示」，形状是 NULL 照样画不出来。
- 第三种藏法：不调 `ShowCursor` 也不调 `SetCursor(NULL)`，换一个 `CreateCursor` 出来的空掩码光标。计数器正常、`CURSOR_SHOWING` 也是 1，只能去读掩码位（`GetIconInfo` + `GetBitmapBits`，全 0 就是透明光标）。
- 卸载时 `VRestoreInputState()` 把裁剪区、BlockInput、光标计数一起复位。极域锁过之后是不会自己解的。
- 日志里 `BLOCK ShowCursor` / `BLOCK NtUserShowCursor` 是确实拦下来的记录；`RECORD ...(未拦截)` 是只看见没动手。`BLOCK cursor hidden flags=... hcur=... blank=...` 是巡查补刀，出现这一行说明注入时光标已经是藏着的 —— 别处找不到 `BLOCK ShowCursor` 不代表没事。


**几套产品同时装、同时跑是常态，所以一轮把所有命中的目标都注进去**，不是每轮注一个。每轮注一个的话，第二套要等 10 秒才受控，这中间它对教师端完全透明。单轮上限 6 个：64 位目标要起注入助手并等它返回，一轮全注会占住界面线程。

每个宿主进程里是**各自一份** hooks 实例，互不干扰；设置靠 `MsgCenterSendToCustomHosts()` 广播到所有带 `EDZU_CUSTOM_HOST_WINDOW_TITLE` 的窗口，改一次全都跟着变。所以「同时控制」不需要额外的调度，需要的是别把宿主当成只有一个：扫描、注入记录、卸载循环都得按集合写。

**「结束」要连上游一起停。** 红蜘蛛的学生端不是自己起来的，父链是 `REDAgent.exe ← checkrs.exe ← services.exe`：`checkrs` 是服务，学生端被杀掉之后它会把学生端再拉起来，用户看到的就是「点了没反应」。所以 `KillEduHosts()` 先调 `StopEduGuards()`，把 `EduProducts.h` 里 `guards` 声明的服务 `ControlService(STOP)` 并等到 `SERVICE_STOPPED`，再走 `SweepEduCompanions()`：把学生端所在目录（含子目录）里的进程一起结束，再顺着父链往上，直到碰见系统进程（`%SystemRoot%` 下的、或取不到路径的）为止。只杀注入记录里那一个进程没用——旁边还有托盘、检查器、升级器，上游还有服务盯着。

清扫有三道保险：目录是盘根或 `Program Files` / `Windows` / `ProgramData` 这类公共目录本身时不做整目录清理，只结束目标；一次最多 32 个进程；服务宿主先按 `pid → 服务名` 反查并用 SCM 正常停，避免恢复策略又把它拉起来。`pid → 服务名` 这张表每次清扫只枚举一遍——这条路径跑在界面线程上，逐个枚举会卡。

**服务停不掉就挂起，别杀。** 红蜘蛛的 `checkapp2` 服务停在「标记删除」状态，`ControlService(STOP)` 直接返回 1052（服务不存在），代码退回去杀 `checkrs.exe`——这正好踩中服务恢复：进程被杀算异常退出，SCM 按恢复策略把它重新启动，它再把 `REDAgent.exe` 拉起来，用户看到的就是「杀了还会重启」。现在纯守护（`guards` 里有、`rules` 里没有的 exe）一律 `NtSuspendProcess`，挂起不触发恢复动作；`PsGhost` 这种既是守护又是学生端的还是杀，因为用户要的是它消失。

**杀完还要盯一会儿。** 不管是谁在拉，`KillEduHosts()` 结束后都会把名单记进 `_EduKillWatch*`，`RunResetPid()` 每 2 秒看一眼（`StepEduKillWatch()`）：重新出现的宿主再收一次，纯守护挂起，并把父进程 PID 和路径写进日志。安静 30 秒算完，最长 8 分钟；盯梢期间这款产品不再自动注入，否则会一边杀一边接管。日志里出现「又被拉起，父进程 …」就说明还有一层我们没清掉，那行路径就是线索。

**「启动」是「结束」的逆操作，顺序不能反。** `StartEduHost()` 先撤盯梢（不撤的话起来一个被收一个），再 `StartServiceW` 起服务（服务拉起学生端时用的参数和版本都对），然后 `NtResumeProcess` 恢复被挂起的守护进程，最后才用注入时记下的 `_EduLaunchPaths` 直接拉学生端——联想传奇没有服务、`PsGhost` 又被结束掉了，只剩这一条路。

**别把「学生端还没出现」当成启动失败。** 红蜘蛛从恢复 `checkrs.exe` 到拉起 `REDAgent.exe` 要十秒上下。原来在这里等 800 毫秒，等不到就返回失败，界面弹「无法启动红蜘蛛」，而它几秒后自己就出来了——日志里的「学生端没有起来，也不知道它在哪」就是这么来的。现在只要服务起来了、或者守护进程恢复过，就算启动指令已下达；接管交给后面的扫描，不在一次点击里干等。`_EduStartWatchUntil` 把扫描间隔从 10 秒收紧到 2 秒、管 30 秒，学生端一出现就注进去。

**「在跑」和「已接管」是两件事。** 菜单原来只按 `_CustomInjected` 判断，可学生端从被守护拉起到下一轮扫描之间（最多十秒）不在记录里：用户看得见进程，菜单却只有「启动」。`IsEduProductRunning()` 改成按产品表找进程（名字 + 路径特征），`KillEduHosts()` 也不再因为记录为空直接返回——先用产品表扫一遍在跑的宿主，再补上记录里的，两边取并集。否则「没有结束项」和「点了没反应」会一起出现。

概览页同理。`UpdateState()` 多一档「检测到红蜘蛛在运行」，用在没接管但进程在跑的时候（自动接管关掉，或者还没轮到扫描）。`NotifyEduHosts()` 这时把产品名放进 summary，界面靠 `count == 0 && summary 非空` 认出「待接管」，卡片不会一边说在运行一边说未运行。

`StopEduGuards()` 里 `NtSuspendProcess` 是计数式的：同一个进程挂两次，之后一次 `NtResumeProcess` 救不回来。「结束」一次会走两趟（停服务 + 清扫上游），所以用 `_EduSuspendedGuards` 记下挂起过的 PID，一个进程只挂一次；恢复成功后从表里删掉。

三个容易写错的点：

- **死 PID 必须每轮清掉。** PID 会被复用，`_CustomInjected` 里留着的死记录会让新进程被当成「已注入」，永远拿不到钩子。清的时候顺带比进程名，名字对不上说明 PID 已经被别的进程占了。
- **手动卸载要能压住自动注入。** 用户在「进程注入」里卸掉某个宿主后，`_EduManualSkip` 记一笔，同一个进程不再注回去；进程退出后自动解禁，下次启动照常接管。
- **先比名字再查路径。** 全量扫描要过一百多个进程，逐个 `OpenProcess` 查路径比 `EduCompatNameCandidate()` 贵得多，非候选在名字这一步就筛掉。

**验证状态**：匹配逻辑有离线和多组用例（真实路径、大小写、同名反例、极域 `StudentMain.exe` 不该被认领），`cl` 编过。「在跑但没接管」这条路用伪造目录（`.../red spider/REDAgent.exe`）在本机走过一遍：菜单里有结束项、没注入也能结束、标题和卡片都报「待接管」。伽卡他卡另造了一份中文目录（`D:\咖卡他卡安装\Student\` 下放 `Student.exe` 和 `Smonitor.exe`）：靠伴生文件认出来，标题和宿主卡都报「伽卡他卡 ×2」，菜单点它能结束。MD3 菜单在 100% 缩放下截图核对过落点、悬停状态层和红色强调项，**125% / 150% 还没看**。**真机上的注入拦截仍未验证** —— 三款软件各自走哪些抓屏路径、锁屏用什么手段，都还不知道。真机跑起来先看日志里的 `product=` 和「已自动注入」，再看教师端画面。

## 界面层

主窗口由 GDI+ 自绘，不使用控件树。侧栏、卡片、列表、按钮和滚动条由程序绘制并处理命中测试。

- **坐标一律按 96 DPI 的逻辑值写**，绘制时统一 `ScaleTransform(uiScale)`，鼠标事件进来先反向换算回逻辑坐标。加新面板时不要混着写物理像素。
- **原生子窗口是例外**：进程选择器的搜索框（真 `EDIT`）、教师端宿主窗口、驱动状态区里的按钮都是 `CreateWindow`，`MoveWindow` 时必须过 `ToPhysical()`。漏一处就是高 DPI 下控件跑到别的位置。
- **不要为了「好画」把输入框画成图形。** 光标、选区、剪贴板、IME、右键菜单全得自己重写一遍，得不偿失。需要输入就建真控件。
- **找窗口按类名**（`DzjsTrainerNativeWindow`），标题只做 fallback。按标题找会因为改文案而恒返回 NULL，最后表现成「失联」弹窗。
- 自绘控件要吃双击就得带 `CS_DBLCLKS`，否则 `WM_LBUTTONDBLCLK` 根本不来。

**弹出菜单（`Md3RunMenu`）也是自绘的**，「电子教室操作」和电源控制都走它。`TrackPopupMenu` 出来的是方角 + 系统字体 + 灰底，跟整套圆角卡片摆一起像从别的程序借的。现在的做法是一个 `WS_EX_LAYERED` 的无边框窗口，自己画 16 圆角、48 行高（这里取 42）、悬停与按下各压一层主色状态层，键盘上下键 / 回车 / Esc 都能用。四个坑：

- **画在 `Bitmap` 上再拷进 DIB，不要 `Graphics(HDC)`。** 往 DIB 的 DC 上画，GDI+ 不保证写 alpha，分层窗口拿到的是一块不透明方块。拷的时候顺手把颜色乘上 alpha 变成预乘，否则圆角边缘挂一圈发白。
- **位置用 `SetWindowPos` 定，`UpdateLayeredWindow` 的 `pptDst` 传 `nullptr`。** 窗口显示出来、`SetFocus` 激活那一刻，系统会拿一个我们没给过的坐标再 `SetWindowPos` 一次（`SWP_NOSIZE|SWP_NOZORDER`），菜单会跑到触发卡片的左上方约 129×235 的位置。所以激活之后再显式摆一次。
- **命令要 `PostMessage` 回主窗口**，不要在自己的消息循环里直接调处理函数 —— 那是在菜单窗口销毁的半路上重入界面。
- **命中判定要连 x 一起算**：菜单自己 `SetCapture`，光标从左右两侧移出去之后鼠标消息仍然往这个窗口送，`WM_MOUSELEAVE` 不会来。只按 y 算的话，那一行会一直停在悬停色上；同样的原因，在外面点一下也会被判成点中那一行，直接执行了。

**退出确认是独立桌面上的全屏窗口**（`ExitConfirmProc`）：暗化壁纸 + 一块居中面板，`SwitchDesktop` 切过去，之后切回来才算退出成功。原来是 6 位数字的真人校验，现在整块面板点一下就退，`Esc` 取消 —— 但「只认真实输入」这条没丢，判据从输入验证码换成了 RawInput 的设备句柄：

- 键盘和鼠标都按 `RIDEV_INPUTSINK` 注册到弹窗窗口。`SendInput` 造出来的 `WM_INPUT` 事件 `header.hDevice` 是空句柄，`PostMessage` 投的鼠标消息压根不产生 `WM_INPUT`，两条注入路径都进不来。
- 按钮的 `BN_CLICKED` 分不出来源，所以真正的门设在 `WM_COMMAND`：没有 `hardwareConfirm` 就不退。`WM_LBUTTONDOWN` 也只在 RawInput 没注册上的机器才当数。
- 面板命中按逻辑坐标算，物理坐标要先除以 `scale`，不然 125%/150% 下点不中。
- 「取消」是真子按钮，点在它身上消息不会到父窗口，所以「点面板哪都算确认」不必额外排除它 —— 但鼠标的 RawInput 路径要自己 `PtInRect` 排除，否则点取消也会被当成确认。

## 关机拦截

主窗口处理 `WM_QUERYENDSESSION`：不是自己发起的关机 / 重启 / 注销，一律 `ShutdownBlockReasonCreate` 再返回 `FALSE`。原因文本在 `WM_ENDSESSION`（`wParam` 为 `FALSE`，表示关机被取消）里撤掉，否则下一次关机会挂着一句已经过期的话。

- 「自己发起的」靠 `allowShutdown` 一位，只有电源菜单里的关机 / 重启会立起来。极域远程关机、关机脚本都没有这位，全部拦下。
- 拦下之后弹提示，走 `PostMessage(WM_MY_SHUTDOWN_BLOCKED)` 回到正常消息流 —— `WM_QUERYENDSESSION` 只有几毫秒预算，不能在里面显示窗口。这个 ID 用 `WM_APP+47`，`+46` 被 `UpdaterIpc.h` 的下载进度占了，撞上就是 `case 值已使用`。
- 窗口缩在托盘时先 `ShowWindow` 再提示，提示里写清出路：要关机用「电源控制」。否则用户从开始菜单关机被拦一次，会以为程序坏了。
- 这一层只挡得住没带 `EWX_FORCE` 的关机。教师端的关机基本都带 force，系统会照样结束进程、照样关 —— 2026-11-21 那次「拦截没成功」的日志里就有 `Blocked a shutdown/restart request`，机器还是关了。
- 所以真正干活的是钩子层：`blockShutdown`（默认开，ini 里 `BlockShutdown=FALSE` 可关）在注入的教室进程里挡住 `ExitWindowsEx`、`InitiateSystemShutdownExW/A`、`InitiateSystemShutdownW/A`、`NtShutdownSystem`、`NtSetSystemPowerState`、`NtInitiatePowerAction`，以及 `CreateProcess*/WinExec` 里对 `shutdown.exe` 的拉起。挡下之后 `VNotifyShutdownBlocked()` 发 `hkb:shutdown:<api>` 回主窗口，界面弹一句提示。
- 那条通知不能复用 `VSendMessageBack()`：它在 `g_customHost` 下直接丢弃回传，而红蜘蛛、伽卡他卡这些宿主就是通用宿主，挡了关机主程序也不知道。
- `EWX_LOGOFF` 的值是 0，判断「是不是注销」不能位测试，要先看有没有关机 / 重启 / 断电位。
- 还没兜住的一种：关机由系统服务发起、且带着 force 时，用户态没有否决点。要封死得在内核里拦（SSDT / inline hook，本项目明确不做）。

## 意见反馈

关于页的「意见反馈」位于「检查更新」右侧。**问题描述**和**复现步骤**必填，联系方式可选。提交时会打包上传当天的运行日志和系统信息。

上传不在主程序里做。主进程里 WinHTTP/Schannel 起不来（`SEC_E_SECPKG_NOT_FOUND`），所以照旧借 `DzjsTrainerUpdater.exe` 子进程跑：`--feedback <包> --meta <文件> --result <文件> --no-elevate`，结果文件第一行 `ok` / `fail`，第二行起是服务端原话或失败原因。父进程等结果文件，最多 90 秒。

- **包里有什么**：`logs/DzjsTrainer-YYYY-MM-DD.log`（超过 1.5 MB 只取尾部）、`logs/DzjsTrainerHooks-debug.log`（384 KB 尾部）、`system.txt`（版本、构建时间、运行环境、窗口 DPI、分辨率、CPU、内存、驱动状态、自我保护、拦截策略、日志目录）、`feedback.txt`（用户填的三段，给人看）。zip 是自己写的 store-only 实现，`XZip.cpp` 不在任何工程里，链接会报 LNK2001。
- **接口**：multipart 两个 part（`meta` / `bundle`），单包上限 8 MB。限流、落盘和验签都在服务端，实现不在本仓库。
- **请求需要签名。** 客户端用内嵌 RSA-2048 私钥签 `DZJS-FEEDBACK/1|<ts>|<nonce>|<metaSha>|<bundleSha>`，服务端用对应公钥验证，摘要按实际收到的字节计算。内嵌私钥可以被提取，因此签名不能单独证明请求来自未修改的官方客户端。服务端仍需检查时间窗、nonce、请求大小和频率。
- **回复也签名，方向相反。** 成功响应带 `X-Dzjs-Reply: 1|<ts>|<sha256(body)>|<sig>`，客户端用编进 exe 的票据公钥验。这条挡的是"企业代理换张根证书伪造一个 200"：TLS 只证明连到了一个证书合法的对端，证明不了那是我们。两个方向合起来才算双向。
- **私钥加密存放，但别当成保密措施。** `tools/make-feedback-key.py` 把 PKCS#1 DER 用 AES-256-CBC 包成 `FeedbackSignKey.h`。AES 密钥与密文必然同处一个文件，它把"`grep` 一下就有"抬成"要真正逆向"，仅此而已。真正的防线是服务端那四道：验签、时间窗、nonce、限流。
- **换钥必须两边一起改。** 换私钥 → 重跑脚本 → 重编发版，同时替换服务端的验签公钥。只改一半的表现是所有反馈 403「签名验证失败」。开源构建用 `FeedbackSignKey.h.example`（示例私钥，公开），它的请求会被正式服务端拒掉 —— 客户端在签名前就报「当前为开源示例构建」，不用等服务器。
- **换私钥之后必须 `-t:Rebuild`，`touch` 不管用。** `__has_include` 的切换不被增量构建感知：把 `FeedbackSignKey.h` 移走编一次（走 `.example`），再放回来，MSBuild 的 tlog 里没有这个文件的依赖记录，`-t:Build` 会一路"成功"却继续用示例私钥。现象是产物能跑、体积略小，但每次提交都报「当前为开源示例构建」。跟 rc 里那个令牌的坑是一类。
- **`BCryptImportKeyPair` 这条路走不通。** 自拼的 `BCRYPT_RSAKEY_BLOB`（magic、位长、e/n/p1/p2 全对，密钥的数学关系也验过）一直回 `STATUS_UNSUCCESSFUL(0xC0000001)`。最终用 CryptoAPI：`CryptDecodeObjectEx(PKCS_RSA_PRIVATE_KEY)` 一步把 DER 变成它认的 `PRIVATEKEYBLOB`，导入一个临时 key container 再 `CryptSignHash`。注意 `CryptSignHash` 只认 `AT_SIGNATURE` / `AT_KEYEXCHANGE`，不接收导入的句柄，所以那两个槽要先 `CryptGetUserKey` 探一遍 —— 猜错就是 `NTE_BAD_KEYSET(0x80090016)`，从错误码看不出是猜错槽位还是压根没导入。容器签完立刻 `CRYPT_DELETEKEYSET`，不在用户 profile 里留东西。
- **429 只回一个 `429`。** 还剩多久是客户端该说的话，服务端报个数就够；客户端把这一档翻译成「提交太频繁，过一会儿再试」再显示。其余 4xx 的正文才原样当提示用，所以那边写的都是给人看的中文、不带状态码。
- 输入框是真 `EDIT`（两个多行带 `ES_WANTRETURN`，一个单行），不是画出来的 —— 理由和进程选择器那条一样。

新增弹窗时，检查按钮焦点、焦点环和 Tab 顺序。

- **弹窗按钮要登记进 `TargetRect()`。** `FocusableTargets()` 只负责列出可聚焦的 id，真正取矩形、以及 Tab 之后回车触发（`ActivateFocus()` 是取中心点再仿一次点击）都走 `TargetRect()`。漏一个的表现是那按钮只能鼠标点，键盘按下去没反应，而且不报错。
- **模态弹窗得自己画焦点环。** 通用那圈在 `focusTarget >= 0 && !ModalDialogVisible()` 里，弹窗一开就被关掉。更新弹窗、防护面板、进程选择器各画各的，新的也得画，否则 Tab 转过去看不见焦点在哪。
- **Tab 的环要连按钮一起算。** 输入框的 Tab 由 `FeedbackEditProc` 接管（多行 EDIT 默认拿 Tab 当制表符），焦点一旦换到按钮就走主窗口的 `WM_KEYDOWN`。两处各管一段没关系，但必须围成同一个环 —— 否则从按钮回不到输入框，纯键盘用户就卡在按钮上。

单击卡片外区域不会关闭弹窗，避免误触丢失内容。上传期间无法关闭弹窗，以便用户看到请求结果。

## 调试

配置文件默认保存在 exe 旁边，例如 `DzjsTrainer.ini`。运行日志按天写入程序目录的 `logs\DzjsTrainer-YYYY-MM-DD.log`；该日志目录不可写时，改写到 `%LOCALAPPDATA%\DzjsTrainer\logs\`。旧版单文件 `DzjsTrainer.log` 已不再作为当前主日志写入。

`[JTSettings]` 下有几个开关，只在排查时用：

| 键 | 作用 |
| --- | --- |
| `HooksLimit=N` | 全量集只装前 N 个钩子，用来二分「哪个钩子把极域卡死」 |
| `HooksTrace=1` | 打开逐次钩子调用跟踪，默认只做采样 |
| `CaptureExclusion=0` | 关掉窗口的抓屏排除，本机截图/录像验证时才需要 |
| `DxgiRewrite=0/1/2` | 默认 0 不安装通用 DXGI 钩子；1 安装并记录；2 安装并改写像素 |

手动改配置前先正常退出并备份 INI，每次只调整一个条件，再重试同样的操作。界面显示“已接管”后，也要实际检查需要的功能；注入状态不能替代广播或媒体效果验证。

### 验证工具

- `CaptureProbe/`：14 项真实抓屏路径的验证器，输出 REPL / SOLID / PASS / CLEAN。**必须注入探针进程跑才有意义**，在别的进程里跑等于没测。它故意不按钩子的覆盖表挑路径，避免「表里有的都过、表里漏的都漏」。虚拟机或远程桌面里 DXGI 那几项失败是环境没有 Desktop Duplication，不是漏画面。
- `DriverPublisherTests/`：发布者判定与 pin 的用例。
- `JiYuAvPatternTests/`：AV 规则匹配的用例。
- `EduProductsTests/`：产品表的用例。改 `EduProducts.h` 之后跑一遍，`MSBuild EduProductsTests\EduProductsTests.vcxproj /p:Configuration=Release /p:Platform=Win32`，退出码 0 才算过。它盯的是三件事：路径特征的大小写、同名 exe 在别处不该命中、以及「路径特征是 exe 名子串」这种把判据写废的情况（`veyon` 配 `veyon-worker.exe` 就是，路径里一定含文件名，等于恒真）。

## 发布构建

**照「构建」那节的命令编出来的 exe，卸载不了自己加载的驱动。** `.vcxproj` 把 `IDR_DRIVER_UNLOCK_TOKEN` 绑定到 `DzjsTrainerDriver.unlock.enc.sample`，占位令牌和这次产出的 `.sys` 对不上，驱动会拒绝。日志长这样：

```
[E] Embedded unload token is missing, invalid, or cannot be decrypted
[E] Driver unload authorization failed; service stop was not attempted
```

这是示例令牌的限制。验证正常卸载需要生成与驱动匹配的令牌。驱动可能拒绝未经授权的停止请求，不能把 `sc stop` 当作绕过授权的办法；调试前应准备好可重启的测试环境。

`tools/` 下的脚本负责这一段，`Complete-DriverSigning.ps1` 签名并回嵌，`Build-DzjsTrainerRelease.ps1` 校验产物。手工发版时有两个地方容易翻车：

1. **资源里的令牌路径要切成真实文件。** `.rc` 里默认绑的是 `.sample` 占位令牌，`.vcxproj` 的 `EmbeddedDriverUnlockResource` 只提供增量构建的 Inputs，不决定内容。切完要**同时删掉 `.res` 和 stamp**，只删 stamp 不会重跑资源编译。
2. **构建完把 `.rc` 和 `.vcxproj` 还原成 `.sample`。** 还原后 mtime 比旧 `.res` 早，增量构建会静默复用上一次的真令牌产物——本地看着能用，clean 一次就退回占位符。这种「不可复现」只有换机器或 clean 构建才暴露。

另外 UPX 压缩是**不保真**的：`upx -d` 回来会丢掉调试目录和头部校验和，差几 KB。验收判据是「节表一致 + 内嵌资源逐字节可寻址」，不要用整文件哈希比对。

更新通道有**两份端点实现**：`UpdaterMain.cpp`（子进程真正执行的）和 `UpdaterManifest.cpp`（主程序里的静态库）。探测走的是子进程，只改后者等于白改。

### 更新通道公钥

`DzjsTrainerUpdater` 需要一把内嵌的 RSA 公钥来验证服务器返回的时效票据。仓库里不放真实公钥，只有 `UpdaterTicketKey.h.example`，对应一把公开的示例私钥。服务端的签发材料不在本仓库，只在构建机上。

`UpdaterTicket.h` 用 `__has_include` 回退到 `.example`，所以克隆下来直接就能编。代价是编出来的程序连不上正式更新服务器，会提示「此版本内置的是开源示例公钥」。

要为自己的更新服务构建客户端，先准备配套的签发密钥和服务端点，再生成公钥头文件：

```powershell
python tools\make-ticket-key.py
```

脚本读 `update-server/ticket-sign.pub.der`（构建机上的目录，不在仓库），生成被 Git 忽略的 `DzjsTrainerUpdater/UpdaterTicketKey.h`。加 `--check` 可以确认现有头文件有没有和 DER 脱节。

当前发布流程不把这份 DER 放进版本库，但公钥本身不需要保密，也不能用来限制谁能访问服务器。签发私钥才是需要保密的材料。公钥从私钥导出：

```powershell
openssl pkey -in update-server\ticket-sign.pem -pubout -outform DER -out update-server\ticket-sign.pub.der
```

## 不要做的事

这些都在 issue 里以「疑似 bug」的形式出现过，结论是设计如此或者改法错误：

- 别用 `Get-AuthenticodeSignature` 的「根不受信任」去推断「必须开测试模式」。它只看第一个嵌入签名，跟内核实际加载时走的检查不是一回事。
- 别把 `/MT` 换成 `/MD`。发布包是静态 CRT，换掉就要求目标机装运行库——这是被人提过的「修复」，实际是回归。
- 别在 UI 线程做更新探测。子进程 + 超时是刻意设计，探测期间的卡顿全部来自这里。
- 别加「绕过 MSBuild 直接用 cl 编驱动」的兜底脚本。绕过去拿不到 Inf2Cat 生成的 `.cat`，驱动装不上；`.sys` 又是嵌进主程序资源的，绕出来的产物想进包还得回头重编一次 exe。想验证驱动改动能编过，cl 单文件检查就够了，犯不上凑一整条 link 命令。
- 别加「便携包」脚本往 exe 旁边拷 VC++ 运行时。工程是静态 CRT，拿发布版 exe 查导入表，`vcruntime140.dll`、`msvcp140.dll`、`ucrtbase.dll` 一个都没有，独立一个文件就是完整的。
- 别提交 `Release`、`obj`、`bin`、PDB、日志、证书、私钥、令牌。

## 提交约定

- 每个 PR 聚焦一项改动。格式化、重构和功能修复请分开提交。
- 修改行为时，请提供系统版本、目标软件版本、复现步骤和相关日志片段。
- 提交 AI 生成的代码之前人工过一遍，重点确认三件事：问题是不是**共性**的（不是只在本机这套环境下成立）、改动是不是**必要**的（有没有更小的改法）、上下文有没有被收窄到只看得见自己那一份日志。把本机环境问题当成普适缺陷提交，比不提 PR 更费时间。
- 安全问题不要在公开 Issue 里贴可复现细节。

PR 说明建议写四项：触发问题的操作、修改后的表现、实际验证结果、尚未验证的场景。涉及行为变化时，按下面的范围补充验证：

| 改动 | 验证重点 |
| --- | --- |
| 文档 | 本地链接、文件路径、命令是否实际运行 |
| 产品规则 | 匹配用例、同名无关进程、路径大小写 |
| UI | 页面操作、缩放和 DPI 表现 |
| Hooks | 对应位数构建、目标软件版本、加载和卸载 |
| 驱动 | 测试系统、签名、加载、请求与卸载 |
| 更新 | 成功、失败、超时和界面响应 |

编译通过、离线用例通过、真机验证通过要分开写。缺少环境的部分直接标为未验证。文档保持现有分工：面向使用者的操作和排错放在 README，构建和实现细节放在本文，版本变化放在 CHANGELOG。
