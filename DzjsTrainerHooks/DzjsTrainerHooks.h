#pragma once
#include "stdafx.h"
#include <unknwn.h>
#include <ShellAPI.h>

enum VirusMode {
	VirusModeProtet,
	VirusModeHook,
	VirusModeMaster,
	VirusModeReplaceStub
};

// VUnloadAll 的返回值会被 CreateRemoteThread 当作线程退出码读走，
// 调方据此决定能不能接着 FreeLibrary。详见 cpp 里的 kUnloadOk。
EXTERN_C int __declspec(dllexport) VUnloadAll();
EXTERN_C void __declspec(dllexport) VLoad();
// 由 DllMain 调用：把「正在初始化」这个状态提前落下来（见 cpp 里的 g_loadState）。
void VMarkLoadStarted();
void VMarkLoadFinished();
void VRunMain();

void VLoadRealVirus();
void VLoadMainProtect();
void VParamInit();
void VInitSettings();

void VCreateMsgCenter();
DWORD WINAPI VMsgCenterRunThread(LPVOID lpThreadParameter);
// 返回 false 表示消息/初始化线程没在超时内退出，此时 DLL 不能卸载。
bool VCloseMsgCenter();

void VHandleMsg(LPWSTR buff);
void VOutPutStatus(const wchar_t * str, ...);
void VDebugLog(const wchar_t * str, ...);
// 解析注入端 logs 目录下的数据文件名（跨进程共享的小状态文件用）。
void VResolveHookDataFile(WCHAR* outPath, size_t outCount, const wchar_t* fileName);
BOOL VSetHookLogged(LPCWSTR name, PVOID *original, PVOID replacement);
void VHookFWindow(const wchar_t * hWndStr);

void VHookWindow(const wchar_t * hWndStr);
void VFixGuangBoWindow(HWND hWnd);
bool VIsInIllegalWindows(HWND hWnd);
void VBoom();
void VSendMessageBack(LPCWSTR buff, HWND hDlg);
void VManualQuit();

BOOL VShowOpConfirmDialog(LPCWSTR file, LPCWSTR pararm);

void VLoadOpWhiteList();
void VAddOpToWhiteList(const wchar_t * cmd);
bool VIsOpInWhiteList(const wchar_t * cmd);

BOOL VShowOutOfControlDlg();

void VInstallHooks(VirusMode mode);
// 返回 false 表示钩子没能全部停用/排空（或仍有人在跑），trampoline 必须留着。
bool VUnInstallHooks();
void VEnsureJPEGHook();
bool VLoadReplacementImage(LPCWSTR path);
void VUnloadReplacementImage();
bool VStartReplacementVideo(LPCWSTR path, bool loop);
void VStopReplacementVideo();
void VReportJPEGHookStatus();

void VOpenFuckDrivers();
void VCloseFuckDrivers();

void VUnHookKeyBoard();
// 当前线程是不是正在走 VUnHookKeyBoard（借宿主自己的导出解锁）。
// hkDeviceIoControl 看到它为真就放行 TDKeybd 的 IOCTL，否则我们自己的解锁
// 会被「吞掉锁键盘 IOCTL」那条规则一起吞掉。
bool VKeyboardUnlockInProgress();

// 视频流修改控制：设置替换画面参数并启用/禁用截屏拦截
void VSetVideoStreamModify(int width, int height, HDC hdcMem, bool enable);
void VSetPulseWindow(HWND hWnd);

void VGetStudentainVersion();

EXTERN_C BOOL VGetExeInfo(LPWSTR strFilePath, LPCWSTR InfoItem, LPWSTR str, int maxCount);

INT_PTR CALLBACK FakeDesktopWndProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam);
INT_PTR CALLBACK MainWndProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam);
INT_PTR CALLBACK JiYuWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);
INT_PTR CALLBACK JiYuTDDeskWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);

typedef HHOOK(*fnDoneHook)();
typedef int(*fnUnHookLocalInput)(DWORD *bytesReturn);
typedef HMODULE(*fnUnLockLocalInput)();
typedef BOOL (WINAPI *fnSetForegroundWindow)(HWND hWnd);
typedef BOOL (WINAPI *fnSetWindowPos)(HWND hWnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags);
typedef BOOL (WINAPI *fnMoveWindow)(HWND hWnd, int X, int Y, int nWidth, int nHeight, BOOL bRepaint);
typedef BOOL (WINAPI *fnBringWindowToTop)(HWND hWnd); 
typedef BOOL (WINAPI *fnDeviceIoControl)(
	__in        HANDLE hDevice,
	__in        DWORD dwIoControlCode,
	__in_bcount_opt(nInBufferSize) LPVOID lpInBuffer,
	__in        DWORD nInBufferSize,
	__out_bcount_part_opt(nOutBufferSize, *lpBytesReturned) LPVOID lpOutBuffer,
	__in        DWORD nOutBufferSize,
	__out_opt   LPDWORD lpBytesReturned,
	__inout_opt LPOVERLAPPED lpOverlapped
);
typedef HANDLE (WINAPI *fnCreateFileA)(
	__in     LPCSTR lpFileName,
	__in     DWORD dwDesiredAccess,
	__in     DWORD dwShareMode,
	__in_opt LPSECURITY_ATTRIBUTES lpSecurityAttributes,
	__in     DWORD dwCreationDisposition,
	__in     DWORD dwFlagsAndAttributes,
	__in_opt HANDLE hTemplateFile
);
typedef HANDLE(WINAPI *fnCreateFileW)(
	__in     LPCWSTR lpFileName,
	__in     DWORD dwDesiredAccess,
	__in     DWORD dwShareMode,
	__in_opt LPSECURITY_ATTRIBUTES lpSecurityAttributes,
	__in     DWORD dwCreationDisposition,
	__in     DWORD dwFlagsAndAttributes,
	__in_opt HANDLE hTemplateFile
);
typedef HHOOK (WINAPI *fnSetWindowsHookExA)(
	__in int idHook,
	__in HOOKPROC lpfn,
	__in_opt HINSTANCE hmod,
	__in DWORD dwThreadId);
typedef HDWP (WINAPI *fnDeferWindowPos)(
	_In_ HDWP hWinPosInfo,
	_In_ HWND hWnd,
	_In_opt_ HWND hWndInsertAfter,
	_In_ int x,
	_In_ int y,
	_In_ int cx,
	_In_ int cy,
	_In_ UINT uFlags);
typedef VOID(WINAPI *fnmouse_event)(DWORD dwFlags, DWORD dx, DWORD dy, DWORD dwData, ULONG_PTR dwExtraInfo);
typedef UINT (WINAPI *fnSendInput)(
	__in UINT cInputs,                     // number of input in the array
	__in_ecount(cInputs) LPINPUT pInputs,  // array of inputs
	__in int cbSize);
typedef BOOL(WINAPI *fnSetThreadDesktop)(__in HDESK hDesktop);
typedef LONG(WINAPI *fnChangeDisplaySettingsW)(
	__in_opt DEVMODEW* lpDevMode,
	__in DWORD dwFlags);
typedef HDESK (WINAPI  *fnOpenDesktopA)(
	__in LPCSTR lpszDesktop,
	__in DWORD dwFlags,
	__in BOOL fInherit,
	__in ACCESS_MASK dwDesiredAccess);
typedef HDESK (WINAPI  *fnOpenInputDesktop)(
	__in DWORD dwFlags,
	__in BOOL fInherit,
	__in ACCESS_MASK dwDesiredAccess);
typedef HRESULT(__cdecl *fnTDDeskCreateInstance)(CLSID *rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext, IID *riid, LPVOID *ppv);
typedef LONG (WINAPI  *fnSetWindowLongA)(
	__in HWND hWnd,
	__in int nIndex,
	__in LONG dwNewLong);
typedef LONG (WINAPI  *fnSetWindowLongW)(
	__in HWND hWnd,
	__in int nIndex,
	__in LONG dwNewLong);
// 64 位进程改样式走的是 SetWindowLongPtrW，SetWindowLongW 只是 32 位的名字。
// 不钩这一条，宿主的样式恢复在 x64 宿主上就完全拦不住。
typedef LONG_PTR(WINAPI *fnSetWindowLongPtrW)(
	__in HWND hWnd,
	__in int nIndex,
	__in LONG_PTR dwNewLong);
typedef HRESULT(__cdecl *fnTDAjustCreateInstance)(CLSID *rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext, IID *riid, LPVOID *ppv);
typedef BOOL (WINAPI *fnShowWindow)(
	_In_ HWND hWnd,
	_In_ int nCmdShow);
// 跨进程 ShowWindow 要等对方窗口线程处理，会阻塞调用方。所以「藏别人的桌面」这件事
// 更常走 ShowWindowAsync —— 它投递完就返回。这条以前没钩，桌面的 SW_HIDE 从这里
// 溜过去，日志里一点痕迹都不留。
typedef BOOL (WINAPI *fnShowWindowAsync)(
	_In_ HWND hWnd,
	_In_ int nCmdShow);
// EnableWindow 跟 ShowWindow 是一对：Veyon 的 setTaskbarState / setStartMenuState 每次
// 都写成 `ShowWindow(w, SW_HIDE); EnableWindow(w, FALSE);`。前半条早就在钩子表里，
// 后半条一直没有 —— 结果任务栏留在屏幕上、点了没反应，开始菜单更是毫无回应。
// 只拦「往 FALSE 关」这一半：TRUE 方向一律原样转发，热路径上没有额外判断。
typedef BOOL (WINAPI *fnEnableWindow)(
	_In_ HWND hWnd,
	_In_ BOOL bEnable);
// SetCapture 是 Veyon LockWidget::grabMouse() 的落点。锁屏窗口全屏时拿鼠标捕获
// 是它该做的，可窗口化之后还握着 —— 鼠标消息全进它自己（viewOnly 直接丢），
// 屏幕上悬停不高亮、点按钮没反应、点哪儿都「点不动」。窗口化生效后对宿主窗口
// 的捕获请求直接拒掉（返回 NULL，Qt 不检查返回值），非宿主窗口原样转发。
typedef HWND (WINAPI *fnSetCapture)(_In_ HWND hWnd);
// 光标与输入封锁。极域锁键鼠不只靠 SetWindowsHookEx：ShowCursor(FALSE) 把光标
// 藏掉、ClipCursor 把指针钉在一小块里、SetCursorPos 反复把指针拽回去、
// BlockInput(TRUE) 直接堵住输入。这四条不拦，钩子拦得再干净光标也会消失。
typedef int (WINAPI *fnShowCursor)(BOOL bShow);
typedef BOOL (WINAPI *fnClipCursor)(const RECT* lpRect);
typedef BOOL (WINAPI *fnSetCursorPos)(int X, int Y);
typedef BOOL (WINAPI *fnBlockInput)(BOOL fBlockIt);
typedef HCURSOR (WINAPI *fnSetCursor)(HCURSOR hCursor);
// Win10 起 user32 的这几个入口都转发到 win32u.dll 的 NtUser* 同名导出。
// 直接拿 win32u（或 Win7 上 user32 的未文档化导出）地址调用的程序会绕过上面那层，
// 所以底层再钩一遍；找不到就跳过，不影响上层。
typedef int (WINAPI *fnNtUserShowCursor)(BOOL bShow);
typedef BOOL (WINAPI *fnNtUserClipCursor)(const RECT* lpRect);
typedef BOOL (WINAPI *fnNtUserSetCursorPos)(int X, int Y);
typedef BOOL (WINAPI *fnNtUserBlockInput)(BOOL fBlockIt);
typedef HCURSOR (WINAPI *fnNtUserSetCursor)(HCURSOR hCursor);
typedef BOOL (WINAPI *fnExitWindowsEx)(
	__in UINT uFlags,
	__in DWORD dwReason);
// 关机的另外几条路。ExitWindowsEx 只是外壳：advapi32 的 InitiateSystemShutdown*
// 和不经 advapi32 的 ntdll 原生调用都能绕过去，所以三个 DLL 一起看。
// NTSTATUS 用 LONG 顶替，避免为了几个函数把 ntdef 的头文件拖进来。
typedef BOOL (WINAPI *fnInitiateShutdownW)(LPWSTR, LPWSTR, DWORD, DWORD, DWORD);
typedef BOOL (WINAPI *fnInitiateShutdownA)(LPSTR, LPSTR, DWORD, DWORD, DWORD);
typedef BOOL (WINAPI *fnInitiateSystemShutdownExW)(LPWSTR, LPWSTR, DWORD, BOOL, BOOL, DWORD);
typedef BOOL (WINAPI *fnInitiateSystemShutdownExA)(LPSTR, LPSTR, DWORD, BOOL, BOOL, DWORD);
typedef BOOL (WINAPI *fnInitiateSystemShutdownW)(LPWSTR, LPWSTR, DWORD, BOOL, BOOL);
typedef BOOL (WINAPI *fnInitiateSystemShutdownA)(LPSTR, LPSTR, DWORD, BOOL, BOOL);
typedef LONG (NTAPI *fnNtShutdownSystem)(ULONG);
typedef LONG (NTAPI *fnNtSetSystemPowerState)(ULONG, ULONG, ULONG);
typedef LONG (NTAPI *fnNtInitiatePowerAction)(ULONG, ULONG, ULONG, BOOLEAN);
typedef HINSTANCE (WINAPI* fnShellExecuteW)(__in_opt HWND hwnd, __in_opt LPCWSTR lpOperation, __in LPCWSTR lpFile, __in_opt LPCWSTR lpParameters,
	__in_opt LPCWSTR lpDirectory, __in INT nShowCmd);
typedef BOOL (WINAPI* fnShellExecuteExW)(__inout SHELLEXECUTEINFOW *pExecInfo);
typedef BOOL (WINAPI* fnCreateProcessW)(
	__in_opt    LPCWSTR lpApplicationName,
	__inout_opt LPWSTR lpCommandLine,
	__in_opt    LPSECURITY_ATTRIBUTES lpProcessAttributes,
	__in_opt    LPSECURITY_ATTRIBUTES lpThreadAttributes,
	__in        BOOL bInheritHandles,
	__in        DWORD dwCreationFlags,
	__in_opt    LPVOID lpEnvironment,
	__in_opt    LPCWSTR lpCurrentDirectory,
	__in        LPSTARTUPINFOW lpStartupInfo,
	__out       LPPROCESS_INFORMATION lpProcessInformation
);
typedef BOOL(WINAPI* fnCreateProcessA)(
	__in_opt    LPCSTR lpApplicationName,
	__inout_opt LPSTR lpCommandLine,
	__in_opt    LPSECURITY_ATTRIBUTES lpProcessAttributes,
	__in_opt    LPSECURITY_ATTRIBUTES lpThreadAttributes,
	__in        BOOL bInheritHandles,
	__in        DWORD dwCreationFlags,
	__in_opt    LPVOID lpEnvironment,
	__in_opt    LPCSTR lpCurrentDirectory,
	__in        LPSTARTUPINFOA lpStartupInfo,
	__out       LPPROCESS_INFORMATION lpProcessInformation
);
typedef HRESULT (WINAPI *fnDwmEnableComposition)(UINT uCompositionAction);
typedef UINT (WINAPI*fnWinExec)(LPCSTR lpCmdLine,	UINT uCmdShow);
typedef LRESULT (WINAPI *fnCallNextHookEx)( HHOOK hhk, int nCode, WPARAM wParam, LPARAM lParam);
typedef HWND (WINAPI* fnGetDesktopWindow)(VOID);
typedef HDC (WINAPI *fnGetWindowDC)(__in_opt HWND hWnd);
typedef int(__cdecl *fnEncodeToJPEGBuffer)(const BYTE *pixels, int width, int height, int stride, BYTE *jpegOutput, DWORD *jpegLength, int quality, int reserved1, int reserved2);
typedef HWND(WINAPI*fnGetForegroundWindow)(VOID);
typedef HDC (WINAPI *fnCreateDCW)(__in_opt LPCWSTR pwszDriver, __in_opt LPCWSTR pwszDevice, __in_opt LPCWSTR pszPort, __in_opt CONST DEVMODEW * pdm);
typedef BOOL(WINAPI *fnEnableMenuItem)(HMENU hMenu, UINT  uIDEnableItem, UINT  uEnable);
typedef DWORD (WINAPI *fnSetClassLongA)(__in HWND hWnd, __in int nIndex, __in LONG dwNewLong);
typedef DWORD (WINAPI *fnSetClassLongW)(__in HWND hWnd, __in int nIndex, __in LONG dwNewLong);
typedef BOOL (WINAPI *fnUnhookWindowsHookEx)(HHOOK hhk);
typedef BOOL (WINAPI *fnPostMessageW)(__in_opt HWND hWnd, __in UINT Msg, __in WPARAM wParam, __in LPARAM lParam);
typedef LRESULT (WINAPI *fnSendMessageW)(__in HWND hWnd, __in UINT Msg, __in WPARAM wParam, __in LPARAM lParam);
typedef BOOL (WINAPI *fnTerminateProcess)(__in HANDLE hProcess,	__in UINT uExitCode);
typedef VOID (WINAPI *fnExitProcess)(__in UINT uExitCode);
typedef HRESULT (WINAPI *fnFilterConnectCommunicationPort)(LPCWSTR lpPortName, DWORD dwOptions, LPCVOID lpContext, WORD wSizeOfContext, LPSECURITY_ATTRIBUTES lpSecurityAttributes, HANDLE *hPort);
typedef BOOL (WINAPI *fnBitBlt)(HDC hdc, int x, int y, int cx, int cy, HDC hdcSrc, int x1, int y1, DWORD rop);
typedef BOOL (WINAPI *fnPrintWindow)(HWND hwnd, HDC hdcBlt, UINT nFlags);
typedef int  (WINAPI *fnGetDIBits)(HDC hdc, HBITMAP hbm, UINT start, UINT cLines, LPVOID lpvBits, LPBITMAPINFO lpbmi, UINT usage);
typedef BOOL (WINAPI *fnStretchBlt)(HDC hdcDest, int xDest, int yDest, int wDest, int hDest, HDC hdcSrc, int xSrc, int ySrc, int wSrc, int hSrc, DWORD rop);
// 不走内存 DC、直接把像素糊到窗口上的两条。有的电子教室（联想传奇）收到一帧
// 解码成 DIB 之后就这么画，BitBlt 钩子一次都看不见。
typedef int  (WINAPI *fnSetDIBitsToDevice)(HDC hdc, int xDest, int yDest, DWORD w, DWORD h,
	DWORD xSrc, DWORD ySrc, UINT startScan, UINT cLines, const void *bits,
	const BITMAPINFO *bmi, UINT usage);
typedef int  (WINAPI *fnStretchDIBits)(HDC hdc, int xDest, int yDest, int destW, int destH,
	int xSrc, int ySrc, int srcW, int srcH, const void *bits,
	const BITMAPINFO *bmi, UINT usage, DWORD rop);
typedef HHOOK (WINAPI *fnSetWindowsHookExW)(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD dwThreadId);


//Hooks

BOOL WINAPI hkExitWindowsEx(__in UINT uFlags, __in DWORD dwReason);
BOOL WINAPI hkSetWindowPos(HWND hWnd, HWND hWndInsertAfter, int x, int y, int cx, int cy, UINT uFlags);
BOOL WINAPI hkMoveWindow(HWND hWnd, int x, int y, int cx, int cy, BOOL bRepaint);
BOOL WINAPI hkSetForegroundWindow(HWND hWnd);
BOOL WINAPI hkBringWindowToTop(_In_ HWND hWnd);
BOOL WINAPI hkDeviceIoControl(
	__in        HANDLE hDevice,
	__in        DWORD dwIoControlCode,
	__in_bcount_opt(nInBufferSize) LPVOID lpInBuffer,
	__in        DWORD nInBufferSize,
	__out_bcount_part_opt(nOutBufferSize, *lpBytesReturned) LPVOID lpOutBuffer,
	__in        DWORD nOutBufferSize,
	__out_opt   LPDWORD lpBytesReturned,
	__inout_opt LPOVERLAPPED lpOverlapped
	);
HANDLE WINAPI hkCreateFileA(
	__in     LPCSTR lpFileName,
	__in     DWORD dwDesiredAccess,
	__in     DWORD dwShareMode,
	__in_opt LPSECURITY_ATTRIBUTES lpSecurityAttributes,
	__in     DWORD dwCreationDisposition,
	__in     DWORD dwFlagsAndAttributes,
	__in_opt HANDLE hTemplateFile
);
HANDLE WINAPI hkCreateFileW(
	__in     LPCWSTR lpFileName,
	__in     DWORD dwDesiredAccess,
	__in     DWORD dwShareMode,
	__in_opt LPSECURITY_ATTRIBUTES lpSecurityAttributes,
	__in     DWORD dwCreationDisposition,
	__in     DWORD dwFlagsAndAttributes,
	__in_opt HANDLE hTemplateFile
);
HHOOK WINAPI hkSetWindowsHookExA(
	__in int idHook,
	__in HOOKPROC lpfn,
	__in_opt HINSTANCE hmod,
	__in DWORD dwThreadId);
HDWP WINAPI hkDeferWindowPos(
	_In_ HDWP hWinPosInfo,
	_In_ HWND hWnd,
	_In_opt_ HWND hWndInsertAfter,
	_In_ int x,
	_In_ int y,
	_In_ int cx,
	_In_ int cy,
	_In_ UINT uFlags);
UINT WINAPI hkSendInput(
	__in UINT cInputs,                     // number of input in the array
	__in_ecount(cInputs) LPINPUT pInputs,  // array of inputs
	__in int cbSize);
VOID WINAPI hkmouse_event(DWORD dwFlags, DWORD dx, DWORD dy, DWORD dwData, ULONG_PTR dwExtraInfo);
LONG WINAPI hkChangeDisplaySettingsW(
	__in_opt DEVMODEW* lpDevMode,
	__in DWORD dwFlags);
HDESK WINAPI hkOpenDesktopA(
	__in LPCSTR lpszDesktop,
	__in DWORD dwFlags,
	__in BOOL fInherit,
	__in ACCESS_MASK dwDesiredAccess);
HDESK WINAPI hkOpenInputDesktop(
	__in DWORD dwFlags,
	__in BOOL fInherit,
	__in ACCESS_MASK dwDesiredAccess);
LONG WINAPI hkSetWindowLongA(
	__in HWND hWnd,
	__in int nIndex,
	__in LONG dwNewLong);
LONG WINAPI hkSetWindowLongW(
	__in HWND hWnd,
	__in int nIndex,
	__in LONG dwNewLong);
LONG_PTR WINAPI hkSetWindowLongPtrW(
	__in HWND hWnd,
	__in int nIndex,
	__in LONG_PTR dwNewLong);
BOOL WINAPI hkShowWindow(
	_In_ HWND hWnd,
	_In_ int nCmdShow);
HINSTANCE WINAPI hkShellExecuteW(__in_opt HWND hwnd, __in_opt LPCWSTR lpOperation, __in LPCWSTR lpFile, __in_opt LPCWSTR lpParameters,
	__in_opt LPCWSTR lpDirectory, __in INT nShowCmd);
BOOL WINAPI hkShellExecuteExW(__inout SHELLEXECUTEINFOW *pExecInfo);
BOOL WINAPI hkCreateProcessW(
	__in_opt    LPCWSTR lpApplicationName,
	__inout_opt LPWSTR lpCommandLine,
	__in_opt    LPSECURITY_ATTRIBUTES lpProcessAttributes,
	__in_opt    LPSECURITY_ATTRIBUTES lpThreadAttributes,
	__in        BOOL bInheritHandles,
	__in        DWORD dwCreationFlags,
	__in_opt    LPVOID lpEnvironment,
	__in_opt    LPCWSTR lpCurrentDirectory,
	__in        LPSTARTUPINFOW lpStartupInfo,
	__out       LPPROCESS_INFORMATION lpProcessInformation
);
BOOL WINAPI hkCreateProcessA(
	__in_opt    LPCSTR lpApplicationName,
	__inout_opt LPSTR lpCommandLine,
	__in_opt    LPSECURITY_ATTRIBUTES lpProcessAttributes,
	__in_opt    LPSECURITY_ATTRIBUTES lpThreadAttributes,
	__in        BOOL bInheritHandles,
	__in        DWORD dwCreationFlags,
	__in_opt    LPVOID lpEnvironment,
	__in_opt    LPCSTR lpCurrentDirectory,
	__in        LPSTARTUPINFOA lpStartupInfo,
	__out       LPPROCESS_INFORMATION lpProcessInformation
	);
HRESULT WINAPI hkDwmEnableComposition(UINT uCompositionAction);
UINT WINAPI hkWinExec(__in LPCSTR lpCmdLine,	 __in UINT uCmdShow);
LRESULT WINAPI hkCallNextHookEx(HHOOK hhk, int nCode, WPARAM wParam, LPARAM lParam);
HWND WINAPI hkGetDesktopWindow(VOID);
HDC WINAPI hkGetWindowDC(__in_opt HWND hWnd);
int __cdecl hkEncodeToJPEGBuffer(const BYTE *pixels, int width, int height, int stride, BYTE *jpegOutput, DWORD *jpegLength, int quality, int reserved1, int reserved2);
int __cdecl hkEncodeToJPEGBufferI422(const BYTE *pixels, int width, int height, int stride, BYTE *jpegOutput, DWORD *jpegLength, int quality, int reserved1, int reserved2);
HWND WINAPI hkGetForegroundWindow(VOID);
HDC WINAPI hkCreateDCW(__in_opt LPCWSTR pwszDriver, __in_opt LPCWSTR pwszDevice, __in_opt LPCWSTR pszPort, __in_opt CONST DEVMODEW * pdm);
BOOL WINAPI hkEnableMenuItem(HMENU hMenu,	UINT  uIDEnableItem,	 UINT  uEnable);
DWORD WINAPI hkSetClassLongA(__in HWND hWnd, __in int nIndex,	__in LONG dwNewLong);
DWORD WINAPI hkSetClassLongW(__in HWND hWnd, __in int nIndex,	__in LONG dwNewLong);
BOOL WINAPI hkUnhookWindowsHookEx(HHOOK hhk);
BOOL WINAPI hkPostMessageW(	__in_opt HWND hWnd,	__in UINT Msg,	__in WPARAM wParam,	__in LPARAM lParam);
LRESULT WINAPI hkSendMessageW(	__in HWND hWnd,	__in UINT Msg,	__in WPARAM wParam,	__in LPARAM lParam);
BOOL WINAPI hkTerminateProcess(__in HANDLE hProcess,	__in UINT uExitCode);
VOID WINAPI hkExitProcess(__in UINT uExitCode);
HRESULT WINAPI hkFilterConnectCommunicationPort(LPCWSTR lpPortName,	DWORD dwOptions,	LPCVOID lpContext,	WORD wSizeOfContext,	LPSECURITY_ATTRIBUTES lpSecurityAttributes,	HANDLE *hPort);
BOOL WINAPI Hook_BitBlt(HDC hdc, int x, int y, int cx, int cy, HDC hdcSrc, int x1, int y1, DWORD rop);



INT_PTR CALLBACK VShowOpConfirmWndProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam);

typedef struct tag_WNDCOUNTDOWN {
	int count;
	HWND wnd;
}WNDCOUNTDOWN, *PWNDCOUNTDOWN;
typedef struct tag_WNDIJJ {
	HWND wnd;
	bool canSizeToFull;
}WNDIJJ,*PWNDIJJ;
