// ============================================================================
// HookRegistry.cpp —— 全量钩子集的有序注册表
//
// 原来 VInstallHooks 里是 40 多行零散的 `if (VHookAllowed()) hkN = ...`，
// 顺序只存在于源码的书写次序里，改一行就可能悄悄改变 HooksLimit=N 的语义。
// 这里把整套钩子收成一张**按 seq 排序的数据表**：
//   * 每一项显式带域标签、原始指针、detour、安装标记；
//   * InstallFullSet() 只做一遍线性扫描，行为与原实现逐项等价；
//   * CountByDomain() 让四个 guard 模块能报告自己装了几个。
//
// 注意：表**必须保持 hkN 升序**。HooksLimit 是排查「哪个钩子把极域卡死」的
// 二分开关，VHookAllowed() 每次调用自增序号，只有 useLimit=true 的项会消耗
// 一次计数；Action / SkipWithLog 不消耗，与原实现一致。
// ============================================================================
#include "HooksCommon.h"
#include "GuardWindow.h"
#include "GuardProcess.h"
#include "GuardInput.h"
#include "GuardDisplay.h"

namespace {

#define HOOK_ITEM(seq, domain, text, orig, detour, flag) \
	{ seq, HookDomain::domain, L##text, (PVOID*)&(orig), (PVOID)(detour), &(flag), true, HookSpecKind::Install, nullptr }
#define HOOK_IF_ORIGINAL(seq, domain, text, orig, detour, flag) \
	{ seq, HookDomain::domain, L##text, (PVOID*)&(orig), (PVOID)(detour), &(flag), false, HookSpecKind::InstallIfOriginal, nullptr }
#define HOOK_SKIP(seq, domain, flag, text) \
	{ seq, HookDomain::domain, L##text, nullptr, nullptr, &(flag), false, HookSpecKind::SkipWithLog, nullptr }
#define HOOK_ACTION(seq, domain, fn) \
	{ seq, HookDomain::domain, nullptr, nullptr, nullptr, nullptr, false, HookSpecKind::Action, &(fn) }

const HookSpec kFullSet[] = {
	HOOK_ITEM( 1, Window,  "SetWindowPos",              raSetWindowPos,              hkSetWindowPos,              hk1),
	HOOK_ITEM( 2, Window,  "MoveWindow",                raMoveWindow,                hkMoveWindow,                hk2),
	HOOK_ITEM( 3, Window,  "SetForegroundWindow",       raSetForegroundWindow,       hkSetForegroundWindow,       hk3),
	HOOK_ITEM( 4, Window,  "BringWindowToTop",          faBringWindowToTop,          hkBringWindowToTop,          hk4),
	HOOK_ITEM( 5, Process, "DeviceIoControl",           raDeviceIoControl,           hkDeviceIoControl,           hk5),
	HOOK_ITEM( 6, Process, "CreateFileA",               faCreateFileA,               hkCreateFileA,               hk6),
	HOOK_ITEM( 7, Process, "CreateFileW",               faCreateFileW,               hkCreateFileW,               hk7),
	HOOK_ITEM( 8, Input,   "SetWindowsHookExA",         faSetWindowsHookExA,         hkSetWindowsHookExA,         hk8),
	HOOK_ITEM( 9, Window,  "DeferWindowPos",            faDeferWindowPos,            hkDeferWindowPos,            hk9),
	HOOK_ITEM(10, Input,   "SendInput",                 faSendInput,                 hkSendInput,                 hk10),
	HOOK_ITEM(11, Input,   "mouse_event",               famouse_event,               hkmouse_event,               hk11),
	// hk12..hk15 是历史保留位，原实现从未安装，也不消耗 HooksLimit 序号。
	HOOK_ITEM(16, Window,  "SetWindowLongA",            faSetWindowLongA,            hkSetWindowLongA,            hk16),
	HOOK_ITEM(17, Window,  "SetWindowLongW",            faSetWindowLongW,            hkSetWindowLongW,            hk17),
	HOOK_ITEM(18, Window,  "ShowWindow",                faShowWindow,                hkShowWindow,                hk18),
	HOOK_ITEM(19, Process, "ExitWindowsEx",             faExitWindowsEx,             hkExitWindowsEx,             hk19),
	// hk20 / hk21 (ShellExecute*) 在原实现里被注释掉，保持不安装。
	HOOK_ITEM(22, Process, "CreateProcessW",            faCreateProcessW,            hkCreateProcessW,            hk22),
	// DwmEnableComposition 只在模块里真的导出时才装，且原实现不消耗 HooksLimit 序号。
	HOOK_IF_ORIGINAL(23, Display, "DwmEnableComposition", faDwmEnableComposition, hkDwmEnableComposition, hk23),
	HOOK_ITEM(24, Process, "WinExec",                    faWinExec,                   hkWinExec,                   hk24),
	HOOK_ITEM(25, Input,   "CallNextHookEx",            faCallNextHookEx,            hkCallNextHookEx,            hk25),
	HOOK_ITEM(26, Display, "GetWindowDC",               faGetWindowDC,               hkGetWindowDC,               hk26),
	HOOK_ITEM(27, Display, "GetDesktopWindow",          faGetDesktopWindow,          hkGetDesktopWindow,          hk27),
	// JPEG 三层钩插在 hk27 与 hk29 之间；它自己管理 hk28，不消耗 HooksLimit 序号。
	HOOK_ACTION(28, Display, VEnsureJPEGHook),
	HOOK_ITEM(29, Input,   "UnhookWindowsHookEx",       faUnhookWindowsHookEx,       hkUnhookWindowsHookEx,       hk29),
	HOOK_ITEM(30, Process, "CreateProcessA",            faCreateProcessA,            hkCreateProcessA,            hk30),
	HOOK_ITEM(31, Window,  "GetForegroundWindow",       faGetForegroundWindow,       hkGetForegroundWindow,       hk31),
	// hk32 历史保留位。
	HOOK_ITEM(33, Display, "CreateDCW",                 faCreateDCW,                 hkCreateDCW,                 hk33),
	HOOK_ITEM(34, Window,  "EnableMenuItem",           faEnableMenuItem,            hkEnableMenuItem,            hk34),
	HOOK_ITEM(35, Window,  "SetClassLongA",             faSetClassLongA,             hkSetClassLongA,             hk35),
	HOOK_ITEM(36, Window,  "SetClassLongW",             faSetClassLongW,             hkSetClassLongW,             hk36),
	// 这两个消息钩会拦住 DLL 自己的对话框消息、把 UI 线程卡死，原实现显式禁用。
	HOOK_SKIP(37, Process, hk37, "PostMessageW hook disabled to preserve StudentMain stream initialization"),
	HOOK_SKIP(38, Process, hk38, "SendMessageW hook disabled to keep status UI responsive"),
	HOOK_ITEM(39, Process, "TerminateProcess",          faTerminateProcess,          hkTerminateProcess,          hk39),
	HOOK_IF_ORIGINAL(40, Process, "FilterConnectCommunicationPort", faFilterConnectCommunicationPort, hkFilterConnectCommunicationPort, hk40),
	// BitBlt 全量钩会误伤 UI 绘制，帧替换改走 EncodeToJPEGBuffer；minimal 模式才按需装。
	HOOK_SKIP(41, Display, hk41, "BitBlt hook disabled; video replacement uses EncodeToJPEGBuffer"),
	// ---- hk42..hk45：从 R3ShieldCore 移植的四个缺口 ----------------------------
	// 截屏不只走 BitBlt（hk41 还是禁用的）。GetDC(NULL) 之后直接 GetDIBits 读像素、
	// StretchBlt 缩放拷贝、PrintWindow 按窗口抓，三条路都能绕过去。
	// 前置判据见 GuardWindow.cpp 的 IsScreenCaptureInto / IsScreenDibSource：
	// 源 DC 得是桌面（窗口 DC 或 CreateDCW(L"DISPLAY") 的显示 DC），且目的端是内存 DC；
	// 内存 DC 全部放行，所以不会误伤极域自己的界面绘制。
	HOOK_ITEM(42, Display, "PrintWindow",               faPrintWindow,               hkPrintWindow,               hk42),
	HOOK_ITEM(43, Display, "GetDIBits",                 faGetDIBits,                 hkGetDIBits,                 hk43),
	HOOK_ITEM(44, Display, "StretchBlt",                faStretchBlt,                hkStretchBlt,                hk44),
	// 原来只钩了 A 版，实际调用方绝大多数走 W 版。
	HOOK_ITEM(45, Input,   "SetWindowsHookExW",         faSetWindowsHookExW,         hkSetWindowsHookExW,         hk45),
	// ---- hk46..hk52：关机拦截 ----------------------------------------------
	// hk19 的 ExitWindowsEx 是老的「拦截结束进程」开关（ProhibitKillProcess，
	// 默认关，只记录）。教师端真发关机时带 EWX_FORCE，主程序那边
	// WM_QUERYENDSESSION 的否决会被忽略 —— 所以必须在发起方进程里挡。
	// 这一组由 blockShutdown 控制，默认开，与 ProhibitKillProcess 无关。
	// advapi32 的四个必有；ntdll 的三个按导出情况装（见 GetProcAddress 段）。
	HOOK_ITEM(46, Process, "InitiateSystemShutdownExW", faInitiateSystemShutdownExW, hkInitiateSystemShutdownExW, hk46),
	HOOK_ITEM(47, Process, "InitiateSystemShutdownExA", faInitiateSystemShutdownExA, hkInitiateSystemShutdownExA, hk47),
	HOOK_ITEM(48, Process, "InitiateSystemShutdownW",   faInitiateSystemShutdownW,   hkInitiateSystemShutdownW,   hk48),
	HOOK_ITEM(49, Process, "InitiateSystemShutdownA",   faInitiateSystemShutdownA,   hkInitiateSystemShutdownA,   hk49),
	HOOK_IF_ORIGINAL(50, Process, "NtShutdownSystem",       faNtShutdownSystem,     hkNtShutdownSystem,     hk50),
	HOOK_IF_ORIGINAL(51, Process, "NtSetSystemPowerState",  faNtSetSystemPowerState, hkNtSetSystemPowerState, hk51),
	HOOK_IF_ORIGINAL(52, Process, "NtInitiatePowerAction",  faNtInitiatePowerAction, hkNtInitiatePowerAction, hk52),
	// ---- hk53..hk57：光标与输入封锁 ------------------------------------------
	// 把极域的键鼠钩子拒掉之后，光标还是可能消失：ShowCursor(FALSE)、
	// ClipCursor 钉住指针、SetCursorPos 反复拽回、BlockInput 堵输入、SetCursor(NULL)
	// 藏形状，这五条都不经过 SetWindowsHookEx。allowControl 关（默认）时一律不生效，
	// 卸载时由 VRestoreInputState 复位。
	HOOK_ITEM(53, Input,   "ShowCursor",                faShowCursor,                hkShowCursor,                hk53),
	HOOK_ITEM(54, Input,   "ClipCursor",                faClipCursor,                hkClipCursor,                hk54),
	HOOK_ITEM(55, Input,   "SetCursorPos",              faSetCursorPos,              hkSetCursorPos,              hk55),
	HOOK_ITEM(56, Input,   "BlockInput",                faBlockInput,                hkBlockInput,                hk56),
	HOOK_ITEM(57, Input,   "SetCursor",                 faSetCursor,                 hkSetCursor,                 hk57),
	// ---- hk58..hk62：同一套判据的底层入口（win32u，Win7 退到 user32） ----------
	// user32 那五个在 Win10 上只是转发壳，直接调 NtUser* 的照样能藏光标。
	// 任一导出缺失时对应项跳过，HooksLimit 序号仍然按表消耗，行为一致。
	HOOK_IF_ORIGINAL(58, Input, "NtUserShowCursor",     faNtUserShowCursor,     hkNtUserShowCursor,     hk58),
	HOOK_IF_ORIGINAL(59, Input, "NtUserClipCursor",     faNtUserClipCursor,     hkNtUserClipCursor,     hk59),
	HOOK_IF_ORIGINAL(60, Input, "NtUserSetCursorPos",   faNtUserSetCursorPos,   hkNtUserSetCursorPos,   hk60),
	HOOK_IF_ORIGINAL(61, Input, "NtUserBlockInput",     faNtUserBlockInput,     hkNtUserBlockInput,     hk61),
	HOOK_IF_ORIGINAL(62, Input, "NtUserSetCursor",      faNtUserSetCursor,      hkNtUserSetCursor,      hk62),
	// ---- hk63：退出留痕 ------------------------------------------------------
	// 伽卡他卡（Smonitor.exe）注入后两分钟静默消失，日志里一条记录都没有、
	// 也没有卸载调用。加这一条不是为了拦，是为了下次能写出「谁让它退的、退出码多少」。
	HOOK_ITEM(63, Process, "ExitProcess",               faExitProcess,               hkExitProcess,               hk63),
	// ---- hk64：跨进程藏桌面 --------------------------------------------------
	// 同步的 ShowWindow 要等对方窗口线程，跨进程隐藏别人的桌面更常走这一条。
	// 「小窗后面一片黑」就是桌面被藏了，这条以前完全没设防。
	HOOK_IF_ORIGINAL(64, Window, "ShowWindowAsync",     faShowWindowAsync,           hkShowWindowAsync,           hk64),
	// ---- hk65：64 位宿主的样式入口 --------------------------------------------
	// SetWindowLongPtrW 在 x64 上是独立导出，SetWindowLongW 拦不到它。宿主恢复
	// 自己那套样式（WS_POPUP / WS_EX_TOOLWINDOW，没有 WS_THICKFRAME）走的正是这条，
	// 结果就是边框忽有忽无、拖不动。32 位没有这个导出，InstallIfOriginal 自动跳过。
	HOOK_IF_ORIGINAL(65, Window, "SetWindowLongPtrW",   faSetWindowLongPtrW,         hkSetWindowLongPtrW,         hk65),
	// ---- hk66：shell 的「不可用」那一半 ---------------------------------------
	// Veyon 的 setSystemUiState(false) 是 `ShowWindow(SW_HIDE)` + `EnableWindow(FALSE)`
	// 成对做的。前半条 hk18/hk64 早就挡掉了，后半条一直没有 —— 于是任务栏留在屏幕上
	// 却点不动、开始菜单打不开，看上去比直接藏还糟。挡掉「关」这一半，两条调用整体
	// 就没作用了，也不用再靠 1.2 秒的巡查事后补救（宿主进程一退，巡查就没机会了）。
	HOOK_IF_ORIGINAL(66, Window, "EnableWindow",         faEnableWindow,              hkEnableWindow,              hk68),
	// ---- hk67：宿主鼠标捕获 --------------------------------------------------
	// Veyon LockWidget 的 grabMouse() = SetCapture。窗口化之后这个捕获还留在
	// 锁屏窗口上：鼠标消息不按命中测试走，别的窗口悬停不高亮、点按钮没反应，
	// 表现就是「鼠标在、但点不动」。窗口化生效后直接拒掉宿主窗口的捕获请求。
	HOOK_IF_ORIGINAL(67, Window, "SetCapture",           faSetCapture,                hkSetCapture,                hk69),
	// ---- hk70/hk71：InitiateShutdown -----------------------------------------
	// Veyon 的 WindowsCoreFunctions::powerDown()/reboot() 调的是 advapi32 的
	// InitiateShutdown，不是老的 InitiateSystemShutdownEx*。参数带
	// SHUTDOWN_FORCE_OTHERS|SHUTDOWN_FORCE_SELF，不会弹确认框也不听否决，
	// 必须和上面七条一样在发起方进程里直接返回失败。
	HOOK_IF_ORIGINAL(68, Process, "InitiateShutdownW",   faInitiateShutdownW,   hkInitiateShutdownW,   hk70),
	HOOK_IF_ORIGINAL(69, Process, "InitiateShutdownA",   faInitiateShutdownA,   hkInitiateShutdownA,   hk71),
};

const size_t kFullSetCount = sizeof(kFullSet) / sizeof(kFullSet[0]);

} // namespace

namespace HookRegistry {

// [CustomInject] Mode=minimal 时，通用宿主跳过极域专属钩子：
//   * 整个 Display 域（JPEG / DXGI / DC 捕获），普通进程里没有这些模块；
//   * Process 域里会干扰普通程序正常行为的驱动通信、远程运行白名单、关机/结束进程拦截。
// 只在 g_customHost 模式下生效，极域进程的 34 项表与 HooksLimit 语义完全不变。
bool CustomHostSkip(const HookSpec& s)
{
	if (s.domain == HookDomain::Display) return true;
	if (s.domain != HookDomain::Process) return false;
	switch (s.seq) {
	case 5:  case 6:  case 7:   // DeviceIoControl / CreateFileA/W（极域驱动通信）
	case 19:                    // ExitWindowsEx（阻止远程关机）
	case 46: case 47: case 48: case 49: case 50: case 51: case 52:
	case 68: case 69:           // 关机拦截（InitiateSystemShutdown* / Nt* / InitiateShutdown*）——
	                            // 用户明确注入的第三方进程不该被挡关机
	case 22: case 24: case 30:  // CreateProcessW / WinExec / CreateProcessA 白名单
	case 39: case 40:           // TerminateProcess / FilterConnectCommunicationPort
		return true;
	default:
		return false;
	}
}

void InstallFullSet()
{
	for (size_t i = 0; i < kFullSetCount; ++i)
	{
		const HookSpec& s = kFullSet[i];
		if (g_customHookMinimal && CustomHostSkip(s)) continue;
		// 排查开关：整域跳过。伽卡他卡这类「注入后自己崩」的宿主先停显示域，
		// 不动其它域，一轮就能判断是不是抓屏替换把它弄死的。
		if (g_skipDisplayHooks && s.domain == HookDomain::Display) continue;
		switch (s.kind)
		{
		case HookSpecKind::Action:
			if (s.action) s.action();
			break;

		case HookSpecKind::SkipWithLog:
			if (s.flag) *s.flag = 0;
			if (s.name) VDebugLog(L"%s", s.name);
			break;

		case HookSpecKind::InstallIfOriginal:
			// 模块未导出该 API 时静默跳过，且**不**消耗 HooksLimit 序号（原实现如此）。
			if (!s.original || !*s.original) break;
			// fall through
		case HookSpecKind::Install:
			if (s.useLimit && !VHookAllowed()) break;
			if (s.flag) *s.flag = VSetHookLogged(s.name, s.original, s.detour);
			break;
		}
	}
}

int CountByDomain(HookDomain domain)
{
	int count = 0;
	for (size_t i = 0; i < kFullSetCount; ++i)
	{
		const HookSpec& s = kFullSet[i];
		if (s.domain == domain && s.flag && *s.flag) ++count;
	}
	return count;
}

int TotalInstalled()
{
	int count = 0;
	for (size_t i = 0; i < kFullSetCount; ++i)
		if (kFullSet[i].flag && *kFullSet[i].flag) ++count;
	return count;
}

} // namespace HookRegistry

namespace GuardWindow  { int HookCount() { return HookRegistry::CountByDomain(Domain); } }
namespace GuardProcess { int HookCount() { return HookRegistry::CountByDomain(Domain); } }
namespace GuardInput   { int HookCount() { return HookRegistry::CountByDomain(Domain); } }
namespace GuardDisplay { int HookCount() { return HookRegistry::CountByDomain(Domain); } }
