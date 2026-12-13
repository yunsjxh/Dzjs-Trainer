#include "stdafx.h"
#include "AntiDebug.h"
#include "Logger.h"
#include <intrin.h>		// __readgsqword / __readfsdword：读 PEB 用

extern LoggerInternal* currentLogger;

// 窗口类是 UI 侧写死的那个（DzjsTrainerUI/MainWindow.h 的 MAIN_WND_CLS_NAME）。
// 这里不 include UI 的头：主程序只认类名字符串，和钩子那边查自己窗口是一个做法。
static const wchar_t kMainWindowClass[] = L"DzjsTrainerNativeWindow";

typedef LONG(NTAPI* fnNtQueryInformationProcess)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef LONG(NTAPI* fnNtSetInformationThread)(HANDLE, ULONG, PVOID, ULONG);

static const ULONG kNtProcessDebugPort = 7;
static const ULONG kNtProcessDebugObjectHandle = 0x1E;

static fnNtQueryInformationProcess VNtQueryInfoProcess()
{
	static fnNtQueryInformationProcess fn = nullptr;
	static bool tried = false;
	if (!tried) {
		tried = true;
		HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		if (ntdll)
			fn = reinterpret_cast<fnNtQueryInformationProcess>(
				GetProcAddress(ntdll, "NtQueryInformationProcess"));
	}
	return fn;
}

// 这条线程不从调试器里露头。藏完之后调试器既看不到它、也断不进它的代码，
// 检测点本身不会成为「先断在这里，再改返回值」的入口。
static void VHideThreadFromDebugger()
{
	static fnNtSetInformationThread fn = nullptr;
	static bool tried = false;
	if (!tried) {
		tried = true;
		HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		if (ntdll)
			fn = reinterpret_cast<fnNtSetInformationThread>(
				GetProcAddress(ntdll, "NtSetInformationThread"));
	}
	if (fn) fn(GetCurrentThread(), 17 /* ThreadHideFromDebugger */, nullptr, 0);
}

// PEB->NtGlobalFlag 的堆检查位（gflags 给进程打开堆尾检查/空闲检查/参数校验时置位）。
// x64 在 PEB+0x68，x86 在 PEB+0xBC。
static bool VHeapDebugFlagsSet()
{
#ifdef _WIN64
	const BYTE* peb = reinterpret_cast<const BYTE*>(__readgsqword(0x60));
	if (!peb) return false;
	const DWORD flags = *reinterpret_cast<const DWORD*>(peb + 0x68);
#else
	const BYTE* peb = reinterpret_cast<const BYTE*>(__readfsdword(0x30));
	if (!peb) return false;
	const DWORD flags = *reinterpret_cast<const DWORD*>(peb + 0xBC);
#endif
	return (flags & 0x70) != 0;
}

// 0 = 干净，非 0 = 命中的判据编号（写进日志，排查时对得上）。
static int VProbeDebugger()
{
	if (IsDebuggerPresent()) return 1;

	BOOL remote = FALSE;
	if (CheckRemoteDebuggerPresent(GetCurrentProcess(), &remote) && remote) return 2;

	if (VHeapDebugFlagsSet()) return 3;

	const fnNtQueryInformationProcess ntqip = VNtQueryInfoProcess();
	if (ntqip) {
		ULONG_PTR port = 0;
		if (ntqip(GetCurrentProcess(), kNtProcessDebugPort, &port, sizeof(port), nullptr) >= 0 && port)
			return 4;

		HANDLE object = nullptr;
		// 没被调试时返回 STATUS_PORT_NOT_SET，只有真拿到调试对象才算命中。
		if (ntqip(GetCurrentProcess(), kNtProcessDebugObjectHandle, &object, sizeof(object), nullptr) == 0
			&& object)
			return 5;
	}

	CONTEXT ctx = {};
	ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
	if (GetThreadContext(GetCurrentThread(), &ctx)
		&& (ctx.Dr0 || ctx.Dr1 || ctx.Dr2 || ctx.Dr3))
		return 6;

	return 0;
}

// 走正常退出这条路：给主窗口投一条 WM_CLOSE，让它按平时的流程销毁 —
// 这样驱动卸载、自保护解除、仓库清理都会照常跑完。等不到就硬退：
// 被调试的进程停在某个断点上时，WM_CLOSE 可能永远不会被处理。
static void VExitAfterDebuggerDetected(int reason)
{
	if (currentLogger)
		currentLogger->LogError(L"AntiDebug: debugger detected reason=%d pid=%lu", reason, GetCurrentProcessId());

	HWND wnd = FindWindowW(kMainWindowClass, nullptr);
	if (wnd) {
		PostMessageW(wnd, WM_CLOSE, 0, 0);
		for (int i = 0; i < 50 && IsWindow(wnd); ++i)
			Sleep(200);
	}
	ExitProcess(0);
}

static DWORD WINAPI VAntiDebugThread(LPVOID)
{
	VHideThreadFromDebugger();
	for (;;) {
		Sleep(5000);
		const int reason = VProbeDebugger();
		if (reason) VExitAfterDebuggerDetected(reason);
	}
	return 0;
}

void StartAntiDebugMonitor()
{
	// ini 在 exe 旁边，和 App 用的是同一份（App 只是把扩展名换成 .ini）。
	WCHAR path[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, path, _countof(path));
	WCHAR* dot = wcsrchr(path, L'.');
	if (dot && !wcschr(dot, L'\\')) *dot = L'\0';
	wcscat_s(path, L".ini");

	// 默认开。自己上机排障时在 ini 里写 AntiDebug=0。
	if (GetPrivateProfileIntW(L"JTSettings", L"AntiDebug", 1, path) == 0) {
		if (currentLogger) currentLogger->LogInfo(L"AntiDebug: disabled by ini");
		return;
	}

	HANDLE thread = CreateThread(nullptr, 0, VAntiDebugThread, nullptr, 0, nullptr);
	if (thread) CloseHandle(thread);
	else if (currentLogger) currentLogger->LogWarn(L"AntiDebug: thread create failed err=%lu", GetLastError());
}
