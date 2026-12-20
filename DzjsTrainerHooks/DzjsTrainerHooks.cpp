
// JiYuKillerVirus.cpp : 定义 DLL 应用程序的导出函数。
//

#include "stdafx.h"
#include "DzjsTrainerHooks.h"
#include "resource.h"
#include "StringHlp.h"
#include "StringSplit.h"
#include "HookEngine.h"
#include "ReplaceCodec.h"
#include "ReplaceState.h"
#include "HooksCommon.h"
#include "GuardWindow.h"
#include "GuardProcess.h"
#include "GuardInput.h"
#include "GuardUnlock.h"
#include "GuardAntiDebug.h"
#include "GuardDisplay.h"
#include "DxgiCapture.h"
// 电子教室产品识别表与主程序共用一份（DzjsTrainer/EduProducts.h）：
// 主程序用它决定往哪个进程注入，这里用同一张表判断注入进来的宿主是不是
// 「已知电子教室」，两边分开维护迟早会对不上。
#include "EduProducts.h"
#include <list>
#include <string>
#include <vector>
#include <set>
#include <stdarg.h>
#include <time.h>
#include <stdio.h>
#include <Shlwapi.h>
#include <ShellAPI.h>
#include <CommCtrl.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <TlHelp32.h>
#include <new>
#include <gdiplus.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

#define TIMER_WATCH_DOG_SRV 10011
#define TIMER_AUTO_HIDE 10012
#define TIMER_COUNTDOWN_TICK 10013
#define TIMER_LIGNT_DELAY1 10014
#define TIMER_LIGNT_DELAY2 10015
#define TIMER_UI_HEARTBEAT 10016
// 强制窗口化后每隔一会儿看一眼窗口尺寸：用户手动拖过的按窗口类记下来。
#define TIMER_WINDOWED_SAMPLE 10017

// 构建标记只在这里写一次：debug 日志和崩溃报告都取它。
// 以前两处各写一份，改日志那行忘了改报告那行，结果新构建崩出来的报告
// 顶着旧版本号，白查一轮「到底跑的是哪个 DLL」。
static const wchar_t kBuildTag[] = L"20261220-weeback";

// 窗口那边（GuardWindow.cpp）也要在日志里带构建标记：debug 日志一旦被截断，
// 加载时打的那一行 `hooks build=` 就没了，光看别的标记判断不出跑的是哪一版。
const wchar_t* VHooksBuildTag() { return kBuildTag; }

#define DirectorySeparatorChar L'\\'
#define AltDirectorySeparatorChar  L'/'
#define VolumeSeparatorChar  L':'

#define IDC_SW_STATUS_FAKEFULL 20001
#define IDC_SW_STATUS_LOCKED 20002
#define IDC_SW_STATUS_MAIN 20003
#define IDC_SW_STATUS_MAIN_OUT 20004
#define IDC_SW_STATUS_MAIN_FLASH 20005
#define IDC_SW_STATUS_RB_FLASH 20006
#define IDC_SW_STATUS_RB 20007
#define IDC_SW_STATUS_RB_FAIL 20008
#define IDC_SW_STATUS_RB_FAIL_FLASH 20009
#define IDC_SW_STATUS_RB_FLASH_FAST 20010

// 极域工具条上那两个按钮转发过来用的命令 ID。它们不是我们加的菜单项。
#define IDM_TOPMOST 25600
#define IDM_FULL 25601

// INVALID_HHOOK_MOUSE / INVALID_HHOOK_KEYBOARD 已移到 HooksCommon.h 供 guard 模块共用

using namespace std;

extern HINSTANCE hInst;

WNDPROC jiYuWndProc;
WNDPROC jiYuTDDeskWndProc;
list<HWND>  jiYuWnds;
list<HWND>  jiYuWndCanSize;

// jiYuWnds / jiYuWndCanSize 会被**多个线程并发读写**：钩子在极域的各个线程里跑，
// VIsInIllegalWindows 遍历它们的同时，别的线程可能正在 push_back / remove。
// std::list 被并发修改会让遍历陷入死循环 —— 表现就是**目标进程挂起**（AppHangB1），
// 而且不打日志、不崩溃。加锁保护。
static CRITICAL_SECTION g_wndListCs;
static volatile LONG g_wndListCsInit = 0;
static void VEnsureWndListCs()
{
	if (InterlockedCompareExchange(&g_wndListCsInit, 1, 0) == 0)
		InitializeCriticalSection(&g_wndListCs);
}
// 临界区本身留在主翻译单元；VWndListGuard 的构造/析构通过下面两个外部函数
// 进入，这样 guard 模块也能使用同一个锁而不需要把 CRITICAL_SECTION 变成 extern。
void VLockWndList() { VEnsureWndListCs(); EnterCriticalSection(&g_wndListCs); }
void VUnlockWndList() { LeaveCriticalSection(&g_wndListCs); }
HWND jiYuGBWnd = NULL;
HWND jiYuGBDeskRdWnd = NULL;
HWND jiYuGBToolWnd = NULL;
int jiYuGBToolHeight = 0;

enum jiYuVersions {
	jiYuVersionsAuto,
	jiYuVersions40,
	jiYuVersions402016HH,
};
jiYuVersions jiYuVersion = jiYuVersionsAuto;

HWND hWndMsgCenter = NULL;
HWND hListBoxStatus = NULL;
std::vector<std::wstring> statusLines;

// 主窗口标题是展示文案：用户自改版把 MAIN_WND_NAME 换成了
// "Dzjs Trainer · 设备防护中心"，而窗口类名 MAIN_WND_CLS_NAME
// (DzjsTrainerNativeWindow) 一直没变。这里原来只按两个历史标题查找，
// 标题一改就永远返回 NULL，VSendMessageBack() 于是误判「与主程序失去联系」
// 并弹出 IDD_OUTCTL —— 即使主窗口明明在。改为优先按类名查找，
// 标题只作为兼容旧版本 / 改版文案的 fallback。
constexpr wchar_t kDzjsControlWindowClass[]   = L"DzjsTrainerNativeWindow";
constexpr wchar_t kDzjsDisplayWindowTitle[]   = L"Dzjs Trainer \u00b7 \u8bbe\u5907\u9632\u62a4\u4e2d\u5fc3";
constexpr wchar_t kDzjsControlWindowTitle[]   = L"Dzjs Trainer Main Window";
constexpr wchar_t kLegacyControlWindowTitle[] = L"JiYu Trainer Main Window";

static HWND FindControlWindow()
{
	HWND window = FindWindowW(kDzjsControlWindowClass, nullptr);
	if (window) return window;
	window = FindWindowW(nullptr, kDzjsDisplayWindowTitle);
	if (window) return window;
	window = FindWindowW(nullptr, kDzjsControlWindowTitle);
	if (window) return window;
	return FindWindowW(nullptr, kLegacyControlWindowTitle);
}

HWND desktopWindow, fakeDesktopWindow;
HWND mainWindow;

HANDLE hThreadMain = NULL;
HANDLE hThreadInitialize = NULL;
DWORD uiThreadId = 0;
DWORD initializeThreadId = 0;
const UINT WM_HOOK_INITIALIZED = WM_APP + 1;
const UINT WM_STATUS_APPEND = WM_APP + 2;
DWORD WINAPI VHookInitializeThread(LPVOID lpThreadParameter);
DWORD WINAPI VWatchdogThread(LPVOID lpThreadParameter);
DWORD WINAPI VSendMessageBackThread(LPVOID lpThreadParameter);
static void VNotifyLine(const WCHAR* format, ...);
DWORD WINAPI VHandleMsgThread(LPVOID lpThreadParameter);
DWORD WINAPI VHandshakeRetryThread(LPVOID lpThreadParameter);
BOOL VInjectHookIntoProcess(HANDLE process);
LRESULT hWndOpConformRs = 0;
LRESULT hWndOutOfControlConformRs = 0;
INT screenWidth, screenHeight;
bool outlineEndJiy = false;
HWND hWndOpConformNoBtn = NULL;
bool bandAllRunOp = false, allowNextRunOp = false, allowAllRunOp  = false, ProhibitKillProcess = false, ProhibitCloseWindow = false;
bool allowMonitor = false, allowControl = false, allowGbTop = false, fakeFull = false, gbFullManual = false,
doNotShowVirusWindow = true, forceDisableWatchDog = false;
// 光标可见性，默认开。与 allowControl 无关：教师控制的是输入，不是让指针消失。
bool keepCursorVisible = true;
// 键盘封锁，默认也开。同上：锁键盘不是「控制」，是让这台机器没法用。
bool blockKeyboardLock = true;
// 「是否动手」开关，默认全 0 = 只记录（见 HooksCommon.h 的说明）。
bool blockWindowOps = false, blockDriverAccess = false;
// 关机拦截默认开。理由见 HooksCommon.h —— 它不是「防护策略」里的可选项，
// 而是「机器别被教师端关掉」这条底线，所以 ini 缺键时按 TRUE 处理。
bool blockShutdown = true;
// 强制窗口化默认开：全屏请求一律改成工作区里的窗口，并摘掉置顶。
// askFullScreen 默认**关**：询问框是从宿主自己的 UI 线程弹的，框一开那条线程就停住，
// 广播画面不刷新、点击不响应。日志里 23 次询问有 6 次停了 7~41 秒，用户看到的就是
// 「很卡，系统没反应」——而且框常被广播层压在后面，用户根本不知道有东西在等他答。
bool forceWindowed = true, blockTopmost = true, askFullScreen = false;
int  windowedPercent = 70;
// 默认开：四条边都要能拖。ini 里写 EdgeResize=0 可以退回「只从标题条拖」。
bool edgeResizeKid = true;
// 用系统标题栏和边框，默认关。见 HooksCommon.h。
bool nativeFrame = false;
bool whitePreviewOnly = false;
// 「进程注入」功能：主程序把本 DLL 注入到用户指定的非极域进程时，
// VLoad() 走通用宿主分支。通用宿主不等待 LibTDMaster、不改教师端设置，
// 但仍需要装 hook 表，否则 DLL 只是被加载、什么都不做。
bool g_customHost = false;
// [CustomInject] Mode=minimal 时跳过极域专属的显示域/驱动通信/远程运行钩子。
bool g_customHookMinimal = false;
// 命中 EduProducts.h 的产品表：宿主是已知电子教室的学生端。
// 与泛化的 g_customHost 的区别是显示域 —— 这些产品的抓屏走常规 GDI
// （BitBlt / GetDIBits / PrintWindow），不像极域有自己的 LibDeskMonitor，
// 所以假桌面 + DC 拦截 + BitBlt 都得真的生效，否则「禁止教师看屏」形同虚设。
bool g_eduHost = false;
// 排查用开关（ini [JTSettings]，默认都关）：
//   SkipDisplayHooks=1  整个显示域一条都不装（JPEG/DXGI/DC 捕获/GetDIBits…）
//   SkipFrameHooks=1    只跳过帧替换那几条（BitBlt / GetDIBits / StretchBlt / PrintWindow）
// 伽卡他卡崩在它自己的代码里，怀疑是本进程的抓屏被替换后它自己算错，用这两个开关
// 一轮就能把范围切出来，不必每次重新编译。
bool g_skipDisplayHooks = false;
bool g_skipFrameHooks = false;
// 钩子调用跟踪开关，默认关（ini [JTSettings] HooksTrace=1 打开）。
// 声明必须早于 VIsInIllegalWindows —— 那里会用到它。
// 分域后 guard 模块也要读这个开关，故提升为外部链接（HooksCommon.h 里 extern）。
bool g_hookTrace = false;
bool captureHelperForwarding = false;
bool isLocked = false, gbCurrentIsTop = false, isGbFounded = false;
std::list<std::wstring> runOPWhiteList;
bool forceKill = false;
int wdCount = 0;
WCHAR mainIniPath[MAX_PATH];
WCHAR mainFullPath[MAX_PATH];
WCHAR mainDir[MAX_PATH];
WCHAR currOpCfPath[MAX_PATH];
WCHAR currOpCfPararm[MAX_PATH];
HWND gbWindow = NULL;
DWORD currentPid = 0;

fnTDAjustCreateInstance faTDAjustCreateInstance = NULL;

fnUnLockLocalInput UnLockLocalInput = NULL;
fnSetWindowPos raSetWindowPos = NULL;
fnMoveWindow raMoveWindow = NULL;
fnSetForegroundWindow raSetForegroundWindow = NULL;
fnBringWindowToTop faBringWindowToTop = NULL;
fnDeviceIoControl raDeviceIoControl = NULL;
fnCreateFileA faCreateFileA = NULL;
fnCreateFileW faCreateFileW = NULL;
fnSetWindowsHookExA faSetWindowsHookExA = NULL;
fnDeferWindowPos faDeferWindowPos = NULL;
fnSendInput faSendInput = NULL;
fnmouse_event famouse_event = NULL;
fnChangeDisplaySettingsW faChangeDisplaySettingsW = NULL;
fnTDDeskCreateInstance faTDDeskCreateInstance = NULL;
fnSetWindowLongA faSetWindowLongA = NULL;
fnSetWindowLongW faSetWindowLongW = NULL;
fnSetWindowLongPtrW faSetWindowLongPtrW = NULL;
fnShowWindow faShowWindow = NULL;
fnShowWindowAsync faShowWindowAsync = NULL;
fnEnableWindow faEnableWindow = NULL;
fnSetCapture faSetCapture = NULL;
fnShowCursor faShowCursor = NULL;
fnClipCursor faClipCursor = NULL;
fnSetCursorPos faSetCursorPos = NULL;
fnBlockInput faBlockInput = NULL;
fnSetCursor faSetCursor = NULL;
fnNtUserShowCursor faNtUserShowCursor = NULL;
fnNtUserClipCursor faNtUserClipCursor = NULL;
fnNtUserSetCursorPos faNtUserSetCursorPos = NULL;
fnNtUserBlockInput faNtUserBlockInput = NULL;
fnNtUserSetCursor faNtUserSetCursor = NULL;
fnExitWindowsEx faExitWindowsEx = NULL;
fnInitiateShutdownW faInitiateShutdownW = NULL;
fnInitiateShutdownA faInitiateShutdownA = NULL;
fnInitiateSystemShutdownExW faInitiateSystemShutdownExW = NULL;
fnInitiateSystemShutdownExA faInitiateSystemShutdownExA = NULL;
fnInitiateSystemShutdownW faInitiateSystemShutdownW = NULL;
fnInitiateSystemShutdownA faInitiateSystemShutdownA = NULL;
fnNtShutdownSystem faNtShutdownSystem = NULL;
fnNtSetSystemPowerState faNtSetSystemPowerState = NULL;
fnNtInitiatePowerAction faNtInitiatePowerAction = NULL;
fnShellExecuteW faShellExecuteW = NULL;
fnShellExecuteExW faShellExecuteExW = NULL;
fnCreateProcessA faCreateProcessA = NULL;
fnCreateProcessW faCreateProcessW = NULL;
fnDwmEnableComposition faDwmEnableComposition = NULL;
fnWinExec faWinExec = NULL;
fnCallNextHookEx faCallNextHookEx = NULL;
fnGetDesktopWindow faGetDesktopWindow = NULL;
fnGetWindowDC faGetWindowDC = NULL;
fnEncodeToJPEGBuffer faEncodeToJPEGBuffer = NULL;
fnBitBlt fpBitBlt = NULL;
fnPrintWindow faPrintWindow = NULL;
fnGetDIBits faGetDIBits = NULL;
fnStretchBlt faStretchBlt = NULL;
fnSetDIBitsToDevice faSetDIBitsToDevice = NULL;
fnStretchDIBits faStretchDIBits = NULL;
fnSetWindowsHookExW faSetWindowsHookExW = NULL;
fnGetForegroundWindow faGetForegroundWindow = NULL;
fnCreateDCW faCreateDCW = NULL;
fnEnableMenuItem faEnableMenuItem = NULL;
fnSetClassLongA faSetClassLongA = NULL;
fnSetClassLongW faSetClassLongW = NULL;
fnUnhookWindowsHookEx faUnhookWindowsHookEx = NULL;
fnPostMessageW  faPostMessageW = NULL;
fnSendMessageW faSendMessageW = NULL;
fnTerminateProcess faTerminateProcess = NULL;
fnExitProcess faExitProcess = NULL;
fnFilterConnectCommunicationPort faFilterConnectCommunicationPort = NULL;


bool loaded = false;

// ---- 生命周期 ----
// 卸载与初始化跑在两个线程上（卸载是宿主外面 CreateRemoteThread 进来的），
// 只有 loaded 一个 bool 根本不够用：它在 VLoad 的最后一行才置位，而 VRunMain
// 早在中途就起了消息线程、初始化线程、重试线程。卸载赶在这时进来，看到
// loaded == false 就什么都不清，接着 FreeLibrary —— 线程醒来跳进已解除映射
// 的代码。下面这三个状态就是补这个洞。
static volatile LONG g_loadState = 0;      // 0 未开始 / 1 正在 Load / 2 Load 已结束
static volatile LONG g_started = 0;        // 1 = 走过会起线程、装钩子的分支
static volatile LONG g_unloadGuard = 0;    // 1 = 已有线程在卸载

// 长生命周期后台线程的登记数。卸载时先置 g_Unloading，再等它归零。
// 这些线程的 HANDLE 在创建处就 Close 了，没别的地方能 Join。
static volatile LONG g_workers = 0;

static void VWorkerEnter()
{
	InterlockedIncrement(&g_workers);
}

static void VWorkerLeave()
{
	InterlockedDecrement(&g_workers);
}

// 长生命周期线程入口放一行就够，函数里几条 return 都覆盖。
struct VWorkerScope
{
	VWorkerScope() { VWorkerEnter(); }
	~VWorkerScope() { VWorkerLeave(); }
	VWorkerScope(const VWorkerScope&) = delete;
	VWorkerScope& operator=(const VWorkerScope&) = delete;
};

static bool VWaitWorkersExit(DWORD timeoutMs)
{
	const ULONGLONG deadline = GetTickCount64() + timeoutMs;
	for (;;) {
		if (InterlockedCompareExchange(&g_workers, 0, 0) == 0) return true;
		if (GetTickCount64() >= deadline) return false;
		Sleep(10);
	}
}

// DllMain 在创建 bootstrap 线程之前就调它：从「DLL 已加载」到「bootstrap 线程
// 真正跑起来」之间有一小段，卸载如果落在这段里，会以为什么都没有而直接放行。
void VMarkLoadStarted()
{
	InterlockedExchange(&g_loadState, 1);
}

void VMarkLoadFinished()
{
	InterlockedExchange(&g_loadState, 2);
}

// 「闪退」的另一种死法是未处理异常：进程直接没了，我们的卸载逻辑一次都不会跑，
// 日志停在最后一条心跳。这个过滤器只写日志，判断权还给宿主原来的那个。
static LPTOP_LEVEL_EXCEPTION_FILTER g_prevExceptionFilter = NULL;
static bool g_exceptionFilterSet = false;
// 崩溃时把「最后进过的几个钩子」也写进主日志。出事时用户手上常常只有
// DzjsTrainerHooks-debug.log，crash 日志留在被注入的机器上没拷回来。
static void VCrashMirrorHooks();

static LONG WINAPI VTrainerUnhandledException(EXCEPTION_POINTERS* info)
{
	// 先把现场写进单独的崩溃文件，再交还给宿主原来的过滤器。
	VCrashReportWrite(info);
	if (info && info->ExceptionRecord)
	{
		VLogAddressModule(L"unhandled exception", info->ExceptionRecord->ExceptionAddress);
		VDebugLog(L"unhandled exception code=0x%08X flags=0x%X pid=%lu",
			info->ExceptionRecord->ExceptionCode, info->ExceptionRecord->ExceptionFlags,
			GetCurrentProcessId());
		// 崩溃报告写在宿主自己的目录里，出事时常常只拷回来这一份主日志。把能定案的
		// 几项也镜像进来：这次是读还是写、访问了哪个地址、栈指针在哪、外层是谁调的。
		const EXCEPTION_RECORD* er = info->ExceptionRecord;
		const CONTEXT* ctx = info->ContextRecord;
		const unsigned long long p0 = er->NumberParameters > 0
			? (unsigned long long)er->ExceptionInformation[0] : 0ull;
		const unsigned long long p1 = er->NumberParameters > 1
			? (unsigned long long)er->ExceptionInformation[1] : 0ull;
#ifdef _M_IX86
		VDebugLog(L"crash detail write=%llu access=0x%llX eip=%p esp=%p ebp=%p",
			p0, p1,
			ctx ? (PVOID)(ULONG_PTR)ctx->Eip : NULL,
			ctx ? (PVOID)(ULONG_PTR)ctx->Esp : NULL,
			ctx ? (PVOID)(ULONG_PTR)ctx->Ebp : NULL);
		if (ctx) {
			DWORD frame = ctx->Ebp;
			for (int i = 0; i < 8 && frame >= 0x10000; ++i) {
				DWORD ret = 0;
				DWORD next = 0;
				__try {
					ret = *(const DWORD*)(frame + 4);
					next = *(const DWORD*)frame;
				}
				__except (EXCEPTION_EXECUTE_HANDLER) {
					break;
				}
				if (ret < 0x10000) break;
				VLogAddressModule(L"crash frame", (PVOID)(ULONG_PTR)ret);
				// 帧指针只许往上走：往下就是环，立刻停。
				if (next <= frame) break;
				frame = next;
			}
		}
#else
		VDebugLog(L"crash detail write=%llu access=0x%llX rip=%p rsp=%p rbp=%p",
			p0, p1,
			ctx ? (PVOID)(ULONG_PTR)ctx->Rip : NULL,
			ctx ? (PVOID)(ULONG_PTR)ctx->Rsp : NULL,
			ctx ? (PVOID)(ULONG_PTR)ctx->Rbp : NULL);
#endif
	}
	VCrashMirrorHooks();
	if (g_prevExceptionFilter) return g_prevExceptionFilter(info);
	return EXCEPTION_CONTINUE_SEARCH;
}

HHOOK g_hhook = NULL;

struct VideoStreamProps {
	bool m_EnableModifyVideoStream = false;
	int m_Width = 0;
	int m_Height = 0;
	HWND m_hPulseWnd = NULL;
} g_VideoProps;

// 视频流替换画面：外部传入的替换 DC（所有权在调用方）。
// 原 g_HdcMem / g_HdcMemCs / g_HdcMemCsInit / g_HdcMemRefs / g_HdcMemPending
// 五个全局收成一个对象，临界区、引用计数、延迟删除都在对象内部（见 ReplaceState.h）。
ReplaceState::ExternalSurface g_surface;
// 卸载信号。后台线程的循环条件里会读它，volatile 才能保证每轮都真的去内存重读。
volatile bool g_Unloading = false;

// 视频流自定义图片替换(JPEG 预览与 H.264 backing bitmap 共用的像素来源)
// 原 g_ImgData / g_ImgDibData / g_ImgW / g_ImgH / g_ImgDibStride / g_ImgRefs /
// g_ImgCs / g_ImgCsInit / g_ImgValid / g_ImgPendingBuffers 十个全局收成一个对象。
ReplaceState::FrameStore g_frames;

// 视频替换由独立 Media Foundation 线程解码；捕获热路径只读取已发布的当前帧。
HANDLE g_VideoThread = NULL;
HANDLE g_VideoStopEvent = NULL;
CRITICAL_SECTION g_VideoCs;
bool g_VideoCsInit = false;
volatile bool g_VideoFrameActive = false;
std::wstring g_VideoImagePath;
std::wstring g_VideoPath;
bool g_VideoLoop = true;
std::wstring g_VideoMode = L"video";
// 已经发布到 g_frames 里的那张替换图。hk:reset 只重读 ini，图八成没换 —— 重解码
// 一次就是 GDI+ 解码 + 整帧拷贝，日志里 2 分钟白白重载了 8 次。判「已发布的那张」
// 而不是「配置里的那条」：解码失败时还要能重试。
WCHAR g_publishedImagePath[MAX_PATH] = { 0 };
struct ReplacementVideoContext {
	std::wstring path;
	bool loop;
	HANDLE stopEvent;
};
static DWORD WINAPI VReplacementVideoThread(LPVOID parameter);
// 三层 JPEG 钩覆盖:实现体 inline / 多模块 IAT / GetProcAddress 拦截
struct JpegIatPatch { ULONG_PTR* entry; ULONG_PTR orig; };
std::vector<JpegIatPatch> g_JpegIatPatches;        // 被改写的 EncodeToJPEGBuffer IAT 槽(卸载还原)
std::vector<JpegIatPatch> g_JpegI422IatPatches;    // 被改写的 EncodeToJPEGBufferI422 IAT 槽
std::vector<JpegIatPatch> g_GpaIatPatches;         // 被改写的 GetProcAddress IAT 槽
volatile bool g_JpegIATHooked = false;             // 任一 EncodeToJPEGBuffer IAT 钩生效
volatile bool g_JpegI422Hooked = false;
volatile bool g_JpegImplHooked = false;            // EncodeToJPEGBuffer 实现体 inline 钩生效
volatile bool g_JpegI422ImplHooked = false;
volatile bool g_JpegGpaHooked = false;             // GetProcAddress 钩是否生效
HMODULE g_hLibJPEG20 = NULL;                        // LibJPEG20 模块基址
static FARPROC (WINAPI *g_pfGetProcAddress)(HMODULE, LPCSTR) = NULL;
// EncodeToJPEGBufferI422 原始函数指针(I422 格式编码,参数布局与 RGB 版一致:
// pixels@+8, width@+c, height@+10, stride@+14, jpegOutput@+18, jpegLength@+1c)
typedef int (__cdecl* fnEncodeToJPEGBufferI422)(const BYTE* pixels, int width, int height, int stride, BYTE* jpegOutput, DWORD* jpegLength, int quality, int reserved1, int reserved2);
static fnEncodeToJPEGBufferI422 faEncodeToJPEGBufferI422 = NULL;

// ============================================================================
// DispFilter.dll DXGI 屏幕捕获拦截("打开看"实时画面)
// IDA 实证:DispFilter.dll 仅按序号导出;ordinal 1 = DispDXGIBitBlt(真正读取指定
// RECT 的桌面像素),ordinal 4 = DispDXGIGetScreenUpdate(仅取脏矩形/更新信息,非像素)。
// DispDXGIBitBlt 把 DXGI 桌面帧以 RGBA/BGRA(每像素 4 字节)逐行 memcpy 进调用方
// 缓冲 lpbyBits(宽高由传入 RECT 计算)。原始函数返回后把整块像素填成不透明黑
// (B=G=R=0, A=0xFF) => 教师端"打开看"看到纯黑。
// 加载关系:StudentMain 经 LibDeskMonitor::TDDeskCreateInstance -> libTDDesk2
// (LoadLibraryW("DispFilter.dll")) 在"打开看"开始时动态加载 DispFilter,故 DispFilter
// 落在 StudentMain 进程内;DispcapHelper 也可能加载它。此钩在任一加载了 DispFilter
// 的进程内安装(由 GetModuleHandleW 判定),不限定具体进程。
// ============================================================================
typedef BOOL (__cdecl *fnDispDXGIBitBlt)(void* pRect, BYTE* lpbyBits);
static fnDispDXGIBitBlt g_origDispDXGIBitBlt = NULL;
volatile bool g_DispDXGIHooked = false;

// ordinal 4 = DispDXGIGetScreenUpdate(outputIndex, update)。update 只保存脏矩形，
// 不包含像素；教师端会保留上一帧中未列入脏区的桌面内容。
struct DispDXGIScreenUpdate {
	DWORD count;
	RECT rects[200];
};
static_assert(sizeof(DispDXGIScreenUpdate) == 0xC84, "unexpected DispDXGIScreenUpdate layout");
typedef BOOL (__cdecl *fnDispDXGIGetScreenUpdate)(int outputIndex, DispDXGIScreenUpdate* update);
static fnDispDXGIGetScreenUpdate g_origDispDXGIGetScreenUpdate = NULL;
volatile bool g_DispDXGIGetScreenUpdateHooked = false;
static volatile LONG g_DispDXGIInstallLock = 0;
static volatile LONG g_DispDXGIRetryStarted = 0;
// VInstallHooks 会被重复调用（运行中切换开关时补装），远程注入线程只能起一次，
// 否则每调一次就多一个线程在枚举并注入捕获辅助进程。
static volatile LONG g_remoteInjectStarted = 0;
static volatile LONG g_DispDXGILastUpdateTick[2] = { 0, 0 };
// 替换视频在播时，"整屏都算脏"要一直续着，不能一次性。
//
// 宿主取一帧不是只问一次：日志里一帧之内会出现三次 GetScreenUpdate（count=0 的探询、
// 真正取帧的那次、以及复查）。原来的实现是"每个解码帧把标志置 1，谁先读到谁清零"，
// 于是探询那次把标志吃掉，真正取帧的那次拿到的还是真实桌面的几个小脏矩形 ——
// 教师端只更新那几小块，替换画面看着就是卡住不动。这里改成存"到期时刻"：
// 只要还在有效期内，每次调用都返回整屏。
static volatile LONG g_DispDXGIFullRefreshUntil[2] = { 0, 0 };
// 有效期：比一个取帧周期长一点就够。宿主 10fps 时是 100ms，留 4 倍余量；
// 视频真的停了就不再续期，静态画面没必要每帧重发整屏。
constexpr LONG kFullRefreshHoldMs = 400;

// 替换视频在播时接管宿主采集时钟（详见 hkDispDXGIGetScreenUpdate 顶部）。
// 宿主取帧是"新帧驱动"的：DXGI 没有新画面就按超时（实测约 100ms）返回一次，
// 于是替换画面被卡在 10fps；学生端鼠标一动，合成器报新帧，宿主立刻抓帧，
// 画面就"突然流畅"。这里按目标间隔自己给节拍，绕过那次超时等待。
constexpr LONG kDriveFrameIntervalMs = 33;   // 约 30fps
static volatile LONG g_DispDXGIDriveTick[2] = { 0, 0 };
static std::set<DWORD> g_injectedCaptured;   // 已注入的捕获辅助进程 pid(幂等去重)

// LoadLibrary 钩:DispFilter.dll 一旦被 LoadLibrary 立即装入 DispDXGI 捕获钩,消除首帧空窗。
typedef HMODULE (WINAPI *fnLoadLibraryW)(LPCWSTR);
typedef HMODULE (WINAPI *fnLoadLibraryExW)(LPCWSTR, HANDLE, DWORD);
static fnLoadLibraryW g_pfLoadLibraryW = NULL;
static fnLoadLibraryExW g_pfLoadLibraryExW = NULL;
static bool hkLLW = false, hkLLX = false;
static HMODULE WINAPI hkLoadLibraryW(LPCWSTR lpLibFileName);
static HMODULE WINAPI hkLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags);
static DWORD WINAPI VDispDXGIHookRetryThread(LPVOID);
void VStartDispDXGIHookRetryThread();

// DispcapHelper 等独立进程:等待 LibJPEG20 加载后再装入三层 JPEG 钩(声明在前,定义在 VEnsureJPEGHook 之后)
static void VStartJpegHookRetryThread();
static DWORD WINAPI VRemoteInjectThread(LPVOID);   // 枚举并注入已存在的捕获辅助进程

// ============================================================================
// LibDeskMonitor.dll GDI 抓屏拦截("打开看"实时画面)
// IDA 实证:LibDeskMonitor 静态导入 GDI 原语 BitBlt/StretchBlt/CreateCompatibleDC/
// CreateCompatibleBitmap,且 sub_10001570 把"源窗口 DC" BitBlt 进内存位图(捕获)。
// 之前的屏幕遮挡钩(GetDesktopWindow/GetWindowDC/CreateDCW)拦不到它:源窗口 DC 由
// MFC CWnd::GetDC 取自控制器直接给出的窗口句柄,不经过这几个 API。
// => 直接钩 LibDeskMonitor 自身的 BitBlt/StretchBlt IAT,在 screen->memory 捕获后
//    用 PatBlt(BLACKNESS) 把目标内存位图刷黑,教师端"打开看"即见纯黑。
// ============================================================================
typedef BOOL (WINAPI* fnLdmBitBlt)(HDC, int, int, int, int, HDC, int, int, DWORD);
typedef BOOL (WINAPI* fnLdmStretchBlt)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD);
static fnLdmBitBlt g_origLdmBitBlt = NULL;
static fnLdmStretchBlt g_origLdmStretchBlt = NULL;
typedef BOOL (WINAPI* fnGdiFlush)(void);
static fnGdiFlush g_origDesk2GdiFlush = NULL;
volatile LONG g_ldmCaptureReent = 0;            // 重入守卫(PatBlt 不应再进 BitBlt)
volatile bool g_LdmCaptureHooked = false;
volatile bool g_Desk2GdiFlushHooked = false;
volatile LONG g_ldmCaptureLogCount = 0;          // 调试日志节流计数
struct LdmIatPatch { ULONG_PTR* entry; ULONG_PTR orig; };
std::vector<LdmIatPatch> g_LdmIatPatches;        // 被改写的 LibDeskMonitor IAT 槽(卸载还原)
static void VEnsureLibDeskMonitorCaptureHook();  // 幂等装入 LibDeskMonitor 捕获钩
static void VEnsureFrameReplacementHooks();      // 运行中切换开关时补装帧替换相关钩子（定义在 VInstallHooks 之后）

// libTDDesk2 在最终 GdiFlush 后才完成一轮捕获位图提交。记录同线程最近一次
// screen->memory 目标 DC，等原始 flush 返回后再覆盖整张持久位图。
thread_local HDC tlsCaptureBackingDC = NULL;
thread_local bool tlsCapturePending = false;
thread_local int tlsCaptureX = 0;
thread_local int tlsCaptureY = 0;
thread_local int tlsCaptureWidth = 0;
thread_local int tlsCaptureHeight = 0;
// 刚刚把整张捕获位图换成替换画面的记录。同一帧里宿主会把同一块位图贴两次
// （抓屏那次一次、libTDDesk2 的 GdiFlush 收尾又一次），两次都是整张位图的
// StretchDIBits。第二次是纯重复 —— 中间没有任何写入能绕过我们的钩子 ——
// 所以紧挨着的前一次画完就跳过，别让捕获线程白干一倍。
thread_local HDC tlsCapturePaintDC = NULL;
thread_local DWORD tlsCapturePaintTick = 0;
thread_local bool tlsCapturePaintWhole = false;
static BOOL WINAPI hkDesk2GdiFlush(void);

HMODULE hLibTDMaster;

BOOL hk1 = 0, hk2 = 0, hk3 = 0, hk4 = 0,
hk5 = 0, hk6 = 0, hk7 = 0, hk8 = 0,
hk9 = 0, hk10 = 0, hk11 = 0, hk12 = 0,
hk13 = 0, hk14 = 0, hk15 = 0, hk16 = 0,
hk17 = 0, hk18 = 0, hk19 = 0, hk20 = 0,
hk21 = 0, hk22 = 0, hk23 = 0, hk24 = 0,
hk25 = 0, hk26 = 0, hk27 = 0, hk28 = 0,
hk29 = 0, hk30 = 0, hk31 = 0, hk32 = 0,
hk33 = 0, hk34 = 0, hk35 = 0, hk36 = 0,
hk37 = 0, hk38 = 0, hk39 = 0, hk40 = 0,
hk41 = 0;
BOOL hk42 = 0, hk43 = 0, hk44 = 0, hk45 = 0;
// hk46..hk52：关机拦截（ExitWindowsEx 是 hk19，老的，跟着 ProhibitKillProcess 走）。
BOOL hk46 = 0, hk47 = 0, hk48 = 0, hk49 = 0, hk50 = 0, hk51 = 0, hk52 = 0;
// hk53..hk57：光标与输入封锁。
BOOL hk53 = 0, hk54 = 0, hk55 = 0, hk56 = 0, hk57 = 0;
// hk58..hk62：同一批判据的底层导出（win32u / Win7 的 user32 NtUser*）。
BOOL hk58 = 0, hk59 = 0, hk60 = 0, hk61 = 0, hk62 = 0;
// hk63：ExitProcess（只记录）。
BOOL hk63 = 0;
// hk64：ShowWindowAsync。
BOOL hk64 = 0;
// hk65：SetWindowLongPtrW（x64 宿主改样式的真实入口）。
BOOL hk65 = 0;
// hk68：EnableWindow（shell 被设成不可用的那一半）。66/67 被窗口化的 DIB 贴图占了。
BOOL hk68 = 0;
// hk69：SetCapture（窗口化后禁止宿主把鼠标捕获抓回去）。
BOOL hk69 = 0;
// hk66/hk67：自绘广播窗口的 DIB 贴图，只在强制窗口化时装。
BOOL hk66 = 0, hk67 = 0;
// hk70/hk71：InitiateShutdownW/A（Veyon 电源控制真正调用的入口，见 GuardProcess）。
BOOL hk70 = 0, hk71 = 0;

volatile LONG jpegHookAttempted = 0;
volatile LONG jpegHookLogPending = 0;
volatile LONG frameReplacementReported = 0;
volatile LONG frameReplacementInvalidReported = 0;
volatile LONG frameReplacementLogPending = 0;
volatile LONG frameReplacementLogWidth = 0;
volatile LONG frameReplacementLogHeight = 0;
volatile LONG frameReplacementLogStride = 0;
volatile LONG debugLogWriting = 0;
// 持闸的那一刻（GetTickCount，毫秒）。用来判断闸是不是卡死了 —— 见 VDebugLog。
static volatile DWORD debugLogGateTick = 0;
volatile LONG inputHookLogCount = 0;
volatile LONG captureHelperProcessLogCount = 0;
volatile LONG bitBltCallCount = 0;
volatile LONG jpegCallCount = 0;
thread_local bool bitBltHookActive = false;
volatile LONG watchdogRunning = 0;
SRWLOCK handleMsgLock = SRWLOCK_INIT;
WCHAR debugLogPath[MAX_PATH] = { 0 };

// 注入端的所有诊断文件（debug / crash）统一落在 DLL 所在目录的 logs 子目录，
// 和主程序的运行日志、崩溃转储放在同一个文件夹，反馈上报只需扫这一个目录。
// 目录建不出来（只读介质、权限受限）时退回 DLL 旁边，至少别把现场丢掉。
static void VResolveLogFilePath(WCHAR* outPath, size_t outCount, const wchar_t* fileName)
{
	if (!outPath || outCount == 0) return;
	WCHAR modulePath[MAX_PATH] = { 0 };
	if (!GetModuleFileNameW(hInst, modulePath, MAX_PATH) || modulePath[0] == L'\0')
	{
		_snwprintf_s(outPath, outCount, _TRUNCATE, L"%s", fileName);
		return;
	}
	WCHAR* slash = wcsrchr(modulePath, L'\\');
	if (!slash)
	{
		_snwprintf_s(outPath, outCount, _TRUNCATE, L"%s", fileName);
		return;
	}
	*slash = L'\0';
	WCHAR logDir[MAX_PATH] = { 0 };
	if (_snwprintf_s(logDir, _countof(logDir), _TRUNCATE, L"%s\\logs", modulePath) > 0)
	{
		CreateDirectoryW(logDir, NULL);
		const DWORD attr = GetFileAttributesW(logDir);
		if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0)
		{
			_snwprintf_s(outPath, outCount, _TRUNCATE, L"%s\\%s", logDir, fileName);
			return;
		}
	}
	_snwprintf_s(outPath, outCount, _TRUNCATE, L"%s\\%s", modulePath, fileName);
}

// 给 DxgiCapture 这类跨进程要交换的短状态文件用：和日志落同一个 logs 目录。
void VResolveHookDataFile(WCHAR* outPath, size_t outCount, const wchar_t* fileName)
{
	VResolveLogFilePath(outPath, outCount, fileName);
}

struct SendMessageBackContext
{	HWND senderWindow;
	HWND preferredReceiver;
	std::wstring message;
};

thread_local HWND tlsCommandSender = NULL;

struct CommandContext
{
	HWND senderWindow;
	wchar_t* command;
};

void VDebugLog(const wchar_t* str, ...)
{
	if (InterlockedCompareExchange(&debugLogWriting, 1, 0) != 0)
	{
		// 闸被别人占着就丢这条 —— 但**不能永远丢**。WriteFile 卡在杀软的文件
		// 扫描上、或者持闸的线程正好崩在半路，闸就永远停在 1：之后的日志一行
		// 都不写，连心跳都停，现场看着像「进程死了」。超过两秒强制收回。
		const DWORD held = debugLogGateTick;
		if (held && GetTickCount() - held > 2000)
			InterlockedExchange(&debugLogWriting, 0);
		else
			return;
		if (InterlockedCompareExchange(&debugLogWriting, 1, 0) != 0)
			return;
	}
	debugLogGateTick = GetTickCount();

	if (debugLogPath[0] == L'\0')
		VResolveLogFilePath(debugLogPath, _countof(debugLogPath), L"DzjsTrainerHooks-debug.log");

	WCHAR message[768] = { 0 };
	va_list args;
	va_start(args, str);
	_vsnwprintf_s(message, _countof(message), _TRUNCATE, str, args);
	va_end(args);

	SYSTEMTIME now;
	GetLocalTime(&now);
	WCHAR line[1024] = { 0 };
	swprintf_s(line, L"[%02u:%02u:%02u.%03u] [pid=%lu tid=%lu] %s\r\n",
		now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
		GetCurrentProcessId(), GetCurrentThreadId(), message);

	CHAR utf8[3072] = { 0 };
	int byteCount = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), NULL, NULL);
	if (byteCount > 1)
	{
		HANDLE file = faCreateFileW
			? faCreateFileW(debugLogPath, FILE_APPEND_DATA,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
				FILE_ATTRIBUTE_NORMAL, NULL)
			: CreateFileW(debugLogPath, FILE_APPEND_DATA,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
				FILE_ATTRIBUTE_NORMAL, NULL);
		if (file != INVALID_HANDLE_VALUE)
		{
			DWORD written = 0;
			WriteFile(file, utf8, byteCount - 1, &written, NULL);
			CloseHandle(file);
		}
	}

	InterlockedExchange(&debugLogWriting, 0);
}

// ===== 崩溃现场 ==============================================================
// 伽卡他卡（Student.exe）注入后几秒到几十秒必定死一次，异常地址落在它自己的
// 代码里（0x66B4A，0xC0000005），debug 日志停在心跳 —— 光看异常码分不清是
// 我们改坏了它的状态，还是它自己发现被注入后主动寻死。
//
// 所以单独开一个文件写现场，三样东西：
//   1) 寄存器 + 出错指令的原始字节：能看出是哪种访存（读空指针 / 写只读页）
//   2) 从 ESP 往上，落在**可执行模块页**里的值：等于一份粗栈，看得到调用方
//   3) 最近 32 次钩子调用：崩之前最后进的是哪个 API
//
// 句柄在 VRunMain 里就打开，崩溃时只 WriteFile。CreateFile 和日志锁都不能碰：
// 崩溃线程可能正握着那把锁，一碰就是二次崩溃，什么也留不下。
static HANDLE g_crashFile = INVALID_HANDLE_VALUE;

struct HookMark {
	const wchar_t* name;
	DWORD tick;
	DWORD tid;
};
static HookMark g_hookMarks[64];
static volatile LONG g_hookMarkSeq = 0;

void VHookMark(const wchar_t* name)
{
	const LONG n = InterlockedIncrement(&g_hookMarkSeq) - 1;
	HookMark& m = g_hookMarks[(ULONG)n & 63];
	m.name = name;
	m.tick = GetTickCount();
	m.tid = GetCurrentThreadId();
}

static void VCrashLine(const wchar_t* fmt, ...)
{
	if (g_crashFile == INVALID_HANDLE_VALUE) return;
	WCHAR text[512] = { 0 };
	va_list args;
	va_start(args, fmt);
	_vsnwprintf_s(text, _countof(text), _TRUNCATE, fmt, args);
	va_end(args);

	SYSTEMTIME now;
	GetLocalTime(&now);
	WCHAR line[640] = { 0 };
	if (swprintf_s(line, L"[%02u:%02u:%02u.%03u] [pid=%lu tid=%lu] %s\r\n",
		now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
		GetCurrentProcessId(), GetCurrentThreadId(), text) <= 0)
		return;

	CHAR utf8[2048] = { 0 };
	const int bytes = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), NULL, NULL);
	if (bytes > 1) {
		DWORD written = 0;
		WriteFile(g_crashFile, utf8, bytes - 1, &written, NULL);
	}
}

// 只认「落在某个模块的可执行页里」的值。栈上大部分是数据，全打出来没法看。
// 返回模块名（不含路径）与偏移；不是代码地址就返回 false。
static bool VCrashLookup(ULONG_PTR value, WCHAR* nameOut, size_t nameCount, ULONG_PTR* offsetOut)
{
	MEMORY_BASIC_INFORMATION mbi = {};
	if (VirtualQuery((LPCVOID)value, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
	if (mbi.State != MEM_COMMIT || mbi.Type != MEM_IMAGE) return false;
	const DWORD prot = mbi.Protect & 0xFF;
	if (prot != PAGE_EXECUTE && prot != PAGE_EXECUTE_READ &&
		prot != PAGE_EXECUTE_READWRITE && prot != PAGE_EXECUTE_WRITECOPY)
		return false;

	WCHAR path[MAX_PATH] = L"?";
	GetModuleFileNameW((HMODULE)mbi.AllocationBase, path, _countof(path));
	const WCHAR* base = wcsrchr(path, L'\\');
	wcscpy_s(nameOut, nameCount, base ? base + 1 : path);
	*offsetOut = value - (ULONG_PTR)mbi.AllocationBase;
	return true;
}

static void VCrashRegisters(EXCEPTION_POINTERS* info)
{
	CONTEXT* c = info->ContextRecord;
	if (!c) return;
#ifdef _M_IX86
	VCrashLine(L"ctx eip=%08lX esp=%08lX ebp=%08lX eax=%08lX ebx=%08lX ecx=%08lX edx=%08lX esi=%08lX edi=%08lX eflags=%08lX",
		c->Eip, c->Esp, c->Ebp, c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->EFlags);
#else
	VCrashLine(L"ctx rip=%016llX rsp=%016llX rbp=%016llX rax=%016llX rbx=%016llX rcx=%016llX rdx=%016llX rsi=%016llX rdi=%016llX",
		(unsigned long long)c->Rip, (unsigned long long)c->Rsp, (unsigned long long)c->Rbp,
		(unsigned long long)c->Rax, (unsigned long long)c->Rbx, (unsigned long long)c->Rcx,
		(unsigned long long)c->Rdx, (unsigned long long)c->Rsi, (unsigned long long)c->Rdi);
#endif
}

// 出错指令的原始字节。十六进制打出来，反汇编器里一对就知道是 mov 还是 call。
static void VCrashCodeBytes(ULONG_PTR address)
{
	BYTE buf[24] = { 0 };
	SIZE_T read = 0;
	if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)address, buf, sizeof(buf), &read) || read == 0) {
		VCrashLine(L"code at %p unreadable", (void*)address);
		return;
	}
	WCHAR hex[24 * 3 + 1] = { 0 };
	for (SIZE_T i = 0; i < read; ++i)
		swprintf_s(hex + i * 3, _countof(hex) - i * 3, L"%02X ", buf[i]);
	VCrashLine(L"code %s", hex);
}

static void VCrashStack(EXCEPTION_POINTERS* info)
{
#ifdef _M_IX86
	const DWORD esp = info->ContextRecord ? info->ContextRecord->Esp : 0;
	if (!esp) return;
	VCrashLine(L"stack scan from %08lX", esp);
	int printed = 0;
	for (int i = 0; i < 1536 && printed < 96; ++i) {
		DWORD value = 0;
		bool readOk = false;
		__try {
			value = *(const DWORD*)(esp + (DWORD)i * 4);
			readOk = true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {
			readOk = false;
		}
		if (!readOk) break;
		if (value < 0x10000) continue;
		WCHAR name[MAX_PATH];
		ULONG_PTR offset = 0;
		if (VCrashLookup(value, name, _countof(name), &offset)) {
			VCrashLine(L"  +%04X %08lX %s+0x%llX", i * 4, value, name, (unsigned long long)offset);
			++printed;
		}
	}
#endif
}

static void VCrashHookMarks()
{
	const LONG total = g_hookMarkSeq;
	const LONG count = total < 32 ? total : 32;
	VCrashLine(L"last %ld hook calls (total=%ld):", count, total);
	for (LONG i = total - count; i < total; ++i) {
		const HookMark& m = g_hookMarks[(ULONG)i & 63];
		if (!m.name) continue;
		VCrashLine(L"  #%ld t=%lu tid=%lu %s", i, m.tick, m.tid, m.name);
	}
}

// 同一份「最后几条钩子」精简后写进主日志。crash 日志和 debug 日志都在 DLL
// 旁的 logs 目录里，用户报问题时常常只拷回来 DzjsTrainerHooks-debug.log ——
// 那里面现在也能看到崩溃前最后经过的是哪几个钩子、在哪个线程上。
static void VCrashMirrorHooks()
{
	const LONG total = g_hookMarkSeq;
	const LONG count = total < 8 ? total : 8;
	for (LONG i = total - count; i < total; ++i) {
		const HookMark& m = g_hookMarks[(ULONG)i & 63];
		if (!m.name) continue;
		VDebugLog(L"crash last hook #%ld tid=%lu %s", i, m.tid, m.name);
	}
}

void VCrashReportWrite(EXCEPTION_POINTERS* info)
{
	__try {
		VCrashLine(L"===== crash begin =====");
		VCrashLine(L"build=%s customHost=%d eduHost=%d videoModify=%d skipDisplay=%d skipFrame=%d",
			kBuildTag, g_customHost ? 1 : 0, g_eduHost ? 1 : 0,
			g_VideoProps.m_EnableModifyVideoStream ? 1 : 0,
			g_skipDisplayHooks ? 1 : 0, g_skipFrameHooks ? 1 : 0);
		if (!info || !info->ExceptionRecord) {
			VCrashLine(L"no exception record");
			return;
		}
		const EXCEPTION_RECORD* er = info->ExceptionRecord;
		WCHAR name[MAX_PATH] = L"?";
		ULONG_PTR offset = 0;
		if (er->ExceptionAddress && VCrashLookup((ULONG_PTR)er->ExceptionAddress, name, _countof(name), &offset))
			VCrashLine(L"exception code=0x%08X flags=0x%X addr=%p %s+0x%llX threads=%lu",
				er->ExceptionCode, er->ExceptionFlags, er->ExceptionAddress, name,
				(unsigned long long)offset, er->NumberParameters);
		else
			VCrashLine(L"exception code=0x%08X flags=0x%X addr=%p (not in a module)",
				er->ExceptionCode, er->ExceptionFlags, er->ExceptionAddress);
		// 0xC0000005 第一个参数是读/写，第二个是访问的地址 —— 有它才知道是空指针还是野指针。
		for (DWORD i = 0; i < er->NumberParameters && i < 2; ++i)
			VCrashLine(L"  param[%lu]=0x%llX", i, (unsigned long long)er->ExceptionInformation[i]);

		VCrashRegisters(info);
		if (er->ExceptionAddress)
			VCrashCodeBytes((ULONG_PTR)er->ExceptionAddress);
		VCrashStack(info);
		VCrashHookMarks();
		VCrashLine(L"===== crash end =====");
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

// 统一挂钩入口。名字里的 "Hook" 保持原样：日志格式被回归脚本按关键字抓取。
// 引擎实现见 HookEngine.cpp（MinHook；批量启用 + 排空卸载）。
BOOL VSetHookLogged(LPCWSTR name, PVOID* original, PVOID replacement)
{
	VDebugLog(L"hook begin name=%s target=%p replacement=%p", name, original ? *original : NULL, replacement);
	BOOL result = HookEngine::Install(name, original, replacement) ? TRUE : FALSE;
	VDebugLog(L"hook end name=%s result=%d trampoline=%p", name, result, original ? *original : NULL);
	return result;
}

DWORD WINAPI VLoadBootstrapThread(LPVOID lpThreadParameter)
{
	UNREFERENCED_PARAMETER(lpThreadParameter);
	VDebugLog(L"VLoadBootstrapThread begin module=%p", hInst);
	VLoad();
	// 无论 VLoad 走哪条分支结束（包括 LibTDMaster 超时的 early return），
	// 都要落下这个状态：卸载流程靠它判断「初始化已经跑完了，可以动手拆」。
	VMarkLoadFinished();
	VDebugLog(L"VLoadBootstrapThread end");
	return 0;
}

// VUnloadAll 的返回值就是 CreateRemoteThread 的线程退出码，远程调用方拿它
// 决定要不要接着 FreeLibrary。用一个不像 0/1 的标记：旧版本的 VUnloadAll
// 是 void，读到的退出码是 0 或残留寄存器值，不会被误认成「已排空」。
static constexpr int kUnloadOk = 0x564F4B31;   // 'VOK1'

int VUnloadAll() {

	// 只允许一条线程做清理。两条同时进来会在 HookEngine 的钩子链和窗口表上互踩。
	if (InterlockedCompareExchange(&g_unloadGuard, 1, 0) != 0) {
		VDebugLog(L"VUnloadAll busy");
		return 0;
	}

	g_Unloading = true;
	// 从这里开始，任何 VSetHookLogged 都会被 HookEngine 拒绝：初始化线程
	// 可能还在 VInstallHooks 里一个个装，不能让它一边装一边被拆。
	HookEngine::BeginUnload();

	const auto quit = [](int code) {
		InterlockedExchange(&g_unloadGuard, 0);
		return code;
	};

	// 初始化还没跑完就先等：它马上就会起线程、装钩子。
	if (InterlockedCompareExchange(&g_loadState, 0, 0) == 1) {
		const ULONGLONG deadline = GetTickCount64() + 20000;
		while (InterlockedCompareExchange(&g_loadState, 0, 0) == 1) {
			if (GetTickCount64() >= deadline) {
				VDebugLog(L"VUnloadAll abort load still running after 20s");
				return quit(0);
			}
			Sleep(10);
		}
	}

	if (InterlockedCompareExchange(&g_started, 0, 0) == 0) {
		// 一次都没走到起线程/装钩子的分支，没有钩子要拆。但 VLoad 开头那几条
		// VNotifyLine / VSendMessageBack 也会起短线程（比如 LibTDMaster 超时
		// 的那条早退），它们仍在执行本 DLL 的代码和堆，得等它们带走。
		if (!VWaitWorkersExit(3000)) {
			VDebugLog(L"VUnloadAll nothing to clean but workers=%ld",
				InterlockedCompareExchange(&g_workers, 0, 0));
			return quit(0);
		}
		VDebugLog(L"VUnloadAll nothing to clean");
		loaded = false;
		return quit(kUnloadOk);
	}

	// 钩子没排空、线程没退干净时，DLL 就必须留在进程里。留着它最多是
	// 一堆没人用的代码和一个禁用状态的钩子链；卸掉它，下一次进 detour
	// 的线程就直接跳进已解除映射的页。
	int result = kUnloadOk;

	// 极域锁过键鼠之后不会自己解：光标计数器可能停在负数、裁剪区可能还钉着。
	// 卸载前先把这三样复位，不然「训练器退出了鼠标还是看不见」。
	VRestoreInputState();
	// 异常过滤器指向本 DLL 的代码，DLL 一卸载它就成了野指针 —— 之后宿主真
	// 崩一下，跳过去就是二次崩溃，还看不出是谁干的。
	if (g_exceptionFilterSet) {
		SetUnhandledExceptionFilter(g_prevExceptionFilter);
		g_exceptionFilterSet = false;
	}
	if (!VCloseMsgCenter()) {
		VDebugLog(L"VUnloadAll message thread still alive");
		result = 0;
	}
	VCloseFuckDrivers();
	{ VWndListGuard guard; jiYuWnds.clear(); }
	{ VWndListGuard guard; jiYuWndCanSize.clear(); }
	runOPWhiteList.clear();
	if (!VUnInstallHooks()) result = 0;
	if (!VWaitWorkersExit(8000)) {
		VDebugLog(L"VUnloadAll workers still running count=%ld", InterlockedCompareExchange(&g_workers, 0, 0));
		result = 0;
	}
	loaded = false;
	VDebugLog(L"VUnloadAll done result=0x%X workers=%ld", result, InterlockedCompareExchange(&g_workers, 0, 0));
	return quit(result);
}
void VLoad()
{
	VDebugLog(L"VLoad begin");
	VParamInit();

	//Get main mod name
	WCHAR mainModName[MAX_PATH];
	GetModuleFileName(NULL, mainModName, MAX_PATH);

	std::wstring path(mainModName);

	int lastQ = path.find_last_of(L'\\');
	std::wstring name = path.substr(lastQ + 1, path.length() - lastQ - 1);
	VDebugLog(L"VLoad host=%s", name.c_str());
	VNotifyLine(L"hkb:diag:load-begin:%s", name.c_str());
	captureHelperForwarding = name == L"StudentMain.exe";

	if (name == L"StudentMain.exe") {

		ULONGLONG dependencyStarted = GetTickCount64();
		for (int attempt = 0; attempt < 150 && !hLibTDMaster; ++attempt) {
			hLibTDMaster = GetModuleHandle(L"LibTDMaster.dll");
			if (!hLibTDMaster)
				Sleep(100);
		}
		VDebugLog(L"VLoad dependency LibTDMaster=%p elapsedMs=%llu", hLibTDMaster,
			GetTickCount64() - dependencyStarted);
		if (hLibTDMaster == NULL) {
			//这不是极域, 混入了什么奇怪的东西？

			WCHAR buf[32];
			swprintf_s(buf, L"hkb:wtf:%d", GetCurrentProcessId());
			VSendMessageBack(buf, hWndMsgCenter);
			VDebugLog(L"VLoad abort reason=LibTDMaster-timeout");
			return;
		}

		//This is target, run virus

		GetModuleFileName(hInst, mainModName, MAX_PATH);
		path = std::wstring(mainModName);
		lastQ = path.find_last_of(L'\\');
		name = path.substr(lastQ + 1, path.length() - lastQ - 1);

		if (name == L"LibTDAjust.dll") { //Current is virus stub dll , load real and alloc
			VLoadRealVirus();
			VRunMain();
		}
		else {
			// 本 DLL。文件名不能用来认人：常规位置被宿主占着时，主程序会把
			// 同一个资源换个随机文件名落盘（App.cpp 的 MakeStagedModuleName）。
			VRunMain();
		}
	}
	else if (name == L"JiYuTrainer.exe" || name == L"DzjsTrainer.exe") {
		VLoadMainProtect();
	}
	else if (name == L"MasterHelper.exe") {
		//MasterHelper.exe 搞一些事情
		VInstallHooks(VirusModeMaster);
	}
	else if (name == L"ProcHelper64.exe") {
		//ProcHelper64.exe 搞一些事情
		VInstallHooks(VirusModeMaster);
	}
	else if (name == L"DispcapHelper.exe") {
		VRunMain();
		// 主修复:DispcapHelper 是独立进程,真正执行"打开看"的实时编码;此前从未在此装 JPEG 钩。
		// 启动重试线程,待 LibJPEG20 加载后装入三层钩(实现体/IAT/GetProcAddress)。
		VStartJpegHookRetryThread();
	}
	else {
		// 自定义注入宿主（用户通过「进程注入」指定的非极域进程）。
		// 原实现在这里什么都不做：DLL 被加载了，但 VRunMain / VInstallHooks
		// 都没跑到，等于注入无效。这里复用同一套初始化，让 34 项有序表照样安装。
		// 不等待 LibTDMaster、不做 capture-helper 转发、不改极域专属设置。
		g_customHost = true;
		// path / name 来自 GetModuleFileName(NULL)，是宿主 exe 自己，不是本 DLL。
		// 命中产品表就升级成「电子教室宿主」，显示域按极域那套走（见 VRunMain）。
		const wchar_t* product = EduCompatMatch(name.c_str(), path.c_str());
		g_eduHost = product != NULL;
		VDebugLog(L"VLoad custom host pid=%lu name=%s product=%s",
			GetCurrentProcessId(), name.c_str(), product ? product : L"(generic)");
		VRunMain();
	}

	// 走到这里说明已经（或正在）起线程、装钩子：卸载从此不能再以
	// 「loaded 还是 false」为理由跳过清理。loaded 只是日志用的完成标记。
	InterlockedExchange(&g_started, 1);
	loaded = true;
	VDebugLog(L"VLoad end loaded=1");
	VNotifyLine(L"hkb:diag:load-end:%s", name.c_str());
}
void VRunMain() {
	VDebugLog(L"VRunMain begin");
	if (!g_exceptionFilterSet) {
		// 崩溃文件句柄提前开好：崩溃时只 WriteFile，不碰 CreateFile（那会把日志钩子
		// 再拉进来，而崩溃线程可能正握着日志锁）。
		if (g_crashFile == INVALID_HANDLE_VALUE) {
			WCHAR crashPath[MAX_PATH] = { 0 };
			VResolveLogFilePath(crashPath, _countof(crashPath), L"DzjsTrainerHooks-crash.log");
			g_crashFile = CreateFileW(crashPath, FILE_APPEND_DATA,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
				FILE_ATTRIBUTE_NORMAL, NULL);
		}
		g_prevExceptionFilter = SetUnhandledExceptionFilter(VTrainerUnhandledException);
		g_exceptionFilterSet = true;
	}
	VNotifyLine(L"hkb:diag:runmain-begin");
	desktopWindow = GetDesktopWindow();

	GetModuleFileNameW(hInst, mainIniPath, MAX_PATH);
	WCHAR* iniName = wcsrchr(mainIniPath, L'\\');
	if (iniName) {
		const size_t remaining = MAX_PATH - (iniName + 1 - mainIniPath);
		// New builds use DzjsTrainer.ini; keep JiYuTrainer.ini as a legacy fallback.
		wcscpy_s(iniName + 1, remaining, L"DzjsTrainer.ini");
		if (!PathFileExistsW(mainIniPath))
			wcscpy_s(iniName + 1, remaining, L"JiYuTrainer.ini");
	}
	VDebugLog(L"VRunMain settings file=%s", mainIniPath);
	if (PathFileExistsW(mainIniPath))
		VInitSettings();
	if (g_customHost) {
		// 通用宿主不能照搬极域的整段 ini 语义，但**替换开关必须照搬**：
		// 这里原先把 m_EnableModifyVideoStream 硬写成 false，理由是「TRUE 会把
		// VInstallHooks 逼进极域的 minimal 帧替换分支」。那条分支现在已经加了
		// !g_customHost 守卫，开关可以按 ini 生效 —— 效果就是「注入谁，谁的截屏
		// 就被换成那张图」，不再局限于极域那几个进程。
		// 代价是：注入一个第三方程序后，最显眼的效果就是「替换开关是全局的」，
		// 想只对极域生效就在 ini 里关掉 EnableVideoModify 再注入。
		WCHAR customMode[32] = {};
		GetPrivateProfileString(L"CustomInject", L"Mode", L"full", customMode, 32, mainIniPath);
		g_customHookMinimal = StrEqual(customMode, L"minimal") || StrEqual(customMode, L"MINIMAL");
		if (g_eduHost) {
			// 电子教室宿主：显示域与极域同一口径 —— AllowMonitor / EnableVideoModify
			// 由 ini 决定（VInitSettings 已经读过），假桌面照样创建、显示在屏幕外，
			// 所以「禁止教师看屏」的白挡与 DC 拦截能真的生效。
			// minimal 会跳过整个显示域，跟「和极域一致」直接冲突，这里强制 full。
			if (g_customHookMinimal) {
				g_customHookMinimal = false;
				VDebugLog(L"VRunMain edu host ignores [CustomInject] Mode=minimal");
			}
			whitePreviewOnly = !allowMonitor;
			// 教师端软件会在自己进程里抓屏，BitBlt 钩必须补上；极域那条线靠
			// LibDeskMonitor/DispFilter，这里没有那些模块（见 Hook_BitBlt）。
			VDebugLog(L"VRunMain edu host display domain per ini allowMonitor=%d videoModify=%d",
				allowMonitor, g_VideoProps.m_EnableModifyVideoStream);
		}
		else {
			// 泛化的自定义宿主：没有产品语义，不能替用户决定拦不拦屏。
			// 假桌面 + DC 拦截那套（hk26/27/33）装上去只会把宿主自己的
			// GetDesktopWindow 打空，所以监看一律放行。
			allowMonitor = true;
			whitePreviewOnly = false;
		}
		doNotShowVirusWindow = true;   // 不在用户指定的进程里弹状态窗口
		forceDisableWatchDog = true;   // 没有极域 JPEG 状态可补装，不空转
		if (g_customHookMinimal && g_VideoProps.m_EnableModifyVideoStream)
			VDebugLog(L"VRunMain custom host minimal 模式跳过整个显示域，替换画面在 pid=%lu 里不会生效", GetCurrentProcessId());
		VDebugLog(L"VRunMain custom host mode=%s videoModify=%d (full=34 项表 / minimal=跳过极域专属)",
			g_customHookMinimal ? L"minimal" : L"full", g_VideoProps.m_EnableModifyVideoStream);
	}
	else {
		whitePreviewOnly = !allowMonitor;
	}
	VDebugLog(L"VRunMain settings path=%s allowMonitor=%d whitePreviewOnly=%d allowAllRunOp=%d videoModify=%d",
		mainIniPath, allowMonitor, whitePreviewOnly, allowAllRunOp, g_VideoProps.m_EnableModifyVideoStream);
	// 构建标记：日志里有这一行才说明跑的是本次构建的 DLL。
	// 排查"改了没生效"时先看它，省得在部署问题上兜圈子。
	VDebugLog(L"hooks build=%s", kBuildTag);
	// 走 minimal 还是全量集，由上面两个标志决定；全量集会接管极域的窗口/进程/网络接口，
	// 把它记下来，出问题时一眼能看出走的是哪条分支。
	VDebugLog(L"hooks mode=%s", (whitePreviewOnly || g_VideoProps.m_EnableModifyVideoStream) ? L"minimal" : L"full");

	VCreateMsgCenter();
	VDebugLog(L"VRunMain message center requested");
	VDebugLog(L"VRunMain end");
	VNotifyLine(L"hkb:diag:runmain-end");
}
void VLoadRealVirus() {
	if (_waccess_s(L"LibTDAjust.dll.bak.dll", 0) == 0)
	{
		HMODULE hrealTDAjust = LoadLibrary(L"LibTDAjust.dll.bak.dll");
		if (!hrealTDAjust) {
			MessageBox(0, L"!hrealTDAjust ", L"ERROR!", MB_ICONERROR);
			ExitProcess(0);
		}
		faTDAjustCreateInstance = (fnTDAjustCreateInstance)GetProcAddress(hrealTDAjust, "TDAjustCreateInstance");
		if (!faTDAjustCreateInstance) {
			MessageBox(0, L"!faTDAjustCreateInstance", L"ERROR!", MB_ICONERROR);
			ExitProcess(0);
		}
	}
	else {
		MessageBox(0, L"!LibTDAjust.dll.bak.dll", L"ERROR!", MB_ICONERROR);
		ExitProcess(0);
		
	}
}
void VLoadMainProtect() {

}

DWORD WINAPI VMsgCenterRunThread(LPVOID lpThreadParameter) {
	UNREFERENCED_PARAMETER(lpThreadParameter);
	VDebugLog(L"VMsgCenterRunThread begin");
	uiThreadId = GetCurrentThreadId();

	fakeDesktopWindow = CreateDialog(hInst, MAKEINTRESOURCE(IDD_FAKEDESKTOP), desktopWindow, FakeDesktopWndProc);
	VDebugLog(L"VMsgCenterRunThread fakeDesktopWindow=%p lastError=%lu", fakeDesktopWindow, GetLastError());
	hWndMsgCenter = CreateDialog(hInst, MAKEINTRESOURCE(IDD_MSGCT), desktopWindow, MainWndProc);
	VDebugLog(L"VMsgCenterRunThread hWndMsgCenter=%p lastError=%lu", hWndMsgCenter, GetLastError());
	// 这两个窗口是隐藏的消息/假桌面窗口，绝不能接受激活。窗口化宿主（Veyon
	// LockWidget）改 style/exstyle 丢前台时，win32k 会把同进程最后一个激活过的
	// 窗口顶上去 —— 正好能落到隐藏的 #32770 身上，之后键盘全进黑洞（锁定后
	// 「没有焦点、点哪都没反应」）。NOACTIVATE 之后它不再有资格当回退候选。
	if (fakeDesktopWindow)
		SetWindowLongW(fakeDesktopWindow, GWL_EXSTYLE, GetWindowLongW(fakeDesktopWindow, GWL_EXSTYLE) | WS_EX_NOACTIVATE);
	if (hWndMsgCenter)
		SetWindowLongW(hWndMsgCenter, GWL_EXSTYLE, GetWindowLongW(hWndMsgCenter, GWL_EXSTYLE) | WS_EX_NOACTIVATE);

	hListBoxStatus = GetDlgItem(hWndMsgCenter, IDC_STATUS_LIST);

	hThreadInitialize = CreateThread(NULL, 0, VHookInitializeThread, NULL, 0, &initializeThreadId);
	VDebugLog(L"VMsgCenterRunThread initialization thread=%p", hThreadInitialize);

	MSG msg;
	while (GetMessage(&msg, nullptr, 0, 0) > 0)
	{
		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}
	VDebugLog(L"VMsgCenterRunThread message loop ended");

	hWndMsgCenter = NULL;
	fakeDesktopWindow = NULL;
	uiThreadId = 0;
	return 0;
}

DWORD WINAPI VHookInitializeThread(LPVOID lpThreadParameter) {
	UNREFERENCED_PARAMETER(lpThreadParameter);
	VDebugLog(L"VHookInitializeThread begin");
	VOpenFuckDrivers();
	VDebugLog(L"VHookInitializeThread driver handles opened");
	VInstallHooks(VirusModeHook);
	// 注入晚于 LockWidget 构造时：宿主已经打开 \\.\interceptionNN 并设了内核过滤，
	// 关掉本进程这批句柄才能把物理键鼠放回来（拦截入口本身对已存在的上下文无效）。
	VReleaseHostInterceptionHandles();
	// 装完钩子先立刻把宿主动过的那两样抬回来，别等 1.2 秒的巡查。
	// 注入常常发生在演示已经开始之后（甚至宿主正在收尾），任务栏可能已经处于
	// 「看得见、点不动」的状态，HID 也可能已经被 SetupAPI 停掉。巡查定时器挂在
	// 消息中心窗口上，宿主一旦在第一次 tick 之前退出，那两件事就永远没人管了 ——
	// 日志里 Veyon 的 worker 从注入到 ExitProcess 只隔了 0.57 秒，一次 tick 都没跑到。
	// 这两个函数自己有节流，重复调用无副作用。
	VUnlockShellUsable();
	VUnlockDisabledHidDevices();
	VEnsureHidServiceRunning();
	VDebugLog(L"VHookInitializeThread hooks installed hk28=%d", hk28);
	VSendMessageBack(L"hkb:succ", hWndMsgCenter);  // 通用宿主的回传在 VSendMessageBack 内被抑制
	PostMessage(hWndMsgCenter, WM_HOOK_INITIALIZED, 0, 0);
	if (!g_customHost) {
		HANDLE handshakeThread = CreateThread(NULL, 0, VHandshakeRetryThread, NULL, 0, NULL);
		if (handshakeThread)
			CloseHandle(handshakeThread);
		else
			VDebugLog(L"handshake retry thread create failed error=%lu", GetLastError());
	}
	VDebugLog(L"VHookInitializeThread control ready");
	return 0;
}

DWORD WINAPI VHandshakeRetryThread(LPVOID lpThreadParameter) {
	UNREFERENCED_PARAMETER(lpThreadParameter);
	VWorkerScope workerGuard;
	for (int attempt = 1; attempt <= 8; ++attempt) {
		Sleep(500);
		if (g_Unloading || !hWndMsgCenter)
			break;
		VDebugLog(L"handshake retry attempt=%d hwnd=%p", attempt, hWndMsgCenter);
		VSendMessageBack(L"hkb:succ", hWndMsgCenter);
	}
	return 0;
}

DWORD WINAPI VWatchdogThread(LPVOID lpThreadParameter) {
	UNREFERENCED_PARAMETER(lpThreadParameter);
	VWorkerScope workerGuard;
	if (g_Unloading) {
		InterlockedExchange(&watchdogRunning, 0);
		return 0;
	}
	ULONGLONG started = GetTickCount64();
	VDebugLog(L"watchdog worker begin count=%d loaded=%d allowMonitor=%d jpegHook=%d", wdCount, loaded, allowMonitor, hk28);

	VEnsureJPEGHook();
	VEnsureLibDeskMonitorCaptureHook();   // 重试兜底:确保 LibDeskMonitor "打开看" GDI 捕获钩已装入
	VReportJPEGHookStatus();
	if (wdCount < 32768) wdCount++;
	else wdCount = 0;

	WCHAR message[21];
	swprintf_s(message, L"wcd:%d", wdCount);
	VSendMessageBack(message, hWndMsgCenter);
	if (hWndMsgCenter)
		PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_MAIN_FLASH, 0);

	VDebugLog(L"watchdog worker end count=%d elapsedMs=%llu jpegHook=%d jpegCalls=%ld",
		wdCount, GetTickCount64() - started, hk28, jpegCallCount);
	InterlockedExchange(&watchdogRunning, 0);
	return 0;
}

DWORD WINAPI VSendMessageBackThread(LPVOID lpThreadParameter) {
	VWorkerScope workerGuard;
	SendMessageBackContext* context = static_cast<SendMessageBackContext*>(lpThreadParameter);
	if (!context)
		return 0;

	HWND receiveWindow = NULL;
	if (context->preferredReceiver && IsWindow(context->preferredReceiver))
		receiveWindow = context->preferredReceiver;
	if (!receiveWindow)
		receiveWindow = FindControlWindow();
	if (!receiveWindow) {
		VDebugLog(L"message back dropped command=%s reason=receiver-not-found", context->message.c_str());
		delete context;
		return 0;
	}

	COPYDATASTRUCT copyData = { 0 };
	copyData.lpData = const_cast<wchar_t*>(context->message.c_str());
	copyData.cbData = static_cast<DWORD>(sizeof(WCHAR) * (context->message.length() + 1));
	DWORD_PTR response = 0;
	SetLastError(ERROR_SUCCESS);
	ULONGLONG started = GetTickCount64();
	LRESULT result = SendMessageTimeoutW(receiveWindow, WM_COPYDATA,
		reinterpret_cast<WPARAM>(context->senderWindow), reinterpret_cast<LPARAM>(&copyData),
		SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &response);
	DWORD error = GetLastError();
	VDebugLog(L"message back complete command=%s target=%p result=%lld response=%Iu error=%lu elapsedMs=%llu",
		context->message.c_str(), receiveWindow, static_cast<long long>(result),
		static_cast<size_t>(response), error, GetTickCount64() - started);

	if (hWndMsgCenter)
		PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_RB_FLASH_FAST, 0);
	delete context;
	return 0;
}

DWORD WINAPI VHandleMsgThread(LPVOID lpThreadParameter) {
	VWorkerScope workerGuard;
	CommandContext* context = static_cast<CommandContext*>(lpThreadParameter);
	if (!context || !context->command) {
		if (context) {
			delete[] context->command;
			delete context;
		}
		return 0;
	}

	ULONGLONG started = GetTickCount64();
	VDebugLog(L"message command worker begin command=%s sender=%p", context->command, context->senderWindow);
	tlsCommandSender = context->senderWindow;
	AcquireSRWLockExclusive(&handleMsgLock);
	VHandleMsg(context->command);
	ReleaseSRWLockExclusive(&handleMsgLock);
	tlsCommandSender = NULL;
	VDebugLog(L"message command worker end command=%s elapsedMs=%llu", context->command, GetTickCount64() - started);
	delete[] context->command;
	delete context;
	return 0;
}

void VParamInit() {
	screenWidth = GetSystemMetrics(SM_CXSCREEN);
	screenHeight = GetSystemMetrics(SM_CYSCREEN);
	currentPid = GetCurrentProcessId();
	// 这里原先建过一套极域专用的右键菜单。现在窗口上的右键统一由 GuardWindow
	// 那份菜单提供，两套并存的后果是右键时谁先到谁弹，屏幕上看就是两个菜单打架。
}
void VInitSettings()
{
	WCHAR w[32];
	GetPrivateProfileString(L"JTSettings", L"AutoForceKill", L"FALSE", w, 32, mainIniPath);
	if (StrEqual(w, L"TRUE") || StrEqual(w, L"true") || StrEqual(w, L"1")) forceKill = true;
	else forceKill = false;
	// 2026-11-14 起所有开关默认「只记录不拦截」：键缺失时一律按放行处理，
	// 用户必须在界面上主动打开某一项，对应的钩子才会真的动手。
	GetPrivateProfileString(L"JTSettings", L"AllowAllRunOp", L"TRUE", w, 32, mainIniPath);
	if (StrEqual(w, L"TRUE") || StrEqual(w, L"true") || StrEqual(w, L"1")) allowAllRunOp = true;
	else allowAllRunOp = false;
	GetPrivateProfileString(L"JTSettings", L"BandAllRunOp", L"TRUE", w, 32, mainIniPath);
	if (!StrEqual(w, L"TRUE") && !StrEqual(w, L"true") && !StrEqual(w, L"1")) bandAllRunOp = false;
	else bandAllRunOp = true;
	GetPrivateProfileString(L"JTSettings", L"ProhibitKillProcess", L"FALSE", w, 32, mainIniPath);
	if (!StrEqual(w, L"TRUE") && !StrEqual(w, L"true") && !StrEqual(w, L"1")) ProhibitKillProcess = false;
	else ProhibitKillProcess = true;
	GetPrivateProfileString(L"JTSettings", L"ProhibitCloseWindow", L"FALSE", w, 32, mainIniPath);
	if (!StrEqual(w, L"TRUE") && !StrEqual(w, L"true") && !StrEqual(w, L"1")) ProhibitCloseWindow = false;
	else ProhibitCloseWindow = true;
	GetPrivateProfileString(L"JTSettings", L"BlockWindowOps", L"FALSE", w, 32, mainIniPath);
	if (StrEqual(w, L"TRUE") || StrEqual(w, L"true") || StrEqual(w, L"1")) blockWindowOps = true;
	else blockWindowOps = false;
	GetPrivateProfileString(L"JTSettings", L"BlockDriverAccess", L"FALSE", w, 32, mainIniPath);
	if (StrEqual(w, L"TRUE") || StrEqual(w, L"true") || StrEqual(w, L"1")) blockDriverAccess = true;
	else blockDriverAccess = false;
	// 关机拦截：唯一一个缺键时按**开**处理的开关，理由见 HooksCommon.h。
	GetPrivateProfileString(L"JTSettings", L"BlockShutdown", L"TRUE", w, 32, mainIniPath);
	if (StrEqual(w, L"FALSE") || StrEqual(w, L"false") || StrEqual(w, L"0")) blockShutdown = false;
	else blockShutdown = true;
	// 强制窗口化：默认开。它是行为策略不是保护开关，界面上关掉才写 FALSE。
	GetPrivateProfileString(L"JTSettings", L"ForceWindowed", L"TRUE", w, 32, mainIniPath);
	if (StrEqual(w, L"FALSE") || StrEqual(w, L"false") || StrEqual(w, L"0")) forceWindowed = false;
	else forceWindowed = true;
	// 置顶拦截：默认**不摘**。窗口化之后的小窗要压得住底下的黑底和别的窗口，
	// 也就是「普通置顶」；用户在界面上关掉「允许广播窗口置顶」才写 TRUE。
	GetPrivateProfileString(L"JTSettings", L"BlockTopmost", L"FALSE", w, 32, mainIniPath);
	if (StrEqual(w, L"FALSE") || StrEqual(w, L"false") || StrEqual(w, L"0")) blockTopmost = false;
	else blockTopmost = true;
	// 旧 ini 的 BlockTopmost 是跟着强制窗口化写的 TRUE（设置版本 1）。主程序启动时
	// 会把配置迁到版本 2；迁移之前钩子可能先读到旧值，这里按版本再兜一次。
	if (GetPrivateProfileIntW(L"JTSettings", L"SettingsRev", 1, mainIniPath) < 2) blockTopmost = false;
	windowedPercent = GetPrivateProfileIntW(L"JTSettings", L"WindowedPercent", 70, mainIniPath);
	if (windowedPercent < 25) windowedPercent = 25;
	if (windowedPercent > 95) windowedPercent = 95;
	// 从画面边缘拖：默认开，四条边都能拖。它在渲染子窗口的 WM_NCHITTEST 上让出
	// 窗口边缘那一圈（只让 8px，画面中部的点击照常落到渲染层）。ini 里写 0 退回
	// 「只从标题条上边和两个角拖」。
	GetPrivateProfileString(L"JTSettings", L"EdgeResize", L"TRUE", w, 32, mainIniPath);
	if (StrEqual(w, L"FALSE") || StrEqual(w, L"false") || StrEqual(w, L"0")) edgeResizeKid = false;
	else edgeResizeKid = true;
	// 用系统标题栏/边框：默认关。写 TRUE 就不自绘标题条，非客户区交回系统，
	// 宿主的整窗绘制会被剪到客户区。见 HooksCommon.h 里的说明。
	GetPrivateProfileString(L"JTSettings", L"NativeFrame", L"FALSE", w, 32, mainIniPath);
	if (StrEqual(w, L"TRUE") || StrEqual(w, L"true") || StrEqual(w, L"1")) nativeFrame = true;
	else nativeFrame = false;
	// 先问再改：默认**关**。理由见 HooksCommon.h 和 askFullScreen 的定义 ——
	// 框是从宿主 UI 线程弹的，等回答的这段时间宿主整条线程停住。老 ini 里写着 TRUE
	// 的由主程序按 SettingsRev=3 迁一次（见 MainWindow::LoadSettings）。
	GetPrivateProfileString(L"JTSettings", L"AskFullScreen", L"FALSE", w, 32, mainIniPath);
	if (StrEqual(w, L"FALSE") || StrEqual(w, L"false") || StrEqual(w, L"0")) askFullScreen = false;
	else askFullScreen = true;
	
	GetPrivateProfileString(L"JTSettings", L"DoNotShowVirusWindow", L"TRUE", w, 32, mainIniPath);
	if (!StrEqual(w, L"TRUE") && !StrEqual(w, L"true") && !StrEqual(w, L"1")) doNotShowVirusWindow = false;
	else doNotShowVirusWindow = true;

	GetPrivateProfileString(L"JTSettings", L"ForceDisableWatchDog", L"FALSE", w, 32, mainIniPath);
	if (!StrEqual(w, L"TRUE") && !StrEqual(w, L"true") && !StrEqual(w, L"1")) forceDisableWatchDog = false;
	else forceDisableWatchDog = true;

	GetPrivateProfileString(L"JTSettings", L"AllowGbTop", L"FALSE", w, 32, mainIniPath);
	if (StrEqual(w, L"TRUE") || StrEqual(w, L"true") || StrEqual(w, L"1")) allowGbTop = true;
	else allowGbTop = false;

	// AllowMonitor: 仅在键存在时更新，避免 hk:reset 把已禁用的监视静默重新允许。
	// 键缺失时保留当前 allowMonitor，不翻转为默认的 TRUE。
	GetPrivateProfileString(L"JTSettings", L"AllowMonitor", L"", w, 32, mainIniPath);
	if (w[0] != L'\0') {
		if (StrEqual(w, L"TRUE") || StrEqual(w, L"true") || StrEqual(w, L"1")) allowMonitor = true;
		else allowMonitor = false;
	}
	// whitePreviewOnly 必须跟着 allowMonitor 走：装不装假桌面 + DC 拦截钩子看的是
	// whitePreviewOnly，原先只有 VRunMain 和 setmonitor 两处会更新它，
	// 于是 hk:reset 之后 allowMonitor 变了、whitePreviewOnly 还是旧值，两者打架。
	whitePreviewOnly = !allowMonitor;

	// EnableVideoModify: 同理，键缺失时保留当前视频流保护状态，不翻转为 FALSE。
	GetPrivateProfileString(L"JTSettings", L"EnableVideoModify", L"", w, 32, mainIniPath);
	if (w[0] != L'\0') {
		if (StrEqual(w, L"TRUE") || StrEqual(w, L"true") || StrEqual(w, L"1")) {
			g_VideoProps.m_Width = GetSystemMetrics(SM_CXSCREEN);
			g_VideoProps.m_Height = GetSystemMetrics(SM_CYSCREEN);
			g_VideoProps.m_EnableModifyVideoStream = true;
		} else {
			g_VideoProps.m_EnableModifyVideoStream = false;
		}
	}
	// 排查开关：默认都关。伽卡他卡那种「注入后宿主自己崩」的情况，用它一轮定位：
	// 先 SkipFrameHooks=1（只停 BitBlt/GetDIBits/StretchBlt/PrintWindow 的替换），
	// 不崩就说明是帧替换写坏了它的缓冲区；还崩再 SkipDisplayHooks=1 把整个显示域停掉。
	GetPrivateProfileString(L"JTSettings", L"SkipFrameHooks", L"", w, 32, mainIniPath);
	g_skipFrameHooks = StrEqual(w, L"1") || StrEqual(w, L"TRUE") || StrEqual(w, L"true");
	GetPrivateProfileString(L"JTSettings", L"SkipDisplayHooks", L"", w, 32, mainIniPath);
	g_skipDisplayHooks = StrEqual(w, L"1") || StrEqual(w, L"TRUE") || StrEqual(w, L"true");
	if (g_skipDisplayHooks || g_skipFrameHooks)
		VDebugLog(L"VInitSettings skipDisplayHooks=%d skipFrameHooks=%d", g_skipDisplayHooks, g_skipFrameHooks);

	// VideoModifyImage: 自定义替换图片(BMP/PNG/JPG)。设置后视频流(含"打开看")会被替换为该图。
	// 注意：本程序 ini 为 UTF-8(无 BOM)。GetPrivateProfileStringW 会按系统默认 ANSI(GBK) 解读
	// 文件内容，导致其中文路径被误读为乱码(典型如 "娴嬭瘯")，进而找不到图片。
	// 方案 B：改用 A 版读出值的【原始字节】(无 BOM 时 A 版原样返回文件字节)，再优先按 UTF-8
	// 解析；若严格 UTF-8 解析失败(说明 ini 本身是 GBK 编码)，则回退 CP_ACP(GBK)，
	// 从而兼容任意编码的中文路径。
	{
		char iniPathA[MAX_PATH] = { 0 };
		WideCharToMultiByte(CP_ACP, 0, mainIniPath, -1, iniPathA, MAX_PATH, NULL, NULL);
		char imgPathA[MAX_PATH] = { 0 };
		GetPrivateProfileStringA("JTSettings", "VideoModifyImage", "", imgPathA, MAX_PATH, iniPathA);
		WCHAR imgPath[MAX_PATH] = { 0 };
		if (imgPathA[0] != '\0') {
			int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, imgPathA, -1, imgPath, MAX_PATH);
			if (n == 0) {
				// UTF-8 严格解析失败 -> 按系统 ANSI(GBK) 代码页回退解析
				MultiByteToWideChar(CP_ACP, 0, imgPathA, -1, imgPath, MAX_PATH);
			}
		}
		// 同一张图不重复解码：hk:reset 一次就是一趟 GDI+ 解码 + 整帧拷贝，
		// 而绝大多数 reset 的图路径根本没变（日志里 2 分钟内重载了 8 次）。
		// 判「已发布的那张」而不是「配置里的那条」：解码失败时还要能重试。
		if (imgPath[0] != L'\0') VLoadReplacementImage(imgPath);
		else VUnloadReplacementImage();
		char videoPathA[MAX_PATH] = { 0 };
		GetPrivateProfileStringA("JTSettings", "VideoModifyVideo", "", videoPathA, MAX_PATH, iniPathA);
		WCHAR videoPath[MAX_PATH] = { 0 };
		if (videoPathA[0] != '\0') {
			int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, videoPathA, -1, videoPath, MAX_PATH);
			if (n == 0) MultiByteToWideChar(CP_ACP, 0, videoPathA, -1, videoPath, MAX_PATH);
		}
		char loopValue[16] = { 0 };
		GetPrivateProfileStringA("JTSettings", "VideoModifyLoop", "TRUE", loopValue, 16, iniPathA);
		char modeValue[16] = { 0 };
		GetPrivateProfileStringA("JTSettings", "VideoModifyMode", "video", modeValue, 16, iniPathA);
		bool useImage = _stricmp(modeValue, "image") == 0 || _stricmp(modeValue, "photo") == 0;
		g_VideoImagePath = imgPath; g_VideoPath = videoPath;
		g_VideoLoop = _stricmp(loopValue, "FALSE") != 0 && strcmp(loopValue, "0") != 0;
		g_VideoMode = useImage ? L"image" : L"video";
		VStopReplacementVideo();
		if (!useImage && videoPath[0] != L'\0') VStartReplacementVideo(videoPath, g_VideoLoop);
	}
	// 重载配置时丢弃外部替换画面。走 ExternalSurface 而不是直接 DeleteDC：
	// 捕获线程此刻可能正握着这个 DC，直接删会读到已释放的 GDI 对象。
	g_surface.Set(0, 0, NULL);
	GetPrivateProfileString(L"JTSettings", L"AllowControl", L"TRUE", w, 32, mainIniPath);
	if (StrEqual(w, L"TRUE") || StrEqual(w, L"true") || StrEqual(w, L"1")) allowControl = true;
	else allowControl = false;
	// 光标可见性单独一刀：教师控制的是键鼠输入，不该把指针本身藏掉。
	// 默认开，ini 里写 KeepCursorVisible=FALSE 才回到「广播时看不见光标」。
	GetPrivateProfileString(L"JTSettings", L"KeepCursorVisible", L"TRUE", w, 32, mainIniPath);
	if (StrEqual(w, L"FALSE") || StrEqual(w, L"false") || StrEqual(w, L"0")) keepCursorVisible = false;
	else keepCursorVisible = true;
	// 键盘封锁独立于 AllowControl。ini 里写 BlockKeyboardLock=FALSE 才允许宿主锁键盘，
	// 那是给「确实需要老师把学生键盘按住」的场景留的后门，不是默认。
	GetPrivateProfileString(L"JTSettings", L"BlockKeyboardLock", L"TRUE", w, 32, mainIniPath);
	if (StrEqual(w, L"FALSE") || StrEqual(w, L"false") || StrEqual(w, L"0")) blockKeyboardLock = false;
	else blockKeyboardLock = true;
}
void VLaterInit()
{
	if (PathFileExists(mainIniPath)) 
	{
		VInitSettings();
		VLoadOpWhiteList();
	}
}
void VCreateMsgCenter() {
	hThreadMain = CreateThread(NULL, 0, VMsgCenterRunThread, NULL, 0, NULL);
	VDebugLog(L"VCreateMsgCenter thread=%p", hThreadMain);
}
bool VCloseMsgCenter() {
	bool closed = true;
	if (hWndMsgCenter) {
		if (GetCurrentThreadId() == uiThreadId)
			DestroyWindow(hWndMsgCenter);
		else
			PostMessage(hWndMsgCenter, WM_CLOSE, 0, 0);
	}
	// 等的不是「关窗口」而是「线程真的退出」。超时还留着 HANDLE 不关：
	// 线程还在跑，关掉句柄既救不了它，也让下一次卸载没法再等。
	if (hThreadInitialize) {
		if (GetCurrentThreadId() == initializeThreadId) {
			CloseHandle(hThreadInitialize);
			hThreadInitialize = NULL;
			initializeThreadId = 0;
		}
		else if (WaitForSingleObject(hThreadInitialize, 5000) == WAIT_OBJECT_0) {
			CloseHandle(hThreadInitialize);
			hThreadInitialize = NULL;
			initializeThreadId = 0;
		}
		else {
			VDebugLog(L"VCloseMsgCenter initialize thread still alive");
			closed = false;
		}
	}
	if (hThreadMain) {
		if (GetCurrentThreadId() == uiThreadId) {
			CloseHandle(hThreadMain);
			hThreadMain = NULL;
		}
		else if (WaitForSingleObject(hThreadMain, 5000) == WAIT_OBJECT_0) {
			CloseHandle(hThreadMain);
			hThreadMain = NULL;
		}
		else {
			VDebugLog(L"VCloseMsgCenter message thread still alive");
			closed = false;
		}
	}
	return closed;
}
void VHandleMsg(LPWSTR buff) {
	wstring act(buff);
	vector<wstring> arr;
	SplitString(act, arr, L":");
	if (arr.size() >= 2) {
		if (arr[0] == L"hw")  VHookWindow(arr[1].c_str());
		else if (arr[0] == L"hwf") VHookFWindow(arr[1].c_str());
		else if (arr[0] == L"sh") {
			HWND hWnd = (HWND)_wtol(arr[1].c_str());
			if (IsWindow(hWnd)) mainWindow = hWnd;
			VOutPutStatus(L"[S] %s", buff);
		}
		else if (arr[0] == L"ss") VBoom();
		else if (arr[0] == L"ss2") {
			VDebugLog(L"ss2 terminate requested");
			if (faTerminateProcess)
				faTerminateProcess(GetCurrentProcess(), 0);
			ExitProcess(0);
		}
		else if (arr[0] == L"hk") {
			VOutPutStatus(L"[V] %s", buff);
			if (arr[1] == L"ckstat") {
				// Acknowledge control before optional version probing or driver calls.
				// Those calls can block on slower VMs and must not prevent the handshake.
				VDebugLog(L"ckstat begin version=%d", jiYuVersion);
				VSendMessageBack(L"hkb:succ", hWndMsgCenter);
				VDebugLog(L"ckstat handshake queued");
				if (jiYuVersion == jiYuVersionsAuto) {
					VDebugLog(L"ckstat version probe begin");
					VGetStudentainVersion();
					VDebugLog(L"ckstat version probe end version=%d", jiYuVersion);
				}
				VDebugLog(L"ckstat keyboard unlock begin");
				VUnHookKeyBoard();
				VDebugLog(L"ckstat keyboard unlock end");
				PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_MAIN, NULL);
				PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_RB_FLASH, 0);
				VDebugLog(L"ckstat end");
			}
			else if (arr[1] == L"ckend") VManualQuit();
			else if (arr[1] == L"path" && arr.size() >= 4) {
				wcscpy_s(mainFullPath, arr[2].c_str());
				wcscat_s(mainFullPath, L":");
				wcscat_s(mainFullPath, arr[3].c_str());
			}
			else if (arr[1] == L"inipath" && arr.size() >= 4) {
				wcscpy_s(mainIniPath, arr[2].c_str());
				wcscat_s(mainIniPath, L":");
				wcscat_s(mainIniPath, arr[3].c_str());
				VLaterInit();
				PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_RB_FLASH, 0);
			}
			else if (arr[1] == L"reset") {
				VInitSettings();
				// VInitSettings 只把 ini 重新读进全局变量，不会装钩子。而"要装哪些钩子"
				// 恰恰由这些变量决定（whitePreviewOnly / m_EnableModifyVideoStream），
				// 所以重读之后必须补装，否则运行中改的设置只有标志位生效、钩子没跟上。
				// 注意：这里调的是 VEnsureFrameReplacementHooks()，不是完整的 VInstallHooks ——
				// 后者会重新解析函数指针、枚举全进程模块、起注入线程，只能调用一次。
				VEnsureFrameReplacementHooks();
				VSendMessageBack(L"hkb:succ", hWndMsgCenter);
				PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_RB_FAIL_FLASH, 0);
			}
			else if (arr[1] == L"setmonitor" && arr.size() >= 3) {
				// 显式设置 allowMonitor，直接驱动 live 全局，不被 ini 默认值覆盖
				allowMonitor = (arr[2] == L"1" || arr[2] == L"TRUE" || arr[2] == L"true");
				whitePreviewOnly = !allowMonitor;
				// whitePreviewOnly 决定是否装假桌面 + DC 拦截钩子(GetDesktopWindow /
				// GetWindowDC / CreateDCW / DwmEnableComposition)，而 VInstallHooks 原先
				// 只在钩子加载时按当时的值装一次。运行中把开关改成"禁止查看屏幕"时
				// 标志位变了、钩子却没装，教师依然能看到画面 —— 必须在这里补装。
				// 注意：这里调的是 VEnsureFrameReplacementHooks()，不是完整的 VInstallHooks ——
				// 后者会重新解析函数指针、枚举全进程模块、起注入线程，只能调用一次。
				VEnsureFrameReplacementHooks();
				VSendMessageBack(L"hkb:succ", hWndMsgCenter);
			}
			else if (arr[1] == L"setvideo" && arr.size() >= 3) {
				// 显式设置视频流保护，直接驱动 live 全局
				bool en = (arr[2] == L"1" || arr[2] == L"TRUE" || arr[2] == L"true");
				g_VideoProps.m_Width = GetSystemMetrics(SM_CXSCREEN);
				g_VideoProps.m_Height = GetSystemMetrics(SM_CYSCREEN);
				g_VideoProps.m_EnableModifyVideoStream = en;
				if (!en) VStopReplacementVideo();
				// 同理：BitBlt / JPEG / DispFilter 钩子也是按加载时的标志装的，
				// 运行中开启视频流保护同样必须补装。
				VEnsureFrameReplacementHooks();
				VSendMessageBack(L"hkb:succ", hWndMsgCenter);
			}
			else if (arr[1] == L"setvideoimage" && arr.size() >= 3) {
				g_VideoImagePath = arr[2];
				for (size_t i = 3; i < arr.size(); ++i) { g_VideoImagePath += L":"; g_VideoImagePath += arr[i]; }
				VStopReplacementVideo();
				// 用户明确选了这张图，就必须重解一次：哪怕路径和上次一样，
				// 也可能是他把文件内容换掉了（hk:reset 那条路才跳过重复解码）。
				g_publishedImagePath[0] = L'\0';
				VLoadReplacementImage(g_VideoImagePath.c_str());
				VSendMessageBack(L"hkb:succ", hWndMsgCenter);
			}
			else if (arr[1] == L"setvideofile" && arr.size() >= 3) {
				g_VideoPath = arr[2];
				for (size_t i = 3; i < arr.size(); ++i) { g_VideoPath += L":"; g_VideoPath += arr[i]; }
				VSendMessageBack(VStartReplacementVideo(g_VideoPath.c_str(), g_VideoLoop) ? L"hkb:succ" : L"hkb:fail", hWndMsgCenter);
			}
			else if (arr[1] == L"setvideoloop" && arr.size() >= 3) {
				g_VideoLoop = arr[2] == L"1" || arr[2] == L"TRUE" || arr[2] == L"true";
				VSendMessageBack(L"hkb:succ", hWndMsgCenter);
			}
			else if (arr[1] == L"setvideomode" && arr.size() >= 3) {
				g_VideoMode = (arr[2] == L"image" || arr[2] == L"photo") ? L"image" : L"video";
				if (g_VideoMode == L"image") { VStopReplacementVideo(); if (!g_VideoImagePath.empty()) VLoadReplacementImage(g_VideoImagePath.c_str()); }
				else if (!g_VideoPath.empty()) VStartReplacementVideo(g_VideoPath.c_str(), g_VideoLoop);
				VSendMessageBack(L"hkb:succ", hWndMsgCenter);
			}
			else if (arr[1] == L"fkfull" && arr.size() >= 3) {
				fakeFull = arr[2] == L"true";
				PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_FAKEFULL, NULL);
				PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_RB_FLASH, 0);
			}
		}
		else if (arr[0] == L"ukt") {
			VOutPutStatus(L"[T] %s", buff);
			if (UnLockLocalInput) { UnLockLocalInput(); VSendMessageBack(L"ukt:succ", hWndMsgCenter); }
			else VSendMessageBack(L"ukt:fail", hWndMsgCenter);
		}
		else if (arr[0] == L"test") {
			VOutPutStatus(L"[T] %s", buff);
			VShowOpConfirmDialog(L"test", L"test");
			VSendMessageBack(L"vback:test virus", hWndMsgCenter);
		}
		else if (arr[0] == L"test2") {
			if (arr[1] == L"f") {
				VOutPutStatus(L"test2 > f");
				PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_MAIN_FLASH, NULL);
			}
			//WCHAR str[300]; swprintf_s(str, L"vback:hk29 %s  faavcodec_encode_video : 0x%08X", hk29 ? L"TRUE" : L"FALSE", faavcodec_encode_video);
			//VSendMessageBack(str, hWndMsgCenter);
		}
	}
}

void VAppendStatusLine(const std::wstring& status) {
	statusLines.push_back(status);
	if (statusLines.size() > 100)
		statusLines.erase(statusLines.begin(), statusLines.begin() + (statusLines.size() - 100));
	if (hWndMsgCenter)
		InvalidateRect(hWndMsgCenter, NULL, FALSE);
}

void VOutPutStatus(const wchar_t* str, ...) {
	time_t time_log = time(NULL);
	struct tm tm_log;
	localtime_s(&tm_log, &time_log);
	va_list arg;
	va_start(arg, str);
	wstring format1 = FormatString(L"[%02d:%02d:%02d] %s", tm_log.tm_hour, tm_log.tm_min, tm_log.tm_sec, str);
	wstring out = FormatString(format1.c_str(), arg);
	va_end(arg);

	if (!hWndMsgCenter)
		return;
	if (GetCurrentThreadId() == uiThreadId) {
		VAppendStatusLine(out);
		return;
	}

	wchar_t* status = new (std::nothrow) wchar_t[out.length() + 1];
	if (!status)
		return;
	wcscpy_s(status, out.length() + 1, out.c_str());
	if (!PostMessageW(hWndMsgCenter, WM_STATUS_APPEND, 0, reinterpret_cast<LPARAM>(status)))
		delete[] status;
}
// ===== 读窗口标题：本进程的窗口一律不投递消息 =================================
//
// GetWindowText 对**本进程**的窗口不是「读一下」，而是 SendMessage(WM_GETTEXT)：
// 它会同步进对方的窗口过程。我们把它放在窗口钩子里，等于在宿主 SetWindowLong /
// SetWindowPos 的中途，往它正在搭的那个窗口里塞一条消息。伽卡他卡 Student.exe
// 就是死在这上面 —— 崩溃现场 0x466B4A 是 `call [eax+0x18C]`，eax 还是 NULL，
// 窗口对象没挂上，WM_GETTEXT 先到了。
//
// 按目标线程分三档：
//   别的进程  —— GetWindowText 读的是窗口上存的那份文本，不投递，照用；
//   本进程    —— 一律走 InternalGetWindowText，直接取 win32k 里那份文本。
//                它是系统调用，不经过窗口过程，同线程/跨线程都不会重入。
typedef int (WINAPI *fnInternalGetWindowText)(HWND, LPWSTR, int);

static int VInternalGetWindowText(HWND hWnd, wchar_t* buf, int cch)
{
	static fnInternalGetWindowText fn = NULL;
	static LONG probed = 0;
	if (InterlockedCompareExchange(&probed, 1, 0) == 0) {
		HMODULE u = GetModuleHandleW(L"user32.dll");
		if (u) fn = (fnInternalGetWindowText)GetProcAddress(u, "InternalGetWindowText");
	}
	if (!fn) return 0;
	return fn(hWnd, buf, cch);
}

struct VTitleSlot { HWND hwnd; DWORD tick; wchar_t text[64]; };
static VTitleSlot g_titleSlots[12] = {};
static SRWLOCK g_titleLock = SRWLOCK_INIT;

static bool VTitleCacheGet(HWND hWnd, wchar_t* buf, int cch)
{
	const DWORD now = GetTickCount();
	bool hit = false;
	AcquireSRWLockShared(&g_titleLock);
	for (int i = 0; i < _countof(g_titleSlots); ++i) {
		if (g_titleSlots[i].hwnd != hWnd || g_titleSlots[i].tick == 0) continue;
		if (now - g_titleSlots[i].tick > 3000) continue;   // 槽位没排序，不能 break
		wcsncpy_s(buf, static_cast<size_t>(cch), g_titleSlots[i].text, _TRUNCATE);
		hit = true;
		break;
	}
	ReleaseSRWLockShared(&g_titleLock);
	return hit;
}

static void VTitleCachePut(HWND hWnd, const wchar_t* text)
{
	if (!hWnd || !text) return;
	const DWORD now = GetTickCount();
	AcquireSRWLockExclusive(&g_titleLock);
	int slot = -1, oldest = 0;
	for (int i = 0; i < _countof(g_titleSlots); ++i) {
		if (g_titleSlots[i].hwnd == hWnd) { slot = i; break; }
		if (g_titleSlots[i].hwnd == NULL) { slot = i; break; }
		if (g_titleSlots[i].tick < g_titleSlots[oldest].tick) oldest = i;
	}
	if (slot < 0) slot = oldest;
	g_titleSlots[slot].hwnd = hWnd;
	g_titleSlots[slot].tick = now;
	wcsncpy_s(g_titleSlots[slot].text, _countof(g_titleSlots[slot].text), text, _TRUNCATE);
	ReleaseSRWLockExclusive(&g_titleLock);
}

bool VWindowTitle(HWND hWnd, wchar_t* buf, int cch)
{
	if (!buf || cch <= 0) return false;
	buf[0] = 0;
	if (!hWnd) return false;

	// 缓存优先：钩子里一秒能问上千次，没必要每次都进一次系统调用。
	if (VTitleCacheGet(hWnd, buf, cch)) return buf[0] != 0;

	DWORD pid = 0;
	if (!GetWindowThreadProcessId(hWnd, &pid)) return false;

	bool ok = false;
	if (pid != GetCurrentProcessId()) {
		ok = GetWindowTextW(hWnd, buf, cch) > 0;
	} else {
		ok = VInternalGetWindowText(hWnd, buf, cch) > 0;
	}

	if (!ok) buf[0] = 0;
	if (ok) VTitleCachePut(hWnd, buf);
	return ok;
}

bool VWindowTextIsGb(const wchar_t* text) {

	// 极域那套中文关键词，靠的是广播窗口标题本身。
	if (StringHlp::StrContainsW(text, L"广播", nullptr) || StringHlp::StrContainsW(text, L"演示", nullptr)
		|| StringHlp::StrContainsW(text, L"共享", nullptr) || StringHlp::StrEqualW(text, L"屏幕演播室窗口") 
		|| StringHlp::StrContainsW(text, L"共享屏幕", nullptr))
		return true;
	// Veyon 的演示窗口标题来自 plugins/demo/DemoClient.cpp 的 tr("Veyon Demo")。
	// 只认这一串：命中之后 VFixGuangBoWindow 会给窗口补 WS_OVERLAPPEDWINDOW 并
	// 接管窗口过程，不看窗口大小，宽到只写 "Veyon" 就会把它自己的小窗口也捎上。
	// 别的语言可能把这个标题翻译掉，真机上窗口化没生效先去看标题。
	return StringHlp::StrContainsW(text, L"Veyon Demo", nullptr);
}
void VHookFWindow(const wchar_t* hWndStr) {
	HWND hWnd = (HWND)_wtol(hWndStr);
	if (IsWindow(hWnd)) {
		//GuangBo window fix
		if (hWnd != jiYuGBWnd) {
			WCHAR text[64] = {};
			VWindowTitle(hWnd, text, _countof(text));
			if (VWindowTextIsGb(text)) {
				VFixGuangBoWindow(hWnd);
				jiYuGBWnd = hWnd;
			}
		}
		if (!VIsInIllegalWindows(hWnd)) {
			{ VWndListGuard guard; jiYuWnds.push_back(hWnd); }
		}
	}
}
void VHookWindow(const wchar_t* hWndStr) {
	HWND hWnd = (HWND)_wtol(hWndStr);
	if (IsWindow(hWnd)) {
		//GuangBo window fix
		if (hWnd != jiYuGBWnd) {
			WCHAR text[64] = {};
			VWindowTitle(hWnd, text, _countof(text));
			if (VWindowTextIsGb(text)) {
				VFixGuangBoWindow(hWnd);
				jiYuGBWnd = hWnd;
			}
		}
		//
		if (!VIsInIllegalWindows(hWnd)) {
			{ VWndListGuard guard; jiYuWnds.push_back(hWnd); }
			//{ VWndListGuard guard; jiYuWndCanSize.push_back(hWnd); }
		}
	}
}
void VFixGuangBoWindow(HWND hWnd)
{
	if (gbWindow != hWnd) {
		gbWindow = hWnd;
		VOutPutStatus(L"[H] Guang Bo Window : %d", hWnd);
	}
	//WNDPROC 接管
	WNDPROC oldWndProc = (WNDPROC)GetWindowLongPtr(hWnd, GWLP_WNDPROC);
	if (oldWndProc != (WNDPROC)JiYuWndProc) {
		jiYuWndProc = (WNDPROC)oldWndProc;
		SetWindowLongPtr(hWnd, GWLP_WNDPROC, (LONG_PTR)JiYuWndProc);
		VOutPutStatus(L"[J] Hooked hWnd %d (0x%08x) WNDPROC", hWnd, hWnd);
		// 别用同步的 SendMessage：这里可能正跑在宿主的窗口过程里，投递过去就是重入。
		PostMessage(hWnd, WM_SHOWWINDOW, TRUE, FALSE);
	}
	LONG style = GetWindowLong(hWnd, GWL_STYLE);
	if ((style & WS_OVERLAPPEDWINDOW) != WS_OVERLAPPEDWINDOW)
		style |= WS_OVERLAPPEDWINDOW;
	if ((style & WS_SYSMENU) != WS_SYSMENU)
		style |= WS_SYSMENU;
	SetWindowLong(hWnd, GWL_STYLE, style);
	// 不再往宿主的系统菜单里挂「广播窗口全屏 / 置顶」。那两项和窗口右键菜单是
	// 同一件事的第二份入口，界面上就变成「菜单里还有一套 DzjsTrainer 的东西」。
	// 全屏与置顶统一收在右键菜单里，动作走 GuardWindow 的记录表。
	gbCurrentIsTop = (GetWindowLong(gbWindow, GWL_EXSTYLE) & WS_EX_TOPMOST) == WS_EX_TOPMOST;

	//类属性
	LONG oldWndClsLong = GetClassLong(gbWindow, GCL_STYLE);
	oldWndClsLong ^= CS_NOCLOSE;
	SetClassLong(gbWindow, GCL_STYLE, oldWndClsLong);

	isGbFounded = true;
}
bool VIsInIllegalWindows(HWND hWnd) {
	VWndListGuard guard;
	list<HWND>::iterator testiterator;
	for (testiterator = jiYuWnds.begin(); testiterator != jiYuWnds.end(); testiterator++)
	{
		if ((*testiterator) == hWnd)
		{
			// 全量集里多个窗口钩子对这些窗口直接 return TRUE（吞掉极域的操作）。
			// 限流记录：卡死时日志能指出是哪个窗口、被拦了多少次。
			static volatile LONG s_illegalLogCount = 0;
			LONG n = InterlockedIncrement(&s_illegalLogCount);
			if (g_hookTrace && (n <= 200 || (n % 500 == 0)))
				VDebugLog(L"VIsInIllegalWindows hit hwnd=%p count=%ld", hWnd, n);
			return true;
		}
	}
	return false;
}
bool VIsInIllegalCanSizeWindows(HWND hWnd) {
	VWndListGuard guard;
	list<HWND>::iterator testiterator;
	for (testiterator = jiYuWndCanSize.begin(); testiterator != jiYuWndCanSize.end(); testiterator++)
	{
		if ((*testiterator) == hWnd)
			return true;
	}
	return false;
}
bool VIsInIllegalWindowMessage(UINT msg) {
	return msg == WM_CLOSE || msg == WM_DESTROY;
}
void VBoom() {

	PostQuitMessage(0);
	ExitProcess(0);

	/*
	CHAR*P = 0;
	*P = 0;
	*/
}
void VSendMessageBack(LPCWSTR buff, HWND hDlg) {
	// 通用宿主（用户指定进程）不参与主程序的 hk: 状态协议：不回传、不握手，
	// 也不会因为找不到主窗口误判失联而弹 IDD_OUTCTL。下行命令仍可正常接收。
	if (g_customHost) {
		VDebugLog(L"message back suppressed custom-host command=%s", buff ? buff : L"(null)");
		return;
	}
	HWND receiveWindow = NULL;
	if (tlsCommandSender && IsWindow(tlsCommandSender))
		receiveWindow = tlsCommandSender;
	if (!receiveWindow)
		receiveWindow = FindControlWindow();
	if (!receiveWindow) {
		// 启动竞态：主窗口可能比 hooks 注入晚几十到几百毫秒才建好。
		// 原来第一次 FindWindow 失败就立刻弹 IDD_OUTCTL 模态框，既卡住
		// 消息线程，又会误触发 -r3 重启主程序。先做有限重试（最多 1 秒）。
		int retries = 0;
		for (; retries < 5 && !receiveWindow; ++retries) {
			Sleep(200);
			receiveWindow = FindControlWindow();
		}
		if (receiveWindow)
			VDebugLog(L"message back recovered after %d control-window retries", retries);
	}
	if (receiveWindow) {
		SendMessageBackContext* context = new (std::nothrow) SendMessageBackContext();
		if (!context) {
			VDebugLog(L"message back enqueue failed command=%s reason=allocation-failed", buff ? buff : L"(null)");
			return;
		}
		context->senderWindow = hDlg;
		context->preferredReceiver = tlsCommandSender;
		context->message = buff ? buff : L"";
		VDebugLog(L"message back queue requested command=%s receiver=%p preferred=%p", context->message.c_str(), receiveWindow, context->preferredReceiver);
		HANDLE sendThread = CreateThread(NULL, 0, VSendMessageBackThread, context, 0, NULL);
		if (sendThread) {
			CloseHandle(sendThread);
		}
		else {
			VDebugLog(L"message back enqueue failed command=%s error=%lu", context->message.c_str(), GetLastError());
			delete context;
		}
	}
	else if(!outlineEndJiy) {
		VDebugLog(L"message back control window not found class=%s display=%s legacy=%s command=%s",
			kDzjsControlWindowClass, kDzjsDisplayWindowTitle, kLegacyControlWindowTitle,
			buff ? buff : L"(null)");
		PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_MAIN_OUT, 0);
		PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_RB_FAIL, 0);
		outlineEndJiy = true;
		if (forceKill) {
			if (_waccess_s(mainFullPath, 0) == 0)
				ShellExecute(hWndMsgCenter, L"open", mainFullPath, L"-r2", NULL, SW_NORMAL);
			VBoom();
		}
		else {
			VShowOutOfControlDlg();
			if (hWndOutOfControlConformRs == IDC_KILL) {
				PostQuitMessage(0);
				ExitProcess(0);
			}
			else if (hWndOutOfControlConformRs != IDCANCEL)
			{
				outlineEndJiy = false;
				if (_waccess_s(mainFullPath, 0) == 0)
					ShellExecute(hWndMsgCenter, L"open", mainFullPath, L"-r3", NULL, SW_NORMAL);
			}
		}
	}
}
// ---- 关机拦截的通知 ----------------------------------------------------------
// 拦截本身在 GuardProcess 的 detour 里完成，这里只负责把「刚挡下一次关机」
// 告诉主程序。走的是和 hkb: 状态回传同一条 WM_COPYDATA 通道，但**不能**复用
// VSendMessageBack：那个函数在通用宿主（g_customHost）下直接丢弃回传，而
// 红蜘蛛、伽卡他卡这些宿主恰恰也是通用宿主，挡下关机后主程序就什么都不知道了。
struct ShutdownNotice
{
	std::wstring api;
};

static DWORD WINAPI VShutdownNoticeThread(LPVOID param)
{
	VWorkerScope workerGuard;
	ShutdownNotice* notice = static_cast<ShutdownNotice*>(param);
	if (!notice) return 0;

	HWND receiver = FindControlWindow();
	if (receiver) {
		std::wstring message = L"hkb:shutdown:";
		message += notice->api;
		COPYDATASTRUCT copyData = { 0 };
		copyData.lpData = const_cast<wchar_t*>(message.c_str());
		copyData.cbData = static_cast<DWORD>(sizeof(WCHAR) * (message.length() + 1));
		DWORD_PTR response = 0;
		ULONGLONG started = GetTickCount64();
		LRESULT result = SendMessageTimeoutW(receiver, WM_COPYDATA, 0,
			reinterpret_cast<LPARAM>(&copyData), SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &response);
		VDebugLog(L"shutdown notice complete api=%s target=%p result=%lld error=%lu elapsedMs=%llu",
			notice->api.c_str(), receiver, static_cast<long long>(result), GetLastError(),
			GetTickCount64() - started);
	}
	else {
		VDebugLog(L"shutdown notice dropped api=%s reason=receiver-not-found", notice->api.c_str());
	}
	delete notice;
	return 0;
}

void VNotifyShutdownBlocked(const wchar_t* api)
{
	// 一次关机尝试常常连着走好几层（ExitWindowsEx → InitiateSystemShutdownEx →
	// NtSetSystemPowerState），每个 detour 都弹一条提示会刷屏。2 秒内只报第一条。
	static volatile LONG lastTick = 0;
	const LONG now = static_cast<LONG>(GetTickCount64());
	const LONG previous = lastTick;
	if (previous != 0 && (now - previous) < 2000) return;
	InterlockedExchange(&lastTick, now);

	ShutdownNotice* notice = new (std::nothrow) ShutdownNotice();
	if (!notice) return;
	notice->api = api ? api : L"unknown";
	HANDLE thread = CreateThread(NULL, 0, VShutdownNoticeThread, notice, 0, NULL);
	if (thread) CloseHandle(thread);
	else delete notice;
}

// ---- 强制窗口化的通知 --------------------------------------------------------
// 和关机拦截同一套路：钩子里不能同步发 WM_COPYDATA（宿主线程可能正等着
// 主程序回消息），起一个短线程发完就退。VSendMessageBack 在通用宿主下会被
// 丢弃，所以这里直接用 FindControlWindow + SendMessageTimeout。
//
// 消息统一按 hkb:<事件>:<字段...> 拼好再发，主程序按 ':' 切。下面两个通知
// 只是拼串，别在这里各自再写一遍线程与 COPYDATA。
static DWORD WINAPI VNotifyLineThread(LPVOID param)
{
	VWorkerScope workerGuard;
	WCHAR* line = static_cast<WCHAR*>(param);
	if (!line) return 0;
	HWND receiver = FindControlWindow();
	if (receiver) {
		COPYDATASTRUCT copyData = { 0 };
		copyData.lpData = line;
		copyData.cbData = static_cast<DWORD>(sizeof(WCHAR) * (wcslen(line) + 1));
		DWORD_PTR response = 0;
		SendMessageTimeoutW(receiver, WM_COPYDATA, 0,
			reinterpret_cast<LPARAM>(&copyData), SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &response);
	}
	free(line);
	return 0;
}

static void VNotifyLine(const WCHAR* format, ...)
{
	WCHAR* line = static_cast<WCHAR*>(malloc(sizeof(WCHAR) * 256));
	if (!line) return;
	va_list args;
	va_start(args, format);
	_vsnwprintf_s(line, 256, _TRUNCATE, format, args);
	va_end(args);
	HANDLE thread = CreateThread(NULL, 0, VNotifyLineThread, line, 0, NULL);
	if (thread) CloseHandle(thread);
	else free(line);
}

void VNotifyDiag(const WCHAR* text)
{
	VNotifyLine(L"hkb:diag:%s", text ? text : L"-");
}

// 被控窗口右键菜单里的「DzjsTrainer 帮助」：还是走老菜单那条 hkb:showhelp，
// 主程序收到后打开帮助文档。
void VNotifyShowHelp()
{
	VSendMessageBack(L"hkb:showhelp", hWndMsgCenter);
}

void VNotifyWindowed(HWND hWnd, const WCHAR* cls, int fromW, int fromH, int toW, int toH)
{
	UNREFERENCED_PARAMETER(hWnd);
	VNotifyLine(L"hkb:windowed:%s:%dx%d:%dx%d",
		(cls && cls[0]) ? cls : L"-", fromW, fromH, toW, toH);
}

void VNotifyFullScreenAsk(const WCHAR* cls, bool allow, int cx, int cy)
{
	VNotifyLine(L"hkb:ask:%s:%s:%dx%d", allow ? L"allow" : L"windowed",
		(cls && cls[0]) ? cls : L"-", cx, cy);
}

void VManualQuit()
{
	VCloseFuckDrivers();
	VCloseMsgCenter();
	{ VWndListGuard guard; jiYuWnds.clear(); }
	loaded = false;
}

bool VIsWindowGbOrHp(HWND hWnd) {
	WCHAR text[64] = {};
	VWindowTitle(hWnd, text, _countof(text));
	return VWindowTextIsGb(text) || StrEqual(text, L"BlackScreen Window");
}
bool VIsWindowGb(HWND hWnd) {
	WCHAR text[64] = {};
	VWindowTitle(hWnd, text, _countof(text));
	return VWindowTextIsGb(text);
}
bool VIsWindowHp(HWND hWnd) {
	WCHAR text[64] = {};
	VWindowTitle(hWnd, text, _countof(text));
	return StrEqual(text, L"BlackScreen Window");
}
void VSwitchLockState(bool l) {
	if (isLocked != l) {
		isLocked = l;
		PostMessageW(hWndMsgCenter, WM_COMMAND, IDC_SW_STATUS_LOCKED, NULL);
		WCHAR str[32]; swprintf_s(str, L"hkb:jyk:%s", l ? L"1" : L"0");
		VSendMessageBack(str, hWndMsgCenter);
		if (jiYuGBDeskRdWnd) {
			RECT rc, rcTool; GetWindowRect(jiYuGBDeskRdWnd, &rc);
			if (jiYuGBToolWnd) {
				GetClientRect(jiYuGBToolWnd, &rcTool);
				jiYuGBToolHeight = rcTool.bottom - rcTool.top;
			}
			raMoveWindow(jiYuGBDeskRdWnd, 0, isLocked ? 0 : jiYuGBToolHeight,
				rc.right - rc.left, rc.bottom - rc.top - (isLocked ? 0 : jiYuGBToolHeight), TRUE);
		}
	}
}
void VSwitchLockState(HWND hWnd, bool l) {
	if (l) {
		if (!isLocked && VIsWindowGbOrHp(hWnd)) {
			if (VIsWindowGb(hWnd))
				isGbFounded = true;
			VSwitchLockState(l);
		}
	}
	else {
		if (isLocked && VIsWindowGbOrHp(hWnd)) {
			if (VIsWindowGb(hWnd))
				isGbFounded = false;
			VSwitchLockState(l);
		}
	}
}
// 我们自己发起的解锁要放行到驱动。UnLockLocalInput 内部多半也在往 TDKeybd
// 发 IOCTL，要是被 hkDeviceIoControl 一起吞掉，这次解锁就成了空转 —— 键盘锁
// 在注入前就压上的那种（连广播都没开始）会永远解不开。按线程记深度：这层
// 调用是同步的，同一个线程进出一次就够。
__declspec(thread) static int g_kbdUnlockDepth = 0;
// 解锁也可能不是同步的：UnLockLocalInput 要是把活派给别的线程（PostMessage
// 回自己的 UI 线程之类），真正那条 IOCTL 就不在打过标记的线程里，会被一起
// 吞掉。所以再加一个全局的放行窗口，从调用开始算 500 毫秒，谁发的都放。
static volatile LONG g_kbdUnlockUntil = 0;
bool VKeyboardUnlockInProgress()
{
	if (g_kbdUnlockDepth > 0) return true;
	const LONG until = g_kbdUnlockUntil;
	if (until == 0) return false;
	return static_cast<LONG>(GetTickCount() - static_cast<DWORD>(until)) < 0;
}

void VUnHookKeyBoard() {
	HMODULE hTDMaster = GetModuleHandle(L"LibTDMaster.dll");
	if (hTDMaster) {
		fnDoneHook DoneHook = (fnDoneHook)GetProcAddress(hTDMaster, "DoneHook");
		UnLockLocalInput = (fnUnLockLocalInput)GetProcAddress(hTDMaster, "UnLockLocalInput");
		++g_kbdUnlockDepth;
		InterlockedExchange(&g_kbdUnlockUntil, static_cast<LONG>(GetTickCount() + 500));
		if (UnLockLocalInput) {
			UnLockLocalInput();
			VOutPutStatus(L"[V] Unlocked Local Input. ");
		}
		else if (DoneHook) {
			DoneHook();
			VOutPutStatus(L"[V] Forece call DoneHook .");
		}
		--g_kbdUnlockDepth;
	}
}
void VGetStudentainVersion() 
{
	//Get main mod name
	WCHAR mainModName[MAX_PATH];
	GetModuleFileName(NULL, mainModName, MAX_PATH);
	WCHAR mainModVersion[64];

	VOutPutStatus(L"[V] VGetExeInfo %s ", mainModName);
	//获取极域版本
	if (VGetExeInfo(mainModName, L"ProductVersion", mainModVersion, 64)) {

		VOutPutStatus(L"[V] JiYu Version : %s", mainModVersion);

		if (wcscmp(mainModVersion, L"5.01 Baseline") == 0) {
			jiYuVersion = jiYuVersions::jiYuVersions40;
			VOutPutStatus(L"[V] 当前是：极域 V4 2010 专业版");
		}
		else if (wcscmp(mainModVersion, L"2.07 CMPC") == 0) {
			jiYuVersion = jiYuVersions::jiYuVersions402016HH;
			VOutPutStatus(L"[V] 当前是：极域 V6.0 2016 豪华版");
		}

	}else VOutPutStatus(L"[V] VGetExeInfo err !");

}
BOOL VGetExeInfo(LPWSTR strFilePath, LPCWSTR InfoItem, LPWSTR str, int maxCount)
{
	/*
	CompanyName
	FileDescription
	FileVersion
	InternalName
	LegalCopyright
	OriginalFilename
	ProductName
	ProductVersion
	Comments
	LegalTrademarks
	PrivateBuild
	SpecialBuild
	*/

	TCHAR   szResult[256];
	TCHAR   szGetName[256];
	LPWSTR  lpVersion = { 0 };        // String pointer to Item text
	DWORD   dwVerInfoSize;    // Size of version information block
	DWORD   dwVerHnd = 0;        // An 'ignored' parameter, always '0'
	UINT    uVersionLen;
	BOOL    bRetCode;

	dwVerInfoSize = GetFileVersionInfoSize(strFilePath, &dwVerHnd);
	if (dwVerInfoSize) {
		LPSTR   lpstrVffInfo;
		HANDLE  hMem;
		hMem = GlobalAlloc(GMEM_MOVEABLE, dwVerInfoSize);
		lpstrVffInfo = (LPSTR)GlobalLock(hMem);
		GetFileVersionInfo(strFilePath, dwVerHnd, dwVerInfoSize, lpstrVffInfo);
		lstrcpy(szGetName, L"\\VarFileInfo\\Translation");
		uVersionLen = 0;
		lpVersion = NULL;
		bRetCode = VerQueryValue((LPVOID)lpstrVffInfo,
			szGetName,
			(void **)&lpVersion,
			(UINT *)&uVersionLen);
		if (bRetCode && uVersionLen && lpVersion)
			wsprintf(szResult, L"%04x%04x", (WORD)(*((DWORD *)lpVersion)),
			(WORD)(*((DWORD *)lpVersion) >> 16));
		else lstrcpy(szResult, L"041904b0");
		wsprintf(szGetName, L"\\StringFileInfo\\%s\\", szResult);
		lstrcat(szGetName, InfoItem);
		uVersionLen = 0;
		lpVersion = NULL;
		bRetCode = VerQueryValue((LPVOID)lpstrVffInfo,
			szGetName,
			(void **)&lpVersion,
			(UINT *)&uVersionLen);
		if (bRetCode && uVersionLen && lpVersion) {
			if (str) {
				wcscpy_s(str, maxCount, lpVersion);
				return TRUE;
			}
		}
	}
	return FALSE;
}

INT_PTR CALLBACK VShowOpConfirmWndProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
	LRESULT lResult = 0;
	switch (message)
	{
	case WM_INITDIALOG: {

		SendMessage(hDlg, WM_SETICON, ICON_SMALL, (LPARAM)LoadIcon(hInst, MAKEINTRESOURCE(IDI_ICONWARN)));
		SendMessage(hDlg, WM_SETICON, ICON_BIG, (LPARAM)LoadIcon(hInst, MAKEINTRESOURCE(IDI_ICONWARN)));

		SetDlgItemText(hDlg, IDC_EDIT_OP_PATH, currOpCfPath);
		SetDlgItemText(hDlg, IDC_EDIT_OP_PARARM, currOpCfPararm);

		SetWindowLongPtr(GetDlgItem(hDlg, IDNO), GWLP_USERDATA, (LPARAM)30);
		SetTimer(hDlg, TIMER_COUNTDOWN_TICK, 1000, NULL);

		lResult = TRUE;
		break;
	}
	case WM_TIMER: {
		if (wParam == TIMER_COUNTDOWN_TICK) {
			int w = (int)GetWindowLongPtr(GetDlgItem(hDlg, IDNO), GWLP_USERDATA);
			if (w > 0) {
				WCHAR str[18]; swprintf_s(str, L"拒绝 (%d)", w); 
				SetWindowLongPtr(GetDlgItem(hDlg, IDNO), GWLP_USERDATA, (LPARAM)(w - 1));
				SetDlgItemText(hDlg, IDNO, str);
			}
			else SendMessage(hDlg, WM_COMMAND, IDNO, NULL);
		}
		break;
	}
	case WM_COMMAND: {
		if (wParam == IDYES || wParam == IDNO || wParam == IDCANCEL) { 
			hWndOpConformRs = wParam; 
			lResult = wParam;
			DestroyWindow(hDlg);
		} 
		if (wParam == IDC_CHECK_BANDALL) {
			bandAllRunOp = IsDlgButtonChecked(hDlg, IDC_CHECK_BANDALL);
		}
		if (wParam == IDC_CHECK_ALOW) {
			allowNextRunOp = IsDlgButtonChecked(hDlg, IDC_CHECK_ALOW);
		}
		break;
	}
	case WM_DESTROY: {
		PostQuitMessage(0);
		break;
	}
	}
	return lResult;
}
INT_PTR CALLBACK VShowOutOfControlWndProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
	LRESULT lResult = 0;
	switch (message)
	{
	case WM_INITDIALOG: {

		SendMessage(hDlg, WM_SETICON, ICON_SMALL, (LPARAM)LoadIcon(hInst, MAKEINTRESOURCE(IDI_ICONWARN)));
		SendMessage(hDlg, WM_SETICON, ICON_BIG, (LPARAM)LoadIcon(hInst, MAKEINTRESOURCE(IDI_ICONWARN)));

		SetDlgItemText(hDlg, IDC_EDIT_OP_PATH, currOpCfPath);
		SetDlgItemText(hDlg, IDC_EDIT_OP_PARARM, currOpCfPararm);

		SetWindowLongPtr(GetDlgItem(hDlg, IDC_RESTART), GWLP_USERDATA, (LPARAM)7);
		SetTimer(hDlg, TIMER_COUNTDOWN_TICK, 1000, NULL);

		lResult = TRUE;
		break;
	}
	case WM_TIMER: {
		if (wParam == TIMER_COUNTDOWN_TICK) {
			int w = (int)GetWindowLongPtr(GetDlgItem(hDlg, IDC_RESTART), GWLP_USERDATA);
			if (w > 0) {
				WCHAR str[18]; swprintf_s(str, L"重启主程序 (%d)", w);
				SetWindowLongPtr(GetDlgItem(hDlg, IDC_RESTART), GWLP_USERDATA, (LPARAM)(w - 1));
				SetDlgItemText(hDlg, IDC_RESTART, str);
			}
			else SendMessage(hDlg, WM_COMMAND, IDC_RESTART, NULL);
		}
		break;
	}
	case WM_COMMAND: {
		if (wParam == IDC_RESTART || wParam == IDNO || wParam == IDC_KILL || wParam == IDCANCEL) {
			// 「不理会」按钮是 IDNO，而 VSendMessageBack 只把 IDCANCEL 当作
			// "不动作"，原来点它照样会 -r3 重启主程序。统一映射成 IDCANCEL。
			hWndOutOfControlConformRs = (wParam == IDNO) ? IDCANCEL : wParam;
			lResult = hWndOutOfControlConformRs;
			DestroyWindow(hDlg);
		}
		break;
	}
	case WM_CLOSE: {
		// 本过程不走 DefDlgProc，原来点 X / Esc 完全没反应。
		hWndOutOfControlConformRs = IDCANCEL;
		DestroyWindow(hDlg);
		break;
	}
	case WM_DESTROY: {
		PostQuitMessage(0);
		break;
	}
	}
	return lResult;
}
std::wstring VGetExtension(std::wstring path)
{
	if (path == L"")
		return nullptr;

	size_t length = path.size();
	size_t num = length;
	while (--num >= 0)
	{
		wchar_t c = (path)[num];
		if (c == L'.')
		{
			if (num != length - 1)
			{
				return std::wstring(path.substr(num, length - num));
			}
			return nullptr;
		}
		else if (c == DirectorySeparatorChar || c == AltDirectorySeparatorChar || c == VolumeSeparatorChar)
		{
			break;
		}
	}
	return nullptr;
}
BOOL VShowOutOfControlDlg() {

	hWndOutOfControlConformRs = 0;

	HWND hWnd = CreateDialog(hInst, MAKEINTRESOURCE(IDD_OUTCTL), NULL, VShowOutOfControlWndProc);
	ShowWindow(hWnd, SW_SHOW);
	UpdateWindow(hWnd);

	MSG msg;
	while (GetMessage(&msg, nullptr, 0, 0))
	{
		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}

	return hWndOutOfControlConformRs == IDYES;
}
BOOL VShowOpConfirmDialog(LPCWSTR file, LPCWSTR pararm) {
	if (file) wcsncpy_s(currOpCfPath, file, MAX_PATH); else wcscpy_s(currOpCfPath, L"");
	if (pararm) wcsncpy_s(currOpCfPararm, pararm, MAX_PATH); else wcscpy_s(currOpCfPararm, L"");

	allowNextRunOp = false;
	hWndOpConformRs = 0;

	HWND hWnd = CreateDialog(hInst, MAKEINTRESOURCE(IDD_OPASK), NULL, VShowOpConfirmWndProc);
	ShowWindow(hWnd, SW_SHOW);
	UpdateWindow(hWnd);

	MSG msg;
	while (GetMessage(&msg, nullptr, 0, 0))
	{
		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}

	if (allowNextRunOp) {

		LPCWSTR exePath = NULL;
		if (!StrEmepty(file) && _waccess_s(file, 0) == 0) exePath = file;
		else if (!StrEmepty(pararm) && _waccess_s(pararm, 0) == 0) exePath = pararm;
		else if (!StrEmepty(file)) exePath = file;
		else if (!StrEmepty(pararm)) exePath = pararm;

		VAddOpToWhiteList(exePath);
	}

	return hWndOpConformRs == IDYES;
}	

LRESULT CALLBACK VCBTProc(int nCode, WPARAM wParam, LPARAM lParam) {
	return TRUE;
}

void VLoadOpWhiteList() {
	WCHAR mainWhiteListPath[MAX_PATH];
	wcscpy_s(mainWhiteListPath, mainFullPath);
	PathRemoveFileSpec(mainWhiteListPath);
	wcscat_s(mainWhiteListPath, L"\\JiYuKillerOpWhiteList.txt");

	if (PathFileExists(mainWhiteListPath)) {
		FILE * fp;
		int linenum;
		WCHAR * p, buf[1024];

	   _wfopen_s(&fp, mainWhiteListPath, L"r");
		if (fp == NULL) {
			return;
		}
		
		for (linenum = 1; fgetws(buf, sizeof(buf), fp) != NULL; ++linenum) {
			if ((p = wcschr(buf, L'\n')) == NULL) {
				p = buf + wcslen(buf);
			}
			if (p > buf && p[-1] == L'\r') {
				--p;
			}
			*p = L'\0';
			for (p = buf; *p != L'\0' && isspace((int)*p); ++p) {
				;
			}
			if (*p == L'\0' || *p == L'#') {
				continue;
			}

			VAddOpToWhiteList(p);
		}
		fclose(fp);
	}
}
void VAddOpToWhiteList(const wchar_t* cmd) {
	wstring wcmd = wstring(cmd);
	wcmd = StringHlp::StrLoW(wcmd.data());
	if (!VIsOpInWhiteList(wcmd.c_str()))
		runOPWhiteList.push_back(wcmd);
}
bool VIsOpInWhiteList(const wchar_t* cmd) {
	wstring wcmd = wstring(cmd);
	wcmd = StringHlp::StrLoW(wcmd.data());
	std::list<std::wstring>::iterator iter;
	for (iter = runOPWhiteList.begin(); iter != runOPWhiteList.end(); iter++)
	{
		if ((*iter) == wcmd)
			return true;
	}
	return false;
}

// ===================== 视频流自定义图片替换 =====================
// JPEG 钩覆盖缩略预览；实时 H.264 "打开看"由下方 backing bitmap GDI 绘制路径覆盖。
// 两条路径共享同一次图片解码结果。

// 解码 BMP/PNG/JPG 为 RGB24(R,G,B) 缓冲,行无对齐(stride=w*3)。返回缓冲用 delete[] 释放。
// 用系统自带 GDI+(自带 BMP/PNG/JPG 解码器,无需 WIC/COM)。
static bool GDIPlusDecodeToRGB24(LPCWSTR path, BYTE*& outBuf, int& outW, int& outH)
{
	outBuf = NULL; outW = 0; outH = 0;
	Gdiplus::GdiplusStartupInput gsi;
	ULONG_PTR token = 0;
	if (Gdiplus::GdiplusStartup(&token, &gsi, NULL) != Gdiplus::Ok) return false;
	bool ok = false;
	Gdiplus::Bitmap* bmp = Gdiplus::Bitmap::FromFile(path);
	if (bmp && bmp->GetLastStatus() == Gdiplus::Ok) {
		UINT w = bmp->GetWidth();
		UINT h = bmp->GetHeight();
		if (w > 0 && h > 0 && w <= 16384 && h <= 16384) {
			Gdiplus::BitmapData bd;
			Gdiplus::Rect r(0, 0, w, h);
			if (bmp->LockBits(&r, Gdiplus::ImageLockModeRead, PixelFormat24bppRGB, &bd) == Gdiplus::Ok) {
				// GDI+ 24bpp 为 BGR 顺序,转为 RGB24 并去掉行对齐(stride 可能更大)。
				BYTE* rgb = new (std::nothrow) BYTE[(size_t)w * 3 * h];
				if (rgb) {
					for (UINT y = 0; y < h; y++) {
						const BYTE* s = (const BYTE*)bd.Scan0 + (size_t)y * bd.Stride;
						BYTE* d = rgb + (size_t)y * w * 3;
					for (UINT x = 0; x < w; x++) {
						d[0] = s[2]; d[1] = s[1]; d[2] = s[0];
						s += 3; d += 3;
					}
					}
					outBuf = rgb; outW = (int)w; outH = (int)h;
					ok = true;
				}
				bmp->UnlockBits(&bd);
			}
		}
		delete bmp;
	}
	Gdiplus::GdiplusShutdown(token);
	return ok;
}

static bool VPublishReplacementFrame(BYTE* rgbData, BYTE* dibData, int width, int height, int dibStride)
{
	// 所有权一并移交 FrameStore：失败路径由它负责释放，调用点不必再写两个 delete 分支
	// （原来是"自己判参数、自己 delete、自己加锁、自己处理 pending"，四件事混在一处）。
	const bool published = g_frames.Publish(rgbData, dibData, width, height, dibStride);
	if (published) {
		// 不论来源（静态替换图 / 视频帧），发布成功就把"整屏算脏"续上，宿主才会去抓这一帧。
		// 原来只有视频解码那条路续期，静态图在"打开看"进行中加载时等不到 reopened，
		// 图就一直贴不上去。
		const LONG until = static_cast<LONG>(GetTickCount()) + kFullRefreshHoldMs;
		for (int i = 0; i < 2; ++i) InterlockedExchange(&g_DispDXGIFullRefreshUntil[i], until);
	}
	return published;
}

void VUnloadReplacementImage()
{
	g_frames.Clear();
	g_publishedImagePath[0] = L'\0';
}

bool VLoadReplacementImage(LPCWSTR path)
{
	if (!path || path[0] == L'\0') { VUnloadReplacementImage(); return false; }
	if (wcscmp(g_publishedImagePath, path) == 0) {
		VDebugLog(L"VideoModifyImage unchanged path=%s", path);
		return true;
	}
	BYTE* buf = NULL; int w = 0, h = 0;
	if (!GDIPlusDecodeToRGB24(path, buf, w, h)) {
		VDebugLog(L"VideoModifyImage decode failed path=%s", path);
		return false;
	}
	const int dibStride = ReplaceCodec::DibStride(w);
	BYTE* dibBuf = new (std::nothrow) BYTE[(size_t)dibStride * h];
	if (!dibBuf) {
		delete[] buf;
		VDebugLog(L"VideoModifyImage DIB allocation failed path=%s w=%d h=%d", path, w, h);
		return false;
	}
	// 先清零：Rgb24ToDib 只写每行 width*3 字节，行末 padding 留在零上。
	ZeroMemory(dibBuf, (size_t)dibStride * h);
	if (ReplaceCodec::Rgb24ToDib(buf, w, h, dibBuf, dibStride) == 0) {
		delete[] buf; delete[] dibBuf;
		VDebugLog(L"VideoModifyImage DIB conversion rejected path=%s w=%d h=%d stride=%d", path, w, h, dibStride);
		return false;
	}
	if (!VPublishReplacementFrame(buf, dibBuf, w, h, dibStride))
		return false;
	wcscpy_s(g_publishedImagePath, path);
	VDebugLog(L"VideoModifyImage loaded path=%s w=%d h=%d dibStride=%d", path, w, h, dibStride);
	return true;
}

template <typename T> static void VSafeRelease(T*& value) { if (value) { value->Release(); value = NULL; } }

static bool VConvertVideoSample(IMFSample* sample, int width, int height,
	BYTE*& rgbData, BYTE*& dibData, int& dibStride)
{
	rgbData = NULL; dibData = NULL; dibStride = 0;
	if (!sample || width <= 0 || height <= 0 || width > 16384 || height > 16384) return false;
	IMFMediaBuffer* buffer = NULL; IMF2DBuffer* buffer2D = NULL;
	BYTE* scanline0 = NULL; BYTE* flatData = NULL; LONG pitch = 0;
	bool locked2D = false, bufferLocked = false, ok = false;
	DWORD bufferCount = 0;
	HRESULT hr = sample->GetBufferCount(&bufferCount);
	if (SUCCEEDED(hr) && bufferCount == 1) hr = sample->GetBufferByIndex(0, &buffer);
	else if (SUCCEEDED(hr)) hr = sample->ConvertToContiguousBuffer(&buffer);
	if (SUCCEEDED(hr) && buffer) hr = buffer->QueryInterface(IID_PPV_ARGS(&buffer2D));
	if (SUCCEEDED(hr) && buffer2D) { hr = buffer2D->Lock2D(&scanline0, &pitch); locked2D = SUCCEEDED(hr); }
	if (!locked2D && buffer) {
		DWORD maxLength = 0, currentLength = 0; hr = buffer->Lock(&flatData, &maxLength, &currentLength);
		bufferLocked = SUCCEEDED(hr);
		if (SUCCEEDED(hr) && currentLength >= (DWORD)((size_t)width * 4 * height)) { scanline0 = flatData + (size_t)(height - 1) * width * 4; pitch = -(LONG)(width * 4); }
	}
	if (scanline0 && pitch != 0) {
		dibStride = ReplaceCodec::DibStride(width);
		rgbData = new (std::nothrow) BYTE[(size_t)width * 3 * height];
		dibData = new (std::nothrow) BYTE[(size_t)dibStride * height];
		if (rgbData && dibData) {
			ZeroMemory(dibData, (size_t)dibStride * height);
			for (int y = 0; y < height; ++y) {
				const BYTE* src = scanline0 + (ptrdiff_t)(height - 1 - y) * pitch;
				BYTE* rgb = rgbData + (size_t)y * width * 3; BYTE* dib = dibData + (size_t)y * dibStride;
				for (int x = 0; x < width; ++x) { dib[0]=src[0]; dib[1]=src[1]; dib[2]=src[2]; rgb[0]=src[2]; rgb[1]=src[1]; rgb[2]=src[0]; src+=4; rgb+=3; dib+=3; }
			}
			ok = true;
		}
	}
	if (!ok) { delete[] rgbData; delete[] dibData; rgbData=NULL; dibData=NULL; dibStride=0; }
	if (locked2D) buffer2D->Unlock2D(); if (bufferLocked) buffer->Unlock();
	VSafeRelease(buffer2D); VSafeRelease(buffer); return ok;
}

static bool VGetVideoFrameSize(IMFSourceReader* reader, int& width, int& height)
{
	width=0; height=0; IMFMediaType* type=NULL; UINT32 w=0,h=0;
	HRESULT hr=reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,&type);
	if(SUCCEEDED(hr)) hr=MFGetAttributeSize(type,MF_MT_FRAME_SIZE,&w,&h); VSafeRelease(type);
	if(FAILED(hr)||w==0||h==0||w>16384||h>16384) return false; width=(int)w; height=(int)h; return true;
}

static DWORD WINAPI VReplacementVideoThread(LPVOID parameter)
{
	ReplacementVideoContext* context = static_cast<ReplacementVideoContext*>(parameter); if (!context) return ERROR_INVALID_PARAMETER;
	HRESULT coHr=CoInitializeEx(NULL,COINIT_MULTITHREADED), hr=S_OK; bool comInit=SUCCEEDED(coHr), mfInit=false;
	IMFAttributes* attrs=NULL; IMFSourceReader* reader=NULL; IMFMediaType* outType=NULL; int width=0,height=0;
	do {
		if(FAILED(coHr)){hr=coHr;break;} hr=MFStartup(MF_VERSION,MFSTARTUP_FULL); if(FAILED(hr))break; mfInit=true;
		hr=MFCreateAttributes(&attrs,1); if(FAILED(hr))break; attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING,TRUE);
		hr=MFCreateSourceReaderFromURL(context->path.c_str(),attrs,&reader); if(FAILED(hr))break;
		reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS,FALSE); reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM,TRUE);
		hr=MFCreateMediaType(&outType); if(FAILED(hr))break; outType->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video); outType->SetGUID(MF_MT_SUBTYPE,MFVideoFormat_RGB32); outType->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive);
		hr=reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,NULL,outType); if(FAILED(hr)||!VGetVideoFrameSize(reader,width,height)) break;
		// 节流用：上一帧时间戳（100ns 单位）与上一帧贴出去的时刻。
		LONGLONG lastTs=-1; ULONGLONG lastPublishTick=0;
		while(WaitForSingleObject(context->stopEvent,0)==WAIT_TIMEOUT){
			DWORD stream=0,flags=0; LONGLONG ts=0; IMFSample* sample=NULL; hr=reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM,0,&stream,&flags,&ts,&sample); if(FAILED(hr)){VSafeRelease(sample);break;}
			if(flags&MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) VGetVideoFrameSize(reader,width,height);
			if(flags&MF_SOURCE_READERF_ENDOFSTREAM){VSafeRelease(sample); if(!context->loop)break; PROPVARIANT pos; PropVariantInit(&pos); pos.vt=VT_I8; pos.hVal.QuadPart=0; hr=reader->SetCurrentPosition(GUID_NULL,pos); PropVariantClear(&pos); if(FAILED(hr))break; lastTs=-1; lastPublishTick=0; continue;}
			if(sample){
				// 按帧时间戳节流。ReadSample 是同步的，不节流就会把整部片子在一两秒内解完：
				// 每帧整屏 RGB→DIB 转换是几 MB 的逐像素拷贝，一个核直接吃满，宿主的采集
				// 线程反而被饿死 —— 这正是"替换画面卡、动一下鼠标反而流畅"的来源。
				// 间隔超过 200ms 的（定格画面）不节流，免得卸载时白等。
				if(lastTs>=0 && ts>lastTs){ const LONGLONG gapMs=(ts-lastTs)/10000; if(gapMs>0 && gapMs<200){ const ULONGLONG used=GetTickCount64()-lastPublishTick; if(used<(ULONGLONG)gapMs) Sleep((DWORD)((ULONGLONG)gapMs-used)); } }
				BYTE* rgb=NULL; BYTE* dib=NULL; int stride=0;
				if(VConvertVideoSample(sample,width,height,rgb,dib,stride)&&VPublishReplacementFrame(rgb,dib,width,height,stride)) g_VideoFrameActive=true;
				lastTs=ts; lastPublishTick=GetTickCount64();
				VSafeRelease(sample);
			}
		}
	} while(false);
	VSafeRelease(outType); VSafeRelease(reader); VSafeRelease(attrs); if(mfInit)MFShutdown(); if(comInit)CoUninitialize(); g_VideoFrameActive=false; delete context; return SUCCEEDED(hr)?0:(DWORD)hr;
}

void VStopReplacementVideo()
{
	if(!g_VideoCsInit)return; EnterCriticalSection(&g_VideoCs); if(g_VideoThread){if(g_VideoStopEvent)SetEvent(g_VideoStopEvent); WaitForSingleObject(g_VideoThread,INFINITE); CloseHandle(g_VideoThread); g_VideoThread=NULL;} if(g_VideoStopEvent){CloseHandle(g_VideoStopEvent);g_VideoStopEvent=NULL;} g_VideoFrameActive=false; LeaveCriticalSection(&g_VideoCs);
}

bool VStartReplacementVideo(LPCWSTR path,bool loop)
{
	// 视频帧会顶掉 g_frames 里那张图，图路径的「已发布」记号跟着作废 ——
	// 否则从视频切回图片时 VLoadReplacementImage 会以为还是同一张，直接跳过。
	g_publishedImagePath[0] = L'\0';
	VStopReplacementVideo(); if(!path||!*path||!PathFileExistsW(path))return false; if(!g_VideoCsInit){InitializeCriticalSection(&g_VideoCs);g_VideoCsInit=true;}
	ReplacementVideoContext* c=new(std::nothrow)ReplacementVideoContext(); if(!c)return false; c->path=path;c->loop=loop;c->stopEvent=CreateEventW(NULL,TRUE,FALSE,NULL); if(!c->stopEvent){delete c;return false;}
	EnterCriticalSection(&g_VideoCs);g_VideoStopEvent=c->stopEvent;g_VideoThread=CreateThread(NULL,0,VReplacementVideoThread,c,0,NULL); if(!g_VideoThread){CloseHandle(g_VideoStopEvent);g_VideoStopEvent=NULL;delete c;LeaveCriticalSection(&g_VideoCs);return false;} LeaveCriticalSection(&g_VideoCs); return true;
}

// 线程安全读取替换图缓冲(引用计数防止在读期间被释放)
static bool VAcquireImage(BYTE*& data, BYTE*& dibData, int& w, int& h, int& dibStride)
{
	ReplaceState::Frame frame;
	if (!g_frames.Acquire(frame))
		return false;
	data = frame.rgb; dibData = frame.dib;
	w = frame.width; h = frame.height; dibStride = frame.dibStride;
	return true;
}
static void VReleaseImage()
{
	g_frames.Release();
}

// JPEG 预览输入缓冲按 bottom-up 行序解释。将顶向下的替换图按反向源行写入，
// 避免编码后的缩略图上下颠倒；H.264 backing bitmap 使用独立的顶向下 DIB 路径。
// 行序翻转与 RGB→BGR 两件事都由 ReplaceCodec::BlitScaled 的参数表达。
static void OverlayImage(BYTE* dst, int dw, int dh, int dstride, const BYTE* src, int sw, int sh)
{
	ReplaceCodec::BlitParams params;
	params.dstWidth = dw;
	params.dstHeight = dh;
	params.dstStride = dstride;
	params.srcWidth = sw;
	params.srcHeight = sh;
	params.swapRB = true;
	params.flipVertical = true;
	ReplaceCodec::BlitScaled(dst, src, params);
}

// IAT hook:改写当前进程导入表中 LibJPEG20.dll 的 EncodeToJPEGBuffer 条目,指向我们的钩子。
// 绕开 Mhook 对实现体 prologue 的拆解(本机 result=0),且调用方走 IAT 故必命中。
static bool VPatchModuleIATEncode(HMODULE hMod)
{
	if (!hMod) return false;
	PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)hMod;
	if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
	PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)((BYTE*)hMod + dos->e_lfanew);
	if (!nt || nt->Signature != IMAGE_NT_SIGNATURE) return false;
	DWORD impRva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
	if (!impRva) return false;
	PIMAGE_IMPORT_DESCRIPTOR imp = (PIMAGE_IMPORT_DESCRIPTOR)((BYTE*)hMod + impRva);
	for (; imp->Name; ++imp) {
		LPCSTR dllName = (LPCSTR)((BYTE*)hMod + imp->Name);
		if (lstrcmpiA(dllName, "LibJPEG20.dll") != 0) continue;
		PIMAGE_THUNK_DATA oft = (PIMAGE_THUNK_DATA)((BYTE*)hMod + imp->OriginalFirstThunk);
		PIMAGE_THUNK_DATA ft = (PIMAGE_THUNK_DATA)((BYTE*)hMod + imp->FirstThunk);
		if (!oft || !ft) continue;
		for (; oft->u1.AddressOfData && ft->u1.Function; ++oft, ++ft) {
			if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
			PIMAGE_IMPORT_BY_NAME ibn = (PIMAGE_IMPORT_BY_NAME)((BYTE*)hMod + oft->u1.AddressOfData);
			if (lstrcmpiA((LPCSTR)ibn->Name, "EncodeToJPEGBuffer") != 0) continue;
			if (ft->u1.Function == (ULONG_PTR)(void*)hkEncodeToJPEGBuffer) continue; // 已补丁,跳过(防重复记录)
			if (!faEncodeToJPEGBuffer)
				faEncodeToJPEGBuffer = (fnEncodeToJPEGBuffer)(ULONG_PTR)ft->u1.Function; // 保存原始(仅 impl 钩未设置时)
			DWORD oldProt = 0;
			MEMORY_BASIC_INFORMATION mbi;
			VirtualQuery(&ft->u1.Function, &mbi, sizeof(mbi));
			if (VirtualProtect(mbi.BaseAddress, mbi.RegionSize, PAGE_EXECUTE_READWRITE, &oldProt)) {
				ULONG_PTR* slot = &ft->u1.Function;
				ULONG_PTR orig = *slot;
				*slot = (ULONG_PTR)(void*)hkEncodeToJPEGBuffer;
				VirtualProtect(mbi.BaseAddress, mbi.RegionSize, oldProt, &oldProt);
				FlushInstructionCache(GetCurrentProcess(), slot, sizeof(ULONG_PTR));
				JpegIatPatch rec; rec.entry = slot; rec.orig = orig;
				g_JpegIatPatches.push_back(rec);
				g_JpegIATHooked = true;
				VDebugLog(L"JPEG IAT hooked at %p orig=%p", (void*)slot, (void*)orig);
				return true;
			}
			return false;
		}
	}
	return false;
}

// 同上,针对 EncodeToJPEGBufferI422(部分版本"打开看"可能走 I422 编码路径)。
static bool VPatchModuleIATEncodeI422(HMODULE hMod)
{
	if (!hMod) return false;
	PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)hMod;
	if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
	PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)((BYTE*)hMod + dos->e_lfanew);
	if (!nt || nt->Signature != IMAGE_NT_SIGNATURE) return false;
	DWORD impRva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
	if (!impRva) return false;
	PIMAGE_IMPORT_DESCRIPTOR imp = (PIMAGE_IMPORT_DESCRIPTOR)((BYTE*)hMod + impRva);
	for (; imp->Name; ++imp) {
		LPCSTR dllName = (LPCSTR)((BYTE*)hMod + imp->Name);
		if (lstrcmpiA(dllName, "LibJPEG20.dll") != 0) continue;
		PIMAGE_THUNK_DATA oft = (PIMAGE_THUNK_DATA)((BYTE*)hMod + imp->OriginalFirstThunk);
		PIMAGE_THUNK_DATA ft = (PIMAGE_THUNK_DATA)((BYTE*)hMod + imp->FirstThunk);
		if (!oft || !ft) continue;
		for (; oft->u1.AddressOfData && ft->u1.Function; ++oft, ++ft) {
			if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
			PIMAGE_IMPORT_BY_NAME ibn = (PIMAGE_IMPORT_BY_NAME)((BYTE*)hMod + oft->u1.AddressOfData);
			if (lstrcmpiA((LPCSTR)ibn->Name, "EncodeToJPEGBufferI422") != 0) continue;
			if (ft->u1.Function == (ULONG_PTR)(void*)hkEncodeToJPEGBufferI422) continue;
			if (!faEncodeToJPEGBufferI422)
				faEncodeToJPEGBufferI422 = (fnEncodeToJPEGBufferI422)(ULONG_PTR)ft->u1.Function;
			DWORD oldProt = 0;
			MEMORY_BASIC_INFORMATION mbi;
			VirtualQuery(&ft->u1.Function, &mbi, sizeof(mbi));
			if (VirtualProtect(mbi.BaseAddress, mbi.RegionSize, PAGE_EXECUTE_READWRITE, &oldProt)) {
				ULONG_PTR* slot = &ft->u1.Function;
				ULONG_PTR orig = *slot;
				*slot = (ULONG_PTR)(void*)hkEncodeToJPEGBufferI422;
				VirtualProtect(mbi.BaseAddress, mbi.RegionSize, oldProt, &oldProt);
				FlushInstructionCache(GetCurrentProcess(), slot, sizeof(ULONG_PTR));
				JpegIatPatch rec; rec.entry = slot; rec.orig = orig;
				g_JpegI422IatPatches.push_back(rec);
				g_JpegI422Hooked = true;
				VDebugLog(L"JPEG I422 IAT hooked at %p orig=%p", (void*)slot, (void*)orig);
				return true;
			}
			return false;
		}
	}
	return false;
}

// 拦截运行时对 LibJPEG20 编码导出的 GetProcAddress 解析(仅在实现体 inline 钩失败时启用,降低侵入性)。
static FARPROC WINAPI hkGetProcAddress(HMODULE hModule, LPCSTR lpProcName)
{
	HookEngine::DetourScope detourScope;
	FARPROC r = g_pfGetProcAddress(hModule, lpProcName);
	if (r && g_hLibJPEG20 && hModule == g_hLibJPEG20 && lpProcName) {
		if ((ULONG_PTR)lpProcName < 0x10000) {
			USHORT ord = (USHORT)(ULONG_PTR)lpProcName;
			if (ord == 4 && g_JpegImplHooked) return (FARPROC)hkEncodeToJPEGBuffer;
			if (ord == 5 && g_JpegI422ImplHooked) return (FARPROC)hkEncodeToJPEGBufferI422;
		}
		else {
			if (lstrcmpiA(lpProcName, "EncodeToJPEGBuffer") == 0 && g_JpegImplHooked)
				return (FARPROC)hkEncodeToJPEGBuffer;
			if (lstrcmpiA(lpProcName, "EncodeToJPEGBufferI422") == 0 && g_JpegI422ImplHooked)
				return (FARPROC)hkEncodeToJPEGBufferI422;
		}
	}
	return r;
}

static bool VGetDispDXGIOutputSize(int outputIndex, LONG* width, LONG* height);

// 把当前替换帧按**屏幕坐标**缩放填进 DispFilter 的像素缓冲。
//
// 采集端给的是脏矩形（整屏坐标），发送端把各矩形拼回整帧；所以这里按 rc 在屏幕上的
// 位置取替换图对应部分 —— 子矩形逐块填与整屏一次填，拼回去的结果一致。
// 像素按 DispFilter 的约定：4 字节/像素、alpha 不透明，三色为 BGR。
// 缩放用定点步进而不是逐像素除法：1080p 整屏两百万像素，除法版本要十来毫秒。
static bool VFillReplacementRgba(BYTE* dst, const RECT* rc, LONG w, LONG h)
{
	if (!dst || w <= 0 || h <= 0) return false;

	ReplaceState::Frame frame;
	if (!g_frames.Acquire(frame)) return false;

	LONG screenW = 0, screenH = 0;
	const bool haveScreen = VGetDispDXGIOutputSize(0, &screenW, &screenH);
	const LONG left = rc ? rc->left : 0;
	const LONG top  = rc ? rc->top  : 0;
	const size_t rowBytes = (size_t)w * 4;

	// 屏幕外/没有替换帧的部分必须是**不透明黑**：留着上一帧的桌面像素等于漏屏。
	for (LONG y = 0; y < h; ++y)
		ReplaceCodec::ApplyOpaqueBlackRgba((DWORD*)(dst + (size_t)y * rowBytes), (size_t)w);

	bool ok = false;
	if (frame.rgb && frame.width > 0 && frame.height > 0 &&
		haveScreen && screenW > 0 && screenH > 0)
	{
		const int fw = frame.width, fh = frame.height;
		const LONG x0 = left > 0 ? left : 0;
		const LONG x1 = (left + w < screenW) ? (left + w) : screenW;
		const LONG y0 = top > 0 ? top : 0;
		const LONG y1 = (top + h < screenH) ? (top + h) : screenH;

		for (LONG sy = y0; sy < y1; ++sy) {
			int fy = (int)(((long long)sy * fh) / screenH);
			if (fy < 0) fy = 0; else if (fy >= fh) fy = fh - 1;
			const BYTE* srow = frame.rgb + (size_t)fy * (size_t)fw * 3;
			BYTE* drow = dst + (size_t)(sy - top) * rowBytes + (size_t)(x0 - left) * 4;
			int fx = (int)(((long long)x0 * fw) / screenW);
			long long frac = ((long long)x0 * fw) % screenW;
			for (LONG sx = x0; sx < x1; ++sx) {
				while (frac >= screenW) { frac -= screenW; ++fx; }
				if (fx >= 0 && fx < fw) {
					const BYTE* s = srow + (size_t)fx * 3;
					drow[0] = s[2]; drow[1] = s[1]; drow[2] = s[0]; drow[3] = 0xFF;
				}
				drow += 4;
				frac += fw;
			}
		}
		ok = true;
	}

	g_frames.Release();
	return ok;
}

// 把当前替换帧铺满一块完整的 BGRA8 缓冲（DXGI 的 duplication 纹理 / staging）。
//
// 与上面 VFillReplacementRgba 的差别只在基准：那个按「脏矩形在屏幕上的位置」
// 取子块，基准是主屏；这个是「整块输出」，基准就是这块缓冲本身 —— 多显示器下
// 每块屏各铺一遍完整的替换图，不会出现副屏被主屏宽度裁成黑边。
//
// stride 单独传：D3D11 staging 的 RowPitch 会按 256 字节对齐，不等于 width*4。
//
// 两条来源按优先级取：视频帧（g_frames）→ 外部替换画面（g_surface 的 HDC）。
// 后者是「自定义图片」那条路，画面本来就是个 DC，DXGI 拿不到像素，只能过一遍
// GDI：StretchBlt 进一块缓存的 32bpp 顶向下 DIB，再拷进行级对齐的目标缓冲。
// 都取不到就返回 false，由调用方刷不透明黑 —— 宁可黑屏也不能漏出真实桌面。
namespace {

CRITICAL_SECTION g_surfCs = {};
volatile LONG g_surfCsInit = 0;
HDC     g_surfDc = nullptr;
HBITMAP g_surfBmp = nullptr;
HBITMAP g_surfOldBmp = nullptr;
BYTE*   g_surfBits = nullptr;
LONG    g_surfW = 0;
LONG    g_surfH = 0;

// 调用方必须持 g_surfCs。
bool VEnsureSurfaceCacheLocked(LONG w, LONG h)
{
	if (g_surfDc && g_surfW == w && g_surfH == h) return true;

	// 先把它换下来再删：被 DC 选中的位图 DeleteObject 会失败，那块 DIB 就漏了。
	if (g_surfDc && g_surfOldBmp) { SelectObject(g_surfDc, g_surfOldBmp); g_surfOldBmp = nullptr; }
	if (g_surfBmp) { DeleteObject(g_surfBmp); g_surfBmp = nullptr; }
	if (g_surfDc) { DeleteDC(g_surfDc); g_surfDc = nullptr; }
	g_surfBits = nullptr;
	g_surfW = 0;
	g_surfH = 0;

	BITMAPINFO bmi = {};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = w;
	bmi.bmiHeader.biHeight = -h;      // 顶向下，行序与 DUPLICATION 纹理一致
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	HDC dc = CreateCompatibleDC(nullptr);
	if (!dc) return false;
	BYTE* bits = nullptr;
	HBITMAP bmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
	if (!bmp || !bits) {
		if (bmp) DeleteObject(bmp);
		DeleteDC(dc);
		return false;
	}
	g_surfOldBmp = (HBITMAP)SelectObject(dc, bmp);
	g_surfDc = dc;
	g_surfBmp = bmp;
	g_surfBits = bits;
	g_surfW = w;
	g_surfH = h;
	return true;
}

bool VFillFromSurfaceLocked(BYTE* dst, LONG stride, LONG w, LONG h)
{
	bool hasSurface = false;
	HDC src = g_surface.Borrow(w, h, true, &hasSurface);
	if (!src) return false;

	bool ok = false;
	if (VEnsureSurfaceCacheLocked(w, h)) {
		const int srcW = g_surface.Width();
		const int srcH = g_surface.Height();
		SetStretchBltMode(g_surfDc, HALFTONE);
		SetBrushOrgEx(g_surfDc, 0, 0, nullptr);
		if (srcW > 0 && srcH > 0 &&
			StretchBlt(g_surfDc, 0, 0, w, h, src, 0, 0, srcW, srcH, SRCCOPY)) {
			for (LONG y = 0; y < h; ++y)
				memcpy(dst + (size_t)y * (size_t)stride,
				       g_surfBits + (size_t)y * (size_t)w * 4,
				       (size_t)w * 4);
			ok = true;
		}
	}
	g_surface.Return();
	return ok;
}

} // namespace

bool VFillReplacementBgraOutput(BYTE* dst, LONG stride, LONG w, LONG h)
{
	if (!dst || w <= 0 || h <= 0 || stride < w * 4) return false;

	ReplaceState::Frame frame;
	if (g_frames.Acquire(frame)) {
		if (!frame.rgb || frame.width <= 0 || frame.height <= 0) {
			g_frames.Release();
		}
		else {
			const int fw = frame.width;
			const int fh = frame.height;
			for (LONG y = 0; y < h; ++y) {
				int fy = (int)(((long long)y * fh) / h);
				if (fy < 0) fy = 0; else if (fy >= fh) fy = fh - 1;
				const BYTE* srow = frame.rgb + (size_t)fy * (size_t)fw * 3;
				BYTE* drow = dst + (size_t)y * (size_t)stride;

				// 定点步进：x 方向每列推进 fw/w 个源像素，避免逐像素除法。
				int fx = 0;
				long long frac = 0;
				for (LONG x = 0; x < w; ++x) {
					if (fx >= fw) fx = fw - 1;
					const BYTE* s = srow + (size_t)fx * 3;
					drow[0] = s[2];   // B
					drow[1] = s[1];   // G
					drow[2] = s[0];   // R
					drow[3] = 0xFF;
					drow += 4;
					frac += fw;
					while (frac >= w) { frac -= w; ++fx; }
				}
			}
			g_frames.Release();
			return true;
		}
	}

	// 没有视频帧：试静态替换图。缓存与 GDI 调用串行化，DXGI 采集线程与
	// 宿主其它线程同时进来时不至于把同一块 DIB 画成两半。
	if (!g_surfCsInit) {
		if (InterlockedCompareExchange(&g_surfCsInit, 1, 0) == 0)
			InitializeCriticalSection(&g_surfCs);
	}
	EnterCriticalSection(&g_surfCs);
	const bool ok = VFillFromSurfaceLocked(dst, stride, w, h);
	LeaveCriticalSection(&g_surfCs);
	return ok;
}

// DispFilter.dll ordinal 1 导出:DispDXGIBitBlt(RECT* pRect, BYTE* lpbyBits)
// 钩子:原始函数把屏幕 RGBA 填入 lpbyBits 后,把整块清零(RGBA,尺寸=(right-left)*(bottom-top)*4)。
static BOOL __cdecl hkDispDXGIBitBlt(void* pRect, BYTE* lpbyBits)
{
	HookEngine::DetourScope detourScope;   // 卸载时等这个计数归零才释放 trampoline
	BOOL r = g_origDispDXGIBitBlt(pRect, lpbyBits);
	// 诊断:记录 ordinal 1 是否真的被调用、RECT 维度与返回,确认桌面背景是否走这条路。
	static volatile LONG s_cnt = 0;
	LONG n = InterlockedIncrement(&s_cnt);
	if (n <= 40 || (n % 2000 == 0)) {
		RECT* rc = (RECT*)pRect;
		LONG w = (rc && pRect) ? rc->right - rc->left : -1;
		LONG h = (rc && pRect) ? rc->bottom - rc->top : -1;
		VDebugLog(L"DispDXGIBitBlt enter r=%d w=%d h=%d lpbyBits=%p", (int)r, w, h, lpbyBits);
	}
	if (r && lpbyBits && pRect) {
		RECT* rc = (RECT*)pRect;
		LONG w = rc->right - rc->left;
		LONG h = rc->bottom - rc->top;
		if (w > 0 && h > 0 && w < 8192 && h < 8192) {
			// 有替换帧就直接把替换帧画进这块缓冲。DXGI 这条路上发送端是直接从
			// 这里编码的；原来只刷黑、指望后面的 JPEG 编码钩再贴图，一旦编码钩
			// 没装上（LibJPEG20 没加载 / 换了编码器）就只剩黑屏。
			// 没有替换帧时仍然刷不透明黑 —— 留下真实桌面像素等于漏屏。
			const bool painted = VFillReplacementRgba(lpbyBits, rc, w, h);
			if (!painted)
				ReplaceCodec::ApplyOpaqueBlackRgba((DWORD*)lpbyBits, static_cast<size_t>(w) * static_cast<size_t>(h));
			if (n <= 40 || (n % 2000) == 0)
				VDebugLog(L"DispDXGIBitBlt buffer filled mode=%s w=%d h=%d rect=%ld,%ld",
				          painted ? L"image" : L"black", w, h, rc->left, rc->top);
		}
	}
	return r;
}

static bool VGetDispDXGIOutputSize(int outputIndex, LONG* width, LONG* height)
{
	if (!width || !height) return false;
	*width = 0;
	*height = 0;

	// libTDDesk2::sub_1000FF30 uses the physical desktop resolution from the
	// screen DC. Match that first so the forced dirty rect covers its backing DIB.
	HDC screen = GetDC(NULL);
	if (screen) {
		*width = GetDeviceCaps(screen, DESKTOPHORZRES);
		*height = GetDeviceCaps(screen, DESKTOPVERTRES);
		ReleaseDC(NULL, screen);
		if (*width > 0 && *height > 0) return true;
	}

	int activeOutput = 0;
	for (DWORD deviceIndex = 0;; ++deviceIndex) {
		DISPLAY_DEVICEW display;
		ZeroMemory(&display, sizeof(display));
		display.cb = sizeof(display);
		if (!EnumDisplayDevicesW(NULL, deviceIndex, &display, 0)) break;
		if (!(display.StateFlags & DISPLAY_DEVICE_ACTIVE)) continue;
		if (activeOutput++ != outputIndex) continue;

		DEVMODEW mode;
		ZeroMemory(&mode, sizeof(mode));
		mode.dmSize = sizeof(mode);
		if (EnumDisplaySettingsW(display.DeviceName, ENUM_CURRENT_SETTINGS, &mode)) {
			*width = (LONG)mode.dmPelsWidth;
			*height = (LONG)mode.dmPelsHeight;
			if (*width > 0 && *height > 0) return true;
		}
		break;
	}

	DEVMODEW primaryMode;
	ZeroMemory(&primaryMode, sizeof(primaryMode));
	primaryMode.dmSize = sizeof(primaryMode);
	if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &primaryMode)) {
		*width = (LONG)primaryMode.dmPelsWidth;
		*height = (LONG)primaryMode.dmPelsHeight;
		if (*width > 0 && *height > 0) return true;
	}

	*width = GetSystemMetrics(SM_CXSCREEN);
	*height = GetSystemMetrics(SM_CYSCREEN);
	return *width > 0 && *height > 0;
}

static DWORD VFillDispDXGIFullRefresh(DispDXGIScreenUpdate* update, LONG width, LONG height)
{
	if (!update || width <= 0 || height <= 0) return 0;
	SetRect(&update->rects[0], 0, 0, width, height);
	update->count = 1;
	return 1;
}

// 教师端使用增量帧。三种情况要把整屏列为脏区：
//   · 首次打开 / 捕获停顿 1.5 秒后重开（否则教师端会沿用缓存的旧桌面）；
//   · 替换视频正在播（不然只更新真实桌面变化的那几小块，替换画面看着像卡住）。
// 注意这里是**每次都判**、不清标志：一帧之内宿主会问好几次，谁能读到就算谁的。
static BOOL __cdecl hkDispDXGIGetScreenUpdate(int outputIndex, DispDXGIScreenUpdate* update)
{
	HookEngine::DetourScope detourScope;

	// 替换视频在播：宿主正卡在"等新帧"上，屏幕不动就按超时（约 100ms）才回来一次，
	// 替换画面因此只有 10fps。这里改由我们给节拍 —— 等够目标间隔就直接返回整屏脏区，
	// 宿主立刻抓帧、我们贴替换帧。原始实现本来就阻塞 100ms，换成 33ms 的等待，
	// 调用线程只会更快返回，不会更卡。视频一停 g_VideoFrameActive 归 false，自动退出。
	if (g_VideoFrameActive && !g_Unloading && update && outputIndex >= 0 && outputIndex < 2) {
		const DWORD now = GetTickCount();
		const DWORD last = (DWORD)InterlockedCompareExchange(&g_DispDXGIDriveTick[outputIndex], 0, 0);
		const DWORD elapsed = now - last;
		if (last && elapsed < (DWORD)kDriveFrameIntervalMs)
			Sleep((DWORD)kDriveFrameIntervalMs - elapsed);

		LONG width = 0, height = 0;
		if (VGetDispDXGIOutputSize(outputIndex, &width, &height) &&
			VFillDispDXGIFullRefresh(update, width, height) > 0) {
			const LONG tick = (LONG)GetTickCount();
			InterlockedExchange(&g_DispDXGIDriveTick[outputIndex], tick);
			InterlockedExchange(&g_DispDXGILastUpdateTick[outputIndex], tick);
			static volatile LONG s_driveLog = 0;
			if ((InterlockedIncrement(&s_driveLog) % 3000) == 0)
				VDebugLog(L"DispDXGI drive tick #%ld index=%d width=%d height=%d intervalMs=%ld",
				          s_driveLog, outputIndex, width, height, kDriveFrameIntervalMs);
			return TRUE;
		}
		// 尺寸取不到就退回原始实现：给宿主一个"没有脏区"的空回答比给错的强。
	}

	BOOL r = g_origDispDXGIGetScreenUpdate(outputIndex, update);
	static volatile LONG s_cnt = 0;
	LONG n = InterlockedIncrement(&s_cnt);
	if (n <= 10 || (n % 2000 == 0))
		VDebugLog(L"DispDXGIGetScreenUpdate enter #%d r=%d index=%d update=%p count=%u",
		          (int)n, (int)r, outputIndex, update, update ? update->count : 0);

	if (r && update && outputIndex >= 0 && outputIndex < 2) {
		const DWORD now = GetTickCount();
		const LONG previous = InterlockedExchange(&g_DispDXGILastUpdateTick[outputIndex], (LONG)now);
		const bool reopened = previous == 0 || (DWORD)(now - (DWORD)previous) > 1500;
		// 到期时刻在将来 ⇒ 还有替换帧在播。GetTickCount 约 49.7 天回绕，
		// 有符号差值在 ±24.8 天内都算得对，这里最长也就 400ms。
		const LONG until = InterlockedCompareExchange(&g_DispDXGIFullRefreshUntil[outputIndex], 0, 0);
		const bool playing = static_cast<LONG>(now - until) < 0;

		if (reopened || playing) {
			LONG width = 0, height = 0;
			if (VGetDispDXGIOutputSize(outputIndex, &width, &height)) {
				const DWORD rectCount = VFillDispDXGIFullRefresh(update, width, height);
				// 播放期间每次都会走到这里，按千分之一抽样记一句，免得日志被刷满。
				static volatile LONG s_playLog = 0;
				if (reopened || (InterlockedIncrement(&s_playLog) % 1000) == 0)
					VDebugLog(L"DispDXGI full refresh injected index=%d width=%d height=%d rects=%u playing=%d",
					          outputIndex, width, height, rectCount, playing ? 1 : 0);
			}
			else if (reopened) {
				VDebugLog(L"DispDXGI full refresh deferred: output size unavailable index=%d", outputIndex);
			}
		}
	}
	return r;
}

// 安装 DXGI 屏幕捕获钩(覆盖"打开看"实时画面)。
// DispFilter.dll 仅按序号导出,故用 GetProcAddress(hDisp, MAKEINTRESOURCE(1)) 取原始地址再 Mhook。
// 仅当 DispFilter.dll 已加载时才尝试——DispFilter 由 libTDDesk2 在"打开看"开始时
// 动态 LoadLibraryW,故必须在它加载后(甚至加载瞬间)才装得上。幂等:已装则直接返回。
static void VEnsureDispDXGIHook()
{
	if (g_Unloading || (g_DispDXGIHooked && g_DispDXGIGetScreenUpdateHooked)) return;
	if (InterlockedCompareExchange(&g_DispDXGIInstallLock, 1, 0) != 0)
		return;

	HMODULE hDisp = GetModuleHandleW(L"DispFilter.dll");
	if (!hDisp) {
		VDebugLog(L"DispDXGI hook: DispFilter.dll not loaded yet, retry later");
		InterlockedExchange(&g_DispDXGIInstallLock, 0);
		return;
	}
	if (!g_DispDXGIHooked) {
		if (g_origDispDXGIBitBlt == NULL)
			g_origDispDXGIBitBlt = (fnDispDXGIBitBlt)GetProcAddress(hDisp, (LPCSTR)MAKEINTRESOURCE(1));
		if (!g_origDispDXGIBitBlt) {
			VDebugLog(L"DispDXGI hook: ordinal 1 export missing");
			InterlockedExchange(&g_DispDXGIInstallLock, 0);
			return;
		}
		if (VSetHookLogged(L"DispDXGIBitBlt", (PVOID*)&g_origDispDXGIBitBlt, (PVOID)hkDispDXGIBitBlt)) {
			g_DispDXGIHooked = true;
			VDebugLog(L"DispDXGI screen-capture hook installed (open-to-view blacked)");
		}
	}

	if (!g_DispDXGIGetScreenUpdateHooked) {
		if (g_origDispDXGIGetScreenUpdate == NULL)
			g_origDispDXGIGetScreenUpdate = (fnDispDXGIGetScreenUpdate)GetProcAddress(hDisp, (LPCSTR)MAKEINTRESOURCE(4));
		if (g_origDispDXGIGetScreenUpdate &&
			VSetHookLogged(L"DispDXGIGetScreenUpdate", (PVOID*)&g_origDispDXGIGetScreenUpdate, (PVOID)hkDispDXGIGetScreenUpdate)) {
			g_DispDXGIGetScreenUpdateHooked = true;
			VDebugLog(L"DispDXGI GetScreenUpdate hook installed (full-refresh dirty rects)");
		}
	}

	InterlockedExchange(&g_DispDXGIInstallLock, 0);
}

// ---- LoadLibrary 钩:捕获 DispFilter.dll 加载瞬间,立即装入 DispDXGI 钩 ----
static bool VIsDispFilterName(LPCWSTR name)
{
	if (!name) return false;
	for (const wchar_t* p = name; *p; ++p) {
		if ((*p == L'D' || *p == L'd') && _wcsnicmp(p, L"DispFilter", 10) == 0)
			return true;
	}
	return false;
}

// 在 loader-lock 之外安装钩(避免 Mhook 在 LoadLibrary 内死锁):由 LoadLibrary 钩起一次性线程。
static DWORD WINAPI VDispDXGIInstallNowThread(LPVOID)
{
	VWorkerScope workerGuard;
	VEnsureDispDXGIHook();
	return 0;
}

static HMODULE WINAPI hkLoadLibraryW(LPCWSTR lpLibFileName)
{
	HookEngine::DetourScope detourScope;
	HMODULE h = g_pfLoadLibraryW(lpLibFileName);
	if (h && !g_Unloading && !(g_DispDXGIHooked && g_DispDXGIGetScreenUpdateHooked) && VIsDispFilterName(lpLibFileName)) {
		HANDLE ht = CreateThread(NULL, 0, VDispDXGIInstallNowThread, NULL, 0, NULL);
		if (ht) CloseHandle(ht);
	}
	return h;
}

static HMODULE WINAPI hkLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
{
	HookEngine::DetourScope detourScope;
	HMODULE h = g_pfLoadLibraryExW(lpLibFileName, hFile, dwFlags);
	if (h && !g_Unloading && !(g_DispDXGIHooked && g_DispDXGIGetScreenUpdateHooked) && VIsDispFilterName(lpLibFileName)) {
		HANDLE ht = CreateThread(NULL, 0, VDispDXGIInstallNowThread, NULL, 0, NULL);
		if (ht) CloseHandle(ht);
	}
	return h;
}

// ---- 无限重试:覆盖"打开看"在任意时刻(甚至数小时后)才开始、DispFilter 才加载的场景 ----
static DWORD WINAPI VDispDXGIHookRetryThread(LPVOID)
{
	VWorkerScope workerGuard;
	for (int i = 0; i < 18000 && !g_Unloading &&
		!(g_DispDXGIHooked && g_DispDXGIGetScreenUpdateHooked); ++i) {   // 约 10 小时,每 2 秒一轮
		VEnsureDispDXGIHook();
		Sleep(2000);
	}
	if (g_DispDXGIHooked && g_DispDXGIGetScreenUpdateHooked)
		VDebugLog(L"DispDXGI hook retry finished (installed)");
	else if (g_Unloading)
		VDebugLog(L"DispDXGI hook retry stopped (unloading)");
	else
		VDebugLog(L"DispDXGI hook retry exhausted (DispFilter never loaded)");
	return 0;
}

void VStartDispDXGIHookRetryThread()
{
	if (InterlockedCompareExchange(&g_DispDXGIRetryStarted, 1, 0) != 0)
		return;
	HANDLE h = CreateThread(NULL, 0, VDispDXGIHookRetryThread, NULL, 0, NULL);
	if (h)
		CloseHandle(h);
	else
		InterlockedExchange(&g_DispDXGIRetryStarted, 0);
}

void VEnsureJPEGHook()
{
	// DispcapHelper 进程:DXGI 屏幕捕获钩("打开看"实时画面)。
	// 必须放在 LibJPEG20 早退之前——DispcapHelper 可能根本不加载 LibJPEG20。
	if (!(g_DispDXGIHooked && g_DispDXGIGetScreenUpdateHooked))
		VEnsureDispDXGIHook();

	// 解析 LibJPEG20(可能晚加载,故每次调用都尝试)
	if (!g_hLibJPEG20) {
		g_hLibJPEG20 = GetModuleHandleW(L"LibJPEG20.dll");
		if (!g_hLibJPEG20)
			g_hLibJPEG20 = LoadLibraryW(L"LibJPEG20.dll");
	}
	if (!g_hLibJPEG20) {
		VDebugLog(L"JPEG hook: LibJPEG20 not loaded yet, retry later");
		return;
	}

	// 解析原始导出地址
	if (!faEncodeToJPEGBuffer)
		faEncodeToJPEGBuffer = (fnEncodeToJPEGBuffer)GetProcAddress(g_hLibJPEG20, "EncodeToJPEGBuffer");
	if (!faEncodeToJPEGBufferI422)
		faEncodeToJPEGBufferI422 = (fnEncodeToJPEGBufferI422)GetProcAddress(g_hLibJPEG20, "EncodeToJPEGBufferI422");

	if (faEncodeToJPEGBuffer && !g_JpegImplHooked) {
		if (VSetHookLogged(L"EncodeToJPEGBuffer", (PVOID*)&faEncodeToJPEGBuffer, (PVOID)hkEncodeToJPEGBuffer))
			g_JpegImplHooked = true;
	}
	if (faEncodeToJPEGBufferI422 && !g_JpegI422ImplHooked) {
		if (VSetHookLogged(L"EncodeToJPEGBufferI422", (PVOID*)&faEncodeToJPEGBufferI422, (PVOID)hkEncodeToJPEGBufferI422))
			g_JpegI422ImplHooked = true;
	}

	// 这一段枚举本进程所有模块、逐个改它们的 IAT。单个模块的补丁是幂等的
	// （VPatchModuleIATEncode 内有"已补丁则跳过"判断），但**枚举本身**必须只做一次：
	// Module32Next 给的是快照，若枚举期间某个模块被卸载（极域进程会反复加载/卸载
	// LibDeskMonitor、DispFilter 等），就会对已释放的内存做 VirtualQuery/VirtualProtect
	// —— 直接崩掉目标进程。加载时跑一次就够，之后靠 GetProcAddress 钩兜住新加载的模块。
	if (!g_JpegIATHooked && !g_JpegI422Hooked) {
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
		if (snap != INVALID_HANDLE_VALUE) {
			MODULEENTRY32 me; me.dwSize = sizeof(me);
			if (Module32First(snap, &me)) {
				do {
					VPatchModuleIATEncode(me.hModule);
					VPatchModuleIATEncodeI422(me.hModule);
				} while (Module32Next(snap, &me));
			}
			CloseHandle(snap);
		}
	}
	if (!g_JpegImplHooked && !g_JpegGpaHooked) {
		HMODULE hK = GetModuleHandleW(L"kernel32.dll");
		if (hK) {
			FARPROC gpa = GetProcAddress(hK, "GetProcAddress");
			if (gpa && g_pfGetProcAddress == NULL) {
				g_pfGetProcAddress = (FARPROC(WINAPI*)(HMODULE, LPCSTR))gpa;
				if (VSetHookLogged(L"GetProcAddress", (PVOID*)&g_pfGetProcAddress, (PVOID)hkGetProcAddress))
					g_JpegGpaHooked = true;
			}
		}
	}

	bool ok = g_JpegImplHooked || g_JpegIATHooked || g_JpegI422ImplHooked || g_JpegI422Hooked || g_JpegGpaHooked;
	if (ok && !hk28) {
		hk28 = 1;
		VDebugLog(L"JPEG hook installed impl=%d iat=%d i422impl=%d i422iat=%d gpa=%d",
			g_JpegImplHooked, g_JpegIATHooked, g_JpegI422ImplHooked, g_JpegI422Hooked, g_JpegGpaHooked);
		InterlockedExchange(&jpegHookLogPending, 1);
	}
	VReportJPEGHookStatus();
}

static DWORD WINAPI VJpegHookRetryThread(LPVOID)
{
	VWorkerScope workerGuard;
	for (int i = 0; i < 120 && !g_Unloading; ++i) {            // 最多约 60 秒等待 LibJPEG20 加载
		VEnsureJPEGHook();
		if (g_JpegImplHooked || g_JpegIATHooked || g_JpegI422ImplHooked || g_JpegI422Hooked)
			break;
		Sleep(500);
	}
	VDebugLog(L"DispcapHelper JPEG hook retry done impl=%d iat=%d i422impl=%d i422iat=%d",
		g_JpegImplHooked, g_JpegIATHooked, g_JpegI422ImplHooked, g_JpegI422Hooked);
	return 0;
}

void VStartJpegHookRetryThread()
{
	HANDLE h = CreateThread(NULL, 0, VJpegHookRetryThread, NULL, 0, NULL);
	if (h) CloseHandle(h);
}

// 枚举并注入已存在的捕获辅助进程(DispcapHelper)。
// 原因:DispcapHelper 常驻或由极域在 DzjsTrainer 注入 StudentMain 之前创建,或由其他进程创建,
//       HK CreateProcessW 无法捕获,故主动扫描注入——无论该进程何时启动、由谁创建都能覆盖。
// 仅注入名为 DispcapHelper.exe 的进程;并记录 pid 实现幂等(避免重复 LoadLibrary/DllMain)。
static DWORD WINAPI VRemoteInjectThread(LPVOID)
{
	VWorkerScope workerGuard;
	bool firstScan = true;
	for (int i = 0; i < 900 && !g_Unloading; ++i) {            // 最多 30 分钟,每 2 秒一轮
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (snap != INVALID_HANDLE_VALUE) {
			PROCESSENTRY32 pe; pe.dwSize = sizeof(pe);
			DWORD found = 0, injected = 0;
			if (Process32First(snap, &pe)) {
				do {
					if (firstScan) {
						// 诊断:打印疑似捕获进程名,便于确认真实进程名(万一不是 DispcapHelper.exe)
						std::wstring nm = pe.szExeFile;
						if (nm.find(L"disp") != std::wstring::npos || nm.find(L"cap") != std::wstring::npos ||
							nm.find(L"screen") != std::wstring::npos || nm.find(L"mirror") != std::wstring::npos ||
							nm.find(L"myth") != std::wstring::npos)
							VDebugLog(L"capture-helper scan candidate name=%s pid=%lu", pe.szExeFile, pe.th32ProcessID);
					}
					if (_wcsicmp(pe.szExeFile, L"DispcapHelper.exe") == 0) {
						++found;
						if (g_injectedCaptured.find(pe.th32ProcessID) == g_injectedCaptured.end()) {
							HANDLE h = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pe.th32ProcessID);
							if (h) {
								BOOL ok = VInjectHookIntoProcess(h);
								if (ok) { g_injectedCaptured.insert(pe.th32ProcessID); ++injected; }
								else VDebugLog(L"capture-helper scan inject failed pid=%lu", pe.th32ProcessID);
								CloseHandle(h);
							}
							else VDebugLog(L"capture-helper scan open failed pid=%lu error=%lu", pe.th32ProcessID, GetLastError());
						}
					}
				} while (Process32Next(snap, &pe));
			}
			CloseHandle(snap);
			if (firstScan || injected > 0 || found > 0)
				VDebugLog(L"capture-helper scan found=%lu injected=%lu", found, injected);
			firstScan = false;
		}
		Sleep(2000);
	}
	return 0;
}

void VReportJPEGHookStatus()
{
	LONG hookStatus = InterlockedExchange(&jpegHookLogPending, 0);
	if (hookStatus == 1)
		VSendMessageBack(L"vback:JPEG hook installed", hWndMsgCenter);
	else if (hookStatus == -1)
		VSendMessageBack(L"vback:JPEG hook install failed", hWndMsgCenter);
	else if (hookStatus == -2)
		VSendMessageBack(L"vback:EncodeToJPEGBuffer export not found", hWndMsgCenter);

	LONG previewStatus = InterlockedExchange(&frameReplacementLogPending, 0);
	if (previewStatus != 0)
	{
		WCHAR status[128];
		if (previewStatus == 1)
			swprintf_s(status, L"vback:White preview active width=%ld height=%ld stride=%ld", frameReplacementLogWidth, frameReplacementLogHeight, frameReplacementLogStride);
		else if (previewStatus == 2)
			swprintf_s(status, L"vback:Black video replacement active width=%ld height=%ld stride=%ld", frameReplacementLogWidth, frameReplacementLogHeight, frameReplacementLogStride);
		else if (previewStatus == -1)
			swprintf_s(status, L"vback:Frame replacement invalid args width=%ld height=%ld stride=%ld", frameReplacementLogWidth, frameReplacementLogHeight, frameReplacementLogStride);
		else if (previewStatus == 3)
			swprintf_s(status, L"vback:Image overlay active width=%ld height=%ld stride=%ld", frameReplacementLogWidth, frameReplacementLogHeight, frameReplacementLogStride);
		else
			wcscpy_s(status, L"vback:Frame replacement buffer allocation failed");
		VSendMessageBack(status, hWndMsgCenter);
	}
}

// 调试用二分开关：ini 里 [JTSettings] HooksLimit=N 时，全量集只装前 N 个钩子，
// 0 或缺省 = 全部。用来二分定位"是哪个钩子把极域卡死的"。
// 判定点在 VInstallHooks 开头从 ini 读取，见 VLoadHookLimit()。
static int g_hookLimit = 0;
static int g_hookSeq = 0;
bool VHookAllowed()
{
	++g_hookSeq;
	return g_hookLimit <= 0 || g_hookSeq <= g_hookLimit;
}

// 调用跟踪：全量集的钩子逐个记录调用。卡死时日志里**最后一条 HOOK 记录**
// 就是卡住的地方 —— 比二分法快得多。
//
// **默认关闭**：每次钩子调用都写一次日志，在 BitBlt / CreateFileW 这类热路径上
// 开销很大，还会把日志刷到几万行。排查时在 ini 里打开：
//     [JTSettings]
//     HooksTrace=1
static volatile LONG g_hookTraceCount = 0;
void VTraceHook(const wchar_t* name)
{
	// 不管跟踪开没开都记一位：崩溃时这份环形缓冲就是「最后进的是哪个钩子」。
	// 三个赋值 + 一次原子自增，比一次 VDebugLog 便宜几个数量级。
	VHookMark(name);
	if (!g_hookTrace) return;
	LONG n = InterlockedIncrement(&g_hookTraceCount);
	if (n <= 20000)
		VDebugLog(L"HOOK %s #%ld", name, n);
}

// 只记录模式下的动作记录。
//
// 这些调用点全都在热路径上（SetWindowPos / SendInput / DeviceIoControl 每秒可能上百次），
// 而 VDebugLog 每次都要拿自旋锁 + 开文件，无条件写会把被注入的进程拖垮。
// 所以按总量采样：前 500 条全记，之后每 100 条记一条。要看完整序列打开 HooksTrace。
void VRecordHook(const wchar_t* name, const wchar_t* fmt, ...)
{
	static volatile LONG total = 0;
	const LONG n = InterlockedIncrement(&total);
	if (n > 20000) return;
	if (n > 500 && (n % 100) != 0) return;

	WCHAR detail[512] = { 0 };
	if (fmt && fmt[0]) {
		va_list args;
		va_start(args, fmt);
		_vsnwprintf_s(detail, _countof(detail), _TRUNCATE, fmt, args);
		va_end(args);
	}
	VDebugLog(L"RECORD %s %s%s%s", name, detail,
		detail[0] ? L" " : L"", L"(未拦截)");
}

// 真正挡下来的记录。与 VRecordHook 的差别只在措辞：那个是「看到了但没管」。
void VRecordBlock(const wchar_t* name, const wchar_t* fmt, ...)
{
	static volatile LONG total = 0;
	const LONG n = InterlockedIncrement(&total);
	if (n > 20000) return;
	if (n > 500 && (n % 100) != 0) return;

	WCHAR detail[512] = { 0 };
	if (fmt && fmt[0]) {
		va_list args;
		va_start(args, fmt);
		_vsnwprintf_s(detail, _countof(detail), _TRUNCATE, fmt, args);
		va_end(args);
	}
	VDebugLog(L"BLOCK %s %s", name, detail);
}

bool VVideoReplacementEnabled()
{
	return g_VideoProps.m_EnableModifyVideoStream;
}

void VInstallHooks(VirusMode mode) {
	VDebugLog(L"VInstallHooks begin mode=%d", mode);

	// 通用 DXGI 接管：不认产品、不认模块名，只认 IDXGIOutputDuplication 接口本身。
	// 与下面极域那条 DispFilter 钩并存 —— 极域走自己的序号导出，其余产品走接口。
	// 排查开关 SkipDisplayHooks=1 时也一并跳过，保持"整个显示域一条都不装"的语义。
	if (!g_skipDisplayHooks)
		VDxgiCaptureStart();

	// 批量安装作用域：本函数有多个提前 return（最小帧替换模式等），
	// 由 RAII 保证每条路径都在返回前一次性启用本批钩子 ——
	// 不会出现"装到一半已经生效"的半套状态。
	HookEngine::ScopedBatch hookBatch;

	// 调试用二分开关：[JTSettings] HooksLimit=N 时全量集只装前 N 个钩子（0/缺省 = 全部）。
	// 每装一个钩子 VHookAllowed() 自增一次，超限的直接跳过（hkN 保持 0 = 未装）。
	{
		WCHAR w[32] = {};
		GetPrivateProfileStringW(L"JTSettings", L"HooksLimit", L"", w, 32, mainIniPath);
		g_hookLimit = w[0] ? _wtoi(w) : 0;
		// 钩子调用跟踪，默认关；见 VTraceHook 上方说明。
		GetPrivateProfileStringW(L"JTSettings", L"HooksTrace", L"", w, 32, mainIniPath);
		g_hookTrace = w[0] == L'1' || w[0] == L'T' || w[0] == L't';
		if (g_hookTrace) VDebugLog(L"VInstallHooks HooksTrace=1 (钩子调用跟踪已打开)");
		if (g_hookLimit > 0)
			VDebugLog(L"VInstallHooks HooksLimit=%d -> 全量集只装前 %d 个钩子", g_hookLimit, g_hookLimit);
	}

	//HookEngine::Install（原 Mhook_SetHook）
	HMODULE hUser32 = GetModuleHandle(L"user32.dll");
	HMODULE hKernel32 = GetModuleHandle(L"kernel32.dll");
	HMODULE hShell32 = GetModuleHandle(L"shell32.dll");
	HMODULE hDwmApi = GetModuleHandle(L"dwmapi.dll");
	HMODULE hGdi32 = GetModuleHandle(L"gdi32.dll");
	HMODULE hLibAVCodec52 = GetModuleHandle(L"LibAVCodec52.dll");
	HMODULE hFltLib = GetModuleHandle(L"FltLib.dll");
	VDebugLog(L"modules user32=%p kernel32=%p gdi32=%p dwmapi=%p fltlib=%p", hUser32, hKernel32, hGdi32, hDwmApi, hFltLib);


	raSetWindowPos = (fnSetWindowPos)GetProcAddress(hUser32, "SetWindowPos");
	raMoveWindow = (fnMoveWindow)GetProcAddress(hUser32, "MoveWindow");
	raSetForegroundWindow = (fnSetForegroundWindow)GetProcAddress(hUser32, "SetForegroundWindow");
	faSetWindowsHookExA = (fnSetWindowsHookExA)GetProcAddress(hUser32, "SetWindowsHookExA");
	faDeferWindowPos = (fnDeferWindowPos)GetProcAddress(hUser32, "DeferWindowPos");
	faBringWindowToTop = (fnBringWindowToTop)GetProcAddress(hUser32, "BringWindowToTop");
	faSendInput = (fnSendInput)GetProcAddress(hUser32, "SendInput");
	faChangeDisplaySettingsW = (fnChangeDisplaySettingsW)GetProcAddress(hUser32, "ChangeDisplaySettingsW");
	famouse_event = (fnmouse_event)GetProcAddress(hUser32, "mouse_event");
	faSetWindowLongA = (fnSetWindowLongA)GetProcAddress(hUser32, "SetWindowLongA");
	faSetWindowLongW = (fnSetWindowLongW)GetProcAddress(hUser32, "SetWindowLongW");
	// 32 位 user32 没有这个导出（SetWindowLongPtrW 只是宏），取不到就保持 NULL，
	// 注册表里那条用 InstallIfOriginal，会自动跳过。
	faSetWindowLongPtrW = (fnSetWindowLongPtrW)GetProcAddress(hUser32, "SetWindowLongPtrW");
	faShowWindow = (fnShowWindow)GetProcAddress(hUser32, "ShowWindow");
	faShowWindowAsync = (fnShowWindowAsync)GetProcAddress(hUser32, "ShowWindowAsync");
	faEnableWindow = (fnEnableWindow)GetProcAddress(hUser32, "EnableWindow");
	faSetCapture = (fnSetCapture)GetProcAddress(hUser32, "SetCapture");
	faShowCursor = (fnShowCursor)GetProcAddress(hUser32, "ShowCursor");
	faClipCursor = (fnClipCursor)GetProcAddress(hUser32, "ClipCursor");
	faSetCursorPos = (fnSetCursorPos)GetProcAddress(hUser32, "SetCursorPos");
	faBlockInput = (fnBlockInput)GetProcAddress(hUser32, "BlockInput");
	faSetCursor = (fnSetCursor)GetProcAddress(hUser32, "SetCursor");
	// Win10 起上面这几个都是 win32u 的转发壳。直接调 win32u 的程序（或者
	// Win7 上直接找 user32 的 NtUser* 未文档化导出的）会绕过它们，所以底层
	// 再取一遍；两个模块都没有就算了，上层钩子照常工作。
	{
		HMODULE hWin32u = GetModuleHandle(L"win32u.dll");
		if (!hWin32u) hWin32u = LoadLibraryW(L"win32u.dll");
		if (!hWin32u) hWin32u = hUser32;
		faNtUserShowCursor = (fnNtUserShowCursor)GetProcAddress(hWin32u, "NtUserShowCursor");
		faNtUserClipCursor = (fnNtUserClipCursor)GetProcAddress(hWin32u, "NtUserClipCursor");
		faNtUserSetCursorPos = (fnNtUserSetCursorPos)GetProcAddress(hWin32u, "NtUserSetCursorPos");
		faNtUserBlockInput = (fnNtUserBlockInput)GetProcAddress(hWin32u, "NtUserBlockInput");
		faNtUserSetCursor = (fnNtUserSetCursor)GetProcAddress(hWin32u, "NtUserSetCursor");
		VDebugLog(L"cursor low-level win32u=%p show=%p set=%p clip=%p",
			hWin32u, faNtUserShowCursor, faNtUserSetCursor, faNtUserClipCursor);
	}
	faCallNextHookEx = (fnCallNextHookEx)GetProcAddress(hUser32, "CallNextHookEx");
	faUnhookWindowsHookEx = (fnUnhookWindowsHookEx)GetProcAddress(hUser32, "UnhookWindowsHookEx");
	faGetDesktopWindow = (fnGetDesktopWindow)GetProcAddress(hUser32, "GetDesktopWindow");
	faGetWindowDC = (fnGetWindowDC)GetProcAddress(hUser32, "GetWindowDC");
	faGetForegroundWindow = (fnGetForegroundWindow)GetProcAddress(hUser32, "GetForegroundWindow");
	faEnableMenuItem = (fnEnableMenuItem)GetProcAddress(hUser32, "EnableMenuItem");
	faSetClassLongA = (fnSetClassLongA)GetProcAddress(hUser32, "SetClassLongA");
	faSetClassLongW = (fnSetClassLongW)GetProcAddress(hUser32, "SetClassLongW");

	faPostMessageW = (fnPostMessageW)GetProcAddress(hUser32, "PostMessageW");
	faSendMessageW = (fnSendMessageW)GetProcAddress(hUser32, "SendMessageW");
	faTerminateProcess = (fnTerminateProcess)GetProcAddress(hKernel32, "TerminateProcess");
	faExitProcess = (fnExitProcess)GetProcAddress(hKernel32, "ExitProcess");

	raDeviceIoControl = (fnDeviceIoControl)GetProcAddress(hKernel32, "DeviceIoControl");
	faCreateFileA = (fnCreateFileA)GetProcAddress(hKernel32, "CreateFileA");
	faCreateFileW = (fnCreateFileW)GetProcAddress(hKernel32, "CreateFileW");
	faCreateProcessW = (fnCreateProcessW)GetProcAddress(hKernel32, "CreateProcessW");
	faCreateProcessA = (fnCreateProcessA)GetProcAddress(hKernel32, "CreateProcessA");
	faWinExec = (fnWinExec)GetProcAddress(hKernel32, "WinExec");

	faExitWindowsEx = (fnExitWindowsEx)GetProcAddress(hUser32, "ExitWindowsEx");

	// 关机拦截的其余入口。advapi32 的四个必有；ntdll 的三个按导出情况装
	// （NtShutdownSystem 在部分版本上是空实现，能拿到地址就装，挡不到也无害）。
	HMODULE hAdvApi32 = GetModuleHandleW(L"advapi32.dll");
	if (!hAdvApi32) hAdvApi32 = LoadLibraryW(L"advapi32.dll");
	if (hAdvApi32) {
		faInitiateShutdownW = (fnInitiateShutdownW)GetProcAddress(hAdvApi32, "InitiateShutdownW");
		faInitiateShutdownA = (fnInitiateShutdownA)GetProcAddress(hAdvApi32, "InitiateShutdownA");
		faInitiateSystemShutdownExW = (fnInitiateSystemShutdownExW)GetProcAddress(hAdvApi32, "InitiateSystemShutdownExW");
		faInitiateSystemShutdownExA = (fnInitiateSystemShutdownExA)GetProcAddress(hAdvApi32, "InitiateSystemShutdownExA");
		faInitiateSystemShutdownW = (fnInitiateSystemShutdownW)GetProcAddress(hAdvApi32, "InitiateSystemShutdownW");
		faInitiateSystemShutdownA = (fnInitiateSystemShutdownA)GetProcAddress(hAdvApi32, "InitiateSystemShutdownA");
	}
	HMODULE hNtDll = GetModuleHandleW(L"ntdll.dll");
	if (hNtDll) {
		faNtShutdownSystem = (fnNtShutdownSystem)GetProcAddress(hNtDll, "NtShutdownSystem");
		faNtSetSystemPowerState = (fnNtSetSystemPowerState)GetProcAddress(hNtDll, "NtSetSystemPowerState");
		faNtInitiatePowerAction = (fnNtInitiatePowerAction)GetProcAddress(hNtDll, "NtInitiatePowerAction");
	}
	//faShellExecuteW = (fnShellExecuteW)GetProcAddress(hShell32, "ShellExecuteW");
	//faShellExecuteExW = (fnShellExecuteExW)GetProcAddress(hShell32, "ShellExecuteExW");

	faCreateDCW = (fnCreateDCW)GetProcAddress(hGdi32, "CreateDCW");
	fpBitBlt = (fnBitBlt)GetProcAddress(hGdi32, "BitBlt");

	// 截屏另外三条路 + SetWindowsHookExW（hk42..hk45）。
	// 注意 gdi32 的 BitBlt/StretchBlt 是**转发导出**，真实实现在 gdi32full.dll；
	// GetProcAddress 会自动跟进转发，返回真实地址，MinHook 改的就是它 ——
	// 调用方从哪条路径进来都会命中。
	faPrintWindow = (fnPrintWindow)GetProcAddress(hUser32, "PrintWindow");
	faStretchBlt = (fnStretchBlt)GetProcAddress(hGdi32, "StretchBlt");
	faSetDIBitsToDevice = (fnSetDIBitsToDevice)GetProcAddress(hGdi32, "SetDIBitsToDevice");
	faStretchDIBits = (fnStretchDIBits)GetProcAddress(hGdi32, "StretchDIBits");
	faGetDIBits = (fnGetDIBits)GetProcAddress(hGdi32, "GetDIBits");
	faSetWindowsHookExW = (fnSetWindowsHookExW)GetProcAddress(hUser32, "SetWindowsHookExW");

	if (hDwmApi) faDwmEnableComposition = (fnDwmEnableComposition)GetProcAddress(hDwmApi, "DwmEnableComposition");
	if (hFltLib) faFilterConnectCommunicationPort = (fnFilterConnectCommunicationPort)GetProcAddress(hFltLib, "FilterConnectCommunicationPort");

	//HMODULE hTDDesk2 = GetModuleHandle(L"libtddesk2.dll");
	//if (hTDDesk2) {
	//	faTDDeskCreateInstance = (fnTDDeskCreateInstance)GetProcAddress(hTDDesk2, "TDDeskCreateInstance");
	//}

	if (mode == VirusModeHook) {
		// 极域宿主的「最小帧替换」分支：开替换或禁监看时只装帧替换必需的那几个钩子，
		// 34 项表不装。通用宿主**不能**走这里 —— 那条路只装 JPEG/BitBlt/LibDeskMonitor/
		// DispFilter，全是极域自己的模块，在第三方进程里一个都不存在，替换必然空转。
		if (!g_customHost && (whitePreviewOnly || g_VideoProps.m_EnableModifyVideoStream))
		{
			VDebugLog(L"VInstallHooks minimal frame-replacement mode color=%s",
				whitePreviewOnly ? L"white" : L"black");
			VEnsureJPEGHook();
			if (captureHelperForwarding)
			{
				// !hkNN 守卫不能省：VInstallHooks 现在会被重复调用（运行中切换开关时补装），
				// 重复挂钩会在原函数指针上再套一层，链越套越长，最终栈溢出把目标进程打崩。
				if (faCreateProcessW && !hk22)
					hk22 = VSetHookLogged(L"CreateProcessW(capture-helper)", (PVOID*)&faCreateProcessW, (PVOID)hkCreateProcessW);
				if (faCreateProcessA && !hk30)
					hk30 = VSetHookLogged(L"CreateProcessA(capture-helper)", (PVOID*)&faCreateProcessA, (PVOID)hkCreateProcessA);
			}
		// 屏幕遮挡(禁止教师看屏):仅在 whitePreviewOnly(即 !allowMonitor)时启用假桌面 + DC 拦截。
		// 这些钩子不依赖 BitBlt,不会引起卡死。注意:只开 EnableVideoModify 但允许监看时不应装它们,否则会误挡教师画面。
		if (whitePreviewOnly) {
			if (!hk27) hk27 = VSetHookLogged(L"GetDesktopWindow", (PVOID*)&faGetDesktopWindow, (PVOID)hkGetDesktopWindow);
			if (!hk26) hk26 = VSetHookLogged(L"GetWindowDC", (PVOID*)&faGetWindowDC, (PVOID)hkGetWindowDC);
			if (!hk33) hk33 = VSetHookLogged(L"CreateDCW", (PVOID*)&faCreateDCW, (PVOID)hkCreateDCW);
			if (!hk23 && faDwmEnableComposition) hk23 = VSetHookLogged(L"DwmEnableComposition", (PVOID*)&faDwmEnableComposition, (PVOID)hkDwmEnableComposition);
		}
		// 视频流修改(替换帧):仅在显式启用 EnableVideoModify 时安装 BitBlt 钩子。
		// 已做线程安全加固(临界区 + 引用计数);未提供替换帧时退化为纯透传,不会卡死。
		if (g_VideoProps.m_EnableModifyVideoStream && fpBitBlt && !hk41)
			hk41 = VSetHookLogged(L"BitBlt(video-modify)", (PVOID*)&fpBitBlt, (PVOID)Hook_BitBlt);
	// 视频流"纯黑"模式接线:设捕获尺寸参考(无外部替换画面 → 触发纯黑)。
	// Hook_BitBlt 在捕获辅助进程(DispcapHelper)会对所有 BitBlt 刷黑,
	// 在学生端主进程(StudentMain)仅对与捕获尺寸匹配的 BitBlt 刷黑,以防破坏 UI。
	if (hk41 && g_VideoProps.m_EnableModifyVideoStream && !g_surface.HasSurface()) {
			g_VideoProps.m_Width = GetSystemMetrics(SM_CXSCREEN);
			g_VideoProps.m_Height = GetSystemMetrics(SM_CYSCREEN);
		}
		// 新方案(视频流修改):拦截 LibDeskMonitor 的 GDI 抓屏("打开看"),在捕获进内存位图后刷黑。
		if (g_VideoProps.m_EnableModifyVideoStream)
			VEnsureLibDeskMonitorCaptureHook();
		// 安装 DispFilter.dll 加载检测(LoadLibraryW/ExW 钩)+ 无限重试:DispFilter 由 libTDDesk2
		// 在"打开看"开始时动态加载,必须在其加载瞬间/之后装上 DispDXGIBitBlt 捕获钩,否则漏黑。
		if (g_VideoProps.m_EnableModifyVideoStream) {
			if (!g_pfLoadLibraryW)
				g_pfLoadLibraryW = (fnLoadLibraryW)GetProcAddress(hKernel32, "LoadLibraryW");
			if (g_pfLoadLibraryW && !hkLLW)
				hkLLW = VSetHookLogged(L"LoadLibraryW(dispfilter-detect)", (PVOID*)&g_pfLoadLibraryW, (PVOID)hkLoadLibraryW);
			if (!g_pfLoadLibraryExW)
				g_pfLoadLibraryExW = (fnLoadLibraryExW)GetProcAddress(hKernel32, "LoadLibraryExW");
			if (g_pfLoadLibraryExW && !hkLLX)
				hkLLX = VSetHookLogged(L"LoadLibraryExW(dispfilter-detect)", (PVOID*)&g_pfLoadLibraryExW, (PVOID)hkLoadLibraryExW);
			VEnsureDispDXGIHook();               // 若 DispFilter 此刻已加载,立即装
			VStartDispDXGIHookRetryThread();     // 否则无限重试直到装上
		}
		if (captureHelperForwarding &&
			InterlockedCompareExchange(&g_remoteInjectStarted, 1, 0) == 0) {
			// 同样只能起一次：重复调用会重复枚举并注入捕获辅助进程。
			HANDLE hRI = CreateThread(NULL, 0, VRemoteInjectThread, NULL, 0, NULL);
			if (hRI) CloseHandle(hRI);
			else InterlockedExchange(&g_remoteInjectStarted, 0);
		}
		// 强制窗口化要用的三个摆放钩子。它们和帧替换没有任何关系，但 minimal 分支
		// 原本一个 34 项表的钩子都不装 —— 于是窗口化退化成「巡查每 1.2 秒缩一次」，
		// 而极域本来也是 1.2 秒撑回一次，两边同频，屏幕上一秒闪一下。
		// 只有在这三个 API 被调用的那一刻才知道宿主想把窗口摆成多大，也才能当场
		// 把参数改成窗口尺寸，让它那一次布局从一开始就不成立。
		// 关掉窗口化时钩子里的 windowedMode 为假，走的是原样放行加记录。
		if (forceWindowed) {
			if (raSetWindowPos && !hk1)
				hk1 = VSetHookLogged(L"SetWindowPos(windowed)", (PVOID*)&raSetWindowPos, (PVOID)hkSetWindowPos);
			if (raMoveWindow && !hk2)
				hk2 = VSetHookLogged(L"MoveWindow(windowed)", (PVOID*)&raMoveWindow, (PVOID)hkMoveWindow);
			if (faDeferWindowPos && !hk9)
				hk9 = VSetHookLogged(L"DeferWindowPos(windowed)", (PVOID*)&faDeferWindowPos, (PVOID)hkDeferWindowPos);
		}
		VDebugLog(L"VInstallHooks end mode=minimal hk28=%d hk27=%d hk26=%d hk33=%d hk23=%d hk41=%d windowed=%d hk1=%d hk2=%d hk9=%d",
			hk28, hk27, hk26, hk33, hk23, hk41, forceWindowed, hk1, hk2, hk9);
		return;
		}

		//HMODULE hTDMaster = GetModuleHandle(L"libTDMaster.dll");
		//UnHookLocalInput = (fnUnHookLocalInput)GetProcAddress(hTDMaster, "UnHookLocalInput");
		//if (UnHookLocalInput) UnHookLocalInput();

		VOutPutStatus(L"[D] Install hook in mode VirusModeHook");

		// 下面这一整套钩子没有 !hkNN 守卫。VInstallHooks 现在会被"运行中切换开关"
		// 重复调用（见 VHandleMsg 的 reset / setmonitor / setvideo 分支），
		// 若重复执行会在原函数指针上再套一层，链越套越长最终栈溢出把目标进程打崩。
		// 已经装过就直接返回；hk1 是本套的第一个。
		if (hk1) return;

		// 全量集改由 HookRegistry 的有序表安装：每项带域标签、原始指针、detour
		// 与安装标记，顺序由 seq 固定（HooksLimit=N 的语义不会因分域而变化）。
		// detour 实现分别位于 GuardWindow/GuardProcess/GuardInput，显示域见 GuardDisplay.h。
		HookRegistry::InstallFullSet();

		// 通用宿主：全量集装完之后再补帧替换钩子。
		// BitBlt 不在有序表里（表里 hk41 是 SkipWithLog —— 全量钩会误伤极域自己的 UI 绘制），
		// 而第三方截屏绝大多数就是 GetDC(NULL) + BitBlt，所以这里按需单独装。
		// hk42/43/44（PrintWindow / GetDIBits / StretchBlt）已由全量集装上，它们自己
		// 按 PlanForCapture 决定透传还是替换，开关关着时只写一条 RECORD 日志。
		// minimal 模式连显示域都跳过了，装 BitBlt 会让「minimal 不碰显示」这条承诺失效，
		// 所以只在 full 模式下补。
		//
		// 电子教室宿主在「禁止教师看屏」时也要装 BitBlt：它们的抓屏就是裸 BitBlt，
		// 假桌面只能拦住 GetDesktopWindow / CreateDCW 这两条，GetDC(NULL) 拦不住。
	const bool needFrameHooks = !g_skipFrameHooks && (g_VideoProps.m_EnableModifyVideoStream
		|| (g_eduHost && whitePreviewOnly)
		// 强制窗口化：自绘滚动框的产品（伽卡他卡）要借 BitBlt 把整帧改成缩放贴图。
		|| forceWindowed);
	if (g_customHost && needFrameHooks && !g_customHookMinimal)
		VEnsureFrameReplacementHooks();

		VDebugLog(L"VInstallHooks end mode=hook hk28=%d installed=%d window=%d process=%d input=%d display=%d",
			hk28, HookRegistry::TotalInstalled(), GuardWindow::HookCount(),
			GuardProcess::HookCount(), GuardInput::HookCount(), GuardDisplay::HookCount());
	}
	if (mode == VirusModeMaster) {

		g_hhook = SetWindowsHookExA(WH_CBT, VCBTProc, hInst, GetCurrentThreadId());
		
		VOutPutStatus(L"[D] Install hook in mode VirusModeMaster");

		hk8 = VSetHookLogged(L"SetWindowsHookExA(master)", (PVOID*)&faSetWindowsHookExA, (PVOID)hkSetWindowsHookExA);
		hk19 = VSetHookLogged(L"ExitWindowsEx(master)", (PVOID*)&faExitWindowsEx, (PVOID)hkExitWindowsEx);
		hk22 = VSetHookLogged(L"CreateProcessW(master)", (PVOID*)&faCreateProcessW, (PVOID)hkCreateProcessW);
		VDebugLog(L"VInstallHooks end mode=master");
	}
}

// 运行中切换开关时补装钩子。
//
// 这里刻意**不调用完整的 VInstallHooks**：那个函数除了下面这几个钩子，还会做
// 全进程模块枚举（逐个改 IAT）、起远程注入线程、以及在两个标志都为假时落到整套
// hk1..hk40 —— 这些都不适合在消息处理里反复执行。之前正是因为从消息处理里调用
// 完整 VInstallHooks，让模块枚举跑了第二次，极域进程随即闪退。
//
// 只补"当前标志需要、且尚未安装"的那几个；每处都有 !hkNN 守卫，重复调用安全。
static void VEnsureFrameReplacementHooks()
{
	if (g_Unloading) return;

	// 禁止教师看屏：假桌面 + DC 拦截
	if (whitePreviewOnly) {
		if (!hk27 && faGetDesktopWindow)
			hk27 = VSetHookLogged(L"GetDesktopWindow", (PVOID*)&faGetDesktopWindow, (PVOID)hkGetDesktopWindow);
		if (!hk26 && faGetWindowDC)
			hk26 = VSetHookLogged(L"GetWindowDC", (PVOID*)&faGetWindowDC, (PVOID)hkGetWindowDC);
		if (!hk33 && faCreateDCW)
			hk33 = VSetHookLogged(L"CreateDCW", (PVOID*)&faCreateDCW, (PVOID)hkCreateDCW);
		if (!hk23 && faDwmEnableComposition)
			hk23 = VSetHookLogged(L"DwmEnableComposition", (PVOID*)&faDwmEnableComposition, (PVOID)hkDwmEnableComposition);
	}

	// 视频流替换：帧替换钩子。
	// 电子教室宿主在挡屏时同样需要 BitBlt —— 见 Hook_BitBlt 开头的说明。
	if (g_skipFrameHooks) {
		VDebugLog(L"VEnsureFrameReplacementHooks skipped (SkipFrameHooks=1)");
		return;
	}
	const bool needBitBlt = g_VideoProps.m_EnableModifyVideoStream
		|| (g_eduHost && whitePreviewOnly)
		// 强制窗口化要借这张钩子把「整帧 1:1 贴进渲染子窗口」改成缩放贴图 ——
		// 伽卡他卡那类自己画滚动框的产品，只改窗口尺寸画面是不缩的。
		|| forceWindowed;
	if (needBitBlt && fpBitBlt && !hk41)
		hk41 = VSetHookLogged(L"BitBlt(video-modify)", (PVOID*)&fpBitBlt, (PVOID)Hook_BitBlt);

	// 自绘广播窗口还有两条不走 BitBlt 的路：解出一帧 DIB 直接糊到窗口 DC 上
	// （SetDIBitsToDevice / StretchDIBits）。联想传奇的 Student.exe 就在这两条上，
	// 只装 BitBlt 的话它一次都不会命中，窗口缩了画面还是原大。
	// 只在强制窗口化时装，挡屏那条线用不到它们；重入有 !hkNN 守卫。
	if (forceWindowed) {
		if (faSetDIBitsToDevice && !hk66)
			hk66 = VSetHookLogged(L"SetDIBitsToDevice(scale)", (PVOID*)&faSetDIBitsToDevice, (PVOID)hkSetDIBitsToDevice);
		if (faStretchDIBits && !hk67)
			hk67 = VSetHookLogged(L"StretchDIBits(scale)", (PVOID*)&faStretchDIBits, (PVOID)hkStretchDIBits);
	}
}

bool VUnInstallHooks() {
	g_Unloading = true;
	// 通用 DXGI 接管先还：vtable 槽是我们自己改的，引擎的 DisableAll 管不到。
	// 内部先置卸载标记、等在飞调用归零，再写回函数指针。
	VDxgiCaptureUninstall();
	HookEngine::BeginUnload();   // 幂等；VUnloadAll 已经调过一次，这里兜住别的入口
	// 自旋等 DXGI 安装锁，但要有上限：持锁的线程可能卡在某个被钩的 API 里，
	// 死等就成了卸载线程自己挂死。
	bool lockAcquired = true;
	{
		const ULONGLONG deadline = GetTickCount64() + 2000;
		while (InterlockedCompareExchange(&g_DispDXGIInstallLock, 1, 0) != 0) {
			if (GetTickCount64() >= deadline) { lockAcquired = false; break; }
			Sleep(1);
		}
		if (!lockAcquired)
			VDebugLog(L"VUnInstallHooks DXGI lock timeout");
	}

	// inline 钩不在这里逐个还原：HookEngine::DisableAll() 按 hook 身份一次性恢复原始指令，
	// 运行中补装的那些（LoadLibraryW/ExW、DispDXGI、LibDeskMonitor）不会漏。
	// 下面先处理引擎管不到的**手工 IAT 补丁**。

	{
		// 1) JPEG 三层钩改写过的多模块 IAT 槽
		for (size_t i = 0; i < g_JpegIatPatches.size(); ++i) {
			JpegIatPatch& p = g_JpegIatPatches[i];
			DWORD oldProt = 0; MEMORY_BASIC_INFORMATION mbi;
			VirtualQuery(p.entry, &mbi, sizeof(mbi));
			if (VirtualProtect(mbi.BaseAddress, mbi.RegionSize, PAGE_EXECUTE_READWRITE, &oldProt)) {
				*p.entry = p.orig;
				VirtualProtect(mbi.BaseAddress, mbi.RegionSize, oldProt, &oldProt);
				FlushInstructionCache(GetCurrentProcess(), p.entry, sizeof(ULONG_PTR));
			}
		}
		g_JpegIatPatches.clear();

		// 2) JPEG I422 变体
		for (size_t i = 0; i < g_JpegI422IatPatches.size(); ++i) {
			JpegIatPatch& p = g_JpegI422IatPatches[i];
			DWORD oldProt = 0; MEMORY_BASIC_INFORMATION mbi;
			VirtualQuery(p.entry, &mbi, sizeof(mbi));
			if (VirtualProtect(mbi.BaseAddress, mbi.RegionSize, PAGE_EXECUTE_READWRITE, &oldProt)) {
				*p.entry = p.orig;
				VirtualProtect(mbi.BaseAddress, mbi.RegionSize, oldProt, &oldProt);
				FlushInstructionCache(GetCurrentProcess(), p.entry, sizeof(ULONG_PTR));
			}
		}
		g_JpegI422IatPatches.clear();
	}

	// 停用全部 inline 钩，并等在飞 detour 归零 —— 之后才允许 MH_Uninitialize 释放 trampoline。
	const int disableFailures = HookEngine::DisableAll();
	// 先让后台线程自己退：它们的循环条件里都带了 g_Unloading，最多一个 Sleep
	// 周期就出来。等它们走完再谈「排空」，否则算的是它们的 detour。
	const bool workersGone = VWaitWorkersExit(8000);
	const bool drained = HookEngine::WaitForDrain(3000);
	VDebugLog(L"VUnInstallHooks engineHooks=%d disableFailures=%d drained=%d active=%d workers=%d",
		HookEngine::Count(), disableFailures, drained ? 1 : 0, HookEngine::ActiveDetours(),
		workersGone ? 0 : static_cast<int>(InterlockedCompareExchange(&g_workers, 0, 0)));

	// 钩子已停用，状态位统一复位（不再逐个 Unhook；hkNN 现在只是"装过没"的记录）。
	g_JpegIATHooked = false; g_JpegI422Hooked = false;
	g_JpegImplHooked = false; g_JpegI422ImplHooked = false; g_JpegGpaHooked = false;
	hkLLW = false; hkLLX = false; hk28 = 0;
	// 强制窗口化的跟踪表也要清：下次注入到别的进程时，旧 hwnd 已经没意义。
	VEduResetWindowedState();
	if (g_DispDXGIHooked) { g_DispDXGIHooked = false; g_origDispDXGIBitBlt = NULL; }
	if (g_DispDXGIGetScreenUpdateHooked) { g_DispDXGIGetScreenUpdateHooked = false; g_origDispDXGIGetScreenUpdate = NULL; }
	// 只归还自己拿到的那把锁。超时说明别人还持着，替它置 0 会让两个线程
	// 同时改同一张 IAT。
	if (lockAcquired) InterlockedExchange(&g_DispDXGIInstallLock, 0);
	InterlockedExchange(&g_DispDXGIRetryStarted, 0);
	InterlockedExchange(&g_remoteInjectStarted, 0);
	for (int i = 0; i < 2; ++i) {
		InterlockedExchange(&g_DispDXGILastUpdateTick[i], 0);
		// 0 表示"没有在播的替换帧"，下一次取帧按「重新打开」走整屏刷新。
		InterlockedExchange(&g_DispDXGIFullRefreshUntil[i], 0);
	}

	// LibDeskMonitor.dll 捕获钩(BitBlt/StretchBlt IAT)还原:退出前必须把导入表槽指回真实 gdi32,
	// 否则 LibDeskMonitor 后续调用 BitBlt 会跳转到已释放的钩子代码而崩溃。
	if (!g_LdmIatPatches.empty()) {
		for (size_t i = 0; i < g_LdmIatPatches.size(); ++i) {
			LdmIatPatch& p = g_LdmIatPatches[i];
			DWORD oldProt = 0; MEMORY_BASIC_INFORMATION mbi;
			VirtualQuery(p.entry, &mbi, sizeof(mbi));
			if (VirtualProtect(mbi.BaseAddress, mbi.RegionSize, PAGE_EXECUTE_READWRITE, &oldProt)) {
				*p.entry = p.orig;
				VirtualProtect(mbi.BaseAddress, mbi.RegionSize, oldProt, &oldProt);
				FlushInstructionCache(GetCurrentProcess(), p.entry, sizeof(ULONG_PTR));
			}
		}
		g_LdmIatPatches.clear();
		g_LdmCaptureHooked = false;
		g_Desk2GdiFlushHooked = false;
		g_origLdmBitBlt = NULL;
		g_origLdmStretchBlt = NULL;
		g_origDesk2GdiFlush = NULL;
	}

	// g_Unloading 已置位,Hook_BitBlt 不会再进入替换路径,此处可安全清理。
	// 顺序:先停解码线程(它还会 Publish 帧),再销毁两个状态对象
	// (Shutdown 各自释放当前内容与 pending,并销毁内部临界区)。
	VStopReplacementVideo();
	g_surface.Shutdown();
	g_frames.Shutdown();
	if (g_VideoCsInit) { DeleteCriticalSection(&g_VideoCs); g_VideoCsInit = false; }

	// 释放全部 trampoline。必须放在上面所有仍可能调进钩子的清理动作之后。
	// 反过来就是这一整段的问题所在：WaitForDrain 超时说明还有线程正跑在
	// detour 里，trampoline 一释放，它执行到后半段就跳进了一片已归还的堆内存。
	// 这种情况下宁可不释放 —— 这些页本来就是进程的，留着不痛，收早了必崩。
	bool safe = disableFailures == 0 && drained && lockAcquired && workersGone;
	if (safe && !HookEngine::Uninitialize()) {
		// 状态不明就当没排空：MinHook 的 trampoline 可能还在，接不下去。
		VDebugLog(L"VUnInstallHooks MH_Uninitialize 失败");
		safe = false;
	}
	if (!safe) {
		VDebugLog(L"VUnInstallHooks 保留 trampoline：disableFailures=%d drained=%d lock=%d workersGone=%d",
			disableFailures, drained ? 1 : 0, lockAcquired ? 1 : 0, workersGone ? 1 : 0);
		VOutPutStatus(L"[D] 钩子未完全排空，保留 trampoline");
	}

	VOutPutStatus(L"[D] UnInstall all hook");

	if (g_hhook) {
		UnhookWindowsHookEx(g_hhook);
		g_hhook = NULL;
	}
	return safe;
}

//Fuck driver devices
HANDLE hDeviceTDKeybd = NULL;
HANDLE hDeviceTDProcHook = NULL;
HANDLE hDeviceTDNetFilter = NULL;

void VOpenFuckDrivers() {

	hDeviceTDNetFilter = CreateFileW(L"\\\\.\\TDNetFilter", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	hDeviceTDKeybd = CreateFileW(L"\\\\.\\TDKeybd", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	hDeviceTDProcHook = CreateFileW(L"\\\\.\\TDProcHook", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}
void VCloseFuckDrivers()
{
	if (hDeviceTDNetFilter) CloseHandle(hDeviceTDNetFilter);
	if (hDeviceTDProcHook) CloseHandle(hDeviceTDProcHook);
	if (hDeviceTDKeybd) CloseHandle(hDeviceTDKeybd);
}

//Fake hook for TDMaster





//Hook stubs

int __cdecl hkEncodeToJPEGBuffer(const BYTE *pixels, int width, int height, int stride, BYTE *jpegOutput, DWORD *jpegLength, int quality, int reserved1, int reserved2)
{
	HookEngine::DetourScope detourScope;
	LONG callIndex = InterlockedIncrement(&jpegCallCount);
	bool traceCall = callIndex <= 3;

	// 三态决策（透传 / 覆盖替换图 / 填充纯色）与颜色口径统一由 codec 回答：
	//   allowMonitor=false 且无图 ⇒ 白；启用替换但允许监看 ⇒ 黑。
	ReplaceCodec::Request request;
	request.allowMonitor = allowMonitor;
	request.videoModify = g_VideoProps.m_EnableModifyVideoStream;
	const ReplaceCodec::Plan plan = ReplaceCodec::PlanJpegFrame(request);

	if (traceCall)
		VDebugLog(L"JPEG call enter index=%ld pixels=%p width=%d height=%d stride=%d output=%p lengthPtr=%p quality=%d allowMonitor=%d videoModify=%d action=%d",
			callIndex, pixels, width, height, stride, jpegOutput, jpegLength, quality, allowMonitor,
			g_VideoProps.m_EnableModifyVideoStream, (int)plan.action);

	if (plan.action != ReplaceCodec::Action::Passthrough)
	{
		if (!faEncodeToJPEGBuffer || !jpegOutput || !jpegLength ||
			!ReplaceCodec::ValidateRgb24(width, height, stride))
		{
			if (traceCall) VDebugLog(L"JPEG call rejected index=%ld reason=invalid-arguments", callIndex);
			if (InterlockedCompareExchange(&frameReplacementInvalidReported, 1, 0) == 0)
			{
				InterlockedExchange(&frameReplacementLogWidth, width);
				InterlockedExchange(&frameReplacementLogHeight, height);
				InterlockedExchange(&frameReplacementLogStride, stride);
				InterlockedExchange(&frameReplacementLogPending, -1);
			}
			return FALSE;
		}

		// 优先:自定义图片覆盖源像素(覆盖预览与打开看两条路径)
		ReplaceState::Frame frame;
		if (request.videoModify && g_frames.Acquire(frame))
		{
			ReplaceCodec::BlitParams blit;
			blit.dstWidth = width;
			blit.dstHeight = height;
			blit.dstStride = stride;
			blit.srcWidth = frame.width;
			blit.srcHeight = frame.height;
			blit.swapRB = true;        // EncodeToJPEGBuffer 消费 BGR24
			blit.flipVertical = true;  // 该缓冲按 bottom-up 行序解释
			const bool overlaid = ReplaceCodec::BlitScaled(const_cast<BYTE*>(pixels), frame.rgb, blit);
			const int imageW = frame.width, imageH = frame.height;
			g_frames.Release();

			if (overlaid)
			{
				if (traceCall) VDebugLog(L"JPEG image overlay index=%ld imgW=%d imgH=%d", callIndex, imageW, imageH);
				if (InterlockedCompareExchange(&frameReplacementReported, 1, 0) == 0)
				{
					InterlockedExchange(&frameReplacementLogWidth, width);
					InterlockedExchange(&frameReplacementLogHeight, height);
					InterlockedExchange(&frameReplacementLogStride, stride);
					InterlockedExchange(&frameReplacementLogPending, 3);
				}
				ULONGLONG encodeStart = GetTickCount64();
				int result = faEncodeToJPEGBuffer(const_cast<BYTE*>(pixels), width, height, stride,
					jpegOutput, jpegLength, quality, reserved1, reserved2);
				if (traceCall) VDebugLog(L"JPEG image call end index=%ld result=%d elapsedMs=%llu", callIndex, result, GetTickCount64() - encodeStart);
				return result;
			}
			// 覆盖失败（尺寸不可用）⇒ 落到下面的纯色填充，失败方向仍是"更像假"。
		}

		const BYTE replacementValue = plan.solidValue;
		const size_t frameSize = static_cast<size_t>(stride) * static_cast<size_t>(height);
		static thread_local std::vector<BYTE> replacementFrame;
		static thread_local BYTE currentReplacementValue = 0;
		try
		{
			if (replacementFrame.size() != frameSize || currentReplacementValue != replacementValue)
			{
				replacementFrame.assign(frameSize, replacementValue);
				currentReplacementValue = replacementValue;
			}
		}
		catch (...)
		{
			if (traceCall) VDebugLog(L"JPEG call rejected index=%ld reason=allocation-failed frameSize=%Iu", callIndex, frameSize);
			InterlockedExchange(&frameReplacementLogPending, -2);
			return FALSE;
		}
		if (traceCall) VDebugLog(L"JPEG replacement buffer ready index=%ld color=%s frameSize=%Iu buffer=%p", callIndex,
			replacementValue ? L"white" : L"black", frameSize, replacementFrame.data());

		if (InterlockedCompareExchange(&frameReplacementReported, 1, 0) == 0)
		{
			InterlockedExchange(&frameReplacementLogWidth, width);
			InterlockedExchange(&frameReplacementLogHeight, height);
			InterlockedExchange(&frameReplacementLogStride, stride);
			InterlockedExchange(&frameReplacementLogPending, replacementValue ? 1 : 2);
		}

		ULONGLONG encodeStart = GetTickCount64();
		if (traceCall) VDebugLog(L"JPEG original call begin index=%ld", callIndex);
		int result = faEncodeToJPEGBuffer(replacementFrame.data(), width, height, stride,
			jpegOutput, jpegLength, quality, reserved1, reserved2);
		if (traceCall) VDebugLog(L"JPEG original call end index=%ld result=%d elapsedMs=%llu", callIndex, result, GetTickCount64() - encodeStart);
		return result;
	}

	ULONGLONG encodeStart = GetTickCount64();
	int result = faEncodeToJPEGBuffer(pixels, width, height, stride,
		jpegOutput, jpegLength, quality, reserved1, reserved2);
	if (traceCall) VDebugLog(L"JPEG passthrough end index=%ld result=%d elapsedMs=%llu", callIndex, result, GetTickCount64() - encodeStart);
	return result;
}
int __cdecl hkEncodeToJPEGBufferI422(const BYTE *pixels, int width, int height, int stride, BYTE *jpegOutput, DWORD *jpegLength, int quality, int reserved1, int reserved2)
{
	HookEngine::DetourScope detourScope;
	LONG callIndex = InterlockedIncrement(&jpegCallCount);
	bool traceCall = callIndex <= 3;
	if (traceCall)
		VDebugLog(L"I422 call enter index=%ld pixels=%p width=%d height=%d stride=%d", callIndex, pixels, width, height, stride);

	// 这条路径只做纯色填充，不支持替换图 —— 用独立的决策函数表达，
	// 避免"有图时覆盖"悄悄生效在一条从未验证过的路径上。
	ReplaceCodec::Request request;
	request.allowMonitor = allowMonitor;
	request.videoModify = g_VideoProps.m_EnableModifyVideoStream;
	const ReplaceCodec::Plan plan = ReplaceCodec::PlanI422Frame(request);

	if (plan.action == ReplaceCodec::Action::Passthrough) {
		if (faEncodeToJPEGBufferI422)
			return faEncodeToJPEGBufferI422(pixels, width, height, stride, jpegOutput, jpegLength, quality, reserved1, reserved2);
		return -1;
	}
	if (!faEncodeToJPEGBufferI422 || !jpegOutput || !jpegLength ||
		width <= 0 || height <= 0 || stride <= 0 ||
		static_cast<SIZE_T>(height) > SIZE_MAX / static_cast<SIZE_T>(stride)) {
		if (faEncodeToJPEGBufferI422)
			return faEncodeToJPEGBufferI422(pixels, width, height, stride, jpegOutput, jpegLength, quality, reserved1, reserved2);
		return -1;
	}
	// 格式无关黑屏:构造全 0 缓冲(YUV I422 时 Y=0 为黑,RGB 全 0 亦为黑),不改写调用方缓冲。
	static thread_local std::vector<BYTE> blackBuf;
	SIZE_T frameSize = static_cast<SIZE_T>(stride) * static_cast<SIZE_T>(height);
	if (blackBuf.size() != frameSize) {
		try { blackBuf.assign(frameSize, plan.solidValue); }
		catch (...) {
			return faEncodeToJPEGBufferI422(pixels, width, height, stride, jpegOutput, jpegLength, quality, reserved1, reserved2);
		}
	}
	if (traceCall) VDebugLog(L"I422 blackened index=%ld frameSize=%Iu", callIndex, frameSize);
	if (InterlockedCompareExchange(&frameReplacementReported, 1, 0) == 0) {
		InterlockedExchange(&frameReplacementLogWidth, width);
		InterlockedExchange(&frameReplacementLogHeight, height);
		InterlockedExchange(&frameReplacementLogStride, stride);
		InterlockedExchange(&frameReplacementLogPending, 2);
	}
	int result = faEncodeToJPEGBufferI422(blackBuf.data(), width, height, stride,
		jpegOutput, jpegLength, quality, reserved1, reserved2);
	return result;
}


//HOOK Virus stub
EXTERN_C HRESULT __declspec(dllexport) __cdecl TDAjustCreateInstance(CLSID *rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext, IID *riid, LPVOID *ppv)
{
	return faTDAjustCreateInstance(rclsid, pUnkOuter, dwClsContext, riid, ppv);
}

HBITMAP hIconRed, hIconGreen, hIconGrey;
HWND hStatusFakeFull, hStatusMain, hStatusLock;


INT_PTR CALLBACK FakeDesktopWndProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam) {
	switch (message)
	{
	case WM_INITDIALOG: {
		if(raSetWindowPos) raSetWindowPos(hDlg, HWND_BOTTOM, -screenWidth, -screenHeight, screenWidth, screenHeight, SWP_NOACTIVATE);
		else SetWindowPos(hDlg, HWND_BOTTOM, -screenWidth, -screenHeight, screenWidth, screenHeight, SWP_NOACTIVATE);
		return TRUE;
	}
	case WM_DESTROY: {

		break;
	}
	case WM_DISPLAYCHANGE: {
		VParamInit();
		SendMessage(hDlg, WM_INITDIALOG, NULL, NULL);
		break;
	}
	case WM_QUERYENDSESSION: {
		DestroyWindow(hDlg);
		break;
	}
	default:
		break;
	}
	return 0;
}
INT_PTR CALLBACK MainWndProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
	switch (message)
	{
	case WM_HOOK_INITIALIZED: {
		SetTimer(hDlg, TIMER_WATCH_DOG_SRV, 6666, NULL);
		SetTimer(hDlg, TIMER_AUTO_HIDE, 2600, NULL);
		SetTimer(hDlg, TIMER_UI_HEARTBEAT, 10000, NULL);
		SetTimer(hDlg, TIMER_WINDOWED_SAMPLE, 1200, NULL);
		// 注入往往发生在广播开始之后，那时宿主早就把光标藏好了，钩子只挡新调用
		// 救不回来。启动时先试着复位一次，别等用户先动一下鼠标。
		VEnsureCursorVisible();
		// 状态窗口在任何宿主里都不显示，避免在用户指定的进程里凭空冒出一个窗口。
		// 假桌面不同：它在 (-screenWidth, -screenHeight) 的屏幕外，用户看不到，
		// 但 hk26/27/33 需要一个真窗口的 DC 才能给出空白画面 —— 电子教室宿主
		// 在「禁止教师看屏」时必须把它 show 出来，否则拦回来的是个空 DC。
		if (g_eduHost && whitePreviewOnly) {
			ShowWindow(fakeDesktopWindow, SW_SHOW);
			UpdateWindow(fakeDesktopWindow);
		}
		if (!g_customHost) {
			ShowWindow(fakeDesktopWindow, SW_SHOW);
			UpdateWindow(fakeDesktopWindow);
			ShowWindow(hDlg, SW_SHOW);
			UpdateWindow(hDlg);
		}
		VDebugLog(L"MainWndProc initialization completed customHost=%d eduHost=%d whitePreviewOnly=%d",
			g_customHost, g_eduHost, whitePreviewOnly);
		return TRUE;
	}
	case WM_INITDIALOG: {
		// 主程序靠这个标题找极域学生端的消息中心（MsgCenterSendToVirus 的
		// FindWindow）。注入的第三方进程如果也叫这个名字，hk: 命令会投给
		// 错误的进程 —— 极域那边收不到 reset/setmonitor，这里又当成正常输入。
		SetWindowText(hDlg, g_customHost ? EDZU_CUSTOM_HOST_WINDOW_TITLE
		                                 : L"JiYu Trainer Virus Window");
		HWND statusList = GetDlgItem(hDlg, IDC_STATUS_LIST);
		if (statusList)
			DestroyWindow(statusList);
		hListBoxStatus = NULL;

		hIconRed = LoadBitmap(hInst, MAKEINTRESOURCE(IDB_BITMAP_RED));
		hIconGreen = LoadBitmap(hInst, MAKEINTRESOURCE(IDB_BITMAP_GREEN));
		hIconGrey = LoadBitmap(hInst, MAKEINTRESOURCE(IDB_BITMAP_GRRY));

		hStatusMain = GetDlgItem(hDlg, IDC_STATUS_RUNNING);
		hStatusLock = GetDlgItem(hDlg, IDC_STATUS_LOCK);
		hStatusFakeFull = GetDlgItem(hDlg, IDC_STATUS_FAKEFULL);

		break;
	}
	case WM_PAINT: {
		PAINTSTRUCT paint = { 0 };
		HDC dc = BeginPaint(hDlg, &paint);
		RECT client = { 0 };
		GetClientRect(hDlg, &client);
		RECT logRect = { 4, 3, client.right - 4, max(4, client.bottom - 18) };
		FillRect(dc, &logRect, GetSysColorBrush(COLOR_WINDOW));
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));

		TEXTMETRICW metrics = { 0 };
		GetTextMetricsW(dc, &metrics);
		int lineHeight = max(1, metrics.tmHeight + metrics.tmExternalLeading);
		int capacity = max(1, (logRect.bottom - logRect.top) / lineHeight);
		size_t first = statusLines.size() > static_cast<size_t>(capacity)
			? statusLines.size() - capacity : 0;
		int y = logRect.top;
		for (size_t index = first; index < statusLines.size(); ++index) {
			RECT lineRect = { logRect.left, y, logRect.right, y + lineHeight };
			DrawTextW(dc, statusLines[index].c_str(), -1, &lineRect,
				DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
			y += lineHeight;
		}
		EndPaint(hDlg, &paint);
		return TRUE;
	}
	case WM_DESTROY: {
		DeleteBitmap(hIconRed);
		DeleteBitmap(hIconGreen);
		DeleteBitmap(hIconGrey);
		KillTimer(hDlg, TIMER_WATCH_DOG_SRV);
		KillTimer(hDlg, TIMER_UI_HEARTBEAT);
		KillTimer(hDlg, TIMER_WINDOWED_SAMPLE);
		PostQuitMessage(0);
		break;
	}
	case WM_CLOSE: {
		DestroyWindow(hDlg);
		return TRUE;
	}
	case WM_SYSCOMMAND: {
		if (wParam == SC_CLOSE)
			DestroyWindow(hWndMsgCenter);
		break;
	}
	case WM_DISPLAYCHANGE: {
		VParamInit();
		break;
	}
	case WM_COMMAND: {
		switch (wParam)
		{
		case IDC_KILL: {
			PostQuitMessage(0);
			ExitProcess(0);
			break;
		}
		case IDC_SMINSIZE: {
			ShowWindow(hDlg, SW_MINIMIZE);
			break;
		}
		case IDC_SHIDE: {
			RECT rc; GetWindowRect(hDlg, &rc);
			SetWindowPos(hDlg, 0, rc.left, -(rc.bottom - rc.top - 8), 0, 0, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSIZE);
			break;
		}
		case IDC_SW_STATUS_FAKEFULL:
		case IDC_SW_STATUS_LOCKED: {
			if (isLocked) {
				if (fakeFull) SendMessage(hStatusLock, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconGreen);
				else SendMessage(hStatusLock, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconRed);
			}
			else SendMessage(hStatusLock, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconGrey);
			break;
		}
		case IDC_SW_STATUS_MAIN_FLASH: {
			SendMessage(hStatusMain, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconGreen);
			SetTimer(hDlg, TIMER_LIGNT_DELAY1, 1000, NULL);
			break;
		}
		case IDC_SW_STATUS_MAIN: {
			SendMessage(hStatusMain, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconGrey);
			break;
		}
		case IDC_SW_STATUS_MAIN_OUT: {
			SendMessage(hStatusMain, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconRed);
			break;
		}
		case IDC_SW_STATUS_RB_FLASH: {
			SendMessage(hStatusFakeFull, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconGreen);
			SetTimer(hDlg, TIMER_LIGNT_DELAY2, 500, NULL);
			break;
		}
		case IDC_SW_STATUS_RB: {
			SendMessage(hStatusFakeFull, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconGrey);
			break;
		}
		case IDC_SW_STATUS_RB_FAIL: {
			SendMessage(hStatusFakeFull, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconRed);
			break;
		}
		case IDC_SW_STATUS_RB_FAIL_FLASH: {
			SendMessage(hStatusFakeFull, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconRed);
			SetTimer(hDlg, TIMER_LIGNT_DELAY2, 500, NULL);
			break;
		}
		case IDC_SW_STATUS_RB_FLASH_FAST: {
			SendMessage(hStatusFakeFull, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hIconGreen);
			SetTimer(hDlg, TIMER_LIGNT_DELAY2, 200, NULL);
		}
		default:
			break;
		}
		break;
	}
	case WM_COPYDATA: {
		PCOPYDATASTRUCT  pCopyDataStruct = (PCOPYDATASTRUCT)lParam;
		ULONGLONG started = GetTickCount64();
		VDebugLog(L"WM_COPYDATA begin bytes=%lu sender=%p", pCopyDataStruct ? pCopyDataStruct->cbData : 0, reinterpret_cast<HWND>(wParam));
		if (pCopyDataStruct && pCopyDataStruct->lpData && pCopyDataStruct->cbData >= sizeof(WCHAR))
		{
			WCHAR recvData[256] = { 0 };
			size_t charCount = pCopyDataStruct->cbData / sizeof(WCHAR);
			if (charCount >= _countof(recvData)) charCount = _countof(recvData) - 1;
			wcsncpy_s(recvData, _countof(recvData), static_cast<WCHAR*>(pCopyDataStruct->lpData), charCount);
			recvData[charCount] = L'\0';
			wchar_t* command = new (std::nothrow) wchar_t[charCount + 1];
			if (command) {
				wcscpy_s(command, charCount + 1, recvData);
				CommandContext* context = new (std::nothrow) CommandContext();
				if (!context) {
					VDebugLog(L"WM_COPYDATA queue failed command=%s reason=allocation-failed", recvData);
					delete[] command;
				}
				else {
					context->senderWindow = reinterpret_cast<HWND>(wParam);
					context->command = command;
					VDebugLog(L"WM_COPYDATA queued command=%s sender=%p", recvData, context->senderWindow);
					HANDLE commandThread = CreateThread(NULL, 0, VHandleMsgThread, context, 0, NULL);
					if (commandThread)
						CloseHandle(commandThread);
					else {
						VDebugLog(L"WM_COPYDATA queue failed command=%s error=%lu", recvData, GetLastError());
						delete[] command;
						delete context;
					}
				}
			}
			else
				VDebugLog(L"WM_COPYDATA queue failed command=%s reason=allocation-failed", recvData);
		}
		VDebugLog(L"WM_COPYDATA end elapsedMs=%llu", GetTickCount64() - started);
		break;
	}
	case WM_STATUS_APPEND: {
		wchar_t* status = reinterpret_cast<wchar_t*>(lParam);
		VDebugLog(L"WM_STATUS_APPEND begin text=%s", status ? status : L"(null)");
		if (status)
			VAppendStatusLine(status);
		delete[] status;
		VDebugLog(L"WM_STATUS_APPEND end");
		return TRUE;
	}
	case WM_LBUTTONDOWN: {
		RECT rc; GetWindowRect(hDlg, &rc);
		if (rc.top < 0) {
			SetWindowPos(hDlg, 0, rc.left, 0, 0, 0, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSIZE);
		}
		else {
			ReleaseCapture();
			SendMessage(hDlg, WM_NCLBUTTONDOWN, HTCAPTION, 0);
		}
		break;
	}
	case WM_TIMER: {
		if (wParam == TIMER_AUTO_HIDE) {
			VDebugLog(L"TIMER_AUTO_HIDE forceDisableWatchDog=%d", forceDisableWatchDog);
			KillTimer(hDlg, TIMER_AUTO_HIDE);
			SendMessage(hDlg, WM_COMMAND, IDC_SHIDE, NULL);
			if (doNotShowVirusWindow)
				ShowWindow(hDlg, SW_HIDE);
			if (forceDisableWatchDog)
				KillTimer(hDlg, TIMER_WATCH_DOG_SRV);
		}
		if (wParam == TIMER_WATCH_DOG_SRV) {
			if (InterlockedCompareExchange(&watchdogRunning, 1, 0) == 0) {
				HANDLE watchdogThread = CreateThread(NULL, 0, VWatchdogThread, NULL, 0, NULL);
				if (watchdogThread)
					CloseHandle(watchdogThread);
				else {
					VDebugLog(L"watchdog worker create failed error=%lu", GetLastError());
					InterlockedExchange(&watchdogRunning, 0);
				}
			}
			else
				VDebugLog(L"watchdog tick skipped previous worker still running");
		}
		if (wParam == TIMER_UI_HEARTBEAT)
			VDebugLog(L"UI heartbeat hwnd=%p visible=%d watchdogRunning=%ld", hDlg, IsWindowVisible(hDlg), watchdogRunning);
		if (wParam == TIMER_WINDOWED_SAMPLE) {
			// 先问一句「这个宿主是不是正被调试」。命中就整套 detour 解除，后面
			// 那几条巡查也不用跑了（内部已置 loaded=false）。
			VAntiDebugTick();
			// 先采样（用户可能刚拖过窗口，尺寸要记下来），再巡查创建即全屏的窗口。
			VEduSampleTrackedWindows();
			VEduSweepFullScreenWindows();
			// 极域广播时会把本地光标藏掉（画面里有教师端的假光标）。
			// 计数在它的线程里，这里只能借前台线程复位，自带 3 秒节流。
			VEnsureCursorVisible();
			// 键盘锁还有一半压在驱动里，钩子够不着。广播被窗口化之后那一下已经
			// 清过一次，这里隔几秒再清一次兜底（自带 6 秒节流）。
			VEnsureKeyboardUnlocked();
		}
		if (wParam == TIMER_LIGNT_DELAY1) {
			KillTimer(hDlg, TIMER_LIGNT_DELAY1);
			SendMessage(hDlg, WM_COMMAND, IDC_SW_STATUS_MAIN, NULL);
		}
		if (wParam == TIMER_LIGNT_DELAY2) {
			KillTimer(hDlg, TIMER_LIGNT_DELAY2);
			SendMessage(hDlg, WM_COMMAND, IDC_SW_STATUS_RB, NULL);
		}
		break;
	}
	case WM_QUERYENDSESSION: {
		VCloseMsgCenter();
		break;
	}
	default:
		break;
	}
	return 0;
}
INT_PTR CALLBACK JiYuWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) {
	/*
	if (message == WM_TIMER) {
		KillTimer(hWnd, wParam);
		return 0;
	}
	*/
	if (message == WM_GETMINMAXINFO) {
		PMINMAXINFO pMinMaxInfo = (PMINMAXINFO)lParam;
		pMinMaxInfo->ptMinTrackSize.x = 0;
		pMinMaxInfo->ptMinTrackSize.y = 0;
		return 0;
	}
	else if (message == WM_SIZE) {
		RECT rcWindow;
		RECT rcClient;
		GetWindowRect(hWnd, &rcWindow);
		GetClientRect(hWnd, &rcClient);
	REGIET:
		if (jiYuGBDeskRdWnd == NULL) {
			jiYuGBDeskRdWnd = FindWindowExW(hWnd, NULL, NULL, L"TDDesk Render Window");
			if (jiYuGBDeskRdWnd == NULL) goto JOUT;

			//处理新版极域的广播工具栏
			if (jiYuVersion == jiYuVersions::jiYuVersions402016HH) {
				jiYuGBToolWnd = FindWindowExW(hWnd, jiYuGBDeskRdWnd, NULL, L"");
				if (jiYuGBToolWnd != NULL) {
					RECT rcTool; GetClientRect(jiYuGBToolWnd, &rcTool);
					jiYuGBToolHeight = rcTool.bottom - rcTool.top;
					VOutPutStatus(L"[D] jiYuGBToolWnd : 0x%08x", jiYuGBToolWnd);
					VOutPutStatus(L"[D] jiYuGBToolHeight : %d", jiYuGBToolHeight);
					//Find tool bar window
					//HWND hBtnTop = GetDlgItem(jiYuGBToolWnd, 0x07E5);
					//HWND hBtnFull = GetDlgItem(jiYuGBToolWnd, 0x03EC);
					//EnableWindow(hBtnFull, FALSE);
				}
			}

			//HOOK TDDesk Render Window for WM_SIZE
			WNDPROC oldWndProc = (WNDPROC)GetWindowLongPtr(jiYuGBDeskRdWnd, GWLP_WNDPROC);
			if (oldWndProc != (WNDPROC)JiYuTDDeskWndProc) {
				jiYuTDDeskWndProc = (WNDPROC)oldWndProc;
				SetWindowLongPtr(jiYuGBDeskRdWnd, GWLP_WNDPROC, (LONG_PTR)JiYuTDDeskWndProc);
				VOutPutStatus(L"[J] Hooked jiYuGBDeskRdWnd %d (0x%08x) WNDPROC", jiYuGBDeskRdWnd, jiYuGBDeskRdWnd);
			}
		}
		if (!IsWindow(jiYuGBDeskRdWnd) || GetParent(jiYuGBDeskRdWnd) != hWnd) {
			jiYuGBDeskRdWnd = NULL;
			goto REGIET;
		}
		if (jiYuGBDeskRdWnd != NULL) {
			ShowWindow(jiYuGBDeskRdWnd, SW_SHOW);
			raMoveWindow(jiYuGBDeskRdWnd, 0, isLocked ? 0 : jiYuGBToolHeight, rcClient.right - rcClient.left,
				rcClient.bottom - rcClient.top - (isLocked ? 0 : jiYuGBToolHeight), TRUE);
		}
	}
	else if (message == WM_SHOWWINDOW)
	{
		if (wParam)
		{
			SendMessage(hWnd, WM_SIZE, NULL, NULL);
			int w = (int)((double)screenWidth * (3.0 / 4.0)), h = (int)((double)screenHeight * (double)(4.0 / 5.0));
			if (raSetWindowPos) raSetWindowPos(hWnd, 0, (screenWidth - w) / 2, (screenHeight - h) / 2, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
			else SetWindowPos(hWnd, 0, (screenWidth - w) / 2, (screenHeight - h) / 2, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
		}
		else { VWndListGuard guard; jiYuWndCanSize.push_back(hWnd); }
	}
	else if (message == WM_DESTROY)
	{
		{ VWndListGuard guard; jiYuWnds.remove(hWnd); }
		{ VWndListGuard guard; jiYuWndCanSize.remove(hWnd); }
		VSwitchLockState(false);
		isGbFounded = false;
	}
	else if (message == WM_COMMAND) {
		// 旧的那套极域右键菜单（hMenuGb）已经撤掉，它自己的几个命令 ID 也就不必
		// 再处理。剩下要管的只有极域 4.2.016HH 工具条上的两个按钮。
		if (jiYuVersion == jiYuVersions::jiYuVersions402016HH) {
			switch (wParam)
			{
			case 0x07E5://Top
				return SendMessage(hWnd, WM_SYSCOMMAND, IDM_TOPMOST, (LPARAM)-1);
			case 0x03EC://Full
				return SendMessage(hWnd, WM_SYSCOMMAND, IDM_FULL, NULL);
			default: break;
			}
		}
	}
	else if (message == WM_SYSCOMMAND) {
		switch (wParam)
		{
		case IDM_TOPMOST: {
			// 极域工具条上的置顶按钮。状态以 GuardWindow 的记录为准，主程序
			// 面板要的那两条通知照旧发，免得面板和实际窗口各说各的。
			const bool wasTop = (GetWindowLong(hWnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == WS_EX_TOPMOST;
			const bool on = GuardWindow::ToggleTopmost(hWnd);
			gbCurrentIsTop = on;
			if (on && !wasTop && !allowGbTop) VSendMessageBack(L"hkb:algbtop", hWndMsgCenter);
			VSendMessageBack(on ? L"hkb:gbtop" : L"hkb:gbuntop", hWndMsgCenter);
			if (jiYuVersion == jiYuVersions::jiYuVersions402016HH)
				CheckDlgButton(jiYuGBToolWnd, 0x07E5, gbCurrentIsTop);
			break;
		}
		case IDM_FULL: {
			// 同上。gbFullManual 只当「现在是不是全屏」的镜像，动作本身由记录表裁决。
			gbFullManual = GuardWindow::ToggleFullScreen(hWnd);
			VSendMessageBack(gbFullManual ? L"hkb:gbmfull" : L"hkb:gbmnofull", hWndMsgCenter);
			break;
		}
		case SC_CLOSE: {
			// 菜单那条路已经弹过「关闭之后无法恢复」，这里不再问第二遍。
			if (GuardWindow::ConsumeCloseConfirm(hWnd)) {
				CloseWindow(hWnd);
				DestroyWindow(hWnd);
				break;
			}
			if (MessageBox(hWnd, L"关闭之后无法恢复。\n\n确定要关闭广播窗口吗？",
				L"Dzjs Trainer - 提示", MB_YESNO | MB_ICONEXCLAMATION | MB_DEFBUTTON2) == IDYES)
			{
				CloseWindow(hWnd);
				DestroyWindow(hWnd);
			}
			break;
		}
		default: break;
		}
	}
	else if (message == WM_KEYUP) {
		if (wParam == VK_ESCAPE && fakeFull)
			SendMessage(hWnd, WM_SYSCOMMAND, IDM_FULL, NULL);
	}
	// 右键菜单不在这里弹。原来这里 TrackPopupMenu(hMenuGb) 出来的是极域专用的
	// 那一套（第一项就写着「DzjsTrainer 添加的菜单」），和 GuardWindow 里那份
	// 通用菜单是两个入口 —— 同一次右键谁先到谁弹，看屏幕就是两个菜单抢焦点。
	// 现在只留 GuardWindow 那份，消息原样交回宿主过程，由它的子类决定弹什么。
JOUT:
	if (jiYuWndProc) return jiYuWndProc(hWnd, message, wParam, lParam);
	else return DefWindowProc(hWnd, message, wParam, lParam);
}
INT_PTR CALLBACK JiYuTDDeskWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_SIZE) {
		RECT rcParent;
		GetClientRect(GetParent(hWnd), &rcParent);
		int w = LOWORD(lParam), h = HIWORD(lParam),
			rw = rcParent.right - rcParent.left, rh = rcParent.bottom - rcParent.top - (isLocked ? 0 : jiYuGBToolHeight);
		if (w != rw || h != rh) 
			raMoveWindow(hWnd, 0, isLocked ? 0 : jiYuGBToolHeight, rw, rh, TRUE);
	}
	else if (message == WM_RBUTTONUP) SendMessage(GetParent(hWnd), message, wParam, lParam);
	else if (message == WM_KEYUP) SendMessage(GetParent(hWnd), message, wParam, lParam);
	if (jiYuTDDeskWndProc) return jiYuTDDeskWndProc(hWnd, message, wParam, lParam);
	else return DefWindowProc(hWnd, message, wParam, lParam);
}

// ---- LibDeskMonitor.dll 捕获钩("打开看"实时画面,GDI BitBlt) ----
// 解析目标模块的导入表,把指定(导入 DLL,函数)的 IAT 槽改写为 pNew,并记录原值以便卸载还原。
static BOOL VPatchLdmOne(HMODULE hMod, LPCSTR pszImportDll, LPCSTR pszFunc, PVOID pNew, PVOID* ppOrig)
{
	ULONG_PTR base = (ULONG_PTR)hMod;
	PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)base;
	if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) return FALSE;
	PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)(base + dos->e_lfanew);
	if (!nt || nt->Signature != IMAGE_NT_SIGNATURE) return FALSE;
	IMAGE_DATA_DIRECTORY& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!impDir.Size) return FALSE;
	PIMAGE_IMPORT_DESCRIPTOR imp = (PIMAGE_IMPORT_DESCRIPTOR)(base + impDir.VirtualAddress);
	for (; imp->Name; ++imp)
	{
		LPCSTR dllName = (LPCSTR)(base + imp->Name);
		if (_stricmp(dllName, pszImportDll) != 0) continue;
		PIMAGE_THUNK_DATA oft = (PIMAGE_THUNK_DATA)(base + imp->OriginalFirstThunk);
		PIMAGE_THUNK_DATA ft = (PIMAGE_THUNK_DATA)(base + imp->FirstThunk);
		if (!oft) oft = ft;
		for (; ft->u1.Ordinal || oft->u1.Ordinal; ++oft, ++ft)
		{
			if (oft->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
			PIMAGE_IMPORT_BY_NAME ibn = (PIMAGE_IMPORT_BY_NAME)(base + oft->u1.AddressOfData);
			if (ibn && _stricmp((LPCSTR)ibn->Name, pszFunc) == 0)
			{
				DWORD oldProt = 0;
				if (VirtualProtect(&ft->u1.Function, sizeof(ULONG_PTR), PAGE_EXECUTE_READWRITE, &oldProt))
				{
					if (ppOrig) *ppOrig = (PVOID)ft->u1.Function;
					ft->u1.Function = (ULONG_PTR)pNew;
					VirtualProtect(&ft->u1.Function, sizeof(ULONG_PTR), oldProt, &oldProt);
					FlushInstructionCache(GetCurrentProcess(), &ft->u1.Function, sizeof(ULONG_PTR));
					// 记录 IAT 槽以便卸载时还原
					LdmIatPatch rec;
					rec.entry = &ft->u1.Function;
					rec.orig = (ULONG_PTR)pNew; // 占位,下面用真实原值覆盖
					rec.orig = (ULONG_PTR)(ppOrig ? *ppOrig : 0);
					g_LdmIatPatches.push_back(rec);
					return TRUE;
				}
				return FALSE;
			}
		}
	}
	return FALSE;
}

static BOOL VDrawReplacementImage(HDC hdc, int x, int y, int width, int height)
{
	ReplaceState::Frame frame;
	if (!g_frames.Acquire(frame)) return FALSE;

	// 绘制与 stretch mode 的保存/恢复都在 codec 里：目标 DC 是**调用者的**，
	// 改了状态不还原的症状是"某程序截图之后界面变色"，极难归因。
	const ULONGLONG paintStart = GetTickCount64();
	const BOOL rendered = ReplaceCodec::PaintDib(hdc, x, y, width, height,
		frame.dib, frame.width, frame.height, frame.dibStride) ? TRUE : FALSE;
	const ULONGLONG paintCost = GetTickCount64() - paintStart;

	g_frames.Release();

	// 每 60 次记一条：这是**替换画面实际被贴出去的帧率**，不是解码帧率。
	// 用户反映"帧率太低"时先看这个数 —— 它等于宿主的取帧率，我们再快也只能被它截断；
	// 顺便记单次绘制耗时，超过一帧预算（30ms）说明是 GDI 这边拖的。
	static volatile LONG s_paintCount = 0;
	static volatile LONG s_paintWindowStart = 0;
	const LONG paintCount = InterlockedIncrement(&s_paintCount);
	if (paintCount % 60 == 0) {
		const DWORD now = GetTickCount();
		const DWORD start = (DWORD)InterlockedExchange(&s_paintWindowStart, (LONG)now);
		if (start)
			VDebugLog(L"replacement paint #%ld avgIntervalMs=%lu lastCostMs=%llu",
			          paintCount, (unsigned long)((now - start) / 60), paintCost);
		else
			InterlockedExchange(&s_paintWindowStart, (LONG)now);
	}
	return rendered;
}

// 增量捕获只更新 dirty rect，但 H.264 编码读取的是同一张持久位图。命中捕获后必须
// 重绘目标 DC 当前选中的整张 bitmap，否则未变化区域会继续保留上一次的桌面像素。
// 配置了 VideoModifyImage 时铺满自定义图片；图片不可用或绘制失败时回退纯黑。
static BOOL VRenderSelectedCaptureBitmap(HDC hdc, int fallbackX, int fallbackY,
	                                     int fallbackWidth, int fallbackHeight,
	                                     LONG* bitmapWidth, LONG* bitmapHeight,
	                                     bool* usedCustomImage)
{
	if (bitmapWidth) *bitmapWidth = 0;
	if (bitmapHeight) *bitmapHeight = 0;
	if (usedCustomImage) *usedCustomImage = false;

	HGDIOBJ selectedBitmap = GetCurrentObject(hdc, OBJ_BITMAP);
	BITMAP bitmapInfo;
	ZeroMemory(&bitmapInfo, sizeof(bitmapInfo));
	if (selectedBitmap &&
		GetObjectW(selectedBitmap, sizeof(bitmapInfo), &bitmapInfo) == sizeof(bitmapInfo) &&
		bitmapInfo.bmWidth > 0 && bitmapInfo.bmHeight != 0 &&
		bitmapInfo.bmWidth < 8192 && bitmapInfo.bmHeight > -8192 && bitmapInfo.bmHeight < 8192)
	{
		LONG height = bitmapInfo.bmHeight < 0 ? -bitmapInfo.bmHeight : bitmapInfo.bmHeight;
		if (bitmapWidth) *bitmapWidth = bitmapInfo.bmWidth;
		if (bitmapHeight) *bitmapHeight = height;
		BOOL painted = FALSE;
		if (VDrawReplacementImage(hdc, 0, 0, bitmapInfo.bmWidth, height)) {
			if (usedCustomImage) *usedCustomImage = true;
			painted = TRUE;
		}
		else {
			painted = PatBlt(hdc, 0, 0, bitmapInfo.bmWidth, height, BLACKNESS);
		}
		// 记下"整块位图刚画过"，给 GdiFlush 收尾那次去重（见 tlsCapturePaintDC 的说明）。
		tlsCapturePaintDC = hdc;
		tlsCapturePaintTick = GetTickCount();
		tlsCapturePaintWhole = painted ? true : false;
		return painted;
	}

	if (VDrawReplacementImage(hdc, fallbackX, fallbackY, fallbackWidth, fallbackHeight)) {
		if (usedCustomImage) *usedCustomImage = true;
		return TRUE;
	}
	return PatBlt(hdc, fallbackX, fallbackY, fallbackWidth, fallbackHeight, BLACKNESS);
}

// BitBlt 的 CAPTUREBLT/NOMIRRORBITMAP 等高位标志不改变基础 ROP。
static bool VIsScreenCopyRop(DWORD rop)
{
	return (rop & 0x00FFFFFFu) == SRCCOPY;
}

// 捕获特征:目标是内存 DC、源是窗口 DC、SRCCOPY => 屏幕正被抓进内存位图。
// 显示路径(dest 为窗口 DC)与 mem->mem 合成均不会命中。
static BOOL WINAPI hkLdmBitBlt(HDC hdc, int x, int y, int cx, int cy,
                               HDC hdcSrc, int sx, int sy, DWORD rop)
{
	HookEngine::DetourScope detourScope;
	if (InterlockedCompareExchange(&g_ldmCaptureReent, 1, 0) == 1)
		return g_origLdmBitBlt(hdc, x, y, cx, cy, hdcSrc, sx, sy, rop); // 重入透传
	BOOL r = g_origLdmBitBlt(hdc, x, y, cx, cy, hdcSrc, sx, sy, rop);
	if (g_LdmCaptureHooked && VIsScreenCopyRop(rop) &&
		GetObjectType(hdc) == OBJ_MEMDC && GetObjectType(hdcSrc) == OBJ_DC)
	{
		tlsCaptureBackingDC = hdc;
		tlsCapturePending = true;
		tlsCaptureX = x;
		tlsCaptureY = y;
		tlsCaptureWidth = cx;
		tlsCaptureHeight = cy;
		LONG bitmapWidth = 0, bitmapHeight = 0;
		bool usedCustomImage = false;
		VRenderSelectedCaptureBitmap(hdc, x, y, cx, cy, &bitmapWidth, &bitmapHeight, &usedCustomImage);
		LONG c = InterlockedIncrement(&g_ldmCaptureLogCount);
		if (c <= 30)
			VDebugLog(L"LdmCapture BitBlt backing bitmap rendered mode=%s bitmapW=%d bitmapH=%d dirtyX=%d dirtyY=%d dirtyW=%d dirtyH=%d srcDC=%p dstDC=%p",
			          usedCustomImage ? L"image" : L"black", bitmapWidth, bitmapHeight,
			          x, y, cx, cy, hdcSrc, hdc);
	}
	InterlockedExchange(&g_ldmCaptureReent, 0);
	return r;
}

static BOOL WINAPI hkLdmStretchBlt(HDC hdc, int x, int y, int cx, int cy,
                                   HDC hdcSrc, int sx, int sy, int cw, int ch, DWORD rop)
{
	HookEngine::DetourScope detourScope;
	if (InterlockedCompareExchange(&g_ldmCaptureReent, 1, 0) == 1)
		return g_origLdmStretchBlt(hdc, x, y, cx, cy, hdcSrc, sx, sy, cw, ch, rop);
	BOOL r = g_origLdmStretchBlt(hdc, x, y, cx, cy, hdcSrc, sx, sy, cw, ch, rop);
	if (g_LdmCaptureHooked && VIsScreenCopyRop(rop) &&
		GetObjectType(hdc) == OBJ_MEMDC && GetObjectType(hdcSrc) == OBJ_DC)
	{
		tlsCaptureBackingDC = hdc;
		tlsCapturePending = true;
		tlsCaptureX = x;
		tlsCaptureY = y;
		tlsCaptureWidth = cx;
		tlsCaptureHeight = cy;
		LONG bitmapWidth = 0, bitmapHeight = 0;
		bool usedCustomImage = false;
		VRenderSelectedCaptureBitmap(hdc, x, y, cx, cy, &bitmapWidth, &bitmapHeight, &usedCustomImage);
		LONG c = InterlockedIncrement(&g_ldmCaptureLogCount);
		if (c <= 30)
			VDebugLog(L"LdmCapture StretchBlt backing bitmap rendered mode=%s bitmapW=%d bitmapH=%d dirtyX=%d dirtyY=%d dirtyW=%d dirtyH=%d srcDC=%p dstDC=%p",
			          usedCustomImage ? L"image" : L"black", bitmapWidth, bitmapHeight,
			          x, y, cx, cy, hdcSrc, hdc);
	}
	InterlockedExchange(&g_ldmCaptureReent, 0);
	return r;
}

// 幂等装入:仅当"视频流修改"(m_EnableModifyVideoStream)时生效(对应新方案)。
// LibDeskMonitor 为静态导入,进程启动即已加载;若此时尚未就绪,看门狗线程会再次尝试。
static void VEnsureLibDeskMonitorCaptureHook()
{
	// "打开看"GDI 抓屏拦截:仅在视频流修改模式下生效(禁止监看走稳定版方案,不在此挂钩)。
	if (!g_VideoProps.m_EnableModifyVideoStream) return;
	if (g_skipDisplayHooks || g_skipFrameHooks) return;
	if (!g_LdmCaptureHooked) {
		HMODULE hLDM = GetModuleHandle(L"LibDeskMonitor.dll");
		if (hLDM) {
			BOOL okB = VPatchLdmOne(hLDM, "GDI32.dll", "BitBlt", (PVOID)hkLdmBitBlt, (PVOID*)&g_origLdmBitBlt);
			BOOL okS = VPatchLdmOne(hLDM, "GDI32.dll", "StretchBlt", (PVOID)hkLdmStretchBlt, (PVOID*)&g_origLdmStretchBlt);
			VDebugLog(L"VEnsureLibDeskMonitorCaptureHook BitBlt=%d StretchBlt=%d hMod=%p", okB, okS, hLDM);
			if (okB || okS)
				g_LdmCaptureHooked = true;
		} else {
			VDebugLog(L"VEnsureLibDeskMonitorCaptureHook: LibDeskMonitor.dll not loaded yet, will retry");
		}
	}

	// libTDDesk2 的捕获函数在最终 GdiFlush 返回后才完成 backing bitmap 提交。
	// 这个钩必须独立重试，不能被上面的 LibDeskMonitor IAT 状态短路。
	if (!g_Desk2GdiFlushHooked) {
		HMODULE hDesk2 = GetModuleHandle(L"libTDDesk2.dll");
		if (hDesk2) {
			BOOL okF = VPatchLdmOne(hDesk2, "GDI32.dll", "GdiFlush",
			                        (PVOID)hkDesk2GdiFlush, (PVOID*)&g_origDesk2GdiFlush);
			VDebugLog(L"VEnsureLibDeskMonitorCaptureHook GdiFlush=%d hMod=%p", okF, hDesk2);
			if (okF)
				g_Desk2GdiFlushHooked = true;
		} else {
			VDebugLog(L"VEnsureLibDeskMonitorCaptureHook: libTDDesk2.dll not loaded yet, will retry");
		}
	}
}

static BOOL WINAPI hkDesk2GdiFlush(void)
{
	HookEngine::DetourScope detourScope;
	BOOL result = g_origDesk2GdiFlush ? g_origDesk2GdiFlush() : TRUE;
	if (!tlsCapturePending || g_Unloading || !g_Desk2GdiFlushHooked)
		return result;

	HDC backing = tlsCaptureBackingDC;
	int x = tlsCaptureX, y = tlsCaptureY;
	int width = tlsCaptureWidth, height = tlsCaptureHeight;
	tlsCapturePending = false;
	tlsCaptureBackingDC = NULL;

	if (backing) {
		// 抓屏那次（hkLdmBitBlt / hkLdmStretchBlt）刚把整张位图换过一遍，紧接着这道
		// 收尾就不用再来一次：中间能写这块位图的路径全走我们的钩子，写完都会重画并
		// 刷新时间戳。真正需要这道收尾的是"抓屏没经过钩子、只有 GdiFlush 露面"的宿主。
		static volatile LONG s_dedupLogCount = 0;
		const DWORD sincePaint = (DWORD)(GetTickCount() - tlsCapturePaintTick);
		if (tlsCapturePaintWhole && tlsCapturePaintDC == backing && sincePaint <= 15) {
			tlsCapturePaintDC = NULL;
			tlsCapturePaintWhole = false;
			// 画可以跳，flush 不能省：上一次 StretchDIBits 可能还压在 GDI 批里，
			// 宿主马上要去读这块位图做编码。
			if (g_origDesk2GdiFlush)
				g_origDesk2GdiFlush();
			LONG logIndex = InterlockedIncrement(&s_dedupLogCount);
			if (logIndex <= 5 || (logIndex % 2000 == 0))
				VDebugLog(L"libTDDesk2 GdiFlush skipped duplicate paint sincePaintMs=%lu count=%ld",
				          (unsigned long)sincePaint, logIndex);
			return result;
		}

		LONG bitmapWidth = 0, bitmapHeight = 0;
		bool usedCustomImage = false;
		bool previousBitBltHookActive = bitBltHookActive;
		bitBltHookActive = true;
		BOOL rendered = VRenderSelectedCaptureBitmap(backing, x, y, width, height,
		                                             &bitmapWidth, &bitmapHeight,
		                                             &usedCustomImage);
		if (g_origDesk2GdiFlush)
			g_origDesk2GdiFlush();
		bitBltHookActive = previousBitBltHookActive;
		static volatile LONG s_finalFlushLogCount = 0;
		LONG logIndex = InterlockedIncrement(&s_finalFlushLogCount);
		if (logIndex <= 40 || (logIndex % 2000 == 0))
			VDebugLog(L"libTDDesk2 GdiFlush final backing bitmap rendered mode=%s bitmapW=%d bitmapH=%d result=%d",
			          usedCustomImage ? L"image" : L"black", bitmapWidth, bitmapHeight, (int)rendered);
	}
	return result;
}

// ---- BitBlt 截屏拦截 ----

BOOL WINAPI Hook_BitBlt(HDC hdc, int x, int y, int cx, int cy,
                        HDC hdcSrc, int x1, int y1, DWORD rop)
{
	HookEngine::DetourScope detourScope;
	if (!fpBitBlt)
		return FALSE;
	// 线程内重入保护:同一线程递归调用 BitBlt 直接透传,避免自嵌套死循环。
	if (bitBltHookActive)
		return fpBitBlt(hdc, x, y, cx, cy, hdcSrc, x1, y1, rop);

	// 强制窗口化：宿主把整帧按 1:1 贴进渲染子窗口时，改写成缩放到客户区。
	// 只在目标是记录在案的渲染子窗口时命中，其余（UI、双缓冲回贴）原样放行。
	if (GuardWindow::TryScaleRenderBlit(hdc, x, y, cx, cy, hdcSrc, x1, y1, rop))
		return TRUE;

	// 快速路径:未启用视频流修改,或正在卸载 —— 纯透传,不做任何额外 GDI 调用,
	// 把对进程内其它 BitBlt(UI 绘制等)的影响降到最低,避免无谓开销与潜在卡死。
	//
	// 电子教室宿主是例外:「禁止教师看屏」时它们的抓屏就是裸 BitBlt（没有极域
	// 那套 LibDeskMonitor/DispFilter 可钩），只拦 DC 会让教师看到真实画面。
	// 拦截范围由下面的 IsScreenCaptureInto 限定在「屏幕 → 内存」，不影响 UI 绘制。
	const bool eduScreenBlock = g_eduHost && !allowMonitor;
	if (g_Unloading || (!g_VideoProps.m_EnableModifyVideoStream && !eduScreenBlock))
		return fpBitBlt(hdc, x, y, cx, cy, hdcSrc, x1, y1, rop);

	// 视频流修改:两种模式
	//  (a) 替换帧模式:有外部替换画面且与捕获尺寸匹配 → 用替换帧 BitBlt(原逻辑)
	//  (b) 图片/纯黑模式:无替换画面 → 自定义图片铺满目标捕获位图，
	//      未配置或绘制失败时回退纯黑。
	//      防破坏学生端 UI:仅当捕获辅助进程(DispcapHelper,基本只做屏幕捕获)对所有
	//      BitBlt 刷黑;学生端主进程(StudentMain)只对与捕获尺寸匹配的 BitBlt 刷黑。
	HDC replacement = NULL;
	bool blackFill = false;
	bool hasSurface = false;
	// 借用判定（"尺寸匹配 + 源是窗口/屏幕 DC"）与"有没有外部画面"必须在同一次取锁内完成：
	// 分开判会出现"借不到 + 不知道要不要刷黑"的错配。
	replacement = g_surface.Borrow(cx, cy, GetObjectType(hdcSrc) == OBJ_DC, &hasSurface);
	if (!replacement && !hasSurface) {
		if (g_customHost) {
			// 通用宿主没有「捕获辅助进程 / 学生端主进程」这层身份信息，不能像极域那样
			// 一刀切刷黑 —— 那会把宿主自己的界面绘制（窗口 DC ← 内存 DC）也一起盖掉。
			// 只认一种形状：**屏幕 DC → 内存 DC 的整块 SRCCOPY**。
			// 判据与 hk42/43/44 共用 GuardWindow::IsScreenCaptureInto：屏幕 DC 既认
			// WindowFromDC == 桌面的窗口 DC，也认 CreateDCW(L"DISPLAY") 出来的显示 DC
			// （后者 WindowFromDC 返回 NULL，只看窗口会把它当内存 DC 放行）。
			// 所以宿主自己的双缓冲、mem→mem 合成、截图之后的 mem→窗口回贴全部放行。
			// ★ 不能用 GetObjectType(hdcSrc) == OBJ_DC 代替：那只说明源是个 DC，
			//   宿主自己的窗口 DC 也满足，替换图会跟着窗口一起被画到屏幕上。
			blackFill = VIsScreenCopyRop(rop) &&
			            GetObjectType(hdc) == OBJ_MEMDC &&
			            GuardWindow::IsScreenCaptureInto(hdcSrc, hdc);
			static volatile LONG s_customCaptureLogCount = 0;
			if (blackFill && InterlockedIncrement(&s_customCaptureLogCount) <= 20)
				VDebugLog(L"Hook_BitBlt custom-host capture cx=%d cy=%d rop=%08X srcDC=%p dstDC=%p",
				          cx, cy, rop, hdcSrc, hdc);
		}
		else if (!captureHelperForwarding)
			blackFill = true;
		else {
			// StudentMain: 仅刷黑"屏幕/窗口 → 内存位图"的捕获,避免误伤 UI(mem→窗口 绘制,目标不是 MEMDC)。
			// 整屏尺寸(视频流预览)与窗口尺寸(打开看:LibDeskMonitor 把源窗口 DC BitBlt 进内存位图)均命中。
			bool isFullScreen = (cx == g_VideoProps.m_Width && cy == g_VideoProps.m_Height);
			if (isFullScreen)
				blackFill = true;
			else if (VIsScreenCopyRop(rop) &&
			         GetObjectType(hdc) == OBJ_MEMDC &&
			         GetObjectType(hdcSrc) == OBJ_DC) {
				blackFill = true;
				VDebugLog(L"Hook_BitBlt blackFill cx=%d cy=%d rop=%08X srcDC=%p dstDC=%p screenToMem=1",
				          cx, cy, rop, hdcSrc, hdc);
			}
		}
	}

	BOOL result;
	if (replacement)
		result = fpBitBlt(hdc, x, y, cx, cy, replacement, x1, y1, rop);
	else if (blackFill) {
		// 只有电子教室宿主走白屏：极域那条线的 blackFill 分支原来画的是
		// 「黑 / 替换图」，改颜色属于行为变更，不能顺手统一。
		if (g_eduHost && !allowMonitor) {
			result = PatBlt(hdc, x, y, cx, cy, WHITENESS);
			static volatile LONG s_eduBlockLogCount = 0;
			if (InterlockedIncrement(&s_eduBlockLogCount) <= 20)
				VDebugLog(L"Hook_BitBlt block-monitor whiteFill cx=%d cy=%d srcDC=%p dstDC=%p result=%d",
				          cx, cy, hdcSrc, hdc, (int)result);
		}
		else {
			if (GetObjectType(hdc) == OBJ_MEMDC && GetObjectType(hdcSrc) == OBJ_DC &&
			    VIsScreenCopyRop(rop)) {
				tlsCaptureBackingDC = hdc;
				tlsCapturePending = true;
				tlsCaptureX = x;
				tlsCaptureY = y;
				tlsCaptureWidth = cx;
				tlsCaptureHeight = cy;
			}
			LONG bitmapWidth = 0, bitmapHeight = 0;
			bool usedCustomImage = false;
			result = VRenderSelectedCaptureBitmap(hdc, x, y, cx, cy, &bitmapWidth, &bitmapHeight, &usedCustomImage);
			static volatile LONG s_backingBitmapLogCount = 0;
			LONG logIndex = InterlockedIncrement(&s_backingBitmapLogCount);
			if (logIndex <= 40 || (logIndex % 2000 == 0))
				VDebugLog(L"Hook_BitBlt backing bitmap rendered mode=%s bitmapW=%d bitmapH=%d dirtyX=%d dirtyY=%d dirtyW=%d dirtyH=%d srcDC=%p dstDC=%p result=%d",
				          usedCustomImage ? L"image" : L"black", bitmapWidth, bitmapHeight,
				          x, y, cx, cy, hdcSrc, hdc, (int)result);
		}
	}
	else
		result = fpBitBlt(hdc, x, y, cx, cy, hdcSrc, x1, y1, rop);

	if (replacement) {
		// 用完了:归还引用;若归零且有待删除的旧 DC,由 Return 内部安全删除
		// (引用计数归零意味着已没有任何线程正在使用该 DC)。
		g_surface.Return();
	}
	return result;
}

void VSetVideoStreamModify(int width, int height, HDC hdcMem, bool enable)
{
	g_VideoProps.m_Width = width;
	g_VideoProps.m_Height = height;
	g_VideoProps.m_EnableModifyVideoStream = enable;

	// 停用或没给 DC ⇒ 清空；给出 DC ⇒ 换新（旧的安全延迟删除）。
	// ★ 与原实现的差异：旧代码在 hdcMem 与当前 DC **相同**时反而置 NULL
	//   （`hdcMem != old` 条件写反了方向），重复设置同一个 DC 会把替换画面丢掉。
	//   这条路径在本仓库从未被调用（主程序不调 VSetVideoStreamModify），
	//   这里按正确语义实现：相同即保持不变。
	g_surface.Set(width, height, (enable && hdcMem) ? hdcMem : NULL);
}

void VSetPulseWindow(HWND hWnd)
{
	g_VideoProps.m_hPulseWnd = hWnd;
}
