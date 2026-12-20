#include "HooksCommon.h"
#include "GuardProcess.h"
#include <intrin.h>

// ===== GuardProcess ============================================================
// 从 DzjsTrainerHooks.cpp 机械迁出，函数体逐字节保持原样。

// 把地址翻成模块名。排查「宿主自己没了」时，光有一个返回地址没用 ——
// 得知道那一跳是从宿主自己、还是从某个系统 DLL 出来的。
void VLogAddressModule(const wchar_t* tag, PVOID address)
{
	WCHAR path[MAX_PATH] = L"-";
	HMODULE mod = NULL;
	if (address && GetModuleHandleExW(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(address), &mod) && mod)
	{
		GetModuleFileNameW(mod, path, _countof(path));
	}
	VDebugLog(L"%s address=%p module=%s", tag, address, path);
}

// 设备句柄认不出是谁。极域锁键盘有一条完全不经过用户态钩子的路：学生端对
// `\\.\TDKeybd`（键盘过滤驱动）发 IOCTL，驱动在内核里把键吞掉。那种锁
// SetWindowsHookEx / BlockInput 一概管不着，只能从设备访问上做文章，所以
// 日志里得看得出这条 IOCTL 打给了哪个设备。解析只在开头几条上做：热路径上
// 每次 DeviceIoControl 都去查一遍不划算。
static void VDeviceNameOf(HANDLE hDevice, WCHAR* out, int cch)
{
	lstrcpynW(out, L"-", cch);
	if (!hDevice || hDevice == INVALID_HANDLE_VALUE) return;
	if (hDevice == hDeviceTDKeybd) { lstrcpynW(out, L"\\Device\\TDKeybd", cch); return; }
	if (hDevice == hDeviceTDProcHook) { lstrcpynW(out, L"\\Device\\TDProcHook", cch); return; }
	if (hDevice == hDeviceTDNetFilter) { lstrcpynW(out, L"\\Device\\TDNetFilter", cch); return; }
	// GetFinalPathNameByHandle 自己可能发 IOCTL。重入进来再解析就会一直套下去。
	static volatile LONG busy = 0;
	if (InterlockedCompareExchange(&busy, 1, 0) != 0) return;
	WCHAR name[MAX_PATH] = {};
	const DWORD n = GetFinalPathNameByHandleW(hDevice, name, _countof(name), VOLUME_NAME_NT);
	if (n > 0 && n < _countof(name)) lstrcpynW(out, name, cch);
	InterlockedExchange(&busy, 0);
}

// 这个句柄是不是 `\Device\TDKeybd`。GetFinalPathNameByHandle 只认文件句柄，
// 设备句柄它直接失败，所以上面那套名字解析对宿主自己的设备句柄是空的。
// 这里走 ntdll 的 NtQueryObject(ObjectNameInformation)，拿到的就是对象名。
// 只查前 32 个不同句柄：个别句柄（管道）上这个调用会阻塞，不能让它进
// DeviceIoControl 的热路径反复跑；命中结果按句柄记下来，之后直接查表。
typedef LONG (NTAPI *fnNtQueryObject_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);

struct VObjectName {
	USHORT Length;
	USHORT MaximumLength;
	PWCHAR Buffer;
};

static bool VHandleIsTDKeybd(HANDLE hDevice)
{
	if (!hDevice || hDevice == INVALID_HANDLE_VALUE) return false;
	if (hDeviceTDKeybd && hDevice == hDeviceTDKeybd) return true;

	static SRWLOCK lock = SRWLOCK_INIT;
	static HANDLE seen[32] = {};
	static bool   verdict[32] = {};
	static int    seenCount = 0;

	AcquireSRWLockShared(&lock);
	for (int i = 0; i < seenCount; ++i) {
		if (seen[i] == hDevice) {
			const bool known = verdict[i];
			ReleaseSRWLockShared(&lock);
			return known;
		}
	}
	ReleaseSRWLockShared(&lock);

	bool found = false;
	static fnNtQueryObject_t pNtQueryObject = nullptr;
	if (!pNtQueryObject) {
		HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		if (ntdll) pNtQueryObject = reinterpret_cast<fnNtQueryObject_t>(GetProcAddress(ntdll, "NtQueryObject"));
	}
	if (pNtQueryObject) {
		// ObjectNameInformation = 1。返回缓冲是 UNICODE_STRING，名字本体跟在结构后面。
		BYTE buf[sizeof(VObjectName) + 260 * sizeof(WCHAR)] = {};
		ULONG needed = 0;
		if (pNtQueryObject(hDevice, 1, buf, sizeof(buf), &needed) >= 0) {
			const VObjectName* name = reinterpret_cast<const VObjectName*>(buf);
			if (name->Buffer && name->Length >= 8) {
				WCHAR text[64] = {};
				size_t chars = name->Length / sizeof(WCHAR);
				if (chars > _countof(text) - 1) chars = _countof(text) - 1;
				memcpy(text, name->Buffer, chars * sizeof(WCHAR));
				found = StrStrIW(text, L"TDKeybd") != nullptr;
			}
		}
	}

	AcquireSRWLockExclusive(&lock);
	if (seenCount < _countof(seen)) {
		seen[seenCount] = hDevice;
		verdict[seenCount] = found;
		++seenCount;
	}
	ReleaseSRWLockExclusive(&lock);
	return found;
}

BOOL WINAPI hkDeviceIoControl(HANDLE hDevice, DWORD dwIoControlCode, LPVOID lpInBuffer, DWORD nInBufferSize, LPVOID lpOutBuffer, DWORD nOutBufferSize, LPDWORD lpBytesReturned,  LPOVERLAPPED lpOverlapped) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkDeviceIoControl");
	// 键盘过滤驱动单独一路，跟「拦截极域驱动访问」无关。极域在 TDKeybd 内核里
	// 设的那面标志，SetWindowsHookEx 和 BlockInput 一概够不着；宿主往往在注入前
	// 就把设备开了，挡 CreateFile 也来不及。只能让这条 IOCTL 永远改不动它。
	// 返回成功而不是失败：失败会让宿主反复重试，严重的直接弹框、停广播。
	if (loaded && blockKeyboardLock && !VKeyboardUnlockInProgress() && !VKeyboardRelaxed()
		&& VHandleIsTDKeybd(hDevice)) {
		static volatile LONG kbdIoctlCount = 0;
		const LONG n = InterlockedIncrement(&kbdIoctlCount);
		if (n <= 8 || (n % 64) == 0)
			VRecordBlock(L"DeviceIoControl", L"TDKeybd code=0x%lX swallowed #%ld", dwIoControlCode, n);
		if (lpOutBuffer && nOutBufferSize) ZeroMemory(lpOutBuffer, nOutBufferSize);
		if (lpBytesReturned) *lpBytesReturned = 0;
		SetLastError(ERROR_SUCCESS);
		return TRUE;
	}
	// 只记录：没打开「拦截极域驱动访问」时一律放行。
	if (!blockDriverAccess) {
		WCHAR devName[64] = L"-";
		static volatile LONG devLogCount = 0;
		if (InterlockedIncrement(&devLogCount) <= 24) VDeviceNameOf(hDevice, devName, _countof(devName));
		VRecordHook(L"DeviceIoControl", L"device=%p name=%s code=0x%lX", hDevice, devName, dwIoControlCode);
		return raDeviceIoControl(hDevice, dwIoControlCode, lpInBuffer, nInBufferSize, lpOutBuffer, nOutBufferSize, lpBytesReturned, lpOverlapped);
	}
	if (hDeviceTDKeybd) {
		if (hDevice == hDeviceTDKeybd) {
			SetLastError(ERROR_ACCESS_DENIED);
			return FALSE;
		}
	}
	if (hDeviceTDProcHook) {
		if (hDevice == hDeviceTDProcHook) {
			SetLastError(ERROR_ACCESS_DENIED);
			return FALSE;
		}
	}
	if (hDeviceTDNetFilter) {
		// 极域靠 TDNetFilter 连教师端。allowAllRunOp 为真（界面上「拦截远程运行程序」是关的）
		// 表示不干预远程行为，此时必须放行 —— 否则极域连不上教师端，界面会卡死。
		// 原先这里无条件挡掉，全量集一装就必然出问题。
		if (!allowAllRunOp && hDevice == hDeviceTDNetFilter) {
			SetLastError(ERROR_ACCESS_DENIED);
			return FALSE;
		}
	}
	return raDeviceIoControl(hDevice, dwIoControlCode, lpInBuffer, nInBufferSize, lpOutBuffer, nOutBufferSize, lpBytesReturned, lpOverlapped);
}

// Veyon 的键鼠锁默认走 Interception 内核过滤驱动（UseInterceptionDriver=true）：
// 在 veyon-worker 里打开 \\.\interceptionNN，然后在内核里把物理键鼠事件全裁掉，
// 完全不经过用户态钩子（WH_KEYBOARD_LL / EnableWindow / 释放 capture 全碰不到）。
// 而 CreateFile 一旦失败，WindowsInputDeviceFunctions::enableInterception 会退回
// SetWindowsHookEx(WH_KEYBOARD_LL)，那条在 GuardInput 里已经被拒。所以把设备打开
// 挡住，内核和用户态两条路就都断了。设备名是 \\.\interception00..NN，大小写不敏感。
static bool VIsInterceptionDeviceW(LPCWSTR name)
{
	static const wchar_t kPrefix[] = L"\\\\.\\interception";
	return name && _wcsnicmp(name, kPrefix, _countof(kPrefix) - 1) == 0;
}

static bool VIsInterceptionDeviceA(LPCSTR name)
{
	static const char kPrefix[] = "\\\\.\\interception";
	return name && _strnicmp(name, kPrefix, sizeof(kPrefix) - 1) == 0;
}

HANDLE WINAPI hkCreateFileA(LPCSTR lpFileName,  DWORD dwDesiredAccess, DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes, HANDLE hTemplateFile ) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkCreateFileA");
	if (loaded && blockKeyboardLock && VIsInterceptionDeviceA(lpFileName)) {
		static volatile LONG interceptionBlockA = 0;
		const LONG n = InterlockedIncrement(&interceptionBlockA);
		if (n <= 8 || (n % 64) == 0)
			VRecordBlock(L"CreateFileA", L"interception device %S swallowed #%ld", lpFileName, n);
		SetLastError(ERROR_ACCESS_DENIED);
		return INVALID_HANDLE_VALUE;
	}
	if (!blockDriverAccess) {
		VRecordHook(L"CreateFileA", L"name=%S", lpFileName ? lpFileName : "");
		return faCreateFileA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
	}
	if (loaded)
	{
		if (StringHlp::StrEqualA(lpFileName, "\\\\.\\TDKeybd")) {
			SetLastError(ERROR_ACCESS_DENIED);
			return INVALID_HANDLE_VALUE;
		}
		if (StringHlp::StrEqualA(lpFileName, "\\\\.\\TDProcHook")) {
			SetLastError(ERROR_ACCESS_DENIED);
			return INVALID_HANDLE_VALUE;
		}
		if (!allowAllRunOp && StringHlp::StrEqualA(lpFileName, "\\\\.\\TDNetFilter")) {
			// 极域靠 TDNetFilter 连教师端；allowAllRunOp 为真时必须放行，否则会卡死。
			SetLastError(ERROR_ACCESS_DENIED);
			return INVALID_HANDLE_VALUE;
		}
	}
	return faCreateFileA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

HANDLE WINAPI hkCreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess,  DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes, HANDLE hTemplateFile) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkCreateFileW");
	if (loaded && blockKeyboardLock && VIsInterceptionDeviceW(lpFileName)) {
		static volatile LONG interceptionBlockW = 0;
		const LONG n = InterlockedIncrement(&interceptionBlockW);
		if (n <= 8 || (n % 64) == 0)
			VRecordBlock(L"CreateFileW", L"interception device %s swallowed #%ld", lpFileName, n);
		SetLastError(ERROR_ACCESS_DENIED);
		return INVALID_HANDLE_VALUE;
	}
	if (!blockDriverAccess) {
		VRecordHook(L"CreateFileW", L"name=%s", lpFileName ? lpFileName : L"");
		return faCreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
	}
	if (loaded)
	{
		if (StringHlp::StrEqualW(lpFileName, L"\\\\.\\TDKeybd")) {
			SetLastError(ERROR_ACCESS_DENIED);
			return INVALID_HANDLE_VALUE;
		}
		if (StringHlp::StrEqualW(lpFileName, L"\\\\.\\TDProcHook")) {
			SetLastError(ERROR_ACCESS_DENIED);
			return INVALID_HANDLE_VALUE;
		}
		if (!allowAllRunOp && StringHlp::StrEqualW(lpFileName, L"\\\\.\\TDNetFilter")) {
			// 同上：allowAllRunOp 为真（不干预远程行为）时不能挡极域的网络过滤驱动。
			SetLastError(ERROR_ACCESS_DENIED);
			return INVALID_HANDLE_VALUE;
		}
	}
	return faCreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

// ---- 关机拦截 ---------------------------------------------------------------
// 为什么要在发起方进程里挡：极域教师端发关机走的是 ExitWindowsEx(带
// EWX_FORCE) 或 InitiateSystemShutdownEx(bForceAppsClosed=TRUE)。这两条路都会
// 先广播 WM_QUERYENDSESSION 问一圈应用，但**不理会否决**，直接强制结束进程。
// 主程序那边返回 FALSE 只是让日志里多一行 Blocked，机器照样关 —— 这就是
// 2026-11-21 那次「拦截没成功」的全部原因。想真拦住，只能在调用的源头返回失败。
//
// EWX_LOGOFF 的值是 0，不能用位测试判断「是不是注销」：先看有没有
// 关机/重启/断电位，都没有才是注销。
constexpr LONG kStatusAccessDenied = static_cast<LONG>(0xC0000022u);

static bool ShutdownLikeFlags(UINT flags)
{
	return (flags & (EWX_SHUTDOWN | EWX_REBOOT | EWX_POWEROFF | EWX_HYBRID_SHUTDOWN)) != 0;
}

// POWER_ACTION：2=Sleep 3=Hibernate 4=Shutdown 5=ShutdownReset 6=ShutdownOff。
// 只挡 4..6 —— 休眠和睡眠不是「关机」，挡了反而是毛病。
static bool ShutdownLikePowerAction(ULONG action)
{
	return action >= 4 && action <= 6;
}

BOOL WINAPI hkExitWindowsEx(UINT uFlags, DWORD dwReason) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkExitWindowsEx");
	// blockShutdown 与 ProhibitKillProcess 是两件事，见 HooksCommon.h 的说明。
	if (loaded && blockShutdown) {
		const bool shutdownLike = ShutdownLikeFlags(uFlags);
		VDebugLog(L"BLOCK ExitWindowsEx flags=0x%X reason=0x%lX logoff=%d", uFlags, dwReason, shutdownLike ? 0 : 1);
		VNotifyShutdownBlocked(shutdownLike ? L"ExitWindowsEx" : L"ExitWindowsEx(注销)");
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	// 只记录：没打开「阻止远程结束进程 / 关机」时直接放行，也不弹确认框。
	if (!ProhibitKillProcess) {
		VRecordHook(L"ExitWindowsEx", L"flags=0x%X", uFlags);
		return faExitWindowsEx(uFlags, dwReason);
	}
	const wchar_t* op = L"";
	if((uFlags & EWX_POWEROFF) == EWX_POWEROFF) op = L"关闭您的计算机";
	else if ((uFlags & EWX_REBOOT) == EWX_REBOOT) op = L"重启您的计算机";
	else if ((uFlags & EWX_LOGOFF) == EWX_LOGOFF) op = L"注销您的计算机";
	wchar_t str[64];
	swprintf_s(str, L"教室软件试图%s，是否允许它继续操作？", op);
	if (MessageBox(NULL, str, L"Dzjs Trainer - 防护警告", MB_ICONEXCLAMATION | MB_YESNO) == IDYES) 
		return faExitWindowsEx(uFlags, dwReason);
	SetLastError(ERROR_ACCESS_DENIED);
	return FALSE;
}

// Veyon 的电源控制走的是 InitiateShutdown（advapi32，Vista 起的新入口），
// 不是老的 InitiateSystemShutdownEx*：veyon-worker 里
// WindowsCoreFunctions::powerDown()/reboot() 带 SHUTDOWN_FORCE_OTHERS|FORCE_SELF，
// 直接跳过长关机对话框和 WM_QUERYENDSESSION 否决。老的七条钩子一条都碰不到它。
BOOL WINAPI hkInitiateShutdownW(LPWSTR lpMachineName, LPWSTR lpMessage, DWORD dwGracePeriod, DWORD dwShutdownFlags, DWORD dwReason) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkInitiateShutdownW");
	if (loaded && blockShutdown) {
		const bool reboot = (dwShutdownFlags & SHUTDOWN_RESTART) != 0;
		VDebugLog(L"BLOCK InitiateShutdownW machine=%s grace=%lu flags=0x%lX reason=0x%lX",
			lpMachineName && lpMachineName[0] ? lpMachineName : L"(local)", dwGracePeriod, dwShutdownFlags, dwReason);
		VNotifyShutdownBlocked(reboot ? L"InitiateShutdownW(重启)" : L"InitiateShutdownW");
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return faInitiateShutdownW ? faInitiateShutdownW(lpMachineName, lpMessage, dwGracePeriod, dwShutdownFlags, dwReason) : FALSE;
}

BOOL WINAPI hkInitiateShutdownA(LPSTR lpMachineName, LPSTR lpMessage, DWORD dwGracePeriod, DWORD dwShutdownFlags, DWORD dwReason) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkInitiateShutdownA");
	if (loaded && blockShutdown) {
		const bool reboot = (dwShutdownFlags & SHUTDOWN_RESTART) != 0;
		VDebugLog(L"BLOCK InitiateShutdownA machine=%S grace=%lu flags=0x%lX reason=0x%lX",
			lpMachineName && lpMachineName[0] ? lpMachineName : "(local)", dwGracePeriod, dwShutdownFlags, dwReason);
		VNotifyShutdownBlocked(reboot ? L"InitiateShutdownA(重启)" : L"InitiateShutdownA");
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return faInitiateShutdownA ? faInitiateShutdownA(lpMachineName, lpMessage, dwGracePeriod, dwShutdownFlags, dwReason) : FALSE;
}

BOOL WINAPI hkInitiateSystemShutdownExW(LPWSTR lpMachineName, LPWSTR lpMessage, DWORD dwTimeout, BOOL bForceAppsClosed, BOOL bRebootAfterShutdown, DWORD dwReason) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkInitiateSystemShutdownExW");
	if (loaded && blockShutdown) {
		VDebugLog(L"BLOCK InitiateSystemShutdownExW machine=%s force=%d reboot=%d",
			lpMachineName && lpMachineName[0] ? lpMachineName : L"(local)", bForceAppsClosed, bRebootAfterShutdown);
		VNotifyShutdownBlocked(bRebootAfterShutdown ? L"InitiateSystemShutdownExW(重启)"
			: L"InitiateSystemShutdownExW");
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return faInitiateSystemShutdownExW(lpMachineName, lpMessage, dwTimeout, bForceAppsClosed, bRebootAfterShutdown, dwReason);
}

BOOL WINAPI hkInitiateSystemShutdownExA(LPSTR lpMachineName, LPSTR lpMessage, DWORD dwTimeout, BOOL bForceAppsClosed, BOOL bRebootAfterShutdown, DWORD dwReason) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkInitiateSystemShutdownExA");
	if (loaded && blockShutdown) {
		VDebugLog(L"BLOCK InitiateSystemShutdownExA machine=%S force=%d reboot=%d",
			lpMachineName && lpMachineName[0] ? lpMachineName : "(local)", bForceAppsClosed, bRebootAfterShutdown);
		VNotifyShutdownBlocked(bRebootAfterShutdown ? L"InitiateSystemShutdownExA(重启)"
			: L"InitiateSystemShutdownExA");
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return faInitiateSystemShutdownExA(lpMachineName, lpMessage, dwTimeout, bForceAppsClosed, bRebootAfterShutdown, dwReason);
}

BOOL WINAPI hkInitiateSystemShutdownW(LPWSTR lpMachineName, LPWSTR lpMessage, DWORD dwTimeout, BOOL bForceAppsClosed, BOOL bRebootAfterShutdown) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkInitiateSystemShutdownW");
	if (loaded && blockShutdown) {
		VDebugLog(L"BLOCK InitiateSystemShutdownW machine=%s force=%d",
			lpMachineName && lpMachineName[0] ? lpMachineName : L"(local)", bForceAppsClosed);
		VNotifyShutdownBlocked(L"InitiateSystemShutdownW");
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return faInitiateSystemShutdownW(lpMachineName, lpMessage, dwTimeout, bForceAppsClosed, bRebootAfterShutdown);
}

BOOL WINAPI hkInitiateSystemShutdownA(LPSTR lpMachineName, LPSTR lpMessage, DWORD dwTimeout, BOOL bForceAppsClosed, BOOL bRebootAfterShutdown) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkInitiateSystemShutdownA");
	if (loaded && blockShutdown) {
		VDebugLog(L"BLOCK InitiateSystemShutdownA machine=%S force=%d",
			lpMachineName && lpMachineName[0] ? lpMachineName : "(local)", bForceAppsClosed);
		VNotifyShutdownBlocked(L"InitiateSystemShutdownA");
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return faInitiateSystemShutdownA(lpMachineName, lpMessage, dwTimeout, bForceAppsClosed, bRebootAfterShutdown);
}

LONG NTAPI hkNtShutdownSystem(ULONG action) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkNtShutdownSystem");
	if (loaded && blockShutdown) {
		VDebugLog(L"BLOCK NtShutdownSystem action=%lu", action);
		VNotifyShutdownBlocked(L"NtShutdownSystem");
		return kStatusAccessDenied;
	}
	return faNtShutdownSystem ? faNtShutdownSystem(action) : kStatusAccessDenied;
}

LONG NTAPI hkNtSetSystemPowerState(ULONG action, ULONG minState, ULONG flags) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkNtSetSystemPowerState");
	if (loaded && blockShutdown && ShutdownLikePowerAction(action)) {
		VDebugLog(L"BLOCK NtSetSystemPowerState action=%lu", action);
		VNotifyShutdownBlocked(L"NtSetSystemPowerState");
		return kStatusAccessDenied;
	}
	return faNtSetSystemPowerState ? faNtSetSystemPowerState(action, minState, flags) : kStatusAccessDenied;
}

LONG NTAPI hkNtInitiatePowerAction(ULONG action, ULONG minState, ULONG flags, BOOLEAN asynchronous) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkNtInitiatePowerAction");
	if (loaded && blockShutdown && ShutdownLikePowerAction(action)) {
		VDebugLog(L"BLOCK NtInitiatePowerAction action=%lu", action);
		VNotifyShutdownBlocked(L"NtInitiatePowerAction");
		return kStatusAccessDenied;
	}
	return faNtInitiatePowerAction ? faNtInitiatePowerAction(action, minState, flags, asynchronous) : kStatusAccessDenied;
}

HINSTANCE WINAPI hkShellExecuteW(HWND hwnd, LPCWSTR lpOperation, LPCWSTR lpFile, LPCWSTR lpParameters, LPCWSTR lpDirectory, INT nShowCmd) {
	HookEngine::DetourScope detourScope;

	/*if (StrEqual(lpOperation, L"open") || StrEqual(lpOperation, L"runas")) {
		if (VGetExtension(wstring(lpFile)) == L".exe") {
			if (bandAllRunOp || !VShowOpConfirmDialog(lpFile, lpParameters))
				return hInst;
		}
	}*/
	return faShellExecuteW(hwnd, lpOperation, lpFile, lpParameters, lpDirectory, nShowCmd);
}

BOOL WINAPI hkShellExecuteExW(SHELLEXECUTEINFOW *pExecInfo) {
	HookEngine::DetourScope detourScope;

	/*if (StrEqual(pExecInfo->lpFile, L"open") || StrEqual(pExecInfo->lpFile, L"runas")) {
		if (bandAllRunOp || VGetExtension(wstring(pExecInfo->lpFile)) == L".exe") {
			if (!VShowOpConfirmDialog(pExecInfo->lpFile, pExecInfo->lpParameters)) 
				return TRUE;
		}
	}*/
	return faShellExecuteExW(pExecInfo);

}

BOOL VInjectHookIntoProcess(HANDLE process)
{
	if (!process)
		return FALSE;

	WCHAR modulePath[MAX_PATH] = { 0 };
	DWORD pathLength = GetModuleFileNameW(hInst, modulePath, _countof(modulePath));
	if (pathLength == 0 || pathLength >= _countof(modulePath))
	{
		VDebugLog(L"capture-helper load skipped reason=module-path error=%lu", GetLastError());
		return FALSE;
	}

	const SIZE_T pathBytes = (static_cast<SIZE_T>(pathLength) + 1) * sizeof(WCHAR);
	LPVOID remotePath = VirtualAllocEx(process, NULL, pathBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!remotePath)
	{
		VDebugLog(L"capture-helper load failed stage=VirtualAllocEx error=%lu", GetLastError());
		return FALSE;
	}

	SIZE_T written = 0;
	if (!WriteProcessMemory(process, remotePath, modulePath, pathBytes, &written) || written != pathBytes)
	{
		VDebugLog(L"capture-helper load failed stage=WriteProcessMemory error=%lu written=%Iu expected=%Iu", GetLastError(), written, pathBytes);
		VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
		return FALSE;
	}

	HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
	LPTHREAD_START_ROUTINE loadLibrary = kernel32
		? reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(kernel32, "LoadLibraryW"))
		: NULL;
	if (!loadLibrary)
	{
		VDebugLog(L"capture-helper load failed stage=LoadLibraryW-address error=%lu", GetLastError());
		VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
		return FALSE;
	}

	HANDLE remoteThread = CreateRemoteThread(process, NULL, 0, loadLibrary, remotePath, 0, NULL);
	if (!remoteThread)
	{
		VDebugLog(L"capture-helper load failed stage=CreateRemoteThread error=%lu", GetLastError());
		VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
		return FALSE;
	}

	DWORD waitResult = WaitForSingleObject(remoteThread, 5000);
	DWORD remoteModule = 0;
	if (waitResult == WAIT_OBJECT_0)
		GetExitCodeThread(remoteThread, &remoteModule);
	BOOL result = waitResult == WAIT_OBJECT_0 && remoteModule != 0;
	VDebugLog(L"capture-helper load result=%d wait=%lu module=%p error=%lu", result, waitResult,
		reinterpret_cast<HMODULE>(static_cast<ULONG_PTR>(remoteModule)), result ? ERROR_SUCCESS : GetLastError());
	CloseHandle(remoteThread);
	VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
	return result;
}

BOOL WINAPI hkCreateProcessW(LPCWSTR lpApplicationName, LPWSTR lpCommandLine, LPSECURITY_ATTRIBUTES lpProcessAttributes, LPSECURITY_ATTRIBUTES lpThreadAttributes, BOOL bInheritHandles, DWORD dwCreationFlags, LPVOID lpEnvironment, LPCWSTR lpCurrentDirectory, LPSTARTUPINFOW lpStartupInfo, LPPROCESS_INFORMATION lpProcessInformation)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkCreateProcessW");
	const bool isCaptureHelper =
		(lpApplicationName && StrStrIW(lpApplicationName, L"DispcapHelper.exe")) ||
		(lpCommandLine && StrStrIW(lpCommandLine, L"DispcapHelper.exe"));
	// 往采集助手里注入本模块属于"替换"动作：只有打开了视频流保护才做。
	// 关着的时候连注入都不该发生 —— 否则等于在没被要求的情况下改了别人进程的行为。
	if (isCaptureHelper && VVideoReplacementEnabled())
	{
		const bool callerRequestedSuspended = (dwCreationFlags & CREATE_SUSPENDED) != 0;
		BOOL result = faCreateProcessW(lpApplicationName, lpCommandLine, lpProcessAttributes, lpThreadAttributes,
			bInheritHandles, dwCreationFlags | CREATE_SUSPENDED, lpEnvironment, lpCurrentDirectory, lpStartupInfo, lpProcessInformation);
		DWORD error = GetLastError();
		BOOL moduleLoaded = FALSE;
		if (result && lpProcessInformation)
			moduleLoaded = VInjectHookIntoProcess(lpProcessInformation->hProcess);
		if (result && lpProcessInformation && !callerRequestedSuspended)
			ResumeThread(lpProcessInformation->hThread);
		LONG logIndex = InterlockedIncrement(&captureHelperProcessLogCount);
		VDebugLog(L"CreateProcessW capture-helper index=%ld result=%d moduleLoaded=%d error=%lu pid=%lu application=%s command=%s",
			logIndex, result, moduleLoaded, error, result && lpProcessInformation ? lpProcessInformation->dwProcessId : 0,
			lpApplicationName ? lpApplicationName : L"(null)", lpCommandLine ? lpCommandLine : L"(null)");
		SetLastError(error);
		return result;
	}

	bool canContinue = true;
	// 关机拦截优先于「不干预远程行为」：allowAllRunOp 为真只是不拦远程启动的程序，
	// 不等于允许极域用 shutdown.exe 把机器关掉。返回 TRUE 是「假装创建成功」，
	// 免得极域自己再弹一个启动失败。
	if (loaded && blockShutdown &&
		((lpApplicationName && StrStrIW(lpApplicationName, L"shutdown.exe")) ||
		 (lpCommandLine && StrStrIW(lpCommandLine, L"shutdown.exe")))) {
		VDebugLog(L"BLOCK CreateProcessW cmd=%s",
			lpCommandLine ? lpCommandLine : (lpApplicationName ? lpApplicationName : L""));
		VNotifyShutdownBlocked(L"shutdown.exe");
		return TRUE;
	}
	if (allowAllRunOp) {
		VRecordHook(L"CreateProcessW", L"app=%s",
			lpApplicationName ? lpApplicationName : (lpCommandLine ? lpCommandLine : L""));
		return faCreateProcessW(lpApplicationName, lpCommandLine, lpProcessAttributes, lpThreadAttributes, bInheritHandles, dwCreationFlags, lpEnvironment, lpCurrentDirectory, lpStartupInfo, lpProcessInformation);
	}

	LPCWSTR exePath = NULL;
	if (!StrEmepty(lpApplicationName) && _waccess_s(lpApplicationName, 0) == 0) exePath = lpApplicationName;
	else if (!StrEmepty(lpCommandLine) && _waccess_s(lpCommandLine, 0) == 0) exePath = lpCommandLine;
	else if(!StrEmepty(lpApplicationName)) exePath = lpApplicationName;
	else if (!StrEmepty(lpCommandLine)) exePath = lpCommandLine;

	LPCWSTR lowStr = StringHlp::StrLoW(exePath);
	if (StringHlp::StrContainsW(lowStr, L"shutdown.exe", NULL)) {
		if (MessageBox(NULL, L"教室软件试图关机或重启，是否允许它继续操作？", L"Dzjs Trainer - 防护警告", MB_ICONEXCLAMATION | MB_YESNO) == IDNO) canContinue = false;
	} 
	else if (StringHlp::StrContainsW(lowStr, L"dzjstrainer.exe", NULL)
		|| StringHlp::StrContainsW(lowStr, L"explorer", NULL)
		|| StringHlp::StrContainsW(lowStr, L"sogouinput", NULL)
		|| StringHlp::StrContainsW(lowStr, L"ime", NULL)
		|| StringHlp::StrContainsW(lowStr, L"baidupinyin", NULL)
		|| VIsOpInWhiteList(lowStr)) canContinue = true;
	else if (StringHlp::StrContainsW(lowStr, L"tdchalk.exe", NULL))
		canContinue = false;
	else if (bandAllRunOp || !VShowOpConfirmDialog(lpApplicationName, lpCommandLine)) canContinue = false;

	if(canContinue) return faCreateProcessW(lpApplicationName, lpCommandLine, lpProcessAttributes, lpThreadAttributes, bInheritHandles, dwCreationFlags, lpEnvironment, lpCurrentDirectory, lpStartupInfo, lpProcessInformation);
	else return TRUE;
}

BOOL WINAPI hkCreateProcessA(LPCSTR lpApplicationName, LPSTR lpCommandLine, LPSECURITY_ATTRIBUTES lpProcessAttributes, LPSECURITY_ATTRIBUTES lpThreadAttributes, BOOL bInheritHandles, DWORD dwCreationFlags, LPVOID lpEnvironment, LPCSTR lpCurrentDirectory, LPSTARTUPINFOA lpStartupInfo, LPPROCESS_INFORMATION lpProcessInformation)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkCreateProcessA");
	const bool isCaptureHelper =
		(lpApplicationName && StrStrIA(lpApplicationName, "DispcapHelper.exe")) ||
		(lpCommandLine && StrStrIA(lpCommandLine, "DispcapHelper.exe"));
	if (isCaptureHelper && VVideoReplacementEnabled())
	{
		const bool callerRequestedSuspended = (dwCreationFlags & CREATE_SUSPENDED) != 0;
		BOOL result = faCreateProcessA(lpApplicationName, lpCommandLine, lpProcessAttributes, lpThreadAttributes,
			bInheritHandles, dwCreationFlags | CREATE_SUSPENDED, lpEnvironment, lpCurrentDirectory, lpStartupInfo, lpProcessInformation);
		DWORD error = GetLastError();
		BOOL moduleLoaded = FALSE;
		if (result && lpProcessInformation)
			moduleLoaded = VInjectHookIntoProcess(lpProcessInformation->hProcess);
		if (result && lpProcessInformation && !callerRequestedSuspended)
			ResumeThread(lpProcessInformation->hThread);
		LONG logIndex = InterlockedIncrement(&captureHelperProcessLogCount);
		VDebugLog(L"CreateProcessA capture-helper index=%ld result=%d moduleLoaded=%d error=%lu pid=%lu",
			logIndex, result, moduleLoaded, error, result && lpProcessInformation ? lpProcessInformation->dwProcessId : 0);
		SetLastError(error);
		return result;
	}

	bool canContinue = true;
	// 同上：shutdown.exe 先于 allowAllRunOp 处理。
	if (loaded && blockShutdown &&
		((lpApplicationName && StrStrIA(lpApplicationName, "shutdown.exe")) ||
		 (lpCommandLine && StrStrIA(lpCommandLine, "shutdown.exe")))) {
		VDebugLog(L"BLOCK CreateProcessA cmd=%S",
			lpCommandLine ? lpCommandLine : (lpApplicationName ? lpApplicationName : ""));
		VNotifyShutdownBlocked(L"shutdown.exe");
		return TRUE;
	}
	if (allowAllRunOp) {
		VRecordHook(L"CreateProcessA", L"app=%S",
			lpApplicationName ? lpApplicationName : (lpCommandLine ? lpCommandLine : ""));
		return faCreateProcessA(lpApplicationName, lpCommandLine, lpProcessAttributes, lpThreadAttributes, bInheritHandles, dwCreationFlags, lpEnvironment, lpCurrentDirectory, lpStartupInfo, lpProcessInformation);
	}

	LPCWSTR lpApplicationNameW = StringHlp::AnsiToUnicode(lpApplicationName);
	LPCWSTR lpCommandLineW = StringHlp::AnsiToUnicode(lpCommandLine);

	LPCSTR exePath = NULL;
	if (!StringHlp::StrEmeptyA(lpApplicationName) && _waccess_s(lpApplicationNameW, 0) == 0) exePath = lpApplicationName;
	else if (!StringHlp::StrEmeptyA(lpCommandLine) && _waccess_s(lpCommandLineW, 0) == 0) exePath = lpCommandLine;
	else if (!StringHlp::StrEmeptyA(lpApplicationName)) exePath = lpApplicationName;
	else if (!StringHlp::StrEmeptyA(lpCommandLine)) exePath = lpCommandLine;

	LPCSTR lowStr = StringHlp::StrLoA(exePath);
	LPCWSTR lowStrW = StringHlp::AnsiToUnicode(lowStr);

	if (StringHlp::StrContainsA(lowStr, "shutdown.exe", NULL)) {
		if (MessageBox(NULL, L"教室软件试图关机或重启，是否允许它继续操作？", L"Dzjs Trainer - 防护警告", MB_ICONEXCLAMATION | MB_YESNO) == IDNO) canContinue = false;
	}
	else if (StringHlp::StrContainsA(lowStr, "dzjstrainer.exe", NULL)
		|| StringHlp::StrContainsA(lowStr, "explorer", NULL)
		|| StringHlp::StrContainsA(lowStr, "sogouinput", NULL)
		|| StringHlp::StrContainsA(lowStr, "ime", NULL)
		|| StringHlp::StrContainsA(lowStr, "baidupinyin", NULL)
		|| VIsOpInWhiteList(lowStrW)) canContinue = true;
	else if (StringHlp::StrContainsA(lowStr, "tdchalk.exe", NULL))
		canContinue = false;
	else if (bandAllRunOp || !VShowOpConfirmDialog(lpApplicationNameW, lpCommandLineW)) canContinue = false;

	StringHlp::FreeStringPtr(lpApplicationNameW);
	StringHlp::FreeStringPtr(lpCommandLineW);
	StringHlp::FreeStringPtr(lowStrW);

	if (canContinue) return faCreateProcessA(lpApplicationName, lpCommandLine, lpProcessAttributes, lpThreadAttributes, bInheritHandles, dwCreationFlags, lpEnvironment, lpCurrentDirectory, lpStartupInfo, lpProcessInformation);
	else return TRUE;
}

UINT WINAPI hkWinExec(LPCSTR lpCmdLine, UINT uCmdShow) {
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkWinExec");
	bool canContinue = true;
	if (loaded && blockShutdown && lpCmdLine && StrStrIA(lpCmdLine, "shutdown.exe")) {
		VDebugLog(L"BLOCK WinExec cmd=%S", lpCmdLine);
		VNotifyShutdownBlocked(L"shutdown.exe");
		return 32;   // 假装成功，别让极域再弹一个失败提示
	}
	if (allowAllRunOp) {
		VRecordHook(L"WinExec", L"cmd=%S", lpCmdLine ? lpCmdLine : "");
		return faWinExec(lpCmdLine, uCmdShow);
	}

	LPCWSTR uniStr = StringHlp::AnsiToUnicode(lpCmdLine);
	LPCWSTR lowStr = StringHlp::StrLoW(uniStr);
	if (StringHlp::StrContainsW(lowStr, L"shutdown.exe", NULL)) {
		if (MessageBox(NULL, L"教室软件试图关机或重启，是否允许它继续操作？", L"Dzjs Trainer - 防护警告", MB_ICONEXCLAMATION | MB_YESNO) == IDNO) canContinue = false;
	}
	else if (StringHlp::StrContainsW(lowStr, L"dzjstrainer.exe", NULL)
		|| StringHlp::StrContainsW(lowStr, L"explorer", NULL)
		|| StringHlp::StrContainsW(lowStr, L"sogouinput", NULL)
		|| StringHlp::StrContainsW(lowStr, L"baidupinyin", NULL)
		|| StringHlp::StrContainsW(lowStr, L"ime", NULL)
		|| VIsOpInWhiteList(lowStr)) canContinue = true;
	else if (StringHlp::StrContainsW(lowStr, L"tdchalk.exe", NULL)) canContinue = false;
	else if (bandAllRunOp || !VShowOpConfirmDialog(uniStr, L"")) canContinue = false;

	delete uniStr;
	if (canContinue) return faWinExec(lpCmdLine, uCmdShow);
	else return 32;
}

BOOL WINAPI hkTerminateProcess(HANDLE hProcess, UINT uExitCode)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkTerminateProcess");
	// 结束自己的进程和「别人结束我」是两件事。前者一定要留痕：宿主闪退时日志
	// 往往只剩一条心跳，看日志的人分不清是崩了、被杀了，还是它自己走的。
	if (hProcess == GetCurrentProcess()) {
		VLogAddressModule(L"TerminateProcess self", _ReturnAddress());
		VDebugLog(L"TerminateProcess self exitCode=%u", uExitCode);
	}
	if (loaded && ProhibitKillProcess  && hProcess != GetCurrentProcess()) {
		VRecordHook(L"TerminateProcess", L"handle=%p exitCode=%u", hProcess, uExitCode);
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return faTerminateProcess(hProcess, uExitCode);
}

// ExitProcess 只记不拦。宿主决定退出时拦下来只会变成半死不活的进程，
// 但「谁按的退出、退出码多少」是排查闪退唯一能拿到的东西。
VOID WINAPI hkExitProcess(UINT uExitCode)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkExitProcess");
	VLogAddressModule(L"ExitProcess called", _ReturnAddress());
	VDebugLog(L"ExitProcess code=%u pid=%lu", uExitCode, GetCurrentProcessId());
	faExitProcess(uExitCode);
}

HRESULT WINAPI hkFilterConnectCommunicationPort(LPCWSTR lpPortName, DWORD dwOptions, LPCVOID lpContext, WORD wSizeOfContext, LPSECURITY_ATTRIBUTES lpSecurityAttributes, HANDLE * hPort)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkFilterConnectCommunicationPort");
	// 只记录：没打开「拦截极域驱动访问」时放行。
	if (!blockDriverAccess) {
		VRecordHook(L"FilterConnectCommunicationPort", L"port=%s", lpPortName ? lpPortName : L"");
		return faFilterConnectCommunicationPort(lpPortName, dwOptions, lpContext, wSizeOfContext, lpSecurityAttributes,  hPort);
	}
	// \TDFileFilterPort 是极域跟它的文件过滤驱动通信的端口。挡掉它，极域会一直等
	// 驱动响应 —— 表现就是"卡死"：钩子都装好了、日志里却没有任何钩子活动。
	// 与 TDNetFilter 同理：allowAllRunOp 为真（不干预远程行为）时必须放行。
	if (loaded && !allowAllRunOp && StrEqual(lpPortName, L"\\TDFileFilterPort")) {
		VDebugLog(L"FilterConnectCommunicationPort blocked port=%s (allowAllRunOp=0)", lpPortName);
		return S_FALSE;
	}
	return faFilterConnectCommunicationPort(lpPortName, dwOptions, lpContext, wSizeOfContext, lpSecurityAttributes,  hPort);
}

BOOL WINAPI hkPostMessageW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
	HookEngine::DetourScope detourScope;
	if (loaded && hWnd == mainWindow && VIsInIllegalWindowMessage(Msg) && ProhibitCloseWindow)
		return 0;
	if (loaded && VIsInIllegalWindowMessage(Msg)  && ProhibitCloseWindow) {
		DWORD pid;
		GetWindowThreadProcessId(hWnd, &pid);
		if(pid != currentPid)
			return 0;
	}
	return faPostMessageW(hWnd, Msg, wParam, lParam);
}

LRESULT WINAPI hkSendMessageW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
	HookEngine::DetourScope detourScope;
	if (loaded && hWnd == mainWindow) return 0;
	if (loaded && VIsInIllegalWindowMessage(Msg) && ProhibitCloseWindow) {
		DWORD pid;
		GetWindowThreadProcessId(hWnd, &pid);
		if (pid != currentPid)
			return 0;
	}
	return faSendMessageW(hWnd, Msg,  wParam,  lParam);
}
