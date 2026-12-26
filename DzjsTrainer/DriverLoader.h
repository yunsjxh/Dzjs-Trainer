#pragma once
#include "stdafx.h"

//加载驱动
//    lpszDriverName：驱动的服务名
//    driverPath：驱动的完整路径
//    lpszDisplayName：nullptr
BOOL MLoadKernelDriver(const wchar_t* lpszDriverName, const wchar_t* driverPath, const wchar_t* lpszDisplayName);
//卸载驱动
//    szSvrName：服务名
BOOL MUnLoadKernelDriver(const wchar_t* szSvrName);
BOOL MUnLoadDriverServiceWithMessage(const wchar_t * szSvrName);
// 静默停止并删除驱动服务（不弹窗）：1=已停止/已安排删除，0=服务不存在，-1=失败。
// 供启动自动解除网络限制等后台流程使用。
int MRemoveDriverServiceQuiet(const wchar_t * szSvrName);
//打开驱动
BOOL XOpenDriver(BOOL startGuard);
//返回驱动是否加载
BOOL XDriverLoaded();
BOOL XTryReuseInstalledDriver();

BOOL XTestDriverCanUse();

// Randomized main-driver service name (date-based, generated independently
// from the driver file name; see GenerateDateBasedServiceName in App.cpp)
LPCWSTR XGetDriverServiceName();

BOOL XInitSelfProtect();

BOOL XLoadDriver();

BOOL XCloseDriverHandle();

BOOL XUnLoadDriver();

// 往返一次 CTL_HEARTBEAT 的耗时（微秒），驱动没连上或请求失败返回 -1。
// 给驱动管理页「通信延迟」用；不要在高频路径里调用，CurrentDriverStatus
// 1.5 秒缓存里顺手采一次就够。
int XMeasureDriverLatencyUs();
