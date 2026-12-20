#include "HooksCommon.h"
#include "GuardUnlock.h"

// GUID_DEVCLASS_* 是 DEFINE_GUID，不先引 initguid.h 的话这里只有声明没有定义。
#include <initguid.h>
#include <devguid.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <winsvc.h>

// ===== shell：任务栏和开始菜单 ===============================================
// Veyon 的 setTaskbarState()/setStartMenuState() 永远是成对的：
//   ShowWindow(w, SW_HIDE);
//   EnableWindow(w, FALSE);
// 隐藏那条 hkShowWindow 已经挡掉（SW_HIDE 会被 VEduShouldBlockHide 判成「给屏幕
// 挖洞」），EnableWindow 这条谁都不经过 —— 结果任务栏还在、点不动，开始菜单
// 干脆没反应。窗口化之后用户第一件事就是点任务栏，所以这条必须补。

static void VMakeShellClickable(HWND w, int* touched)
{
	if (!w || !IsWindow(w)) return;
	if (IsWindowEnabled(w)) return;
	EnableWindow(w, TRUE);
	++*touched;
}

// 窗口化之后把被宿主藏起来的 shell 表面重新露出来。只 EnableWindow 不够：
// Veyon 的 setTaskbarState / setDesktopState 在注入赶上之前（钩子还没装上）就把
// 任务栏和桌面 ShowWindow(SW_HIDE) 藏了，藏起来的东西点都点不到。
// 开始菜单（Start）不在这里 show —— 它平时本来就是藏着的，显出来等于自己把
// 菜单弹开；它只走 VMakeShellClickable。
static void VShowShellHidden(HWND w, int* shown)
{
	if (!w || !IsWindow(w)) return;
	if (IsWindowVisible(w)) return;
	if (faShowWindow) faShowWindow(w, SW_SHOWNOACTIVATE);
	else ShowWindow(w, SW_SHOWNOACTIVATE);
	++*shown;
}

struct VShellScan {
	int  touched;
	bool showHidden;
};

// 副屏任务栏一条屏一个，FindWindow 只给一条，所以枚举。开始菜单和桌面不用枚举
// （各只有一份）。
static BOOL CALLBACK VShellEnumProc(HWND w, LPARAM lParam)
{
	VShellScan* scan = reinterpret_cast<VShellScan*>(lParam);
	if (!scan) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId(w, &pid);
	if (pid == GetCurrentProcessId()) return TRUE;

	WCHAR cls[64] = {};
	if (!GetClassNameW(w, cls, _countof(cls))) return TRUE;

	// DV2ControlHost 是 Win10/11 开始菜单的经典宿主窗口，类名专用。
	if (wcscmp(cls, L"Shell_TrayWnd") == 0
		|| wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0
		|| wcscmp(cls, L"DV2ControlHost") == 0) {
		VMakeShellClickable(w, &scan->touched);
		if (scan->showHidden && !IsWindowVisible(w)) VShowShellHidden(w, &scan->touched);
	}
	return TRUE;
}

void VUnlockShellUsable()
{
	if (!loaded) return;

	// 巡查 1.2 秒一趟，这里 2 秒一跳：宿主只在演示开始和结束时各动一次，
	// 没必要每趟都去枚举一遍顶层窗口。
	static volatile LONG lastTick = 0;
	const DWORD now = GetTickCount();
	const LONG last = lastTick;
	if (last != 0 && now - static_cast<DWORD>(last) < 2000) return;
	lastTick = static_cast<LONG>(now);

	// 只有本进程确实在窗口化某个窗口时才把藏起来的 shell 放出来；用户主动要的
	// 全屏（放行全屏）里藏任务栏是宿主该做的事，别去翻出来。
	const bool showHidden = VIsWindowedActive();
	VShellScan scan = { 0, showHidden };
	EnumWindows(VShellEnumProc, reinterpret_cast<LPARAM>(&scan));

	// 桌面那层（Progman）被藏掉以后，小窗外面整块是没人画的洞 —— 铺了垫片
	// 也只是张图，上面的图标点不到。放出来。
	if (showHidden) {
		HWND prog = FindWindowW(L"Progman", NULL);
		VShowShellHidden(prog, &scan.touched);
		// 壁纸层 WorkerW（Progman 被挪走时桌面可能挂在它上面）。
		if (!prog) {
			HWND worker = FindWindowW(L"WorkerW", NULL);
			VShowShellHidden(worker, &scan.touched);
		}
	}

	// UWP 那一版开始菜单的类名是所有 UWP 窗口共用的（Windows.UI.Core.CoreWindow），
	// 不能照类名一把抓，只认标题是 "Start" 的那一个 —— 也正是 Veyon 自己
	// FindWindow(L"Windows.UI.Core.CoreWindow", L"Start") 拿到的那个窗口。
	// 用 FindWindow 取而不是 GetWindowText：后者对别人的窗口是 SendMessage，
	// 被藏起来的开始菜单要是不处理消息，这里就把宿主的 UI 线程卡住了。
	HWND startMenu = FindWindowW(L"Windows.UI.Core.CoreWindow", L"Start");
	VMakeShellClickable(startMenu, &scan.touched);

	if (scan.touched) {
		static volatile LONG s_log = 0;
		if (InterlockedIncrement(&s_log) <= 8)
			VDebugLog(L"shell unlocked tray/start n=%d", scan.touched);
	}
}

// ===== 服务层：Veyon 停掉的 hidserv ==========================================
// Veyon 的 disableInputDevices() 无条件 stopHIDService()，锁屏期间 hidserv 一直
// STOPPED。HID 键鼠的输入经这个服务分发，停掉之后物理键鼠直接哑掉 —— 不经过
// 任何窗口或钩子，表现是「连训练器主窗口都点不动、键盘也没反应」。标称的
// restoreHIDService() 只在宿主自己正常收尾时调用，锁屏期间不会回来。
// 2 秒一跳，只做 QueryServiceStatusEx，发现非 RUNNING 就 StartServiceW。
void VEnsureHidServiceRunning()
{
	if (!loaded) return;

	static volatile LONG lastTick = 0;
	const DWORD now = GetTickCount();
	const LONG last = lastTick;
	if (last != 0 && now - static_cast<DWORD>(last) < 2000) return;
	lastTick = static_cast<LONG>(now);

	SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
	if (!scm) return;
	SC_HANDLE svc = OpenServiceW(scm, L"hidserv", SERVICE_QUERY_STATUS | SERVICE_START);
	if (svc) {
		SERVICE_STATUS_PROCESS st = {};
		DWORD need = 0;
		if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO,
				reinterpret_cast<LPBYTE>(&st), sizeof(st), &need)) {
			if (st.dwCurrentState != SERVICE_RUNNING && st.dwCurrentState != SERVICE_START_PENDING) {
				if (StartServiceW(svc, 0, nullptr)) {
					static volatile LONG s_log = 0;
					if (InterlockedIncrement(&s_log) <= 8)
						VDebugLog(L"hidserv restarted was_state=%lu", st.dwCurrentState);
				} else {
					static volatile LONG s_fail = 0;
					if (InterlockedIncrement(&s_fail) <= 3)
						VDebugLog(L"hidserv restart failed error=%lu state=%lu",
							GetLastError(), st.dwCurrentState);
				}
			}
		}
		CloseServiceHandle(svc);
	}
	CloseServiceHandle(scm);
}

// ===== 设备层：被停用的键盘/鼠标/触摸 ========================================
// Veyon 的 WindowsDeviceFunctions::setDevicesState(..., Disabled) 走 SetupAPI 的
// DICS_DISABLE，用户态没有任何 API 调用经过它，钩子表够不着。
// 默认配置里 disableKeyboardDevices 和 disableMouseDevices 是 false，
// **disableTouchDevices 是 true** —— 一体机和触屏机在这个模式下会直接丢触摸，
// 演示结束后由它自己 enable 回来，中间那段时间摸屏幕什么也不会发生。
//
// 只碰「状态码 22（已停用）」的设备，而且只在键盘/鼠标/HID 三个类里找：正常
// 硬件不会是「被停用」，出现在这里只能是锁屏流程按下去的。用户自己在设备管理器
// 里停用的设备同样会被这里翻回来 —— 只在窗口化窗口还在的时候做，范围可以接受。

static int VEnableDisabledDevices(const GUID& cls, CONFIGRET* firstFail)
{
	HDEVINFO set = SetupDiGetClassDevsW(&cls, nullptr, nullptr, DIGCF_PRESENT);
	if (set == INVALID_HANDLE_VALUE) return 0;

	SP_DEVINFO_DATA info = {};
	info.cbSize = sizeof(info);
	int enabled = 0;
	for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &info); ++i) {
		ULONG status = 0;
		ULONG problem = 0;
		if (CM_Get_DevNode_Status(&status, &problem, info.DevInst, 0) != CR_SUCCESS) continue;
		if (problem != CM_PROB_DISABLED) continue;
		const CONFIGRET cr = CM_Enable_DevNode(info.DevInst, 0);
		if (cr == CR_SUCCESS) ++enabled;
		else if (firstFail && *firstFail == CR_SUCCESS) *firstFail = cr;
	}
	SetupDiDestroyDeviceInfoList(set);
	return enabled;
}

// ===== 晚注入补刀：关掉宿主已经建好的 Interception 上下文 ====================
// 日志实证（2026-12-19 17:44 那次锁屏）：
//   · 16:29 的 worker 在 LockWidget 构造前 0.7 秒就装好了钩子 ——
//     ShowWindow/EnableWindow/CreateFileA(拦截 interception)/SetWindowsHookEx 四条
//     BLOCK 全部命中；
//   · 17:44 的 worker 只命中了 SetCursor，上面四条一条都没有，而 1.3 秒后
//     任务栏仍处于被藏/被禁用的状态（shell unlocked n=2）。说明 worker 的
//     LockWidget 构造早于 VInstallHooks 完成：钩子装上去时 setSystemUiState(false)
//     与 disableInputDevices() 都已经跑完了。
// disableInputDevices() 里的 interception_create_context() 打开
// \\.\interception00..NN 并 set_filter(KEY_ALL | MOUSE_ALL)，之后物理键鼠事件在
// 内核里全被这个上下文截走 —— 用户态补拦截入口已经来不及（上下文已存在），
// 关掉本进程里这些设备句柄，驱动才会销毁上下文、撤掉过滤。
//
// 只关「本进程自己的」且对象名含 interception 的句柄，别的句柄一概不碰。
typedef LONG (NTAPI* VFnNtQuerySystemInformation)(ULONG, PVOID, ULONG, PULONG);
typedef LONG (NTAPI* VFnNtQueryObject)(HANDLE, ULONG, PVOID, ULONG, PULONG);

struct VSystemHandleEntry {
	PVOID     Object;
	ULONG_PTR UniqueProcessId;
	ULONG_PTR HandleValue;
	ULONG     GrantedAccess;
	USHORT    CreatorBackTraceIndex;
	USHORT    ObjectTypeIndex;
	ULONG     HandleAttributes;
	ULONG     Reserved;
};
struct VSystemHandleInfo {
	ULONG_PTR          NumberOfHandles;
	ULONG_PTR          Reserved;
	VSystemHandleEntry Handles[1];
};
struct VUnicodeStringLite {
	USHORT Length;
	USHORT MaximumLength;
	PWSTR  Buffer;
};

static bool VNameHasInterception(const WCHAR* s, int chars)
{
	static const wchar_t kNeedle[] = L"interception";
	const int n = static_cast<int>(_countof(kNeedle) - 1);
	if (!s || chars < n) return false;
	for (int i = 0; i + n <= chars; ++i) {
		int k = 0;
		while (k < n) {
			WCHAR a = s[i + k], b = kNeedle[k];
			if (a >= L'A' && a <= L'Z') a = static_cast<WCHAR>(a - L'A' + L'a');
			if (a != b) break;
			++k;
		}
		if (k == n) return true;
	}
	return false;
}

void VReleaseHostInterceptionHandles()
{
	if (!loaded) return;
	static volatile LONG done = 0;
	if (InterlockedCompareExchange(&done, 1, 0) != 0) return;

	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	if (!ntdll) return;
	VFnNtQuerySystemInformation pQuerySystem =
		reinterpret_cast<VFnNtQuerySystemInformation>(GetProcAddress(ntdll, "NtQuerySystemInformation"));
	VFnNtQueryObject pQueryObject =
		reinterpret_cast<VFnNtQueryObject>(GetProcAddress(ntdll, "NtQueryObject"));
	if (!pQuerySystem || !pQueryObject) return;

	const DWORD selfPid = GetCurrentProcessId();
	HANDLE toClose[64] = {};
	int found = 0;

	ULONG cap = 256 * 1024;
	BYTE* buf = NULL;
	for (int round = 0; round < 6; ++round) {
		buf = static_cast<BYTE*>(VirtualAlloc(NULL, cap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		if (!buf) return;
		ULONG needed = 0;
		const LONG st = pQuerySystem(64 /* SystemExtendedHandleInformation */, buf, cap, &needed);
		if (st == static_cast<LONG>(0xC0000004) || needed > cap) {
			VirtualFree(buf, 0, MEM_RELEASE);
			buf = NULL;
			cap = needed > cap ? needed + 64 * 1024 : cap * 2;
			continue;
		}
		if (st != 0) {
			VirtualFree(buf, 0, MEM_RELEASE);
			return;
		}
		VSystemHandleInfo* info = reinterpret_cast<VSystemHandleInfo*>(buf);
		const ULONG_PTR count = info->NumberOfHandles;
		for (ULONG_PTR i = 0; i < count && found < static_cast<int>(_countof(toClose)); ++i) {
			const VSystemHandleEntry& e = info->Handles[i];
			if (e.UniqueProcessId != static_cast<ULONG_PTR>(selfPid)) continue;
			HANDLE dup = NULL;
			if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(e.HandleValue),
					GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS) || !dup)
				continue;
			BYTE nameBuf[600] = {};
			ULONG retLen = 0;
			bool match = false;
			if (pQueryObject(dup, 1 /* ObjectNameInformation */, nameBuf, sizeof(nameBuf), &retLen) == 0) {
				const VUnicodeStringLite* us = reinterpret_cast<const VUnicodeStringLite*>(nameBuf);
				if (us->Buffer && us->Length) {
					const int chars = us->Length / static_cast<int>(sizeof(WCHAR));
					// ObjectNameInformation 的 Buffer 通常指回 nameBuf 内部。
					const BYTE* p = reinterpret_cast<const BYTE*>(us->Buffer);
					if (p >= nameBuf && p < nameBuf + sizeof(nameBuf))
						match = VNameHasInterception(reinterpret_cast<const WCHAR*>(us->Buffer), chars);
				}
			}
			CloseHandle(dup);
			if (match)
				toClose[found++] = reinterpret_cast<HANDLE>(e.HandleValue);
		}
		VirtualFree(buf, 0, MEM_RELEASE);
		buf = NULL;
		break;
	}
	if (found > 0) {
		for (int i = 0; i < found; ++i)
			CloseHandle(toClose[i]);
		VDebugLog(L"BLOCK interception host handles closed n=%d", found);
	} else {
		VDebugLog(L"interception host handles none");
	}
}

void VUnlockDisabledHidDevices()
{
	if (!loaded) return;

	// 枚举加启用要几毫秒到几十毫秒，而且只在演示开始/结束时才有意义，
	// 15 秒一跳足够。
	static volatile LONG lastTick = 0;
	const DWORD now = GetTickCount();
	const LONG last = lastTick;
	if (last != 0 && now - static_cast<DWORD>(last) < 15000) return;
	lastTick = static_cast<LONG>(now);

	static const GUID* const kClasses[] = {
		&GUID_DEVCLASS_KEYBOARD,
		&GUID_DEVCLASS_MOUSE,
		&GUID_DEVCLASS_HIDCLASS,
	};
	int enabled = 0;
	CONFIGRET firstFail = CR_SUCCESS;
	for (int i = 0; i < _countof(kClasses); ++i)
		enabled += VEnableDisabledDevices(*kClasses[i], &firstFail);

	if (enabled) {
		static volatile LONG s_log = 0;
		if (InterlockedIncrement(&s_log) <= 8)
			VDebugLog(L"hid devices enabled n=%d", enabled);
	}
	// 演示用的学生账号多半不是管理员，CM_Enable_DevNode 会 CR_ACCESS_DENIED。
	// 这里留一行一次性码值，下次看日志就能分清「没设备被停」和「停不了」。
	else if (firstFail != CR_SUCCESS) {
		static volatile LONG s_fail = 0;
		if (InterlockedIncrement(&s_fail) <= 3)
			VDebugLog(L"hid enable failed cr=%u", static_cast<unsigned>(firstFail));
	}
}
