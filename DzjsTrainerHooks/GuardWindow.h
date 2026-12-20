#pragma once
// GuardWindow: 该域的 detour 实现。共享状态见 HooksCommon.h，安装顺序见 HookRegistry.cpp。
#include "HooksCommon.h"

BOOL WINAPI hkSetForegroundWindow(HWND hWnd);
BOOL WINAPI hkSetWindowPos(HWND hWnd, HWND hWndInsertAfter, int x, int y, int cx, int cy, UINT uFlags);
HDWP WINAPI hkDeferWindowPos(HDWP hWinPosInfo, HWND hWnd, HWND hWndInsertAfter, int x, int y, int cx, int cy, UINT uFlags);
BOOL WINAPI hkMoveWindow(HWND hWnd, int x, int y, int cx, int cy, BOOL bRepaint);
BOOL WINAPI hkBringWindowToTop(HWND hWnd);
LONG WINAPI hkSetWindowLongA(HWND hWnd, int nIndex, LONG dwNewLong);
LONG WINAPI hkSetWindowLongW(HWND hWnd, int nIndex, LONG dwNewLong);
BOOL WINAPI hkShowWindow(HWND hWnd, int nCmdShow);
BOOL WINAPI hkShowWindowAsync(HWND hWnd, int nCmdShow);
// shell 被 EnableWindow(FALSE) 设成不可用的那一半（任务栏点了没反应、开始菜单打不开）。
BOOL WINAPI hkEnableWindow(HWND hWnd, BOOL bEnable);
// 窗口化后拒掉宿主的 SetCapture（LockWidget 的 grabMouse）：否则鼠标消息全进
// 锁屏窗口，其它窗口悬停不高亮、点不动。
HWND WINAPI hkSetCapture(HWND hWnd);
BOOL WINAPI hkEnableMenuItem(HMENU hMenu, UINT uIDEnableItem, UINT uEnable);
DWORD WINAPI hkSetClassLongA(HWND hWnd, int nIndex, LONG dwNewLong);
DWORD WINAPI hkSetClassLongW(HWND hWnd, int nIndex, LONG dwNewLong);
HWND WINAPI hkGetForegroundWindow(VOID);
HWND WINAPI hkGetDesktopWindow(VOID);
HDC WINAPI hkGetWindowDC(__in_opt HWND hWnd);
HDC WINAPI hkCreateDCW(LPCWSTR pwszDriver, LPCWSTR pwszDevice, LPCWSTR pszPort, const DEVMODEW * pdm);
HRESULT WINAPI hkDwmEnableComposition(UINT uCompositionAction);
// 截屏另外三条路（Display 域，实现放在 GuardWindow.cpp 与既有 DC 钩同处）。
BOOL WINAPI hkPrintWindow(HWND hwnd, HDC hdcBlt, UINT nFlags);
int  WINAPI hkGetDIBits(HDC hdc, HBITMAP hbm, UINT start, UINT cLines, LPVOID lpvBits, LPBITMAPINFO lpbmi, UINT usage);
BOOL WINAPI hkStretchBlt(HDC hdcDest, int xDest, int yDest, int wDest, int hDest, HDC hdcSrc, int xSrc, int ySrc, int wSrc, int hSrc, DWORD rop);
// 不走内存 DC 的两条贴图路径（只给强制窗口化装）。见 TryScaleRenderDib。
int  WINAPI hkSetDIBitsToDevice(HDC hdc, int xDest, int yDest, DWORD w, DWORD h,
                                DWORD xSrc, DWORD ySrc, UINT startScan, UINT cLines,
                                const void *bits, const BITMAPINFO *bmi, UINT usage);
int  WINAPI hkStretchDIBits(HDC hdc, int xDest, int yDest, int destW, int destH,
                            int xSrc, int ySrc, int srcW, int srcH, const void *bits,
                            const BITMAPINFO *bmi, UINT usage, DWORD rop);
LONG WINAPI hkChangeDisplaySettingsW(DEVMODEW* lpDevMode, DWORD dwFlags);
HDESK WINAPI hkOpenDesktopA(LPCSTR lpszDesktop, DWORD dwFlags, BOOL fInherit, ACCESS_MASK dwDesiredAccess);
HDESK WINAPI hkOpenInputDesktop(DWORD dwFlags,BOOL fInherit, ACCESS_MASK dwDesiredAccess);

namespace GuardWindow {
    constexpr HookDomain Domain = HookDomain::Window;
    int HookCount();   // 已安装的钩子数，由 HookRegistry.cpp 按域统计
    // 这次调用是不是在读整个桌面。认两种源：WindowFromDC == 桌面窗口的窗口 DC，
    // 以及 CreateDCW(L"DISPLAY") 出来的显示 DC（WindowFromDC 对它返回 NULL）。
    // 必须连目的端一起判 —— 显示 DC 也是合法的绘制目标，只看源会把宿主自己的
    // 画面贴掉。三个截屏钩子与 BitBlt 帧替换都走它，定义在 GuardWindow.cpp。
    bool IsScreenCaptureInto(HDC src, HDC dest);
    // GetDIBits 专用：hdc 只是格式上下文，像素来自 hbm，所以要按位图尺寸把关。
    bool IsScreenDibSource(HDC hdc, HBITMAP hbm);
    // 把「整帧 1:1 贴进渲染子窗口」改写成「整帧缩放到客户区」。命中返回 true，
    // 调用方（Hook_BitBlt）直接返回，不再走原来的贴图。定义在 GuardWindow.cpp。
    bool TryScaleRenderBlit(HDC hdcDest, int x, int y, int cx, int cy,
                            HDC hdcSrc, int x1, int y1, DWORD rop);
    // 同一件事，给「不建内存 DC、直接把解码好的 DIB 糊到窗口上」的产品用。
    // 只认整帧；局部块原样放行。命中返回 true，调用方直接返回成功。
    bool TryScaleRenderDib(HDC hdcDest, int x, int y, int cx, int cy,
                           const void *bits, const BITMAPINFO *bmi, UINT usage, DWORD rop);

    // 宿主自己的「全屏 / 置顶」入口（它的系统菜单项、工具条按钮）也走这套记录。
    // 不接这两个口子的话，宿主那条老逻辑会绕过记录表各改各的，同一件事两种结果。
    // 都返回改完之后的状态：是否全屏、是否置顶。
    bool ToggleFullScreen(HWND hWnd);
    bool ToggleTopmost(HWND hWnd);

    // 菜单里关窗口之前已经弹过「无法恢复」的确认。取走即清，返回 true 表示
    // 这个 hwnd 刚确认过，调用方的 SC_CLOSE 处理不必再问第二遍。
    bool ConsumeCloseConfirm(HWND hWnd);
}
