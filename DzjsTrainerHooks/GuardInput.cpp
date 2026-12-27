#include "HooksCommon.h"
#include "GuardInput.h"

// ===== GuardInput ============================================================
// 从 DzjsTrainerHooks.cpp 机械迁出，函数体逐字节保持原样。

HHOOK hMouseHook;
HHOOK hKeyboardHook;
HOOKPROC lpMouseHookfn = NULL;
HOOKPROC lpKeyboardHookfn = NULL;

// ----- 宿主自己装的鼠标/键盘钩子 ---------------------------------------------
// allowControl 打开时这些钩子原样放行 —— 那是「让老师能控制这台机器」的语义，
// 广播全屏时没问题。可窗口化之后它们还挂着，回调照旧吃掉鼠标键盘：用户点桌面、
// 点任务栏都没有反应，看起来就是「什么都拿不到焦点」，而屏幕上一点异样都看不出来
// —— 钩子没有窗口，截图和 WindowFromPoint 都查不到。所以窗口化一生效就把它们
// 摘掉，并记下句柄备查。
struct VInputHookSlot {
	HHOOK hook;
	int   id;
};
static VInputHookSlot g_inputHooks[8] = {};
static SRWLOCK g_inputHookLock = SRWLOCK_INIT;

static bool VIsInputBlockHook(int id)
{
	return id == WH_MOUSE || id == WH_MOUSE_LL || id == WH_KEYBOARD || id == WH_KEYBOARD_LL;
}

static void VRememberInputHook(HHOOK h, int id)
{
	if (!h || !VIsInputBlockHook(id)) return;
	AcquireSRWLockExclusive(&g_inputHookLock);
	int slot = -1;
	for (int i = 0; i < _countof(g_inputHooks); ++i) {
		if (g_inputHooks[i].hook == h) { slot = -2; break; }
		if (!g_inputHooks[i].hook && slot < 0) slot = i;
	}
	if (slot >= 0) {
		g_inputHooks[slot].hook = h;
		g_inputHooks[slot].id = id;
	}
	ReleaseSRWLockExclusive(&g_inputHookLock);
}

static void VForgetInputHook(HHOOK h)
{
	if (!h) return;
	AcquireSRWLockExclusive(&g_inputHookLock);
	for (int i = 0; i < _countof(g_inputHooks); ++i)
		if (g_inputHooks[i].hook == h) { g_inputHooks[i].hook = NULL; g_inputHooks[i].id = 0; }
	ReleaseSRWLockExclusive(&g_inputHookLock);
}

// 广播收完之后的一段时间里不再拦 TDKeybd 的 IOCTL。
//
// 拦它的目的是「老师锁不上」，可宿主自己收尾时也要给驱动发一条解锁 —— 那条要是
// 一起被吞掉，键盘就永远锁着了，比广播期间锁着更像故障（画面早没了，字还是打不
// 出来）。所以跟踪表清空之后放行一阵，让它的收尾照常走完。
static volatile LONG g_kbdRelaxUntil = 0;

void VKeyboardRelax(DWORD ms)
{
	if (!ms) ms = 8000;
	InterlockedExchange(&g_kbdRelaxUntil, static_cast<LONG>(GetTickCount() + ms));
}

bool VKeyboardRelaxed()
{
	const LONG until = g_kbdRelaxUntil;
	if (!until) return false;
	return static_cast<LONG>(GetTickCount() - static_cast<DWORD>(until)) < 0;
}

void VEnsureKeyboardUnlocked()
{
	if (!loaded || !blockKeyboardLock) return;

	// 广播被改成窗口之后，钩子摘干净、BlockInput 也解了，键盘照样可能是死的：
	// 极域的锁压在内核里（TDKeybd），用户态看不见也摸不着。挡住之后的锁命令
	// 只是一半，已经压上的那一半得靠它自己的解锁导出清。定时器 1.2 秒一跳，
	// 这里 2 秒复查一次 —— 原来写的是 6 秒，中间那几秒用户就是「打不了字」，
	// 反馈里说的「还是能锁住」八成是这个空档。
	static volatile LONG lastTick = 0;
	const DWORD now = GetTickCount();
	const LONG last = lastTick;
	if (last != 0 && now - static_cast<DWORD>(last) < 2000) return;
	lastTick = static_cast<LONG>(now);
	VUnHookKeyBoard();
}

void VReleaseBlockingInputHooks()
{
	if (!loaded) return;
	HHOOK list[_countof(g_inputHooks)] = {};
	int n = 0;
	AcquireSRWLockExclusive(&g_inputHookLock);
	for (int i = 0; i < _countof(g_inputHooks); ++i) {
		if (g_inputHooks[i].hook) {
			list[n++] = g_inputHooks[i].hook;
			g_inputHooks[i].hook = NULL;
			g_inputHooks[i].id = 0;
		}
	}
	ReleaseSRWLockExclusive(&g_inputHookLock);
	for (int i = 0; i < n; ++i)
		if (faUnhookWindowsHookEx) faUnhookWindowsHookEx(list[i]);
	// 光标裁剪和 BlockInput 是全局状态，跟窗口无关，解一次就够；宿主之后再调
	// 会被下面那三个钩子挡掉（窗口化生效时它们不再照办）。
	if (faClipCursor) faClipCursor(NULL);
	if (faBlockInput) faBlockInput(FALSE);
	// 用户态这边摘干净了，内核里可能还压着一层：极域锁键盘靠 TDKeybd 过滤驱动，
	// 钩子拆光了键照样进不来。借它自己的导出解一次（老项目里叫 ukt 的那条路）。
	// 节流两秒 —— 这是宿主线程里调宿主自己的函数，每个窗口都调一遍没必要，
	// 它要是内部发消息，调太勤会把线程拖住。
	if (blockKeyboardLock) {
		static volatile LONG lastUnlock = 0;
		const DWORD now = GetTickCount();
		const LONG last = lastUnlock;
		if (last == 0 || now - static_cast<DWORD>(last) >= 2000) {
			lastUnlock = static_cast<LONG>(now);
			VUnHookKeyBoard();
		}
	}
	if (n) VDebugLog(L"input hooks released n=%d", n);
}

LRESULT WINAPI LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam)
{
	LRESULT result = faCallNextHookEx(hMouseHook, nCode, wParam, lParam);
	if (lpMouseHookfn)
		lpMouseHookfn(nCode, wParam, lParam);
	return result;
}

LRESULT WINAPI LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
{
	LRESULT result = faCallNextHookEx(hKeyboardHook, nCode, wParam, lParam);
	if (lpKeyboardHookfn)
		lpKeyboardHookfn(nCode, wParam, lParam);
	return result;
}

VOID WINAPI hkmouse_event(DWORD dwFlags, DWORD dx, DWORD dy, DWORD dwData,  ULONG_PTR dwExtraInfo)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkmouse_event");
	// 只记录：allowControl 为真（默认）时不干预，只在日志里留一条。
	if (!allowControl) {
		VRecordHook(L"mouse_event", L"flags=0x%lX dx=%ld dy=%ld", dwFlags, dx, dy);
		return;
	}
	famouse_event(dwFlags, dx, dy, dwData, dwExtraInfo);
}

UINT WINAPI hkSendInput(UINT cInputs, LPINPUT pInputs, int cbSize)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkSendInput");
	if (!allowControl && loaded) {
		VRecordHook(L"SendInput", L"count=%u", cInputs);
		return cInputs;
	}
	return faSendInput(cInputs, pInputs, cbSize);
}

// A/W 两个版本的参数完全一致（W/A 的差别只在没有 hmod 的那个重载），
// 所以共用一份实现，只把"调哪个原始函数"和"日志里写哪个名字"参数化。
// 原来只钩了 A 版，但实际调用方绝大多数走 W 版 —— 等于漏了一半。
static HHOOK SetWindowsHookExImpl(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD dwThreadId, bool wide)
{
	VTraceHook(wide ? L"hkSetWindowsHookExW" : L"hkSetWindowsHookExA");
	const LPCWSTR name = wide ? L"SetWindowsHookExW" : L"SetWindowsHookExA";
	LONG logIndex = InterlockedIncrement(&inputHookLogCount);
	if (logIndex <= 20)
		VDebugLog(L"%s call index=%ld idHook=%d callback=%p module=%p thread=%lu loaded=%d",
			name, logIndex, idHook, lpfn, hmod, dwThreadId, loaded);

	// 键盘锁单独一路，挡在所有分支之前。三条理由：
	//   · 极域锁键盘不必有广播窗口 —— 教师端单独下一条锁定命令时
	//     VIsWindowedActive() 是假的，挂在这个判据下面等于没拦；
	//   · allowControl 的语义是「教师能远程操作这台机器」，不是「把键盘焊死」；
	//   · allowControl 关着走的是转发钩子那条路，宿主的回调照样能把键吞掉，
	//     所以判断得放在它前面。
	// 返回假句柄而不是 FALSE：有些产品把安装失败当致命错误，直接弹框或者停广播。
	if (loaded && blockKeyboardLock && (idHook == WH_KEYBOARD || idHook == WH_KEYBOARD_LL)) {
		VRecordBlock(L"SetWindowsHookEx", L"keyboard lock blocked idHook=%d", idHook);
		if (logIndex <= 20)
			VDebugLog(L"%s rejected reason=keyboard-lock idHook=%d allowControl=%d windowed=%d",
				name, idHook, allowControl ? 1 : 0, VIsWindowedActive() ? 1 : 0);
		return (HHOOK)1;
	}

	// 只记录：允许教师控制（默认）时不接管极域的输入钩子，原样放行。
	if (allowControl) {
		VRecordHook(name, L"idHook=%d module=%p thread=%lu", idHook, hmod, dwThreadId);
		if (loaded && VIsInputBlockHook(idHook)) {
			// 窗口化已经生效：这几个钩子挂上去就是替宿主把键鼠全吃掉，用户的桌面和
			// 任务栏永远拿不到焦点。不装，给个假句柄让它继续跑 —— 返回 FALSE 有些
			// 产品会当成致命错误，直接弹错误框或者停掉广播。
			if (VIsWindowedActive()) {
				if (logIndex <= 20)
					VDebugLog(L"%s rejected reason=windowed-input-lock idHook=%d", name, idHook);
				return (HHOOK)1;
			}
		}
		HHOOK h = wide ? faSetWindowsHookExW(idHook, lpfn, hmod, dwThreadId)
		               : faSetWindowsHookExA(idHook, lpfn, hmod, dwThreadId);
		// 通常是先装钩子、后建广播窗口：这里只登记，窗口化那一刻再摘。
		VRememberInputHook(h, idHook);
		return h;
	}
	if (loaded)
	{
		if (idHook == WH_CBT) {
			if (logIndex <= 20) VDebugLog(L"%s rejected reason=WH_CBT", name);
			SetLastError(ERROR_ACCESS_DENIED);
			return FALSE;
		}
		if (idHook == WH_MOUSE_LL || idHook == WH_MOUSE || idHook == WH_KEYBOARD_LL || idHook == WH_KEYBOARD) {
			if (hmod == hLibTDMaster) {
				switch (idHook)
				{
				case WH_MOUSE_LL:
					lpMouseHookfn = lpfn;
					hMouseHook = faSetWindowsHookExA(idHook, LowLevelMouseProc, hmod, dwThreadId);
					VOutPutStatus(L"[K] hMouseHook WH_MOUSE_LL hooked 0x%08x", hMouseHook);
					VOutPutStatus(L"[K] lpfn : 0x%08x hmod :  0x%08x dwThreadId : %d", hMouseHook, hmod, dwThreadId);
					return (HHOOK)INVALID_HHOOK_MOUSE;
				case WH_MOUSE:
					lpMouseHookfn = lpfn;
					hMouseHook = faSetWindowsHookExA(idHook, LowLevelMouseProc, hmod, dwThreadId);
					VOutPutStatus(L"[K] hMouseHook WH_MOUSE hooked 0x%08x", hMouseHook);
					VOutPutStatus(L"[K] lpfn : 0x%08x hmod :  0x%08x dwThreadId : %d", hMouseHook, hmod, dwThreadId);
					return (HHOOK)INVALID_HHOOK_MOUSE;
				case WH_KEYBOARD_LL:
					lpKeyboardHookfn = lpfn;
					hKeyboardHook = faSetWindowsHookExA(idHook, LowLevelKeyboardProc, hmod, dwThreadId);
					VOutPutStatus(L"[K] hMouseHook WH_KEYBOARD_LL hooked 0x%08x", hKeyboardHook);
					VOutPutStatus(L"[K] lpfn : 0x%08x hmod :  0x%08x dwThreadId : %d", hMouseHook, hmod, dwThreadId);
					return (HHOOK)INVALID_HHOOK_KEYBOARD;
				}
			}
			if (logIndex <= 20) VDebugLog(L"%s rejected reason=input-hook-blocked", name);
			return FALSE;
		}
	}
	return wide ? faSetWindowsHookExW(idHook, lpfn, hmod, dwThreadId)
	            : faSetWindowsHookExA(idHook, lpfn, hmod, dwThreadId);
}

HHOOK WINAPI hkSetWindowsHookExA(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD dwThreadId)
{
	HookEngine::DetourScope detourScope;
	return SetWindowsHookExImpl(idHook, lpfn, hmod, dwThreadId, false);
}

HHOOK WINAPI hkSetWindowsHookExW(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD dwThreadId)
{
	HookEngine::DetourScope detourScope;
	return SetWindowsHookExImpl(idHook, lpfn, hmod, dwThreadId, true);
}

LRESULT WINAPI hkCallNextHookEx(HHOOK hhk, int nCode, WPARAM wParam, LPARAM lParam) 
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkCallNextHookEx");
	if (hhk == (HHOOK)INVALID_HHOOK_MOUSE) return 0;
	if (hhk == (HHOOK)INVALID_HHOOK_KEYBOARD) return 0;
	return faCallNextHookEx(hhk, nCode, wParam, lParam);
}

BOOL WINAPI hkUnhookWindowsHookEx(HHOOK hhk)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkUnhookWindowsHookEx");
	if (hhk == (HHOOK)INVALID_HHOOK_MOUSE) {
		BOOL rs = faUnhookWindowsHookEx(hMouseHook);
		hMouseHook = NULL;
		VOutPutStatus(L"[K] hMouseHook Unkooked !");
		return rs;
	}
	if (hhk == (HHOOK)INVALID_HHOOK_KEYBOARD) {
		BOOL rs = faUnhookWindowsHookEx(hKeyboardHook);
		hKeyboardHook = NULL;
		VOutPutStatus(L"[K] hKeyboardHook Unkooked !");
		return rs;
	}
	VForgetInputHook(hhk);
	return faUnhookWindowsHookEx(hhk);
}

// ===== 光标与输入封锁 ========================================================
// 光拦 SetWindowsHookEx 不够。极域锁键鼠还有四条路不经过钩子表：
//   ShowCursor(FALSE)  把光标藏掉 —— 用户看到的「鼠标不见了」就是这条
//   ClipCursor         把指针钉在一小块矩形里
//   SetCursorPos       反复把指针拽回原点
//   BlockInput(TRUE)   直接堵住输入
// SetCursor(NULL) 是最后一招：形状清空，指针根本画不出来。
//
// 分三刀：光标可见性（ShowCursor / SetCursor）只看 keepCursorVisible，
// 默认开 —— 允许教师控制不等于让指针消失；键盘封锁（WH_KEYBOARD 钩子 /
// BlockInput）只看 blockKeyboardLock，默认开，跟 allowControl 无关 —— 锁键盘
// 不是「控制」，是让这台机器没法用；鼠标封锁（ClipCursor / SetCursorPos）
// 跟着 allowControl 走，窗口化之后失效。

// 显示计数器是按线程存的（调用方线程），所以只能在调用线程里动它。
// 拦的时候顺手拉回非负：注入常常发生在广播开始之后，计数器可能早就被压成
// 负数，那之后它不再调用，光标就一直看不见 —— 光「挡掉这一次」救不回来。
// 上限给大一点：宿主进全屏前挨个窗口 ShowCursor(FALSE) 是常见写法，压到
// -20 以下不稀奇，32 次拉不回来。
static void VBalanceShowCursor(fnShowCursor p)
{
	if (!p) return;
	for (int i = 0; i < 256; ++i)
		if (p(TRUE) >= 0) break;
}

// IDC_ARROW 是系统共享资源，句柄进程内固定，取一次留着就行。伽卡他卡在
// 消息循环里每帧都 SetCursor(NULL)，一次 LoadCursor 看着不贵，乘上每秒几十次
// 就够看了 —— 何况这调用点本来就在热路径上。
static HCURSOR VArrowCursor()
{
	static HCURSOR s_arrow = NULL;
	HCURSOR a = s_arrow;
	if (!a) {
		a = LoadCursorW(NULL, IDC_ARROW);
		s_arrow = a;
	}
	return a;
}

// 「挡下来」的日志按调用点采样。前 24 条全记，之后每 256 条记一条，带上累计次数。
// 全局计数不够用：SetCursor 这类每帧一次的调用会很快吃满 VRecordBlock 的 500 条额度，
// 之后整份日志都按 1/100 采样，反而把别的记录点一起稀释了。
static LONG VCursorBlockTick()
{
	static volatile LONG total = 0;
	const LONG n = InterlockedIncrement(&total);
	if (n <= 24 || (n % 256) == 0) return n;
	return 0;
}

// 藏光标还有一条路：SetCursor(NULL) 把形状清掉。清掉之后宿主往往不再调
// SetCursor —— 它只在自己那套 WM_SETCURSOR 里补，而那时轮次已经过去了。
// 所以「挡掉」还不够，得在同一个线程里把箭头塞回去。
// 空光标判定在文件后部实现（原先只在那里给巡查用），SetCursor 钩子这里也要用。
static bool VCursorIsBlank(HCURSOR hcur);

static void VRestoreArrowCursor()
{
	if (!faSetCursor) return;
	HCURSOR arrow = VArrowCursor();
	if (arrow) faSetCursor(arrow);
}

int WINAPI hkShowCursor(BOOL bShow)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkShowCursor");
	if (!keepCursorVisible || !loaded) return faShowCursor(bShow);
	if (!bShow) {
		VBalanceShowCursor(faShowCursor);
		VRecordBlock(L"ShowCursor", L"hide blocked");
		// 返回 -1 而不是 0：`while (ShowCursor(FALSE) >= 0);` 是隐藏光标的
		// 常见写法，返回 0 会让宿主卡死在这个循环里。
		return -1;
	}
	return faShowCursor(TRUE);
}

BOOL WINAPI hkClipCursor(const RECT* lpRect)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkClipCursor");
	if (!loaded) return faClipCursor(lpRect);
	// 窗口化之后不再照办：宿主还按全屏那套把指针钉在窗口里，用户连任务栏都要
	// 先把鼠标抢出来。窗口化没生效时保持原样（老师控制照常）。
	if (allowControl && !VIsWindowedActive()) return faClipCursor(lpRect);
	if (!lpRect) return faClipCursor(NULL);
	// 之前被限过就顺手解开，别让旧矩形一直留着。
	faClipCursor(NULL);
	VRecordBlock(L"ClipCursor", L"clip blocked");
	return TRUE;
}

BOOL WINAPI hkSetCursorPos(int X, int Y)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkSetCursorPos");
	if (!loaded) return faSetCursorPos(X, Y);
	if (allowControl && !VIsWindowedActive()) return faSetCursorPos(X, Y);
	// 物理移动鼠标不经过这里，拦掉只影响「程序替用户挪指针」。
	VRecordBlock(L"SetCursorPos", L"x=%d y=%d blocked", X, Y);
	return TRUE;
}

BOOL WINAPI hkBlockInput(BOOL fBlockIt)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkBlockInput");
	if (!loaded) return faBlockInput(fBlockIt);
	if (!blockKeyboardLock && allowControl && !VIsWindowedActive()) return faBlockInput(fBlockIt);
	if (fBlockIt) {
		faBlockInput(FALSE);
		VRecordBlock(L"BlockInput", L"block blocked");
		return TRUE;
	}
	// 解开这一半必须真放行：堵着的状态可能是注入之前就设上的（那时我们还没
	// 接手），这里吞掉就永远解不开 —— 用户看到的是「广播结束键盘还是死的」。
	return faBlockInput(FALSE);
}

HCURSOR WINAPI hkSetCursor(HCURSOR hCursor)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkSetCursor");
	if (!keepCursorVisible || !loaded) return faSetCursor(hCursor);
	if (!hCursor) {
		const LONG seen = VCursorBlockTick();
		if (seen) VRecordBlock(L"SetCursor", L"null blocked #%ld", seen);
		// 只挡不补等于什么都没做：指针在注入前可能已经是 NULL 了，这次挡掉
		// 之后屏幕上照旧没有光标。顺手换回箭头，返回值仍然按「原光标」给。
		HCURSOR previous = hCursor;
		if (faSetCursor) {
			HCURSOR edge = VWindowedEdgeCursorAt(NULL);
			HCURSOR arrow = edge ? edge : VArrowCursor();
			if (arrow) previous = faSetCursor(arrow);
		}
		return previous;
	}
	// Veyon 的 LockWidget 执行 setCursor(Qt::BlankCursor) / setOverrideCursor：
	// Qt 不是调 SetCursor(NULL)，而是塞进来一个「全透明光标」句柄（32x64 单色掩码
	// 全 1，AND=保留屏幕、XOR=0）。这个句柄非 NULL，以前一路放行，鼠标一进锁屏
	// 窗口就消失 —— 「在这个窗口内不允许 Veyon 隐藏鼠标」指的就是它。
	if (VCursorIsBlank(hCursor)) {
		const LONG seen = VCursorBlockTick();
		if (seen) VRecordBlock(L"SetCursor", L"blank blocked #%ld", seen);
		HCURSOR previous = hCursor;
		if (faSetCursor) {
			HCURSOR edge = VWindowedEdgeCursorAt(NULL);
			HCURSOR arrow = edge ? edge : VArrowCursor();
			if (arrow) previous = faSetCursor(arrow);
		}
		return previous;
	}
	// 宿主显式设回箭头时也看一眼边缘：Go/Gio 这类自绘界面把光标固定成箭头，
	// 压在窗口化窗口的边圈上也不会换缩放光标。鼠标不在边缘时 edge 为 NULL，原样放行。
	if (hCursor == VArrowCursor()) {
		HCURSOR edge = VWindowedEdgeCursorAt(NULL);
		if (edge && faSetCursor) return faSetCursor(edge);
	}
	return faSetCursor(hCursor);
}

// ===== 底层同名导出 ==========================================================
// user32 的五个入口在 Win10 上都是 `jmp win32u!NtUser*`。直接拿 win32u 的地址
// （或者 Win7 上 user32 的未文档化 NtUser* 导出）调用就绕过了上面那层，
// 所以同一套判据在底层再走一遍。两边都装时是嵌套调用，各用各的原始指针，
// 不会互相递归。
int WINAPI hkNtUserShowCursor(BOOL bShow)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkNtUserShowCursor");
	if (!keepCursorVisible || !loaded) return faNtUserShowCursor(bShow);
	if (!bShow) {
		VBalanceShowCursor(faNtUserShowCursor);
		VRecordBlock(L"NtUserShowCursor", L"hide blocked");
		return -1;
	}
	return faNtUserShowCursor(TRUE);
}

BOOL WINAPI hkNtUserClipCursor(const RECT* lpRect)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkNtUserClipCursor");
	if (!loaded) return faNtUserClipCursor(lpRect);
	if (allowControl && !VIsWindowedActive()) return faNtUserClipCursor(lpRect);
	if (!lpRect) return faNtUserClipCursor(NULL);
	faNtUserClipCursor(NULL);
	VRecordBlock(L"NtUserClipCursor", L"clip blocked");
	return TRUE;
}

BOOL WINAPI hkNtUserSetCursorPos(int X, int Y)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkNtUserSetCursorPos");
	if (!loaded) return faNtUserSetCursorPos(X, Y);
	if (allowControl && !VIsWindowedActive()) return faNtUserSetCursorPos(X, Y);
	VRecordBlock(L"NtUserSetCursorPos", L"x=%d y=%d blocked", X, Y);
	return TRUE;
}

BOOL WINAPI hkNtUserBlockInput(BOOL fBlockIt)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkNtUserBlockInput");
	if (!loaded) return faNtUserBlockInput(fBlockIt);
	if (!blockKeyboardLock && allowControl && !VIsWindowedActive()) return faNtUserBlockInput(fBlockIt);
	if (fBlockIt) {
		faNtUserBlockInput(FALSE);
		VRecordBlock(L"NtUserBlockInput", L"block blocked");
		return TRUE;
	}
	return faNtUserBlockInput(FALSE);
}

HCURSOR WINAPI hkNtUserSetCursor(HCURSOR hCursor)
{
	HookEngine::DetourScope detourScope;
	VTraceHook(L"hkNtUserSetCursor");
	if (!keepCursorVisible || !loaded) return faNtUserSetCursor(hCursor);
	if (!hCursor) {
		VRecordBlock(L"NtUserSetCursor", L"null blocked");
		HCURSOR previous = hCursor;
		if (faNtUserSetCursor) {
			HCURSOR edge = VWindowedEdgeCursorAt(NULL);
			HCURSOR arrow = edge ? edge : LoadCursorW(NULL, IDC_ARROW);
			if (arrow) previous = faNtUserSetCursor(arrow);
		}
		return previous;
	}
	if (VCursorIsBlank(hCursor)) {
		VRecordBlock(L"NtUserSetCursor", L"blank blocked");
		HCURSOR previous = hCursor;
		if (faNtUserSetCursor) {
			HCURSOR edge = VWindowedEdgeCursorAt(NULL);
			HCURSOR arrow = edge ? edge : LoadCursorW(NULL, IDC_ARROW);
			if (arrow) previous = faNtUserSetCursor(arrow);
		}
		return previous;
	}
	if (hCursor == LoadCursorW(NULL, IDC_ARROW)) {
		HCURSOR edge = VWindowedEdgeCursorAt(NULL);
		if (edge && faNtUserSetCursor) return faNtUserSetCursor(edge);
	}
	return faNtUserSetCursor(hCursor);
}

void VRestoreInputState()
{
	// 只在这批钩子真的装过之后动：没装说明这些调用本来也没被拦，不用管。
	if (!loaded) return;
	if (faClipCursor) faClipCursor(NULL);
	if (faBlockInput) faBlockInput(FALSE);
	if (faShowCursor) {
		// 显示计数器按线程存，可能早被压成负数；加到非负为止。
		for (int i = 0; i < 32 && faShowCursor(TRUE) < 0; ++i) {}
	}
}

// ===== 光标兜底巡查 ==========================================================
// 计数器在别人的线程里，我们的定时器线程拉不动它。QueueUserAPC 的例程会在
// 目标线程进入可警报等待（UI 线程的 GetMessage 就是）时执行，等于借它的手复位。
static VOID CALLBACK VShowCursorApc(ULONG_PTR)
{
	VBalanceShowCursor(faShowCursor);
	// 计数器拉回来只是「允许显示」，形状要是 NULL 照样画不出来。
	VRestoreArrowCursor();
}

// 有的产品不调 ShowCursor，也不调 SetCursor(NULL)，而是换成一个全透明的光标。
// 这种光标计数器正常、CURSOR_SHOWING 也是 1，只能去看位图。
// 两种空光标形态都要认：
//   · 全 0 掩码（大部分产品自己 CreateCursor 出来的空掩码）；
//   · Qt 的 Qt::BlankCursor / setOverrideCursor(BlankCursor)：单色光标，hbmMask
//     高度是两倍，上半（AND）全 0xFF=保留屏幕、下半（XOR）全 0x00=不反色，
//     没有彩色位图（hbmColor=NULL）。以前只查「全 0」，这种全 1 的完全漏掉，
//     鼠标一进 Veyon 锁屏窗口就看不见。
static bool VCursorIsBlank(HCURSOR hcur)
{
	if (!hcur) return true;
	if (hcur == VArrowCursor()) return false;
	ICONINFO ii = {};
	if (!GetIconInfo(hcur, &ii)) return false;
	bool blank = false;
	if (ii.hbmMask) {
		BITMAP bm = {};
		if (GetObjectW(ii.hbmMask, sizeof(bm), &bm) == sizeof(bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
			const int stride = bm.bmWidthBytes > 0 ? bm.bmWidthBytes : ((bm.bmWidth + 31) / 32) * 4;
			const int total = stride * bm.bmHeight;
			if (total > 0 && total <= 16384) {
				BYTE buf[16384];
				if (GetBitmapBits(ii.hbmMask, total, buf) == total) {
					if (ii.hbmColor) {
						// 彩色光标：AND 全 1（透明）且彩色位图 alpha 全 0 → 看不见。
						bool allOnes = true;
						for (int i = 0; i < total; ++i)
							if (buf[i] != 0xFF) { allOnes = false; break; }
						if (allOnes) {
							BITMAP cm = {};
							BYTE cbuf[16384];
							if (GetObjectW(ii.hbmColor, sizeof(cm), &cm) == sizeof(cm) &&
								cm.bmBitsPixel == 32) {
								const int csz = cm.bmWidthBytes * cm.bmHeight;
								if (csz > 0 && csz <= 16384 &&
									GetBitmapBits(ii.hbmColor, csz, cbuf) == csz) {
									bool alphaZero = true;
									for (int i = 3; i < csz; i += 4)
										if (cbuf[i]) { alphaZero = false; break; }
									blank = alphaZero;
								}
							}
						}
					} else {
						// 单色光标：上下两半（AND + XOR）。
						const int half = total / 2;
						bool andOnes = true, xorZero = true;
						for (int i = 0; i < half; ++i)
							if (buf[i] != 0xFF) { andOnes = false; break; }
						for (int i = half; i < total; ++i)
							if (buf[i] != 0x00) { xorZero = false; break; }
						blank = andOnes && xorZero;
					}
				}
			}
		}
	}
	if (ii.hbmMask) DeleteObject(ii.hbmMask);
	if (ii.hbmColor) DeleteObject(ii.hbmColor);
	return blank;
}

void VEnsureCursorVisible()
{
	if (!keepCursorVisible || !loaded || !faShowCursor) return;

	CURSORINFO ci = { sizeof(ci) };
	if (!GetCursorInfo(&ci)) return;
	const bool blank = (ci.flags & CURSOR_SHOWING) && VCursorIsBlank(ci.hCursor);
	if ((ci.flags & CURSOR_SHOWING) && !blank) return;

	// 定时器 1.2 秒一趟，别把 APC 队列灌满。
	static volatile LONG lastTick = 0;
	const DWORD now = GetTickCount();
	const LONG last = lastTick;
	if (last != 0 && now - static_cast<DWORD>(last) < 3000) return;
	lastTick = static_cast<LONG>(now);

	// 该复位的是**指针底下那个窗口**的线程：光标显不显示由它说了算。
	// 前台窗口经常是训练器自己，拿它复位等于对着空气使劲。只管本进程的窗口，
	// 指针压在别人家窗口上时不用管 —— 那边的计数器本来就没被动过。
	const DWORD selfPid = GetCurrentProcessId();
	DWORD tid = 0;
	HWND under = WindowFromPoint(ci.ptScreenPos);
	if (under) {
		DWORD pid = 0;
		const DWORD t = GetWindowThreadProcessId(under, &pid);
		if (pid == selfPid) tid = t;
	}
	if (!tid) {
		HWND fg = GetForegroundWindow();
		if (fg) {
			DWORD pid = 0;
			const DWORD t = GetWindowThreadProcessId(fg, &pid);
			if (pid == selfPid) tid = t;
		}
	}
	if (!tid) return;

	HANDLE hThread = OpenThread(THREAD_SET_CONTEXT, FALSE, tid);
	if (!hThread) {
		VRecordBlock(L"cursor", L"hidden tid=%lu open failed error=%lu", tid, GetLastError());
		return;
	}
	QueueUserAPC(reinterpret_cast<PAPCFUNC>(VShowCursorApc), hThread, 0);
	CloseHandle(hThread);
	VRecordBlock(L"cursor", L"hidden flags=%X hcur=%p blank=%d apc tid=%lu",
		ci.flags, ci.hCursor, blank ? 1 : 0, tid);
}
