#pragma once
#include "HooksCommon.h"

// ===== GuardUnlock：把电子教室按下去的那些锁恢复 =============================
//
// Veyon（开源课堂管理）全屏演示时做的事比极域多。除了把自己铺满整屏，它还会：
//
//   setSystemUiState(false)                     WindowsCoreFunctions.cpp
//     ├ setTaskbarState(false)     ShowWindow(Shell_TrayWnd, SW_HIDE)
//     │                            + EnableWindow(Shell_TrayWnd, FALSE)
//     ├ setStartMenuState(false)   ShowWindow(开始菜单, SW_HIDE)
//     │                            + EnableWindow(开始菜单, FALSE)
//     └ setDesktopState(false)     ShowWindow(Progman, SW_HIDE)
//
//   disableInputDevices()                       WindowsInputDeviceFunctions.cpp
//     ├ Interception 驱动／WH_KEYBOARD_LL       钩子层，hkSetWindowsHookEx 已挡
//     ├ stopHIDService()                       停 hidserv
//     └ setDevicesState(..., Disabled)          SetupAPI DICS_DISABLE 直接停设备
//
// 隐藏那一半由 hkShowWindow 的 VEduShouldBlockHide 挡掉，钩子那一半由
// GuardInput 挡掉。**EnableWindow 和 SetupAPI 这两半不经过任何钩子** ——
// 任务栏还在屏幕上、点不动；触摸设备直接消失。这两个函数补的就是这两半。
//
// 都在窗口化生效时调用，内部各自节流（shell 2 秒、设备 15 秒）。

// 任务栏 / 开始菜单：保证「点得动」。可见性不归这里管。
void VUnlockShellUsable();

// 键盘 / 鼠标 / HID 类里被停用（状态码 22）的设备重新启用。
void VUnlockDisabledHidDevices();

// Veyon disableInputDevices() 会无条件停掉 hidserv（Human Interface Device
// Service），物理键鼠靠这个服务转发事件，停掉后整个锁屏期间键鼠全哑 —— 连
// 训练器主窗口都点不动、键盘也没反应。这里在窗口化期间把服务重新拉起来。
void VEnsureHidServiceRunning();

// 晚注入补刀：Veyon 的 LockWidget 构造里 setSystemUiState(false) 和
// disableInputDevices()（含 interception_create_context）都发生在钩子装完之前时，
// 上面那些拦截一条都赶不上；上下文句柄却还开在本进程里。把本进程持有的
// \Device\InterceptionNN 句柄关掉，内核过滤随之撤销，物理键鼠立即恢复。
void VReleaseHostInterceptionHandles();
