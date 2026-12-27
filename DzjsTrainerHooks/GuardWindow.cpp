#include "HooksCommon.h"
#include "GuardWindow.h"
#include "GuardUnlock.h"
#include "ReplaceCodec.h"

// ===== GuardWindow ============================================================
// 从 DzjsTrainerHooks.cpp 机械迁出，函数体逐字节保持原样。

// 构建标记（定义在 DzjsTrainerHooks.cpp）。日志里带的这一串就是判「跑的是哪一版」的依据。
extern const wchar_t* VHooksBuildTag();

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
	int   srcW, srcH;      // 窗口化之前的尺寸，拖动时按这个比例钉住宽高
	ULONGLONG tick;
	// 客户区里铺满的那几个子窗口。广播画面不是父窗口自己画的：宿主在客户区里
	// 摊了一个渲染子窗口，按整屏尺寸 1:1 画进去。只把父窗口改小等于加了把剪刀，
	// 画面右下角被切掉、鹰还是原来那么大 —— 子窗口必须跟着一起摆。
	HWND  kids[4];
	int   kidInsetW[4];    // 客户区比这个子窗口宽/高出来的那一截（顶部工具栏等）
	int   kidInsetH[4];
	int   kidCount;
	// 用户拖过之后钉住的位置。伽卡他卡每隔一会儿就把它自己的广播窗口挪回
	// 屏幕正中（1718×918 上就是 266,163），拖动看着像「松手就弹回去」。
	// 钉住之后由 WM_WINDOWPOSCHANGING 把宿主自己那次挪动改回来。
	bool  pinned;
	POINT pinPos;
	// 已经挡下多少次宿主的挪动。挡是有代价的：宿主也可能靠「挪窗口」这一步
	// 推进自己的状态机，无限挡会把它的循环卡在原地。挡够就放手，最坏只是
	// 回到「拖完弹回去」，不会是掉线。
	int   pinHits;
	// 尺寸也一起钉。宿主有自己的布局定时器，隔一会儿就把窗口按原来的大小摆回去；
	// 不钉尺寸的话，用户拖出来的大小一秒内就还原，看起来就是「边框拖不动」。
	// 0 表示只钉位置。
	int   pinW, pinH;
	// 渲染子窗口该在哪儿（相对父客户区）。宿主同样会把它摆回 1:1 的旧尺寸：
	// 子窗口一大，整幅贴图就变成「刚好铺满」而被放行成 1:1，画面于是不停在
	// 「缩放后的整幅」和「原大左上角」之间跳。
	RECT  kidWant[4];
	bool  kidWantSet[4];
	int   kidPinHits;
	// 宿主自己悬在画面顶上的控件（极域那条广播 toolbar）不用单记：它和渲染层
	// 一样用客户区坐标，客户区让到标题条下面之后它自己就跟着下移了。挪它反而
	// 要跟宿主的布局定时器抢位，还得压宽度 —— 两条都不做。
	// 标题条。**不是子窗口**：宿主每帧把整个窗口矩形重画一遍（日志里那条
	// blit=779x614 src=779x584 就是它拿渲染层的内容铺满整个窗口），画在
	// 客户区里的子窗口会被这一下整条盖掉。改成一个属于我们的顶层小窗，
	// 以广播窗口为 owner —— owned 窗口恒在 owner 之上，宿主怎么画都盖不住。
	HWND  capBar;
	// 这个窗口被我们窗口化之后有没有真正拿到过前台。启动那一下宿主（Veyon 的
	// LockWidget）靠 raiseWindow/SetForegroundWindow 把演示窗口激活；拿不到前台
	// 的话 setFocus 和 grabMouse 都落空，窗口看着在、却不在焦点上。首次激活必须
	// 放行；激活过一次之后宿主再来抢前台才挡（用户已经点了别的窗口）。
	bool  everFront;
};

// 有渲染子窗口在册时才值得为每次 BitBlt 查一次 WindowFromDC。
static volatile LONG g_eduKidLive = 0;
// 在册的广播窗口数。
//
// 这条计数是给「不用渲染子窗口」的产品开的门：联想传奇的 Student.exe 一个子窗口
// 都没有，画面是拿它自己的窗口 DC 一帧一帧贴上去的（日志里 `shrink note` 后面
// 一条 `child of` 都没有，就是它）。原来这里只看 g_eduKidLive，那种窗口永远
// 进不了缩放分支 —— 窗口缩到 70%，画面还是 1718x918 原大糊在左上角，露出来的
// 那一块就是「缩放没用」。
static volatile LONG g_eduTrackedLive = 0;
// 缩放贴图太贵就彻底停掉。伽卡他卡是拿宿主自己的 UI 线程画每一帧的：StretchBlt
// 一次几十毫秒，帧率一上去就把它的心跳和广播一起饿死，老师端直接判学生离线。
// 画面不缩放只是难看，掉线是没法用 —— 所以这里宁可退回 1:1。
static volatile LONG g_eduScaleOff = 0;
// 我们自己正在挪窗口（窗口化、菜单、拖动）。这期间不许钉位置，否则自己把自己挡住。
//
// **按线程算**。拖标题条的那一段跑在消息中心线程上，而被拖的窗口属于宿主线程：
// 原来用一个全局标志，消息中心线程在跨线程 SetWindowPos 里把标志置上的这一瞬，
// 宿主线程正好也在调 SetWindowPos（它那套保活每 30ms 一次），于是宿主那次请求
// 一路绿灯，窗口当场撑成整屏；等下一拍又被钉回小窗。用户看到的就是拖动时窗口
// 反复「闪全屏」，日志里全是 `fit child ... 1718x888 -> 1141x610` 的对跳。
// 改成线程局部之后，一个线程的「放行」再也不会替另一个线程开门。
static __declspec(thread) bool g_eduPermitMove = false;
// 用户正在拖边框（WM_ENTERSIZEMOVE 到 WM_EXITSIZEMOVE 之间）。这段里所有尺寸
// 变化都是用户的意思，一个都不许钉；松手时把新矩形（位置 + 尺寸）钉上。
static volatile bool g_eduUserSizing = false;
// 拖边框期间「用户最后一次拉到的矩形」。宿主的保活撑回也落在这段时间里，
// 拿拖动前的 pin 去挡，就是把用户刚拉出来的尺寸按回去 —— 松手时量到的还是
// 旧尺寸，用户看到的是「拖完自己恢复原状」。撑回时改用这里记的矩形。
// 只在 WM_ENTERSIZEMOVE 到 WM_EXITSIZEMOVE 之间有效。
static HWND g_eduSizingHwnd = NULL;
static RECT g_eduSizingRect = {};
static volatile bool g_eduSizingRectValid = false;
// 拖标题条这一段（我们自己的拖动循环，不走 WM_ENTERSIZEMOVE）：只许挪，尺寸
// 冻结在按下去那一刻。宿主的保活定时器每 30ms 想把窗口撑回整屏一次，只要漏过去
// 一条，用户就看到窗口闪一下全屏再缩回来 —— 拖多久闪多久。尺寸单独存一份，
// 位置由拖动循环一步步更新。
static HWND g_eduCapDragHwnd = NULL;
static RECT g_eduCapDragRect = {};
static volatile bool g_eduCapDragValid = false;
// 我们自己的巡查线程（消息中心）。建标题条这种「创建窗口 + 同步拉回一堆消息」的
// 动作只在它上面做：宿主线程的钩子栈上建子窗口，会把宿主的布局循环看到半成品，
// 之前整进程崩在 VEduCaptionButtons 的第一条写内存指令上就是这么来的。
static volatile DWORD g_eduUiThread = 0;

static SRWLOCK g_eduWinLock = SRWLOCK_INIT;
static VEduClassSize g_eduClassSizes[8] = {};
static VEduTrackedWindow g_eduTracked[12] = {};

// 拖动代理（定义在下面）。清理跟踪表时要先把子类过程摘掉。
static void VEduRemoveDragProxy(HWND hWnd);
// 渲染子窗口（定义在拖动代理之后）：子类里收到 WM_SIZE 要调它。
static void VEduFitRenderChildren(HWND hWnd);
static void VEduNoteRenderChildren(HWND hWnd);
static bool VEduShowMenuAt(HWND hWnd, POINT pt);
static UINT VEduFitChildMsg();
static void VEduRemoveKidProxy(HWND kid);
// 自绘标题条（定义在拖动代理前面）：宿主会把整幅画面画到整个窗口矩形上，
// 加系统非客户区等于把同一幅画挪下去一个标题栏高度，屏幕上就是两层错开的桌面。
// 所以不要非客户区，标题条画在客户区顶部，渲染层从它下面开始。
static int  VEduLayoutCaption(HWND parent);
// 补可拖边框（定义在拖动代理之后）。命中测试里要用它把宿主改回去的样式补回来。
static void VEduEnsureResizable(HWND hWnd);
// 判「这块尺寸是不是铺满整块监视器」（定义在询问框那一段后面）。
// 拖标题条时要靠它把宿主那个整屏尺寸挡在 pin 外面。
static bool VEduCoversMonitor(HWND hWnd, int cx, int cy);
static void VEduDestroyCaption(HWND parent);
static void VEduBindCaption(HWND parent, HWND bar);
static void VEduPlaceCaption(HWND parent, HWND bar, const RECT& rcWin, int barH, bool show);
static void VEduResetCaptionState();
static void VEduResetBackdrop();
static bool VEduToggleFullScreen(HWND hWnd);
static bool VEduToggleTopmost(HWND hWnd);
static void VEduRequestClose(HWND hWnd);
static HWND VEduCaptionOf(HWND parent);
static void VEduGuardCaught(const wchar_t* where, EXCEPTION_POINTERS* info);
static void VEduNoteFront(HWND hWnd);
static int  VEduCaptionHeight(HWND hWnd);
// 量画面本身的尺寸（客户区里铺满的那个渲染子窗口）。比例只能按它算。
static bool VEduMeasureSource(HWND hWnd, int& sw, int& sh);

// 「宿主自己的 WM_SIZE 已经跑完了，现在可以摆渲染子窗口」。子类过程在宿主窗口
// 过程**之前**跑，所以收到 WM_SIZE 时宿主还没把画面铺回去，当场摆会被它覆盖；
// 只投递一条消息，等这轮消息处理完再摆。
static UINT VEduFitChildMsg()
{
	static UINT s_msg = 0;
	if (!s_msg) s_msg = RegisterWindowMessageW(L"DzjsTrainer.FitBroadcastChild");
	return s_msg;
}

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

// 窗口化生效了没有：跟踪表里只要还有一个活窗口，就算生效。
// GuardInput 用它把「宿主的输入封锁」从无条件照办改成「全屏时照办、窗口化后
// 失效」——否则广播窗口缩成小窗之后，用户点桌面和任务栏全被宿主那套鼠标钩子
// 吃掉，症状就是「点哪儿都拿不到焦点」。
bool VIsWindowedActive()
{
	bool any = false;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i)
		if (g_eduTracked[i].hwnd) { any = true; break; }
	ReleaseSRWLockShared(&g_eduWinLock);
	return any;
}

// 宿主有自己的布局定时器，隔一会儿就把样式写回原来那套：WS_POPUP 加
// WS_EX_TOOLWINDOW，没有 WS_THICKFRAME。我们补一次、它改一次，窗口边框跟着
// 一有一无地闪，边框也时有时无 —— 用户说的「拖不动边框」有这一半。这里直接在
// SetWindowLong 上做位级合并：谁写都行，写完该在的位还在。
// 只动被我们窗口化过的窗口，别的一概不碰。
LONG VEduMergeTrackedStyle(HWND hWnd, int nIndex, LONG want)
{
	if (!forceWindowed || !hWnd || !VEduIsTracked(hWnd)) return want;
	if (nIndex == GWL_STYLE) {
		want |= WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
		want &= ~(WS_CAPTION | WS_MAXIMIZE);
	}
	else if (nIndex == GWL_EXSTYLE) {
		want = (want & ~WS_EX_TOOLWINDOW) | WS_EX_APPWINDOW;
	}
	return want;
}

static void VEduTrackWindow(HWND hWnd, int cx, int cy, int srcW = 0, int srcH = 0)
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
	// 槽位换人时子窗口列表必须清掉：留着上一个窗口的渲染子窗口，摆尺寸就摆到
	// 别人家里去了。
	HWND orphanBar = NULL;
	if (g_eduTracked[slot].hwnd != hWnd) {
		SecureZeroMemory(g_eduTracked[slot].kids, sizeof(g_eduTracked[slot].kids));
		SecureZeroMemory(g_eduTracked[slot].kidInsetW, sizeof(g_eduTracked[slot].kidInsetW));
		SecureZeroMemory(g_eduTracked[slot].kidInsetH, sizeof(g_eduTracked[slot].kidInsetH));
		SecureZeroMemory(g_eduTracked[slot].kidWant, sizeof(g_eduTracked[slot].kidWant));
		SecureZeroMemory(g_eduTracked[slot].kidWantSet, sizeof(g_eduTracked[slot].kidWantSet));
		g_eduTracked[slot].kidCount = 0;
		g_eduTracked[slot].kidPinHits = 0;
		g_eduTracked[slot].pinned = false;
		g_eduTracked[slot].pinPos.x = 0;
		g_eduTracked[slot].pinPos.y = 0;
		g_eduTracked[slot].pinW = 0;
		g_eduTracked[slot].pinH = 0;
		g_eduTracked[slot].pinHits = 0;
		g_eduTracked[slot].everFront = false;
		// 新窗口，缩放从正常档开始：上一个窗口留下的降档不该算到它头上。
		InterlockedExchange(&g_eduScaleOff, 0);
		orphanBar = g_eduTracked[slot].capBar;
		g_eduTracked[slot].capBar = NULL;
	}
	g_eduTracked[slot].hwnd = hWnd;
	wcscpy_s(g_eduTracked[slot].cls, cls);
	g_eduTracked[slot].cx = cx;
	g_eduTracked[slot].cy = cy;
	// 源比例只记第一次：窗口化之后尺寸会一直变，比例不能跟着变。
	// 优先量渲染子窗口 —— 传进来的 srcW/srcH 是「窗口化之前的窗口矩形」，含边框，
	// 而且头一次窗口化时它可能还是宿主给的中间态（正方形就是这么来的）。
	if (g_eduTracked[slot].srcW <= 0 || g_eduTracked[slot].srcH <= 0) {
		int mw = 0, mh = 0;
		if (VEduMeasureSource(hWnd, mw, mh)) {
			g_eduTracked[slot].srcW = mw;
			g_eduTracked[slot].srcH = mh;
		} else {
			g_eduTracked[slot].srcW = srcW;
			g_eduTracked[slot].srcH = srcH;
		}
	}
	g_eduTracked[slot].tick = GetTickCount64();
	// 进门时它已经是前台（巡查补救那条路：宿主先摆好、先激活，我们后缩）：
	// 记成「已经激活过」，后面宿主再抢前台就该挡。
	if (GetForegroundWindow() == hWnd) g_eduTracked[slot].everFront = true;
	// 在册窗口数：Bitmap 那条热路径靠它判「值不值得继续查」。
	int live = 0;
	for (int i = 0; i < _countof(g_eduTracked); ++i)
		if (g_eduTracked[i].hwnd) ++live;
	InterlockedExchange(&g_eduTrackedLive, live);
	ReleaseSRWLockExclusive(&g_eduWinLock);
	// 槽位换人时那条标题条也得跟着走，不然它会一直停在旧窗口的位置上。
	if (orphanBar && IsWindow(orphanBar)) {
		if (GetWindowThreadProcessId(orphanBar, NULL) == GetCurrentThreadId())
			DestroyWindow(orphanBar);
		else
			PostMessageW(orphanBar, WM_CLOSE, 0, 0);
	}
}

// 钉住的整块矩形。右下角等于左上角时表示只钉位置、不管尺寸。
static bool VEduPinnedRect(HWND hWnd, RECT& rc)
{
	if (!hWnd) return false;
	bool found = false;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		if (!g_eduTracked[i].pinned) break;
		rc.left = g_eduTracked[i].pinPos.x;
		rc.top = g_eduTracked[i].pinPos.y;
		rc.right = g_eduTracked[i].pinW > 0 ? rc.left + g_eduTracked[i].pinW : 0;
		rc.bottom = g_eduTracked[i].pinH > 0 ? rc.top + g_eduTracked[i].pinH : 0;
		found = true;
		break;
	}
	ReleaseSRWLockShared(&g_eduWinLock);
	return found;
}

// 尺寸给 0 就只钉位置。
static void VEduSetPinnedRect(HWND hWnd, int x, int y, int cx, int cy)
{
	if (!hWnd) return;
	AcquireSRWLockExclusive(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		g_eduTracked[i].pinned = true;
		g_eduTracked[i].pinPos.x = x;
		g_eduTracked[i].pinPos.y = y;
		g_eduTracked[i].pinW = cx > 0 ? cx : 0;
		g_eduTracked[i].pinH = cy > 0 ? cy : 0;
		g_eduTracked[i].pinHits = 0;
		break;
	}
	ReleaseSRWLockExclusive(&g_eduWinLock);
}

static void VEduSetPinnedPos(HWND hWnd, int x, int y)
{
	// 只挪位置的地方（拖标题条、拖客户区）把当时的尺寸一起记下来：宿主接下来
	// 不只挪位置，还会顺手按它的布局改尺寸，不记就挡不住那一半。
	//
	// 但「当时的尺寸」不一定是用户要的。极域的保活定时器每秒都把窗口撑回
	// 整屏一次，按下鼠标那一刻正撞上就量到整屏 —— 那样钉下去，之后每次搬
	// 位置都顺带把窗口恢复成全屏，用户看到的是「一拖标题条就变全屏」。
	// 量到整屏时尺寸沿用上一次的 pin，只更新位置。
	RECT rc = {};
	int cx = 0, cy = 0;
	bool needShrink = false;
	if (hWnd && GetWindowRect(hWnd, &rc)) {
		cx = static_cast<int>(rc.right - rc.left);
		cy = static_cast<int>(rc.bottom - rc.top);
		if (cx > 0 && cy > 0 && VEduCoversMonitor(hWnd, cx, cy)) {
			RECT old = {};
			if (VEduPinnedRect(hWnd, old) && old.right > old.left && old.bottom > old.top) {
				const int px = static_cast<int>(old.right - old.left);
				const int py = static_cast<int>(old.bottom - old.top);
				static volatile LONG s_n = 0;
				if (InterlockedIncrement(&s_n) <= 12)
					VDebugLog(L"pin pos keep size hwnd=%p cur=%dx%d pin=%dx%d", hWnd, cx, cy, px, py);
				cx = px;
				cy = py;
				needShrink = true;
			}
		}
	}
	// **先改 pin 再动窗口**。反过来的话，下面那次 SetWindowPos 会走自己的
	// WM_WINDOWPOSCHANGING，拿的还是上一格的 pin，于是每拖一帧就被按回上一格 ——
	// 日志里位置在 312/306/303/293 之间倒退，用户看到的是「拖不动、窗口在抖」。
	VEduSetPinnedRect(hWnd, x, y, cx, cy);
	if (needShrink && raSetWindowPos)
		raSetWindowPos(hWnd, NULL, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE);
}

// 这次还挡不挡。预算用完返回 false，调用方就此放手。
// 门槛给得很宽：宿主那套「摆回自己的矩形」是按秒发的，一天也就几千次；真要是
// 在循环里刷到这么多，说明它已经陷在自己的重排里，再挡下去只会把它卡死。
static const int kEduPinBudget = 5000;
static bool VEduPinBudgetOk(HWND hWnd)
{
	if (!hWnd) return false;
	bool ok = false;
	AcquireSRWLockExclusive(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		if (g_eduTracked[i].pinHits < kEduPinBudget) {
			++g_eduTracked[i].pinHits;
			ok = true;
		}
		else if (g_eduTracked[i].pinned) {
			g_eduTracked[i].pinned = false;
			VDebugLog(L"pin budget exhausted hwnd=%p, 放开位置与尺寸", hWnd);
		}
		break;
	}
	ReleaseSRWLockExclusive(&g_eduWinLock);
	return ok;
}

static void VEduClearPinnedPos(HWND hWnd)
{
	if (!hWnd) return;
	AcquireSRWLockExclusive(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		g_eduTracked[i].pinned = false;
		break;
	}
	ReleaseSRWLockExclusive(&g_eduWinLock);
}

// ===== 拖边框期间的尺寸基准 ==================================================
// 进入拖动时先量一次当前矩形；之后每一个「用户自己拉出来」的中间态都记下来。
// 宿主那套保活撑回（尺寸覆盖整块监视器）落在这段里时，用它顶回去，而不是用
// 拖动前的 pin —— 否则每来一次撑回就把用户的拖动进度抹掉一格。
static void VEduSizingBegin(HWND hWnd)
{
	g_eduSizingHwnd = hWnd;
	g_eduSizingRectValid = false;
	RECT rc = {};
	if (hWnd && GetWindowRect(hWnd, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
		g_eduSizingRect = rc;
		g_eduSizingRectValid = true;
	}
}

static void VEduSizingEnd()
{
	g_eduSizingHwnd = NULL;
	g_eduSizingRectValid = false;
}

static void VEduSizingNote(HWND hWnd, int x, int y, int cx, int cy, UINT flags)
{
	if (hWnd != g_eduSizingHwnd || !g_eduSizingRectValid) return;
	if ((flags & SWP_NOMOVE) == 0) {
		g_eduSizingRect.left = x;
		g_eduSizingRect.top = y;
	}
	if ((flags & SWP_NOSIZE) == 0 && cx > 0 && cy > 0) {
		g_eduSizingRect.right = g_eduSizingRect.left + cx;
		g_eduSizingRect.bottom = g_eduSizingRect.top + cy;
	}
}

static bool VEduSizingKeep(HWND hWnd, RECT& rc)
{
	if (hWnd != g_eduSizingHwnd || !g_eduSizingRectValid) return false;
	rc = g_eduSizingRect;
	return rc.right > rc.left && rc.bottom > rc.top;
}

// 拖标题条期间的尺寸冻结。返回 true 表示参数被改写，调用方按改过的走。
// 只改尺寸，不碰位置：位置是拖动循环一步一步摆出来的。
static bool VEduCapDragHold(HWND hWnd, int& cx, int& cy, UINT& flags)
{
	if (!g_eduCapDragValid || !hWnd || hWnd != g_eduCapDragHwnd) return false;
	if (flags & SWP_NOSIZE) return false;
	const int w = static_cast<int>(g_eduCapDragRect.right - g_eduCapDragRect.left);
	const int h = static_cast<int>(g_eduCapDragRect.bottom - g_eduCapDragRect.top);
	if (w <= 0 || h <= 0) return false;
	if (cx == w && cy == h) return false;
	static volatile LONG s_n = 0;
	if (InterlockedIncrement(&s_n) <= 12)
		VDebugLog(L"drag size hold hwnd=%p host=%dx%d keep=%dx%d", hWnd, cx, cy, w, h);
	cx = w;
	cy = h;
	flags &= ~SWP_NOSIZE;
	return true;
}

static void VEduCapDragHoldEnd()
{
	g_eduCapDragValid = false;
	g_eduCapDragHwnd = NULL;
	g_eduCapDragRect = {};
}

// 这个窗口是不是记录在案的渲染子窗口（广播画面那一层）。
static bool VEduIsRenderKid(HWND hWnd)
{
	if (!hWnd) return false;
	bool found = false;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked) && !found; ++i) {
		for (int k = 0; k < g_eduTracked[i].kidCount; ++k) {
			if (g_eduTracked[i].kids[k] == hWnd) { found = true; break; }
		}
	}
	ReleaseSRWLockShared(&g_eduWinLock);
	return found;
}

// 这个子窗口该停在哪儿（相对父客户区）。宿主往回调的时候按这个挡。
static bool VEduKidWantRect(HWND kid, RECT& rc)
{
	if (!kid) return false;
	bool found = false;
	// 这个函数在宿主的窗口过程里被调用（渲染层每次摆位都过一遍）。别在这儿死等：
	// 万一某个线程在持锁期间出了事，无限等下去就是把宿主的界面整个冻住。
	// 拿不到就返回 false，当作「这一拍没有判据」，宿主照自己的意思摆，下一拍再挡。
	if (!TryAcquireSRWLockShared(&g_eduWinLock)) return false;
	for (int i = 0; i < _countof(g_eduTracked) && !found; ++i) {
		for (int k = 0; k < g_eduTracked[i].kidCount; ++k) {
			if (g_eduTracked[i].kids[k] != kid || !g_eduTracked[i].kidWantSet[k]) continue;
			rc = g_eduTracked[i].kidWant[k];
			found = true;
			break;
		}
	}
	ReleaseSRWLockShared(&g_eduWinLock);
	return found;
}

// 渲染层这一刻该在哪：父客户区减掉登记时量到的两侧差值。
//
// 和表里存的那份 want 相比，这一份用的是**此刻**的客户区。want 只在巡查和
// WM_SIZE 之后更新，最多滞后一拍；拿它当判据，窗口正在变的时候就会把子窗口
// 按回旧尺寸 —— 画面在「刚缩好的样子」和「上一格的样子」之间对跳，露出来的
// 就是错位加黑边。这里现算，跟得上。
static bool VEduKidLiveRect(HWND kid, RECT& rc)
{
	HWND parent = kid ? GetParent(kid) : NULL;
	if (!parent) return false;
	RECT cr = {};
	if (!GetClientRect(parent, &cr)) return false;
	const int cw = static_cast<int>(cr.right - cr.left);
	const int ch = static_cast<int>(cr.bottom - cr.top);
	if (cw < 32 || ch < 32) return false;
	int iw = 0, ih = 0;
	bool known = false;
	if (TryAcquireSRWLockShared(&g_eduWinLock)) {
		for (int i = 0; i < _countof(g_eduTracked); ++i) {
			for (int k = 0; k < g_eduTracked[i].kidCount; ++k) {
				if (g_eduTracked[i].kids[k] != kid) continue;
				iw = g_eduTracked[i].kidInsetW[k];
				ih = g_eduTracked[i].kidInsetH[k];
				known = true;
				break;
			}
			if (known) break;
		}
		ReleaseSRWLockShared(&g_eduWinLock);
	}
	// 不在册的子窗口（宿主的工具栏、状态条）一个参数都不许碰。
	if (!known) return false;
	rc = {};
	// 左边沿用子窗口此刻的横向位置：有的产品把它摆在客户区中间，按 0 算等于
	// 每拍都往左拽一格。
	RECT wr = {};
	if (GetWindowRect(kid, &wr)) {
		POINT tl = { wr.left, wr.top };
		ScreenToClient(parent, &tl);
		if (tl.x > 0 && tl.x < cw / 4) rc.left = tl.x;
	}
	rc.right = rc.left + (cw - iw);
	rc.bottom = ch - ih;
	return rc.right - rc.left >= 32 && rc.bottom - rc.top >= 32;
}

// 子窗口的挡截预算。宿主只是「摆回自己那一次」，几十次就够；真要是无限循环
// 反复摆，放手让它去，免得把宿主的布局线程卡死。
static bool VEduKidPinBudgetOk(HWND kid)
{
	if (!kid) return false;
	bool ok = false;
	// 同上：这是宿主线程的热路径，拿不到锁就当预算用完，别把宿主挂在这儿。
	if (!TryAcquireSRWLockExclusive(&g_eduWinLock)) return false;
	for (int i = 0; i < _countof(g_eduTracked) && !ok; ++i) {
		for (int k = 0; k < g_eduTracked[i].kidCount; ++k) {
			if (g_eduTracked[i].kids[k] != kid) continue;
			if (g_eduTracked[i].kidPinHits < kEduPinBudget) {
				++g_eduTracked[i].kidPinHits;
				ok = true;
			}
			break;
		}
	}
	ReleaseSRWLockExclusive(&g_eduWinLock);
	return ok;
}

// 画面本身的尺寸：客户区里铺满的那个渲染子窗口。窗口化之前它还是 1:1 原尺寸，
// 这时候量最准。
//
// 不能拿窗口矩形当比例。它含边框（1718×918 这种），头一次窗口化时甚至可能还是
// 宿主给的中间态 —— 用户看到「一上来是个正方形窗口」，就是比例从这里取的。
static bool VEduMeasureSource(HWND hWnd, int& sw, int& sh)
{
	if (!hWnd) return false;
	RECT cr = {};
	if (!GetClientRect(hWnd, &cr)) return false;
	const int cw = static_cast<int>(cr.right - cr.left);
	const int ch = static_cast<int>(cr.bottom - cr.top);
	if (cw < 64 || ch < 64) return false;
	int bw = 0, bh = 0;
	for (HWND k = GetWindow(hWnd, GW_CHILD); k; k = GetWindow(k, GW_HWNDNEXT)) {
		RECT kr = {};
		if (!GetWindowRect(k, &kr)) continue;
		const int kw = static_cast<int>(kr.right - kr.left);
		const int kh = static_cast<int>(kr.bottom - kr.top);
		// 只认铺满客户区的：渲染层、全屏遮罩都长这样；按钮、工具栏不够大。
		if (kw < cw * 8 / 10 || kh < ch * 6 / 10) continue;
		if (static_cast<long long>(kw) * kh > static_cast<long long>(bw) * bh) {
			bw = kw;
			bh = kh;
		}
	}
	if (bw < 64 || bh < 64) return false;
	sw = bw;
	sh = bh;
	return true;
}

// 查这个窗口的源宽高比。广播画面是按客户区拉伸渲染的，窗口比例一变画面就变形。
static bool VEduSourceAspect(HWND hWnd, int& sw, int& sh)
{
	sw = 0;
	sh = 0;
	if (!hWnd) return false;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		sw = g_eduTracked[i].srcW;
		sh = g_eduTracked[i].srcH;
		break;
	}
	ReleaseSRWLockShared(&g_eduWinLock);
	return sw > 0 && sh > 0;
}

static void VEduResetStates();

void VEduResetWindowedState()
{
	// 先把要摘的句柄全部拷出来，再放锁：SetWindowLongPtrW 对别的线程的窗口是
	// 同步的，持着共享锁等它返回，会跟正在要独占锁的路径（VEduTrackWindow）
	// 对死 —— SRW 锁不可重入，那条路一堵就是退出卡住。
	const int kSlots = _countof(g_eduTracked);
	const int kKids = _countof(g_eduTracked[0].kids);
	HWND parents[_countof(g_eduTracked)] = {};
	HWND bars[_countof(g_eduTracked)] = {};
	HWND kids[_countof(g_eduTracked)][4] = {};
	int n = 0;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < kSlots; ++i) {
		if (!g_eduTracked[i].hwnd) continue;
		parents[n] = g_eduTracked[i].hwnd;
		bars[n] = g_eduTracked[i].capBar;
		for (int k = 0; k < kKids; ++k) kids[n][k] = g_eduTracked[i].kids[k];
		++n;
	}
	ReleaseSRWLockShared(&g_eduWinLock);

	// 卸载前必须把挂在这些窗口上的过程收干净：DLL 一卸，那张跳转表就指向
	// 不存在的代码，宿主下一次收到鼠标消息直接崩。
	// 标题条是我们自己建的窗口，过程也在这个 DLL 里，一样要销毁。
	for (int i = 0; i < n; ++i) {
		if (bars[i] && IsWindow(bars[i])) {
			VEduBindCaption(parents[i], NULL);
			if (GetWindowThreadProcessId(bars[i], NULL) == GetCurrentThreadId())
				DestroyWindow(bars[i]);
			else
				PostMessageW(bars[i], WM_CLOSE, 0, 0);
		}
		VEduRemoveDragProxy(parents[i]);
		for (int k = 0; k < kKids; ++k)
			if (kids[i][k]) VEduRemoveKidProxy(kids[i][k]);
	}
	VEduResetCaptionState();
	AcquireSRWLockExclusive(&g_eduWinLock);
	SecureZeroMemory(g_eduTracked, sizeof(g_eduTracked));
	SecureZeroMemory(g_eduClassSizes, sizeof(g_eduClassSizes));
	ReleaseSRWLockExclusive(&g_eduWinLock);
	InterlockedExchange(&g_eduKidLive, 0);
	InterlockedExchange(&g_eduTrackedLive, 0);
	InterlockedExchange(&g_eduScaleOff, 0);
	VEduResetBackdrop();
	VEduResetStates();
}

static bool VEduCoversMonitor(HWND hWnd, int cx, int cy);
static bool VEduIsOwnWindow(HWND hWnd);
static bool VEduIsTrainerWindow(HWND hWnd);

// ===== 一个窗口怎么摆：查记录，不猜 ==========================================
// 只有两档，用户说了算：
//   kEduModeWindowed  窗口化（默认值，「没有记录」就是这一档）
//   kEduModeFull      全屏（用户点过菜单里的「全屏」，或询问框答了「是」）
//
// 置顶也是一档记录：默认、强制开、强制关，用户点过就以他点的为准。
//
// 记录分两层：窗口级和窗口类级。宿主广播时经常一帧一个新窗口（HWND 变），类级
// 记录让新窗口沿用上一帧的选择，用户不用每帧重新点。没有有效期 —— 点过一次就是
// 那个意思，除非他再点一次。以前这里是 10 分钟 TTL 的「答案」，过期就忘，于是
// 同一个窗口过一会儿又自己缩回去，看起来就是「点全屏没用」。
//
// 判断链也就只剩一句：记录说窗口化才窗口化，别的一律放行。
//
// 询问框还是从**调用线程**弹（宿主自己的 UI 线程）。在框里 pumping 消息会让同一
// 路径重入，所以用 g_eduAsking 挡重入：正在问的时候不叠第二层框，也不放行宿主的
// 新请求 —— 只让框自己的窗口操作过去，其余照常改小、摘置顶，免得框被盖住。
enum : int {
	kEduModeWindowed = 0,
	kEduModeFull     = 1,
	kEduTopDefault   = 0,
	kEduTopOn        = 1,
	kEduTopOff       = 2,
};

struct VEduWinState {
	HWND      hwnd;       // 非空 = 窗口级记录
	WCHAR     cls[48];    // 窗口级记下当时的类名；类级记录靠它匹配
	int       mode;
	int       top;
	ULONGLONG tick;       // 只用来淘汰最旧的槽，不是有效期
};

static VEduWinState g_eduStates[24] = {};
static SRWLOCK g_eduStateLock = SRWLOCK_INIT;
static volatile LONG g_eduAsking = 0;
static const WCHAR kEduAskTitle[] = L"Dzjs Trainer - 全屏请求";
// 框要是没人答，宿主就一直停在那儿。这里等多久，宿主那条线程就死多久 ——
// 框是盖在广播层上面弹的，用户常常根本看不见，于是「点什么都没反应」。
// 实测最长的一次停了 41 秒。默认已经不问（AskFullScreen=FALSE），只有用户
// 自己把开关拨回「询问」才走这条路，等 6 秒够了。
static const int kEduAskTimeoutSec = 6;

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
	bool seen = false;
	for (int i = 0; i < 50; ++i) {
		Sleep(100);
		HWND box = FindWindowW(L"#32770", kEduAskTitle);
		if (!box) continue;
		seen = true;
		// 框刚建出来的时候宿主的广播层可能已经是 TOPMOST，框被压在后面。
		// 这里主动抬一次，抬完再开始计时。
		SetWindowPos(box, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
		break;
	}
	Sleep(static_cast<DWORD>(kEduAskTimeoutSec) * 1000);
	HWND box = FindWindowW(L"#32770", kEduAskTitle);
	VDebugLog(L"ask timeout seen=%d box=%p", seen ? 1 : 0, reinterpret_cast<void*>(box));
	if (!box) return 0;
	// 不能只发 WM_CLOSE：MessageBox 把它翻成 IDCANCEL，而 MB_YESNO 的框没有
	// 「取消」这个按钮，对话框过程直接丢掉，框照样挂着 —— 日志里那个三分钟的
	// 框就是这么来的。按「否」的按钮 ID 回一次，等于用户自己点了「否」。
	PostMessageW(box, WM_COMMAND, MAKEWPARAM(IDNO, BN_CLICKED), 0);
	// 还是不动就再来一下，兜底。
	Sleep(500);
	if (IsWindow(box)) PostMessageW(box, WM_CLOSE, 0, 0);
	return 0;
}

static void VEduResetStates()
{
	AcquireSRWLockExclusive(&g_eduStateLock);
	SecureZeroMemory(g_eduStates, sizeof(g_eduStates));
	ReleaseSRWLockExclusive(&g_eduStateLock);
}

// 查记录：先按窗口，再按窗口类。found = 查到了（否则就是默认档）。
static bool VEduStateFind(HWND hWnd, int* mode, int* top)
{
	if (mode) *mode = kEduModeWindowed;
	if (top) *top = kEduTopDefault;
	if (!hWnd) return false;

	WCHAR cls[48] = {};
	VEduClassNameOf(hWnd, cls, _countof(cls));
	bool found = false;
	AcquireSRWLockShared(&g_eduStateLock);
	for (int pass = 0; pass < 2 && !found; ++pass) {
		for (int i = 0; i < _countof(g_eduStates); ++i) {
			const VEduWinState& s = g_eduStates[i];
			if (pass == 0) {
				if (!s.hwnd || s.hwnd != hWnd) continue;
			} else {
				if (s.hwnd || !s.cls[0] || !cls[0]) continue;
				if (wcscmp(s.cls, cls) != 0) continue;
			}
			if (mode) *mode = s.mode;
			if (top) *top = s.top;
			found = true;
			break;
		}
	}
	ReleaseSRWLockShared(&g_eduStateLock);
	return found;
}

// 写记录。窗口级和类级各写一条：窗口级认这一个窗口，类级让下一帧新建的同款
// 窗口沿用。setMode / setTop 分开，改置顶不该顺手把模式重置掉。
static void VEduStateWrite(HWND hWnd, bool setMode, int mode, bool setTop, int top)
{
	if (!hWnd) return;
	WCHAR cls[48] = {};
	VEduClassNameOf(hWnd, cls, _countof(cls));
	const ULONGLONG now = GetTickCount64();

	AcquireSRWLockExclusive(&g_eduStateLock);
	for (int pass = 0; pass < 2; ++pass) {
		if (pass == 1 && !cls[0]) break;
		int slot = -1;
		bool isNew = false;
		int oldest = 0;
		for (int i = 0; i < _countof(g_eduStates); ++i) {
			const VEduWinState& s = g_eduStates[i];
			bool hit = false;
			if (pass == 0) hit = (s.hwnd == hWnd);
			else hit = (!s.hwnd && s.cls[0] && cls[0] && wcscmp(s.cls, cls) == 0);
			if (hit) { slot = i; break; }
			if (!s.hwnd && !s.cls[0]) {
				if (slot < 0) { slot = i; isNew = true; }
			} else if (s.tick < g_eduStates[oldest].tick) {
				oldest = i;
			}
		}
		if (slot < 0) { slot = oldest; isNew = true; }
		VEduWinState& s = g_eduStates[slot];
		// 淘汰出来的槽可能还带着上个窗口的档位：不清零的话，新窗口会继承
		// 一个它没点过的「全屏」。
		if (isNew) SecureZeroMemory(&s, sizeof(s));
		s.hwnd = (pass == 0) ? hWnd : NULL;
		if (cls[0]) wcscpy_s(s.cls, cls);
		if (setMode) s.mode = mode;
		if (setTop) s.top = top;
		s.tick = now;
	}
	ReleaseSRWLockExclusive(&g_eduStateLock);
}

static int VEduModeOf(HWND hWnd)
{
	int mode = kEduModeWindowed;
	VEduStateFind(hWnd, &mode, nullptr);
	return mode;
}

static int VEduTopModeOf(HWND hWnd)
{
	int top = kEduTopDefault;
	VEduStateFind(hWnd, nullptr, &top);
	return top;
}

static void VEduSetMode(HWND hWnd, int mode)
{
	if (!hWnd) return;
	VEduStateWrite(hWnd, true, mode, false, kEduTopDefault);
	WCHAR cls[48] = {};
	VEduClassNameOf(hWnd, cls, _countof(cls));
	VDebugLog(L"mode set hwnd=%p class=%s -> %s", hWnd, cls[0] ? cls : L"-",
		mode == kEduModeFull ? L"full" : L"windowed");
}

static void VEduSetTopMode(HWND hWnd, int top)
{
	VEduStateWrite(hWnd, false, kEduModeWindowed, true, top);
	VDebugLog(L"topmode set hwnd=%p -> %d", hWnd, top);
}

// 记录说全屏就是全屏。所有窗口操作入口共用这一句，不再各自判断。
// 这里原有一版按 10 分钟 TTL 的「答案」判，过期就忘 —— 用户点一次全屏，
// 十分钟后同样的窗口又自己缩回去，看起来就是「点了没用」。
static bool VEduFullScreenAllowed(HWND hWnd)
{
	return VEduModeOf(hWnd) == kEduModeFull;
}

// 返回值：true = 放行全屏，false = 改成窗口。
static bool VEduAskFullScreen(HWND hWnd, int cx, int cy)
{
	// 记录里已经有这一档就直接照办，不再问第二遍。
	int mode = kEduModeWindowed;
	if (VEduStateFind(hWnd, &mode, nullptr)) return mode == kEduModeFull;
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
		L"答过就记住（这个窗口和它的同类窗口），以后不再问；\n"
		L"要改回来，在窗口上右键，菜单里有「全屏」。",
		title[0] ? title : (cls[0] ? cls : L"电子教室"), cx, cy, windowedPercent);

	HANDLE timeout = CreateThread(NULL, 0, VEduAskTimeoutThread, NULL, 0, NULL);
	if (timeout) CloseHandle(timeout);

	// 框开着的时候宿主整条 UI 线程停在这里。日志里必须看得到「开了多久」，
	// 否则「掉线是不是框挡出来的」永远只能靠时间戳猜。
	VDebugLog(L"ask begin hwnd=%p class=%s %dx%d", hWnd, cls[0] ? cls : L"-", cx, cy);

	// 框要压在置顶窗口上面：MB_TOPMOST 之外再给个前台，宿主的广播层抢不走。
	const int answer = MessageBoxW(hWnd, text, kEduAskTitle,
		MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND | MB_DEFBUTTON1);
	InterlockedExchange(&g_eduAsking, 0);

	const bool allow = (answer == IDYES);
	VEduSetMode(hWnd, allow ? kEduModeFull : kEduModeWindowed);
	VDebugLog(L"windowed ask hwnd=%p class=%s title=%s %dx%d -> %s",
		hWnd, cls[0] ? cls : L"-", title[0] ? title : L"-", cx, cy,
		allow ? L"allow" : L"windowed");
	// 也送一份到主日志：「到底问没问、答的是什么」是用户反馈里最先要确认的事，
	// 钩子自己的 debug 日志在宿主目录里，用户不一定会翻。
	VNotifyFullScreenAsk(cls, allow, cx, cy);
	return allow;
}

// 全屏请求的最终裁决：要不要改写成窗口。askFullScreen 打开时先问一句。
//
// willShow：这一次请求会让窗口露脸（ShowWindow，或者 SetWindowPos 带
// SWP_SHOWWINDOW）。电子教室的习惯是先把窗口藏起来、按整屏摆好尺寸，最后才
// ShowWindow —— 摆尺寸那一步问不了：框弹出来的时候屏幕上什么都还没有，用户
// 根本不知道在问哪块画面，而且宿主这时多半还在初始化渲染。这一步只放行，
// 等窗口真要出现时再问（hkShowWindow 里那条路）。
static bool VEduShouldWindow(HWND hWnd, int cx, int cy, bool willShow = false)
{
	if (!loaded || !forceWindowed || !hWnd) return false;
	// 唯一裁决点：记录说全屏就是全屏，一个字的判断都不做。
	// 窗口化、置顶、菜单、巡查全都问这一句，别处不再各判一遍 —— 以前每个入口
	// 都自己攒一套条件，改一处忘一处，同样的窗口在不同入口拿到不同结论。
	if (VEduModeOf(hWnd) == kEduModeFull) return false;
	// 子窗口不是「窗口」。广播画面那层滚动框本身就是个子窗口，尺寸和整屏一样大，
	// 早先被当成全屏窗口改小过一回：既没有标题栏也没法拖，还把父窗口的客户区
	// 挖掉一块。只处理顶层窗口。
	if (GetWindowLongW(hWnd, GWL_STYLE) & WS_CHILD) return false;
	// 别人的窗口不归我们管，也不该为它弹询问框。
	if (!VEduIsOwnWindow(hWnd)) return false;
	// 训练器自己在宿主进程里建的窗口（背景板、标题条）跟宿主同一个 pid，
	// 上面那条认不出来。那块 1718x918 的壁纸垫片就是被当成广播窗口问过一次
	// 「请求铺满整个屏幕」，答完还被改小，四周重新露出黑边。
	if (VEduIsTrainerWindow(hWnd)) return false;
	if (!VEduCoversMonitor(hWnd, cx, cy)) return false;
	// 窗口还藏着、这一次也不打算显示。
	//
	// 这条原来一律放行，理由是「摆尺寸那一步不好问」。可那个理由只对询问模式成立，
	// 而询问默认是关的 —— 放行的结果是宿主窗口**真的变成了整屏尺寸**（只是还没
	// 露脸）。电子教室的键鼠封锁多半就挂在「广播窗口铺满整屏」这个状态上：它按
	// 整屏摆好、把键鼠锁上，我们才在 show 之前把它缩成 70%。窗口是窗口化了，锁
	// 已经压上了 —— 用户看到的正是「画面是小窗，键盘还是死的」。
	//
	// 只对**广播窗口**这么干，看标题（广播/演示/共享）。黑屏、遮罩那类窗口本来就
	// 得铺满整屏，把它改小等于把锁屏改成一块小白板；别人的普通窗口也不该在没露脸
	// 的时候被我们动尺寸。认不出标题的照旧放行，show 那一步还有补刀。
	// 极域那条老路就是这么绕开的：请求在执行前就被改写（早期版本直接吞掉不执行），
	// 窗口从头到尾没到过整屏，它那套全屏封锁根本没机会跑。
	if (!IsWindowVisible(hWnd) && !willShow) {
		if (askFullScreen) return false;
		return VIsWindowGb(hWnd);
	}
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
	if (cx >= mw - 2 && cy >= mh - 2) return true;
	// 多屏还有另一种「整屏」：Veyon 的 LockWidget 用 QScreen::virtualSize() 定尺寸，
	// 那是**所有屏幕拼起来的联合矩形**，比任何单块显示器都大，上面那条永远不成立。
	// （WindowsInputDeviceFunctions / LockWidget.cpp 里 setFixedSize(leftMostScreen
	// ->virtualSize())。）单屏时联合矩形就等于屏幕，多判一次也不会多命中什么。
	// 只在「确实有第二块屏」时才按虚拟桌面判，免得缩放不一致的单屏被误判。
	const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
	if (vw > mw + 2 && vh > mh + 2)
		return cx >= vw - 2 && cy >= vh - 2;
	return false;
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

	// 宽高比跟着广播画面走。按工作区百分比直接摆出来的窗口一般不是画面的比例，
	// 缩放贴图铺进去会把鹰拉扁 —— 这里以宽度为准重算高度（扣掉标题条那一截）。
	int sw = 0, sh = 0;
	if (!VEduSourceAspect(hWnd, sw, sh) && !VEduMeasureSource(hWnd, sw, sh)) {
		// 两样都拿不到（画面还没出来）：按工作区比例摆，这是此刻离真相最近的
		// 东西。绝不能退回窗口矩形 —— 它含边框，而且这会儿它可能还是宿主给的
		// 中间态，按它算出来就是个不方不长的错误比例，也就是「一上来是正方形」
		// 那个现象的来源。
		sw = ww;
		sh = wh;
	}
	if (sw > 0 && sh > 0) {
		// nativeFrame 下标题栏和边框是系统画的，占的高度跟自绘那条不一样。
		const int barH = nativeFrame
			? (GetSystemMetrics(SM_CYCAPTION) + 2 * GetSystemMetrics(SM_CYSIZEFRAME)
			   + 2 * GetSystemMetrics(SM_CXPADDEDBORDER))
			: VEduCaptionHeight(hWnd);
		const int availH = (nh > barH + 64) ? nh - barH : 64;
		int fitW = nw;
		int fitH = MulDiv(fitW, sh, sw);
		if (fitH > availH) {
			fitH = availH;
			fitW = MulDiv(fitH, sw, sh);
		}
		if (fitW < 400) {
			fitW = 400;
			fitH = MulDiv(fitW, sh, sw);
		}
		if (fitW <= ww && fitH + barH <= wh) {
			nw = fitW;
			nh = fitH + barH;
		}
	}

	// 到这里 nw/nh 是「客户区」要多大。nativeFrame 下窗口有系统边框和标题栏，
	// SetWindowPos 收的是整窗尺寸，得把那圈补上，否则画面比预期小一圈。
	if (nativeFrame) {
		RECT rc = { 0, 0, nw, nh };
		const LONG st = WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
		if (AdjustWindowRectEx(&rc, st, FALSE, WS_EX_APPWINDOW)) {
			nw = static_cast<int>(rc.right - rc.left);
			nh = static_cast<int>(rc.bottom - rc.top);
		}
	}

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
// 「这层子类已经装过」的标记。挂在窗口属性上，比再调一次 SetWindowSubclass 便宜。
static const WCHAR kEduDragPropName[] = L"DzjsTrainerDragProxy";

static HWND  g_dragHwnd = NULL;
static POINT g_dragCursor = {};   // 按下时的屏幕坐标
static RECT  g_dragRect = {};     // 按下时的窗口矩形

// 拖边框时把窗口宽高钉在源画面上。广播画面是按客户区拉伸渲染的，窗口一扁或
// 一长，画面就跟着变形 —— 用户看到的是「拖两下鹰的脸变宽了」。宽度为主，高度
// 跟着算，被拖的那条边保持不动。
static bool VEduConstrainAspect(HWND hWnd, UINT edge, RECT* r)
{
	int sw = 0, sh = 0;
	if (!r || !VEduSourceAspect(hWnd, sw, sh)) return false;
	// 标题条占掉的那一截不算进画面：锁的是客户区的比例，不是窗口外框的比例。
	const int barH = VEduCaptionOf(hWnd) ? VEduCaptionHeight(hWnd) : 0;
	const int w = r->right - r->left;
	const int h = r->bottom - r->top;
	if (w <= 0 || h <= barH + 32) return false;
	switch (edge) {
	case WMSZ_TOP:
	case WMSZ_BOTTOM:
		r->right = r->left + MulDiv(h - barH, sw, sh);
		break;
	case WMSZ_LEFT:
	case WMSZ_RIGHT:
		r->bottom = r->top + MulDiv(w, sh, sw) + barH;
		break;
	case WMSZ_TOPLEFT:
	case WMSZ_TOPRIGHT:
		r->top = r->bottom - MulDiv(w, sh, sw) - barH;
		break;
	case WMSZ_BOTTOMLEFT:
	case WMSZ_BOTTOMRIGHT:
		r->bottom = r->top + MulDiv(w, sh, sw) + barH;
		break;
	default:
		return false;
	}

	// 拉到头也不许超过工作区。窗口一旦涨到整块监视器那么大，钩子里那条
	// 「尺寸覆盖监视器 = 宿主的保活撑回」的判据就分不出这是用户拉的还是宿主
	// 干的，会把它当宿主顶回上一格 —— 用户看到的是「拉到某个尺寸，窗口自己
	// 跳回小一号」。上限压在工作区之后，这个判据只会被宿主触发。
	MONITORINFO mi = { sizeof(mi) };
	HMONITOR mon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
	if (mon && GetMonitorInfoW(mon, &mi)) {
		const int workW = static_cast<int>(mi.rcWork.right - mi.rcWork.left);
		const int workH = static_cast<int>(mi.rcWork.bottom - mi.rcWork.top);
		// 按同一比例算出来的「工作区装得下」的最大窗口：先看高度够不够，
		// 高度先到顶就按高度反推宽度，反过来也一样。
		int maxW = workW;
		int maxH = MulDiv(workW, sh, sw) + barH;
		if (maxH > workH) {
			maxH = workH;
			maxW = MulDiv(workH - barH, sw, sh);
		}
		if (maxW < 400) maxW = 400;
		if (maxH < 300) maxH = 300;
		const int cw = r->right - r->left;
		const int ch = r->bottom - r->top;
		if (cw > maxW || ch > maxH) {
			const int scaleW = MulDiv(maxW, 1000, cw);
			const int scaleH = MulDiv(maxH, 1000, ch);
			const int scale = (scaleW < scaleH) ? scaleW : scaleH;
			const int nw = MulDiv(cw, scale, 1000);
			const int nh = MulDiv(ch, scale, 1000);
			// 被拖的那条边不动，从对面那条边收回来。
			switch (edge) {
			case WMSZ_LEFT:
			case WMSZ_TOPLEFT:
			case WMSZ_BOTTOMLEFT:
				r->left = r->right - nw;
				break;
			default:
				r->right = r->left + nw;
				break;
			}
			switch (edge) {
			case WMSZ_TOP:
			case WMSZ_TOPLEFT:
			case WMSZ_TOPRIGHT:
				r->top = r->bottom - nh;
				break;
			default:
				r->bottom = r->top + nh;
				break;
			}
		}
	}
	return true;
}

// ===== 边框：让子窗口把边上那一圈交回来 ======================================
// 窗口化之后没有非客户区（WM_NCCALCSIZE 返回 0），可拖的边框全靠父窗口的
// WM_NCHITTEST 现算。问题是客户区已经被两个子窗口占满：标题条 0..barH 铺满整宽，
// 渲染层从 barH 一直铺到右下角。鼠标落在这些地方，消息进的是子窗口，父窗口的
// 命中测试**一次都跑不到** —— 边框看得见，摸不着。
//
// 所以两个子窗口各让出一圈：命中点落在父窗口边上时返回 HTTRANSPARENT，让系统
// 回头去问父窗口；按下那一下再直接转成父窗口的非客户区按键，两条路哪条通都能拖。

// 系统给的 4px 在还在动的画面上点不准，最小 8px。
static int VEduResizeMargin()
{
	int m = GetSystemMetrics(SM_CXSIZEFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
	return m < 8 ? 8 : m;
}

// 屏幕坐标落在窗口的哪条边上；不在边上返回 0。
static int VEduEdgeHitTest(HWND parent, LPARAM screenPt)
{
	if (!parent) return 0;
	RECT rc = {};
	if (!GetWindowRect(parent, &rc)) return 0;
	const int m = VEduResizeMargin();
	const int px = static_cast<short>(LOWORD(screenPt));
	const int py = static_cast<short>(HIWORD(screenPt));
	const bool left = px < rc.left + m;
	const bool right = px >= rc.right - m;
	const bool top = py < rc.top + m;
	const bool bottom = py >= rc.bottom - m;
	if (top && left) return HTTOPLEFT;
	if (top && right) return HTTOPRIGHT;
	if (bottom && left) return HTBOTTOMLEFT;
	if (bottom && right) return HTBOTTOMRIGHT;
	if (left) return HTLEFT;
	if (right) return HTRIGHT;
	if (top) return HTTOP;
	if (bottom) return HTBOTTOM;
	return 0;
}

// 这一点是不是该归父窗口管。lParam 按 WM_NCHITTEST 的约定给屏幕坐标。
static bool VEduEdgeBelongsToParent(HWND child, LPARAM screenPt)
{
	// 只对窗口四周那一圈让路，画面中部的点击照常留在渲染层。
	// 让路之后父窗口的命中测试要再跑一遍，所以判得越早越省。
	if (!forceWindowed || !edgeResizeKid || !child) return false;
	HWND parent = GetParent(child);
	if (!parent || !VEduIsTracked(parent)) return false;
	if (!VEduEdgeHitTest(parent, screenPt)) return false;
	static volatile LONG s_log = 0;
	if (InterlockedIncrement(&s_log) <= 12) {
		WCHAR cls[48] = {};
		GetClassNameW(child, cls, _countof(cls));
		VDebugLog(L"edge to parent child=%p class=%s parent=%p", child, cls[0] ? cls : L"-", parent);
	}
	return true;
}

// 把子窗口上的一次左键按下转成父窗口的非客户区按键（客户区坐标入参）。
// 返回 true 表示已经转走，调用方直接返回 0。
static bool VEduForwardNcButton(HWND child, LPARAM clientPt)
{
	if (!forceWindowed || !child) return false;
	HWND parent = GetParent(child);
	if (!parent || !VEduIsTracked(parent)) return false;
	POINT pt = { static_cast<short>(LOWORD(clientPt)), static_cast<short>(HIWORD(clientPt)) };
	ClientToScreen(child, &pt);
	const LPARAM sp = MAKELPARAM(pt.x, pt.y);
	const int code = VEduEdgeHitTest(parent, sp);
	if (!code) return false;
	static volatile LONG s_fwd = 0;
	if (InterlockedIncrement(&s_fwd) <= 8)
		VDebugLog(L"edge drag child=%p parent=%p code=%d at %d,%d", child, parent, code, pt.x, pt.y);
	// 这一下按下的时候鼠标是被 child 隐式抓着的。不先放开，owner 的缩放循环
	// 拿不到捕获，走两步就断。
	ReleaseCapture();
	// 投递而不是 SendMessage：SendMessage 会一直阻塞到宿主的整个缩放循环结束，
	// 而标题条窗口就住在本线程上 —— 拖边框全程它收不到 WM_PAINT，标题条停在
	// 旧尺寸/旧位置上，松手才跳一下。投过去这一边立刻回去泵消息，缩放期间
	// 照样重画。
	if (!PostMessageW(parent, WM_NCLBUTTONDOWN, code, sp)) {
		SendMessageW(parent, WM_NCLBUTTONDOWN, code, sp);
	}
	return true;
}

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

// ===== 自绘标题条 ============================================================
// 为什么不用系统标题栏：广播画面不是画在客户区里的。宿主拿**整个窗口矩形**当
// 画布（无边框窗口的常规写法），补上 WS_CAPTION 之后客户区下移了一个标题栏，
// 同一幅桌面就被画了两遍 —— 上面一份留在非客户区，下面一份在客户区，错开三十
// 来像素，看起来就像两个窗口叠在一起；右上角没画到的地方还会露出一块黑。
//
// 所以非客户区一律不要（WM_NCCALCSIZE 把整个窗口当客户区），标题条改成客户区
// 顶部的子窗口：底色、标题、最小化/全屏/关闭都自己画，拖动也在它上面。渲染子
// 窗口从标题条下面开始摆，画面不会少一块。
static const WCHAR kEduCaptionClass[] = L"DzjsTrainerEduCaption";

struct VEduCaptionState {
	HWND  hot;          // 当前悬停的标题条
	int   hotBtn;       // 0 最小化 / 1 全屏 / 2 关闭 / -1 无
	HWND  pressed;
	int   pressBtn;
	bool  dragging;
	HWND  dragParent;
	POINT dragCursor;
	RECT  dragRect;
	HFONT font;
	int   fontDpi;
};

static VEduCaptionState g_eduCap = { NULL, -1, NULL, -1, false, NULL, { 0, 0 }, { 0, 0, 0, 0 }, NULL, 0 };

static int VEduDpiOf(HWND hWnd)
{
	typedef UINT (WINAPI* fnGetDpiForWindow)(HWND);
	static fnGetDpiForWindow pGetDpi = NULL;
	static bool resolved = false;
	if (!resolved) {
		HMODULE u = GetModuleHandleW(L"user32.dll");
		if (u) pGetDpi = (fnGetDpiForWindow)GetProcAddress(u, "GetDpiForWindow");
		resolved = true;
	}
	if (pGetDpi && hWnd) {
		const UINT dpi = pGetDpi(hWnd);
		if (dpi >= 72 && dpi <= 480) return static_cast<int>(dpi);
	}
	int dpi = 96;
	HDC dc = GetDC(NULL);
	if (dc) {
		dpi = GetDeviceCaps(dc, LOGPIXELSY);
		ReleaseDC(NULL, dc);
	}
	if (dpi < 72 || dpi > 480) dpi = 96;
	return dpi;
}

static int VEduCaptionHeight(HWND hWnd)
{
	int h = MulDiv(30, VEduDpiOf(hWnd), 96);
	if (h < 24) h = 24;
	if (h > 64) h = 64;
	return h;
}

// 边框命中码对应的系统缩放光标。返回的句柄是系统共享资源，不用释放。
static HCURSOR VEduCursorForEdge(int code)
{
	switch (code) {
	case HTLEFT:
	case HTRIGHT:       return LoadCursorW(NULL, IDC_SIZEWE);
	case HTTOP:
	case HTBOTTOM:      return LoadCursorW(NULL, IDC_SIZENS);
	case HTTOPLEFT:
	case HTBOTTOMRIGHT: return LoadCursorW(NULL, IDC_SIZENWSE);
	case HTTOPRIGHT:
	case HTBOTTOMLEFT:  return LoadCursorW(NULL, IDC_SIZENESW);
	default:            return NULL;
	}
}

// 鼠标压在某个被窗口化窗口的边圈上时给出缩放光标。宿主把光标设成 NULL/箭头时，
// 由 GuardInput 换成这个 —— 各家的自绘 WM_SETCURSOR 都会把光标写回箭头，光靠
// WM_SETCURSOR 拦不住。
HCURSOR VWindowedEdgeCursorAt(const POINT* screenPt)
{
	if (!forceWindowed) return NULL;
	POINT pt = {};
	if (screenPt) pt = *screenPt;
	else if (!GetCursorPos(&pt)) return NULL;
	HWND w = WindowFromPoint(pt);
	if (!w) return NULL;
	HWND root = GetAncestor(w, GA_ROOT);
	if (!root) return NULL;
	HWND target = NULL;
	if (VEduIsTracked(root)) {
		target = root;
	}
	else {
		// 标题条是我们建的 owned 窗口，压在宿主的顶边和两个上角上：按它 owner 的边算。
		WCHAR cls[48] = {};
		GetClassNameW(root, cls, _countof(cls));
		if (wcscmp(cls, kEduCaptionClass) == 0) {
			HWND owner = GetWindow(root, GW_OWNER);
			if (owner && VEduIsTracked(owner)) target = owner;
		}
	}
	if (!target) return NULL;
	if (!IsWindowVisible(target) || IsIconic(target)) return NULL;
	if (VEduFullScreenAllowed(target)) return NULL;
	return VEduCursorForEdge(VEduEdgeHitTest(target, MAKELPARAM(pt.x, pt.y)));
}

// 窗口是不是处在最小化态。标准最小化看 IsIconic / WS_MINIMIZE；有的宿主（Go/Gio
// 这类）最小化只是把自己搬到 -32000,-32000 缩成 160x28，样式位不一定跟着变 ——
// 只认 IsIconic 的话，它会被当成「宿主又乱挪窗口」被钉位拽回来。
static bool VEduWindowIsMinimized(HWND hWnd)
{
	if (!hWnd || !IsWindow(hWnd)) return false;
	if (IsIconic(hWnd)) return true;
	if (GetWindowLongW(hWnd, GWL_STYLE) & WS_MINIMIZE) return true;
	RECT rc = {};
	if (GetWindowRect(hWnd, &rc) && rc.left <= -30000 && rc.top <= -30000) return true;
	return false;
}

// 这一次 WINDOWPOS 是不是最小化那一下（系统把窗口搬到 -32000,-32000、缩成
// SM_CXMINIMIZED×SM_CYMINIMIZED）。多屏的负坐标不会到 -30000，不会误伤。
static bool VEduPosIsMinimize(HWND hWnd, const WINDOWPOS* wp)
{
	if (hWnd && (GetWindowLongW(hWnd, GWL_STYLE) & WS_MINIMIZE)) return true;
	if (wp && (wp->flags & SWP_NOMOVE) == 0 && wp->x <= -30000 && wp->y <= -30000) return true;
	return false;
}

// 标题条占掉的那一截，记在窗口属性上，由 WM_NCCALCSIZE 把客户区让出去。
//
// 这是唯一一个「不用去挪宿主控件」的做法：客户区原点下移 barH 之后，宿主按
// 客户区坐标摆在 y=0 的东西（渲染层、广播工具栏、按钮）在屏幕上一律跟着下移
// 一个 barH —— 就跟运行时给对话框加一条菜单栏，里面的控件会整体让位一样。
// 不用 SetWindowPos、不用和宿主的布局定时器抢位，也不压它们的宽度。
//
// 走窗口属性而不是跟踪表那把锁：NCCALCSIZE 每摆一次窗口都会来问，钩子栈上为
// 这点数据去等锁，撞上巡查线程就是一次没必要的停顿。
static const WCHAR kEduBarHProp[] = L"DzjsTrainerEduBarH";

static int VEduBarHOf(HWND hWnd)
{
	if (!hWnd) return 0;
	return static_cast<int>(reinterpret_cast<INT_PTR>(GetPropW(hWnd, kEduBarHProp)));
}

// 改属性，并让系统按新值重算一次非客户区。值没变就什么都不做 —— 宿主摆尺寸的
// 频率很高，每条都发一次 SWP_FRAMECHANGED 等于每帧重算一遍非客户区。
static void VEduSyncCaptionInset(HWND parent, int barH)
{
	if (!parent || !IsWindow(parent)) return;
	if (barH < 0) barH = 0;
	const int old = VEduBarHOf(parent);
	if (old == barH) return;
	SetPropW(parent, kEduBarHProp, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(barH)));
	if (!raSetWindowPos) return;
	const bool permit = g_eduPermitMove;
	g_eduPermitMove = true;
	raSetWindowPos(parent, NULL, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	g_eduPermitMove = permit;
	static volatile LONG s_insetLog = 0;
	if (InterlockedIncrement(&s_insetLog) <= 16)
		VDebugLog(L"caption inset parent=%p bar=%d->%d", parent, old, barH);
}
static HFONT VEduCaptionFont(HWND hWnd, int dpi)
{
	if (g_eduCap.font && g_eduCap.fontDpi == dpi) return g_eduCap.font;
	if (g_eduCap.font) {
		DeleteObject(g_eduCap.font);
		g_eduCap.font = NULL;
		g_eduCap.fontDpi = 0;
	}
	LOGFONTW lf = {};
	NONCLIENTMETRICSW ncm = { sizeof(ncm) };
	if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
		lf = ncm.lfCaptionFont;
	else
		wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
	// 字体高度按窗口实际 DPI 重算：SPI 给的是主屏那一档，副屏缩放不同会偏大偏小。
	lf.lfHeight = -MulDiv(9, dpi, 72);
	lf.lfWeight = FW_NORMAL;
	lf.lfQuality = CLEARTYPE_QUALITY;
	g_eduCap.font = CreateFontIndirectW(&lf);
	g_eduCap.fontDpi = dpi;
	return g_eduCap.font;
}

// 三个按钮从右往左排：关闭、全屏、最小化。宽度按 DPI 缩放，窗口窄时等比收。
struct VEduCapButtons { RECT min, max, close; };

// 参数一律按值收：绘制路径上不要再出现「指向某个矩形」的指针。
// 崩溃报告里 VEduCaptionGlyph+0x12 那条指令读的就是这个引用，寄存器是 0：
// 一个空指针就把整个宿主进程带走了。按值传最坏只是画歪，不会解引用任何地址。
static void VEduCaptionButtons(HWND bar, RECT rc, VEduCapButtons& b)
{
	const int w = static_cast<int>(rc.right - rc.left);
	const int h = static_cast<int>(rc.bottom - rc.top);
	// 客户区拿不到尺寸时给三个空矩形。下面按 w/h 算按钮宽度，负值会把
	// close/max/min 算成互相翻过来的矩形，点上去命中哪一颗全看运气。
	if (w <= 0 || h <= 0) {
		b = {};
		return;
	}
	int bw = MulDiv(46, VEduDpiOf(bar), 96);
	if (bw < 34) bw = 34;
	if (bw * 3 > w / 2) bw = w / 6;
	if (bw < 8) bw = 8;
	b.close = { w - bw, 0, w, h };
	b.max = { w - bw * 2, 0, w - bw, h };
	b.min = { w - bw * 3, 0, w - bw * 2, h };
}

static int VEduCaptionHit(HWND bar, POINT pt)
{
	RECT rc = {};
	if (!GetClientRect(bar, &rc)) return -1;
	VEduCapButtons b = {};
	VEduCaptionButtons(bar, rc, b);
	if (PtInRect(&b.close, pt)) return 2;
	if (PtInRect(&b.max, pt)) return 1;
	if (PtInRect(&b.min, pt)) return 0;
	return -1;
}

static void VEduCaptionGlyph(HDC dc, RECT r, int kind, COLORREF color, int dpi, bool full)
{
	const int cx = (r.left + r.right) / 2;
	const int cy = (r.top + r.bottom) / 2;
	int s = MulDiv(5, dpi, 96);
	if (s < 4) s = 4;
	HPEN pen = CreatePen(PS_SOLID, (dpi >= 144 ? 2 : 1), color);
	if (!pen) return;
	HGDIOBJ oldPen = SelectObject(dc, pen);
	HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
	if (kind == 0) {
		MoveToEx(dc, cx - s, cy + s / 2, NULL);
		LineTo(dc, cx + s + 1, cy + s / 2);
	}
	else if (kind == 1) {
		if (full) {
			// 全屏状态下画「还原」：两个同尺寸小方框错开叠放，前框在左下、画完整，
			// 后框只露上边和右边 —— 它左下的两条边被前框压着，画出来会叠成一条粗线。
			// 原来两个框一大一小、前框还缺下边左段，看着像一个框套着半个框。
			MoveToEx(dc, cx - s + 2, cy - s, NULL);
			LineTo(dc, cx + s + 1, cy - s);
			LineTo(dc, cx + s + 1, cy + s - 2);
			Rectangle(dc, cx - s, cy - s + 2, cx + s - 1, cy + s + 1);
		}
		else {
			Rectangle(dc, cx - s, cy - s, cx + s + 1, cy + s + 1);
		}
	}
	else {
		// 两条对角线要盖住同一段区间，叉才是对称的。GDI 的 LineTo 不含终点像素，
		// 所以「倒着画」的那条（从左下往右上收）得补到 cx-s-1 才对得上：
		// 原来两条都写 +1，一条覆盖 [cx-s, cx+s]，另一条只到 [cx-s+2, cx+s]，
		// 左下一个角短两像素，看着就是叉画歪了。
		MoveToEx(dc, cx - s, cy - s, NULL);
		LineTo(dc, cx + s + 1, cy + s + 1);
		MoveToEx(dc, cx + s, cy - s, NULL);
		LineTo(dc, cx - s - 1, cy + s + 1);
	}
	SelectObject(dc, oldBrush);
	SelectObject(dc, oldPen);
	DeleteObject(pen);
}

// 标题条的全部绘制。拎成单独一个函数是为了给它套异常兜底：这条路径上全是
// GDI 调用，画坏一帧最多是少一条标题栏，不该让宿主进程跟着结束。
static void VEduCaptionPaint(HWND hWnd, HDC dc)
{
	RECT rc = {};
	GetClientRect(hWnd, &rc);
	const int dpi = VEduDpiOf(hWnd);
	HBRUSH bg = CreateSolidBrush(RGB(0xF5, 0xF5, 0xF5));
	if (bg) { FillRect(dc, &rc, bg); DeleteObject(bg); }
	RECT line = { 0, rc.bottom - 1, rc.right, rc.bottom };
	HBRUSH lb = CreateSolidBrush(RGB(0xDE, 0xDE, 0xDE));
	if (lb) { FillRect(dc, &line, lb); DeleteObject(lb); }

	VEduCapButtons b = {};
	VEduCaptionButtons(hWnd, rc, b);
	const bool hotHere = (g_eduCap.hot == hWnd);

	HWND parent = GetParent(hWnd);
	RECT wr = {};
	bool full = false;
	if (parent && GetWindowRect(parent, &wr)) {
		const int ww = static_cast<int>(wr.right - wr.left);
		const int wh = static_cast<int>(wr.bottom - wr.top);
		full = VEduCoversMonitor(parent, ww, wh);
	}

	// 每颗按钮的矩形当场取一份到本地 br，后面只用它。以前这里是一个
	// 「RECT 指针数组」，三格指向 b 的三个成员；崩溃现场有一格是 0，
	// 解引用就没了整个进程。现在没有指针可空。
	for (int i = 0; i < 3; ++i) {
		RECT br = i == 0 ? b.min : (i == 1 ? b.max : b.close);
		const bool hot = hotHere && g_eduCap.hotBtn == i;
		if (hot) {
			HBRUSH hb = CreateSolidBrush(i == 2 ? RGB(0xE8, 0x11, 0x23) : RGB(0xE5, 0xE5, 0xE5));
			if (hb) { FillRect(dc, &br, hb); DeleteObject(hb); }
		}
		COLORREF c = RGB(0x2B, 0x2B, 0x2B);
		if (i == 2 && hot) c = RGB(0xFF, 0xFF, 0xFF);
		VEduCaptionGlyph(dc, br, i, c, dpi, full);
	}

	WCHAR title[128] = {};
	if (parent) VWindowTitle(parent, title, _countof(title));
	RECT tr = rc;
	tr.left += MulDiv(12, dpi, 96);
	tr.right = b.min.left - MulDiv(8, dpi, 96);
	if (tr.right > tr.left) {
		HFONT f = VEduCaptionFont(hWnd, dpi);
		HGDIOBJ oldFont = f ? SelectObject(dc, f) : NULL;
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, RGB(0x1F, 0x1F, 0x1F));
		DrawTextW(dc, title, -1, &tr,
			DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
		if (oldFont) SelectObject(dc, oldFont);
	}
}

static LRESULT CALLBACK VEduCaptionProcBody(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg) {
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT: {
		PAINTSTRUCT ps = {};
		HDC dc = BeginPaint(hWnd, &ps);
		if (!dc) break;
		// EndPaint 留在兜底外面：真在绘制里出事，窗口也得能出这个状态，
		// 否则它永远停在「正在绘制」，再也收不到下一次 WM_PAINT。
		__try {
			VEduCaptionPaint(hWnd, dc);
		}
		__except (VEduGuardCaught(L"caption-paint", GetExceptionInformation()),
			EXCEPTION_EXECUTE_HANDLER) {
			static volatile LONG s_faults = 0;
			if (InterlockedIncrement(&s_faults) == 32)
				VDebugLog(L"caption paint keeps faulting, drawing disabled");
		}
		EndPaint(hWnd, &ps);
		return 0;
	}
	// 点标题条不抢激活，免得广播窗口一闪一闪地掉焦点。
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;
	case WM_CLOSE:
		DestroyWindow(hWnd);
		return 0;
	case WM_MOUSELEAVE:
		if (g_eduCap.hot == hWnd) {
			g_eduCap.hot = NULL;
			g_eduCap.hotBtn = -1;
			InvalidateRect(hWnd, NULL, FALSE);
		}
		break;
	case WM_MOUSEMOVE: {
		POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
		if (g_eduCap.dragging && g_eduCap.dragParent) {
			if ((GetKeyState(VK_LBUTTON) & 0x8000) == 0) {
				g_eduCap.dragging = false;
				VEduCapDragHoldEnd();
				ReleaseCapture();
				break;
			}
		POINT cur = {};
		if (!GetCursorPos(&cur)) { cur.x = pt.x; cur.y = pt.y; ClientToScreen(hWnd, &cur); }
		const int dx = cur.x - g_eduCap.dragCursor.x;
		const int dy = cur.y - g_eduCap.dragCursor.y;
		if ((dx || dy) && raSetWindowPos) {
			const int nx = g_eduCap.dragRect.left + dx;
			const int ny = g_eduCap.dragRect.top + dy;
			// 先钉再挪：宿主在同一时刻把自己搬回屏幕中央的那一次会被这里挡掉。
			VEduSetPinnedPos(g_eduCap.dragParent, nx, ny);
			// 跨线程挪宿主用异步：同步 SetWindowPos 会等宿主窗口线程处理完才返回，
			// 宿主正在画一帧时这边就卡住，标题条也排在后面不动 —— 拖起来一顿一顿的。
			// 异步投过去，标题条同一拍跟上；松手时再做一次同步落位。
			UINT moveFlags = SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE;
			if (GetWindowThreadProcessId(g_eduCap.dragParent, NULL) != GetCurrentThreadId())
				moveFlags |= SWP_ASYNCWINDOWPOS;
			const bool permit = g_eduPermitMove;
			g_eduPermitMove = true;
			raSetWindowPos(g_eduCap.dragParent, NULL, nx, ny, 0, 0, moveFlags);
			g_eduPermitMove = permit;
			// 标题条是独立窗口，不会跟着 owner 走，拖的时候得自己跟上去。
			RECT rcFollow = g_eduCap.dragRect;
			OffsetRect(&rcFollow, dx, dy);
			VEduPlaceCaption(g_eduCap.dragParent, hWnd, rcFollow,
				VEduCaptionHeight(g_eduCap.dragParent), true);
		}
		return 0;
		}
		const int hit = VEduCaptionHit(hWnd, pt);
		if (g_eduCap.hot != hWnd || g_eduCap.hotBtn != hit) {
			g_eduCap.hot = hWnd;
			g_eduCap.hotBtn = hit;
			InvalidateRect(hWnd, NULL, FALSE);
		}
		TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hWnd, 0 };
		TrackMouseEvent(&tme);
		break;
	}
	case WM_LBUTTONDOWN: {
		// 先看是不是落在窗口边上：那一下归父窗口，交给它去起缩放循环。
		if (VEduForwardNcButton(hWnd, lParam)) return 0;
		POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
		const int hit = VEduCaptionHit(hWnd, pt);
		if (hit >= 0) {
			g_eduCap.pressed = hWnd;
			g_eduCap.pressBtn = hit;
			SetCapture(hWnd);
			return 0;
		}
		HWND parent = GetParent(hWnd);
		RECT rc = {};
		if (!parent || !GetWindowRect(parent, &rc)) break;
		g_eduCap.dragging = true;
		g_eduCap.dragParent = parent;
		g_eduCap.dragRect = rc;
		g_eduCap.dragCursor = pt;
		ClientToScreen(hWnd, &g_eduCap.dragCursor);
		// 从按下的这一刻起就钉住：宿主可能正好在这时候把窗口挪回中央，
		// 也可能刚把它撑回整屏 —— 后一种 VEduSetPinnedPos 会顺手把尺寸改回来。
		VEduSetPinnedPos(parent, rc.left, rc.top);
		// 拖动基准必须是窗口此刻真实的样子。上面那句可能刚把它从整屏缩回来，
		// 还用按下去之前量到的矩形算偏移，窗口会跟着鼠标飞到屏幕外面去。
		GetWindowRect(parent, &g_eduCap.dragRect);
		// 从这一刻起尺寸冻结。宿主那段保活只要有一条漏过去，窗口就会闪成整屏，
		// 拖动过程中反复闪就是从这里来的。
		g_eduCapDragHwnd = parent;
		g_eduCapDragRect = g_eduCap.dragRect;
		g_eduCapDragValid = true;
		VDebugLog(L"drag begin hwnd=%p rect=%d,%d %dx%d",
			parent, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
		SetCapture(hWnd);
		return 0;
	}
	case WM_LBUTTONUP: {
		if (g_eduCap.dragging) {
			HWND parent = g_eduCap.dragParent;
			// 拖动期间挪宿主用的是异步投递，松手时补一次同步落位：队列里可能还压着
			// 上一格的请求，最终位置必须按松手这一刻定死。
			if (parent && raSetWindowPos) {
				POINT cur = {};
				if (GetCursorPos(&cur)) {
					const int nx = g_eduCap.dragRect.left + (cur.x - g_eduCap.dragCursor.x);
					const int ny = g_eduCap.dragRect.top + (cur.y - g_eduCap.dragCursor.y);
					VEduSetPinnedPos(parent, nx, ny);
					const bool permit = g_eduPermitMove;
					g_eduPermitMove = true;
					raSetWindowPos(parent, NULL, nx, ny, 0, 0,
						SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
					g_eduPermitMove = permit;
				}
			}
			g_eduCap.dragging = false;
			g_eduCap.dragParent = NULL;
			VEduCapDragHoldEnd();
			ReleaseCapture();
			if (parent) {
				RECT rc = {};
				if (GetWindowRect(parent, &rc)) {
					VEduSetPinnedPos(parent, rc.left, rc.top);
					VEduPlaceCaption(parent, hWnd, rc, VEduCaptionHeight(parent), true);
					VDebugLog(L"drag end hwnd=%p rect=%d,%d %dx%d",
						parent, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
				}
			}
			return 0;
		}
		if (g_eduCap.pressed == hWnd) {
			POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
			const int hit = VEduCaptionHit(hWnd, pt);
			const int btn = g_eduCap.pressBtn;
			g_eduCap.pressed = NULL;
			g_eduCap.pressBtn = -1;
			ReleaseCapture();
			HWND parent = GetParent(hWnd);
			if (hit >= 0 && hit == btn && parent) {
				if (btn == 0) {
					if (faShowWindow) faShowWindow(parent, SW_MINIMIZE);
					else ShowWindow(parent, SW_MINIMIZE);
					return 0;
				}
				if (btn == 1) {
					VEduToggleFullScreen(parent);
					return 0;
				}
				VEduRequestClose(parent);
			}
			return 0;
		}
		break;
	}
	case WM_LBUTTONDBLCLK: {
		POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
		if (VEduCaptionHit(hWnd, pt) < 0) {
			HWND parent = GetParent(hWnd);
			if (parent) VEduToggleFullScreen(parent);
			return 0;
		}
		break;
	}
	case WM_RBUTTONUP: {
		POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
		ClientToScreen(hWnd, &pt);
		HWND parent = GetParent(hWnd);
		if (parent && VEduShowMenuAt(parent, pt)) return 0;
		break;
	}
	case WM_SETCURSOR: {
		// 落在广播窗口的边圈上就给缩放光标：这一条是 owner 的顶边和左右边，
		// 真正起缩放靠下面的 WM_LBUTTONDOWN 把按键转给 owner 的非客户区。
		POINT pt = {};
		if (GetCursorPos(&pt)) {
			HCURSOR cur = VEduCursorForEdge(
				VEduEdgeHitTest(GetParent(hWnd), MAKELPARAM(pt.x, pt.y)));
			if (cur) { SetCursor(cur); return TRUE; }
		}
		SetCursor(LoadCursorW(NULL, IDC_ARROW));
		return TRUE;
	}
	case WM_NCDESTROY:
		if (g_eduCap.hot == hWnd) { g_eduCap.hot = NULL; g_eduCap.hotBtn = -1; }
		if (g_eduCap.pressed == hWnd) { g_eduCap.pressed = NULL; g_eduCap.pressBtn = -1; }
		if (g_eduCap.dragging && g_eduCap.dragParent == GetParent(hWnd)) {
			g_eduCap.dragging = false;
			g_eduCap.dragParent = NULL;
			VEduCapDragHoldEnd();
		}
		break;
	}
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// 消息入口再做一层兜底。标题条是我们自己建的装饰窗口，一条消息处理不了就当它
// 没发生 —— 崩溃日志里三次 0xC0000005 全出在这个窗口过程里，而它当时是唯一
// 没有被兜住的入口（绘制和鼠标拖动都在里面）。
static LRESULT CALLBACK VEduCaptionProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	LRESULT out = 0;
	__try {
		out = VEduCaptionProcBody(hWnd, msg, wParam, lParam);
	}
	__except (VEduGuardCaught(L"caption-proc", GetExceptionInformation()),
		EXCEPTION_EXECUTE_HANDLER) {
		out = 0;
	}
	return out;
}

static HWND VEduCaptionOf(HWND parent)
{
	if (!parent) return NULL;
	HWND bar = NULL;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != parent) continue;
		bar = g_eduTracked[i].capBar;
		break;
	}
	ReleaseSRWLockShared(&g_eduWinLock);
	return (bar && IsWindow(bar)) ? bar : NULL;
}

// 绑定/解绑标题条。用原子交换而不是拿 g_eduWinLock：卸载路径是**持着共享锁**
// 遍历的，这里再要独占锁会自己把自己锁死（SRW 锁不可重入）。
static void VEduBindCaption(HWND parent, HWND bar)
{
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != parent) continue;
		InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&g_eduTracked[i].capBar), bar);
		break;
	}
}

// 把标题条摆到广播窗口的顶边上。它是 owner 的顶层窗口，位置就是窗口矩形的顶上
// 一条；从宿主线程调的时候用 SWP_ASYNCWINDOWPOS，别为了摆一条标题栏卡住宿主的绘制。
static void VEduPlaceCaption(HWND parent, HWND bar, const RECT& rcWin, int barH, bool show)
{
	if (!parent || !bar || !IsWindow(bar)) return;
	const int w = static_cast<int>(rcWin.right - rcWin.left);
	const int h = barH > 0 ? barH : 1;
	if (w <= 0) return;
	// 摆条之前先把「顶上让多高」写进窗口属性：客户区得先让开，条才有地方站，
	// 宿主的控件也才会跟着下移。收起时（全屏、或窗口被隐藏）清回 0，客户区
	// 还回整窗 —— 不然顶上会一直空着一条没人画。
	VEduSyncCaptionInset(parent, show ? h : 0);
	RECT now = {};
	const bool visible = IsWindowVisible(bar) != FALSE;
	if (!show && !visible) return;
	// 标题条进哪一段 z 序跟着 owner 走。宿主会把广播窗口设成 TOPMOST，而 TOPMOST
	// 窗口永远盖在普通窗口上面 —— 标题条正好落在窗口顶上那一条，两段一旦不同，
	// 看上去就是「拉一下边框，标题栏没了」。
	const bool ownerTop = (GetWindowLongW(parent, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
	const bool barTop = (GetWindowLongW(bar, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
	if (show && visible && ownerTop == barTop && GetWindowRect(bar, &now)
		&& now.left == rcWin.left && now.top == rcWin.top
		&& now.right - now.left == w && now.bottom - now.top == h) {
		// 几何和 z 序段都对，还要确认它没被压在下面：宿主每次把自己提到 topmost
		// 最前，同段里的标题条就被顶到画面底下 —— 用户看到的是「点一下窗口，
		// 标题栏没了」。几何没变就 return 的那一版，正是走到这里就再也不回来了。
		//
		// 只在广播窗口本身置顶时做这件事：不置顶的窗口被别人的窗口盖住是正常的，
		// 每 3 秒去抢一次最前会打断用户在别的程序里的操作。
		if (!ownerTop) return;
		POINT pt = { (now.left + now.right) / 2, (now.top + now.bottom) / 2 };
		HWND hit = WindowFromPoint(pt);
		if (hit == bar) return;
		// 3 秒节流：宿主一帧一个 SetWindowPos，不节流就是我们跟它互相顶，
		// 屏幕上会看到标题条闪。
		static DWORD s_lastRaise = 0;
		const DWORD tick = GetTickCount();
		if (s_lastRaise && tick - s_lastRaise < 3000) return;
		s_lastRaise = tick;
		static volatile LONG s_raiseLog = 0;
		if (InterlockedIncrement(&s_raiseLog) <= 12) {
			WCHAR hcls[48] = {};
			if (hit) VEduClassNameOf(hit, hcls, _countof(hcls));
			VDebugLog(L"caption raise parent=%p bar=%p hit=%p/%s",
				parent, bar, hit, hcls[0] ? hcls : L"-");
		}
		// HWND_TOPMOST 把它放到 topmost 段顶部（owner 之上）；SWP_NOOWNERZORDER
		// 是为了别把 owner 也一起挪动。
		SetWindowPos(bar, HWND_TOPMOST, rcWin.left, rcWin.top, w, h,
			SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		return;
	}
	// z 序段已经对上时只挪位置，不要再设一次 z 序。宿主线程调过来是异步排队的，
	// 拖动时一帧一条；每次都重排 topmost 段的话，标题条排到队尾、停在半路上，
	// 用户看到的就是「拖两下标题栏没了」。owned 窗口本来就恒在 owner 之上，
	// 只要段没变就不需要重提。
	HWND after = NULL;
	UINT flags = SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
	flags |= SWP_NOOWNERZORDER;
	if (ownerTop != barTop) after = ownerTop ? HWND_TOPMOST : HWND_NOTOPMOST;
	else flags |= SWP_NOZORDER;
	const bool sameThread = GetWindowThreadProcessId(bar, NULL) == GetCurrentThreadId();
	if (!sameThread) flags |= SWP_ASYNCWINDOWPOS;
	SetWindowPos(bar, after, rcWin.left, rcWin.top, w, h, flags);
	// 位置摆好了，再确认它没被画面盖住。拖动时每一帧都走这条路径，所以这里
	// 只判断、不无条件重设：被压才提，而且 800ms 一次，免得跟宿主互相顶。
	if (show && ownerTop && barTop) {
		POINT pt = { rcWin.left + w / 2, rcWin.top + h / 2 };
		if (WindowFromPoint(pt) != bar) {
			static DWORD s_lastFix = 0;
			const DWORD tick = GetTickCount();
			if (!s_lastFix || tick - s_lastFix >= 800) {
				s_lastFix = tick;
				SetWindowPos(bar, HWND_TOPMOST, rcWin.left, rcWin.top, w, h,
					SWP_NOACTIVATE | SWP_NOOWNERZORDER);
			}
		}
	}
}

// 最小化了的广播窗口，标题条要跟着收起来。标准最小化时系统会连 owned 窗口一起藏；
// 把窗口搬到 -32000,-32000 的那种（Go/Gio 宿主）系统不管，标题条会孤零零留在屏幕上。
static void VEduTuckCaptionMinimized(HWND parent)
{
	if (!parent) return;
	HWND bar = VEduCaptionOf(parent);
	if (!bar || !IsWindowVisible(bar)) return;
	RECT rc = {};
	if (!GetWindowRect(parent, &rc) || rc.right <= rc.left) return;
	VEduPlaceCaption(parent, bar, rc, 0, false);
}

// 标题条探针：只写日志，不改任何状态。
//
// 上一版（20261128-2035）直接上了「看不见就 ShowWindow、被压住就重提 z 序」的
// 自愈逻辑，结果整层交互都断了：没有标题条、拖不动、也拉不了边框。那个机制从来没
// 被日志证实过，一次改了四处，坏了连从哪查都不知道。
//
// 这一版只回答四个问题，每个都是能直接读出来的事实：
//   1. 条到底建出来没有 —— bar=0 就是压根没建
//   2. 建出来了，WS_VISIBLE 位在不在 —— style 的 0x10000000
//   3. 位在，但窗口链上不可见 —— owner 隐藏会把 owned 窗口一起藏掉
//   4. 可见，可那个位置命中的是别人 —— 位置错、或者被压在画面下面
// hit 打在窗口顶边往里 6px，正是用户按下去想拖窗口的地方；它返回的不是条自己，
// 「拖不动」和「拉不了上边框」就是同一个原因。
static void VEduProbeCaption(HWND parent, HWND bar, const RECT& rcWin)
{
	if (!parent) return;
	// 全局节流：一次会话最多 60 条、两条间隔至少 700ms。窗口化那几拍足够看清，
	// 又不会把 debug.log 刷成没人能读的样子。
	static volatile LONG s_count = 0;
	static volatile LONG s_last = 0;
	const DWORD now = GetTickCount();
	const DWORD last = static_cast<DWORD>(InterlockedCompareExchange(&s_last, 0, 0));
	if (last && now - last < 700) return;
	if (static_cast<DWORD>(InterlockedCompareExchange(&s_last, static_cast<LONG>(now),
		static_cast<LONG>(last))) != last) return;
	if (InterlockedIncrement(&s_count) > 60) return;

	RECT rb = {};
	if (bar) GetWindowRect(bar, &rb);
	WCHAR pcls[48] = {}, bcls[48] = {}, hcls[48] = {}, zcls[48] = {};
	VEduClassNameOf(parent, pcls, _countof(pcls));
	const LONG parEx = GetWindowLongW(parent, GWL_EXSTYLE);
	const LONG barStyle = bar ? GetWindowLongW(bar, GWL_STYLE) : 0;
	const LONG barEx = bar ? GetWindowLongW(bar, GWL_EXSTYLE) : 0;
	if (bar) VEduClassNameOf(bar, bcls, _countof(bcls));

	POINT pt = { rcWin.left + (rcWin.right - rcWin.left) / 2, rcWin.top + 6 };
	HWND hit = WindowFromPoint(pt);
	if (hit) VEduClassNameOf(hit, hcls, _countof(hcls));
	HWND zPrev = bar ? GetWindow(bar, GW_HWNDPREV) : NULL;
	if (zPrev) VEduClassNameOf(zPrev, zcls, _countof(zcls));

	VDebugLog(L"caption probe p=%p/%s pvis=%d covers=%d bar=%p/%s bvis=%d style=%08X wsvis=%d "
		L"brect=%d,%d,%d,%d wrect=%d,%d,%d,%d top=%d/%d hit=%p/%s zprev=%p/%s",
		parent, pcls[0] ? pcls : L"-", IsWindowVisible(parent) ? 1 : 0,
		VEduCoversMonitor(parent, rcWin.right - rcWin.left, rcWin.bottom - rcWin.top) ? 1 : 0,
		bar, bcls[0] ? bcls : L"-", bar ? (IsWindowVisible(bar) ? 1 : 0) : -1,
		static_cast<unsigned>(barStyle), (barStyle & WS_VISIBLE) ? 1 : 0,
		static_cast<int>(rb.left), static_cast<int>(rb.top),
		static_cast<int>(rb.right), static_cast<int>(rb.bottom),
		static_cast<int>(rcWin.left), static_cast<int>(rcWin.top),
		static_cast<int>(rcWin.right), static_cast<int>(rcWin.bottom),
		(parEx & WS_EX_TOPMOST) ? 1 : 0, (barEx & WS_EX_TOPMOST) ? 1 : 0,
		hit, hcls[0] ? hcls : L"-", zPrev, zcls[0] ? zcls : L"-");
}

// 按当前状态摆标题条，返回它的高度（0 = 全屏，收起来了）。
static int VEduLayoutCaption(HWND parent)
{
	if (!forceWindowed || !parent) return 0;
	// 这里会创建窗口（只在我们的巡查线程上），又会 SetWindowPos 把它显示出来 ——
	// 两件事都能把窗口消息同步拉回来。重入一次还能忍，重入两次就是「在自己的消息
	// 处理中间改窗口树」，宿主的布局循环会看到半成品。加一层闸，里层直接返回。
	static volatile LONG s_inLayout = 0;
	if (InterlockedCompareExchange(&s_inLayout, 1, 0) != 0) return 0;
	struct LayoutGuard {
		volatile LONG* flag;
		explicit LayoutGuard(volatile LONG* f) : flag(f) {}
		~LayoutGuard() { if (flag) InterlockedExchange(flag, 0); }
	} guard(&s_inLayout);

	RECT rcWin = {};
	if (!GetWindowRect(parent, &rcWin)) return 0;
	const int ww = static_cast<int>(rcWin.right - rcWin.left);
	const int wh = static_cast<int>(rcWin.bottom - rcWin.top);
	// 最小化（含 -32000 那种）：标题条收起来，别按 -32000 那块的尺寸去摆。
	if (VEduWindowIsMinimized(parent)) {
		VEduTuckCaptionMinimized(parent);
		return 0;
	}
	if (ww < 64 || wh < 64) {
		// 尺寸异常时整条路径都提前返回，条永远不会被建 —— 探一下，看它是不是
		// 卡在这个门槛上（宿主先摆 0×0 再摆真实尺寸的话就会）。
		VEduProbeCaption(parent, VEduCaptionOf(parent), rcWin);
		return 0;
	}

	HWND bar = VEduCaptionOf(parent);
	// 用户正在拖标题条：拖动循环自己按鼠标位置摆，宿主的 WM_WINDOWPOSCHANGED
	// 从另一个线程异步插进来，只会把条拉回上一格。这段时间让别的路径闭嘴，
	// 高度照旧返回（渲染层要按它让位）。
	if (g_eduCap.dragging) return bar ? VEduCaptionHeight(parent) : 0;
	// 用户正在拖边框的这段时间不判「全屏」：窗口尺寸是中间态，拉到接近整屏是过程
	// 而不是结果。上一次按它判，拖到临界尺寸就把标题条销毁了；窗口缩回来时
	// WM_WINDOWPOSCHANGED 跑在宿主线程，建窗口又只许在巡查线程，于是它再也不回来。
	const bool sizing = g_eduUserSizing;
	// 窗口这会儿被藏起来了（最小化、或无广播）：标题条不该留在屏幕上。
	const bool covers = !sizing && VEduCoversMonitor(parent, ww, wh);
	if (!sizing && (covers || !IsWindowVisible(parent))) {
		if (bar) {
			VEduProbeCaption(parent, bar, rcWin);
			// 只收起来，不销毁 —— 销毁之后重建要等下一趟巡查，中间那段时间标题条
			// 是真的没了。收起来的东西下一拍摆回去就显示。
			VEduPlaceCaption(parent, bar, rcWin, 0, false);
			static volatile LONG s_hideLog = 0;
			if (InterlockedIncrement(&s_hideLog) <= 8)
				VDebugLog(L"caption hidden parent=%p bar=%p reason=%s",
					parent, bar, covers ? L"covers" : L"parent-hidden");
		}
		return 0;
	}

	// nativeFrame：标题栏由系统画，自绘的那条不要（有就销毁）。
	if (nativeFrame) {
		if (bar) VEduDestroyCaption(parent);
		return 0;
	}

	const int barH = VEduCaptionHeight(parent);
	if (!bar) {
		// 只能在我们自己的线程上建：创建窗口会把消息同步拉回来，宿主线程的钩子栈上
		// 建窗口曾经把它的栈搅乱过（整个进程崩在第一条写内存指令上）。别的入口走到
		// 这里只摆不建，等巡查那一秒内补上。
		if (g_eduUiThread == 0 || GetCurrentThreadId() != g_eduUiThread) return 0;
		static bool clsReady = false;
		if (!clsReady) {
			WNDCLASSEXW wc = { sizeof(wc) };
			wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
			wc.lpfnWndProc = VEduCaptionProc;
			wc.hInstance = hInst;
			wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
			wc.lpszClassName = kEduCaptionClass;
			if (RegisterClassExW(&wc)) clsReady = true;
			else if (GetLastError() == ERROR_CLASS_ALREADY_EXISTS) clsReady = true;
		}
		if (!clsReady) return 0;
		// WS_EX_TOOLWINDOW：不进 Alt-Tab；WS_EX_NOACTIVATE：点它不抢激活。
		// hWndParent 传广播窗口 = owner（不是父亲），owned 窗口恒在 owner 之上。
		bar = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kEduCaptionClass, L"",
			WS_POPUP, rcWin.left, rcWin.top, ww, barH, parent, NULL, hInst, NULL);
		if (!bar) {
			VDebugLog(L"caption bar create failed parent=%p err=%lu", parent, GetLastError());
			return 0;
		}
		VEduBindCaption(parent, bar);
		VDebugLog(L"caption bar created parent=%p bar=%p %dx%d at %d,%d",
			parent, bar, ww, barH, static_cast<int>(rcWin.left), static_cast<int>(rcWin.top));
	}
	if (!IsWindowVisible(bar)) {
		static volatile LONG s_showLog = 0;
		if (InterlockedIncrement(&s_showLog) <= 8)
			VDebugLog(L"caption shown parent=%p bar=%p %dx%d at %d,%d",
				parent, bar, ww, barH,
				static_cast<int>(rcWin.left), static_cast<int>(rcWin.top));
	}
	VEduPlaceCaption(parent, bar, rcWin, barH, true);
	VEduProbeCaption(parent, bar, rcWin);
	return barH;
}

static void VEduDestroyCaption(HWND parent)
{
	// 条没了就得把客户区还回去：不然窗口顶部一直空着一条，画面缩在下面。
	if (parent && IsWindow(parent)) {
		VEduSyncCaptionInset(parent, 0);
		RemovePropW(parent, kEduBarHProp);
	}
	HWND bar = VEduCaptionOf(parent);
	if (!bar) return;
	VEduBindCaption(parent, NULL);
	// DestroyWindow 只对自家线程的窗口有效，别的线程投 WM_CLOSE 让它自己关。
	if (GetWindowThreadProcessId(bar, NULL) == GetCurrentThreadId())
		DestroyWindow(bar);
	else
		PostMessageW(bar, WM_CLOSE, 0, 0);
}

// 卸载时把标题条留下的缓存清干净：字体是 GDI 对象，悬停/拖动状态也不该带进
// 下一次注入。
static void VEduResetCaptionState()
{
	if (g_eduCap.font) {
		DeleteObject(g_eduCap.font);
		g_eduCap.font = NULL;
		g_eduCap.fontDpi = 0;
	}
	g_eduCap.hot = NULL;
	g_eduCap.hotBtn = -1;
	g_eduCap.pressed = NULL;
	g_eduCap.pressBtn = -1;
	g_eduCap.dragging = false;
	g_eduCap.dragParent = NULL;
}

// 窗口这一刻跟 pin 差得远，就当场摆回去。
//
// 前面几道闸都是在「请求还没执行」时改参数：SetWindowPos / MoveWindow /
// DeferWindowPos 那三条 API、窗口过程里的 WM_WINDOWPOSCHANGING、还有 ShowWindow
// 里的最大化拦截。宿主真要绕过它们（样式位 + Show、SetWindowPlacement、它自己
// 的窗口过程里直接摆），窗口就先铺满整屏，等下一趟巡查（1.2 秒）才缩回来 ——
// 用户看到的是「有时候会闪一下全屏」。
//
// 这里补的是事后那一步，而且挑在 WM_WINDOWPOSCHANGED 里：那条消息是同步发的，
// 摆回去和这次变化在同一轮消息里完成，屏幕上不会留下那一帧。巡查那边也调一次，
// 兜住「窗口过程根本没被走到」的情况。
static volatile LONG g_eduFlashLog = 0;

static bool VEduRestorePinnedNow(HWND hWnd)
{
	if (!forceWindowed || !hWnd) return false;
	// 最小化全过程不参与：系统把窗口搬到 -32000,-32000、缩成 160x28 是一次正常的
	// 最小化，钉位若把它按回原处，用户看到的就是「点最小化又冒出来」。
	if (VEduWindowIsMinimized(hWnd)) return false;
	if (g_eduPermitMove || g_eduUserSizing) return false;
	// 拖标题条那段有自己的尺寸冻结（走的是 pin 步步更新），别在这里二次插手。
	if (g_eduCapDragValid && hWnd == g_eduCapDragHwnd) return false;
	// 用户明确要了全屏（假全屏、置顶询问里答了「全屏」）：不动。
	if (VEduFullScreenAllowed(hWnd)) return false;
	RECT pin = {};
	if (!VEduPinnedRect(hWnd, pin)) return false;
	const int pw = static_cast<int>(pin.right - pin.left);
	const int ph = static_cast<int>(pin.bottom - pin.top);
	if (pw <= 0 || ph <= 0) return false;
	RECT rc = {};
	if (!GetWindowRect(hWnd, &rc)) return false;
	const int w = static_cast<int>(rc.right - rc.left);
	const int h = static_cast<int>(rc.bottom - rc.top);
	// 只认明显不是那一格的变化。差几十像素的是主题/Q 弹回这类正常抖动，
	// 真出问题的是「撑成整屏」那一下。
	if (abs(w - pw) < 32 && abs(h - ph) < 32
		&& abs(static_cast<int>(rc.left) - static_cast<int>(pin.left)) < 32
		&& abs(static_cast<int>(rc.top) - static_cast<int>(pin.top)) < 32)
		return false;
	static __declspec(thread) bool s_inRestore = false;
	if (s_inRestore) return false;
	s_inRestore = true;
	const bool permit = g_eduPermitMove;
	g_eduPermitMove = true;
	if (raSetWindowPos)
		// 同 VEduShrinkFullScreenWindow：宿主窗口过程（Qt）会在 CHANGING 里把尺寸
		// 改回它记住的那一格，跳过 CHANGING 才落得下去。
		raSetWindowPos(hWnd, NULL, pin.left, pin.top, pw, ph,
			SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
	g_eduPermitMove = permit;
	s_inRestore = false;
	const LONG n = InterlockedIncrement(&g_eduFlashLog);
	if (n <= 12 || (n % 50) == 0)
		VDebugLog(L"flash restore hwnd=%p %dx%d -> %dx%d", hWnd, w, h, pw, ph);
	return true;
}

static LRESULT CALLBACK VEduDragSubclassProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
	UINT_PTR id, DWORD_PTR ref)
{
	UNREFERENCED_PARAMETER(ref);
	switch (msg) {
	// 用户拖过的位置就钉在这里。伽卡他卡每隔一阵会把自己搬回屏幕正中 ——
	// 不挡这一下，拖完松手一秒内就弹回去，看起来就是「拖不动」。
	// 尺寸也一样：宿主有布局定时器，会把窗口按旧大小摆回去。
	case WM_WINDOWPOSCHANGING: {
		if (!forceWindowed || g_eduPermitMove) break;
		WINDOWPOS* wp = reinterpret_cast<WINDOWPOS*>(lParam);
		if (!wp) break;
		// 最小化放行：Go/Gio 这类宿主（ClassLite）点最小化走的是 SetWindowPos 到
		// -32000,-32000 + SM_CXMINIMIZED×SM_CYMINIMIZED，不是 ShowWindow(SW_MINIMIZE)。
		// 不认这一下，下面的钉位会把它按回原处，紧接着 VEduRestorePinnedNow 拉回来 ——
		// 用户看到的就是「点了最小化又立刻冒出来」。
		if (VEduPosIsMinimize(hWnd, wp)) {
			static volatile LONG s_minLog = 0;
			if (InterlockedIncrement(&s_minLog) <= 8)
				VDebugLog(L"minimize pass hwnd=%p %d,%d %dx%d",
					hWnd, wp->x, wp->y, wp->cx, wp->cy);
			break;
		}
		// 拖标题条这一段只许挪位置，尺寸冻结在按下去那一刻。宿主的保活也落在
		// 这一段里，它写的是「0,0 整屏」——放过去就是窗口闪一下全屏再缩回来。
		VEduCapDragHold(hWnd, wp->cx, wp->cy, wp->flags);
		// 用户正在拖边框：这一段里所有的尺寸变化都是他要的，一个都不钉。
		// 松手走 WM_EXITSIZEMOVE，那时把新矩形钉上。
		// 唯一的例外是「撑回整屏」：宿主每 1.2 秒一次的保活也会落在这一段里，
		// 放行就等于拖到一半窗口突然铺满屏幕。那种请求尺寸一定覆盖整块监视器，
		// 和用户自己拉出来的中间态很好区分。
		if (g_eduUserSizing) {
			if ((wp->flags & SWP_NOSIZE) != 0) break;   // 只挪位置，放行
			if (!VEduCoversMonitor(hWnd, wp->cx, wp->cy)) {
				// 用户自己拉出来的中间态：记下来，撑回时用它顶。
				VEduSizingNote(hWnd, wp->x, wp->y, wp->cx, wp->cy, wp->flags);
				break;
			}
			// 覆盖整屏的请求：换成「用户最后拉到的矩形」。
			// 用拖动前那个 pin 会把用户刚拉出来的一格按回去 —— 宿主每 40ms
			// 来一次，等于把整段拖动抹平，松手时量的还是拖动前的尺寸，
			// 用户看到的就是「拖完自己恢复原状」。
			RECT keep = {};
			if (!VEduSizingKeep(hWnd, keep)) break;
			static volatile LONG s_szLog = 0;
			if (InterlockedIncrement(&s_szLog) <= 20)
				VDebugLog(L"sizing hold hwnd=%p host=%d,%d %dx%d keep=%d,%d %dx%d",
					hWnd, wp->x, wp->y, wp->cx, wp->cy,
					static_cast<int>(keep.left), static_cast<int>(keep.top),
					static_cast<int>(keep.right - keep.left),
					static_cast<int>(keep.bottom - keep.top));
			wp->x = keep.left;
			wp->y = keep.top;
			wp->cx = keep.right - keep.left;
			wp->cy = keep.bottom - keep.top;
			break;
		}
		if ((wp->flags & SWP_NOMOVE) && (wp->flags & SWP_NOSIZE)) break;
		{
			// 宿主每次想把窗口摆成什么，这里留一条。极域把自己的广播窗口每 1.2 秒
			// 撑回 1718x918，可我们这边一条 `pos pinned` 都没有 —— 只有这条能把
			// 「子类没装上」和「请求不走这个窗口过程」分开。
			static volatile LONG s_wpc = 0;
			if (InterlockedIncrement(&s_wpc) <= 40)
				VDebugLog(L"wpc host hwnd=%p %d,%d %dx%d flags=0x%X",
					hWnd, wp->x, wp->y, wp->cx, wp->cy, wp->flags);
		}
		RECT pin = {};
		if (!VEduPinnedRect(hWnd, pin)) break;
		const int pw = static_cast<int>(pin.right - pin.left);
		const int ph = static_cast<int>(pin.bottom - pin.top);
		const bool moveOff = !(wp->flags & SWP_NOMOVE)
			&& (wp->x != pin.left || wp->y != pin.top);
		const bool sizeOff = !(wp->flags & SWP_NOSIZE) && pw > 0 && ph > 0
			&& (wp->cx != pw || wp->cy != ph);
		if (!moveOff && !sizeOff) break;
		if (!VEduPinBudgetOk(hWnd)) break;
		static volatile LONG s_pinLog = 0;
		if (InterlockedIncrement(&s_pinLog) <= 30)
			VDebugLog(L"pos pinned hwnd=%p host=%d,%d %dx%d keep=%d,%d %dx%d",
				hWnd, wp->x, wp->y, wp->cx, wp->cy,
				static_cast<int>(pin.left), static_cast<int>(pin.top), pw, ph);
		if (moveOff) {
			wp->x = pin.left;
			wp->y = pin.top;
		}
		if (sizeOff) {
			wp->cx = pw;
			wp->cy = ph;
			wp->flags &= ~SWP_NOSIZE;
		}
		break;
	}
	// 整个窗口都算客户区。宿主本来就把画面画到整个窗口矩形上（无边框窗口的
	// 常规写法），这里再留一圈非客户区，同一幅画就会错开一个标题栏的高度画出
	// 两份 —— 屏幕上看起来就是两个窗口叠在一起，右上角还露出一块没画到的黑。
	//
	// 标题条是 WS_POPUP 的 owned 窗口（见 VEduPlaceCaption），不受客户区裁剪，
	// 所以顶上那一截可以由 NCCALCSIZE 让出去：客户区原点下移 barH，宿主摆在
	// 客户区 y=0 的控件（渲染层、广播工具栏、按钮）全部跟着下移一格，既不压缩
	// 也不被压住。让出去的那一截只有我们的标题条在画，没有第二家往上糊。
	case WM_NCCALCSIZE:
		{
			// wParam 是 TRUE 才需要重算客户区。一条都不来，说明窗口创建之后没人
			// 再算过非客户区 —— 客户区尺寸会停在创建时那一套（带边框的）。
			static volatile LONG s_nc = 0;
			if (InterlockedIncrement(&s_nc) <= 12)
				VDebugLog(L"nccalc hwnd=%p wParam=%d bar=%d", hWnd,
					static_cast<int>(wParam), VEduBarHOf(hWnd));
		}
		// nativeFrame：非客户区交回系统，客户区从标题栏下面开始，系统自己画边框
		// 和标题栏，拖拽走 SC_SIZE。宿主的整窗绘制由 hkGetWindowDC 剪到客户区。
		if (forceWindowed && wParam && !nativeFrame) {
			// 窗口太矮就不推：推成负高度，宿主会拿到一个畸形的客户区。
			const int barH = VEduBarHOf(hWnd);
			if (barH > 0) {
				NCCALCSIZE_PARAMS* np = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
				if (np && barH + 64 < np->rgrc[0].bottom - np->rgrc[0].top)
					np->rgrc[0].top += barH;
			}
			return 0;
		}
		break;
	// 边框拖不动的原因同理：宿主的命中测试把整块都当客户区。边缘先自己判，
	// 剩下的（标题条、按钮）走各自的窗口，客户区交给宿主。
	case WM_NCHITTEST: {
		if (!forceWindowed) break;
		if (IsIconic(hWnd)) break;
		// 原生边框：边框那几像素本来就属于系统，交给它算，我们不要插手。
		if (nativeFrame) break;
		// 宿主会定时把自己的窗口样式恢复成原来那套（没有 WS_THICKFRAME），
		// 边框就此消失 —— 用户看到的就是「窗口化之后拖不动边框」。
		//
		// 这里**只补样式位**。命中测试是鼠标每动一下都要走的路径，在这上面创建
		// 子窗口、重摆尺寸，会把自己的窗口消息再拉进来一遍；重入几层之后宿主的
		// 栈就乱了（窗口化刚完成就整个进程消失，正是从这条链开始的）。建标题条、
		// 摆渲染层统一交给巡查线程和 Fit 消息。
		const LONG stNow = GetWindowLongW(hWnd, GWL_STYLE);
		if (stNow & WS_THICKFRAME) {
			// 已经能拖，什么都不做。
		}
		else if (faSetWindowLongW) {
			const LONG stFix = (stNow | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)
				& ~(WS_CAPTION | WS_MAXIMIZE);
			faSetWindowLongW(hWnd, GWL_STYLE, stFix);
		}
		RECT rc = {};
		if (!GetWindowRect(hWnd, &rc)) break;
		const int w = static_cast<int>(rc.right - rc.left);
		const int h = static_cast<int>(rc.bottom - rc.top);
		// 真最大化的窗口交给系统（拖边框会先还原），只是「样式位还挂着」的
		// 不算 —— 那种窗口尺寸早就不是整屏了，IsZoomed 却仍然为真。
		if (IsZoomed(hWnd) && VEduCoversMonitor(hWnd, w, h)) break;
		// 判据和子窗口那边共用一份（VEduEdgeHitTest），免得两边宽度不一致：
		// 子窗口让出的圈和这里认的圈差一像素，就会出现「有的地方能拖、有的不能」。
		const int edge = VEduEdgeHitTest(hWnd, lParam);
		if (edge) return edge;
		return DefWindowProcW(hWnd, msg, wParam, lParam);
	}
	// 边框那圈要显示缩放光标。宿主（Go/Gio 的 ClassLite）每帧都把光标设成箭头/NULL，
	// 也不会因为 WM_NCHITTEST 返回 HTLEFT 就换光标 —— 光靠 GuardInput 那边替换 NULL
	// 只能在宿主设 NULL 的时候生效，宿主自己设箭头那次还是会盖掉。这里在宿主处理
	// WM_SETCURSOR 之前先按边缘判一次；不在边缘就照常交给宿主。
	case WM_SETCURSOR:
		if (forceWindowed && !nativeFrame) {
			HCURSOR edgeCur = NULL;
			POINT pt = {};
			if (GetCursorPos(&pt))
				edgeCur = VEduCursorForEdge(VEduEdgeHitTest(hWnd, MAKELPARAM(pt.x, pt.y)));
			if (edgeCur) {
				SetCursor(edgeCur);
				return TRUE;
			}
		}
		break;
	// 拖边框的整段：从这里到 WM_EXITSIZEMOVE 之间谁都不许钉尺寸。
	case WM_ENTERSIZEMOVE:
		if (forceWindowed) {
			g_eduUserSizing = true;
			VEduSizingBegin(hWnd);
		}
		break;
	case WM_EXITSIZEMOVE: {
		// 拖动期间记下的「用户最后拉到的矩形」，先取出来再清状态。
		RECT dragRect = {};
		const bool hasDragRect = VEduSizingKeep(hWnd, dragRect);
		VEduSizingEnd();
		if (!forceWindowed) break;
		g_eduUserSizing = false;
		// 松手这一次的位置和尺寸就是用户要的，钉上；后面宿主再往回摆就挡掉。
		RECT rc = {};
		if (GetWindowRect(hWnd, &rc)) {
			int nw = static_cast<int>(rc.right - rc.left);
			int nh = static_cast<int>(rc.bottom - rc.top);
			// 拖动这段时间里宿主有机会把窗口撑回整屏。真按当前矩形钉下去，
			// 之后每一次都钉子整屏，用户再也没法把它拖小 —— 标题条和边框
			// 各拖一次就中一次，看起来就是「一拖就变全屏」。尺寸覆盖整屏时
			// 优先用拖动期间记下的矩形（那才是用户的意思），没有就沿用上一次 pin。
			RECT old = {};
			bool needShrink = false;
			if (VEduCoversMonitor(hWnd, nw, nh)) {
				if (hasDragRect) {
					const int dw = static_cast<int>(dragRect.right - dragRect.left);
					const int dh = static_cast<int>(dragRect.bottom - dragRect.top);
					VDebugLog(L"size done keep hwnd=%p cur=%dx%d drag=%dx%d", hWnd, nw, nh, dw, dh);
					nw = dw;
					nh = dh;
					needShrink = true;
				}
				else if (VEduPinnedRect(hWnd, old) && old.right > old.left && old.bottom > old.top) {
					const int pw = static_cast<int>(old.right - old.left);
					const int ph = static_cast<int>(old.bottom - old.top);
					VDebugLog(L"size done keep hwnd=%p cur=%dx%d pin=%dx%d", hWnd, nw, nh, pw, ph);
					nw = pw;
					nh = ph;
					needShrink = true;
				}
			}
			VEduSetPinnedRect(hWnd, rc.left, rc.top, nw, nh);
			VEduTrackWindow(hWnd, nw, nh);
			// 松手时窗口还是整屏的，就按刚钉下来的矩形摆回去。只改 pin 不动窗口，
			// 下次宿主撑回之前它一直是全屏，用户会以为「拖完了还是满屏」。
			if (needShrink && raSetWindowPos)
				raSetWindowPos(hWnd, NULL, rc.left, rc.top, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
			VDebugLog(L"size done hwnd=%p %d,%d %dx%d", hWnd, rc.left, rc.top, nw, nh);
		}
		// 拖边框期间跨线程的 SetWindowPos 是排队执行的，松手那一刻标题条可能
		// 还停在半路上。这里补一次，让它落在最终位置。
		VEduLayoutCaption(hWnd);
		PostMessageW(hWnd, VEduFitChildMsg(), 0, 0);
		break;
	}
	// 拖边框时锁宽高比：画面是按客户区拉伸的，比例一变就变形。
	case WM_SIZING:
		if (forceWindowed) VEduConstrainAspect(hWnd, static_cast<UINT>(wParam), reinterpret_cast<RECT*>(lParam));
		break;
	// 窗口尺寸一变，渲染子窗口得跟着摆 —— 否则画面只是被裁掉一角。宿主在这里
	// 之后还会跑自己的 WM_SIZE，所以只投递，等它跑完再摆。
	case WM_SIZE:
		if (forceWindowed) PostMessageW(hWnd, VEduFitChildMsg(), 0, 0);
		break;
	// 挪窗口不产生 WM_SIZE，但标题条得跟过去 —— 它是独立窗口，不会自己跟着走。
	case WM_WINDOWPOSCHANGED:
		if (forceWindowed) {
			// 拖标题条期间，尺寸被「不走 WM_WINDOWPOSCHANGING」的路径改掉时
			// （最大化状态、SetWindowPlacement、系统自己的还原），这里按冻结的
			// 矩形立刻改回来。位置不动，继续跟着拖动循环走。
			if (g_eduCapDragValid && hWnd == g_eduCapDragHwnd) {
				const int w = static_cast<int>(g_eduCapDragRect.right - g_eduCapDragRect.left);
				const int h = static_cast<int>(g_eduCapDragRect.bottom - g_eduCapDragRect.top);
				RECT rc = {};
				if (w > 0 && h > 0 && GetWindowRect(hWnd, &rc)
					&& (rc.right - rc.left != w || rc.bottom - rc.top != h)) {
					static volatile LONG s_n = 0;
					if (InterlockedIncrement(&s_n) <= 12)
						VDebugLog(L"drag size restore hwnd=%p %dx%d -> %dx%d", hWnd,
							static_cast<int>(rc.right - rc.left),
							static_cast<int>(rc.bottom - rc.top), w, h);
					const bool permit = g_eduPermitMove;
					g_eduPermitMove = true;
					if (raSetWindowPos)
						raSetWindowPos(hWnd, NULL, rc.left, rc.top, w, h,
							SWP_NOZORDER | SWP_NOACTIVATE);
					g_eduPermitMove = permit;
				}
			}
			else {
				// 不在拖动里：宿主绕过前面几道闸把窗口撑大了，就在这里同一条消息
				// 内摆回去，别等 1.2 秒后的巡查。
				VEduRestorePinnedNow(hWnd);
			}
			VEduLayoutCaption(hWnd);
		}
		break;
	case WM_LBUTTONDOWN: {
		if (!forceWindowed) break;
		// 有系统标题栏之后拖动交给它。再在客户区顶部留一条拖动带，只会抢
		// 广播画面的点击（远程桌面这类画面，顶部本来就是可以点的）。
		if (GetWindowLongW(hWnd, GWL_STYLE) & WS_CAPTION) break;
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
				// 先钉再挪。窗口化摆好时就钉过一次位置，这里不跟着更新的话，
				// 下面这句 SetWindowPos 会被自己的 WM_WINDOWPOSCHANGING 按回原处。
				const int nx = g_dragRect.left + dx;
				const int ny = g_dragRect.top + dy;
				VEduSetPinnedPos(hWnd, nx, ny);
				g_eduPermitMove = true;
				if (raSetWindowPos)
					raSetWindowPos(hWnd, NULL, nx, ny, 0, 0,
						SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
				g_eduPermitMove = false;
			}
			return 0;
		}
		break;
	// 右键 / Ctrl+左键弹统一的控制菜单。宿主自己那套（极域 4.0 只认左上角
	// 60×20 那一小块）在这里被顶掉，免得两份菜单叠着。
	// 按下这一下也要吃掉：宿主是「按下」就开始准备自己的菜单（有的版本在
	// WM_RBUTTONDOWN 里就 SetCapture/弹菜单），只挡抬起挡不住它 —— 两边的
	// 菜单互相抢激活，看起来就是两个菜单在打架。
	case WM_RBUTTONDOWN:
	case WM_NCRBUTTONDOWN:
		if (forceWindowed) return 0;
		break;
	case WM_RBUTTONUP: {
		if (!forceWindowed) break;
		POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
		ClientToScreen(hWnd, &pt);
		if (VEduShowMenuAt(hWnd, pt)) return 0;
		break;
	}
	case WM_NCRBUTTONUP: {
		if (!forceWindowed) break;
		POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
		if (VEduShowMenuAt(hWnd, pt)) return 0;
		break;
	}
	// 宿主的右键菜单走的是 WM_CONTEXTMENU。WM_RBUTTONUP 那条路返回 0 之后
	// 本来不该再走到这儿，但右键落在渲染层上会被转一次、宿主的窗口过程也可能
	// 自己发一条 —— 两条各弹一个，屏幕上就是两个菜单。这里统一吃掉。
	case WM_CONTEXTMENU:
		if (forceWindowed && VEduIsTracked(hWnd)) return 0;
		break;
	case WM_LBUTTONUP:
		if (g_dragHwnd == hWnd) {
			g_dragHwnd = NULL;
			ReleaseCapture();
			return 0;
		}
		if (forceWindowed && (GetKeyState(VK_CONTROL) & 0x8000)) {
			POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
			ClientToScreen(hWnd, &pt);
			if (VEduShowMenuAt(hWnd, pt)) return 0;
		}
		break;
	case WM_CAPTURECHANGED:
		if (g_dragHwnd == hWnd) g_dragHwnd = NULL;
		break;
	case WM_NCDESTROY:
		if (g_dragHwnd == hWnd) g_dragHwnd = NULL;
		if (pRemoveWindowSubclass) pRemoveWindowSubclass(hWnd, VEduDragSubclassProc, id);
		break;
	default:
		if (msg == VEduFitChildMsg()) {
			VEduFitRenderChildren(hWnd);
			return 0;
		}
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
	// 装过就不要再摘了重装：VEduTickOnOwner 每 60ms 会走到这里，而
	// SetWindowSubclass 对同一个 (proc,id) 返回 FALSE，下面那一步就变成先摘后装 ——
	// 窗口在这中间没有子类过程，命中测试和钉尺寸全都漏掉，还白花两次全局锁。
	if (GetPropW(hWnd, kEduDragPropName)) return;
	SetLastError(0);
	if (!pSetWindowSubclass(hWnd, VEduDragSubclassProc, kEduDragSubclassId, 0)) {
		const DWORD firstErr = GetLastError();
		// 别的路径装过同一个 id：摘掉重装一次。
		pRemoveWindowSubclass(hWnd, VEduDragSubclassProc, kEduDragSubclassId);
		SetLastError(0);
		if (!pSetWindowSubclass(hWnd, VEduDragSubclassProc, kEduDragSubclassId, 0)) {
			// 跨线程子类化有可能被拒。拒了就没有命中测试和钉位置，边框照样拖不动，
			// 日志里必须留下这一条，不然只能靠猜。
			static volatile LONG s_fail = 0;
			if (InterlockedIncrement(&s_fail) <= 6)
				VDebugLog(L"drag proxy failed hwnd=%p owner=%lu self=%lu err=%lu first=%lu proc=%p",
					hWnd, GetWindowThreadProcessId(hWnd, NULL), GetCurrentThreadId(),
					GetLastError(), firstErr, reinterpret_cast<void*>(pSetWindowSubclass));
			return;
		}
	}
	SetPropW(hWnd, kEduDragPropName, reinterpret_cast<HANDLE>(1));
	// 子类到底装没装，日志里得能直接看见。极域的广播窗口每 1.2 秒被撑回整屏一次，
	// 而 `pos pinned` 一条都没有 —— 要么子类没装，要么宿主的请求没走这个窗口过程，
	// 这两种原因要靠这条日志分开。
	static volatile LONG s_ok = 0;
	if (InterlockedIncrement(&s_ok) <= 8)
		VDebugLog(L"drag proxy ok hwnd=%p owner=%lu self=%lu",
			hWnd, GetWindowThreadProcessId(hWnd, NULL), GetCurrentThreadId());
}

static void VEduRemoveDragProxy(HWND hWnd)
{
	if (!hWnd) return;
	RemovePropW(hWnd, kEduDragPropName);
	if (!g_dragProxyReady) return;
	pRemoveWindowSubclass(hWnd, VEduDragSubclassProc, kEduDragSubclassId);
}

// ---- 渲染子窗口上的同一套菜单 ----
// 右键落在画面上的时候，消息送到的是渲染子窗口，不是父窗口 —— 极域的老代码也
// 是在子窗口的 WM_RBUTTONUP 里 `SendMessage(GetParent(...))` 转给父窗口的。
// 这里给子窗口挂一层同样薄的壳：右键、Ctrl+左键交给父窗口弹同一个菜单。
static const UINT_PTR kEduKidSubclassId = 0x4A55;

static LRESULT CALLBACK VEduKidSubclassProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
	UINT_PTR id, DWORD_PTR ref);
static LRESULT CALLBACK VEduKidWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
static const WCHAR kKidOldProcProp[] = L"DzjsTrainerKidOldProc";

// 兜底：这段代码跑在别人的进程里，一个空指针就能让整个宿主消失 —— 日志停在
// 半行，用户看到的是「电子教室突然没了」。我们自己写的入口（窗口过程、子类
// 过程、巡查）接住异常，记一行带模块偏移的现场（能直接对符号），然后当作
// 这一趟没做成。正常路径一条都不会走到这里。
//
// 只接我们自己的入口，不碰宿主的窗口过程：异常一旦逃到宿主那边，还是让
// 它自己的崩溃处理接手，别把一个已经不一致的宿主硬撑下去。
static void VEduGuardCaught(const wchar_t* where, EXCEPTION_POINTERS* info)
{
	static volatile LONG s_n = 0;
	if (InterlockedIncrement(&s_n) > 80) return;
	DWORD code = 0;
	PVOID addr = NULL;
	if (info && info->ExceptionRecord) {
		code = info->ExceptionRecord->ExceptionCode;
		addr = info->ExceptionRecord->ExceptionAddress;
	}
	VDebugLog(L"guard caught where=%s code=0x%08lX", where, code);
	if (addr) VLogAddressModule(L"guard at", addr);
}

// 两条安装路都走这一份逻辑：返回 true 表示这一条已经答完，false 表示照旧传下去。
static bool VEduKidHandle(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT& out)
{
	UNREFERENCED_PARAMETER(wParam);
	switch (msg) {
	// 宿主也有自己的布局定时器：它会把渲染层按 1:1 的老尺寸摆回去。子窗口一大，
	// 整幅贴图就「刚好铺满」，缩放的判据当场不成立，画面退回原大的一块 ——
	// 表现就是画面一直在「缩放后的整幅」和「左上角一块」之间闪。这里挡回去。
	case WM_WINDOWPOSCHANGING: {
		if (!forceWindowed || g_eduPermitMove) break;
		WINDOWPOS* wp = reinterpret_cast<WINDOWPOS*>(lParam);
		if (!wp) break;
		if ((wp->flags & SWP_NOMOVE) && (wp->flags & SWP_NOSIZE)) break;
		RECT want = {};
		if (!VEduKidLiveRect(hWnd, want) && !VEduKidWantRect(hWnd, want)) break;
		const int ww = static_cast<int>(want.right - want.left);
		const int wh = static_cast<int>(want.bottom - want.top);
		if (ww <= 0 || wh <= 0) break;
		const bool moveOff = !(wp->flags & SWP_NOMOVE)
			&& (wp->x != want.left || wp->y != want.top);
		const bool sizeOff = !(wp->flags & SWP_NOSIZE)
			&& (wp->cx != ww || wp->cy != wh);
		if (!moveOff && !sizeOff) break;
		if (!VEduKidPinBudgetOk(hWnd)) break;
		static volatile LONG s_n = 0;
		if (InterlockedIncrement(&s_n) <= 30)
			VDebugLog(L"kid pinned hwnd=%p host=%d,%d %dx%d keep=%d,%d %dx%d",
				hWnd, wp->x, wp->y, wp->cx, wp->cy,
				static_cast<int>(want.left), static_cast<int>(want.top), ww, wh);
		wp->x = want.left;
		wp->y = want.top;
		wp->cx = ww;
		wp->cy = wh;
		wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
		break;
	}
	// 渲染层铺满整个客户区，边框那 8px 也被它盖着。不让开的话父窗口的命中测试
	// 永远跑不到，边框就成了「看得见、拖不动」。
	case WM_NCHITTEST:
		if (VEduEdgeBelongsToParent(hWnd, lParam)) { out = HTTRANSPARENT; return true; }
		break;
	// 有的窗口过程在按下时并不重新问命中码，直接吃掉了 —— 这一条兜底。
	// 和 WM_NCHITTEST 一起受 edgeResizeKid 管：关掉就让左键照常落到画面上，
	// 不要为了一次按下把父窗口的非客户区逻辑也拉进来。
	case WM_LBUTTONDOWN:
		if (edgeResizeKid && VEduForwardNcButton(hWnd, lParam)) { out = 0; return true; }
		break;
	case WM_RBUTTONDOWN:
		// 和父窗口那边一致：按下就吃掉，别让宿主从这一下开始准备自己的菜单。
		if (forceWindowed) { out = 0; return true; }
		break;
	case WM_RBUTTONUP: {
		POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
		ClientToScreen(hWnd, &pt);
		HWND parent = GetParent(hWnd);
		if (parent && VEduShowMenuAt(parent, pt)) { out = 0; return true; }
		break;
	}
	// 渲染层的右键也会走 WM_CONTEXTMENU。父窗口那边已经弹了菜单，这里再让
	// 宿主弹一个，屏幕上就是两份。
	case WM_CONTEXTMENU: {
		HWND parent = GetParent(hWnd);
		if (forceWindowed && parent && VEduIsTracked(parent)) { out = 0; return true; }
		break;
	}
	case WM_LBUTTONUP:
		if (GetKeyState(VK_CONTROL) & 0x8000) {
			POINT pt = { static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
			ClientToScreen(hWnd, &pt);
			HWND parent = GetParent(hWnd);
			if (parent && VEduShowMenuAt(parent, pt)) { out = 0; return true; }
		}
		break;
	}
	return false;
}

static LRESULT CALLBACK VEduKidSubclassProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
	UINT_PTR id, DWORD_PTR ref)
{
	UNREFERENCED_PARAMETER(ref);
	LRESULT out = 0;
	__try {
		if (VEduKidHandle(hWnd, msg, wParam, lParam, out)) return out;
	}
	__except (VEduGuardCaught(L"kid-subclass", GetExceptionInformation()),
		EXCEPTION_EXECUTE_HANDLER) {
		out = 0;
	}
	if (msg == WM_NCDESTROY && pRemoveWindowSubclass)
		pRemoveWindowSubclass(hWnd, VEduKidSubclassProc, id);
	return pDefSubclassProc ? pDefSubclassProc(hWnd, msg, wParam, lParam)
		: DefWindowProcW(hWnd, msg, wParam, lParam);
}

// comctl32 的 SetWindowSubclass 在跨线程时会被拒（日志里是 err=183），那样命中
// 测试和钉尺寸全都落空。这一条是它的替代：直接换窗口过程，老过程存在属性里。
static LRESULT CALLBACK VEduKidWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	LRESULT out = 0;
	__try {
		if (VEduKidHandle(hWnd, msg, wParam, lParam, out)) return out;
	}
	__except (VEduGuardCaught(L"kid-wndproc", GetExceptionInformation()),
		EXCEPTION_EXECUTE_HANDLER) {
		out = 0;
	}
	WNDPROC old = reinterpret_cast<WNDPROC>(GetPropW(hWnd, kKidOldProcProp));
	if (old) return CallWindowProcW(old, hWnd, msg, wParam, lParam);
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static void VEduInstallKidProxy(HWND kid)
{
	if (!kid) return;
	VEduLoadDragProxy();
	if (!g_dragProxyReady) return;
	BOOL ok = pSetWindowSubclass(kid, VEduKidSubclassProc, kEduKidSubclassId, 0);
	if (!ok) {
		// 同一个 id 已经装过：摘掉重装，保证过程是最新的。
		pRemoveWindowSubclass(kid, VEduKidSubclassProc, kEduKidSubclassId);
		ok = pSetWindowSubclass(kid, VEduKidSubclassProc, kEduKidSubclassId, 0);
	}
	if (!ok && !GetPropW(kid, kKidOldProcProp)) {
		// comctl32 这条路走不通（跨线程时它直接拒，err=183）：换成直接替换窗口过程。
		// 少了这一层壳，边框的命中测试和渲染层的钉尺寸全都落空。
		WNDPROC old = reinterpret_cast<WNDPROC>(
			SetWindowLongPtrW(kid, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(VEduKidWndProc)));
		if (old && old != VEduKidWndProc) {
			SetPropW(kid, kKidOldProcProp, reinterpret_cast<HANDLE>(old));
			ok = TRUE;
		}
	}
	// 边框能不能拖全看这一层壳在不在，两种结果都记一笔，不然又得靠猜。
	static volatile LONG s_log = 0;
	if (InterlockedIncrement(&s_log) <= 4) {
		VDebugLog(L"kid proxy %s hwnd=%p owner=%lu err=%lu",
			ok ? L"ok" : L"failed", kid, GetWindowThreadProcessId(kid, NULL), GetLastError());
	}
}

static void VEduRemoveKidProxy(HWND kid)
{
	if (!kid) return;
	HANDLE old = GetPropW(kid, kKidOldProcProp);
	if (old) {
		RemovePropW(kid, kKidOldProcProp);
		SetWindowLongPtrW(kid, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(old));
	}
	if (!g_dragProxyReady) return;
	pRemoveWindowSubclass(kid, VEduKidSubclassProc, kEduKidSubclassId);
}

static HWND g_eduBackdrop;
// 前台是不是落在「本进程的隐藏窗口」上：假桌面 / 消息中心 / 不可见窗口。
static bool VEduHiddenForeground(HWND fg)
{
	if (!fg) return false;
	DWORD pid = 0;
	GetWindowThreadProcessId(fg, &pid);
	if (pid != GetCurrentProcessId()) return false;
	if (fg == fakeDesktopWindow || fg == hWndMsgCenter || fg == g_eduBackdrop) return true;
	return !IsWindowVisible(fg);
}

// 在本进程里挑一个能接前台的可见顶层窗口：优先 prefer（刚改样式的那个），
// 否则取面积最大的（锁屏/广播窗口）。壳窗口（WS_CHILD、有 owner 的工具窗）跳过。
struct VEduFgPick { HWND best; LONGLONG area; };
static BOOL CALLBACK VEduFgPickProc(HWND w, LPARAM lp)
{
	VEduFgPick* p = reinterpret_cast<VEduFgPick*>(lp);
	if (!IsWindowVisible(w) || IsIconic(w)) return TRUE;
	if (w == fakeDesktopWindow || w == hWndMsgCenter || w == g_eduBackdrop) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId(w, &pid);
	if (pid != GetCurrentProcessId()) return TRUE;
	if (GetWindow(w, GW_OWNER)) return TRUE;
	if (GetWindowLongW(w, GWL_STYLE) & WS_CHILD) return TRUE;
	RECT rc = {};
	if (!GetWindowRect(w, &rc)) return TRUE;
	const LONGLONG area = static_cast<LONGLONG>(rc.right - rc.left) * (rc.bottom - rc.top);
	if (area > p->area) { p->area = area; p->best = w; }
	return TRUE;
}

// 前台落到本进程的隐藏窗口时把前台还给「本进程自己可见的那个窗口」——也就是刚被
// 窗口化、用户正在用的锁屏/广播窗口；没有可见候选才退回桌面 shell。
//
// 锁屏/广播窗口被窗口化，VEduEnsureResizable 往它身上写 style/exstyle（THICKFRAME、
// APPWINDOW）的那一刻，前台会从它身上掉下来；win32k 找不到合适继承者时会把同进程
// 里上一个激活过的窗口顶成前台 —— 也就是 worker 的隐藏假桌面 #32770（屏幕外、
// vis=0）。前台从此挂在一个看不见的空对话框上：键盘输入全进黑洞，点哪个窗口都
// 拿不到焦点。实测：LockWidget 前台 → 0.84s 后窗口化改样式 → 前台变
// fakeDesktopWindow（fgseq 采样与 worker 日志 shrink 同一时刻）。
// 注意别把前台直接丢给 shell（那是上一次的错误修法）：shell 拿到前台之后锁屏
// 窗口仍然没有焦点，用户看到的就是「有指针但点不了」。只在本进程没有可见窗口
// 时才用 shell 兜底。
static bool VEduFixHiddenForeground(const WCHAR* where, HWND prefer = NULL)
{
	if (!loaded || !forceWindowed) return false;
	const HWND fg = GetForegroundWindow();
	if (!fg || !VEduHiddenForeground(fg)) return false;
	HWND target = NULL;
	if (prefer && IsWindow(prefer) && IsWindowVisible(prefer) && !IsIconic(prefer) &&
		prefer != fakeDesktopWindow && prefer != hWndMsgCenter && prefer != g_eduBackdrop &&
		prefer != fg) {
		DWORD pid = 0;
		GetWindowThreadProcessId(prefer, &pid);
		if (pid == GetCurrentProcessId()) target = prefer;
	}
	if (!target) {
		VEduFgPick pick = { NULL, 0 };
		EnumWindows(VEduFgPickProc, reinterpret_cast<LPARAM>(&pick));
		target = pick.best;
	}
	if (!target || target == fg) target = GetShellWindow();
	if (!target || target == fg) return false;
	bool ok = false;
	if (raSetForegroundWindow) ok = raSetForegroundWindow(target) != FALSE;
	else ok = SetForegroundWindow(target) != FALSE;
	static volatile LONG s_n = 0;
	const LONG n = InterlockedIncrement(&s_n);
	if (n <= 16 || (n % 60) == 0)
		VDebugLog(L"fg rescued from hidden %p -> %p%s ok=%d (%s)",
			fg, target, target == GetShellWindow() ? L"(shell)" : L"", ok ? 1 : 0,
			where ? where : L"-");
	return ok;
}

// 补上标题栏和可缩放的边框。全屏窗口多半是 WS_POPUP，没有边框的话即使改小了
// 也没法拖 —— 等于把用户困在一个小窗口里。
//
// 扩展样式也得动：广播窗口基本都是 WS_EX_TOOLWINDOW，工具窗口的任务栏和
// Alt+Tab 里都看不见它。换成 WS_EX_APPWINDOW 之后它才在任务栏上有一条 ——
// 窗口化之后用户要能从任务栏把它找回来（最小化、被别的窗口盖住的时候）。
//
// WS_EX_TRANSPARENT 必须摘掉：分层窗口带这个位时鼠标整个穿透过去，点在标题栏上
// 消息落到后面那个黑窗口，用户看到的就是「改小了但拖不动」。
static void VEduEnsureResizable(HWND hWnd)
{
	const LONG style = GetWindowLongW(hWnd, GWL_STYLE);
	if (style & WS_CHILD) return;
	// 拖动子类以前只从窗口自己的线程装，理由是「跨线程装了也不生效」。
	// 日志证明这条理由反了：子窗口那层壳一直是巡查线程跨线程装上的
	// （kid proxy ok owner=8160，巡查在 9028），而极域开替换画面时走的是
	// minimal 分支 —— VInstallHooks 只装 JPEG/BitBlt 就 return，SetWindowPos /
	// MoveWindow / DeferWindowPos 一个都没钩，VEduTickOnOwner 永远不会跑，
	// 于是父窗口这层壳从来没装上过：全日志 drag proxy ok 0 条、wpc host 0 条、
	// nccalc 0 条，位置一个都钉不住，只剩 1.2 秒一次的巡查去补，每次都输。
	VEduInstallDragProxy(hWnd);
	// **默认不加 WS_CAPTION**。宿主把画面画在整个窗口矩形上，一旦有了非客户区，
	// 同一幅画就会错开一个标题栏高度画两份（两个窗口叠在一起的由来）。这里只
	// 补 WS_THICKFRAME：它是 SC_SIZE 的前提，边框命中测试由子类自己给。
	// WS_MAXIMIZE 摘掉：窗口原来要是最大化的，改小之后状态对不上。
	//
	// nativeFrame 时反过来：要的就是系统那套非客户区，标题栏和三个按钮都由系统画。
	LONG want = (style | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX) & ~WS_MAXIMIZE;
	if (nativeFrame) want |= WS_CAPTION | WS_SYSMENU;
	else want &= ~WS_CAPTION;
	const LONG exStyle = GetWindowLongW(hWnd, GWL_EXSTYLE);
	const LONG exWant = ((exStyle & ~(WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) | WS_EX_APPWINDOW);
	const bool styleChanged = (want != style);
	const bool exChanged = (exWant != exStyle);
	if (!styleChanged && !exChanged) {
		// 标题条不在这里建。这条路径是从 SetWindowPos / ShowWindow / 命中测试里
		// 进来的：创建子窗口会把窗口消息再拉回来一遍，重入几次就把宿主的栈搅乱
		// （表现就是窗口化刚完成、进程直接消失，崩在标题条绘制里）。改投一条
		// 消息，等回到自己的消息循环再摆。
		PostMessageW(hWnd, VEduFitChildMsg(), 0, 0);
		return;
	}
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
		// 样式改完要重算框架，命中测试和客户区尺寸才会立刻跟着变。
		raSetWindowPos(hWnd, NULL, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	}
	// 样式到底有没有落上，日志里要能直接看见：WS_CAPTION 该没了、厚边框在不在。
	VDebugLog(L"window style hwnd=%p style=%08X->%08X ex=%08X->%08X",
		hWnd, style, want, exStyle, exWant);
	// 同上：标题条交给消息循环，不在调用栈上建。
	// 改完 style 的同一刻前台就可能掉进隐藏假桌面（见 VEduFixHiddenForeground），
	// 趁这里还在宿主线程上立刻把它救回 shell。
	VEduFixHiddenForeground(L"resize", hWnd);
	PostMessageW(hWnd, VEduFitChildMsg(), 0, 0);
}

// ===== 窗口操作总闸 ==========================================================
// 窗口化之后，位置、尺寸、样式只由我们说了算。
//
// 只靠窗口过程里事后纠正不够：宿主的布局定时器先摆一次，我们在 WM_WINDOWPOSCHANGING
// 里改回来 —— 中间那一瞬它已经按自己的尺寸算过一遍画面了。用户看到的就是画面在
// 「一块原大」和「整幅缩放」之间跳，边框忽有忽无。所以直接在 API 入口把参数改掉，
// 让宿主那一遍从一开始就不成立。
//
// 返回 true 表示参数被改写，调用方拿改过的参数去调原函数即可。
static bool VEduLockWindowGeometry(HWND hWnd, int& x, int& y, int& cx, int& cy, UINT& uFlags)
{
	if (!forceWindowed || !hWnd) return false;
	// 记录为全屏：宿主要怎么摆就怎么摆，一个参数都不改。
	if (VEduFullScreenAllowed(hWnd)) return false;
	// 我们自己摆的、用户正在拖的、询问框自己的操作，一律放行。
	// 我们自己发起的挪动（拖标题条、拖客户区那条路）一律放行。
	if (g_eduPermitMove) return false;
	// 用户正在拖边框：他自己的缩放要放行，但宿主的保活撑回也在这段时间里 ——
	// 那一下会把窗口顶成整屏，松手时 WM_EXITSIZEMOVE 再把这个尺寸记成新的 pin，
	// 之后每一次都按整屏钉，窗口再也回不到小尺寸。
	if (g_eduUserSizing) {
		if ((uFlags & SWP_NOSIZE) != 0) return false;
		if (!VEduCoversMonitor(hWnd, cx, cy)) {
			// 用户自己拉出来的中间态：记下来，撑回时用它顶。
			VEduSizingNote(hWnd, x, y, cx, cy, uFlags);
			return false;
		}
		// 覆盖整屏：换成「用户最后拉到的矩形」。用拖动前的 pin 会把用户刚拉
		// 出来的一格按回去，整段拖动被抹平，松手时量的还是旧尺寸。
		RECT keep = {};
		if (!VEduSizingKeep(hWnd, keep)) return false;
		x = keep.left;
		y = keep.top;
		cx = keep.right - keep.left;
		cy = keep.bottom - keep.top;
		static volatile LONG s_szLockLog = 0;
		if (InterlockedIncrement(&s_szLockLog) <= 12)
			VDebugLog(L"sizing lock hwnd=%p -> %d,%d %dx%d", hWnd, x, y, cx, cy);
		return true;
	}
	if (g_eduAsking && VEduIsAskBox(hWnd)) return false;
	// 拖标题条这一段：尺寸冻结。宿主的保活走的是 API 直呼（SWP_NOSENDCHANGING
	// 那条也到这里），这一层挡住它，窗口就不会在拖动过程中闪成整屏。
	if (VEduCapDragHold(hWnd, cx, cy, uFlags)) return true;
	if ((uFlags & SWP_NOMOVE) && (uFlags & SWP_NOSIZE)) return false;

	// ① 渲染子窗口：钉在「父客户区减掉登记差值」那一格（坐标相对父客户区，
	// 和 SetWindowPos 一致）。判据现算，不用表里那格会滞后的旧值。
	RECT want = {};
	if (VEduKidLiveRect(hWnd, want) || VEduKidWantRect(hWnd, want)) {
		const int ww = static_cast<int>(want.right - want.left);
		const int wh = static_cast<int>(want.bottom - want.top);
		if (ww <= 0 || wh <= 0) return false;
		const bool moveOff = !(uFlags & SWP_NOMOVE) && (x != want.left || y != want.top);
		const bool sizeOff = !(uFlags & SWP_NOSIZE) && (cx != ww || cy != wh);
		if (!moveOff && !sizeOff) return false;
		if (!VEduKidPinBudgetOk(hWnd)) return false;
		static volatile LONG s_kidLog = 0;
		if (InterlockedIncrement(&s_kidLog) <= 30)
			VDebugLog(L"lock kid hwnd=%p host=%d,%d %dx%d keep=%d,%d %dx%d",
				hWnd, x, y, cx, cy,
				static_cast<int>(want.left), static_cast<int>(want.top), ww, wh);
		if (moveOff) {
			x = want.left;
			y = want.top;
			uFlags &= ~SWP_NOMOVE;
		}
		if (sizeOff) {
			cx = ww;
			cy = wh;
			uFlags &= ~SWP_NOSIZE;
		}
		// 子窗口的 z 序由父窗口的绘制顺序决定，不让它自己动。
		uFlags |= SWP_NOZORDER;
		return true;
	}

	// ② 顶层广播窗口：钉在用户最后一次摆好的矩形上（屏幕坐标）。
	RECT pin = {};
	if (!VEduPinnedRect(hWnd, pin)) return false;
	const int pw = static_cast<int>(pin.right - pin.left);
	const int ph = static_cast<int>(pin.bottom - pin.top);
	const bool moveOff = !(uFlags & SWP_NOMOVE) && (x != pin.left || y != pin.top);
	const bool sizeOff = !(uFlags & SWP_NOSIZE) && pw > 0 && ph > 0 && (cx != pw || cy != ph);
	if (!moveOff && !sizeOff) return false;
	if (!VEduPinBudgetOk(hWnd)) return false;
	static volatile LONG s_log = 0;
	if (InterlockedIncrement(&s_log) <= 30)
		VDebugLog(L"lock win hwnd=%p host=%d,%d %dx%d keep=%d,%d %dx%d",
			hWnd, x, y, cx, cy,
			static_cast<int>(pin.left), static_cast<int>(pin.top), pw, ph);
	if (moveOff) {
		x = pin.left;
		y = pin.top;
		uFlags &= ~SWP_NOMOVE;
	}
	if (sizeOff) {
		cx = pw;
		cy = ph;
		uFlags &= ~SWP_NOSIZE;
	}
	return true;
}

// ===== 渲染子窗口 ============================================================
// 「窗口能缩小，画面不跟着缩」的根因：广播画面是宿主在客户区里摊的一个子窗口
// 画的（极域的标题叫 TDDesk Render Window），尺寸按整屏、画面 1:1 画进去。
// 把父窗口改小，只是拿它当了个裁剪框：左边和上边还在，右边和下边被切掉。
//
// 所以改父窗口之前先把「铺满客户区」的子窗口记下来，父窗口一变尺寸就把它们
// 一起摆小，让渲染方按新的客户区重画。
//
// 差值要保留：新版极域在客户区顶部还有一条广播工具栏，渲染窗口从工具栏下面
// 开始。记下客户区比渲染窗口大多少，缩小时按同样的差值缩，工具栏才不会被盖住。
static void VEduNoteRenderChildren(HWND hWnd)
{
	if (!hWnd) return;
	RECT rcClient = {};
	if (!GetClientRect(hWnd, &rcClient)) return;
	const int cw = static_cast<int>(rcClient.right - rcClient.left);
	const int ch = static_cast<int>(rcClient.bottom - rcClient.top);
	if (cw <= 0 || ch <= 0) return;

	// 已经有记录就不再扫：这个函数在每次全屏请求前都会被调一次。
	int known = 0;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i)
		if (g_eduTracked[i].hwnd == hWnd) { known = g_eduTracked[i].kidCount; break; }
	ReleaseSRWLockShared(&g_eduWinLock);
	if (known > 0) {
		VDebugLog(L"note children of %p already known=%d", hWnd, known);
		return;
	}

	HWND kids[4] = {};
	int insetW[4] = {};
	int insetH[4] = {};
	int n = 0;
	for (HWND k = GetWindow(hWnd, GW_CHILD); k; k = GetWindow(k, GW_HWNDNEXT)) {
		RECT rc = {};
		if (!GetWindowRect(k, &rc)) continue;
		POINT tl = { rc.left, rc.top };
		ScreenToClient(hWnd, &tl);
		const int kw = static_cast<int>(rc.right - rc.left);
		const int kh = static_cast<int>(rc.bottom - rc.top);
		// 只认铺满客户区的：渲染层、全屏遮罩都长这样；按钮、工具栏不够大。
		const bool covers = kw >= cw * 8 / 10 && kh >= ch * 6 / 10;
		WCHAR cls[48] = {};
		GetClassNameW(k, cls, _countof(cls));
		WCHAR title[64] = {};
		VWindowTitle(k, title, _countof(title));
		VDebugLog(L"child of %p: hwnd=%p class=%s %dx%d at %d,%d vis=%d covers=%d title=%s",
			hWnd, k, cls[0] ? cls : L"-", kw, kh, tl.x, tl.y,
			IsWindowVisible(k) ? 1 : 0, covers ? 1 : 0, title[0] ? title : L"-");
		if (!covers || n >= _countof(kids)) continue;
		// 缩进只在「窗口还铺满整屏、子窗口已经摆好」的这一刻量最准：顶部工具栏
		// 就是客户区高度减去渲染窗口高度。按子窗口自己的位置算，别假设它在 (0,0)
		// —— 标题条占掉顶部之后，渲染层本来就不是从 0 开始。
		int iw = cw - kw - tl.x;
		int ih = ch - kh - tl.y;
		if (iw < 0) iw = 0;
		if (ih < 0) ih = 0;
		if (iw > cw / 3) iw = 0;
		if (ih > ch / 3) ih = 0;
		kids[n] = k;
		insetW[n] = iw;
		insetH[n] = ih;
		++n;
	}

	// 渲染层里面还有没有东西：伽卡他卡这一层叫 TsScrollBox，看着像个滚动容器，
	// 真正的画面可能是它里面的另一个子窗口。只打日志，不动它 —— 下一步要按这行
	// 判断该缩谁。
	for (int i = 0; i < n; ++i) {
		for (HWND g = GetWindow(kids[i], GW_CHILD); g; g = GetWindow(g, GW_HWNDNEXT)) {
			RECT gr = {};
			if (!GetWindowRect(g, &gr)) continue;
			WCHAR gcls[48] = {};
			GetClassNameW(g, gcls, _countof(gcls));
			WCHAR gtitle[64] = {};
			VWindowTitle(g, gtitle, _countof(gtitle));
			VDebugLog(L"  grandchild of %p: hwnd=%p class=%s %dx%d vis=%d title=%s",
				kids[i], g, gcls[0] ? gcls : L"-",
				static_cast<int>(gr.right - gr.left), static_cast<int>(gr.bottom - gr.top),
				IsWindowVisible(g) ? 1 : 0, gtitle[0] ? gtitle : L"-");
		}
	}

	AcquireSRWLockExclusive(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		g_eduTracked[i].kidCount = n;
		for (int k = 0; k < _countof(kids); ++k) {
			g_eduTracked[i].kids[k] = kids[k];
			g_eduTracked[i].kidInsetW[k] = insetW[k];
			g_eduTracked[i].kidInsetH[k] = insetH[k];
		}
		break;
	}
	ReleaseSRWLockExclusive(&g_eduWinLock);
	InterlockedExchange(&g_eduKidLive, n > 0 ? 1 : 0);
	// 这层壳始终要装，它管两件不能丢的事：右键/ Ctrl+左键落在画面上要把菜单
	// 转上来，宿主把渲染层摆回 1:1 老尺寸时要挡回去（否则画面在整幅和左上角
	// 一块之间闪）。
	// 跟着 edgeResizeKid 走的只有「边缘让路」（WM_NCHITTEST 返回 HTTRANSPARENT）：
	// 它在鼠标移动的热路径上，默认关。
	for (int i = 0; i < n; ++i) VEduInstallKidProxy(kids[i]);
	if (n > 0) VDebugLog(L"render children of %p: %d", hWnd, n);
}

static void VEduFitRenderChildren(HWND hWnd)
{
	if (!forceWindowed || !hWnd) return;
	// 用户拖边框的这段时间也照摆：窗口一变，画面就得跟着变，否则拖的过程中
	// 看到的是旧尺寸的画面被裁一角，松手才跳一下。摆的是子窗口，不动父窗口，
	// 不会和缩放循环抢同一个矩形。
	// 以前这里要求「必须在窗口自己的线程上」，结果巡查线程一个子窗口都摆不了：
	// 标题条建不出来（barH 恒 0）、渲染层也不跟着改，窗口化之后就是「没边框、
	// 画面还是原大」。现在标题条由巡查线程建（见 VEduLayoutCaption），摆尺寸
	// 跨线程做没问题 —— 宿主自己也是被别人 SetWindowPos 来 SetWindowPos 去的。
	// 标题条先摆好：它的高度决定渲染层从哪开始。全屏时返回 0（条收起来了）。
	// 布局有重入闸，被挡回来的那一次返回 0 —— 这时按「标题条还在」的高度算，
	// 否则渲染层会往上一跳、把标题条盖住一瞬间，看起来就是闪一下。
	int barH = VEduLayoutCaption(hWnd);
	HWND capBar = VEduCaptionOf(hWnd);
	// 重入被挡回来的那一次返回 0，但标题条还在 —— 按它的高度算，否则渲染层
	// 这一拍会往上跳。真收起来的时候（全屏）不能补，补了会以为顶上还有一条。
	if (barH <= 0 && capBar && IsWindowVisible(capBar)) barH = VEduCaptionHeight(hWnd);
	HWND kids[4] = {};
	int insetW[4] = {};
	int insetH[4] = {};
	int n = 0;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		n = g_eduTracked[i].kidCount;
		for (int k = 0; k < _countof(kids); ++k) {
			kids[k] = g_eduTracked[i].kids[k];
			insetW[k] = g_eduTracked[i].kidInsetW[k];
			insetH[k] = g_eduTracked[i].kidInsetH[k];
		}
		break;
	}
	ReleaseSRWLockShared(&g_eduWinLock);
	if (n <= 0 || !raMoveWindow) return;

	RECT rcClient = {};
	if (!GetClientRect(hWnd, &rcClient)) return;
	const int cw = static_cast<int>(rcClient.right - rcClient.left);
	const int ch = static_cast<int>(rcClient.bottom - rcClient.top);
	if (cw < 32 || ch < 32) return;

	// 顶边恒 0：客户区已经被 WM_NCCALCSIZE 整体让到标题条下面了，渲染层铺满
	// 客户区就是「从标题条下沿开始」。全屏时 barH 是 0，客户区就是整窗，两边
	// 一致。宿主自己那条广播工具栏也在这个坐标系里，跟着一起让，不用单独摆。
	const int top = 0;

	int alive = 0;
	int wn = 0;
	HWND wantKid[4] = {};
	RECT wantRect[4] = {};
	for (int i = 0; i < n; ++i) {
		HWND kid = kids[i];
		if (!kid || !IsWindow(kid) || GetParent(kid) != hWnd) continue;
		++alive;
		RECT rc = {};
		if (!GetWindowRect(kid, &rc)) continue;
		POINT tl = { rc.left, rc.top };
		ScreenToClient(hWnd, &tl);
		const int kw = static_cast<int>(rc.right - rc.left);
		const int kh = static_cast<int>(rc.bottom - rc.top);
		// 渲染层铺满「标题条下面那一块」。窗口高度按「画面 + 标题条」算，所以
		// 客户区减掉 top 之后的高宽比就是画面本身的比例，宿主的自适应不用再
		// 上下留边，底下那条黑也就没有了。
		//
		// 反过来铺满整窗（含标题条那一截）时，客户区比例比画面高，宿主居中
		// 自适应只能上下留边：上面那条被标题条盖住，下面那条露在窗口底边。
		const int nw = cw - insetW[i];
		const int nh = ch - insetH[i] - top;
		if (nw < 32 || nh < 32) continue;
		// 画面整帧缩进客户区之后就不需要滚动了，滚动条留着只会压住右边和下边
		// 一条。这个函数在 WM_SIZE 之后跑，不在绘制里，改客户区不会引起重绘循环。
		if (GetWindowLongW(kid, GWL_STYLE) & (WS_HSCROLL | WS_VSCROLL))
			ShowScrollBar(kid, SB_BOTH, FALSE);
		// 有标题条时画面从它下面开始 —— 这一截由缩放负责（top=barH），
		// 渲染层本身铺满，底边永远和客户区底边对齐。
		wantKid[wn] = kid;
		wantRect[wn].left = tl.x;
		wantRect[wn].top = top;
		wantRect[wn].right = tl.x + nw;
		wantRect[wn].bottom = top + nh;
		++wn;
		if (nw == kw && nh == kh && tl.y == top) continue;
		WCHAR cls[48] = {};
		GetClassNameW(kid, cls, _countof(cls));
		VDebugLog(L"fit child parent=%p child=%p class=%s %dx%d -> %dx%d at %d,%d bar=%d",
			hWnd, kid, cls[0] ? cls : L"-", kw, kh, nw, nh, tl.x, top, barH);
	}

	// 宿主自己排在顶上的那条广播工具栏不在这里摆：它和渲染层一样用客户区坐标，
	// 客户区已经让到标题条下面了，它跟着走，我们既不用挪它，也不用压它的宽度。
	// （以前那版把两条都往下推、把工具栏压到客户区宽 —— 压完里面的按钮会被 MFC
	// 按新宽度重排，右边缺几个，用户看到的就是「控件被压坏了」。）

	// 先登记再摆：摆的过程会走子类，子类拿这张表当判据。不先写进去，自己这一次
	// 挪动也会被自己挡回来。
	AcquireSRWLockExclusive(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		for (int k = 0; k < _countof(wantKid); ++k) {
			g_eduTracked[i].kidWantSet[k] = (k < wn);
			if (k < wn) g_eduTracked[i].kidWant[k] = wantRect[k];
		}
		g_eduTracked[i].kidPinHits = 0;
		break;
	}
	ReleaseSRWLockExclusive(&g_eduWinLock);

	g_eduPermitMove = true;
	for (int i = 0; i < wn; ++i) {
		RECT now = {};
		if (!GetWindowRect(wantKid[i], &now)) continue;
		POINT tl = { now.left, now.top };
		ScreenToClient(hWnd, &tl);
		if (tl.x == wantRect[i].left && tl.y == wantRect[i].top
			&& now.right - now.left == wantRect[i].right - wantRect[i].left
			&& now.bottom - now.top == wantRect[i].bottom - wantRect[i].top)
			continue;
		raMoveWindow(wantKid[i], wantRect[i].left, wantRect[i].top,
			wantRect[i].right - wantRect[i].left, wantRect[i].bottom - wantRect[i].top, TRUE);
	}
	g_eduPermitMove = false;

	// 宿主把渲染窗口重建了（广播重启一次就会）：记下来的全成了死句柄，清空记录，
	// 让下一次全屏请求重新认一遍，免得后半场一直对着旧句柄摆尺寸。
	if (alive == 0) {
		AcquireSRWLockExclusive(&g_eduWinLock);
		for (int i = 0; i < _countof(g_eduTracked); ++i) {
			if (g_eduTracked[i].hwnd != hWnd) continue;
			SecureZeroMemory(g_eduTracked[i].kids, sizeof(g_eduTracked[i].kids));
			SecureZeroMemory(g_eduTracked[i].kidInsetW, sizeof(g_eduTracked[i].kidInsetW));
			SecureZeroMemory(g_eduTracked[i].kidInsetH, sizeof(g_eduTracked[i].kidInsetH));
			SecureZeroMemory(g_eduTracked[i].kidWant, sizeof(g_eduTracked[i].kidWant));
			SecureZeroMemory(g_eduTracked[i].kidWantSet, sizeof(g_eduTracked[i].kidWantSet));
			g_eduTracked[i].kidCount = 0;
			break;
		}
		ReleaseSRWLockExclusive(&g_eduWinLock);
		InterlockedExchange(&g_eduKidLive, 0);
	}
}

// 窗口化之后屏幕上还剩一块黑 —— 那不是桌面被藏了，多半是宿主自己另有一个
// 全屏窗口（黑底/遮罩）还铺在那儿。这里把它照下来：同进程、可见、尺寸超过
// 半屏的顶级窗口，类名/矩形/置顶状态一并记下。只读，不动任何窗口。
static void VEduDumpSiblings(HWND self)
{
	const DWORD pid = GetCurrentProcessId();
	int n = 0;
	for (HWND w = GetTopWindow(NULL); w && n < 16; w = GetWindow(w, GW_HWNDNEXT)) {
		DWORD wpid = 0;
		GetWindowThreadProcessId(w, &wpid);
		if (wpid != pid || w == self || !IsWindowVisible(w)) continue;
		RECT rc = {};
		if (!GetWindowRect(w, &rc)) continue;
		const int ww = static_cast<int>(rc.right - rc.left);
		const int wh = static_cast<int>(rc.bottom - rc.top);
		if (ww < screenWidth / 2 || wh < screenHeight / 2) continue;
		WCHAR cls[48] = {};
		WCHAR title[64] = {};
		GetClassNameW(w, cls, _countof(cls));
		VWindowTitle(w, title, _countof(title));
		VDebugLog(L"sibling win hwnd=%p class=%s %dx%d at %d,%d topmost=%d title=%s",
			w, cls[0] ? cls : L"-", ww, wh, static_cast<int>(rc.left), static_cast<int>(rc.top),
			(GetWindowLongW(w, GWL_EXSTYLE) & WS_EX_TOPMOST) ? 1 : 0,
			title[0] ? title : L"-");
		++n;
	}
}

// ===== 让宿主线程把该建的东西建出来 ==========================================
// 标题条是个子窗口，只能由窗口所属线程创建；拖动子类也只能从那个线程装。
// 可窗口化经常是巡查线程干的（宿主那次全屏请求没走钩子，或者被询问挡下之后
// 由 1.2 秒一次的巡查补救）：巡查能改样式、能改尺寸，建不了子窗口，于是窗口
// 变小了、标题条和边框一个没有 —— 用户看到的就是「边框没了」。
//
// 把这件事挂到窗口 API 上：宿主自己的布局定时器一直在 SetWindowPos/MoveWindow
// 它的窗口，只要它动一下，就在**它自己的线程**上把标题条和渲染层摆好。
// 节流 60ms，TLS 挡递归（摆子窗口时会再进 MoveWindow）。
static void VEduTickOnOwner(HWND hWnd)
{
	if (!loaded || !forceWindowed || !hWnd) return;
	if (g_eduPermitMove || g_eduUserSizing) return;
	HWND parent = hWnd;
	if (VEduIsRenderKid(hWnd)) parent = GetParent(hWnd);
	if (!parent || !VEduIsTracked(parent)) return;
	// 记录为全屏：标题条、渲染层都按整屏走，不再按窗口化那一套摆。
	if (VEduFullScreenAllowed(parent)) return;
	if (GetWindowThreadProcessId(parent, NULL) != GetCurrentThreadId()) return;
	static __declspec(thread) int s_inTick = 0;
	if (s_inTick) return;
	static volatile LONG s_lastTick = 0;
	const LONG now = static_cast<LONG>(GetTickCount());
	const LONG last = s_lastTick;
	if (now - last >= 0 && now - last < 60) return;
	InterlockedExchange(&s_lastTick, now);
	++s_inTick;
	VEduInstallDragProxy(parent);
	VEduFitRenderChildren(parent);
	--s_inTick;
}

// ===== 画面按窗口尺寸缩放 ====================================================
// 这里在 BitBlt 上补一刀：目标 DC 属于记录在案的渲染子窗口、且这一下是铺满客户区
// 的整帧贴图时，改成 StretchBlt（源是整幅帧，目标是客户区，让开标题条）。
// 其它 BitBlt（UI 绘制、局部刷新、双缓冲回贴）一律原样放行。
namespace GuardWindow {

// 没缩成的原因也留一条：宿主的整帧到底贴在哪个窗口上、多大一块，只有这条日志
// 说得清。没有它，画面没缩就只剩「不知道钩子找没找对地方」。
static bool VEduScaleSkipLog(const wchar_t* why, HWND wnd, HDC hdcSrc, int cx, int cy)
{
	// 小于这个尺寸的多半是宿主自己的界面绘制，记下来只会把有用的那几条挤掉。
	static volatile LONG s_n = 0;
	if ((cx < 200 || cy < 150) || InterlockedIncrement(&s_n) > 24) return false;
	WCHAR cls[48] = {};
	if (wnd) GetClassNameW(wnd, cls, _countof(cls));
	BITMAP bm = {};
	HGDIOBJ obj = hdcSrc ? GetCurrentObject(hdcSrc, OBJ_BITMAP) : NULL;
	if (obj) GetObjectW(obj, sizeof(bm), &bm);
	VDebugLog(L"scale skip reason=%s dst=%p class=%s blit=%dx%d src=%dx%d",
		why, wnd, cls[0] ? cls : L"-", cx, cy, (int)bm.bmWidth, (int)bm.bmHeight);
	return false;
}

// 自己做缩小，绕开 GDI 的通用缩放路径。
//
// 同一台机器上量出来的（1718x918 -> 779x584，目标是真实窗口 DC）：
//   1:1 BitBlt                0.9 ms     全屏时宿主走的就是这一条
//   StretchBlt, 32bpp 源      1.6 ms
//   StretchBlt, 16bpp 源     23.2 ms     GDI 逐像素转格式，慢一个数量级
//   自己采样 + 整块 BitBlt   0.4 ms      和 COLORONCOLOR 一样是删行删列
// 只做 32bpp：这一种逐像素比过，和 GDI 的输出一致（最大偏差 1，采样点差异）。
// 16/24bpp 的通道口径（555 还是 565）没实测对齐，颜色错了比慢更糟，原样交给 GDI。
static bool VEduFastScale(HDC hdcDest, int dx, int dy, int dw, int dh,
                          int sx, int sy, int sw, int sh,
                          const BYTE *srcBits, int srcW, int srcH, int srcBpp,
                          bool topDown)
{
	if (!hdcDest || !srcBits || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return false;
	if (srcBpp != 32) return false;
	if (srcW <= 0 || srcH <= 0 || sx < 0 || sy < 0) return false;
	if (sx + sw > srcW || sy + sh > srcH) return false;
	if (dw > 4096 || dh > 4096) return false;

	// 目标缓冲按尺寸缓存：每帧重建一张 1.8MB 的 DIB 也够呛。
	static SRWLOCK s_lock = SRWLOCK_INIT;
	static HDC s_dc = NULL;
	static HBITMAP s_bmp = NULL, s_oldBmp = NULL;
	static void *s_bits = NULL;
	static int s_w = 0, s_h = 0;
	static int s_map[4096];

	bool ok = false;
	AcquireSRWLockExclusive(&s_lock);
	if (s_w != dw || s_h != dh) {
		if (s_dc) {
			if (s_oldBmp) SelectObject(s_dc, s_oldBmp);
			if (s_bmp) DeleteObject(s_bmp);
			DeleteDC(s_dc);
			s_dc = NULL; s_bmp = NULL; s_oldBmp = NULL; s_bits = NULL;
		}
		BITMAPINFO bi = {};
		bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
		bi.bmiHeader.biWidth = dw;
		bi.bmiHeader.biHeight = -dh;          // 顶朝下：bits 第一行就是画面第一行
		bi.bmiHeader.biPlanes = 1;
		bi.bmiHeader.biBitCount = 32;
		bi.bmiHeader.biCompression = BI_RGB;
		s_dc = CreateCompatibleDC(NULL);
		if (s_dc) {
			s_bmp = CreateDIBSection(s_dc, &bi, DIB_RGB_COLORS, &s_bits, NULL, 0);
			if (s_bmp && s_bits) s_oldBmp = (HBITMAP)SelectObject(s_dc, s_bmp);
			else { DeleteObject(s_bmp); DeleteDC(s_dc); s_bmp = NULL; s_dc = NULL; s_bits = NULL; }
		}
		s_w = s_bits ? dw : 0;
		s_h = s_bits ? dh : 0;
	}
	if (s_bits && s_dc) {
		const int srcStride = srcW * 4;
		// 列映射只跟 dw/sw 有关，每趟重算也就几千次除法，比逐像素除便宜得多。
		for (int i = 0; i < dw; ++i) s_map[i] = (int)((long long)i * sw / dw);
		DWORD *dst = static_cast<DWORD*>(s_bits);
		for (int j = 0; j < dh; ++j) {
			const int row = sy + (int)((long long)j * sh / dh);
			// 源是 bottom-up（biHeight 为正）时，内存第一行是画面最后一行。
			const int memRow = topDown ? row : (srcH - 1 - row);
			const DWORD *srow = reinterpret_cast<const DWORD*>(srcBits + (size_t)memRow * srcStride) + sx;
			DWORD *drow = dst + (size_t)j * dw;
			for (int i = 0; i < dw; ++i) drow[i] = srow[s_map[i]];
		}
		ok = BitBlt(hdcDest, dx, dy, dw, dh, s_dc, 0, 0, SRCCOPY) != FALSE;
	}
	ReleaseSRWLockExclusive(&s_lock);
	return ok;
}

bool TryScaleRenderBlit(HDC hdcDest, int x, int y, int cx, int cy, HDC hdcSrc, int x1, int y1, DWORD rop)
{
	if (!forceWindowed || g_eduScaleOff || !hdcDest || !hdcSrc) return false;
	// 没有任何在册窗口时直接返回，不去碰 GDI。这条判据在每次 BitBlt 上都要付，
	// 所以只看两个原子量。
	if (g_eduKidLive <= 0 && g_eduTrackedLive <= 0) return false;
	if (rop != SRCCOPY || cx <= 0 || cy <= 0) return false;
	HWND wnd = WindowFromDC(hdcDest);
	// 内存 DC（双缓冲、离屏合成）没有窗口。这是最常见的一类，连日志都不写，
	// 否则我们自己缩完图回贴的那一下就会把日志额度吃光。
	if (!wnd) return false;
	const bool kid = VEduIsRenderKid(wnd);
	// 两种目标：宿主画在渲染子窗口上（极域），或者根本不用子窗口、直接画在
	// 广播窗口自己的客户区上（联想传奇）。后者以前被 g_eduKidLive 挡在门外。
	if (!kid && (!VEduIsTracked(wnd) || VEduFullScreenAllowed(wnd)))
		return VEduScaleSkipLog(L"not-kid", wnd, hdcSrc, cx, cy);
	// 记录为全屏：画面按整屏 1:1 画，缩了反而糊。
	if (VEduFullScreenAllowed(wnd))
		return VEduScaleSkipLog(L"full-mode", wnd, hdcSrc, cx, cy);

	RECT rcClient = {};
	if (!GetClientRect(wnd, &rcClient)) return false;
	const int cw = static_cast<int>(rcClient.right - rcClient.left);
	const int ch = static_cast<int>(rcClient.bottom - rcClient.top);
	if (cw < 64 || ch < 64) return false;

	BITMAP bm = {};
	HGDIOBJ obj = GetCurrentObject(hdcSrc, OBJ_BITMAP);
	if (!obj || GetObjectW(obj, sizeof(bm), &bm) != sizeof(bm)) return false;
	// 源是 DIB section 时我们手上就有像素指针，可以自己缩。GetObject 对普通 DDB
	// 传 DIBSECTION 只会返回 sizeof(BITMAP)，用返回值区分，别只看 bmBits。
	DIBSECTION ds = {};
	const bool srcDib = GetObjectW(obj, sizeof(ds), &ds) == sizeof(ds) && ds.dsBm.bmBits != NULL;
	// 位图本来就不比客户区大：宿主画的是自己的界面，原样放行。
	if (bm.bmWidth <= cw && bm.bmHeight <= ch)
		return VEduScaleSkipLog(L"fits", wnd, hdcSrc, cx, cy);

	// 顶边恒 0：客户区已经被 WM_NCCALCSIZE 让到标题条下面了，这个 DC 的原点
	// （客户区 DC 也好、我们偏过原点的整窗 DC 也好，见 hkGetWindowDC）就在标题条
	// 下沿，所以 (0,0) 起就是画面该在的地方，不用再让一截。
	const int top = 0;
	const int dh = ch - top;
	if (dh < 32) return false;

	// 宿主按 1:1 往这个窗口上贴画面：它的目标坐标和源位图坐标是**同一个坐标系**，
	// 都是画面的原始尺寸（1718×918）。所以只要把目标矩形按比例投进客户区就行。
	//
	// 以前这里只认「整幅铺满」的那一下，局部刷新原样放行 —— 于是每个脏矩形都按
	// 原大糊在左上角，下一帧整幅又缩放回来，屏幕上就是「一块原大」和「整幅缩放」
	// 来回闪。局部也必须一起投。
	const bool whole = (x == 0 && y == 0 && cx >= cw - 2 && cy >= ch - 2);
	int sx = 0, sy = 0, sw = bm.bmWidth, sh = bm.bmHeight;
	int dx = 0, dy = top, dw = cw, dh2 = dh;
	if (!whole) {
		// 源和目标不在同一个坐标（宿主做了滚动偏移）时不猜，交给它自己画。
		if (x1 != x || y1 != y)
			return VEduScaleSkipLog(L"shifted", wnd, hdcSrc, cx, cy);
		if (x < 0 || y < 0 || x + cx > bm.bmWidth + 2 || y + cy > bm.bmHeight + 2)
			return VEduScaleSkipLog(L"partial", wnd, hdcSrc, cx, cy);
		sx = x1;
		sy = y1;
		sw = cx;
		sh = cy;
		dx = MulDiv(x, cw, bm.bmWidth);
		dy = top + MulDiv(y, dh, bm.bmHeight);
		dw = MulDiv(cx, cw, bm.bmWidth);
		dh2 = MulDiv(cy, dh, bm.bmHeight);
		if (dw < 1) dw = 1;
		if (dh2 < 1) dh2 = 1;
		if (sx + sw > bm.bmWidth) sw = bm.bmWidth - sx;
		if (sy + sh > bm.bmHeight) sh = bm.bmHeight - sy;
		if (sw <= 0 || sh <= 0) return false;
	}

	// 源格式记一条：宿主给的是 DIB 还是 DDB、多少位、行序朝哪，一次上机就知道。
	static volatile LONG s_fmtLog = 0;
	if (InterlockedIncrement(&s_fmtLog) <= 4)
		VDebugLog(L"scale probe src=%s %dbpp comp=%lu topdown=%d %dx%d",
			srcDib ? L"dib" : L"ddb",
			srcDib ? (int)ds.dsBm.bmBitsPixel : (int)bm.bmBitsPixel,
			(unsigned long)(srcDib ? ds.dsBmih.biCompression : 0),
			srcDib && ds.dsBmih.biHeight < 0 ? 1 : 0,
			(int)bm.bmWidth, (int)bm.bmHeight);

	// 自己缩：32bpp 源比 GDI 快四倍，所以也不进下面的帧预算 —— 快到不需要限帧，
	// 限了反而让画面滞后。
	if (srcDib && VEduFastScale(hdcDest, dx, dy, dw, dh2, sx, sy, sw, sh,
	                            static_cast<const BYTE*>(ds.dsBm.bmBits),
	                            (int)bm.bmWidth, (int)bm.bmHeight, (int)ds.dsBm.bmBitsPixel,
	                            ds.dsBmih.biHeight < 0)) {
		static volatile LONG s_fastLog = 0;
		if (InterlockedIncrement(&s_fastLog) <= 8) {
			WCHAR cls[48] = {};
			GetClassNameW(wnd, cls, _countof(cls));
			VDebugLog(L"scale fast %dbpp class=%s src=%dx%d -> (%d,%d %dx%d) top=%d",
				(int)ds.dsBm.bmBitsPixel, cls[0] ? cls : L"-",
				(int)bm.bmWidth, (int)bm.bmHeight, dx, dy, dw, dh2, top);
		}
		return true;
	}

	// 帧预算。StretchBlt 是纯 CPU 的：1718x918 缩到 779x584 一次 30-200ms，而宿主
	// 一帧里不止贴一刀（整幅 + 若干脏矩形）。全做下来绘制线程被吃满，整台机器跟着卡。
	// 大块按目标尺寸限帧：正常 33ms（30fps 上限），连续几次超过 120ms 之后降到 200ms
	// （5fps）。被挡下的这一帧返回 true 但什么都不画 —— 窗口留着上一帧，画面滞一点，
	// 系统不卡。小块（脏矩形）开销只有零点几毫秒，不挡，否则画面会冻住不更新。
	static volatile LONG s_lastTick = 0;
	static volatile LONG s_lastCw = 0;
	static volatile LONG s_lastCh = 0;
	static volatile LONG s_slowCount = 0;
	static volatile LONG s_slowMode = 0;
	if (s_lastCw != cw || s_lastCh != ch) {
		// 目标尺寸变了（用户刚拖完边框）：从正常档重新试，别带着上次的降档。
		InterlockedExchange(&s_lastCw, cw);
		InterlockedExchange(&s_lastCh, ch);
		InterlockedExchange(&s_slowCount, 0);
		InterlockedExchange(&s_slowMode, 0);
	}
	const bool bigFrame = (cx >= cw / 2 && cy >= ch / 2);
	if (bigFrame) {
		const LONG nowTick = static_cast<LONG>(GetTickCount());
		const LONG frameGap = s_slowMode ? 200 : 33;
		if (nowTick - s_lastTick < frameGap) return true;
		InterlockedExchange(&s_lastTick, nowTick);
	}

	const int oldMode = SetStretchBltMode(hdcDest, COLORONCOLOR);
	const DWORD costStart = GetTickCount();
	const BOOL ok = faStretchBlt
		? faStretchBlt(hdcDest, dx, dy, dw, dh2, hdcSrc, sx, sy, sw, sh, SRCCOPY)
		: StretchBlt(hdcDest, dx, dy, dw, dh2, hdcSrc, sx, sy, sw, sh, SRCCOPY);
	SetStretchBltMode(hdcDest, oldMode);
	const DWORD costMs = GetTickCount() - costStart;
	// 一帧超过 120ms 连着三次就降档（5fps），**不再永久关掉缩放** —— 以前那版一熔断
	// 就再也没画面缩放，用户看到的就是「开头缩了，后面不缩了」。
	if (costMs > 120) {
		if (InterlockedIncrement(&s_slowCount) >= 3 && !s_slowMode) {
			InterlockedExchange(&s_slowMode, 1);
			VDebugLog(L"scale slow: %lums per frame, 降到 5fps", costMs);
		}
	}
	else if (costMs < 40) {
		InterlockedExchange(&s_slowCount, 0);
	}
	static volatile LONG s_log = 0;
	if (InterlockedIncrement(&s_log) <= 24) {
		WCHAR cls[48] = {};
		GetClassNameW(wnd, cls, _countof(cls));
		VDebugLog(L"scale blit dest=%p class=%s src=%dx%d (%d,%d %dx%d) -> (%d,%d %dx%d) top=%d cost=%lums ok=%d",
			wnd, cls[0] ? cls : L"-", (int)bm.bmWidth, (int)bm.bmHeight,
			sx, sy, sw, sh, dx, dy, dw, dh2, top, costMs, (int)ok);
	}
	return ok != FALSE;
}

// 同一件事的另一条入口：宿主不建内存 DC，把解码好的像素直接糊到窗口 DC 上。
//
// 联想传奇的 Student.exe 就是这样 —— 窗口里一个子窗口都没有（日志里 `shrink note`
// 之后一条 `child of` 也没有），BitBlt 钩子装上了却一次都命中不了。只认整帧：
// 局部块既可能是脏矩形、也可能是光标或水印，猜错就把画面撕开，原样放行更安全。
bool TryScaleRenderDib(HDC hdcDest, int x, int y, int cx, int cy,
                       const void *bits, const BITMAPINFO *bmi, UINT usage, DWORD rop)
{
	if (!forceWindowed || g_eduScaleOff || !hdcDest || !bits || !bmi) return false;
	if (g_eduKidLive <= 0 && g_eduTrackedLive <= 0) return false;
	const LONG fw = bmi->bmiHeader.biWidth;
	const LONG fhRaw = bmi->bmiHeader.biHeight;
	const LONG fh = fhRaw < 0 ? -fhRaw : fhRaw;
	if (fw <= 0 || fh <= 0 || cx <= 0 || cy <= 0) return false;

	HWND wnd = WindowFromDC(hdcDest);
	if (!wnd) return false;                       // 内存 DC，最常见，别记
	const bool kid = VEduIsRenderKid(wnd);
	if (!kid && !VEduIsTracked(wnd)) return false;

	RECT rcClient = {};
	if (!GetClientRect(wnd, &rcClient)) return false;
	const int cw = static_cast<int>(rcClient.right - rcClient.left);
	const int ch = static_cast<int>(rcClient.bottom - rcClient.top);
	if (cw < 64 || ch < 64) return false;
	// 图本来就不比客户区大：宿主在画自己的界面，原样放行。
	if (fw <= cw && fh <= ch) return false;
	// 只认整帧。
	if (x != 0 || y != 0 || cx < fw - 2 || cy < fh - 2)
		return VEduScaleSkipLog(L"dib-partial", wnd, NULL, cx, cy);

	// 同 TryScaleRenderBlit：客户区原点已经在标题条下沿，顶边不用再让。
	const int top = 0;
	const int dh = ch - top;
	if (dh < 32) return false;

	const int bpp = bmi->bmiHeader.biBitCount;
	if (VEduFastScale(hdcDest, 0, top, cw, dh, 0, 0, fw, fh,
	                  static_cast<const BYTE*>(bits), fw, fh, bpp, fhRaw < 0)) {
		static volatile LONG s_fast = 0;
		if (InterlockedIncrement(&s_fast) <= 8) {
			WCHAR cls[48] = {};
			GetClassNameW(wnd, cls, _countof(cls));
			VDebugLog(L"scale dib %dbpp class=%s src=%ldx%ld -> (%d,%d %dx%d) top=%d",
				bpp, cls[0] ? cls : L"-", fw, fh, 0, top, cw, dh, top);
		}
		return true;
	}
	// 不是 32bpp（解码器多半给 24bpp）：交给 GDI 缩，慢一点但格式不用猜。
	// 这条路是纯 CPU 的，一帧几十毫秒；帧率一高就把宿主 UI 线程吃满
	// （「注入之后很卡」那次就是这么来的）。照 BitBlt 那条的规矩限帧：
	// 连续超 120ms 就降到 5fps，被挡下的这帧什么都不画，窗口留着上一帧。
	if (!faStretchDIBits) return false;
	static volatile LONG s_last = 0;
	static volatile LONG s_slow = 0;
	const LONG nowTick = static_cast<LONG>(GetTickCount());
	if (s_slow && nowTick - s_last < 200) return true;
	InterlockedExchange(&s_last, nowTick);
	const DWORD costStart = GetTickCount();
	const int drawn = faStretchDIBits(hdcDest, 0, top, cw, dh, 0, 0, fw, fh, bits, bmi, usage, SRCCOPY);
	const DWORD costMs = GetTickCount() - costStart;
	if (costMs > 120) {
		InterlockedExchange(&s_slow, 1);
	}
	else if (costMs < 40) {
		InterlockedExchange(&s_slow, 0);
	}
	static volatile LONG s_gdi = 0;
	if (InterlockedIncrement(&s_gdi) <= 8) {
		WCHAR cls[48] = {};
		GetClassNameW(wnd, cls, _countof(cls));
		VDebugLog(L"scale dib-gdi %dbpp class=%s src=%ldx%ld -> (%d,%d %dx%d) cost=%lums m=%d",
			bpp, cls[0] ? cls : L"-", fw, fh, 0, top, cw, dh, costMs, (int)s_slow);
	}
	return drawn > 0;
}
}   // namespace GuardWindow

static void VEduDropTopmost(HWND hWnd)
{
	if ((GetWindowLongW(hWnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) return;
	if (raSetWindowPos)
		raSetWindowPos(hWnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

// 窗口化之后默认普通置顶：小窗压得住底下那层黑底和别的窗口。铺满整块监视器的
// 那一层（黑底、遮罩、还没改小的广播层）反而要摘 —— 它一置顶就盖到小窗上面。
//
// 判据只看几何，不看窗口标题、不看是哪个产品。以前这里是
// `return !VIsWindowGb(hWnd)`，等于「极域的广播窗口例外」，同样的铺满窗口换个
// 产品名就走到另一条路上；一个窗口该不该置顶是它的大小和行为决定的。
//
// becomingWindowed：调用点马上要把这个窗口改成小窗，此刻它还是整屏，几何判会
// 判反，直接按小窗算。
//
// 用户关掉「窗口化时保留置顶」（blockTopmost）时全部摘；询问框开着的那几秒也
// 全部摘，否则宿主趁这段时间再置顶一次，框就被压到广播层后面去了。
static bool VEduWindowedDropTopmost(HWND hWnd, bool becomingWindowed = false)
{
	// 别人的窗口连置顶都不该由我们改：宿主碰 Progman 的时候，这里差点
	// 把桌面的 WS_EX_TOPMOST 也一起处理了。
	if (!VEduIsOwnWindow(hWnd)) return false;
	if (g_eduAsking || blockTopmost) return true;
	// 用户在菜单里点过置顶开关：按他点的，宿主后面再改也按这条纠回来。
	const int top = VEduTopModeOf(hWnd);
	if (top == kEduTopOn) return false;
	if (top == kEduTopOff) return true;
	// 记录为全屏：这是用户要的前景窗口，铺满也不摘它的置顶。
	// 铺满就摘那条只对背景层（黑底、遮罩）成立 —— 它们没有记录，走下面的几何判。
	if (VEduFullScreenAllowed(hWnd)) return false;
	if (becomingWindowed) return false;
	RECT rc = {};
	if (!GetWindowRect(hWnd, &rc)) return false;
	return VEduCoversMonitor(hWnd, static_cast<int>(rc.right - rc.left),
		static_cast<int>(rc.bottom - rc.top));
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

// 训练器自己建的窗口：背景板 `DzjsTrainerEduBackdrop`、标题条
// `DzjsTrainerEduCaption`。它们和宿主窗口同一个进程，所以 `VEduIsOwnWindow`
// 把它们一律当成「宿主的窗口」，全屏判据、样式校正、置顶裁决全都会落到它们身上。
//
// 这在日志里有过一次完整的现场：壁纸垫片被铺到 1718x918 → 巡查判它全屏 →
// 弹框问「『DzjsTrainerEduBackdrop』请求铺满整个屏幕」→ 三分钟后用户点了「否」→
// 垫片缩成 1093x614 并长出标题条，窗口外面又变成一片黑。
//
// 判据只按类名前缀，不维护清单：以后再加自绘窗口不用回来改这里。
static bool VEduIsTrainerWindow(HWND hWnd)
{
	if (!hWnd) return false;
	// 钩子自己在宿主进程里建的对话框没有 DzjsTrainer 类名前缀：假桌面铺满整屏
	// （尺寸=屏幕，位置在屏幕外），只按类名认不出来，会被当成广播窗口窗口化后挪到
	// 屏幕中间，变成用户看到的「白色无内容广播窗口」；消息中心和背景板同理。
	// 这三个按句柄直接排除，别让窗口化判据落到训练器自己的窗口上。
	if (hWnd == fakeDesktopWindow || hWnd == hWndMsgCenter || hWnd == g_eduBackdrop) return true;
	WCHAR cls[64] = {};
	if (!GetClassNameW(hWnd, cls, _countof(cls))) return false;
	static const wchar_t kPrefix[] = L"DzjsTrainer";
	const int n = _countof(kPrefix) - 1;
	return wcsncmp(cls, kPrefix, n) == 0;
}

// shell 的这几块表面：桌面、壁纸层、图标视图、任务栏。它们不属于任何应用，
// 隐藏掉只会让屏幕上缺一块 —— 谁来隐藏都没有正当理由。
static bool VEduIsShellSurface(HWND hWnd)
{
	if (!hWnd) return false;
	WCHAR cls[64] = {};
	if (!GetClassNameW(hWnd, cls, _countof(cls))) return false;
	static const wchar_t* const kCls[] = {
		L"Progman", L"WorkerW", L"SHELLDLL_DefView",
		L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
		// Veyon 的 setStartMenuState(false) 还会藏开始菜单。老版（Win10 之前的
		// 那套开始菜单宿主）类名是 DV2ControlHost，专用，直接认。
		L"DV2ControlHost",
	};
	for (int i = 0; i < _countof(kCls); ++i)
		if (wcscmp(cls, kCls[i]) == 0) return true;
	// UWP 那版开始菜单的类名（Windows.UI.Core.CoreWindow）是所有 UWP 窗口共用的，
	// 照类名一把抓等于不让任何 UWP 窗口被藏 —— 只认标题是 "Start" 的那一个，
	// 和 Veyon 自己 FindWindow(类名, L"Start") 拿到的是同一个窗口。
	// 用 FindWindow 而不是 GetWindowText：后者对别人的窗口是一次 SendMessage，
	// 被藏着的开始菜单要是不处理消息，宿主的 UI 线程就卡在这儿了。
	if (wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
		HWND startMenu = FindWindowW(L"Windows.UI.Core.CoreWindow", L"Start");
		if (startMenu && startMenu == hWnd) return true;
	}
	return false;
}

// ===== 极域专项：整屏请求在请求阶段就改写 ====================================
//
// 早期版本对极域是**单独一条路**：hkSetWindowPos 一进来就判
// `x == 0 && y == 0 && cx == screenWidth && cy == screenHeight`，命中就把尺寸改写
// 掉（认不出来的窗口干脆整条吞掉），宿主窗口从头到尾没到过整屏。后来通用化，这条
// 被并进 VEduShouldWindow 那一串判据里：要「看得见」、要「标题像广播」。极域恰好是
// 先把窗口藏着按整屏摆好、最后才 show，标题也常常是摆完才写 —— 判据一条都不成立，
// 整屏请求原样执行，它那套「铺满屏幕就锁键鼠」就跑完了；等我们在 show 之前把窗口
// 缩到 70%，画面是小窗，键盘已经锁死。这就是「全屏被窗口化时键盘还能锁住」。
//
// 所以把老路单独加回来，判据只认「谁在请求」「请求的是什么」：
//   * 本进程的顶层窗口；桌面、任务栏、训练器自己建的窗口不算；
//   * 请求是 (0,0,整屏) —— 极域的全屏就是这个写法，别的窗口极少这么摆；
//   * 黑屏窗口（BlackScreen Window）除外，那块本来就该铺满整屏；
//   * 记录里是「全屏」的除外（用户点过右键菜单里的「全屏」）；
//   * 开着询问模式时不算，那一档要让框有位置。
// 命中之后走的是和通用路径同一套改写（VEduForceWindowed），区别只在判据不再看
// 可见性和标题 —— 早期版本靠「吞掉请求」换来的效果，现在靠「请求阶段改小」拿到，
// 画面不会像吞请求那样整块黑掉。
static bool VEduJiYuFullScreenRequest(HWND hWnd, int x, int y, int cx, int cy, bool sizeChanges)
{
	if (!loaded || !forceWindowed || !hWnd) return false;
	if (askFullScreen) return false;
	if (!sizeChanges || cx <= 0 || cy <= 0) return false;
	if (VEduFullScreenAllowed(hWnd)) return false;
	if (!VEduIsOwnWindow(hWnd) || VEduIsTrainerWindow(hWnd) || VEduIsShellSurface(hWnd)) return false;
	if (GetWindowLongW(hWnd, GWL_STYLE) & WS_CHILD) return false;
	if (VIsWindowHp(hWnd)) return false;
	// 极域写的就是 (0,0)。留 2 像素给 DPI 取整，别的坐标一律不当全屏请求。
	if (x > 2 || y > 2) return false;
	if (!VEduCoversMonitor(hWnd, cx, cy)) return false;

	// 认人两条：主程序登记过的极域窗口，或者标题已经是广播/演示/共享。
	// 两条都不中、但窗口还藏着的，也按极域算 —— 「先摆尺寸、再露脸」正是它那一步，
	// 这个时刻标题往往还没写上去。早期版本在这里是直接吞掉，我们只改小。
	const bool known = VIsInIllegalWindows(hWnd) || VIsWindowGb(hWnd);
	const bool hidden = !IsWindowVisible(hWnd);
	if (!known && !hidden) return false;
	static volatile LONG s_n = 0;
	if (InterlockedIncrement(&s_n) <= 12) {
		WCHAR cls[48] = {};
		VEduClassNameOf(hWnd, cls, _countof(cls));
		VRecordBlock(L"SetWindowPos", L"jiyu-fullscreen %s hwnd=%p %dx%d known=%d hidden=%d",
			cls[0] ? cls : L"-", hWnd, cx, cy, known ? 1 : 0, hidden ? 1 : 0);
	}
	return true;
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

// ===== 窗口化之后，露出来的那块必须是「桌面」，不能是个洞 =====================
//
// 电子教室开始广播时的套路都一样：把桌面那一层藏掉（有的直接 ShowWindow(Progman,
// SW_HIDE)，有的自建一层黑底顶上来），再把自己的全屏窗口压在上面。广播窗口铺满
// 整屏的时候看不出区别；被我们改小之后，露出来的那块**没有任何窗口负责绘制**，
// DWM 直接填黑 —— 探针在同一片区域取到 WindowFromPoint=NULL、像素=000000，就是
// 「桌面被藏了」的指纹。
//
// 这里不按产品、不按类名认（Progman/WorkerW 只是最常见的一种），只按三条通用
// 性质认：
//   1) 不是本进程的窗口 —— 宿主自己的黑底遮罩由巡查改小，不归这里管
//   2) 在 z 序上排在**被窗口化的那个窗口下面** —— 只有背景层才可能被它盖住，
//      上面的窗口不该因为这套逻辑被翻出来
//   3) 铺满整块监视器，而且当前是隐藏的
// 三条都满足就重新显示。类名和 pid 只写日志，不参与判断。
static void VEduRestoreBackdrop(HWND anchor)
{
	if (!loaded || !forceWindowed || !anchor || !IsWindow(anchor)) return;
	const DWORD selfPid = GetCurrentProcessId();
	int restored = 0;
	int walked = 0;
	// 沿着 z 序从锚点往下走（GW_HWNDNEXT = 更靠下）。桌面、壁纸层都在这一侧。
	for (HWND w = GetWindow(anchor, GW_HWNDNEXT); w && walked < 96 && restored < 4;
		w = GetWindow(w, GW_HWNDNEXT)) {
		++walked;
		if (GetAncestor(w, GA_ROOT) != w) continue;
		DWORD pid = 0;
		GetWindowThreadProcessId(w, &pid);
		if (pid == selfPid) continue;
		if (IsWindowVisible(w)) continue;
		// 有属主的窗口是对话框/托盘一类的附属窗口，不是背景层。
		if (GetWindow(w, GW_OWNER)) continue;
		RECT rc = {};
		if (!GetWindowRect(w, &rc)) continue;
		const int ww = static_cast<int>(rc.right - rc.left);
		const int wh = static_cast<int>(rc.bottom - rc.top);
		if (!VEduCoversMonitor(w, ww, wh)) continue;
		// 异步版：跨进程 show 不等对方的线程，别把巡查卡在这儿。
		if (faShowWindowAsync) faShowWindowAsync(w, SW_SHOWNOACTIVATE);
		else ShowWindowAsync(w, SW_SHOWNOACTIVATE);
		++restored;
		static volatile LONG s_n = 0;
		if (InterlockedIncrement(&s_n) <= 16) {
			WCHAR cls[64] = L"-";
			GetClassNameW(w, cls, _countof(cls));
			VDebugLog(L"backdrop restore hwnd=%p class=%s pid=%lu rect=%d,%d %dx%d",
				w, cls, pid, static_cast<int>(rc.left), static_cast<int>(rc.top), ww, wh);
		}
	}
}

// 宿主想把别人的窗口藏掉时，先过这一道。判据同样不看产品：铺满整块监视器的
// 别人的窗口，藏掉之后屏幕上就是一个没人绘制的洞，没有正当理由。
// shell 那几块表面（桌面、壁纸层、任务栏）即使不是整屏也不许藏。
static bool VEduShouldBlockHide(HWND hWnd)
{
	if (!hWnd || VEduIsOwnWindow(hWnd)) return false;
	if (VEduIsShellSurface(hWnd)) return true;
	RECT rc = {};
	if (!GetWindowRect(hWnd, &rc)) return false;
	return VEduCoversMonitor(hWnd, static_cast<int>(rc.right - rc.left),
		static_cast<int>(rc.bottom - rc.top));
}

// ===== 最后一道保险：没人画的那块，我们自己画壁纸 ===========================
//
// 上面那条「把被藏起来的背景层放出来」能覆盖绝大多数产品。但总有人不走这条路：
// 把桌面那一层直接销毁、换一张纯黑壁纸、或者压根不是用窗口藏起来的。屏幕剩下
// 的那块还是会黑。
//
// 这里兜底：探到「窗口外面那块既没有窗口、又是纯黑」，就在 z 序最底下放一个自己
// 的窗口，用 PaintDesktop 把当前壁纸画上去。它永远垫在桌面下面 —— 桌面正常的
// 时候完全看不见，桌面没了的时候，用户看到的至少还是自己的壁纸。
static const wchar_t* const kEduBackdropClass = L"DzjsTrainerEduBackdrop";
static bool g_eduBackdropFailed = false;

static LRESULT CALLBACK VEduBackdropProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg) {
	case WM_ERASEBKGND: {
		HDC dc = reinterpret_cast<HDC>(wParam);
		if (dc && PaintDesktop(dc)) return 1;
		RECT rc = {};
		GetClientRect(hWnd, &rc);
		FillRect(dc, &rc, reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
		return 1;
	}
	case WM_NCHITTEST:
		return HTTRANSPARENT;      // 点击穿过去，别挡住桌面上的东西
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;
	case WM_DISPLAYCHANGE:
		InvalidateRect(hWnd, NULL, TRUE);
		return 0;
	default:
		break;
	}
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// 窗口外面那块是不是「没人画」：没有窗口，而且像素是纯黑。
// WindowFromPoint 会跳过隐藏窗口和 WS_EX_TRANSPARENT 的窗口，所以我们自己那层
// 壁纸不会让它误判成「有人画」。
static bool VEduBackdropHole(HWND anchor)
{
	RECT rc = {};
	if (!GetWindowRect(anchor, &rc)) return false;
	MONITORINFO mi = { sizeof(mi) };
	HMONITOR mon = MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST);
	if (!mon || !GetMonitorInfoW(mon, &mi)) return false;
	POINT pt = { rc.left - 12, (rc.top + rc.bottom) / 2 };
	if (pt.x < mi.rcMonitor.left + 2) {
		pt.x = rc.right + 12;
		if (pt.x > mi.rcMonitor.right - 2) return false;   // 窗口已经占满整块屏
	}
	if (pt.y < mi.rcMonitor.top + 2 || pt.y > mi.rcMonitor.bottom - 2) return false;
	// 垫片自己铺在那儿：那块空是我们补的，直接算「洞还在」。
	// 不这么判的话会自己骗自己：先把垫片判成「有窗口在画」→ 收起来 → 屏上又黑 →
	// 下一趟再铺回去。探测频次是每秒一次，用户看到的就是背景一闪一闪，像桌面
	// 加载到一半又缩回去了。
	HWND under = WindowFromPoint(pt);
	if (under && under == g_eduBackdrop) return true;
	if (under) return false;                                // 有窗口在画，不是洞
	HDC dc = GetDC(NULL);
	if (!dc) return false;
	const COLORREF c = GetPixel(dc, pt.x, pt.y);
	ReleaseDC(NULL, dc);
	if (c == CLR_INVALID) return false;
	return (c & 0xFFFFFF) == 0;
}

static void VEduHideBackdrop()
{
	if (!g_eduBackdrop || !IsWindow(g_eduBackdrop) || !IsWindowVisible(g_eduBackdrop)) return;
	// 直通：hide 不会触发询问，但没必要让隐藏这件事在钩子里再走一遍判据。
	if (faShowWindow) faShowWindow(g_eduBackdrop, SW_HIDE);
	else ShowWindow(g_eduBackdrop, SW_HIDE);
}

// 卸载前必须处理掉：窗口过程在本 DLL 里，句柄留着不销毁，宿主下一次给它发消息
// 就跳到已释放的代码上。自己的线程直接销毁，别的线程投一条 WM_CLOSE。
static void VEduResetBackdrop()
{
	if (!g_eduBackdrop) return;
	if (!IsWindow(g_eduBackdrop)) { g_eduBackdrop = NULL; return; }
	if (GetWindowThreadProcessId(g_eduBackdrop, NULL) == GetCurrentThreadId())
		DestroyWindow(g_eduBackdrop);
	else
		PostMessageW(g_eduBackdrop, WM_CLOSE, 0, 0);
	g_eduBackdrop = NULL;
}

static void VEduEnsureBackdrop(HWND anchor)
{
	if (!loaded || !forceWindowed || !anchor) { VEduHideBackdrop(); return; }
	// 建窗口只能在自己的线程上做，判据同标题条。
	if (g_eduUiThread == 0 || GetCurrentThreadId() != g_eduUiThread) return;
	static volatile LONG s_holeSeen = 0;
	if (!VEduBackdropHole(anchor)) {
		InterlockedExchange(&s_holeSeen, 0);
		// 已经铺出去的那块不因为「这一趟不黑了」就收：多半就是它自己补上的。
		// 收掉的下一趟立刻又黑回来，看起来就是背景在闪。
		if (!g_eduBackdrop || !IsWindow(g_eduBackdrop) || !IsWindowVisible(g_eduBackdrop))
			VEduHideBackdrop();
		return;
	}
	// 上一趟刚把背景层放出来，异步 show 还没落到屏幕上，这一趟看到的黑不算数。
	// 连着一趟还黑，才自己铺壁纸。
	const bool exists = g_eduBackdrop && IsWindow(g_eduBackdrop);
	if (!exists && InterlockedIncrement(&s_holeSeen) < 2) return;

	if (!g_eduBackdrop || !IsWindow(g_eduBackdrop)) {
		if (g_eduBackdropFailed) return;
		static bool clsReady = false;
		if (!clsReady) {
			WNDCLASSEXW wc = { sizeof(wc) };
			wc.style = CS_HREDRAW | CS_VREDRAW;
			wc.lpfnWndProc = VEduBackdropProc;
			wc.hInstance = hInst;
			wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
			wc.lpszClassName = kEduBackdropClass;
			if (RegisterClassExW(&wc)) clsReady = true;
			else if (GetLastError() == ERROR_CLASS_ALREADY_EXISTS) clsReady = true;
		}
		if (!clsReady) { g_eduBackdropFailed = true; return; }
		g_eduBackdrop = CreateWindowExW(
			WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED,
			kEduBackdropClass, L"", WS_POPUP, 0, 0, 0, 0, NULL, NULL, hInst, NULL);
		if (!g_eduBackdrop) {
			g_eduBackdropFailed = true;
			VDebugLog(L"backdrop create failed err=%lu", GetLastError());
			return;
		}
		// 只有 WS_EX_TRANSPARENT 不够：跨进程点击不认 WM_NCHITTEST 返回的
		// HTTRANSPARENT，这块铺满整屏的壁纸会把桌面上的点击全吃掉（「点哪儿都
		// 没反应」）。加 WS_EX_LAYERED 之后系统在分层窗口上做命中测试，鼠标会
		// 直接穿到下面的桌面/图标去。
		SetLayeredWindowAttributes(g_eduBackdrop, 0, 255, LWA_ALPHA);
	}
	MONITORINFO mi = { sizeof(mi) };
	HMONITOR mon = MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST);
	if (!mon || !GetMonitorInfoW(mon, &mi)) return;
	// 走直通：这块垫片本来就是铺满整屏的，走自己的 SetWindowPos 钩子等于
	// 让全屏判据再判自己一次（询问框挂三分钟就是这么来的）。
	if (raSetWindowPos)
		raSetWindowPos(g_eduBackdrop, HWND_BOTTOM,
			mi.rcMonitor.left, mi.rcMonitor.top,
			mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
			SWP_NOACTIVATE | SWP_SHOWWINDOW);
	else
		SetWindowPos(g_eduBackdrop, HWND_BOTTOM,
			mi.rcMonitor.left, mi.rcMonitor.top,
			mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
			SWP_NOACTIVATE | SWP_SHOWWINDOW);
	// 垫到桌面（Progman）下面：桌面还在的时候它一点都看不见，桌面被藏起来的时候
	// 它就是那张壁纸。直接 HWND_BOTTOM 会跑到 Progman 上面，把图标盖掉。
	HWND prog = FindWindowW(L"Progman", NULL);
	if (prog && prog != g_eduBackdrop) {
		if (raSetWindowPos)
			raSetWindowPos(g_eduBackdrop, prog, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		else
			SetWindowPos(g_eduBackdrop, prog, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	InvalidateRect(g_eduBackdrop, NULL, TRUE);
	static volatile LONG s_n = 0;
	if (InterlockedIncrement(&s_n) <= 4)
		VDebugLog(L"backdrop shown hwnd=%p %dx%d", g_eduBackdrop,
			static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left),
			static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top));
}

// ===== 黑底诊断 =============================================================
//
// 「窗口化之后后面还是黑的」这类反馈，光看窗口树定不了案。黑的那块可能根本不是
// 窗口：广播软件开始广播前把壁纸换成纯黑图（屏广播产品最常见的手法）、explorer
// 桌面画了块底色、或者 DWM 自己填的底 —— 在截图上长得一模一样。
//
// 所以现场取三样一起写日志：
//   1) SPI_GETDESKWALLPAPER 的当前壁纸路径；路径里带产品名或者叫 black 就实锤了
//   2) 屏幕四角 + 两个四分之一处的 WindowFromPoint 归属。它跳过隐藏窗口和
//      WS_EX_TRANSPARENT，正好对上「屏幕上看得见的是谁」
//   3) 同几个点的像素值，确认那块真是纯黑而不是浅灰
//
// 只在窗口化之后探几趟（巡查那一趟宿主已经摆好并 show 过了），探满就停。
static volatile LONG g_probeRuns = 0;

static void VEduProbeBackdrop(const wchar_t* tag)
{
	const int sw = GetSystemMetrics(SM_CXSCREEN);
	const int sh = GetSystemMetrics(SM_CYSCREEN);
	if (sw <= 0 || sh <= 0) return;

	WCHAR wp[2 * MAX_PATH] = {};
	SystemParametersInfoW(SPI_GETDESKWALLPAPER, _countof(wp), wp, 0);
	VDebugLog(L"probe[%s] screen=%dx%d wallpaper=%s", tag, sw, sh, wp[0] ? wp : L"-");

	const POINT pts[6] = {
		{ sw / 2, sh > 24 ? 6 : 0 },
		{ 6, sh / 2 },
		{ sw - 6, sh / 2 },
		{ sw / 2, sh - 6 },
		{ sw / 4, sh / 4 },
		{ sw / 4, sh * 3 / 4 },
	};
	static const wchar_t* const names[6] = { L"top", L"left", L"right", L"bottom", L"tl", L"bl" };

	HDC dc = GetDC(NULL);
	for (int i = 0; i < 6; ++i) {
		HWND h = WindowFromPoint(pts[i]);
		WCHAR cls[48] = {};
		DWORD pid = 0;
		RECT rc = {};
		if (h) {
			GetClassNameW(h, cls, _countof(cls));
			GetWindowThreadProcessId(h, &pid);
			GetWindowRect(h, &rc);
		}
		const COLORREF c = dc ? GetPixel(dc, pts[i].x, pts[i].y) : CLR_INVALID;
		VDebugLog(L"probe[%s] %s (%d,%d) hwnd=%p class=%s pid=%lu rect=%d,%d %dx%d pixel=%06lX",
			tag, names[i], pts[i].x, pts[i].y, h, cls[0] ? cls : L"-", pid,
			rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
			c == CLR_INVALID ? 0xFFFFFFFFUL : static_cast<unsigned long>(c & 0xFFFFFF));
	}
	if (dc) ReleaseDC(NULL, dc);
}

// 有窗口被改成窗口化之后才探：没窗口化时屏幕本来就该是满满的，探了是噪声。
static void VEduProbeIfWindowed()
{
	if (g_probeRuns >= 3) return;
	bool any = false;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i)
		if (g_eduTracked[i].hwnd) { any = true; break; }
	ReleaseSRWLockShared(&g_eduWinLock);
	if (!any) return;
	if (InterlockedIncrement(&g_probeRuns) > 3) return;
	VEduProbeBackdrop(L"sweep");
}

// ===== 输入命中诊断 =========================================================
//
// 「窗口化之后桌面和任务栏点不动」和「后面那块是黑的」是两件事：黑是没人画，
// 点不动是有人挡着。挡着的那个常常是 layered + alpha=0 的窗口 —— 屏幕上一点
// 痕迹都没有，截图也拍不出来，只有 WindowFromPoint 知道是谁。这里窗口化之后
// 每 5 秒记一次：鼠标点、桌面固定点、任务栏中心各命中哪个窗口，宿主自己的
// 顶层窗口也列一遍。一次就能定位到底是谁在挡。
static void VEduLogHitPoint(const wchar_t* tag, POINT pt)
{
	HWND h = WindowFromPoint(pt);
	WCHAR cls[64] = L"-";
	DWORD pid = 0;
	LONG ex = 0;
	RECT rc = {};
	if (h) {
		GetClassNameW(h, cls, _countof(cls));
		GetWindowThreadProcessId(h, &pid);
		ex = GetWindowLongW(h, GWL_EXSTYLE);
		GetWindowRect(h, &rc);
	}
	VDebugLog(L"hit[%s] %d,%d hwnd=%p class=%s pid=%lu ex=0x%08X rect=%d,%d %dx%d",
		tag, pt.x, pt.y, h, cls, pid, ex, rc.left, rc.top,
		rc.right - rc.left, rc.bottom - rc.top);
}

struct VEduOwnDump {
	int n;
};

static BOOL CALLBACK VEduOwnDumpProc(HWND hWnd, LPARAM lp)
{
	__try {
		VEduOwnDump* c = reinterpret_cast<VEduOwnDump*>(lp);
		if (c->n >= 16) return FALSE;
		DWORD pid = 0;
		GetWindowThreadProcessId(hWnd, &pid);
		if (pid != GetCurrentProcessId()) return TRUE;
		if (GetAncestor(hWnd, GA_ROOT) != hWnd) return TRUE;
		RECT rc = {};
		GetWindowRect(hWnd, &rc);
		WCHAR cls[64] = L"-";
		GetClassNameW(hWnd, cls, _countof(cls));
		const LONG st = GetWindowLongW(hWnd, GWL_STYLE);
		const LONG ex = GetWindowLongW(hWnd, GWL_EXSTYLE);
		VDebugLog(L"ownwin hwnd=%p class=%s rect=%d,%d %dx%d vis=%d st=0x%08X ex=0x%08X",
			hWnd, cls, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
			IsWindowVisible(hWnd) ? 1 : 0, st, ex);
		++c->n;
	}
	__except (VEduGuardCaught(L"dumpown", GetExceptionInformation()),
		EXCEPTION_EXECUTE_HANDLER) {
	}
	return TRUE;
}

// ===== 放掉宿主窗口手里的鼠标捕获 ============================================
// Veyon 的演示窗口是全屏时建的 LockWidget，构造函数里 grabMouse() 就是 SetCapture。
// 我们把它改小之后 Qt 并不知道，不会 releaseMouse —— 于是那个小窗一直握着鼠标
// 捕获。鼠标消息不按命中测试走，而是全送进握着捕获的窗口：点桌面、点任务栏、
// 点别的窗口，全都落到演示窗口里（它 viewOnly 直接丢），屏幕上找不出任何挡着的
// 东西，表现就是「完全没有焦点、点哪儿都没反应」。ReleaseCapture 只放调用线程
// 自己的捕获，巡查线程和宿主 GUI 线程不是同一条，所以非本线程时借
// AttachThreadInput 挂过去再放（实测这样能让目标线程的捕获归零）。
static bool VEduReleaseCaptureOnThread(DWORD tid, HWND expect)
{
	if (!tid) return false;
	if (tid == GetCurrentThreadId()) {
		const HWND cap = GetCapture();
		if (!cap) return false;
		if (expect && cap != expect) return false;
		return ReleaseCapture() != FALSE;
	}
	GUITHREADINFO gi = { sizeof(gi) };
	if (!GetGUIThreadInfo(tid, &gi) || !gi.hwndCapture) return false;
	const HWND cap = gi.hwndCapture;
	if (expect && cap != expect) return false;
	// 附加输入前本线程得有自己的消息队列，否则 AttachThreadInput 直接失败。
	MSG msg;
	PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);
	if (!AttachThreadInput(GetCurrentThreadId(), tid, TRUE)) return false;
	const BOOL ok = ReleaseCapture();
	AttachThreadInput(GetCurrentThreadId(), tid, FALSE);
	return ok != FALSE;
}

// 只放「被我们窗口化的那个顶层宿主窗口自己抓着的」捕获：捕获落在它的子窗口上
// （用户正在拖我们装的标题条/拖动带）一律不碰，否则拖到一半捕获被抽走会断。
static bool VEduDropHostCapture(HWND hWnd, const WCHAR* where)
{
	if (!loaded || !forceWindowed || !hWnd || !IsWindow(hWnd)) return false;
	if (!VEduIsTracked(hWnd)) return false;
	if (VEduFullScreenAllowed(hWnd)) return false;
	if (g_eduCapDragValid || g_eduUserSizing) return false;
	DWORD pid = 0;
	const DWORD tid = GetWindowThreadProcessId(hWnd, &pid);
	if (!tid) return false;
	GUITHREADINFO gi = { sizeof(gi) };
	HWND cap = NULL;
	DWORD capTid = 0;
	if (GetGUIThreadInfo(tid, &gi) && gi.hwndCapture) {
		cap = gi.hwndCapture;
		capTid = tid;
	}
	if (!cap) {
		// 宿主也可能把窗口的输入挂到别的前台线程上，顺手看一眼那条线程。
		const HWND fg = GetForegroundWindow();
		const DWORD fgTid = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
		if (fgTid && fgTid != tid) {
			GUITHREADINFO fgi = { sizeof(fgi) };
			if (GetGUIThreadInfo(fgTid, &fgi) && fgi.hwndCapture) {
				cap = fgi.hwndCapture;
				capTid = fgTid;
			}
		}
	}
	if (!cap || cap != hWnd) return false;
	if (!VEduReleaseCaptureOnThread(capTid, cap)) return false;
	static volatile LONG s_n = 0;
	if (InterlockedIncrement(&s_n) <= 24)
		VDebugLog(L"capture released (%s) hwnd=%p tid=%lu",
			where ? where : L"-", hWnd, capTid);
	return true;
}

static void VEduProbeInput()
{
	if (!loaded || !forceWindowed) return;
	bool any = false;
	AcquireSRWLockShared(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i)
		if (g_eduTracked[i].hwnd) { any = true; break; }
	ReleaseSRWLockShared(&g_eduWinLock);
	if (!any) return;

	// 5 分钟窗口、每 5 秒一条，最多 30 条：够用户从容点几下桌面，也不会把日志
	// 刷满。「宿主自己的窗口清单」只在头三条里打 —— 它变不了，重复没意义。
	static ULONGLONG s_first = 0;
	static ULONGLONG s_last = 0;
	static volatile LONG s_runs = 0;
	const ULONGLONG now = GetTickCount64();
	if (s_first == 0) s_first = now;
	if (now - s_first > 300000) return;
	if (now - s_last < 5000) return;
	s_last = now;
	const LONG run = InterlockedIncrement(&s_runs);
	if (run > 30) return;

	HWND fg = GetForegroundWindow();
	WCHAR fcls[64] = L"-";
	DWORD fpid = 0;
	if (fg) {
		GetClassNameW(fg, fcls, _countof(fcls));
		GetWindowThreadProcessId(fg, &fpid);
	}
	POINT cur = {};
	GetCursorPos(&cur);
	VDebugLog(L"input fg=%p class=%s pid=%lu cursor=%d,%d",
		fg, fcls, fpid, cur.x, cur.y);
	VEduLogHitPoint(L"cursor", cur);

	MONITORINFO mi = { sizeof(mi) };
	HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
	if (mon && GetMonitorInfoW(mon, &mi)) {
		POINT desk = { mi.rcWork.left + 30, mi.rcWork.top + 30 };
		VEduLogHitPoint(L"desk-tl", desk);
		POINT desk2 = { mi.rcWork.left + 30, (mi.rcWork.top + mi.rcWork.bottom) / 2 };
		VEduLogHitPoint(L"desk-l", desk2);
	}
	HWND task = FindWindowW(L"Shell_TrayWnd", NULL);
	if (task) {
		RECT tr = {};
		if (GetWindowRect(task, &tr)) {
			POINT tp = { (tr.left + tr.right) / 2, (tr.top + tr.bottom) / 2 };
			VDebugLog(L"hit[taskbar-wnd] task=%p rect=%d,%d %dx%d",
				task, tr.left, tr.top, tr.right - tr.left, tr.bottom - tr.top);
			VEduLogHitPoint(L"taskbar", tp);
		}
	}

	// 前台线程的 capture / focus：SetCapture 没放开的话，鼠标消息全进那个窗口，
	// 点桌面和任务栏都到不了 —— 症状和「被遮罩挡住」一模一样，但没有任何窗口
	// 挡在上面。GetGUIThreadInfo 是唯一能在别的线程上读到它的办法。
	DWORD fgTid = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
	if (fgTid) {
		GUITHREADINFO gi = { sizeof(gi) };
		if (GetGUIThreadInfo(fgTid, &gi))
			VDebugLog(L"input gui tid=%lu capture=%p focus=%p active=%p",
				fgTid, gi.hwndCapture, gi.hwndFocus, gi.hwndActive);
	}

	VEduOwnDump dump = {};
	if (run <= 3) EnumWindows(VEduOwnDumpProc, reinterpret_cast<LPARAM>(&dump));
}

// 把一次全屏请求改写成窗口化请求。返回 true 表示已改写，调用方直接把新参数
// 交给原函数即可。fakeFull（用户主动开的「假全屏」）由调用方先行放行。
static bool VEduForceWindowed(HWND hWnd, int& x, int& y, int& cx, int& cy)
{
	if (!forceWindowed || !hWnd) return false;
	if (VEduIsTrainerWindow(hWnd)) return false;
	if (!VEduIsOwnWindow(hWnd)) {
		VEduNoteForeignFullScreen(hWnd, cx, cy);
		return false;
	}
	const int fromW = cx;
	const int fromH = cy;
	VEduEnsureResizable(hWnd);
	const bool dropTop = VEduWindowedDropTopmost(hWnd, true);
	if (dropTop) VEduDropTopmost(hWnd);
	VEduWindowedRect(hWnd, x, y, cx, cy);
	VEduTrackWindow(hWnd, cx, cy, fromW, fromH);
	// 参数是调用方即将拿去调 SetWindowPos 的，此刻窗口还铺满整屏 —— 正好认渲染层。
	VEduNoteRenderChildren(hWnd);
	// 摆到哪儿就钉在哪儿：宿主随后自己那次「回屏幕中央」的移动会被挡掉。
	// 这里窗口还是整屏尺寸，尺寸必须显式给 —— 交给 VEduSetPinnedPos 去量会量到
	// 旧的整屏大小，之后宿主想改成 70% 反而被钉成全屏。
	VEduSetPinnedRect(hWnd, x, y, cx, cy);

	if (VEduShouldLogWindowed(hWnd)) {
		WCHAR cls[48];
		VEduClassNameOf(hWnd, cls, _countof(cls));
		VDebugLog(L"windowed hwnd=%p class=%s %dx%d -> %dx%d (+caption/thickframe, topmost=%d)",
			hWnd, cls[0] ? cls : L"-", fromW, fromH, cx, cy, dropTop ? 0 : 1);
		VNotifyWindowed(hWnd, cls, fromW, fromH, cx, cy);
	}
	VEduDumpWindowTree();
	// 钩子那条路窗口化时也要解：宿主先装鼠标钩子、再发全屏请求是常见顺序，
	// 走到这儿的时候钩子已经挂上了。
	VReleaseBlockingInputHooks();
	// 键盘锁的另一半压在 TDKeybd 驱动里，钩子和 BlockInput 都够不着，只能借极域
	// 自己的解锁导出清一次。这里是所有「改小」路径的汇合点，放一处就全管上了；
	// 内部 2 秒节流，宿主线程不会被它拖住。
	VEnsureKeyboardUnlocked();
	return true;
}

// 把「加边框 + 置顶」这条规则也用在没有尺寸变化的请求上：宿主可能先把窗口
// 置顶、隔一会儿再改尺寸，只拦后一步的话中间那段时间窗口已经盖上去了。
static bool VEduNormalizeTopmost(HWND hWnd)
{
	if (!hWnd) return false;
	// 小窗默认保留置顶；铺满监视器的那一层、询问期间和关掉开关时才摘。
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
// 窗口化这条路上每一步都留一行。上一版日志正好断在「window style」之后，一行
// 都没有，只能靠猜是哪一步卡住/崩掉。这里不节流，但只记前 80 条，免得刷屏。
static void VEduShrinkBread(const wchar_t* step, HWND hWnd, int a = 0, int b = 0, int c = 0, int d = 0)
{
	static volatile LONG s_n = 0;
	if (InterlockedIncrement(&s_n) > 80) return;
	VDebugLog(L"shrink %s hwnd=%p %d,%d %dx%d", step, hWnd, a, b, c, d);
}

static bool VEduShrinkFullScreenWindow(HWND hWnd, bool allowAsk)
{
	if (!loaded || !forceWindowed || !hWnd) return false;
	// 记录里是全屏：巡查和 ShowWindow 两条兜底路径都不碰它。放在最前面，
	// 后面那些判据只对「记录为窗口化」的窗口有意义。
	if (VEduFullScreenAllowed(hWnd)) return false;
	// 用户正在拖边框：这一段的尺寸都是中间态，拉着拉着盖住监视器是过程而不是
	// 结果。巡查这时候插一手把窗口缩回去，等于把用户的拖动进度抹掉。
	if (g_eduUserSizing) return false;
	const LONG style = GetWindowLongW(hWnd, GWL_STYLE);
	if (style & WS_CHILD) return false;
	// 训练器自己建的窗口（壁纸垫片、标题条）不能窗口化：垫片本来就是铺满整屏
	// 用来兜住桌面那块黑的，把它改小等于把黑边又放回来。所有窗口化的路都汇到
	// 这里，所以判据放在这一层，钩子、巡查、ShowWindow 三条路一起挡住。
	if (VEduIsTrainerWindow(hWnd)) return false;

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
	// allowAsk 本身就是「这条路上可以问」的意思，不再看 IsWindowVisible：
	// 电子教室的广播窗口是藏着摆好尺寸、最后一下才 ShowWindow 的，ShowWindow
	// 发生在窗口变成可见之前 —— 拿可见性当门槛，问句永远不会弹出来。
	if (allowAsk && !g_eduAsking && askFullScreen
		&& VEduAskFullScreen(hWnd, fromW, fromH)) return false;

	int x = 0, y = 0, cx = 0, cy = 0;
	VEduWindowedRect(hWnd, x, y, cx, cy);
	VEduShrinkBread(L"rect", hWnd, x, y, cx, cy);
	VEduEnsureResizable(hWnd);
	VEduShrinkBread(L"style", hWnd);
	// 马上要改成小窗，按小窗算：铺满的那一截是改尺寸之前的状态。
	const bool dropTop = VEduWindowedDropTopmost(hWnd, true);
	if (dropTop) VEduDropTopmost(hWnd);
	VEduTrackWindow(hWnd, cx, cy, fromW, fromH);
	VEduShrinkBread(L"track", hWnd);
	// 趁窗口还是整屏，先把客户区里的渲染子窗口认下来；改完尺寸它们得跟着摆。
	VEduNoteRenderChildren(hWnd);
	VEduShrinkBread(L"note", hWnd);
	// 上一次拖动钉的位置必须在这里放开：这次挪窗口是我们自己的意思，
	// 不放开的话 WM_WINDOWPOSCHANGING 会把它按回旧坐标，窗口看着纹丝不动。
	VEduClearPinnedPos(hWnd);
	VEduShrinkBread(L"unpin", hWnd);
	BOOL moved = FALSE;
	SetLastError(0);
	// SWP_NOSENDCHANGING 是这里的关键：Qt 的窗口过程在 WM_WINDOWPOSCHANGING 里
	// 把 WINDOWPOS 的 cx/cy 改回「QWindow 认为的 geometry」，外部改小等于白改 ——
	// 位置能落下去，尺寸原样弹回整屏（Veyon 的 DemoClientWindow 就是这样）。
	// 跳过 CHANGING，Qt 只收 WM_WINDOWPOSCHANGED，它会把这时的真实矩形当成新
	// geometry 记下来，之后自己的布局也就按小窗算了。
	if (raSetWindowPos)
		moved = raSetWindowPos(hWnd, dropTop ? HWND_NOTOPMOST : HWND_TOPMOST, x, y, cx, cy,
			SWP_NOACTIVATE | SWP_NOSENDCHANGING);
	// 改完立刻读回来。这一条是为了分开两种「缩了没用」：调用本身失败（返回 0）、
	// 调用成功但尺寸没落到窗口上（最大化状态、被 DWM/Qt 顶回）。没有这条只能靠猜。
	{
		static volatile LONG s_v = 0;
		if (InterlockedIncrement(&s_v) <= 20) {
			RECT now = {};
			GetWindowRect(hWnd, &now);
			VDebugLog(L"shrink verify hwnd=%p want=%d,%d %dx%d ret=%d err=%lu got=%ld,%ld %ldx%ld zoom=%d st=0x%08lX",
				hWnd, x, y, cx, cy, moved, GetLastError(),
				now.left, now.top, now.right - now.left, now.bottom - now.top,
				IsZoomed(hWnd), GetWindowLongW(hWnd, GWL_STYLE));
		}
	}
	VEduShrinkBread(L"move", hWnd);
	VEduSetPinnedRect(hWnd, x, y, cx, cy);
	VEduShrinkBread(L"pin", hWnd);

	if (VEduShouldLogWindowed(hWnd)) {
		WCHAR cls[48];
		VEduClassNameOf(hWnd, cls, _countof(cls));
		VDebugLog(L"windowed (%s) hwnd=%p class=%s %dx%d -> %dx%d",
			allowAsk ? L"show" : L"sweep", hWnd, cls[0] ? cls : L"-", fromW, fromH, cx, cy);
		VNotifyWindowed(hWnd, cls, fromW, fromH, cx, cy);
	}
	// 窗口一变小于屏幕，原来被盖住的背景层就露出来了 —— 它要是被宿主藏过，那块
	// 就是纯黑。这里立刻把它放出来。
	VEduRestoreBackdrop(hWnd);
	// 同一时刻，宿主按全屏那套装上的鼠标键盘钩子还挂着：全屏时它们负责「锁住
	// 学生机」，现在窗口已经是小窗了还锁着，用户点桌面、点任务栏一律没反应，
	// 屏幕上却找不出任何挡着的东西。摘掉，并解开光标裁剪和输入封锁。
	VReleaseBlockingInputHooks();
	// 键盘那一半压在 TDKeybd 里，钩子够不着，得借极域自己的解锁导出（内部节流）。
	VEnsureKeyboardUnlocked();
	return true;
}

// ===== 被控窗口的右键菜单 ====================================================
// 窗口化之后，广播窗口原来那套菜单就够不着了：极域 4.0 只在自己左上角 60×20 的
// 那一小块认右键，别的产品干脆没有菜单。这里统一给被我们改过的窗口挂一个：
// 右键、Ctrl+左键都能弹，菜单里的动作一律绕开窗口钩子（`raSetWindowPos`），
// 否则点「全屏」会被自己的窗口化判据当场改回来。
enum {
	kEduMenuFull = 0x4A01,
	kEduMenuTopmost,
	kEduMenuSize,
	kEduMenuClose,
	kEduMenuHelp,
	kEduMenuSizeBase = 0x4A10,   // + 百分比
};

static const int kEduMenuPercents[] = { 40, 55, 70, 85 };
static HMENU g_eduMenu = NULL;
static HMENU g_eduMenuSize = NULL;

static void VEduMenuInit()
{
	if (g_eduMenu && g_eduMenuSize) return;
	g_eduMenu = CreatePopupMenu();
	g_eduMenuSize = CreatePopupMenu();
	if (!g_eduMenu || !g_eduMenuSize) return;
	AppendMenuW(g_eduMenu, MF_STRING, kEduMenuFull, L"全屏显示");
	AppendMenuW(g_eduMenu, MF_STRING, kEduMenuTopmost, L"窗口置顶");
	AppendMenuW(g_eduMenu, MF_SEPARATOR, 0, NULL);
	for (int i = 0; i < _countof(kEduMenuPercents); ++i) {
		WCHAR text[16];
		swprintf_s(text, L"%d%%", kEduMenuPercents[i]);
		AppendMenuW(g_eduMenuSize, MF_STRING, kEduMenuSizeBase + kEduMenuPercents[i], text);
	}
	AppendMenuW(g_eduMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(g_eduMenuSize), L"窗口大小");
	AppendMenuW(g_eduMenu, MF_SEPARATOR, 0, NULL);
	AppendMenuW(g_eduMenu, MF_STRING, kEduMenuClose, L"关闭广播窗口");
	AppendMenuW(g_eduMenu, MF_STRING, kEduMenuHelp, L"Dzjs Trainer 帮助");
}

// 窗口现在占工作区的百分之多少，用来在菜单里打勾。宽高各算一个取小的 ——
// 用户拉宽不拉高时窗口偏扁，按大的算会把「70%」勾到一个明显更小的窗口上。
static int VEduCurrentPercent(HWND hWnd)
{
	RECT rc = {};
	if (!GetWindowRect(hWnd, &rc)) return 0;
	MONITORINFO mi = { sizeof(mi) };
	HMONITOR mon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
	if (!mon || !GetMonitorInfoW(mon, &mi)) return 0;
	const int ww = static_cast<int>(mi.rcWork.right - mi.rcWork.left);
	const int wh = static_cast<int>(mi.rcWork.bottom - mi.rcWork.top);
	if (ww <= 0 || wh <= 0) return 0;
	const int pctW = static_cast<int>(static_cast<long long>(rc.right - rc.left) * 100 / ww);
	const int pctH = static_cast<int>(static_cast<long long>(rc.bottom - rc.top) * 100 / wh);
	return (pctW < pctH) ? pctW : pctH;
}

static void VEduMenuCommand(HWND hWnd, int cmd);

// 在屏幕坐标 pt 处弹菜单。返回 true 表示菜单确实弹了（调用方据此吞掉这次点击）。
static bool VEduShowMenuAt(HWND hWnd, POINT pt)
{
	if (!loaded || !forceWindowed || !hWnd || !IsWindow(hWnd)) return false;
	// 只管被我们改过的窗口。没动过的窗口右键该弹什么弹什么 —— 判据是「我们改过
	// 它没有」，不是「它是不是某个产品的广播窗口」。
	if (!VEduIsTracked(hWnd)) return false;
	VEduMenuInit();
	if (!g_eduMenu || !g_eduMenuSize) return false;

	// 同一次右键会被好几个入口看到：标题条、渲染子窗口、父窗口，谁先到谁弹。
	// TrackPopupMenu 在自己的模态循环里跑，第二个进来的会跟第一个抢焦点 ——
	// 屏幕上就是两个菜单叠着闪。这里只放第一个进来，后来的当「已经处理」返回，
	// 调用方就不会再把它交给宿主。
	static volatile LONG s_open = 0;
	// 单开闸只在菜单还开着时有效。宿主那边一有动作（激活、保活）菜单就关，
	// 紧接着同一按键的第二个入口又把它打开 —— 日志里同一坐标连着两条
	// `menu show`，间隔只有二十来毫秒。再加一道时间闸：400ms 内落点几乎相同
	// 的当同一次点击，直接吃掉。
	static ULONGLONG s_lastTick = 0;
	static POINT s_lastPt = { 0, 0 };
	const ULONGLONG nowTick = GetTickCount64();
	if (nowTick - s_lastTick < 400
		&& pt.x - s_lastPt.x <= 8 && s_lastPt.x - pt.x <= 8
		&& pt.y - s_lastPt.y <= 8 && s_lastPt.y - pt.y <= 8)
		return true;
	if (InterlockedCompareExchange(&s_open, 1, 0) != 0) return true;
	s_lastTick = nowTick;
	s_lastPt = pt;
	WCHAR showCls[48] = {};
	VEduClassNameOf(hWnd, showCls, _countof(showCls));
	static volatile LONG s_show = 0;
	if (InterlockedIncrement(&s_show) <= 24)
		VDebugLog(L"menu show hwnd=%p class=%s at %d,%d", hWnd, showCls[0] ? showCls : L"-", pt.x, pt.y);

	RECT rc = {};
	GetWindowRect(hWnd, &rc);
	const bool full = VEduCoversMonitor(hWnd,
		static_cast<int>(rc.right - rc.left), static_cast<int>(rc.bottom - rc.top));
	CheckMenuItem(g_eduMenu, kEduMenuFull, MF_BYCOMMAND | (full ? MF_CHECKED : MF_UNCHECKED));
	CheckMenuItem(g_eduMenu, kEduMenuTopmost, MF_BYCOMMAND |
		((GetWindowLongW(hWnd, GWL_EXSTYLE) & WS_EX_TOPMOST) ? MF_CHECKED : MF_UNCHECKED));

	const int pct = VEduCurrentPercent(hWnd);
	for (int i = 0; i < _countof(kEduMenuPercents); ++i) {
		const int p = kEduMenuPercents[i];
		const bool on = !full && pct > 0 && pct >= p - 4 && pct <= p + 4;
		CheckMenuItem(g_eduMenuSize, kEduMenuSizeBase + p,
			MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
	}

	// 菜单要挂在当前前台窗口上，不然点空白处不消失。
	// 走直通版本：hkSetForegroundWindow 对「窗口化且没记录成全屏」的窗口直接
	// 回 TRUE 不执行，菜单会因为抢不到前台而关不掉。
	if (raSetForegroundWindow) raSetForegroundWindow(hWnd);
	else SetForegroundWindow(hWnd);
	const ULONGLONG t0 = GetTickCount64();
	const int cmd = TrackPopupMenu(g_eduMenu,
		TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
		pt.x, pt.y, 0, hWnd, NULL);
	// 不补这一下，菜单关掉之后宿主的第一个点击会被吃掉。
	PostMessageW(hWnd, WM_NULL, 0, 0);
	InterlockedExchange(&s_open, 0);
	// 菜单如果只活了十几毫秒就回来，说明是被人抢了激活而不是用户关的 ——
	// 这条能把「菜单一闪就没」和「用户自己点了」分开。
	static volatile LONG s_done = 0;
	if (InterlockedIncrement(&s_done) <= 24)
		VDebugLog(L"menu done cmd=%d elapsedMs=%d", cmd, static_cast<int>(GetTickCount64() - t0));
	if (cmd) VEduMenuCommand(hWnd, cmd);
	return true;
}

static bool VEduToggleFullScreen(HWND hWnd)
{
	if (!hWnd || !IsWindow(hWnd)) return false;
	RECT rc = {};
	GetWindowRect(hWnd, &rc);
	const bool full = VEduCoversMonitor(hWnd,
		static_cast<int>(rc.right - rc.left), static_cast<int>(rc.bottom - rc.top));
	if (full) {
		// 从全屏回到窗口：记成窗口化，之后所有入口都按这一档办。
		VEduSetMode(hWnd, kEduModeWindowed);
		VEduShrinkFullScreenWindow(hWnd, false);
	}
	else {
		// 用户主动要全屏：记成全屏。之后巡查、钩子、ShowWindow 全部放行，
		// 不再需要「记住刚才答过什么」那种带有效期的临时状态。
		VEduSetMode(hWnd, kEduModeFull);
		// 全屏是用户自己的意思，钉住的位置先放开，否则这次移动会被自己挡回去。
		VEduClearPinnedPos(hWnd);
		MONITORINFO mi = { sizeof(mi) };
		HMONITOR mon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
		// 用户点过「取消置顶」就一直不置顶，没点过才给 TOPMOST。
		const bool noTop = (VEduTopModeOf(hWnd) == kEduTopOff);
		if (mon && GetMonitorInfoW(mon, &mi) && raSetWindowPos)
			raSetWindowPos(hWnd, noTop ? HWND_NOTOPMOST : HWND_TOPMOST,
				mi.rcMonitor.left, mi.rcMonitor.top,
				mi.rcMonitor.right - mi.rcMonitor.left,
				mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOACTIVATE);
	}
	VDebugLog(L"full toggle hwnd=%p -> %s", hWnd, full ? L"windowed" : L"full");
	// 标题条该收就收、该回来就回来，渲染层也要跟着重摆。
	PostMessageW(hWnd, VEduFitChildMsg(), 0, 0);
	return !full;
}

// 置顶开关也收成一处：右键菜单、宿主自己的系统菜单项、工具条按钮都调它。
// 记录表必须跟着改 —— 宿主下一帧把 WS_EX_TOPMOST 摘回去时，钩子要按记录纠回来。
static bool VEduToggleTopmost(HWND hWnd)
{
	if (!hWnd || !IsWindow(hWnd)) return false;
	const bool on = (GetWindowLongW(hWnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
	VEduSetTopMode(hWnd, on ? kEduTopOff : kEduTopOn);
	if (on) VEduDropTopmost(hWnd);
	else if (raSetWindowPos)
		raSetWindowPos(hWnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	VDebugLog(L"top toggle hwnd=%p -> %d", hWnd, on ? 0 : 1);
	return !on;
}

// 关窗口统一走这一条。直接投 WM_CLOSE 在极域这类产品上没反应：它的广播窗口
// 是学生端被动显示的，对 WM_CLOSE 不理，窗口还在，用户看到的就是「点了没动静」。
// WM_SYSCOMMAND / SC_CLOSE 才是「用户点标题栏 ×」那条标准路径，宿主自己接了
// 这个命令去做确认、停流、销毁。
//
// 同线程直接 SendMessage，异线程只投递 —— 宿主的 SC_CLOSE 处理里可能弹确认框，
// 从消息中心线程同步等它，整个巡查都会停在那一个框上。
// 关闭是不可逆的：窗口一销毁，Dzjs Trainer 没有能力把它叫回来，只能等宿主
// 重新发起广播。所以每次从菜单关都要先说清楚这一点，默认按钮落在「否」上。
// 菜单已经问过一次，宿主自己的 SC_CLOSE 处理不该再问第二遍 —— 记下这次
// 确认过的窗口，由 ConsumeCloseConfirm 取走。
static volatile PVOID g_eduCloseConfirmed = nullptr;

static void VEduRequestClose(HWND hWnd)
{
	if (!hWnd || !IsWindow(hWnd)) return;
	WCHAR cls[48] = {};
	VEduClassNameOf(hWnd, cls, _countof(cls));
	const INT_PTR answer = MessageBoxW(hWnd,
		L"关闭之后无法恢复。\n\n"
		L"Dzjs Trainer 没法把这个窗口再叫回来，要重新看到它，"
		L"只能重新开始课堂广播，或者重启教室软件。\n\n"
		L"确定要关闭吗？",
		L"Dzjs Trainer - 关闭广播窗口",
		MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST);
	if (answer != IDYES) {
		VDebugLog(L"close cancelled hwnd=%p class=%s", hWnd, cls[0] ? cls : L"-");
		return;
	}
	// 只给紧接着的那一次 SC_CLOSE 用，取走即清。
	InterlockedExchangePointer(&g_eduCloseConfirmed, hWnd);
	const bool sameThread = GetWindowThreadProcessId(hWnd, nullptr) == GetCurrentThreadId();
	if (sameThread) {
		SendMessageW(hWnd, WM_SYSCOMMAND, SC_CLOSE, 0);
		// 同线程拿得到结果：宿主不接这条命令，窗口才还在，这时候补一条 WM_CLOSE。
		if (IsWindow(hWnd)) PostMessageW(hWnd, WM_CLOSE, 0, 0);
	} else {
		// 跨线程只能投递，投出去就看不到结果，也别紧跟着补 WM_CLOSE：两条消息
		// 排进同一个队列，宿主在自己的确认框里点「否」时窗口还活着，那条
		// WM_CLOSE 照样把它关掉 —— 用户选了否却被关，比「点了没动静」更难解释。
		PostMessageW(hWnd, WM_SYSCOMMAND, SC_CLOSE, 0);
	}
	VDebugLog(L"close request hwnd=%p class=%s sameThread=%d alive=%d",
		hWnd, cls[0] ? cls : L"-", sameThread ? 1 : 0, IsWindow(hWnd) ? 1 : 0);
}

static void VEduMenuCommand(HWND hWnd, int cmd)
{
	if (!hWnd || !IsWindow(hWnd)) return;
	if (cmd == kEduMenuFull) {
		VEduToggleFullScreen(hWnd);
		return;
	}
	if (cmd == kEduMenuTopmost) {
		VEduToggleTopmost(hWnd);
		return;
	}
	if (cmd == kEduMenuClose) {
		VEduRequestClose(hWnd);
		return;
	}
	if (cmd == kEduMenuHelp) {
		VNotifyShowHelp();
		return;
	}
	if (cmd > kEduMenuSizeBase && cmd <= kEduMenuSizeBase + 100) {
		const int pct = cmd - kEduMenuSizeBase;
		WCHAR cls[48];
		VEduClassNameOf(hWnd, cls, _countof(cls));
		// 先记成窗口化。记录还停在全屏的话，钩子和巡查都会放行宿主的下一次
		// 保活撑满 —— 用户点完 70%，一秒后窗口又铺回去，看上去就是「调大小
		// 没用」。VEduToggleFullScreen 切窗口时也是先改记录再缩窗口。
		VEduSetMode(hWnd, kEduModeWindowed);
		// 按窗口类记住这个百分比，下次广播新建窗口时直接沿用。
		VEduRememberPercent(cls, pct);
		// 直通版本：这条 ShowWindow 是我们自己的动作，走钩子会被全屏判据
		// 当成宿主的新请求，多问一句「请求铺满整个屏幕」。
		if (IsZoomed(hWnd)) {
			if (faShowWindow) faShowWindow(hWnd, SW_RESTORE);
			else ShowWindow(hWnd, SW_RESTORE);
		}
		int x = 0, y = 0, cx = 0, cy = 0;
		VEduWindowedRect(hWnd, x, y, cx, cy);
		VEduEnsureResizable(hWnd);
		VEduClearPinnedPos(hWnd);
		if (raSetWindowPos)
			raSetWindowPos(hWnd, NULL, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE);
		VEduTrackWindow(hWnd, cx, cy);
		VEduSetPinnedRect(hWnd, x, y, cx, cy);
		// 从全屏切到小窗，宿主按全屏装的那套鼠标键盘钩子还挂着：点桌面、点
		// 任务栏一律没反应，屏幕上却找不到挡着的东西。和缩窗口那条路一样，摘掉。
		VReleaseBlockingInputHooks();
		PostMessageW(hWnd, VEduFitChildMsg(), 0, 0);
		VDebugLog(L"menu size hwnd=%p pct=%d -> %dx%d", hWnd, pct, cx, cy);
	}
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
	// 一趟里单个窗口出事，不能让 EnumWindows 连带把整个宿主带走：接住，
	// 记下来，继续看下一个。枚举回调里抛异常 = 进程直接结束。
	__try {
		VEduSweepCtx* ctx = reinterpret_cast<VEduSweepCtx*>(lp);
		DWORD pid = 0;
		GetWindowThreadProcessId(hWnd, &pid);
		if (pid != GetCurrentProcessId()) return TRUE;
		if (hWnd == hWndMsgCenter || hWnd == fakeDesktopWindow || hWnd == g_eduBackdrop) return TRUE;
		// 训练器自己建的窗口一律不碰：壁纸垫片本来就是铺满整屏的。
		if (VEduIsTrainerWindow(hWnd)) return TRUE;
		if (GetAncestor(hWnd, GA_ROOT) != hWnd) return TRUE;
		const LONG style = GetWindowLongW(hWnd, GWL_STYLE);
		if (style & WS_CHILD) return TRUE;
		if (!IsWindowVisible(hWnd) || IsIconic(hWnd)) return TRUE;
		// 用户刚刚在框里答应了「照它说的全屏」：巡查别马上又给改回去。
		if (VEduFullScreenAllowed(hWnd)) return TRUE;

		if (VEduShrinkFullScreenWindow(hWnd, false)) ++ctx->fixedCount;
	}
	__except (VEduGuardCaught(L"sweep", GetExceptionInformation()),
		EXCEPTION_EXECUTE_HANDLER) {
	}
	return TRUE;
}

// 每 10 秒留一行现场。`hooks build=` 只在 VLoad 时打一次，日志被截断之后就
// 再也说不清跑的是哪一版；这里定时刷一遍，把构建标记、窗口矩形、pin、以及
// 「用户是不是正在拖」放在同一行里，「改了没生效」和「生效了但没摆对」一眼能分开。
static void VEduGeoLog(HWND hWnd, const WCHAR* cls)
{
	static ULONGLONG s_last = 0;
	const ULONGLONG now = GetTickCount64();
	if (now - s_last < 10000) return;
	s_last = now;
	RECT cur = {}, pin = {};
	GetWindowRect(hWnd, &cur);
	const bool hasPin = VEduPinnedRect(hWnd, pin);
	VDebugLog(L"geo build=%s hwnd=%p class=%s cur=%d,%d %dx%d pin=%d,%d %dx%d sizing=%d drag=%d",
		VHooksBuildTag(), hWnd, (cls && cls[0]) ? cls : L"-",
		static_cast<int>(cur.left), static_cast<int>(cur.top),
		static_cast<int>(cur.right - cur.left), static_cast<int>(cur.bottom - cur.top),
		hasPin ? static_cast<int>(pin.left) : 0, hasPin ? static_cast<int>(pin.top) : 0,
		hasPin ? static_cast<int>(pin.right - pin.left) : 0,
		hasPin ? static_cast<int>(pin.bottom - pin.top) : 0,
		g_eduUserSizing ? 1 : 0, g_eduCapDragValid ? 1 : 0);
}

void VEduSweepFullScreenWindows()
{
	// 询问模式下也照查，只是不弹框：这条路径跑在消息中心线程上，从那里弹框会把
	// 消息中心卡住。也就是说「创建即全屏」的窗口在询问模式下不问，直接按窗口摆好。
	if (!loaded || !forceWindowed) return;
	g_eduUiThread = GetCurrentThreadId();
	VEduProbeIfWindowed();
	VEduProbeInput();
	VEduSweepCtx ctx = {};
	EnumWindows(VEduSweepProc, reinterpret_cast<LPARAM>(&ctx));
	// 宿主之后还可能自己再改样式/再 show 一次把前台丢进隐藏窗口，每趟巡查兜底。
	VEduFixHiddenForeground(L"sweep");
}

void VEduSampleTrackedWindows()
{
	if (!loaded) return;
	// 窗口化期间顺手把宿主按下去的那几样抬回来：任务栏/开始菜单被 EnableWindow(FALSE)
	// 之后点不动、被 SetupAPI 停用的 HID 设备直接消失，这两条都不经过任何钩子。
	// 各自内部有节流（shell 2 秒、设备 15 秒），放在巡查里每趟调一次没负担。
	// 用户放行全屏时不碰：那时候藏任务栏本来就是宿主该做的事。
	// 用户放行全屏时不碰显示那套；但「可用性」是另一回事 —— 任务栏留在屏幕上却
	// 点不动，哪个模式下都不对，所以 shell 那条只按宿主身份判，不跟窗口化。
	if (forceWindowed) {
		VUnlockDisabledHidDevices();
		VEnsureHidServiceRunning();
	}
	if (g_eduHost) {
		VUnlockShellUsable();
		VEnsureHidServiceRunning();
	}
	g_eduUiThread = GetCurrentThreadId();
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
	// 「刚才还有窗口」要跨调用记住：只有从有到无的那一跳才开键盘的放行窗口。
	static bool wasActive = false;
	if (count == 0) {
		// 一个跟踪窗口都不剩了，那块垫片没有要补的洞：收掉，不然桌面被宿主藏起来
		// 的时候屏幕上只剩一张旧壁纸，图标一个都看不见。
		VEduHideBackdrop();
		// 广播收完了。刚才一直在拦 TDKeybd 的锁键盘 IOCTL，宿主收尾要发的那条
		// 解锁也在里面 —— 现在放行一阵，让它走完；否则键盘会一直锁到下次广播。
		// 只在「刚才还有窗口」的那一跳做，避免整段时间都关着这道防线。
		if (wasActive) VKeyboardRelax(8000);
		wasActive = false;
		return;
	}
	wasActive = true;

	for (int i = 0; i < count; ++i) {
		// 单个窗口出事不该中断整趟巡查，更不能把宿主带走：每个窗口单独兜一次。
		__try {
		HWND hWnd = snaps[i].hwnd;
		// 窗口没了才清槽。最小化不能清：广播窗口被最小化一次，跟踪表里就没它了，
		// 还原之后几何锁定、样式补位、标题条全停摆；更糟的是下一趟巡查查不到
		// capBar，会照着「这个窗口还没有标题条」再建一条 —— 屏幕上两条。
		if (!IsWindow(hWnd)) {
			AcquireSRWLockExclusive(&g_eduWinLock);
			for (int k = 0; k < _countof(g_eduTracked); ++k)
				if (g_eduTracked[k].hwnd == hWnd) SecureZeroMemory(&g_eduTracked[k], sizeof(g_eduTracked[k]));
			ReleaseSRWLockExclusive(&g_eduWinLock);
			continue;
		}
		// 最小化期间什么都不做：窗口矩形还是还原前那个，摆标题条、摆渲染层都没意义。
		// 标准最小化看 IsIconic；搬到 -32000 的那种不是 iconic，只认 IsIconic 会让
		// 巡查把 160x28 当「用户又拖小了」，把窗口化百分比记成 25%。
		if (VEduWindowIsMinimized(hWnd)) {
			VEduTuckCaptionMinimized(hWnd);
			continue;
		}
		if (!IsWindowVisible(hWnd)) {
			// 窗口露脸之前巡查整条跳过 —— 标题条也就一直没人建。这条日志用来证实
			// 「窗口化瞬间 cap 是不是 0」，别再靠猜（上一版就是猜的）。
			static volatile LONG s_skip = 0;
			if (InterlockedIncrement(&s_skip) <= 24)
				VDebugLog(L"sweep hidden hwnd=%p class=%s cap=%p",
					hWnd, snaps[i].cls[0] ? snaps[i].cls : L"-", VEduCaptionOf(hWnd));
			continue;
		}
		// 宿主在新一帧到来时可能把渲染子窗口又摆回整屏尺寸，每秒校一次。渲染窗口
		// 如果是窗口化之后才建出来的，这里也顺手认一下。
		VEduNoteRenderChildren(hWnd);
		VEduFitRenderChildren(hWnd);
		// 巡查兜底：窗口被某条绕过窗口过程的路撑大了，在这里拉回来。窗口过程
		// 那条路已经在 WM_WINDOWPOSCHANGED 里当场摆回去了，这条只管它没走到的情形。
		VEduRestorePinnedNow(hWnd);
		// 宿主窗口（Veyon 演示窗口 = Qt LockWidget，grabMouse 就是 SetCapture）会在
		// 窗口化之后仍握着鼠标捕获，鼠标消息全进它自己，外面点哪儿都没反应。
		// 捕获不在时这里只是一次 GetGUIThreadInfo，放掉了才记一行日志。
		VEduDropHostCapture(hWnd, L"sweep");
		if (GetForegroundWindow() == hWnd) VEduNoteFront(hWnd);
		VEduGeoLog(hWnd, snaps[i].cls);
		// 背景层被宿主中途再藏一次也说不定，每趟巡查顺手补一下。
		VEduRestoreBackdrop(hWnd);
		// 补完还是黑的（桌面那一层没了/被换成纯黑），就自己铺一张壁纸。
		VEduEnsureBackdrop(hWnd);
		// 宿主有时会在窗口化之后把自己的样式写回去（WS_POPUP + WS_EX_TOOLWINDOW）。
		// 这里顺手校一次：要的是厚边框在、**标题栏样式不在**（有了就会多画一圈
		// 非客户区，同一幅画面出两份）。样式对的时候只是两次读窗口属性。
		{
			const LONG st = GetWindowLongW(hWnd, GWL_STYLE);
			const LONG ex = GetWindowLongW(hWnd, GWL_EXSTYLE);
			// 宿主销毁广播窗口之后，句柄可能还留在跟踪表里：GetWindowLong 对
			// 死句柄返回全 0，照着 0 补样式就是往一个已经不存在（或者已经被
			// 复用成别的窗口）的句柄上写 GWL_STYLE。日志里那一行
			// `window style restored hwnd=000B0136 style=00000000` 就是它 ——
			// 宿主刚把 TfrmView 关掉，我们还在给它补边框。
			//
			// 类名变了同样说明句柄被复用：广播窗口是 TfrmView / TsScrollBox 这类，
			// 换了类就是别人家的窗口，不能再按广播窗口的规矩改。
			WCHAR nowCls[48] = {};
			VEduClassNameOf(hWnd, nowCls, _countof(nowCls));
			const bool dead = (st == 0 && ex == 0);
			const bool reused = snaps[i].cls[0] && nowCls[0] && wcscmp(nowCls, snaps[i].cls) != 0;
			if (dead || reused) {
				AcquireSRWLockExclusive(&g_eduWinLock);
				for (int k = 0; k < _countof(g_eduTracked); ++k)
					if (g_eduTracked[k].hwnd == hWnd)
						SecureZeroMemory(&g_eduTracked[k], sizeof(g_eduTracked[k]));
				ReleaseSRWLockExclusive(&g_eduWinLock);
				VDebugLog(L"tracked gone hwnd=%p class=%s now=%s dead=%d reused=%d",
					hWnd, snaps[i].cls[0] ? snaps[i].cls : L"-",
					nowCls[0] ? nowCls : L"-", dead ? 1 : 0, reused ? 1 : 0);
				continue;
			}
			if ((st & WS_THICKFRAME) == 0 || (st & WS_CAPTION) != 0
				|| (ex & (WS_EX_TOOLWINDOW | WS_EX_APPWINDOW)) != WS_EX_APPWINDOW) {
				VDebugLog(L"window style restored hwnd=%p style=%08X ex=%08X", hWnd, st, ex);
				VEduEnsureResizable(hWnd);
			}
			// 标题条也要跟着窗口尺寸走：宿主改完大小它可能还停在旧宽度。
			VEduLayoutCaption(hWnd);
		}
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
		__except (VEduGuardCaught(L"tracked", GetExceptionInformation()),
			EXCEPTION_EXECUTE_HANDLER) {
		}
	}
}

// 首次激活放行：返回 true 表示这次 SetForegroundWindow 该真的执行（并顺手记下
// 「它已经到过前台了」）；返回 false 表示这个窗口已经被激活过，宿主这是又来抢，
// 丢掉。
static bool VEduClaimFirstActivation(HWND hWnd)
{
	bool first = false;
	AcquireSRWLockExclusive(&g_eduWinLock);
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		if (!g_eduTracked[i].everFront) {
			g_eduTracked[i].everFront = true;
			first = true;
		}
		break;
	}
	ReleaseSRWLockExclusive(&g_eduWinLock);
	return first;
}

static void VEduNoteFront(HWND hWnd)
{
	if (!hWnd) return;
	AcquireSRWLockExclusive(&g_eduWinLock);
	bool touched = false;
	for (int i = 0; i < _countof(g_eduTracked); ++i) {
		if (g_eduTracked[i].hwnd != hWnd) continue;
		if (!g_eduTracked[i].everFront) {
			g_eduTracked[i].everFront = true;
			touched = true;
		}
		break;
	}
	ReleaseSRWLockExclusive(&g_eduWinLock);
}

BOOL WINAPI hkSetForegroundWindow(HWND hWnd)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkSetForegroundWindow");
	// 窗口化之后宿主还按全屏那套抢前台：用户刚点了桌面或任务栏，它一句
	// SetForegroundWindow 又把前台抢回广播窗口 —— 表现就是「点哪儿都拿不到
	// 焦点」。广播窗口已经是普通窗口，没有理由继续霸占前台：这里回 TRUE
	// （让宿主以为成功，别重试），实际不执行。
	// 用户自己点窗口是系统行为，不经过这条 API，不受影响。
	//
	// 例外：这个窗口还没真正到过前台。Veyon 的 LockWidget 一建出来就靠
	// raiseWindow 抢前台，拿不到的话 setFocus/grabMouse 全落空（窗口在、但
	// 一直没有焦点）；第一次激活放行，之后才挡。
	if (loaded && forceWindowed && VEduIsTracked(hWnd) && !VEduFullScreenAllowed(hWnd)) {
		// 前台已经掉到隐藏窗口（或根本没人占）时不能丢：宿主（Veyon）这时拉的正是
		// 把用户焦点拿回可见窗口的那一下，丢了窗口就永远「有指针但点不了」。
		const bool fgLost = !GetForegroundWindow() || VEduHiddenForeground(GetForegroundWindow());
		if (!fgLost && !VEduClaimFirstActivation(hWnd)) {
			static volatile LONG s_n = 0;
			if (InterlockedIncrement(&s_n) <= 8)
				VRecordBlock(L"SetForegroundWindow", L"windowed target dropped");
			return TRUE;
		}
		VRecordBlock(L"SetForegroundWindow", L"windowed target first raise allowed");
	}
	return raSetForegroundWindow(hWnd);
}

BOOL WINAPI hkSetWindowPos(HWND hWnd, HWND hWndInsertAfter, int x, int y, int cx, int cy, UINT uFlags)
{
	HookEngine::DetourScope detourScope;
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
	VEduTickOnOwner(hWnd);
	// 宿主怎么把窗口撑回整屏的，日志里得有证据。只记「大尺寸」的请求：
	// 尺寸超过工作区六成就算，滚屏、重排这类小改动不占额度。
	{
		static volatile LONG s_sp = 0;
		const int sw = GetSystemMetrics(SM_CXSCREEN);
		const int sh = GetSystemMetrics(SM_CYSCREEN);
		if (sw > 0 && sh > 0 && (uFlags & SWP_NOSIZE) == 0
				&& (long long)cx * 2 > sw && (long long)cy * 2 > sh
				&& InterlockedIncrement(&s_sp) <= 60)
			VDebugLog(L"sp call hwnd=%p %d,%d %dx%d flags=0x%X", hWnd, x, y, cx, cy, uFlags);
	}
	if (loaded)
	{
		// 正在弹「全屏请求」的框：只有框自己的操作原样放行。宿主这时会把广播
		// 窗口再撑满、再置顶，放行的话框就被压在后面，用户根本看不见它在等回答。
		if (g_eduAsking && VEduIsAskBox(hWnd)) return raSetWindowPos(hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
		// 同 ShowWindow(SW_HIDE)：SWP_HIDEWINDOW 也能顺手把桌面藏了。
		if ((uFlags & SWP_HIDEWINDOW) && VEduShouldBlockHide(hWnd)) {
			uFlags &= ~SWP_HIDEWINDOW;
			VRecordBlock(L"SetWindowPos", L"SWP_HIDEWINDOW on backdrop dropped");
		}
		const bool fakeAllowed = fakeFull;
		// 已经钉住的窗口，后面每一次「撑回整屏」都只是宿主的保活定时器，不是新请求。
		// 再走一遍 VEduForceWindowed 会把用户拖到的位置重新算成居中百分比，
		// 看上去就是窗口每隔一秒往中间跳一次。这种交给下面的
		// VEduLockWindowGeometry 改参数就够了。
		RECT pinProbe = {};
		const bool pinnedBefore = VEduPinnedRect(hWnd, pinProbe);
		// 全屏请求：吞掉它只能让宿主以为自己是全屏，底下的绘制层照旧铺满，
		// 屏幕上就剩一片黑。改成工作区里的窗口再放行，宿主会跟着重排画面。
		// askFullScreen 打开时先问一句，答「是」就走原样放行的老路。
		if (!fakeAllowed && !pinnedBefore && windowedMode && (uFlags & SWP_NOSIZE) == 0
			&& (VEduShouldWindow(hWnd, cx, cy, (uFlags & SWP_SHOWWINDOW) != 0)
				|| VEduJiYuFullScreenRequest(hWnd, x, y, cx, cy, true))) {
			VEduForceWindowed(hWnd, x, y, cx, cy);
			// 位置一起重设：请求里可能带 SWP_NOMOVE，那样窗口会卡在旧角落。
			// 窗口化之后默认普通置顶；要摘置顶时（用户关掉开关，或正在弹框）
			// 才用 NOTOPMOST，并把 SWP_NOZORDER 去掉让 z 序真的生效。
			const bool dropTop = VEduWindowedDropTopmost(hWnd, true);
			return raSetWindowPos(hWnd, dropTop ? HWND_NOTOPMOST : HWND_TOPMOST,
				x, y, cx, cy, uFlags & ~(SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER));
		}
		// 总闸：任何不是「新的一次全屏请求」的窗口操作，位置和尺寸都按我们记录的
		// 目标矩形改掉。宿主那一次布局从一开始就不成立，画面不会先跳到原大再被拉回。
		if (!fakeAllowed) VEduLockWindowGeometry(hWnd, x, y, cx, cy, uFlags);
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
				if (fakeFull)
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
	HookEngine::DetourScope detourScope;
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
	VEduTickOnOwner(hWnd);
	if (loaded)
	{
		if (g_eduAsking && VEduIsAskBox(hWnd)) return faDeferWindowPos(hWinPosInfo, hWnd, hWndInsertAfter, x, y, cx, cy, uFlags);
		if ((uFlags & SWP_HIDEWINDOW) && VEduShouldBlockHide(hWnd)) {
			uFlags &= ~SWP_HIDEWINDOW;
			VRecordBlock(L"DeferWindowPos", L"SWP_HIDEWINDOW on backdrop dropped");
		}
		const bool fakeAllowed = fakeFull;
		RECT pinProbe = {};
		const bool pinnedBefore = VEduPinnedRect(hWnd, pinProbe);
		if (!fakeAllowed && !pinnedBefore && windowedMode && (uFlags & SWP_NOSIZE) == 0
			&& (VEduShouldWindow(hWnd, cx, cy, (uFlags & SWP_SHOWWINDOW) != 0)
				|| VEduJiYuFullScreenRequest(hWnd, x, y, cx, cy, true))) {
			VEduForceWindowed(hWnd, x, y, cx, cy);
			const bool dropTop = VEduWindowedDropTopmost(hWnd, true);
			return faDeferWindowPos(hWinPosInfo, hWnd, dropTop ? HWND_NOTOPMOST : HWND_TOPMOST,
				x, y, cx, cy, uFlags & ~(SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER));
		}
		// 总闸：任何不是「新的一次全屏请求」的窗口操作，位置和尺寸都按我们记录的
		// 目标矩形改掉。宿主那一次布局从一开始就不成立，画面不会先跳到原大再被拉回。
		if (!fakeAllowed) VEduLockWindowGeometry(hWnd, x, y, cx, cy, uFlags);
		if (!fakeAllowed && VEduWindowedDropTopmost(hWnd) && !VEduFullScreenAllowed(hWnd)) {
			if (hWndInsertAfter == HWND_TOPMOST) hWndInsertAfter = HWND_NOTOPMOST;
			VEduNormalizeTopmost(hWnd);
		}

		if (guardWindowOps && (uFlags & SWP_NOSIZE) == 0)
		{
			if (x == 0 && y == 0 && cx == screenWidth && cy == screenHeight) {
				VSwitchLockState(hWnd, TRUE);
				if (fakeFull)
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
	HookEngine::DetourScope detourScope;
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
	VEduTickOnOwner(hWnd);
	if (loaded)
	{
		if (g_eduAsking && VEduIsAskBox(hWnd)) return raMoveWindow(hWnd, x, y, cx, cy, bRepaint);
		const bool fakeAllowed = fakeFull;
		RECT pinProbe = {};
		const bool pinnedBefore = VEduPinnedRect(hWnd, pinProbe);
		if (!fakeAllowed && !pinnedBefore && windowedMode
			&& (VEduShouldWindow(hWnd, cx, cy) || VEduJiYuFullScreenRequest(hWnd, x, y, cx, cy, true))) {
			VEduForceWindowed(hWnd, x, y, cx, cy);
			const BOOL moved = raMoveWindow(hWnd, x, y, cx, cy, bRepaint);
			// MoveWindow 不带 z 序，窗口化之后自己补一次普通置顶。
			if (!VEduWindowedDropTopmost(hWnd, true) && raSetWindowPos)
				raSetWindowPos(hWnd, HWND_TOPMOST, 0, 0, 0, 0,
					SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
			return moved;
		}
		// 总闸同 SetWindowPos：位置、尺寸按记录的目标矩形。
		if (!fakeAllowed) {
			UINT fl = 0;
			VEduLockWindowGeometry(hWnd, x, y, cx, cy, fl);
		}
		if (!fakeAllowed && VEduWindowedDropTopmost(hWnd) && !VEduFullScreenAllowed(hWnd)) VEduNormalizeTopmost(hWnd);

		if (guardWindowOps && x == 0 && y == 0 && cx == screenWidth && cy == screenHeight) {
			VSwitchLockState(hWnd, TRUE);
			if (fakeFull)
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
	HookEngine::DetourScope detourScope;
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
	HookEngine::DetourScope detourScope;
	VWinHookGate gate(L"SetWindowLongA");
	if (!gate.outer) return faSetWindowLongA(hWnd, nIndex, dwNewLong);
	// 同 SetWindowLongW：样式守卫不走后面那两条门。
	if (loaded && forceWindowed && (nIndex == GWL_STYLE || nIndex == GWL_EXSTYLE)) {
		const LONG merged = VEduMergeTrackedStyle(hWnd, nIndex, dwNewLong);
		if (merged != dwNewLong) {
			VTraceHook(L"hkSetWindowLongA(style)");
			return faSetWindowLongA(hWnd, nIndex, merged);
		}
	}
	const bool guardWindowOps = loaded && blockWindowOps;
	// 只放小窗的置顶过去；黑底/遮罩层、询问期间、关掉开关时都掩掉。
	const bool topGuard = loaded && VEduWindowedDropTopmost(hWnd);
	if (!guardWindowOps && !topGuard) {
		VRecordHook(L"SetWindowLongA", L"hwnd=%p index=%d value=0x%X", hWnd, nIndex, dwNewLong);
		return faSetWindowLongA(hWnd, nIndex, dwNewLong);
	}
	VTraceHook(L"hkSetWindowLongA");
	if (loaded) {
		// 弹框期间只为框自己放行：它要给自己加 WS_EX_TOPMOST。
		if (g_eduAsking && VEduIsAskBox(hWnd)) return faSetWindowLongA(hWnd, nIndex, dwNewLong);
		const bool fakeAllowed = fakeFull;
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
	HookEngine::DetourScope detourScope;
	VWinHookGate gate(L"SetWindowLongW");
	if (!gate.outer) return faSetWindowLongW(hWnd, nIndex, dwNewLong);
	// 样式守卫放在所有分支之前：小窗的 topGuard 是 false（它本来就该保留置顶），
	// 放后面就走不到这条路上。判据看窗口铺不铺满屏幕，不看它是谁家的窗口。
	if (loaded && forceWindowed && (nIndex == GWL_STYLE || nIndex == GWL_EXSTYLE)) {
		const LONG merged = VEduMergeTrackedStyle(hWnd, nIndex, dwNewLong);
		if (merged != dwNewLong) {
			VTraceHook(L"hkSetWindowLongW(style)");
			return faSetWindowLongW(hWnd, nIndex, merged);
		}
	}
	const bool guardWindowOps = loaded && blockWindowOps;
	const bool topGuard = loaded && VEduWindowedDropTopmost(hWnd);
	if (!guardWindowOps && !topGuard) {
		VRecordHook(L"SetWindowLongW", L"hwnd=%p index=%d value=0x%X", hWnd, nIndex, dwNewLong);
		return faSetWindowLongW(hWnd, nIndex, dwNewLong);
	}
	VTraceHook(L"hkSetWindowLongW");
	if (loaded) {
		if (g_eduAsking && VEduIsAskBox(hWnd)) return faSetWindowLongW(hWnd, nIndex, dwNewLong);
		const bool fakeAllowed = fakeFull;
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

// x64 宿主改样式的真实入口。行为和 SetWindowLongW 那条完全一样：只做样式合并，
// 别的一概放行。32 位宿主不会走到这里（没有这个导出，钩子没装）。
LONG_PTR WINAPI hkSetWindowLongPtrW(HWND hWnd, int nIndex, LONG_PTR dwNewLong)
{
	HookEngine::DetourScope detourScope;
	VWinHookGate gate(L"SetWindowLongPtrW");
	if (!gate.outer) return faSetWindowLongPtrW(hWnd, nIndex, dwNewLong);
	if (loaded && forceWindowed && (nIndex == GWL_STYLE || nIndex == GWL_EXSTYLE)) {
		const LONG_PTR merged = static_cast<LONG_PTR>(
			VEduMergeTrackedStyle(hWnd, nIndex, static_cast<LONG>(dwNewLong)));
		if (merged != dwNewLong) {
			VTraceHook(L"hkSetWindowLongPtrW(style)");
			return faSetWindowLongPtrW(hWnd, nIndex, merged);
		}
	}
	return faSetWindowLongPtrW(hWnd, nIndex, dwNewLong);
}

// ShowWindow 里会（或可能会）把最小化窗口拉回来的那些命令。
static bool VEduShowCmdRestores(int cmd)
{
	switch (cmd) {
	case SW_SHOWNORMAL:
	case SW_SHOWMAXIMIZED:
	case SW_SHOWNOACTIVATE:
	case SW_SHOW:
	case SW_SHOWNA:
	case SW_RESTORE:
	case SW_SHOWDEFAULT:
		return true;
	default:
		return false;
	}
}

// 用户把广播窗口最小化之后，宿主下一拍就自己把它拉回来：ClassLite 学生端的保活
// 约每秒一次 ShowWindow(还原/普通显示)。日志形状是 `pos pinned … -32000,-32000 160x28`
// 之后 0.2~0.5 秒 `caption shown … at pin`（中间只有 ShowWindow 重建了标题条，
// 带一条 `window hook re-entry api=SetWindowPos depth=1`）。用户看到的就是
// 「点最小化又冒出来」。最小化这段时间里宿主自己发来的还原/显示一律吞掉；
// 用户从任务栏还原走 Explorer 的跨进程调用，不经过这个进程的钩子，不受影响。
static bool VEduBlockShowWhileMinimized(HWND hWnd, int nCmdShow, const wchar_t* api)
{
	if (!loaded || !forceWindowed || !hWnd) return false;
	if (!VEduShowCmdRestores(nCmdShow)) return false;
	if (VEduFullScreenAllowed(hWnd)) return false;
	if (!VEduIsTracked(hWnd)) return false;
	if (!VEduWindowIsMinimized(hWnd)) return false;
	static volatile LONG s_log = 0;
	if (InterlockedIncrement(&s_log) <= 16)
		VDebugLog(L"minimized show blocked api=%s hwnd=%p cmd=%d", api, hWnd, nCmdShow);
	return true;
}

BOOL WINAPI hkShowWindow(HWND hWnd, int nCmdShow)
{
	HookEngine::DetourScope detourScope;
	VWinHookGate gate(L"ShowWindow");
	if (!gate.outer) return faShowWindow(hWnd, nCmdShow);
	VTraceHook(L"hkShowWindow");
	if (loaded && g_eduAsking && VEduIsAskBox(hWnd)) return faShowWindow(hWnd, nCmdShow);
	if (loaded && VEduBlockShowWhileMinimized(hWnd, nCmdShow, L"ShowWindow")) return TRUE;
	// 「窗口化之后后面是黑的」就是这一条。广播软件开始广播前会把桌面整个藏掉：
	// 桌面窗口一隐藏，屏幕上那块再没有窗口负责绘制，DWM 直接填黑。以前广播窗口
	// 铺满整屏看不出来，窗口改小之后全露出来了。
	//
	// 这段以前是透明的：SW_HIDE 走不到下面「按尺寸判全屏」的分支，隐藏就隐藏了，
	// 日志一个字都没有。结束广播时它会用 SW_MAXIMIZE 把桌面放回来，那条被
	// VEduShouldWindow 记成 skip foreign fullscreen —— 开始那一条反而查无此事。
	//
	// 判据不跟 forceWindowed 走、也不认产品：别人的窗口只要铺满整块监视器（或者
	// 是 shell 那几块表面），藏掉就是给屏幕上挖洞，一律挡回。
	if (loaded && nCmdShow == SW_HIDE && VEduShouldBlockHide(hWnd)) {
		WCHAR cls[64] = {};
		VEduClassNameOf(hWnd, cls, _countof(cls));
		VRecordBlock(L"ShowWindow", L"hide %s blocked", cls[0] ? cls : L"-");
		return TRUE;
	}
	// 宿主用 ShowWindow(SW_MAXIMIZE) 进全屏是另一条路：它不走 SetWindowPos 的
	// 参数，系统内部直接摆窗口。这里先按窗口化尺寸摆好，再以普通方式显示。
	const bool fakeAllowed = fakeFull;
	// 拖标题条期间这一条格外重要：最大化不经过 WM_WINDOWPOSCHANGING，尺寸冻结
	// 管不到它，只能在这里拦。拦不住就是「拖动时窗口反复闪全屏」。
	if (loaded && forceWindowed && g_eduCapDragValid && hWnd == g_eduCapDragHwnd
		&& (nCmdShow == SW_MAXIMIZE || nCmdShow == SW_MAX || nCmdShow == SW_SHOWMAXIMIZED)) {
		VDebugLog(L"maximize blocked while dragging hwnd=%p", hWnd);
		if (faShowWindow) return faShowWindow(hWnd, SW_SHOWNORMAL);
		return ShowWindow(hWnd, SW_SHOWNORMAL);
	}
	if (loaded && forceWindowed && !fakeAllowed
		&& (nCmdShow == SW_MAXIMIZE || nCmdShow == SW_MAX || nCmdShow == SW_SHOWMAXIMIZED)
		&& VEduShouldWindow(hWnd, screenWidth, screenHeight, true)) {
		int x = 0, y = 0, cx = 0, cy = 0;
		VEduWindowedRect(hWnd, x, y, cx, cy);
		VEduEnsureResizable(hWnd);
		const bool dropTop = VEduWindowedDropTopmost(hWnd, true);
		if (dropTop) VEduDropTopmost(hWnd);
		// 源比例取窗口当前的整屏尺寸：宿主就是按这块画面渲染的。
		RECT srcRc = {};
		GetWindowRect(hWnd, &srcRc);
		VEduTrackWindow(hWnd, cx, cy, srcRc.right - srcRc.left, srcRc.bottom - srcRc.top);
		// 和 VEduShrinkFullScreenWindow 一样：趁窗口还是整屏把渲染子窗口认下来，
		// 否则这条显示路径窗口化了却没人记录渲染层，画面既不改尺寸也不缩放。
		VEduNoteRenderChildren(hWnd);
		VEduClearPinnedPos(hWnd);
		if (raSetWindowPos)
			raSetWindowPos(hWnd, dropTop ? HWND_NOTOPMOST : HWND_TOPMOST, x, y, cx, cy,
				SWP_NOACTIVATE);
		VEduSetPinnedRect(hWnd, x, y, cx, cy);
		PostMessageW(hWnd, VEduFitChildMsg(), 0, 0);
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
	// 已经窗口化过的窗口再来一次最大化：系统的最大化不看 SetWindowPos 的参数，
	// 直接按监视器摆；下面的 VEduWindowIfFullScreen 判的是「此刻是不是整屏」，
	// 而这时候它还是小窗，判据不成立，于是照旧铺满。这里直接换成普通显示。
	if (loaded && forceWindowed && !fakeAllowed && VEduIsTracked(hWnd)
		&& !VEduFullScreenAllowed(hWnd)
		&& (nCmdShow == SW_MAXIMIZE || nCmdShow == SW_MAX || nCmdShow == SW_SHOWMAXIMIZED)) {
		int x = 0, y = 0, cx = 0, cy = 0;
		VEduWindowedRect(hWnd, x, y, cx, cy);
		RECT pin = {};
		if (VEduPinnedRect(hWnd, pin) && pin.right > pin.left && pin.bottom > pin.top) {
			x = pin.left;
			y = pin.top;
			cx = static_cast<int>(pin.right - pin.left);
			cy = static_cast<int>(pin.bottom - pin.top);
		}
		g_eduPermitMove = true;
		if (raSetWindowPos)
			raSetWindowPos(hWnd, NULL, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE);
		g_eduPermitMove = false;
		PostMessageW(hWnd, VEduFitChildMsg(), 0, 0);
		VDebugLog(L"maximize blocked hwnd=%p -> %d,%d %dx%d", hWnd, x, y, cx, cy);
		if (faShowWindow) return faShowWindow(hWnd, SW_SHOWNORMAL);
		return ShowWindow(hWnd, SW_SHOWNORMAL);
	}
	// 窗口本来就是整屏尺寸，宿主这会儿才让它出现：先摆好再 show，不然屏幕上会先
	// 铺满一整块，等巡查（1.2 秒）才改小 —— 用户看到的就是「全屏照样铺满」。
	if (loaded && forceWindowed && !fakeAllowed
		&& nCmdShow != SW_HIDE && nCmdShow != SW_MINIMIZE && nCmdShow != SW_SHOWMINIMIZED)
		VEduWindowIfFullScreen(hWnd);
	return faShowWindow(hWnd, nCmdShow);
}

// ShowWindowAsync 是跨进程 show/hide 的常规写法：消息投出去就返回，不等对方窗口
// 线程处理（同步版会阻塞到对方响应）。正因为这样，藏别人的桌面更常走这一条。
// 判据和 hkShowWindow 里那段完全一样，只是措辞区分开，日志里能看出是哪条路来的。
BOOL WINAPI hkShowWindowAsync(HWND hWnd, int nCmdShow)
{
	HookEngine::DetourScope detourScope;
	if (!faShowWindowAsync) return FALSE;
	// 判据同 hkShowWindow：别人的窗口铺满整块屏（或是 shell 表面）就不许藏，
	// 跟 forceWindowed 无关 —— 注入常常赶在广播开始之后，那一次 hide 已经过去了。
	if (loaded && nCmdShow == SW_HIDE && VEduShouldBlockHide(hWnd)) {
		WCHAR cls[64] = {};
		VEduClassNameOf(hWnd, cls, _countof(cls));
		VRecordBlock(L"ShowWindowAsync", L"hide %s blocked", cls[0] ? cls : L"-");
		return TRUE;
	}
	if (VEduBlockShowWhileMinimized(hWnd, nCmdShow, L"ShowWindowAsync")) return TRUE;
	return faShowWindowAsync(hWnd, nCmdShow);
}

// EnableWindow 是 ShowWindow 的另一半 —— 见 DzjsTrainerHooks.h 里的 fnEnableWindow。
// Veyon 的 setTaskbarState / setStartMenuState 把两件事一起做：
//     ShowWindow(w, SW_HIDE);
//     EnableWindow(w, FALSE);
// 「藏」那半早被 hkShowWindow 挡掉了，可挡完更难看：任务栏还在屏幕上、点上去毫无
// 反应，开始菜单干脆打不开 —— 用户看到的就是「桌面像死了一样」。这条以前没人管。
//
// 窗口化之后不让宿主把自己的鼠标捕获抓回去。
//
// Veyon 的 LockWidget 构造里 grabMouse() 就是 SetCapture，全屏锁定时它需要这个捕获；
// 可窗口化之后还握着，鼠标消息就不按命中测试走，全送进锁屏窗口（viewOnly 直接丢）：
// 屏幕上的按钮悬停不高亮、点击没反应，用户看到的就是「鼠标在，但点不动」。
// Qt 在收到鼠标按下等事件时会把捕获重新设回锁屏窗口，光靠巡查每 1.2 秒放一次
// 来不及（而且 AttachThreadInput 偶尔还会失败）。在入口直接拒掉：返回 NULL，
// Qt 不检查 SetCapture 的返回值。只拒被窗口化的宿主窗口（及其子窗口）自己发起的
// 捕获，别的窗口（标题条、菜单、宿主其它窗口）原样转发。
HWND WINAPI hkSetCapture(HWND hWnd)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkSetCapture");
	if (!faSetCapture) return NULL;
	if (loaded && forceWindowed && hWnd && IsWindow(hWnd)) {
		const HWND root = GetAncestor(hWnd, GA_ROOT);
		if (root && VEduIsTracked(root) && !VEduFullScreenAllowed(root)) {
			static volatile LONG s_n = 0;
			const LONG n = InterlockedIncrement(&s_n);
			if (n <= 16 || (n % 256) == 0)
				VDebugLog(L"BLOCK SetCapture windowed host hwnd=%p root=%p #%ld", hWnd, root, n);
			return NULL;
		}
	}
	return faSetCapture(hWnd);
}

// 挡「往 FALSE 关」这一半，等于让那两条调用整体失效，比事后轮询（最多晚 2 秒，
// 宿主一退出就再没机会）干脆得多。EnableWindow(TRUE) 一律原样转发：热路径上不
// 多花一次判断，宿主自己把窗口解禁也照旧生效。
//
// 只对外部的 shell 表面生效。宿主自己的窗口（广播层、黑屏框）要禁用就禁用，那是
// 它自己的事；本进程的窗口也不归这条管。
BOOL WINAPI hkEnableWindow(HWND hWnd, BOOL bEnable)
{
	if (!faEnableWindow) return FALSE;
	if (!loaded || bEnable || !g_eduHost) return faEnableWindow(hWnd, bEnable);
	if (!VEduIsShellSurface(hWnd)) return faEnableWindow(hWnd, bEnable);
	if (VEduIsOwnWindow(hWnd)) return faEnableWindow(hWnd, bEnable);

	WCHAR cls[64] = {};
	VEduClassNameOf(hWnd, cls, _countof(cls));
	VRecordBlock(L"EnableWindow", L"disable %s blocked", cls[0] ? cls : L"-");
	return TRUE;
}

BOOL WINAPI hkEnableMenuItem(HMENU hMenu, UINT uIDEnableItem, UINT uEnable)
{
	HookEngine::DetourScope detourScope;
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
	HookEngine::DetourScope detourScope;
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
	HookEngine::DetourScope detourScope;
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
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkGetForegroundWindow");
	if (allowAllRunOp) return faGetForegroundWindow();
	VRecordHook(L"GetForegroundWindow", L"");
	return NULL;
}

HWND WINAPI hkGetDesktopWindow(VOID)
{
	HookEngine::DetourScope detourScope;
	if (loaded && !allowMonitor) {
		VRecordHook(L"GetDesktopWindow", L"");
		return fakeDesktopWindow;
	}
	return desktopWindow;
}

HDC WINAPI hkGetWindowDC(__in_opt HWND hWnd) {
	HookEngine::DetourScope detourScope;
	if (loaded && hWnd == desktopWindow && !allowMonitor) {
		VRecordHook(L"GetWindowDC", L"hwnd=%p(desktop)", hWnd);
		return faGetWindowDC(fakeDesktopWindow);
	}
	HDC dc = faGetWindowDC(hWnd);
	// nativeFrame：宿主拿整窗 DC 是为了把画面糊满整个窗口矩形，那样会把系统
	// 标题栏和边框一起盖掉。这里把 DC 剪到客户区，非客户区就留给系统画。
	// 认窗口用「本进程 + 有标题栏和厚边框 + 不是子窗口」，不用跟踪表 —— 这个函数
	// 在钩子里，别去碰那把锁。
	if (dc && nativeFrame && hWnd) {
		DWORD pid = 0;
		GetWindowThreadProcessId(hWnd, &pid);
		const LONG st = GetWindowLongW(hWnd, GWL_STYLE);
		if (pid == GetCurrentProcessId() && (st & WS_CAPTION) && (st & WS_THICKFRAME)
			&& !(st & WS_CHILD)) {
			RECT rcClient = {}, wr = {};
			POINT pt = { 0, 0 };
			if (GetClientRect(hWnd, &rcClient) && GetWindowRect(hWnd, &wr)
				&& ClientToScreen(hWnd, &pt)) {
				// GetWindowDC 的原点在窗口左上角，客户区要换算成窗口坐标。
				const int left = pt.x - wr.left;
				const int top = pt.y - wr.top;
				HRGN rgn = CreateRectRgn(left, top,
					left + (rcClient.right - rcClient.left),
					top + (rcClient.bottom - rcClient.top));
				if (rgn) {
					SelectClipRgn(dc, rgn);
					DeleteObject(rgn);
				}
			}
		}
	}
	// 自绘标题条：客户区被 WM_NCCALCSIZE 让掉了顶上一条，而这支 DC 的原点在
	// 窗口左上角 —— 宿主照老习惯拿 (0,0) 当画面起点，整幅就会压到标题条底下，
	// 底下还少一条。把原点整体挪下去 barH，坐标语义重新和客户区对齐；
	// 画面超出窗口底边的那一截由窗口矩形自己裁掉。
	if (dc && hWnd && !nativeFrame && forceWindowed) {
		const int barH = VEduBarHOf(hWnd);
		if (barH > 0) SetViewportOrgEx(dc, 0, barH, NULL);
	}
	return dc;
}

HDC WINAPI hkCreateDCW(LPCWSTR pwszDriver, LPCWSTR pwszDevice, LPCWSTR pszPort, const DEVMODEW * pdm)
{
	HookEngine::DetourScope detourScope;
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
	HookEngine::DetourScope detourScope;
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

	// 宿主自己的那两个入口。它的系统菜单项、工具条按钮点了就走这里，
	// 和右键菜单共用同一份记录，不另开一套判断。
	bool ToggleFullScreen(HWND hWnd)
	{
		return VEduToggleFullScreen(hWnd);
	}

	bool ToggleTopmost(HWND hWnd)
	{
		return VEduToggleTopmost(hWnd);
	}

	bool ConsumeCloseConfirm(HWND hWnd)
	{
		return InterlockedCompareExchangePointer(&g_eduCloseConfirmed, nullptr, hWnd) == hWnd;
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
	HookEngine::DetourScope detourScope;
	// 强制窗口化：宿主用 StretchBlt 把整帧贴进广播窗口时，和 BitBlt 那条一样
	// 改写成缩放到客户区。只接「1:1 的 StretchBlt」（wDest==wSrc），宿主自己
	// 已经在缩的那种交给它自己 —— 再套一层映射会缩两次。
	// 放在挡屏判断之前，但只在「允许监看」时生效：不该看到画面时优先挡，不缩。
	if (allowMonitor && wDest > 0 && hDest > 0 && wDest == wSrc && hDest == hSrc &&
	    GuardWindow::TryScaleRenderBlit(hdcDest, xDest, yDest, wDest, hDest,
	                                    hdcSrc, xSrc, ySrc, rop))
		return TRUE;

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

// 自绘广播窗口的整帧贴图：宿主解出一帧 DIB 就直接糊到窗口 DC 上。
// 两条入口共用 TryScaleRenderDib；只接整帧，其余原样放行。
int WINAPI hkSetDIBitsToDevice(HDC hdc, int xDest, int yDest, DWORD w, DWORD h,
                               DWORD xSrc, DWORD ySrc, UINT startScan, UINT cLines,
                               const void *bits, const BITMAPINFO *bmi, UINT usage)
{
	HookEngine::DetourScope detourScope;
	if (!faSetDIBitsToDevice) return 0;
	if (bits && bmi && startScan == 0) {
		const LONG fhRaw = bmi->bmiHeader.biHeight;
		const int fh = static_cast<int>(fhRaw < 0 ? -fhRaw : fhRaw);
		// 整幅一次给完才算整帧。带状刷新（cLines < 高度）交给宿主自己画。
		if (fh > 0 && static_cast<int>(cLines) >= fh &&
		    GuardWindow::TryScaleRenderDib(hdc, xDest, yDest,
		                                   static_cast<int>(w), static_cast<int>(h),
		                                   bits, bmi, usage, SRCCOPY))
			return fh;
	}
	return faSetDIBitsToDevice(hdc, xDest, yDest, w, h, xSrc, ySrc, startScan, cLines, bits, bmi, usage);
}

int WINAPI hkStretchDIBits(HDC hdc, int xDest, int yDest, int destW, int destH,
                           int xSrc, int ySrc, int srcW, int srcH, const void *bits,
                           const BITMAPINFO *bmi, UINT usage, DWORD rop)
{
	HookEngine::DetourScope detourScope;
	if (!faStretchDIBits) return 0;
	if (bits && bmi && rop == SRCCOPY && xSrc == 0 && ySrc == 0) {
		const LONG fhRaw = bmi->bmiHeader.biHeight;
		const int fh = static_cast<int>(fhRaw < 0 ? -fhRaw : fhRaw);
		// 源矩形覆盖整幅、目标还是 1:1：和 BitBlt 那条同样的形状。
		if (fh > 0 && srcW == static_cast<int>(bmi->bmiHeader.biWidth) && srcH == fh &&
		    GuardWindow::TryScaleRenderDib(hdc, xDest, yDest, destW, destH,
		                                   bits, bmi, usage, rop))
			return destH;
	}
	return faStretchDIBits(hdc, xDest, yDest, destW, destH, xSrc, ySrc, srcW, srcH,
	                       bits, bmi, usage, rop);
}

BOOL WINAPI hkPrintWindow(HWND hwnd, HDC hdcBlt, UINT nFlags)
{
	HookEngine::DetourScope detourScope;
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
	HookEngine::DetourScope detourScope;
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
	HookEngine::DetourScope detourScope;
	return DISP_CHANGE_SUCCESSFUL;
}

HDESK WINAPI hkOpenDesktopA(LPCSTR lpszDesktop, DWORD dwFlags, BOOL fInherit, ACCESS_MASK dwDesiredAccess)
{
	HookEngine::DetourScope detourScope;
	SetLastError(ERROR_ACCESS_DENIED);
	return NULL;
}

HDESK WINAPI hkOpenInputDesktop(DWORD dwFlags,BOOL fInherit, ACCESS_MASK dwDesiredAccess)
{
	HookEngine::DetourScope detourScope;
	SetLastError(ERROR_ACCESS_DENIED);
	return NULL;
}
