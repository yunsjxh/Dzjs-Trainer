#include "HooksCommon.h"
#include "GuardAntiDebug.h"
#include "DzjsTrainerHooks.h"
#include <intrin.h>		// __readgsqword / __readfsdword：读 PEB 用

// 构建标记：日志里要能看出是哪一版在这个宿主里跑。
extern const wchar_t* VHooksBuildTag();

// NtQueryInformationProcess / NtSetInformationThread 都不在 SDK 的导入库里，
// 也不想为了两个原型把 ntdef 全家拖进来：按名字取地址，原型自己写。
// NTSTATUS 一律用 LONG 顶替（>= 0 即成功），和库里其他 ns 写法保持一致。
typedef LONG(NTAPI* fnNtQueryInformationProcess)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef LONG(NTAPI* fnNtSetInformationThread)(HANDLE, ULONG, PVOID, ULONG);

static const ULONG kNtThreadHideFromDebugger = 17;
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

// 把当前线程从调试器里藏起来。藏的是「这条线程」：之后调试器既看不到它，
// 也断不进它的代码。已经藏过再藏一次没有副作用。
static void VHideCurrentThreadFromDebugger()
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
	if (fn) fn(GetCurrentThread(), kNtThreadHideFromDebugger, nullptr, 0);
}

// PEB->NtGlobalFlag 的堆检查位。只有用 gflags 给进程打开「堆尾检查 / 空闲检查 /
// 参数校验」时才会置上，那几条基本只在调试会话里出现。
// 偏移是 Win10/11 上固定的：x64 NtGlobalFlag 在 PEB+0x68，x86 在 PEB+0xBC。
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
	return (flags & 0x70) != 0;   // TAIL_CHECK | FREE_CHECK | VALIDATE_PARAMETERS
}

// 返回 0 表示干净，非 0 是命中的判据编号（日志里用，别改含义）。
static int VAntiDebugProbe()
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
		const LONG status = ntqip(GetCurrentProcess(), kNtProcessDebugObjectHandle,
			&object, sizeof(object), nullptr);
		// 没有调试器时这里返回 STATUS_PORT_NOT_SET，不算命中；只有真拿到调试对象才是。
		if (status == 0 && object) return 5;
	}

	// 硬件断点也要看：调试器把 Dr0..Dr3 指向我们的 detour 就能直接盯着看。
	CONTEXT ctx = {};
	ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
	if (GetThreadContext(GetCurrentThread(), &ctx)) {
		if (ctx.Dr0 || ctx.Dr1 || ctx.Dr2 || ctx.Dr3) return 6;
	}
	return 0;
}

// 走远一点再拆：VUnloadAll 会等 worker 线程退出，而这条巡查本身就在 worker 上，
// 原地调用等于等自己 —— 所以另起一条线程去拆，它不属于 worker 集合。
static DWORD WINAPI VAntiDebugBailThread(LPVOID)
{
	VDebugLog(L"antidebug bail begin");
	const int result = VUnloadAll();
	VDebugLog(L"antidebug bail done result=0x%X", result);
	return 0;
}

void VAntiDebugTick()
{
	if (!loaded) return;

	// 被附着的调试器不会自己走开，5 秒问一次足够；查一遍是几个系统调用。
	static volatile LONG lastTick = 0;
	const DWORD now = GetTickCount();
	const LONG last = lastTick;
	if (last != 0 && now - static_cast<DWORD>(last) < 5000) return;
	lastTick = static_cast<LONG>(now);

	VHideCurrentThreadFromDebugger();

	const int reason = VAntiDebugProbe();
	if (!reason) return;

	// 只拆一次：拆完 hooked 的 detour 已经没了，再进来也没意义。
	static volatile LONG tripped = 0;
	if (InterlockedCompareExchange(&tripped, 1, 0) != 0) return;

	VDebugLog(L"antidebug hit reason=%d pid=%lu tid=%lu build=%s",
		reason, GetCurrentProcessId(), GetCurrentThreadId(), VHooksBuildTag());
	HANDLE thread = CreateThread(nullptr, 0, VAntiDebugBailThread, nullptr, 0, nullptr);
	if (thread) CloseHandle(thread);
	else VDebugLog(L"antidebug bail thread create failed err=%lu", GetLastError());
}
