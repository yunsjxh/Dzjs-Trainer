#include "HooksCommon.h"
#include "GuardUnlock.h"

// GUID_DEVCLASS_* 是 DEFINE_GUID，不先引 initguid.h 的话这里只有声明没有定义。
#include <initguid.h>
#include <devguid.h>
#include <setupapi.h>
#include <cfgmgr32.h>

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

// 副屏任务栏一条屏一个，FindWindow 只给一条，所以枚举。开始菜单和桌面不用枚举
// （各只有一份）。
static BOOL CALLBACK VShellEnumProc(HWND w, LPARAM lParam)
{
	int* touched = reinterpret_cast<int*>(lParam);
	DWORD pid = 0;
	GetWindowThreadProcessId(w, &pid);
	if (pid == GetCurrentProcessId()) return TRUE;

	WCHAR cls[64] = {};
	if (!GetClassNameW(w, cls, _countof(cls))) return TRUE;

	// DV2ControlHost 是 Win10/11 开始菜单的经典宿主窗口，类名专用。
	if (wcscmp(cls, L"Shell_TrayWnd") == 0
		|| wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0
		|| wcscmp(cls, L"DV2ControlHost") == 0) {
		VMakeShellClickable(w, touched);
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

	int touched = 0;
	EnumWindows(VShellEnumProc, reinterpret_cast<LPARAM>(&touched));

	// UWP 那一版开始菜单的类名是所有 UWP 窗口共用的（Windows.UI.Core.CoreWindow），
	// 不能照类名一把抓，只认标题是 "Start" 的那一个 —— 也正是 Veyon 自己
	// FindWindow(L"Windows.UI.Core.CoreWindow", L"Start") 拿到的那个窗口。
	// 用 FindWindow 取而不是 GetWindowText：后者对别人的窗口是 SendMessage，
	// 被藏起来的开始菜单要是不处理消息，这里就把宿主的 UI 线程卡住了。
	HWND startMenu = FindWindowW(L"Windows.UI.Core.CoreWindow", L"Start");
	VMakeShellClickable(startMenu, &touched);

	if (touched) {
		static volatile LONG s_log = 0;
		if (InterlockedIncrement(&s_log) <= 8)
			VDebugLog(L"shell unlocked tray/start n=%d", touched);
	}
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
