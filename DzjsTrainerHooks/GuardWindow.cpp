#include "HooksCommon.h"
#include "GuardWindow.h"
#include "ReplaceCodec.h"

// ===== GuardWindow ============================================================
// 从 DzjsTrainerHooks.cpp 机械迁出，函数体逐字节保持原样。

// ===== 强制窗口化 ============================================================
// 电子教室的「全屏」无非是 SetWindowPos(0, 0, 屏宽, 屏高) 加一个 TOPMOST。以前的
// 做法是把整个请求吞掉 —— 宿主那边还以为自己已经铺满了，底下的绘制层照旧按全屏
// 画，屏幕上就只剩一片黑。这里改成「把请求改小再放行」：宿主知道自己是窗口，画面
// 跟着缩，用户还能自己拖边框调整。用户调过的尺寸按窗口类记下来，下次同类窗口直接
// 用那个比例，不用每次重调。

struct VEduClassSize {
	WCHAR cls[48];
	int   percent;
	ULONGLONG tick;
};

struct VEduTrackedWindow {
	HWND  hwnd;
	WCHAR cls[48];
	int   cx, cy;          // 上次由我们摆成的尺寸，用来判断用户有没有动过
	ULONGLONG tick;
};

static SRWLOCK g_eduWinLock = SRWLOCK_INIT;
static VEduClassSize g_eduClassSizes[8] = {};
static VEduTrackedWindow g_eduTracked[12] = {};

// 拖动代理（定义在下面）。清理跟踪表时要先把子类过程摘掉。
static void VEduRemoveDragProxy(HWND hWnd);

// ===== 重入闸 ================================================================
// 窗口钩子自己会调 Get/SetWindowLong，宿主的窗口过程里也常反过来调窗口 API
// （DefWindowProc 就是）。没有这道闸就会一层套一层，里层正好踩在宿主半初始化
// 的状态上 —— 伽卡他卡 Student.exe 崩在 0x466B4A 那类地方就是这么来的。
// 只有最外层走完整逻辑，里层一律原样透传。
static __declspec(thread) int g_winHookDepth = 0;

struct VWinHookGate
{
	const bool outer;
	explicit VWinHookGate(const wchar_t* api) : outer(g_winHookDepth == 0)
	{
		++g_winHookDepth;
		if (!outer) {
			static volatile LONG s_reentry = 0;
			if (InterlockedIncrement(&s_reentry) <= 40)
				VDebugLog(L"window hook re-entry api=%s depth=%d", api, g_winHookDepth - 1);
		}
	}
	~VWinHookGate() { --g_winHookDepth; }
};

static void VEduClassNameOf(HWND hWnd, WCHAR* out, int cch)
{
	if (!out || cch <= 0) return;
	out[0] = 0;
	if (hWnd) GetClassNameW(hWnd, out, cch);
}

static int VEduRememberedPercent(const WCHAR* cls)
{
	if (!cls || !cls[0]) return 0;
	int result = 0;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduClassSizes); ++i) {
		if (g_eduClassSizes[i].percent > 0 && wcscmp(g_eduClassSizes[i].cls, cls) == 0) {
			result = g_eduClassSizes[i].percent;
			break;
		}
	}
	ReleaseSRWLockShared(&g_eduWinLock);
	return result;
}

static void VEduRememberPercent(const WCHAR* cls, int percent)
{
	if (!cls || !cls[0] || percent <= 0) return;
	if (percent < 25) percent = 25;
	if (percent > 95) percent = 95;
	AcquireSRWLockExclusive(&g_eduWinLock);
	int slot = -1;
	int oldest = 0;
	for (int i = 0; i < _countof(g_eduClassSizes); ++i) {
		if (g_eduClassSizes[i].percent > 0 && wcscmp(g_eduClassSizes[i].cls, cls) == 0) { slot = i; break; }
		if (g_eduClassSizes[i].percent <= 0) { slot = i; break; }
		if (g_eduClassSizes[i].tick < g_eduClassSizes[oldest].tick) oldest = i;
	}
	if (slot < 0) slot = oldest;
	wcscpy_s(g_eduClassSizes[slot].cls, cls);
	g_eduClassSizes[slot].percent = percent;
	g_eduClassSizes[slot].tick = GetTickCount64();
	ReleaseSRWLockExclusive(&g_eduWinLock);
}

// 这个窗口是不是被我们改过。巡查要靠它认人：改过之后窗口有了标题栏，
// 「有标题栏就不碰」这条规则会把宿主后来又撑开的窗口一直放过。
static bool VEduIsTracked(HWND hWnd)
{
	if (!hWnd) return false;
	bool found = false;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd == hWnd) { found = true; break; }
	}
	ReleaseSRWLockShared(&g_eduWinLock);
	return found;
}

static void VEduTrackWindow(HWND hWnd, int cx, int cy)
{
	if (!hWnd) return;
	WCHAR cls[48];
	VEduClassNameOf(hWnd, cls, _countof(cls));
	AcquireSRWLockExclusive(&g_eduWinLock);
	int slot = -1;
	int oldest = 0;
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd == hWnd) { slot = i; break; }
		if (!g_eduTracked[i].hwnd) { slot = i; break; }
		if (g_eduTracked[i].tick < g_eduTracked[oldest].tick) oldest = i;
	}
	if (slot < 0) slot = oldest;
	g_eduTracked[slot].hwnd = hWnd;
	wcscpy_s(g_eduTracked[slot].cls, cls);
	g_eduTracked[slot].cx = cx;
	g_eduTracked[slot].cy = cy;
	g_eduTracked[slot].tick = GetTickCount64();
	ReleaseSRWLockExclusive(&g_eduWinLock);
}

static void VEduResetAnswers();

void VEduResetWindowedState()
{
	// 卸载前必须把子类过程摘掉：DLL 一卸，窗口过程里那一跳就指向不存在的代码，
	// 宿主下次收到鼠标消息直接崩。
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i)
		if (g_eduTracked[i].hwnd) VEduRemoveDragProxy(g_eduTracked[i].hwnd);
	ReleaseSRWLockShared(&g_eduWinLock);
	AcquireSRWLockExclusive(&g_eduWinLock);
	SecureZeroMemory(g_eduTracked, sizeof(g_eduTracked));
	SecureZeroMemory(g_eduClassSizes, sizeof(g_eduClassSizes));
	ReleaseSRWLockExclusive(&g_eduWinLock);
	VEduResetAnswers();
}

static bool VEduCoversMonitor(HWND hWnd, int cx, int cy);
static bool VEduIsOwnWindow(HWND hWnd);

// ===== 全屏请求的询问 ========================================================
// 「先问一句」这条路径按窗口记答案：广播时宿主会连着发一串全屏请求（改尺寸、
// 再置顶、再改一次），每帧问一次没法用。同一个窗口在 10 分钟内沿用第一次的答案；
// 窗口标题/用途变了、10 分钟过了会重新问。
//
// 框是从**调用线程**弹的，也就是宿主自己的 UI 线程 —— 它本来就是要抢屏幕，
// 停下来等一句话不影响它。但在框里 pumping 消息会让同一路径重入，所以用
// g_eduAsking 挡住重入：正在问的时候不叠第二层框，也不放行宿主的新请求 ——
// 只让框自己的窗口操作过去，其余照常改小、摘置顶，免得广播层把框盖住。
struct VEduAnswer {
	HWND      hwnd;
	bool      allow;
	ULONGLONG tick;
};

static VEduAnswer g_eduAnswers[8] = {};
static SRWLOCK g_eduAnswerLock = SRWLOCK_INIT;
static volatile LONG g_eduAsking = 0;

static const ULONGLONG kEduAnswerTtlMs = 10ULL * 60 * 1000;
static const WCHAR kEduAskTitle[] = L"极宇训练器 - 全屏请求";
// 框要是没人答，宿主就一直停在那儿。30 秒后自己关掉，按「否」处理。
static const int kEduAskTimeoutSec = 30;

// 询问框自己的窗口：#32770 加我们起的标题。询问期间只有它原样放行 —— 宿主这时
// 候还会把广播窗口再撑满、再置顶，全都放行的话框就被压在后面，用户只看到屏幕
// 铺满，根本不知道有东西在等他回答。
static bool VEduIsAskBox(HWND hWnd)
{
	if (!hWnd) return false;
	WCHAR cls[16] = {};
	if (!GetClassNameW(hWnd, cls, _countof(cls)) || wcscmp(cls, L"#32770") != 0) return false;
	WCHAR title[64] = {};
	VWindowTitle(hWnd, title, _countof(title));
	return wcscmp(title, kEduAskTitle) == 0;
}

// 框开着的时候窗口钩子只给框自己放行：这个框也是窗口，摘掉它的置顶就会藏到
// 广播层后面去 —— 用户看不见框、宿主又在等那句回答，两边一起卡住。
static DWORD WINAPI VEduAskTimeoutThread(LPVOID param)
{
	// 等框真出来再开始计时：CreateWindow 之前的那点时间不算。
	for (int i = 0; i < 50; ++i) {
		Sleep(100);
		HWND box = FindWindowW(L"#32770", kEduAskTitle);
		if (!box) continue;
		// 框刚建出来的时候宿主的广播层可能已经是 TOPMOST，框被压在后面。
		// 这里主动抬一次，抬完再开始计时。
		SetWindowPos(box, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
		break;
	}
	Sleep(static_cast<DWORD>(kEduAskTimeoutSec) * 1000);
	HWND box = FindWindowW(L"#32770", kEduAskTitle);
	if (box) PostMessageW(box, WM_CLOSE, 0, 0);
	return 0;
}

static void VEduResetAnswers()
{
	AcquireSRWLockExclusive(&g_eduAnswerLock);
	SecureZeroMemory(g_eduAnswers, sizeof(g_eduAnswers));
	ReleaseSRWLockExclusive(&g_eduAnswerLock);
}

// 查这个窗口上一次答的是什么。查不到返回 false（该问了）。
static bool VEduLookupAnswer(HWND hWnd, bool& allow)
{
	allow = false;
	if (!hWnd) return false;
	const ULONGLONG now = GetTickCount64();
	bool found = false;
	AcquireSRWLockShared(&g_eduAnswerLock);
	for (int i = 0; i < _countof(g_eduAnswers); ++i) {
		if (g_eduAnswers[i].hwnd != hWnd) continue;
		if (now - g_eduAnswers[i].tick > kEduAnswerTtlMs) break;
		allow = g_eduAnswers[i].allow;
		found = true;
		break;
	}
	ReleaseSRWLockShared(&g_eduAnswerLock);
	return found;
}

static void VEduRememberAnswer(HWND hWnd, bool allow)
{
	if (!hWnd) return;
	const ULONGLONG now = GetTickCount64();
	AcquireSRWLockExclusive(&g_eduAnswerLock);
	int slot = -1;
	int oldest = 0;
	for (int i = 0; i < _countof(g_eduAnswers); ++i) {
		if (g_eduAnswers[i].hwnd == hWnd) { slot = i; break; }
		if (!g_eduAnswers[i].hwnd) { slot = i; break; }
		if (g_eduAnswers[i].tick < g_eduAnswers[oldest].tick) oldest = i;
	}
	if (slot < 0) slot = oldest;
	g_eduAnswers[slot].hwnd = hWnd;
	g_eduAnswers[slot].allow = allow;
	g_eduAnswers[slot].tick = now;
	ReleaseSRWLockExclusive(&g_eduAnswerLock);
}

// 这个窗口是不是刚被「允许全屏」过。置顶拦截要认它：用户点了允许，再把人家的
// 置顶摘掉，广播窗口就会缩到别的窗口后面去。
static bool VEduFullScreenAllowed(HWND hWnd)
{
	bool allow = false;
	if (!askFullScreen) return false;
	return VEduLookupAnswer(hWnd, allow) && allow;
}

// 返回值：true = 放行全屏，false = 改成窗口。
static bool VEduAskFullScreen(HWND hWnd, int cx, int cy)
{
	bool allow = false;
	if (VEduLookupAnswer(hWnd, allow)) return allow;
	if (InterlockedCompareExchange(&g_eduAsking, 1, 0) != 0) return true;

	WCHAR cls[48] = {};
	VEduClassNameOf(hWnd, cls, _countof(cls));
	WCHAR title[128] = {};
	VWindowTitle(hWnd, title, _countof(title));

	WCHAR text[768];
	swprintf_s(text,
		L"「%s」请求铺满整个屏幕（%d × %d）。\n\n"
		L"选「是」：照它说的全屏。\n"
		L"选「否」：改成工作区 %d%% 的可拖动窗口，可以自己拉大小。\n\n"
		L"同一个窗口 10 分钟内不再询问。",
		title[0] ? title : (cls[0] ? cls : L"电子教室"), cx, cy, windowedPercent);

	HANDLE timeout = CreateThread(NULL, 0, VEduAskTimeoutThread, NULL, 0, NULL);
	if (timeout) CloseHandle(timeout);

	// 框要压在置顶窗口上面：MB_TOPMOST 之外再给个前台，宿主的广播层抢不走。
	const int answer = MessageBoxW(hWnd, text, kEduAskTitle,
		MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND | MB_DEFBUTTON1);
	InterlockedExchange(&g_eduAsking, 0);

	allow = (answer == IDYES);
	VEduRememberAnswer(hWnd, allow);
	VDebugLog(L"windowed ask hwnd=%p class=%s title=%s %dx%d -> %s",
		hWnd, cls[0] ? cls : L"-", title[0] ? title : L"-", cx, cy,
		allow ? L"allow" : L"windowed");
	// 也送一份到主日志：「到底问没问、答的是什么」是用户反馈里最先要确认的事，
	// 钩子自己的 debug 日志在宿主目录里，用户不一定会翻。
	VNotifyFullScreenAsk(cls, allow, cx, cy);
	return allow;
}

// 全屏请求的最终裁决：要不要改写成窗口。askFullScreen 打开时先问一句。
static bool VEduShouldWindow(HWND hWnd, int cx, int cy)
{
	if (!loaded || !forceWindowed || !hWnd) return false;
	// 别人的窗口不归我们管，也不该为它弹询问框。
	if (!VEduIsOwnWindow(hWnd)) return false;
	if (!VEduCoversMonitor(hWnd, cx, cy)) return false;
	// 还没显示出来的窗口没法问，也没人看得见回答：直接按窗口摆好，等它 show
	// 出来已经是小窗了。以前这里直接放行，广播画面刚好是在隐藏状态下摆尺寸的，
	// 于是屏幕上照样铺满一整块 —— 钩子「拦了」，只是拦成了放行。
	if (!IsWindowVisible(hWnd)) return true;
	// 已经在问：别叠第二层框，也别放行 —— 宿主这时候还会把广播窗口撑满、置顶，
	// 放行就等于让广播层盖到框上面。直接按窗口摆好，等这一轮答完再说。
	if (g_eduAsking) return true;
	if (askFullScreen && VEduAskFullScreen(hWnd, cx, cy)) return false;
	return true;
}

// 请求里的尺寸是否铺满整块显示器。工作区（扣除任务栏）不算：那是最大化的尺寸，
// 用户自己要的，拦下来就成了「无法自己放大」。电子教室的广播画面用的是整块屏，
// 高度连任务栏那块也一起占了。
static bool VEduCoversMonitor(HWND hWnd, int cx, int cy)
{
	if (cx <= 0 || cy <= 0) return false;
	MONITORINFO mi = { sizeof(mi) };
	HMONITOR mon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
	if (!mon || !GetMonitorInfoW(mon, &mi)) {
		return cx >= screenWidth - 2 && cy >= screenHeight - 2;
	}
	const int mw = mi.rcMonitor.right - mi.rcMonitor.left;
	const int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
	return cx >= mw - 2 && cy >= mh - 2;
}

// 算一块窗口化后的矩形：工作区的百分比，居中。类名有记忆就用记忆里的比例。
static void VEduWindowedRect(HWND hWnd, int& x, int& y, int& cx, int& cy)
{
	MONITORINFO mi = { sizeof(mi) };
	HMONITOR mon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
	if (!mon || !GetMonitorInfoW(mon, &mi)) {
		mi.rcWork.left = 0;
		mi.rcWork.top = 0;
		mi.rcWork.right = screenWidth;
		mi.rcWork.bottom = screenHeight;
	}
	int ww = static_cast<int>(mi.rcWork.right - mi.rcWork.left);
	int wh = static_cast<int>(mi.rcWork.bottom - mi.rcWork.top);
	if (ww < 320) ww = 320;
	if (wh < 240) wh = 240;

	WCHAR cls[48];
	VEduClassNameOf(hWnd, cls, _countof(cls));
	int percent = VEduRememberedPercent(cls);
	if (percent <= 0) percent = windowedPercent;
	if (percent < 25) percent = 25;
	if (percent > 95) percent = 95;

	int nw = ww * percent / 100;
	int nh = wh * percent / 100;
	// 太小的窗口没法看广播，给个下限；工作区本身比它还小时按工作区。
	if (nw < 400) nw = (ww < 400) ? ww : 400;
	if (nh < 300) nh = (wh < 300) ? wh : 300;

	x = mi.rcWork.left + (ww - nw) / 2;
	y = mi.rcWork.top + (wh - nh) / 2;
	cx = nw;
	cy = nh;
}

// ===== 拖动代理 ==============================================================
// 广播窗口是自绘/分层窗口：补了 WS_CAPTION 之后边框能长出来，但窗口过程的命中
// 测试把整块都当客户区（分层窗口按像素 alpha 判断），点在标题栏上不会进系统的
// 移动循环 —— 用户看到的就是「窗口能缩小，但拖不动」。
//
// 这里在窗口过程前面挂一层：左键按在窗口顶部就自己移动窗口，不指望宿主处理
// WM_NCHITTEST / WM_NCLBUTTONDOWN。子类过程跑在窗口自己的线程里，移动用未经
// 钩子的 raSetWindowPos，免得被自己的窗口化判据再拦一次。
typedef LRESULT (CALLBACK *VEduSubclassProc)(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
typedef BOOL (WINAPI *fnSetWindowSubclass)(HWND, VEduSubclassProc, UINT_PTR, DWORD_PTR);
typedef BOOL (WINAPI *fnRemoveWindowSubclass)(HWND, VEduSubclassProc, UINT_PTR);
typedef LRESULT (WINAPI *fnDefSubclassProc)(HWND, UINT, WPARAM, LPARAM);

static fnSetWindowSubclass    pSetWindowSubclass = NULL;
static fnRemoveWindowSubclass pRemoveWindowSubclass = NULL;
static fnDefSubclassProc      pDefSubclassProc = NULL;
static bool g_dragProxyReady = false;
static bool g_dragProxyTried = false;

static const UINT_PTR kEduDragSubclassId = 0x4A54;  // 'JT'

static HWND  g_dragHwnd = NULL;
static POINT g_dragCursor = {};   // 按下时的屏幕坐标
static RECT  g_dragRect = {};     // 按下时的窗口矩形

static int VEduDragBandHeight(HWND hWnd)
{
	int h = GetSystemMetrics(SM_CYCAPTION) + GetSystemMetrics(SM_CYSIZEFRAME) * 2;
	RECT rc = {};
	if (GetWindowRect(hWnd, &rc)) {
		const int maxH = (rc.bottom - rc.top) / 3;
		if (maxH > 8 && h > maxH) h = maxH;
	}
	return h;
}

static LRESULT CALLBACK VEduDragSubclassProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
	UINT_PTR id, DWORD_PTR ref)
{
	UNREFERENCED_PARAMETER(wParam);
	UNREFERENCED_PARAMETER(ref);
	switch (msg) {
	case WM_LBUTTONDOWN: {
		if (!forceWindowed) break;
		POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
		RECT rc = {};
		if (!GetWindowRect(hWnd, &rc)) break;
		POINT screen = pt;
		ClientToScreen(hWnd, &screen);
		if (screen.y - rc.top >= VEduDragBandHeight(hWnd)) break;
		g_dragHwnd = hWnd;
		g_dragCursor = screen;
		g_dragRect = rc;
		SetCapture(hWnd);
		return 0;
	}
	case WM_MOUSEMOVE:
		if (g_dragHwnd == hWnd) {
			if ((GetKeyState(VK_LBUTTON) & 0x8000) == 0) {
				g_dragHwnd = NULL;
				ReleaseCapture();
				break;
			}
			POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
			ClientToScreen(hWnd, &pt);
			const int dx = pt.x - g_dragCursor.x;
			const int dy = pt.y - g_dragCursor.y;
			if (dx || dy) {
				if (raSetWindowPos)
					raSetWindowPos(hWnd, NULL, g_dragRect.left + dx, g_dragRect.top + dy, 0, 0,
						SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
			}
			return 0;
		}
		break;
	case WM_LBUTTONUP:
		if (g_dragHwnd == hWnd) {
			g_dragHwnd = NULL;
			ReleaseCapture();
			return 0;
		}
		break;
	case WM_CAPTURECHANGED:
		if (g_dragHwnd == hWnd) g_dragHwnd = NULL;
		break;
	case WM_NCDESTROY:
		if (g_dragHwnd == hWnd) g_dragHwnd = NULL;
		if (pRemoveWindowSubclass) pRemoveWindowSubclass(hWnd, VEduDragSubclassProc, id);
		break;
	}
	return pDefSubclassProc ? pDefSubclassProc(hWnd, msg, wParam, lParam)
		: DefWindowProcW(hWnd, msg, wParam, lParam);
}

static void VEduLoadDragProxy()
{
	if (g_dragProxyTried) return;
	g_dragProxyTried = true;
	HMODULE h = LoadLibraryW(L"comctl32.dll");
	if (!h) return;
	pSetWindowSubclass = (fnSetWindowSubclass)GetProcAddress(h, "SetWindowSubclass");
	pRemoveWindowSubclass = (fnRemoveWindowSubclass)GetProcAddress(h, "RemoveWindowSubclass");
	pDefSubclassProc = (fnDefSubclassProc)GetProcAddress(h, "DefSubclassProc");
	g_dragProxyReady = pSetWindowSubclass && pRemoveWindowSubclass && pDefSubclassProc;
	if (!g_dragProxyReady) VDebugLog(L"drag proxy unavailable (comctl32 exports missing)");
}

static void VEduInstallDragProxy(HWND hWnd)
{
	if (!hWnd) return;
	VEduLoadDragProxy();
	if (!g_dragProxyReady) return;
	if (!pSetWindowSubclass(hWnd, VEduDragSubclassProc, kEduDragSubclassId, 0)) {
		// 同一个 id 已经装过：先摘掉再装，保证过程是最新的。
		pRemoveWindowSubclass(hWnd, VEduDragSubclassProc, kEduDragSubclassId);
		pSetWindowSubclass(hWnd, VEduDragSubclassProc, kEduDragSubclassId, 0);
	}
}

static void VEduRemoveDragProxy(HWND hWnd)
{
	if (!hWnd || !g_dragProxyReady) return;
	pRemoveWindowSubclass(hWnd, VEduDragSubclassProc, kEduDragSubclassId);
}

// 补上标题栏和可缩放的边框。全屏窗口多半是 WS_POPUP，没有边框的话即使改小了
// 也没法拖 —— 等于把用户困在一个小窗口里。
//
// 扩展样式也得动：广播窗口基本都是 WS_EX_TOOLWINDOW，工具窗口的标题栏是小号的，
// 只有一颗关闭按钮，没有最小化/最大化、标题栏上也没有图标，任务栏和 Alt+Tab 都
// 看不见它。换成 WS_EX_APPWINDOW 之后才是一颗能最小化、能右键出系统菜单的普通窗口。
//
// WS_EX_TRANSPARENT 必须摘掉：分层窗口带这个位时鼠标整个穿透过去，点在标题栏上
// 消息落到后面那个黑窗口，用户看到的就是「改小了但拖不动」。
static void VEduEnsureResizable(HWND hWnd)
{
	const LONG style = GetWindowLongW(hWnd, GWL_STYLE);
	if (style & WS_CHILD) return;
	VEduInstallDragProxy(hWnd);
	// WS_MAXIMIZE 一并摘掉：窗口原来要是最大化的，改小之后标题栏会一直显示
	// 「还原」按钮，状态对不上 —— 点一下还会跳回一个奇怪的尺寸。
	const LONG want = (style | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)
		& ~WS_MAXIMIZE;
	const LONG exStyle = GetWindowLongW(hWnd, GWL_EXSTYLE);
	const LONG exWant = ((exStyle & ~(WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) | WS_EX_APPWINDOW);
	const bool styleChanged = (want != style);
	const bool exChanged = (exWant != exStyle);
	if (!styleChanged && !exChanged) return;
	if (styleChanged) {
		if (faSetWindowLongW)
			faSetWindowLongW(hWnd, GWL_STYLE, want);
		else
			SetWindowLongW(hWnd, GWL_STYLE, want);
	}
	if (exChanged) {
		// 走原始入口：这里可能已经在我们自己的钩子里，再进钩子就是白绕一圈。
		if (faSetWindowLongW)
			faSetWindowLongW(hWnd, GWL_EXSTYLE, exWant);
		else
			SetWindowLongW(hWnd, GWL_EXSTYLE, exWant);
	}
	if (raSetWindowPos) {
		// WS_THICKFRAME 要配合 SWP_FRAMECHANGED，边框才会立刻长出来。
		raSetWindowPos(hWnd, NULL, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	}
}

static void VEduDropTopmost(HWND hWnd)
{
	if ((GetWindowLongW(hWnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) return;
	if (raSetWindowPos)
		raSetWindowPos(hWnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

// 窗口化之后默认普通置顶：只有**广播窗口**保留 WS_EX_TOPMOST，小窗压得住底下
// 的黑底和别的窗口。黑底/遮罩层反而要摘 —— 它们也置顶的话会盖到小窗上面。
// 用户关掉「允许广播窗口置顶」（blockTopmost）时全部摘；询问框开着的那几秒也
// 全部摘，否则宿主趁这段时间再置顶一次，框就被压到广播层后面去了。
static bool VEduWindowedDropTopmost(HWND hWnd)
{
	// 别人的窗口连置顶都不该由我们改：宿主碰 Progman 的时候，这里差点
	// 把桌面的 WS_EX_TOPMOST 也一起处理了。
	if (!VEduIsOwnWindow(hWnd)) return false;
	if (g_eduAsking || blockTopmost) return true;
	return !VIsWindowGb(hWnd);
}

// 窗口化日志节流：同一窗口 2 秒内只报一次，广播时宿主会连着请求好几次。
static bool VEduShouldLogWindowed(HWND hWnd)
{
	struct Slot { HWND hwnd; ULONGLONG tick; };
	static Slot slots[8] = {};
	static SRWLOCK lock = SRWLOCK_INIT;
	const ULONGLONG now = GetTickCount64();
	bool allow = false;
	AcquireSRWLockExclusive(&lock);
	int slot = -1;
	int oldest = 0;
	for (int i = 0; i < _countof(slots); ++i) {
		if (slots[i].hwnd == hWnd) { slot = i; break; }
		if (!slots[i].hwnd) { slot = i; break; }
		if (slots[i].tick < slots[oldest].tick) oldest = i;
	}
	if (slot < 0) slot = oldest;
	if (slots[slot].hwnd != hWnd || now - slots[slot].tick > 2000) {
		slots[slot].hwnd = hWnd;
		slots[slot].tick = now;
		allow = true;
	}
	ReleaseSRWLockExclusive(&lock);
	return allow;
}

// 定位「窗口化之后后面还有一层黑色窗口」这类问题：把本进程所有顶层窗口的
// 类名 / 样式 / 尺寸打一次到 debug 日志。只打一次，不刷屏。
static BOOL CALLBACK VEduDumpProc(HWND hWnd, LPARAM lp)
{
	UNREFERENCED_PARAMETER(lp);
	DWORD pid = 0;
	GetWindowThreadProcessId(hWnd, &pid);
	if (pid != GetCurrentProcessId()) return TRUE;
	WCHAR cls[64] = {};
	GetClassNameW(hWnd, cls, _countof(cls));
	WCHAR title[64] = {};
	VWindowTitle(hWnd, title, _countof(title));
	RECT rc = {};
	GetWindowRect(hWnd, &rc);
	const LONG st = GetWindowLongW(hWnd, GWL_STYLE);
	const LONG ex = GetWindowLongW(hWnd, GWL_EXSTYLE);
	VDebugLog(L"dump hwnd=%p parent=%p owner=%p class=%s style=%08X ex=%08X rect=%d,%d %dx%d vis=%d top=%d title=%s",
		hWnd, GetParent(hWnd), GetWindow(hWnd, GW_OWNER), cls[0] ? cls : L"-",
		st, ex, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
		IsWindowVisible(hWnd) ? 1 : 0, (ex & WS_EX_TOPMOST) ? 1 : 0,
		title[0] ? title : L"-");
	return TRUE;
}

static void VEduDumpWindowTree()
{
	static LONG dumped = 0;
	if (InterlockedExchange(&dumped, 1) != 0) return;
	VDebugLog(L"dump window tree begin pid=%lu", GetCurrentProcessId());
	EnumWindows(VEduDumpProc, 0);
	VDebugLog(L"dump window tree end");
}

// 只改本进程的窗口。
//
// 宿主会顺手摆弄别人的窗口：伽卡他卡开始广播时调了一次 ShowWindow(Progman)，
// 我们照着「尺寸等于监视器就算全屏」把**桌面窗口本身**从 1718x918 改成了
// 1202x614。桌面一旦变小，屏幕剩下的地方没有任何窗口负责绘制，就是一片黑 ——
// 「窗口化之后后面是黑的」就是这么来的，跟广播窗口没关系。
//
// 桌面、任务栏、DWM、别人的应用都不归我们管；注入进来只该动宿主自己的窗口。
static bool VEduIsOwnWindow(HWND hWnd)
{
	if (!hWnd) return false;
	DWORD pid = 0;
	GetWindowThreadProcessId(hWnd, &pid);
	return pid == GetCurrentProcessId();
}

// 被上面那条规则挡下来的全屏窗口记一笔，下次排查能直接看到是谁。
static void VEduNoteForeignFullScreen(HWND hWnd, int cx, int cy)
{
	if (!VEduCoversMonitor(hWnd, cx, cy)) return;
	static volatile LONG logged = 0;
	if (InterlockedIncrement(&logged) > 12) return;
	WCHAR cls[48] = {};
	VEduClassNameOf(hWnd, cls, _countof(cls));
	DWORD pid = 0;
	GetWindowThreadProcessId(hWnd, &pid);
	VDebugLog(L"skip foreign fullscreen hwnd=%p class=%s pid=%lu %dx%d",
		hWnd, cls[0] ? cls : L"-", pid, cx, cy);
}

// 把一次全屏请求改写成窗口化请求。返回 true 表示已改写，调用方直接把新参数
// 交给原函数即可。fakeFull（用户主动开的「假全屏」）由调用方先行放行。
static bool VEduForceWindowed(HWND hWnd, int& x, int& y, int& cx, int& cy)
{
	if (!forceWindowed || !hWnd) return false;
	if (!VEduIsOwnWindow(hWnd)) {
		VEduNoteForeignFullScreen(hWnd, cx, cy);
		return false;
	}
	const int fromW = cx;
	const int fromH = cy;
	VEduEnsureResizable(hWnd);
	const bool dropTop = VEduWindowedDropTopmost(hWnd);
	if (dropTop) VEduDropTopmost(hWnd);
	VEduWindowedRect(hWnd, x, y, cx, cy);
	VEduTrackWindow(hWnd, cx, cy);

	if (VEduShouldLogWindowed(hWnd)) {
		WCHAR cls[48];
		VEduClassNameOf(hWnd, cls, _countof(cls));
		VDebugLog(L"windowed hwnd=%p class=%s %dx%d -> %dx%d (+caption/thickframe, topmost=%d)",
			hWnd, cls[0] ? cls : L"-", fromW, fromH, cx, cy, dropTop ? 0 : 1);
		VNotifyWindowed(hWnd, cls, fromW, fromH, cx, cy);
	}
	VEduDumpWindowTree();
	return true;
}

// 把「加边框 + 置顶」这条规则也用在没有尺寸变化的请求上：宿主可能先把窗口
// 置顶、隔一会儿再改尺寸，只拦后一步的话中间那段时间窗口已经盖上去了。
static bool VEduNormalizeTopmost(HWND hWnd)
{
	if (!hWnd) return false;
	// 广播窗口默认保留置顶；询问期间和关掉开关时才摘。
	if (!VEduWindowedDropTopmost(hWnd)) return false;
	const LONG ex = GetWindowLongW(hWnd, GWL_EXSTYLE);
	if ((ex & WS_EX_TOPMOST) == 0) return false;
	VEduDropTopmost(hWnd);
	return true;
}

// 把一个「已经铺满整屏」的窗口改小。show 和巡查两条路共用 —— 钩子那条路是在
// SetWindowPos 里直接改写参数，不走这里。
//
// allowAsk：要不要弹框问。ShowWindow 走的是宿主自己的线程，问是安全的；
// 巡查跑在消息中心线程上，绝对不能问（上一轮卡死就是这么来的）。
static bool VEduShrinkFullScreenWindow(HWND hWnd, bool allowAsk)
{
	if (!loaded || !forceWindowed || !hWnd) return false;
	const LONG style = GetWindowLongW(hWnd, GWL_STYLE);
	if (style & WS_CHILD) return false;

	RECT rc = {};
	if (!GetWindowRect(hWnd, &rc)) return false;
	const int fromW = static_cast<int>(rc.right - rc.left);
	const int fromH = static_cast<int>(rc.bottom - rc.top);
	if (!VEduCoversMonitor(hWnd, fromW, fromH)) return false;
	// 同 VEduIsOwnWindow：桌面/任务栏这类别人的窗口，再「全屏」也不碰。
	if (!VEduIsOwnWindow(hWnd)) {
		VEduNoteForeignFullScreen(hWnd, fromW, fromH);
		return false;
	}
	if (allowAsk && !g_eduAsking && askFullScreen && IsWindowVisible(hWnd)
		&& VEduAskFullScreen(hWnd, fromW, fromH)) return false;

	int x = 0, y = 0, cx = 0, cy = 0;
	VEduWindowedRect(hWnd, x, y, cx, cy);
	VEduEnsureResizable(hWnd);
	const bool dropTop = VEduWindowedDropTopmost(hWnd);
	if (dropTop) VEduDropTopmost(hWnd);
	if (raSetWindowPos)
		raSetWindowPos(hWnd, dropTop ? HWND_NOTOPMOST : HWND_TOPMOST, x, y, cx, cy,
			SWP_NOACTIVATE);
	VEduTrackWindow(hWnd, cx, cy);

	if (VEduShouldLogWindowed(hWnd)) {
		WCHAR cls[48];
		VEduClassNameOf(hWnd, cls, _countof(cls));
		VDebugLog(L"windowed (%s) hwnd=%p class=%s %dx%d -> %dx%d",
			allowAsk ? L"show" : L"sweep", hWnd, cls[0] ? cls : L"-", fromW, fromH, cx, cy);
		VNotifyWindowed(hWnd, cls, fromW, fromH, cx, cy);
	}
	return true;
}

void VEduWindowIfFullScreen(HWND hWnd)
{
	VEduShrinkFullScreenWindow(hWnd, true);
}

// 巡查「创建时就铺满」的窗口。有些产品不走 SetWindowPos，而是直接
// CreateWindowEx(WS_POPUP, 0, 0, 屏宽, 屏高)，或者用 SetWindowPlacement —— 钩子
// 看不见这种请求，只能定时枚举一遍本进程的顶层窗口补刀。
//
// 认人规则：本进程就是电子教室本身，铺满显示器的窗口都是它的广播层/遮罩层，
// 不存在「用户自己的普通窗口」—— 以前这里按「有标题栏就不碰」跳过一次，结果
// 宿主那个带标题栏的全屏黑底窗口一直留在原地，小窗后面那块黑就是它。工作区大小
// 的窗口（最大化的普通窗口）进不来，判据在 VEduCoversMonitor 只认监视器。
struct VEduSweepCtx {
	int fixedCount;
};

static BOOL CALLBACK VEduSweepProc(HWND hWnd, LPARAM lp)
{
	VEduSweepCtx* ctx = reinterpret_cast<VEduSweepCtx*>(lp);
	DWORD pid = 0;
	GetWindowThreadProcessId(hWnd, &pid);
	if (pid != GetCurrentProcessId()) return TRUE;
	if (hWnd == hWndMsgCenter || hWnd == fakeDesktopWindow) return TRUE;
	if (GetAncestor(hWnd, GA_ROOT) != hWnd) return TRUE;
	const LONG style = GetWindowLongW(hWnd, GWL_STYLE);
	if (style & WS_CHILD) return TRUE;
	if (!IsWindowVisible(hWnd) || IsIconic(hWnd)) return TRUE;
	// 用户刚刚在框里答应了「照它说的全屏」：巡查别马上又给改回去。
	if (VEduFullScreenAllowed(hWnd)) return TRUE;

	if (VEduShrinkFullScreenWindow(hWnd, false)) ++ctx->fixedCount;
	return TRUE;
}

void VEduSweepFullScreenWindows()
{
	// 询问模式下也照查，只是不弹框：这条路径跑在消息中心线程上，从那里弹框会把
	// 消息中心卡住。也就是说「创建即全屏」的窗口在询问模式下不问，直接按窗口摆好。
	if (!loaded || !forceWindowed) return;
	VEduSweepCtx ctx = {};
	EnumWindows(VEduSweepProc, reinterpret_cast<LPARAM>(&ctx));
}

void VEduSampleTrackedWindows()
{
	if (!loaded) return;
	struct Snap { HWND hwnd; WCHAR cls[48]; int cx, cy; };
	Snap snaps[_countof(g_eduTracked)] = {};
	int count = 0;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (!g_eduTracked[i].hwnd) continue;
		snaps[count].hwnd = g_eduTracked[i].hwnd;
		wcscpy_s(snaps[count].cls, g_eduTracked[i].cls);
		snaps[count].cx = g_eduTracked[i].cx;
		snaps[count].cy = g_eduTracked[i].cy;
		++count;
	}
	ReleaseSRWLockShared(&g_eduWinLock);
	if (count == 0) return;

	for (int i = 0; i < count; ++i) {
		HWND hWnd = snaps[i].hwnd;
		// 窗口没了就把它从跟踪表里去掉，别让槽位被死 hwnd 占着。
		if (!IsWindow(hWnd) || IsIconic(hWnd)) {
			AcquireSRWLockExclusive(&g_eduWinLock);
			for (int k = 0; k < _countof(g_eduTracked); ++k)
				if (g_eduTracked[k].hwnd == hWnd) SecureZeroMemory(&g_eduTracked[k], sizeof(g_eduTracked[k]));
			ReleaseSRWLockExclusive(&g_eduWinLock);
			continue;
		}
		if (!IsWindowVisible(hWnd)) continue;
		// 用户自己最大化的别记：工作区尺寸会算成 95% 以上，下次广播就铺得更大。
		if (IsZoomed(hWnd)) continue;

		RECT rc = {};
		if (!GetWindowRect(hWnd, &rc)) continue;
		const int w = static_cast<int>(rc.right - rc.left);
		const int h = static_cast<int>(rc.bottom - rc.top);
		if (w <= 0 || h <= 0) continue;
		// 又被宿主撑回全屏了：钩子会处理，这里不记。
		if (VEduCoversMonitor(hWnd, w, h)) continue;
		// 跟上次摆的尺寸差不多，说明用户没动过。
		if (abs(w - snaps[i].cx) <= 16 && abs(h - snaps[i].cy) <= 16) continue;

		MONITORINFO mi = { sizeof(mi) };
		HMONITOR mon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
		int ww = 0, wh = 0;
		if (mon && GetMonitorInfoW(mon, &mi)) {
			ww = static_cast<int>(mi.rcWork.right - mi.rcWork.left);
			wh = static_cast<int>(mi.rcWork.bottom - mi.rcWork.top);
		}
		if (ww <= 0 || wh <= 0) { ww = screenWidth; wh = screenHeight; }
		// 铺满工作区 = 用户按了最大化（或者拖到顶上吸附），不代表他喜欢这个尺寸：
		// 记成 95% 的话，下一次广播就会铺到 95% 那么大。
		if (w >= ww - 4 && h >= wh - 4) continue;
		int pctW = static_cast<int>(static_cast<long long>(w) * 100 / ww);
		int pctH = static_cast<int>(static_cast<long long>(h) * 100 / wh);
		int pct = (pctW < pctH) ? pctW : pctH;
		if (pct < 25) pct = 25;
		if (pct > 95) pct = 95;
		VEduRememberPercent(snaps[i].cls, pct);
		// 更新跟踪值，避免每隔一秒重复记同一件事。
		AcquireSRWLockExclusive(&g_eduWinLock);
		for (int k = 0; k < _countof(g_eduTracked); ++k) {
			if (g_eduTracked[k].hwnd == hWnd) {
				g_eduTracked[k].cx = w;
				g_eduTracked[k].cy = h;
				g_eduTracked[k].tick = GetTickCount64();
				break;
			}
		}
		ReleaseSRWLockExclusive(&g_eduWinLock);
		VDebugLog(L"windowed size remembered class=%s %dx%d pct=%d (work=%dx%d)",
			snaps[i].cls[0] ? snaps[i].cls : L"-", w, h, pct, ww, wh);
	}
}

BOOL WINAPI hkSetForegroundWindow(HWND hWnd)
{
	VTraceHook(L"hkSetForegroundWindow");
	return raSetForegroundWindow(hWnd);
}

BOOL WINAPI hkSetWindowPos(HWND hWnd, HWND hWndInsertAfter, int x, int y, int cx, int cy, UINT uFlags)
{
	VWinHookGate gate(L"SetWindowPos");
	if (!gate.outer)
		return raSetWindowPos(hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
	// 只记录：既没开「拦截远程窗口操作」，也没开强制窗口化时原样放行。
	const bool guardWindowOps = loaded && blockWindowOps;
	const bool windowedMode = loaded && forceWindowed;
	if (!guardWindowOps && !windowedMode) {
		VRecordHook(L"SetWindowPos", L"hwnd=%p x=%d y=%d cx=%d cy=%d flags=0x%X", hWnd, x, y, cx, cy, uFlags);
		return raSetWindowPos(hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
	}
	VTraceHook(L"hkSetWindowPos");
	if (loaded)
	{
		// 正在弹「全屏请求」的框：只有框自己的操作原样放行。宿主这时会把广播
		// 窗口再撑满、再置顶，放行的话框就被压在后面，用户根本看不见它在等回答。
		if (g_eduAsking && VEduIsAskBox(hWnd)) return raSetWindowPos(hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
		const bool fakeAllowed = fakeFull && VIsWindowGbOrHp(hWnd);
		// 全屏请求：吞掉它只能让宿主以为自己是全屏，底下的绘制层照旧铺满，
		// 屏幕上就剩一片黑。改成工作区里的窗口再放行，宿主会跟着重排画面。
		// askFullScreen 打开时先问一句，答「是」就走原样放行的老路。
		if (!fakeAllowed && windowedMode && (uFlags & SWP_NOSIZE) == 0
			&& VEduShouldWindow(hWnd, cx, cy)) {
			VEduForceWindowed(hWnd, x, y, cx, cy);
			// 位置一起重设：请求里可能带 SWP_NOMOVE，那样窗口会卡在旧角落。
			// 窗口化之后默认普通置顶；要摘置顶时（用户关掉开关，或正在弹框）
			// 才用 NOTOPMOST，并把 SWP_NOZORDER 去掉让 z 序真的生效。
			const bool dropTop = VEduWindowedDropTopmost(hWnd);
			return raSetWindowPos(hWnd, dropTop ? HWND_NOTOPMOST : HWND_TOPMOST,
				x, y, cx, cy, uFlags & ~(SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER));
		}
		if (!fakeAllowed && VEduWindowedDropTopmost(hWnd) && !VEduFullScreenAllowed(hWnd)) {
			if (hWndInsertAfter == HWND_TOPMOST) hWndInsertAfter = HWND_NOTOPMOST;
			// 样式可能是别处加的（SetWindowLongPtr / 系统还原），顺手摘掉。
			VEduNormalizeTopmost(hWnd);
		}

		if (guardWindowOps && (uFlags & SWP_NOSIZE) == 0)
		{
			if ((x == 0 && y == 0 && cx == screenWidth && cy == screenHeight))
			{
				VSwitchLockState(hWnd, TRUE);
				if ((fakeFull) && VIsWindowGbOrHp(hWnd))
					return raSetWindowPos(hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
				if (VIsInIllegalCanSizeWindows(hWnd))
				{
					{ VWndListGuard guard; jiYuWndCanSize.remove(hWnd); }
					raSetWindowPos(hWnd, hWndInsertAfter, x, y, cx, cy, uFlags | SWP_NOZORDER);
					// 这条 WM_SIZE 是给宿主重排画面用的。必须 Post：同步 SendMessage
					// 等于在它自己的 SetWindowPos 里再进一次窗口过程。
					PostMessage(hWnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(cx, cy));
					return TRUE;
				}
				return TRUE;
			}
			else {
				VSwitchLockState(hWnd, FALSE);
				if (fakeFull)
					return raSetWindowPos(hWnd, HWND_NOTOPMOST, x, y, cx, cy, uFlags);
			}
		}

		if (guardWindowOps && VIsInIllegalWindows(hWnd)) 
			return TRUE;
	}
	return raSetWindowPos(hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
}

HDWP WINAPI hkDeferWindowPos(HDWP hWinPosInfo, HWND hWnd, HWND hWndInsertAfter, int x, int y, int cx, int cy, UINT uFlags)
{
	VWinHookGate gate(L"DeferWindowPos");
	if (!gate.outer)
		return faDeferWindowPos(hWinPosInfo, hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
	const bool guardWindowOps = loaded && blockWindowOps;
	const bool windowedMode = loaded && forceWindowed;
	if (!guardWindowOps && !windowedMode) {
		VRecordHook(L"DeferWindowPos", L"hwnd=%p x=%d y=%d cx=%d cy=%d flags=0x%X", hWnd, x, y, cx, cy, uFlags);
		return faDeferWindowPos(hWinPosInfo, hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
	}
	VTraceHook(L"hkDeferWindowPos");
	if (loaded)
	{
		if (g_eduAsking && VEduIsAskBox(hWnd)) return faDeferWindowPos(hWinPosInfo, hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
		const bool fakeAllowed = fakeFull && VIsWindowGbOrHp(hWnd);
		if (!fakeAllowed && windowedMode && (uFlags & SWP_NOSIZE) == 0
			&& VEduShouldWindow(hWnd, cx, cy)) {
			VEduForceWindowed(hWnd, x, y, cx, cy);
			const bool dropTop = VEduWindowedDropTopmost(hWnd);
			return faDeferWindowPos(hWinPosInfo, hWnd, dropTop ? HWND_NOTOPMOST : HWND_TOPMOST,
				x, y, cx, cy, uFlags & ~(SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER));
		}
		if (!fakeAllowed && VEduWindowedDropTopmost(hWnd) && !VEduFullScreenAllowed(hWnd)) {
			if (hWndInsertAfter == HWND_TOPMOST) hWndInsertAfter = HWND_NOTOPMOST;
			VEduNormalizeTopmost(hWnd);
		}

		if (guardWindowOps && (uFlags & SWP_NOSIZE) == 0)
		{
			if (x == 0 && y == 0 && cx == screenWidth && cy == screenHeight) {
				VSwitchLockState(hWnd, TRUE);
				if (fakeFull && VIsWindowGbOrHp(hWnd))
					return faDeferWindowPos(hWinPosInfo, hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
				if (VIsInIllegalCanSizeWindows(hWnd)) {
					{ VWndListGuard guard; jiYuWndCanSize.remove(hWnd); }
					HDWP rs = faDeferWindowPos(hWinPosInfo, hWnd, hWndInsertAfter, x, y, cx, cy, uFlags | SWP_NOZORDER);
					PostMessage(hWnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(cx, cy));
					return rs;
				}
				return NULL;
			}
			else {
				VSwitchLockState(hWnd, FALSE);
				if (fakeFull) {
					return faDeferWindowPos(hWinPosInfo, hWnd, HWND_NOTOPMOST, x, y, cx, cy, uFlags);
				}

			}
		}

		if (guardWindowOps && VIsInIllegalWindows(hWnd))
			return NULL;
	}
	return faDeferWindowPos(hWinPosInfo, hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
}

BOOL WINAPI hkMoveWindow(HWND hWnd, int x, int y, int cx, int cy, BOOL bRepaint)
{
	VWinHookGate gate(L"MoveWindow");
	if (!gate.outer)
		return raMoveWindow(hWnd, x, y, cx, cy, bRepaint);
	const bool guardWindowOps = loaded && blockWindowOps;
	const bool windowedMode = loaded && forceWindowed;
	if (!guardWindowOps && !windowedMode) {
		VRecordHook(L"MoveWindow", L"hwnd=%p x=%d y=%d cx=%d cy=%d", hWnd, x, y, cx, cy);
		return raMoveWindow(hWnd, x, y, cx, cy, bRepaint);
	}
	VTraceHook(L"hkMoveWindow");
	if (loaded)
	{
		if (g_eduAsking && VEduIsAskBox(hWnd)) return raMoveWindow(hWnd, x, y, cx, cy, bRepaint);
		const bool fakeAllowed = fakeFull && VIsWindowGbOrHp(hWnd);
		if (!fakeAllowed && windowedMode && VEduShouldWindow(hWnd, cx, cy)) {
			VEduForceWindowed(hWnd, x, y, cx, cy);
			const BOOL moved = raMoveWindow(hWnd, x, y, cx, cy, bRepaint);
			// MoveWindow 不带 z 序，窗口化之后自己补一次普通置顶。
			if (!VEduWindowedDropTopmost(hWnd) && raSetWindowPos)
				raSetWindowPos(hWnd, HWND_TOPMOST, 0, 0, 0, 0,
					SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
			return moved;
		}
		if (!fakeAllowed && VEduWindowedDropTopmost(hWnd) && !VEduFullScreenAllowed(hWnd)) VEduNormalizeTopmost(hWnd);

		if (guardWindowOps && x == 0 && y == 0 && cx == screenWidth && cy == screenHeight) {
			VSwitchLockState(hWnd, TRUE);
			if (fakeFull && VIsWindowGbOrHp(hWnd))
				return raMoveWindow(hWnd, x, y, cx, cy, bRepaint);
			if (VIsInIllegalCanSizeWindows(hWnd)) {
				{ VWndListGuard guard; jiYuWndCanSize.remove(hWnd); }
				return raMoveWindow(hWnd,  x, y, cx, cy, bRepaint);
			}
			return TRUE;
		}
		else {
			VSwitchLockState(hWnd, FALSE);
			if (fakeFull) 
				return raMoveWindow(hWnd, x, y, cx, cy, bRepaint);
		}
		if (guardWindowOps && VIsInIllegalWindows(hWnd))
			return TRUE;
	} 
	return raMoveWindow(hWnd, x, y, cx, cy, bRepaint);
}

BOOL WINAPI hkBringWindowToTop(HWND hWnd)
{
	VWinHookGate gate(L"BringWindowToTop");
	if (!gate.outer) return faBringWindowToTop(hWnd);
	if (!(loaded && blockWindowOps)) {
		VRecordHook(L"BringWindowToTop", L"hwnd=%p", hWnd);
		return faBringWindowToTop(hWnd);
	}
	VTraceHook(L"hkBringWindowToTop");
	if (loaded)
	{
		if (VIsInIllegalWindows(hWnd))
			return TRUE;
	}
	return faBringWindowToTop(hWnd);
}

LONG WINAPI hkSetWindowLongA(HWND hWnd, int nIndex, LONG dwNewLong)
{
	VWinHookGate gate(L"SetWindowLongA");
	if (!gate.outer) return faSetWindowLongA(hWnd, nIndex, dwNewLong);
	const bool guardWindowOps = loaded && blockWindowOps;
	// 只放广播窗口的置顶过去；黑底/遮罩层、询问期间、关掉开关时都掩掉。
	const bool topGuard = loaded && VEduWindowedDropTopmost(hWnd);
	if (!guardWindowOps && !topGuard) {
		VRecordHook(L"SetWindowLongA", L"hwnd=%p index=%d value=0x%X", hWnd, nIndex, dwNewLong);
		return faSetWindowLongA(hWnd, nIndex, dwNewLong);
	}
	VTraceHook(L"hkSetWindowLongA");
	if (loaded) {
		// 弹框期间只为框自己放行：它要给自己加 WS_EX_TOPMOST。
		if (g_eduAsking && VEduIsAskBox(hWnd)) return faSetWindowLongA(hWnd, nIndex, dwNewLong);
		const bool fakeAllowed = fakeFull && VIsWindowGbOrHp(hWnd);
		// 置顶样式在这里就被掩掉：宿主用 SetWindowLong(GWL_EXSTYLE) 加 TOPMOST
		// 是最常见的写法之一，等下一次 SetWindowPos 再摘就已经晚了一帧。
		if (topGuard && !fakeAllowed && nIndex == GWL_EXSTYLE && (dwNewLong & WS_EX_TOPMOST))
			dwNewLong &= ~WS_EX_TOPMOST;
		if (guardWindowOps) {
			if (fakeAllowed)
				return faSetWindowLongA(hWnd, nIndex, dwNewLong);
			if (VIsInIllegalWindows(hWnd))
				return GetWindowLongA(hWnd, nIndex);
		}
	}
	return faSetWindowLongA(hWnd, nIndex, dwNewLong);
}

LONG WINAPI hkSetWindowLongW(HWND hWnd, int nIndex, LONG dwNewLong)
{
	VWinHookGate gate(L"SetWindowLongW");
	if (!gate.outer) return faSetWindowLongW(hWnd, nIndex, dwNewLong);
	const bool guardWindowOps = loaded && blockWindowOps;
	const bool topGuard = loaded && VEduWindowedDropTopmost(hWnd);
	if (!guardWindowOps && !topGuard) {
		VRecordHook(L"SetWindowLongW", L"hwnd=%p index=%d value=0x%X", hWnd, nIndex, dwNewLong);
		return faSetWindowLongW(hWnd, nIndex, dwNewLong);
	}
	VTraceHook(L"hkSetWindowLongW");
	if (loaded) {
		if (g_eduAsking && VEduIsAskBox(hWnd)) return faSetWindowLongW(hWnd, nIndex, dwNewLong);
		const bool fakeAllowed = fakeFull && VIsWindowGbOrHp(hWnd);
		if (topGuard && !fakeAllowed && nIndex == GWL_EXSTYLE && (dwNewLong & WS_EX_TOPMOST))
			dwNewLong &= ~WS_EX_TOPMOST;
		if (guardWindowOps) {
			if (fakeAllowed)
				return faSetWindowLongW(hWnd, nIndex, dwNewLong);
			if (VIsInIllegalWindows(hWnd))
				return GetWindowLongW(hWnd, nIndex);
		}
	}
	return faSetWindowLongW(hWnd, nIndex, dwNewLong);
}

BOOL WINAPI hkShowWindow(HWND hWnd, int nCmdShow)
{
	VWinHookGate gate(L"ShowWindow");
	if (!gate.outer) return faShowWindow(hWnd, nCmdShow);
	VTraceHook(L"hkShowWindow");
	if (loaded && g_eduAsking && VEduIsAskBox(hWnd)) return faShowWindow(hWnd, nCmdShow);
	// 宿主用 ShowWindow(SW_MAXIMIZE) 进全屏是另一条路：它不走 SetWindowPos 的
	// 参数，系统内部直接摆窗口。这里先按窗口化尺寸摆好，再以普通方式显示。
	const bool fakeAllowed = fakeFull && VIsWindowGbOrHp(hWnd);
	if (loaded && forceWindowed && !fakeAllowed
		&& (nCmdShow == SW_MAXIMIZE || nCmdShow == SW_MAX || nCmdShow == SW_SHOWMAXIMIZED)
		&& VEduShouldWindow(hWnd, screenWidth, screenHeight)) {
		int x = 0, y = 0, cx = 0, cy = 0;
		VEduWindowedRect(hWnd, x, y, cx, cy);
		VEduEnsureResizable(hWnd);
		const bool dropTop = VEduWindowedDropTopmost(hWnd);
		if (dropTop) VEduDropTopmost(hWnd);
		VEduTrackWindow(hWnd, cx, cy);
		if (raSetWindowPos)
			raSetWindowPos(hWnd, dropTop ? HWND_NOTOPMOST : HWND_TOPMOST, x, y, cx, cy,
				SWP_NOACTIVATE);
		if (faShowWindow) return faShowWindow(hWnd, SW_SHOWNORMAL);
		return ShowWindow(hWnd, SW_SHOWNORMAL);
	}
	if (VIsWindowGbOrHp(hWnd)) 
	{
		if (nCmdShow == SW_SHOW || nCmdShow == SW_SHOWNORMAL  || nCmdShow == SW_MAXIMIZE || nCmdShow == SW_MAX || nCmdShow == SW_SHOWNA
			|| nCmdShow ==  SW_SHOWMAXIMIZED || nCmdShow == SW_SHOWNOACTIVATE || nCmdShow == SW_SHOWDEFAULT) {
			if(VIsWindowHp(hWnd))
				VSwitchLockState(hWnd, TRUE);
			// 只在"广播窗口从未显示变为已显示"时回传一次。
			// 原先每次 ShowWindow 都发，而 VSendMessageBack 内部是 CreateThread ——
			// 极域频繁显示窗口时会一次调用堆一个线程。
			if (VIsWindowGb(hWnd) && !isGbFounded) {
				isGbFounded = true;
				VSendMessageBack(L"hkb:immck", hWndMsgCenter);
			}
		}
		else if (nCmdShow == SW_HIDE) {
			if (VIsWindowGb(hWnd)) isGbFounded = false;
			VSwitchLockState(hWnd, FALSE);
		}
	}
	// 窗口本来就是整屏尺寸，宿主这会儿才让它出现：先摆好再 show，不然屏幕上会先
	// 铺满一整块，等巡查（1.2 秒）才改小 —— 用户看到的就是「全屏照样铺满」。
	if (loaded && forceWindowed && !fakeAllowed
		&& nCmdShow != SW_HIDE && nCmdShow != SW_MINIMIZE && nCmdShow != SW_SHOWMINIMIZED)
		VEduWindowIfFullScreen(hWnd);
	return faShowWindow(hWnd, nCmdShow);
}

BOOL WINAPI hkEnableMenuItem(HMENU hMenu, UINT uIDEnableItem, UINT uEnable)
{
	VTraceHook(L"hkEnableMenuItem");
	// 屏蔽"关闭"菜单项属于「阻止远程关闭窗口」这一项。原先无条件生效，
	// 与 hkPostMessageW 里用 ProhibitCloseWindow 判断的做法不一致。
	if (ProhibitCloseWindow && uIDEnableItem == SC_CLOSE) {
		VRecordHook(L"EnableMenuItem", L"SC_CLOSE");
		return 0;
	}
	return faEnableMenuItem(hMenu, uIDEnableItem, uEnable);
}

DWORD WINAPI hkSetClassLongA(HWND hWnd, int nIndex, LONG dwNewLong)
{
	if (!(loaded && blockWindowOps)) {
		VRecordHook(L"SetClassLongA", L"hwnd=%p index=%d value=0x%X", hWnd, nIndex, dwNewLong);
		return faSetClassLongA(hWnd, nIndex, dwNewLong);
	}
	VTraceHook(L"hkSetClassLongA");
	if (loaded) {
		if (nIndex == GCL_STYLE && (dwNewLong & CS_NOCLOSE) == CS_NOCLOSE)
			return faSetClassLongA(hWnd, nIndex, dwNewLong ^ CS_NOCLOSE);
	}
	return faSetClassLongA(hWnd, nIndex, dwNewLong);
}

DWORD WINAPI hkSetClassLongW(HWND hWnd, int nIndex, LONG dwNewLong)
{
	if (!(loaded && blockWindowOps)) {
		VRecordHook(L"SetClassLongW", L"hwnd=%p index=%d value=0x%X", hWnd, nIndex, dwNewLong);
		return faSetClassLongW(hWnd, nIndex, dwNewLong);
	}
	VTraceHook(L"hkSetClassLongW");
	if (loaded) {
		if(nIndex == GCL_STYLE && (dwNewLong & CS_NOCLOSE) == CS_NOCLOSE)
			return faSetClassLongW(hWnd, nIndex, dwNewLong ^ CS_NOCLOSE);
	}
	return faSetClassLongW(hWnd, nIndex, dwNewLong);
}

HWND WINAPI hkGetForegroundWindow(VOID)
{
	VTraceHook(L"hkGetForegroundWindow");
	if (allowAllRunOp) return faGetForegroundWindow();
	VRecordHook(L"GetForegroundWindow", L"");
	return NULL;
}

HWND WINAPI hkGetDesktopWindow(VOID)
{
	if (loaded && !allowMonitor) {
		VRecordHook(L"GetDesktopWindow", L"");
		return fakeDesktopWindow;
	}
	return desktopWindow;
}

HDC WINAPI hkGetWindowDC(__in_opt HWND hWnd) {
	if (loaded && hWnd == desktopWindow && !allowMonitor) {
		VRecordHook(L"GetWindowDC", L"hwnd=%p(desktop)", hWnd);
		return faGetWindowDC(fakeDesktopWindow);
	}
	return faGetWindowDC(hWnd);
}

HDC WINAPI hkCreateDCW(LPCWSTR pwszDriver, LPCWSTR pwszDevice, LPCWSTR pszPort, const DEVMODEW * pdm)
{
	if (!allowMonitor)
	{
		if (StrEqual(pwszDriver, L"DISPLAY")) {
			VRecordHook(L"CreateDCW", L"driver=DISPLAY");
			return NULL;
		}
	}
	return faCreateDCW(pwszDriver, pwszDevice, pszPort, pdm);
}

HRESULT WINAPI hkDwmEnableComposition(UINT uCompositionAction)
{
	if (!allowMonitor && uCompositionAction == DWM_EC_DISABLECOMPOSITION) {
		VRecordHook(L"DwmEnableComposition", L"action=disable");
		return S_OK;
	}
	return faDwmEnableComposition(uCompositionAction);
}

// ===== 截屏的另外三条路（移植自 R3ShieldCore/screen_guard.cpp）==================
//
// 只钩 BitBlt 挡不住截屏（而且 hk41 现在是禁用状态）：
//   1. GetDC(NULL) 拿到屏幕 DC 之后直接 GetDIBits 读像素，少一步拷贝；
//   2. StretchBlt 缩放拷贝，整屏一样能拿全；
//   3. PrintWindow 按窗口直接抓，连屏幕 DC 都不用自己取。
//
// 判据沿用参考项目实测出来的结论（他们的 tools/dctest.cpp）：
//   GetDC(NULL) / GetDC(GetDesktopWindow())  → WindowFromDC == 桌面窗口  ← 命中
//   CreateCompatibleDC(screen)               → WindowFromDC == NULL      ← 内存 DC，放行
//   GetDC(任意窗口)                          → WindowFromDC == 该窗口    ← 不是整屏，放行
//
// 为什么必须先过滤：GetDIBits / StretchBlt 是**高频**函数，任何位图操作都走它们。
// 不过滤就会把极域自己的界面绘制、字体渲染一起涂白，直接把目标进程画花。
//
// 屏幕 DC 有两种，别只认第一种：
//   Window  —— GetDC(NULL) / GetWindowDC(桌面)：WindowFromDC 返回桌面窗口；
//   Display —— CreateDCW(L"DISPLAY")：WindowFromDC 一律返回 NULL，它是**设备** DC。
// 只看 WindowFromDC 会把 Display 当成内存 DC 放行，整屏照样被抓走（探针第 09 项）。
enum class ScreenDcKind { None, Window, Display };

static ScreenDcKind ClassifyScreenDc(HDC dc)
{
	if (!dc) return ScreenDcKind::None;
	// ⚠️ 这里**不能**调 GetDesktopWindow() —— 它本身已被 hkGetDesktopWindow(hk27) 钩住，
	//    在 !allowMonitor 时返回的是 fakeDesktopWindow，判据就永远不成立 ——
	//    正好在最需要它生效的那个模式下失效。desktopWindow 是 VLoad 里在装钩之前
	//    缓存的真实句柄；万一它还没初始化，退回走 trampoline 取原始值。
	HWND desk = desktopWindow;
	if (!desk && faGetDesktopWindow) desk = faGetDesktopWindow();
	__try {
		const HWND owner = WindowFromDC(dc);
		if (owner) return owner == desk ? ScreenDcKind::Window : ScreenDcKind::None;
		// owner == NULL 的分两种：内存 DC（OBJ_MEMDC）和显示 DC（OBJ_DC）。
		// 打印机也是 OBJ_DC，靠 TECHNOLOGY 挡掉；不能拿"尺寸差不多"猜 ——
		// 那会把离屏渲染的 DC 一起换掉。
		if (GetObjectType(dc) == OBJ_DC && GetDeviceCaps(dc, TECHNOLOGY) == DT_RASDISPLAY)
			return ScreenDcKind::Display;
		return ScreenDcKind::None;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		// 调用方传进来的野句柄：让原函数自己去报错，别在这里拦。
		return ScreenDcKind::None;
	}
}

// 对外的一层壳：通用宿主的 BitBlt 帧替换（DzjsTrainerHooks.cpp 的 Hook_BitBlt）
// 与三个截屏钩子共用同一套判据，否则几处各写一份「什么是屏幕 DC」，迟早会分叉。
//
// 刻意**不**提供"只判源 DC"的版本：显示 DC 同时也是正常的绘制目标（老程序直接往
// 屏幕 DC 上 BitBlt 画画面），少了目的端判据就会把宿主自己的绘制贴掉。
namespace GuardWindow {
	bool IsScreenCaptureInto(HDC src, HDC dest)
	{
		const ScreenDcKind kind = ClassifyScreenDc(src);
		if (kind == ScreenDcKind::None) return false;
		if (kind == ScreenDcKind::Window) return true;
		return GetObjectType(dest) == OBJ_MEMDC;
	}

	// GetDIBits 的 hdc 只用来取格式，像素来自 hbm —— 传了显示 DC 但读的是一张
	// 无关的小位图时不能动。只有整屏大小的位图才按抓屏处理。
	bool IsScreenDibSource(HDC hdc, HBITMAP hbm)
	{
		const ScreenDcKind kind = ClassifyScreenDc(hdc);
		if (kind != ScreenDcKind::Display) return kind == ScreenDcKind::Window;
		BITMAP bm = {};
		if (!hbm || GetObjectW(hbm, sizeof(bm), &bm) != sizeof(bm)) return false;
		return bm.bmWidth >= GetDeviceCaps(hdc, HORZRES)
			&& bm.bmHeight >= GetDeviceCaps(hdc, VERTRES);
	}
}

// ===== 通用替换：四条 GDI 捕获路径共用同一套决策与绘制 ======================
//
// 原来「替换成一张图」只在 LibJPEG20!EncodeToJPEGBuffer 这一条路上生效 ——
// 那是极域自己的编码器，换一个电子教室就不存在了。
// 这里把同一套逻辑挂到 GDI 层：谁抓到屏幕，谁就被换成同一张图。
// 决策复用 ReplaceCodec::PlanJpegFrame，图与 JPEG 路径共用 g_frames，
// 所以界面上换一张图，对所有捕获路径同时生效。

// 这一帧该变成什么。三态与 JPEG 路径完全一致（颜色口径见 ReplaceCodec.h）。
static ReplaceCodec::Plan PlanForCapture()
{
	ReplaceCodec::Request request;
	request.allowMonitor = allowMonitor;
	// 排查开关：SkipFrameHooks 打开时这几条钩子还在，但一律透传 —— 只留 RECORD 日志。
	request.videoModify = VVideoReplacementEnabled() && !g_skipFrameHooks;
	request.imageReady = g_frames.Valid();
	return ReplaceCodec::PlanJpegFrame(request);
}

// 没有替换图时的纯色：禁止监看 → 白（让教师看到一片空白）；
// 启用替换但允许监看 → 黑（把画面盖掉）。与 PlanJpegFrame 同一口径，
// 别"统一成白"—— 那是行为变更，不是重构。
static BYTE SolidFallback()
{
	return allowMonitor ? 0x00 : 0xFF;
}

// 把替换图铺到目标 DC 的矩形上。铺不上返回 false，由调用方回落纯色。
static bool OverlayOnDc(HDC dc, int x, int y, int w, int h)
{
	if (!dc || w <= 0 || h <= 0) return false;
	ReplaceState::Frame frame;
	if (!g_frames.Acquire(frame)) return false;
	bool ok = false;
	if (frame.dib && frame.width > 0 && frame.height > 0)
		ok = ReplaceCodec::PaintDib(dc, x, y, w, h, frame.dib, frame.width, frame.height, frame.dibStride);
	g_frames.Release();
	return ok;
}

// 纯色填充。PatBlt 对 DDB / DIB section 都有效，不需要知道位深和行距。
static void FillOnDc(HDC dc, int x, int y, int w, int h, BYTE value)
{
	if (!dc || w <= 0 || h <= 0) return;
	PatBlt(dc, x, y, w, h, value ? WHITENESS : BLACKNESS);
}

// 把替换图铺进调用方的 DIB 缓冲区。
//
// 与 DC 版本的差别：这里拿到的是一段裸内存，必须自己按位深写像素。
// 支持 24/32bpp，以及 16bpp 的 555（BI_RGB）和 565（BI_BITFIELDS + 0xF800/07E0/001F）。
// 8bpp 需要调色板量化，仍然返回 false 让调用方回落纯色（宁可整块变黑，也不要花屏）。
//
// startRow/fullHeight 用来处理「只请求了部分行」的 GetDIBits：目标第 i 行
// 对应整张位图的第 startRow+i 行，源图必须按整张高度映射，否则贴图会错位。
static bool OverlayOnDib(LPVOID bits, int width, int rows, int fullHeight,
	int startRow, int stride, WORD bitCount, DWORD compression, const DWORD* masks, bool bottomUp)
{
	if (!bits || width <= 0 || rows <= 0 || fullHeight <= 0) return false;

	// 16bpp 有两种布局，写错就是一片偏色（红蓝互换只是最轻的一种）。
	int pack16 = 0;   // 0=不是 16bpp / 1=555 / 2=565
	if (bitCount == 16) {
		if (compression == BI_RGB)
			pack16 = 1;
		else if (compression == BI_BITFIELDS && masks &&
		         masks[0] == 0xF800 && masks[1] == 0x07E0 && masks[2] == 0x001F)
			pack16 = 2;
		else
			return false;   // 自定义掩码：不去猜
	}
	else if (bitCount != 24 && bitCount != 32)
		return false;

	const int bytesPerPixel = bitCount / 8;
	if (stride < width * bytesPerPixel) return false;

	ReplaceState::Frame frame;
	if (!g_frames.Acquire(frame)) return false;

	bool ok = false;
	if (frame.rgb && frame.width > 0 && frame.height > 0) {
		for (int i = 0; i < rows; ++i) {
			const int dibRow = startRow + i;
			if (dibRow < 0 || dibRow >= fullHeight) break;
			// biHeight 为负是顶向下；为正则 DIB 第 0 行在底部。
			const int screenY = bottomUp ? (fullHeight - 1 - dibRow) : dibRow;
			int sy = (int)(((INT64)screenY * frame.height) / fullHeight);
			if (sy < 0) sy = 0;
			if (sy >= frame.height) sy = frame.height - 1;

			const BYTE* srow = frame.rgb + (size_t)sy * frame.width * 3;
			BYTE* drow = (BYTE*)bits + (size_t)i * stride;
			for (int x = 0; x < width; ++x) {
				int sx = (int)(((INT64)x * frame.width) / width);
				if (sx < 0) sx = 0;
				if (sx >= frame.width) sx = frame.width - 1;
				const BYTE* s = srow + (size_t)sx * 3;
				BYTE* d = drow + (size_t)x * bytesPerPixel;
				if (pack16) {
					// 通道截断比四舍五入快，误差半个色阶，肉眼看不出来。
					const WORD v = (pack16 == 2)
						? (WORD)(((s[0] >> 3) << 11) | ((s[1] >> 2) << 5) | (s[2] >> 3))
						: (WORD)(((s[0] >> 3) << 10) | ((s[1] >> 3) << 5) | (s[2] >> 3));
					d[0] = (BYTE)(v & 0xFF);
					d[1] = (BYTE)(v >> 8);
					continue;
				}
				d[0] = s[2];   // B
				d[1] = s[1];   // G
				d[2] = s[0];   // R
				if (bytesPerPixel == 4) d[3] = 0xFF;   // 32bpp 的填充字节给不透明
			}
		}
		ok = true;
	}
	g_frames.Release();
	return ok;
}

BOOL WINAPI hkStretchBlt(HDC hdcDest, int xDest, int yDest, int wDest, int hDest,
	HDC hdcSrc, int xSrc, int ySrc, int wSrc, int hSrc, DWORD rop)
{
	// 热路径：源不是屏幕 DC（绝大多数调用）直接放行，连日志都不写。
	if (!GuardWindow::IsScreenCaptureInto(hdcSrc, hdcDest))
		return faStretchBlt(hdcDest, xDest, yDest, wDest, hDest, hdcSrc, xSrc, ySrc, wSrc, hSrc, rop);

	// 只处理整块拷贝。rop 带 AND/OR/XOR 的是合成操作，覆盖会把画面毁掉。
	const bool isCopy = (rop == SRCCOPY) || (rop == (SRCCOPY | CAPTUREBLT));
	const ReplaceCodec::Plan plan = PlanForCapture();

	if (!isCopy || plan.action == ReplaceCodec::Action::Passthrough) {
		VRecordHook(L"StretchBlt", L"dest=%d,%d %dx%d src=%d,%d %dx%d rop=0x%X",
			xDest, yDest, wDest, hDest, xSrc, ySrc, wSrc, hSrc, rop);
		return faStretchBlt(hdcDest, xDest, yDest, wDest, hDest, hdcSrc, xSrc, ySrc, wSrc, hSrc, rop);
	}

	VTraceHook(L"hkStretchBlt");
	const BOOL result = faStretchBlt(hdcDest, xDest, yDest, wDest, hDest, hdcSrc, xSrc, ySrc, wSrc, hSrc, rop);
	// 先让真调用把内容画上去，再整块覆盖 —— 调用方拿到的是"成功"，但内容已经换了。
	if (result) {
		const bool drawn = plan.action == ReplaceCodec::Action::OverlayImage
			&& OverlayOnDc(hdcDest, xDest, yDest, wDest, hDest);
		if (!drawn) FillOnDc(hdcDest, xDest, yDest, wDest, hDest, SolidFallback());
	}
	return result;
}

BOOL WINAPI hkPrintWindow(HWND hwnd, HDC hdcBlt, UINT nFlags)
{
	const ReplaceCodec::Plan plan = PlanForCapture();
	if (plan.action == ReplaceCodec::Action::Passthrough) {
		if (loaded) VRecordHook(L"PrintWindow", L"hwnd=%p flags=0x%X", hwnd, nFlags);
		return faPrintWindow(hwnd, hdcBlt, nFlags);
	}

	VTraceHook(L"hkPrintWindow");
	const BOOL result = faPrintWindow(hwnd, hdcBlt, nFlags);
	if (result) {
		// hdcBlt 通常是内存 DC，尺寸只能从裁剪框反推。
		RECT rc = {};
		if (GetClipBox(hdcBlt, &rc) != ERROR && rc.right > rc.left && rc.bottom > rc.top) {
			const int w = rc.right - rc.left;
			const int h = rc.bottom - rc.top;
			const bool drawn = plan.action == ReplaceCodec::Action::OverlayImage
				&& OverlayOnDc(hdcBlt, rc.left, rc.top, w, h);
			if (!drawn) FillOnDc(hdcBlt, rc.left, rc.top, w, h, SolidFallback());
		}
	}
	return result;
}

int WINAPI hkGetDIBits(HDC hdc, HBITMAP hbm, UINT start, UINT cLines, LPVOID lpvBits, LPBITMAPINFO lpbmi, UINT usage)
{
	// 热路径：内存 DC 读回自己的位图，在这里就挡回去。
	if (!GuardWindow::IsScreenDibSource(hdc, hbm))
		return faGetDIBits(hdc, hbm, start, cLines, lpvBits, lpbmi, usage);

	const ReplaceCodec::Plan plan = PlanForCapture();
	if (plan.action == ReplaceCodec::Action::Passthrough) {
		VRecordHook(L"GetDIBits", L"start=%u lines=%u bits=%p", start, cLines, lpvBits);
		return faGetDIBits(hdc, hbm, start, cLines, lpvBits, lpbmi, usage);
	}

	VTraceHook(L"hkGetDIBits");
	const int result = faGetDIBits(hdc, hbm, start, cLines, lpvBits, lpbmi, usage);
	// 真调用已经把真实像素写进调用者的缓冲区，这里按"本次真正写入的行数"覆盖。
	if (result > 0 && lpvBits && lpbmi) {
		const WORD bitCount = lpbmi->bmiHeader.biBitCount;
		if (bitCount >= 8 && lpbmi->bmiHeader.biWidth > 0) {
			// 行距按 DIB 规则算：((width * bitCount + 31) / 32) * 4，四字节对齐。
			const int width = (int)lpbmi->bmiHeader.biWidth;
			const int stride = (int)((((DWORD)width * bitCount) + 31) / 32 * 4);
			const LONG rawHeight = lpbmi->bmiHeader.biHeight;
			const int fullHeight = rawHeight < 0 ? (int)-rawHeight : (int)rawHeight;
			const bool bottomUp = rawHeight > 0;
			// 24/32bpp 与 16bpp（555/565）都能贴图；8bpp 落到下面的纯色兜底。
			// BI_BITFIELDS 的掩码紧跟在 BITMAPINFOHEADER 后面，就是 bmiColors 那块。
			const DWORD* masks = lpbmi->bmiHeader.biCompression == BI_BITFIELDS
				? reinterpret_cast<const DWORD*>(lpbmi->bmiColors) : nullptr;
			const bool drawn = plan.action == ReplaceCodec::Action::OverlayImage
				&& OverlayOnDib(lpvBits, width, result, fullHeight, (int)start, stride,
				                bitCount, lpbmi->bmiHeader.biCompression, masks, bottomUp);
			// 兜底对 8/16/24/32bpp 都成立：0xFF 在 565 里是白，0x00 是黑。
			if (!drawn)
				FillMemory(lpvBits, (SIZE_T)stride * (SIZE_T)result, SolidFallback());
		}
	}
	return result;
}

LONG WINAPI hkChangeDisplaySettingsW(DEVMODEW* lpDevMode, DWORD dwFlags)
{
	return DISP_CHANGE_SUCCESSFUL;
}

HDESK WINAPI hkOpenDesktopA(LPCSTR lpszDesktop, DWORD dwFlags, BOOL fInherit, ACCESS_MASK dwDesiredAccess)
{
	SetLastError(ERROR_ACCESS_DENIED);
	return NULL;
}

HDESK WINAPI hkOpenInputDesktop(DWORD dwFlags,BOOL fInherit, ACCESS_MASK dwDesiredAccess)
{
	SetLastError(ERROR_ACCESS_DENIED);
	return NULL;
}
