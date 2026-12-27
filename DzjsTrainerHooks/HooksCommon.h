#pragma once
// ============================================================================
// HooksCommon.h —— hook 分域后的共享状态声明
//
// 参考 R3ShieldCore 的 guard 模块范式：每个 Guard*.cpp 只负责自己那个域的
// detour 逻辑，进程级状态一律集中在这里声明、由 DzjsTrainerHooks.cpp 定义。
// 安装顺序单独由 HookRegistry.cpp 的**有序表**维护，域的划分不改变
// HooksLimit=N 的「前 N 个」语义。
// ============================================================================

#include "stdafx.h"
#include "DzjsTrainerHooks.h"
#include "HookEngine.h"
#include "ReplaceState.h"
#include "StringHlp.h"
#include "StringSplit.h"

#include <list>
#include <vector>
#include <string>
#include <set>
#include <new>
#include <Shlwapi.h>
#include <ShellAPI.h>
#include <CommCtrl.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <TlHelp32.h>

// 低级钩子失效标记（原在主文件，guard 模块也要用）
#define INVALID_HHOOK_MOUSE 0x0001
#define INVALID_HHOOK_KEYBOARD 0x0002

// ---------------------------------------------------------------------------
// 分域与安装描述
// ---------------------------------------------------------------------------
enum class HookDomain { Window, Process, Input, Display };

enum class HookSpecKind {
	Install,            // 常规安装
	InstallIfOriginal,  // 仅当原始函数指针已解析（DwmEnableComposition 等）
	SkipWithLog,        // 明确不安装，只留一行诊断日志（hk37/38/41）
	Action              // 在序列的这一位置执行一个动作（如 VEnsureJPEGHook）
};

struct HookSpec {
	int            seq;        // 原 hkN 编号；注册表按此排序，保证调试开关语义不变
	HookDomain     domain;
	const wchar_t* name;
	PVOID*         original;
	PVOID          detour;
	BOOL*          flag;
	bool           useLimit;   // 是否经过 VHookAllowed()（影响 HooksLimit 计数）
	HookSpecKind   kind;
	void           (*action)();
};

namespace HookRegistry {
	// 按 kFullSet 的原始顺序安装整套钩子。调用方需已持有 ScopedBatch。
	void InstallFullSet();
	int  CountByDomain(HookDomain domain);
	int  TotalInstalled();
}

// ---------------------------------------------------------------------------
// 由 DzjsTrainerHooks.cpp 持有、原为 static 的调试状态
// ---------------------------------------------------------------------------
extern bool g_hookTrace;
void VTraceHook(const wchar_t* name);
bool VHookAllowed();

// 窗口链表锁。VWndListGuard 需要跨 TU 使用，故把临界区操作下沉成外部函数。
void VLockWndList();
void VUnlockWndList();
struct VWndListGuard {
	VWndListGuard() { VLockWndList(); }
	~VWndListGuard() { VUnlockWndList(); }
	VWndListGuard(const VWndListGuard&) = delete;
	VWndListGuard& operator=(const VWndListGuard&) = delete;
};

// ---------------------------------------------------------------------------
// 全局配置与状态（定义在 DzjsTrainerHooks.cpp）
// ---------------------------------------------------------------------------
extern HINSTANCE hInst;
extern WNDPROC jiYuWndProc, jiYuTDDeskWndProc;
extern std::list<HWND> jiYuWnds, jiYuWndCanSize;
extern HWND jiYuGBWnd, jiYuGBDeskRdWnd, jiYuGBToolWnd;
extern int jiYuGBToolHeight;
extern HWND hWndMsgCenter, hListBoxStatus;
extern std::vector<std::wstring> statusLines;
extern HWND desktopWindow, fakeDesktopWindow, mainWindow;
extern HMENU hMenuGb, hMenuGbP;
extern HANDLE hThreadMain, hThreadInitialize;
extern DWORD uiThreadId, initializeThreadId;
extern LRESULT hWndOpConformRs, hWndOutOfControlConformRs;
extern INT screenWidth, screenHeight;
extern bool outlineEndJiy;
extern HWND hWndOpConformNoBtn;
extern bool bandAllRunOp, allowNextRunOp, allowAllRunOp;
extern bool ProhibitKillProcess, ProhibitCloseWindow;
extern bool allowMonitor, allowControl, allowGbTop, fakeFull, gbFullManual;
// 窗口化是否真的生效（跟踪表里有活着的窗口）。GuardInput 拿它决定「宿主的输入
// 封锁还要不要照办」：全屏广播时锁键鼠是它的本分，窗口化之后用户要能在自己
// 电脑上点桌面、点任务栏，再锁着就不是窗口化了。定义在 GuardWindow.cpp。
bool VIsWindowedActive();
// 鼠标现在压在某个被窗口化窗口的边框上时，返回该用的缩放光标（左右/上下/对角），
// 否则返回 NULL。宿主（Go/Gio、Qt）常把光标设成箭头或 NULL，边框那圈就会一直是
// 箭头；GuardInput 的 SetCursor 钩子拿它换回缩放光标。point 传 NULL 用当前鼠标位置。
HCURSOR VWindowedEdgeCursorAt(const POINT* screenPt);
// 把宿主已经装上的鼠标/键盘钩子摘掉，并解开 ClipCursor / BlockInput。
// 窗口化刚生效时调一次；宿主之后重装的会被 SetWindowsHookEx 那道直接挡掉。
void VReleaseBlockingInputHooks();
// 光标可见性单独一刀，默认 true。教师控制开不开都不该让指针消失。
extern bool keepCursorVisible;
// 键盘封锁也单独一刀，默认 true。allowControl 的语义是「教师能操作这台机器」，
// 不是「教师能把键盘焊死」—— 锁键盘不属于控制，属于让机器没法用。
// ini 写 BlockKeyboardLock=FALSE 才回到旧行为（跟 allowControl 走）。
extern bool blockKeyboardLock;
// 「是否动手」开关（2026-11-14）。全部默认 0 = **只记录不拦截**：
// detour 先看开关，关着就记一条 RECORD 日志后原样调用原函数，行为与没装钩子一致。
// 用户在「防护策略」页打开对应选项后才真正拦截或替换。
//   blockWindowOps     窗口尺寸/位置/前台/样式（SetWindowPos/MoveWindow/…）
//   blockDriverAccess  极域驱动设备与通信端口（TDKeybd/TDProcHook/TDNetFilter）
// 其余行为复用已有开关：allowAllRunOp（远程运行）、ProhibitKillProcess（结束进程/关机）、
// ProhibitCloseWindow（关闭窗口）、allowControl（远程控制/输入注入）、allowMonitor（查看屏幕）。
extern bool blockWindowOps, blockDriverAccess;
// 关机拦截（2026-11-21）。与 ProhibitKillProcess 分开是刻意的：那个开关默认关，
// 而且只管「结束进程」。关机/重启/注销单独一根开关，默认**开** —— 学生机上
// 被教师端关掉一次就得重来，代价比误拦一次大得多。ini 里写 BlockShutdown=FALSE 可关。
extern bool blockShutdown;
// 强制窗口化（2026-11-22）。默认开，不依赖 BlockWindowOps：电子教室把窗口摆成
// 整屏时，把请求改写成工作区内的一块窗口再放行，而不是吞掉 —— 吞掉会让宿主
// 以为自己是全屏，底下的绘制层照旧铺满，屏幕上只剩一片黑。
//   WindowedPercent  窗口占工作区的百分比（25..95，默认 70）
//   BlockTopmost     摘掉 WS_EX_TOPMOST / HWND_TOPMOST。默认**关**：窗口化之后
//                    小窗保持普通置顶，压得住底下的黑底和别的窗口；界面上关掉
//                    「允许广播窗口置顶」才写 TRUE。询问期间临时摘，保住问句框。
//   AskFullScreen    全屏请求先弹框问一次；答「是」放行，答「否」才改成窗口。
//                    默认**关**：框是从宿主自己的 UI 线程弹的，MessageBox 一开那条
//                    线程就停在框里 —— 广播画面不刷新、点击不响应，用户看到的就是
//                    「很卡，系统没反应」。日志里最长一次停了 41 秒。关掉就是
//                    「直接改窗口」，不打扰。
extern bool forceWindowed, blockTopmost, askFullScreen;
extern int  windowedPercent;
// 「从画面边缘拖」，默认开：渲染子窗口在 WM_NCHITTEST 上让出窗口边缘那一圈，
// 父窗口才收得到命中测试，四条边都能拖。只让 8px，画面中部的点击照常落到渲染层。
// ini 的 EdgeResize 写 0 退回「只从标题条上边和两个角拖」。
// 注意：子窗口的子类化外壳和这个开关是两件事 —— 钉渲染层尺寸（防画面闪回 1:1）
// 和右键菜单都靠那层壳，别把它接到这个开关上。
extern bool edgeResizeKid;
// 用系统标题栏和边框，默认关。
//
// 打开之后不再把整个窗口当客户区（WM_NCCALCSIZE 放行），样式里补回 WS_CAPTION，
// 非客户区交回系统画：标题栏、最小化/全屏/关闭、边框拖拽全走 SC_SIZE，不用自绘，
// 也不用跨线程摆一条 popup。宿主的绘制会被剪到客户区（hkGetWindowDC 里下裁剪区），
// 所以它画满整个窗口矩形也不会盖住非客户区。
//
// 为什么默认关：宿主有没有绕开 GetWindowDC 的绘制出口（D3D/DXGI 交换链、直接写
// 重定向表面）没有验证过。有的话非客户区还是会被盖掉，表现就是标题栏闪一下就没了。
// 出问题时 ini 的 NativeFrame 写 0 退回自绘那条路。
extern bool nativeFrame;
// 采样被强制窗口化的窗口，把用户手动拖过的尺寸按窗口类记下来。消息中心定时器调用。
void VEduSampleTrackedWindows();
// 巡查：本进程里「创建时就铺满整屏」的窗口不经过 SetWindowPos，钩子看不见，
// 只能靠这一趟枚举把它们也改成窗口。判据见 GuardWindow.cpp。
void VEduSweepFullScreenWindows();
// 窗口已经是整屏尺寸、这会儿才让它出现（ShowWindow）时，同一套判据同步补一刀，
// 免得屏幕上先铺满一整块、等 1.2 秒后的巡查才改小。
void VEduWindowIfFullScreen(HWND hWnd);
// 卸载时清掉跟踪表，避免把旧 hwnd 带到下一次注入。
void VEduResetWindowedState();
// 卸载/退出前把光标、裁剪区、BlockInput 恢复原状 —— 极域锁过之后没解，
// 光标会一直看不见，next 启动还以为是我们弄的。
void VRestoreInputState();
// 巡查兜底：光标被隐藏（显示计数器为负）时，借前台线程的手把计数拉回来。
// 定时器里调用，内部按 3 秒节流。
void VEnsureCursorVisible();
// 巡查兜底：键盘锁被压在驱动里（TDKeybd）时，钩子和 BlockInput 都够不着，
// 只能隔一会儿借极域自己的解锁导出清一次。定时器里调用，内部按 2 秒节流。
void VEnsureKeyboardUnlocked();
// 广播收尾的放行窗口：窗口没了就把 TDKeybd 的 IOCTL 全放过去，让宿主自己那条
// 解锁走完。不放行的话，收尾那条解锁会被「锁键盘一律吞掉」一起吞了。
void VKeyboardRelax(DWORD ms);
bool VKeyboardRelaxed();
// 把「窗口被改成窗口化」这件事告诉主程序，进主日志。异步，不阻塞钩子。
void VNotifyWindowed(HWND hWnd, const WCHAR* cls, int fromW, int fromH, int toW, int toH);
// 全屏请求问过之后的结论也进主日志：用户反馈「全屏还是铺满」时，先看有没有这一行。
void VNotifyFullScreenAsk(const WCHAR* cls, bool allow, int cx, int cy);
// 诊断用：把任意一行短文本送进主日志（hkb:diag）。异步，不阻塞调用方。
void VNotifyDiag(const WCHAR* text);
// 让主程序把帮助文档打开（被控窗口右键菜单里的「DzjsTrainer 帮助」）。
void VNotifyShowHelp();
// 告诉主程序「刚刚挡下了一次关机」。内部会起线程走 WM_COPYDATA，不阻塞调用方。
void VNotifyShutdownBlocked(const wchar_t* api);
// 只记录模式下的动作记录：按总量采样，避免热路径刷爆日志文件。
void VRecordHook(const wchar_t* name, const wchar_t* fmt, ...);
// 与 VRecordHook 相同，但日志写「BLOCK ...」，表示这次真的挡下来了。
void VRecordBlock(const wchar_t* name, const wchar_t* fmt, ...);
// 把地址翻成所属模块的名字写进 debug 日志（ExitProcess / 未处理异常用）。
void VLogAddressModule(const wchar_t* tag, PVOID address);
// 记下「刚刚进过哪个钩子」。环形缓冲，不写盘：崩溃时由 VCrashReportWrite 导出来。
// 宿主崩在自己的代码里、日志又停在心跳时，这个序列是唯一能看出「最后一跳是谁」的东西。
void VHookMark(const wchar_t* name);
// 把崩溃现场写进 DzjsTrainerHooks-crash.log：寄存器、出错指令的字节、栈上能认出来的
// 返回地址、以及最近若干个钩子调用。句柄在初始化时打开，崩溃时只 WriteFile，
// 不碰 CreateFile / 日志锁 —— 这两样在崩溃上下文里都可能卡住。
void VCrashReportWrite(EXCEPTION_POINTERS* info);
// 视频流替换是否开启（g_VideoProps 定义在 DzjsTrainerHooks.cpp，guard 模块看不到它）。
bool VVideoReplacementEnabled();
extern bool doNotShowVirusWindow, forceDisableWatchDog;
extern bool whitePreviewOnly, captureHelperForwarding;
// 「进程注入」通用宿主标记（定义在 DzjsTrainerHooks.cpp）。
// g_eduHost 表示宿主同时命中 EduProducts.h 的产品表，显示域按极域口径处理。
extern bool g_customHost, g_customHookMinimal, g_eduHost;
// 排查开关：整域/只帧替换的显示钩子是否跳过（见 DzjsTrainerHooks.cpp 的定义处）。
extern bool g_skipDisplayHooks, g_skipFrameHooks;
extern bool isLocked, gbCurrentIsTop, isGbFounded;
extern std::list<std::wstring> runOPWhiteList;
extern bool forceKill;
extern int wdCount;
extern WCHAR mainIniPath[MAX_PATH];
extern WCHAR mainFullPath[MAX_PATH];
extern WCHAR mainDir[MAX_PATH];
extern WCHAR currOpCfPath[MAX_PATH];
extern WCHAR currOpCfPararm[MAX_PATH];
extern HWND gbWindow;
extern DWORD currentPid;

// 原始函数指针（VInstallHooks 用 GetProcAddress 填充）
extern fnTDAjustCreateInstance faTDAjustCreateInstance;
extern fnUnLockLocalInput UnLockLocalInput;
extern fnSetWindowPos raSetWindowPos;
extern fnMoveWindow raMoveWindow;
extern fnSetForegroundWindow raSetForegroundWindow;
extern fnBringWindowToTop faBringWindowToTop;
extern fnDeviceIoControl raDeviceIoControl;
extern fnCreateFileA faCreateFileA;
extern fnCreateFileW faCreateFileW;
extern fnSetWindowsHookExA faSetWindowsHookExA;
extern fnDeferWindowPos faDeferWindowPos;
extern fnSendInput faSendInput;
extern fnmouse_event famouse_event;
extern fnChangeDisplaySettingsW faChangeDisplaySettingsW;
extern fnTDDeskCreateInstance faTDDeskCreateInstance;
extern fnSetWindowLongA faSetWindowLongA;
extern fnSetWindowLongW faSetWindowLongW;
// x64 宿主改样式的真实入口。32 位没有这个导出，钩子自动跳过。
extern fnSetWindowLongPtrW faSetWindowLongPtrW;
extern fnShowWindow faShowWindow;
extern fnShowWindowAsync faShowWindowAsync;
// shell 可用性那一半（任务栏/开始菜单被 EnableWindow(FALSE)）。见 GuardWindow.cpp
// 的 hkEnableWindow：只挡「关」，放行「开」。
extern fnEnableWindow faEnableWindow;
// 宿主窗口的鼠标捕获请求（Veyon LockWidget 的 grabMouse）。见 hkSetCapture。
extern fnSetCapture faSetCapture;
// 光标与输入封锁（GuardInput.cpp）。allowControl 关着的时候一律不生效。
extern fnShowCursor faShowCursor;
extern fnClipCursor faClipCursor;
extern fnSetCursorPos faSetCursorPos;
extern fnBlockInput faBlockInput;
extern fnSetCursor faSetCursor;
// 底层同名导出（win32u，Win7 上退到 user32）。没导出时为 NULL，钩子自动跳过。
extern fnNtUserShowCursor faNtUserShowCursor;
extern fnNtUserClipCursor faNtUserClipCursor;
extern fnNtUserSetCursorPos faNtUserSetCursorPos;
extern fnNtUserBlockInput faNtUserBlockInput;
extern fnNtUserSetCursor faNtUserSetCursor;
extern fnExitWindowsEx faExitWindowsEx;
// 关机拦截的另外几条路（advapi32 / ntdll）。解析失败时对应钩子不装。
extern fnInitiateShutdownW faInitiateShutdownW;
extern fnInitiateShutdownA faInitiateShutdownA;
extern fnInitiateSystemShutdownExW faInitiateSystemShutdownExW;
extern fnInitiateSystemShutdownExA faInitiateSystemShutdownExA;
extern fnInitiateSystemShutdownW faInitiateSystemShutdownW;
extern fnInitiateSystemShutdownA faInitiateSystemShutdownA;
extern fnNtShutdownSystem faNtShutdownSystem;
extern fnNtSetSystemPowerState faNtSetSystemPowerState;
extern fnNtInitiatePowerAction faNtInitiatePowerAction;
extern fnShellExecuteW faShellExecuteW;
extern fnShellExecuteExW faShellExecuteExW;
extern fnCreateProcessA faCreateProcessA;
extern fnCreateProcessW faCreateProcessW;
extern fnDwmEnableComposition faDwmEnableComposition;
extern fnWinExec faWinExec;
extern fnCallNextHookEx faCallNextHookEx;
extern fnGetDesktopWindow faGetDesktopWindow;
extern fnGetWindowDC faGetWindowDC;
extern fnEncodeToJPEGBuffer faEncodeToJPEGBuffer;
extern fnBitBlt fpBitBlt;
// 截屏的另外三条路（移植自 R3ShieldCore/screen_guard.cpp）。
// 只钩 BitBlt 挡不住截屏：GetDC(NULL) 之后直接 GetDIBits 读像素、
// 或者 StretchBlt 缩放拷贝、或者 PrintWindow 按窗口抓，都能绕过去。
extern fnPrintWindow faPrintWindow;
extern fnGetDIBits faGetDIBits;
extern fnStretchBlt faStretchBlt;
// 自绘广播窗口的另外两条贴图路径（只给强制窗口化用，挡屏不碰它们）。
extern fnSetDIBitsToDevice faSetDIBitsToDevice;
extern fnStretchDIBits faStretchDIBits;
extern fnSetWindowsHookExW faSetWindowsHookExW;
extern fnGetForegroundWindow faGetForegroundWindow;
extern fnCreateDCW faCreateDCW;
extern fnEnableMenuItem faEnableMenuItem;
extern fnSetClassLongA faSetClassLongA;
extern fnSetClassLongW faSetClassLongW;
extern fnUnhookWindowsHookEx faUnhookWindowsHookEx;
extern fnPostMessageW faPostMessageW;
extern fnSendMessageW faSendMessageW;
extern fnTerminateProcess faTerminateProcess;
extern fnExitProcess faExitProcess;
extern fnFilterConnectCommunicationPort faFilterConnectCommunicationPort;

extern bool loaded;
extern HHOOK g_hhook;
extern HMODULE hLibTDMaster;
// 极域防破解驱动的设备句柄（VOpenFuckDrivers / VCloseFuckDrivers 管理）
extern HANDLE hDeviceTDKeybd, hDeviceTDProcHook, hDeviceTDNetFilter;
// 卸载信号：后台线程的循环条件里每轮都会读它，所以是 volatile。
extern volatile bool g_Unloading;
extern ReplaceState::ExternalSurface g_surface;
extern ReplaceState::FrameStore g_frames;

// 安装标记：seq 与编号一一对应
extern BOOL hk1, hk2, hk3, hk4, hk5, hk6, hk7, hk8, hk9, hk10;
extern BOOL hk11, hk12, hk13, hk14, hk15, hk16, hk17, hk18, hk19, hk20;
extern BOOL hk21, hk22, hk23, hk24, hk25, hk26, hk27, hk28, hk29, hk30;
extern BOOL hk31, hk32, hk33, hk34, hk35, hk36, hk37, hk38, hk39, hk40;
extern BOOL hk41;
// hk42..hk45 从 R3ShieldCore 移植：截屏另外三条路 + SetWindowsHookExW。
extern BOOL hk42, hk43, hk44, hk45;
// hk46..hk52：关机拦截。
extern BOOL hk46, hk47, hk48, hk49, hk50, hk51, hk52;
// hk53..hk57：光标与输入封锁（ShowCursor / ClipCursor / SetCursorPos / BlockInput / SetCursor）。
extern BOOL hk53, hk54, hk55, hk56, hk57;
// hk58..hk62：底层 NtUser* 入口（win32u，Win7 退到 user32）。
extern BOOL hk58, hk59, hk60, hk61, hk62;
// hk63：ExitProcess。只记录 —— 宿主闪退时要能看出是它自己退的，还是被谁结束的。
extern BOOL hk63;
// hk64：ShowWindowAsync。跨进程藏桌面的那条路，见 hkShowWindowAsync。
extern BOOL hk64;
// hk65：SetWindowLongPtrW。64 位宿主改样式只走这一条。
extern BOOL hk65;
// hk68：EnableWindow。shell 表面「藏 + 禁用」的后半条，见 hkEnableWindow。
// 66/67 是窗口化时按需装的 DIB 贴图钩（不在注册表里），这里往后取号。
extern BOOL hk68;
// hk69：SetCapture。窗口化之后不再让宿主把鼠标捕获抓回自己手里。
extern BOOL hk69;
// hk66/hk67：SetDIBitsToDevice / StretchDIBits。只在强制窗口化时按需装，
// 用来把「不建内存 DC、直接把解码好的像素糊到窗口上」的产品也缩下来。
extern BOOL hk66, hk67;
// hk70/hk71：InitiateShutdownW/A。Veyon 电源控制走这条，不是老的 InitiateSystemShutdownEx*。
extern BOOL hk70, hk71;

extern volatile LONG inputHookLogCount;
extern volatile LONG captureHelperProcessLogCount;
extern volatile LONG jpegHookAttempted;
extern volatile LONG jpegHookLogPending;
extern volatile LONG frameReplacementReported;
extern volatile LONG frameReplacementInvalidReported;
extern volatile LONG frameReplacementLogPending;
extern volatile LONG frameReplacementLogWidth;
extern volatile LONG frameReplacementLogHeight;
extern volatile LONG frameReplacementLogStride;
extern volatile LONG debugLogWriting;
extern volatile LONG bitBltCallCount;
extern volatile LONG jpegCallCount;
extern volatile LONG watchdogRunning;
extern SRWLOCK handleMsgLock;
extern WCHAR debugLogPath[MAX_PATH];

// ---------------------------------------------------------------------------
// DzjsTrainerHooks.h 未覆盖、但 guard 模块会调用的辅助函数
// ---------------------------------------------------------------------------
std::wstring VGetExtension(std::wstring path);
bool VIsInIllegalCanSizeWindows(HWND hWnd);
bool VIsInIllegalWindowMessage(UINT msg);
bool VIsWindowGb(HWND hWnd);
bool VIsWindowHp(HWND hWnd);
bool VIsWindowGbOrHp(HWND hWnd);
// 读窗口标题，保证不往窗口里投递 WM_GETTEXT。GetWindowText 对本进程窗口就是
// SendMessage，在窗口钩子里调它会同步重入宿主正在搭的那个窗口过程 —— 伽卡他卡
// 反复崩在 0x466B4A（call [eax+0x18C]，eax 还是 NULL）就是这条路径。
// 结果按 hwnd 缓存 3 秒；本进程的窗口走 InternalGetWindowText —— 系统调用，
// 不经过窗口过程，同线程跨线程都不会重入。
bool VWindowTitle(HWND hWnd, wchar_t* buf, int cch);
void VSwitchLockState(bool l);
void VSwitchLockState(HWND hWnd, bool l);
BOOL VInjectHookIntoProcess(HANDLE process);
void VAppendStatusLine(const std::wstring& status);
