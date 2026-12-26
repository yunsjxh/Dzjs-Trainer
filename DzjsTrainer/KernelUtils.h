#pragma once
#include "stdafx.h"
#include "NtHlp.h"

BOOL KFShutdown();
BOOL KFReboot();
BOOL KForceKill(DWORD pid, NTSTATUS * pStatus);

BOOL KFSendDriverinitParam(bool isXp, bool isWin7, ULONG sysBulidVer);
BOOL KFBeforeUnInitDriver();
BOOL KFInstallSelfProtect();
BOOL KFUnInstallSelfProtect();

BOOL KFInjectDll(DWORD pid, LPWSTR dllPath);

// DriverObject 强拆：让内核直接对目标驱动的 DriverObject 下手，绕过 SCM / FltMgr。
// 返回 FALSE 表示 DeviceIoControl 本身没走通（驱动未加载、请求被拒）；
// 返回 TRUE 时结果看 result 里的 status / stage / resultFlags。
struct KFForceUnloadResult {
	LONG status;          // NTSTATUS：DRIVER_UNLOAD 返回值或拆解失败原因
	LONG detailStatus;
	ULONG stage;          // 1=已解析 2=已封入口 3=已调 DriverUnload 4=已删设备 5=完成
	ULONG resultFlags;    // bit0=调用过 DriverUnload bit1=已设临时对象
	ULONG devicesDeleted;
};
BOOL KFForceUnloadDriver(LPCWSTR driverName, KFForceUnloadResult* result);
