#pragma once

#include "stdafx.h"

#define MAIN_WND_CLS_NAME L"DzjsTrainerNativeWindow"
#define MAIN_WND_NAME L"Dzjs Trainer \u00b7 \u8bbe\u5907\u9632\u62a4\u4e2d\u5fc3"

#ifdef DZJSTRAINERUI_EXPORTS

#include <ShellAPI.h>
#include <objidl.h>
#include <gdiplus.h>
#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "../DzjsTrainer/TrainerWorker.h"
#include "../DzjsTrainer/Logger.h"
#include "../DzjsTrainerUpdater/DzjsTrainerUpdater.h"
#include "DriverManager.h"
// 更新探测的上下文。探测必须离开 UI 线程 —— 见 CheckForUpdate 里的说明。
struct UpdateProbeContext {
	HWND window = nullptr;
	bool byUser = false;
	bool ok = false;
	// 探测开始时刻（GetTickCount64）。结果日志里要记总耗时 —— 「点了没反应」
	// 这类描述只有配上毫秒数才能分清是慢在进程内握手、子进程启动，还是读文件。
	unsigned long long startedAt = 0;
	// 走的是子进程回退路径。主程序进程里的 TLS 是坏的，正常情况下都是 true。
	bool viaSubprocess = false;
	// 连"有没有网络"这一关都没过，没发出任何请求。
	bool offline = false;
	JUpdaterManifestInfo manifest = {};
};

// 教师端启动上下文。释放内嵌的 JiYuTeacherGui.exe / msvcp140.dll（可能要和磁盘
// 上那份逐字节比 2 MB）以及 CreateProcess 都可能被磁盘、杀软拖到几百毫秒以上，
// 一律在后台线程做，结果整包交回 UI 线程；界面在等的时候照常重绘、响应输入。
// 线程只写这个结构，不碰 MainWindow；PostMessage 失败（窗口已销毁）时由线程
// 自己收尾进程并 delete。
struct TeacherLaunchContext {
	HWND window = nullptr;
	bool created = false;
	DWORD error = 0;
	DWORD processId = 0;
	HANDLE process = nullptr;
	std::wstring executable;
	// 教师端根本没释放出来时给用户看的原因（JTAppTeacherGuiFailureDirect）。
	std::wstring failure;
	bool hasFileInfo = false;
	unsigned long long fileSize = 0;
	DWORD writtenHigh = 0;
	DWORD writtenLow = 0;
};

// 教师端崩溃后从 Application 事件日志里取崩溃模块的那次读取。日志可能有
// 几十 MB，老 API 一次 64 KB 往回翻，绝不能放在 UI 线程的 200 ms 轮询里。
// 后台线程写完后把 done 置成 true 就不再碰这个结构；UI 线程看到 done 才读。
struct TeacherCrashProbeResult {
	std::atomic<bool> done{ false };
	bool found = false;
	std::wstring module;
	std::wstring moduleVersion;
	std::wstring code;
	std::wstring offset;
	std::wstring modulePath;
};

class MainWindow : public TrainerWorkerCallback
{
public:
	MainWindow();
	~MainWindow();

	HWND get_hwnd() const { return _hWnd; }
	bool isValid() const { return _hWnd != nullptr; }
	int RunLoop();
	void Close();

	void OnUpdateStudentMainInfo(bool running, LPCWSTR fullPath, DWORD pid, bool byuser) override;
	void OnUpdateState(TrainerStatus status, LPCWSTR textMain, LPCWSTR textMore) override;
	void OnUpdateEduHosts(int count, LPCWSTR summary, LPCWSTR installed) override;
	void OnResolveBlackScreenWindow() override;
	void OnBeforeSendStartConf() override;
	HWND GetMainHWND() override { return _hWnd; }
	void OnSimpleMessageCallback(LPCWSTR text) override;
	void OnAllowGbTop() override;
	void OnShowHelp() override;
	void OnShutdownBlocked(LPCWSTR api) override;
	void OnCustomInjectResult(DWORD pid, bool unload, bool ok, LPCWSTR status) override;

private:
	// 后台线程（worker）调过来的回调只能进这里排队，由 UI 线程执行。
	// 所有界面更新统一经由它切回 UI 线程，worker 线程不碰 HWND/GDI。
	void RunOnUi(std::function<void()> fn);
	void DrainUiTasks();
	DWORD uiThreadId = 0;
	std::mutex uiTaskMutex;
	std::deque<std::function<void()>> uiTasks;
	struct TeacherBackend;
	// 顺序即侧栏顺序，也即 Page 的整数值（导航用 static_cast<int>(page) 反查）。
	// 前 9 项是功能页（工作区），后 6 项是社区与帮助；侧栏在两组之间加分组标题。
	enum class Page { Overview, Protection, Replacement, Advanced, Injection, Network, Repair, DriverMgr, Logs,
		Notice, Chat, Market, Community, Sponsors, About };

	struct LogEntry {
		std::wstring text;
		LogLevel level;
	};

	// 「防护策略」页右上角那块驱动状态。
	// XDriverLoaded() 只说明本进程有没有打开设备句柄 —— 驱动被别的实例加载时
	// 它是 FALSE，据此写「没装」会误导。所以顺带问一次 SCM，把「服务在跑但本
	// 程序没连上」和「服务根本没起来」分开显示。
	struct DriverStatusInfo {
		bool handleOpen = false;
		bool serviceExists = false;
		bool serviceRunning = false;
		std::wstring serviceName;
		// 往返一次 CTL_HEARTBEAT 的耗时（微秒），-1 表示没连上或没测到。
		int latencyUs = -1;
		// 0 表示还没采样过。Paint 在 hover 动画里一秒会被叫几十次，
		// 缓存 1.5 秒，加载/卸载之后调用 InvalidateDriverStatus() 直接作废。
		unsigned long long sampledAt = 0;
	};

	HWND _hWnd = nullptr;
	// 自绘、命中测试、布局都按 96 DPI 的逻辑坐标写；物理像素只出现在三处：
	// 后备位图尺寸、BitBlt、原生子窗口的 HWND 位置。uiScale = 当前 DPI / 96，
	// Per-Monitor V2 下窗口被拖到另一块屏时会变。
	float uiScale = 1.0f;
	void ApplyDpiChange(int dpi, const RECT* suggested);
	void PointToLogical(POINT& point) const;
	void RebuildControlFont();
	int ToPhysical(int logical) const { return static_cast<int>(lround(static_cast<double>(logical) * uiScale)); }
	int ToLogical(int physical) const { return static_cast<int>(lround(static_cast<double>(physical) / uiScale)); }
	ULONG_PTR gdiplusToken = 0;
	Gdiplus::Bitmap* backBuffer = nullptr;
	int backBufferWidth = 0;
	int backBufferHeight = 0;
	// 后备缓冲改成 DIB 段：GDI+ 直接画进 DIB，最后用 BitBlt 推到窗口 DC。
	// 实测 BitBlt 0.07 ms vs Graphics::DrawImage 3.20 ms（1120x760）。
	HBITMAP backBufferDib = nullptr;
	HDC backBufferDc = nullptr;
	HGDIOBJ backBufferPreviousBitmap = nullptr;
	void* backBufferBits = nullptr;
	bool EnsureBackBuffer(int width, int height);
	void ReleaseBackBuffer();
	void LogPaintDuration(double milliseconds);
	NOTIFYICONDATAW nid{};
	bool trayIconRegistered = false;
	HMENU hMenuTray = nullptr;
	int WM_TASKBARCREATED = 0;
	int hotkeyShowHide = 0;
	int hotkeySwFull = 0;
	HHOOK keyboardInputHook = nullptr;
	HHOOK mouseInputHook = nullptr;
	HANDLE inputHookThread = nullptr;
	HANDLE inputHookReadyEvent = nullptr;
	DWORD inputHookThreadId = 0;
	DWORD inputHookInstallError = ERROR_SUCCESS;

	Logger* currentLogger = nullptr;
	TrainerWorker* currentWorker = nullptr;
	HFONT controlFont = nullptr;
	HBRUSH controlSurfaceBrush = nullptr;
	// 高级配置页的输入框底色，必须和自绘的圆角输入框填充一致，
	// 否则原生控件的方块背景会从圆角里露出来。
	HBRUSH advancedFieldBrush = nullptr;
	// 进程选择器的搜索框是原生 EDIT，底色同样要和自绘的圆角框对齐。
	HBRUSH processPickerFieldBrush = nullptr;
	// 反馈弹窗里三个 EDIT 的方底色。必须和自绘圆角框的填充同色，
	// 否则圆角里会露出一个颜色略深的方块。
	HBRUSH feedbackFieldBrush = nullptr;
	HWND processPickerSearchEdit = nullptr;
	WNDPROC processPickerSearchEditProc = nullptr;
	std::array<HWND, 15> networkControls{};
	HWND teacherHostWindow = nullptr;
	HWND teacherLaunchButton = nullptr;
	HANDLE teacherProcess = nullptr;
	DWORD teacherProcessId = 0;
	HWND teacherChildWindow = nullptr;
	bool teacherLaunchPending = false;
	// 没等到 FLTK 窗口时不再杀进程，而是让教师端以自己的窗口独立运行。
	bool teacherStandalone = false;
	ULONGLONG teacherLaunchDeadline = 0;
	// 抓不到教师端窗口时，每秒把子进程的顶层窗口往日志里记一遍的上次时刻。
	ULONGLONG teacherWindowDumpAt = 0;
	// 启动那一刻的 tick。崩溃时要能说出「起来多久死的」—— 6 秒和 60 秒指向
	// 的原因完全不是一回事。
	ULONGLONG teacherLaunchTick = 0;
	// 这次启动有没有弹过崩溃说明。轮询会反复进来，弹窗只该出现一次。
	bool teacherCrashExplained = false;
	// 崩溃退出时事件日志是 WER 服务事后写的，进程刚死那一刻多半还读不到。
	// 记录挂起到 deadline，之后每个轮询周期再读一次，读到或者超时就收尾。
	bool teacherCrashPending = false;
	ULONGLONG teacherCrashDeadline = 0;
	DWORD teacherCrashExitCode = 0;
	ULONGLONG teacherCrashElapsed = 0;
	// 启动/关闭/崩溃探针的跨 tick 状态（teacherLaunchInProgress、teacherStopRequested、
	// teacherStopDeadline、teacherCrashProbe）放在 MainWindow.cpp 的文件级静态里：
	// MainWindow.h 被 App.cpp 等多个编译单元包含，不能为这几个字段改类布局。
	HWND teacherRefreshButton = nullptr;
	HWND teacherViewButton = nullptr;
	HWND teacherChatInput = nullptr;
	HWND teacherChatButton = nullptr;
	HWND teacherBlackButton = nullptr;
	HWND teacherUnlockButton = nullptr;
	HWND teacherShutdownButton = nullptr;
	HWND teacherRebootButton = nullptr;
	HWND teacherStudentList = nullptr;
	std::unique_ptr<TeacherBackend> teacherBackend;
	std::vector<std::string> teacherDisplayedIps;
	std::array<HWND, 3> advancedControls{};
	// 快捷键框改成自绘：原生 HOTKEY 控件会自己画一圈直角黑边，和圆角卡片冲突。
	// 值沿用 HOTKEY 控件的编码（HIBYTE = 修饰键位，LOBYTE = 虚拟键码），
	// 这样 SysHlp::HotKeyCtlToKeyCode 不用改。
	int hotkeyFakeFullValue = 1606;
	int hotkeyShowHideValue = 1604;
	int hotkeyCaptureIndex = -1;
	std::array<RECT, 2> advancedHotkeyRect{};
	// Custom process injection page
	std::array<RECT, 3> customInjectRects{};
	std::wstring customInjectStatus = L"\u5c31\u7eea";
	std::wstring customInjectList;
	// 「自动接管其他电子教室」开关：以前只能改 ini，界面上要能看到、能关掉。
	RECT eduCompatToggleRect{};
	bool eduCompatAutoInject = true;
	// 其他电子教室宿主的现状，由 OnUpdateEduHosts 推过来，概览页和注入页共用。
	// eduInstalledSummary 是冷识别到的「已安装但没在运行」，例如「红蜘蛛、Veyon」。
	int eduHostCount = 0;
	std::wstring eduHostSummary;
	std::wstring eduInstalledSummary;

	// 进程选择弹窗：和更新弹窗共用一套窗口内自绘模态卡片，不再弹原生对话框。
	// 原生 STATIC/EDIT/BUTTON 是直角灰底 + 系统标题栏，和这套圆角玻璃界面两套皮。
	struct ProcessPickerEntry {
		DWORD pid = 0;
		std::wstring name;
		std::wstring path;
		bool is64 = false;
		bool bitnessKnown = false;   // 打不开进程句柄时位数未知，别硬标成 32 位
		bool self = false;           // 训练器自身：唯一不给注入的目标
		bool critical = false;       // 系统关键进程：只做提示，不拦
		bool injected = false;
	};
	enum class ProcessPickerMode { None, Inject, Unload };
	struct ProcessPickerState {
		ProcessPickerMode mode = ProcessPickerMode::None;
		float appear = 0.0f;
		std::wstring filter;
		std::vector<ProcessPickerEntry> entries;
		std::vector<int> visible;   // 过滤后的下标，指向 entries
		// 多选：与 entries 平行的勾选位。选中状态跟着进程走，不跟着行号走，
		// 所以过滤、滚动、刷新都不会把别人的勾错位。
		std::vector<unsigned char> checked;
		int cursor = -1;            // 焦点行，指向 visible
		int anchor = -1;            // Shift 连选的起点，指向 visible
		int scroll = 0;
		int rowCount = 0;
		int hoverRow = -1;
		std::wstring status;
		// 后台注入/卸载进行中：逐个把结果回填，全部回来后统一弹总结。
		bool busy = false;
		bool jobUnload = false;
		struct JobItem { DWORD pid = 0; std::wstring name; };
		std::vector<JobItem> jobItems;
		size_t jobNext = 0;
		int jobSucceeded = 0;
		std::vector<std::wstring> jobFailed;
		std::wstring jobLastStatus;
	};
	ProcessPickerState processPicker;
	void StartNextProcessPickerJob();
	void FinishProcessPickerJob();
	RECT processPickerCardRect{};
	RECT processPickerListRect{};
	RECT processPickerSearchRect{};
	RECT processPickerPrimaryRect{};
	RECT processPickerSecondaryRect{};
	RECT processPickerRefreshRect{};
	RECT processPickerSelectAllRect{};
	std::array<RECT, 14> processPickerRowRects{};
	bool ProcessPickerVisible() const { return processPicker.mode != ProcessPickerMode::None; }
	int advancedTab = 0;
	int advancedKillMode = 1;
	int advancedInjectMode = 0;
	bool advDisableDriver = false;
	bool advSelfProtect = true;
	bool advAutoForceKill = false;
	bool advStrictWindow = false;
	bool advHideOutput = true;
	bool advHideTaskbar = false;
	bool advController = true;
	bool advAlwaysUpdate = true;
	bool advForceCurrentDir = false;
	bool advDisableWatchdog = false;
	bool advInjectMaster = false;
	bool advInject64 = false;
	mutable std::mutex stateMutex;
	std::vector<LogEntry> logs;

	Page page = Page::Overview;
	int hoverTarget = -1;
	int pressTarget = -1;
	// 交互元素比早期多得多（导航 13 + 页面按钮 + 诊断列表行 + 系统修复的 24 格），
	// 原来 80 个槽，后来 152 也不够，2026-12-06 扩到 200，驱动管理页再扩到 220。
	// 弹窗越来越多，槽位跟着扩；索引不做边界检查，加 id 时记得同步这里。
	std::array<float, 320> hoverProgress{};
	// 开关滑块的插值位置（0=关，1=开）。防护策略 7 个、高级配置 6 个，
	// 两页分槽（0-7 / 8-15），否则翻页时滑块会串味。
	std::array<float, 24> toggleMotion{};
	// 一帧的真实时长，让滑块动画按时间推进而不是按帧数（否则重绘频率一变速度就变）。
	double frameDelta = 1.0 / 60.0;
	ULONGLONG lastPaintTick = 0;
	bool toggleAnimating = false;
	// 键盘焦点。用 Tab 在可点区域之间移动，Enter/Space 触发，Esc 取消。
	int focusTarget = -1;
	enum class ButtonStyle { Primary, Tonal, Ghost, Danger };
	void PaintButton(Gdiplus::Graphics& g, const Gdiplus::RectF& rect, LPCWSTR label,
		int hoverId, ButtonStyle style, float radius = 10.0f, int icon = -1, bool enabled = true);
	double pageMotion = 1.0;
	// 侧栏选中指示器的浮点位置（单位＝条目序号）。翻页时在两条之间滑动，
	// 直接跳到目标位置会让整个界面显得生硬。
	float navIndicator = 0.0f;
	double pulse = 0.0;
	// 动画定时器按需启停：没有动画时不再每 16 ms 醒一次。
	bool animationTimerRunning = false;
	ULONGLONG lastAnimationTick = 0;
	bool darkMode = false;
	// 没手动点过主题按钮就跟随系统的浅色/深色设置；点过之后本次运行内以手动为准。
	bool themeFollowsSystem = true;
	void ApplyTheme(bool dark, bool fromSystem);
	bool firstShow = true;
	bool isUserCancel = false;
	bool closeButtonClickPending = false;
	// 电源菜单里的关机/重启会先把这一位立起来 —— 只有自己发起的关机才放行，
	// 别的进程（电子教室、关机脚本）来的请求一律拦下。
	bool allowShutdown = false;
	bool mouseTracking = false;
	bool hideTipShowed = false;
	bool setTopMost = false;
	bool topMostUiAccessBand = false;
	// 普通置顶的 50ms 重设循环是否在跑。超级置顶不需要它。
	bool topmostKeepTimerRunning = false;
	bool studentRunning = false;
	bool currentControlled = false;
	DWORD studentPid = 0;
	TrainerStatus currentStatus = TrainerStatusNotFound;
	// 状态文案在守护线程回报之前就会显示在概览页，默认值不能留英文。
	std::wstring statusTitle = L"\u6b63\u5728\u521d\u59cb\u5316";
	std::wstring statusDetail = L"\u6b63\u5728\u8fde\u63a5\u9632\u62a4\u670d\u52a1";
	std::wstring studentPath = L"\u672a\u68c0\u6d4b\u5230";
	std::wstring toastText;
	ULONGLONG toastUntil = 0;
	ULONGLONG toastStart = 0;

	bool setAllowAllRunOp = true;
	bool setAllowGbTop = false;
	bool setAllowMonitor = true;
	// 2026-11-14 起「默认只记录不拦截」：下面这些"允许"类开关默认放行，
	// "阻止"类开关默认关闭。用户打开某一项，注入的钩子才会真的动手。
	bool setAllowControl = true;
	bool setProhibitKillProcess = false;
	bool setProhibitCloseWindow = false;
	bool setBandAllRunOp = false;
	// 新增的两个拦截项：窗口操作 / 极域驱动访问。
	bool setBlockWindowOps = false;
	bool setBlockDriverAccess = false;
	// 强制窗口化：电子教室请求全屏时，把窗口改成工作区里的一块（可拖动缩放），
	// 而不是直接吞掉请求。档位是窗口占工作区的百分比，按 50/60/70/80/90 循环。
	bool setForceWindowed = true;
	int  setWindowedPercent = 70;
	// 全屏请求先问一句：答「是」放行，答「否」才改成窗口。关掉就是直接改窗口。
	// 默认关：框是从宿主自己的 UI 线程弹的，等回答的这段时间宿主整条线程停住 ——
	// 广播画面不刷新、点击不响应，框还常被广播层压在后面看不见（实测最长 41 秒）。
	bool setAskFullScreen = false;
	// Information-stream protection is deliberately session-only.  It is reset
	// when the program exits and is never written to the normal settings file.
	bool temporaryVideoProtection = false;
	std::wstring temporaryVideoMode = L"image";
	std::wstring temporaryVideoImagePath;
	std::wstring temporaryVideoFilePath;
	bool temporaryVideoLoop = true;
	std::unique_ptr<Gdiplus::Image> temporaryVideoPreview;
	bool setDoNotShowTrayIcon = false;
	int autoShutSec = 0;

	std::array<RECT, 15> navRects{};
	std::array<RECT, 5> actionRects{};
	std::array<RECT, 10> toggleRects{};
	// 「强制窗口化」卡片里那颗百分比胶囊的命中区。点一下换下一档。
	RECT windowedPctRect{};
	// 同一张卡片里的「询问 / 直改」胶囊。
	RECT windowedAskRect{};
	RECT temporaryVideoEnableRect{};
	RECT temporaryVideoImageModeRect{};
	RECT temporaryVideoFileModeRect{};
	RECT temporaryVideoImagePickerRect{};
	RECT temporaryVideoFilePickerRect{};
	RECT temporaryVideoLoopRect{};
	RECT temporaryVideoPreviewRect{};
	// 一键恢复：同时解除「信息流保护」和「允许教师查看屏幕」两个遮挡来源。
	RECT restoreTeacherViewRect{};
	RECT themeRect{};
	RECT superTopMostRect{};
	RECT exportLogRect{};
	RECT saveSettingsRect{};
	RECT advancedSettingsRect{};
	// 「防护策略」右上角那个按钮只占一块位置，按驱动状态二选一命中：
	// 没加载时是绿色「加载主驱动」(driverLoadRect)，在跑时是「卸载主驱动」。
	RECT driverLoadRect{};
	RECT driverUnloadRect{};
	DriverStatusInfo driverStatus;
	std::array<RECT, 2> advancedTabRects{};
	std::array<RECT, 12> advancedToggleRects{};
	std::array<RECT, 3> advancedKillRects{};
	std::array<RECT, 2> advancedInjectRects{};
	RECT advancedSaveRect{};
	RECT networkProjectRect{};
	RECT aboutUpdateRect{};
	RECT aboutFeedbackRect{};
	RECT aboutGroupRect{};
	RECT aboutCreditRects[5]{};
	RECT aboutExitRect{};
	HWND aboutExitButton = nullptr;
	RECT teacherLaunchRect{};

	static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
	static LRESULT CALLBACK KeyboardInputProc(int, WPARAM, LPARAM);
	static LRESULT CALLBACK MouseInputProc(int, WPARAM, LPARAM);
	static DWORD WINAPI InputHookThreadProc(LPVOID);
	static bool IsProtectedInputTarget(HWND, DWORD*);
	static void NotifyInjectedInput(bool, DWORD);
	static MainWindow* FromWindow(HWND hwnd);
	bool RegisterWindowClass();
	bool Initialize();
	void Paint();
	void PaintLaunchSplash(Gdiplus::Graphics& g, int width, int height, float masterOpacity);
	void StartLaunchSplash();
	void FinishLaunchSplash();
	// 启动画面结束（播完或被跳过）：接着提示许可协议、弹出启动公告。
	void OnLaunchSplashFinished();
	// 启动动画：主窗口首次显示时在窗口里播放一遍（约 3.3 秒，可点击或按键跳过）。
	bool launchSplashActive = false;
	ULONGLONG launchSplashStart = 0;
	void PaintOverview(Gdiplus::Graphics& g, int width, int height, int offsetY);
	void PaintProtection(Gdiplus::Graphics& g, int width, int height, int offsetY);
	void PaintLogs(Gdiplus::Graphics& g, int width, int height, int offsetY);
	void PaintAdvanced(Gdiplus::Graphics& g, int width, int height, int offsetY);
	void PaintNetwork(Gdiplus::Graphics& g, int width, int height, int offsetY);
	void PaintAbout(Gdiplus::Graphics& g, int width, int height, int offsetY);
	void PaintNavigation(Gdiplus::Graphics& g, int height);
	void PaintHeader(Gdiplus::Graphics& g, int width);
	void PaintToast(Gdiplus::Graphics& g, int width, int height);
	void EnsureAnimationTimer();
	int HitTargetAt(POINT point);
	// 焦点目标与 hover id 共用同一套编号，方便复用命中判断。
	bool TargetRect(int target, RECT* rect) const;
	std::vector<int> FocusableTargets() const;
	void MoveFocus(bool backwards);
	bool ActivateFocus();
	float AnimateToggle(int index, bool on);
	// 主色按钮的 hover / 按下态统一走这里，省得每处自己拼颜色。
	void PaintPrimaryButton(Gdiplus::Graphics& g, const Gdiplus::RectF& rect, LPCWSTR label,
		int hoverId, float radius = 20.0f);
	void UpdateHover(POINT point);
	void HandleClick(POINT point);
	void CheckForUpdate(bool byUser);
	// 内置更新：下载 + 校验 + 替换都在本进程里做，走独立线程，进度用消息回报。
	static DWORD WINAPI UpdateDownloadThreadProc(LPVOID parameter);
	void OnUpdateDownloadState(WPARAM wParam, LPARAM lParam);
	// 子进程下载时回传的进度（total 在 wParam、done 在 lParam）。
	void OnChildDownloadProgress(WPARAM wParam, LPARAM lParam);
	// 探测结果回到 UI 线程后处理（比对版本、弹确认框、必要时启动更新器）。
	void FinishUpdateProbe(const UpdateProbeContext& probe);
	// 更新的确认 / 进度 / 失败都用窗口内的自绘卡片，不再弹 MessageBox。
	// 系统消息框是直角白底，和这套圆角界面完全不搭，而且进度条画不上去。
	enum class UpdateDialogMode { None, Confirm, Download, Done, Failed };
	struct UpdateDialogState {
		UpdateDialogMode mode = UpdateDialogMode::None;
		std::wstring url;
		std::wstring version;
		std::wstring currentVersion;
		std::wstring notes;
		std::wstring sha256;
		std::wstring status;
		int percent = -1;
		unsigned long long done = 0;
		unsigned long long total = 0;
		float appear = 0.0f;    // 入场：0→1
		float progress = 0.0f;  // 进度条插值位置（0..1）
		float sweep = 0.0f;     // 总长度未知时的走动相位
	};
	UpdateDialogState updateDialog;
	RECT updateDialogPrimaryRect{};
	RECT updateDialogSecondaryRect{};
	bool UpdateDialogVisible() const { return updateDialog.mode != UpdateDialogMode::None; }
	// 「防护状态」快捷卡点开的信息面板。内容在打开那一刻采一次快照 ——
	// 用户是来看"现在是什么情况"的，不是来看数字在眼前变来变去的。
	struct ProtectInfoRow {
		std::wstring label;
		std::wstring value;
	};
	bool protectDialogVisible = false;
	float protectDialogAppear = 0.0f;
	std::wstring protectHeadline;
	std::wstring protectSummary;
	std::vector<ProtectInfoRow> protectRows;
	RECT protectDialogCloseRect{};
	bool ProtectDialogVisible() const { return protectDialogVisible; }
	bool ModalDialogVisible() const {
		return UpdateDialogVisible() || ProcessPickerVisible() || ProtectDialogVisible() ||
			FeedbackDialogVisible() || MarketDialogVisible() || AgreementDialogVisible() ||
			AppPromptVisible() || NoticePopupVisible();
	}
	void PaintProtectDialog(Gdiplus::Graphics& g, int width, int height);
	void OpenProtectDialog();
	void CloseProtectDialog();
	int HitProtectDialogAt(POINT point) const;
	bool HandleProtectDialogClick(POINT point);
	// 「意见反馈」：自绘卡片 + 三个原生 EDIT。描述和复现步骤都必填 ——
	// 只有一句"用不了"的反馈，没有上下文也没法查。
	bool feedbackDialogVisible = false;
	float feedbackDialogAppear = 0.0f;
	bool feedbackSubmitting = false;
	bool feedbackSubmitFailed = false;
	std::wstring feedbackStatus;
	HWND feedbackDescEdit = nullptr;
	HWND feedbackReproEdit = nullptr;
	HWND feedbackContactEdit = nullptr;
	WNDPROC feedbackEditProc = nullptr;
	RECT feedbackDescRect{};
	RECT feedbackReproRect{};
	RECT feedbackContactRect{};
	RECT feedbackCancelRect{};
	RECT feedbackSubmitRect{};
	bool FeedbackDialogVisible() const { return feedbackDialogVisible; }
	void PaintFeedbackDialog(Gdiplus::Graphics& g, int width, int height);
	// 「赞助者」页：名单由服务器签名下发（上下行都签），不做本地缓存 ——
	// 每次进入这一页重新取一次，取不到就照实说，不当成"没人赞助"。
	struct SponsorEntry {
		std::wstring name;
		std::wstring note;
	};
	bool sponsorLoading = false;
	bool sponsorLoadFailed = false;
	std::wstring sponsorStatus;
	std::vector<SponsorEntry> sponsorLollipop;
	std::vector<SponsorEntry> sponsorMilktea;
	RECT sponsorRefreshRect{};
	RECT sponsorSupportRect{};
	void PaintSponsors(Gdiplus::Graphics& g, int width, int height, int offsetY);
	// 「公告栏」页：服务器下发的应用内公告，可同时存在多条，置顶优先。
	// 走加密接口 purpose=notice，不需要登录；纯只读列表，拉取失败可点刷新重试。
	struct NoticeItem {
		std::wstring id;
		std::wstring title;
		std::wstring body;
		std::wstring when;
		bool pinned = false;
	};
	bool noticeLoading = false;
	bool noticeLoadFailed = false;
	std::wstring noticeStatus;
	std::vector<NoticeItem> notices;
	int noticeScroll = 0;             // 列表滚动位置（逻辑像素）
	float noticeContentHeight = 0.0f; // 上次绘制算出的总内容高，滚轮据此夹紧
	RECT noticeViewportRect{};
	RECT noticeRefreshRect{};
	void EnterNoticePage();
	void StartNoticeFetch(bool userInitiated, bool startup = false);
	void FinishNoticeFetch(bool ok, const std::string& body, const std::wstring& error);
	void PaintNotice(Gdiplus::Graphics& g, int width, int height, int offsetY);
	void ScrollNotice(int notches);
	int HitNoticePageAt(POINT point) const;

	// 启动后的公告提示（伪窗口）：不占系统对话框，画在主界面上的圆角卡片。
	bool noticePopupVisible = false;
	bool noticePopupPending = false;
	bool noticeStartupFetchPending = false;
	float noticePopupAppear = 0.0f;
	float noticePopupScroll = 0.0f;
	float noticePopupContentHeight = 0.0f;
	RECT noticePopupViewportRect{};
	RECT noticePopupPrimaryRect{};
	RECT noticePopupSecondaryRect{};
	std::vector<NoticeItem> noticePopupItems;
	bool NoticePopupVisible() const { return noticePopupVisible; }
	void TryShowNoticePopup();
	void OpenNoticePopup();
	void CloseNoticePopup();
	void PaintNoticePopup(Gdiplus::Graphics& g, int width, int height);
	int HitNoticePopupAt(POINT point) const;
	bool HandleNoticePopupClick(POINT point);
	void ScrollNoticePopup(int notches);

	// 许可协议（自绘伪窗口）：启动画面播完后询问；同意写 ini，不同意卸载驱动并关闭。
	bool agreementDialogVisible = false;
	float agreementDialogAppear = 0.0f;
	bool agreementPrompted = false;
	RECT agreementPrimaryRect{};
	RECT agreementSecondaryRect{};
	bool AgreementDialogVisible() const { return agreementDialogVisible; }
	void PromptAgreementIfNeeded();
	void ShowAgreementDialog();
	void AcceptAgreement();
	void DeclineAgreement();
	void PaintAgreementDialog(Gdiplus::Graphics& g, int width, int height);
	int HitAgreementDialogAt(POINT point) const;
	bool HandleAgreementDialogClick(POINT point);

	// 通用提示 / 确认弹窗：替换各处原生 MessageBox，样式跟主界面一致。
	struct AppPromptState {
		bool visible = false;
		float appear = 0.0f;
		std::wstring title;
		std::wstring body;
		std::wstring confirmLabel;
		std::wstring cancelLabel;
		bool showCancel = false;
		bool danger = false;
		float scroll = 0.0f;
		float contentHeight = 0.0f;
		RECT viewportRect{};
		RECT primaryRect{};
		RECT secondaryRect{};
		std::function<void()> onConfirm;
	};
	AppPromptState appPrompt;
	bool AppPromptVisible() const { return appPrompt.visible; }
	void ShowAppPrompt(const std::wstring& title, const std::wstring& body,
		const std::wstring& confirmLabel, bool showCancel, const std::wstring& cancelLabel,
		bool danger, std::function<void()> onConfirm);
	void ShowAppAlert(const std::wstring& title, const std::wstring& body);
	void ShowAppConfirm(const std::wstring& title, const std::wstring& body,
		const std::wstring& confirmLabel, std::function<void()> onConfirm,
		bool danger = false, const std::wstring& cancelLabel = L"取消");
	void CloseAppPrompt();
	void PaintAppPrompt(Gdiplus::Graphics& g, int width, int height);
	int HitAppPromptAt(POINT point) const;
	bool HandleAppPromptClick(POINT point);
	void ScrollAppPrompt(int notches);
	// 「交流群」页：上半是 QQ 群入口，下半是官网拉来的更新日志。
	// 日志不落盘，只在内存里留一份；进页面时取一次，失败可点重试。
	struct ChangelogEntry {
		std::wstring version;
		std::wstring date;
		std::vector<std::wstring> items;
	};
	bool changelogLoading = false;
	bool changelogFailed = false;
	std::wstring changelogStatus;
	std::vector<ChangelogEntry> changelogEntries;
	RECT communityJoinRect{};
	RECT communitySiteRect{};
	RECT communityRetryRect{};
	void PaintCommunity(Gdiplus::Graphics& g, int width, int height, int offsetY);
	void StartChangelogFetch(bool userInitiated);
	void FinishChangelogFetch(bool ok, const std::string& body, const std::wstring& error);
	void ApplyChangelogText(const std::string& utf8);
	int HitCommunityPageAt(POINT point) const;
	void OpenSponsorsPage();
	void StartSponsorRefresh(bool userInitiated);
	void FinishSponsorRefresh(bool ok, const std::string& body, const std::wstring& error);
	void ApplySponsorText(const std::string& utf8);
	int HitSponsorsPageAt(POINT point) const;
	// 「聊天室」页：昵称 + 密码注册/登录，消息经服务器加密通道收发；令牌存 ini，
	// 进入页面用 me 校验一次，登录态下每 3 秒 poll 一次。原生 EDIT 承载输入。
	struct ChatMessage {
		long long id = 0;
		std::wstring name;
		std::wstring text;
		std::wstring when;
		std::wstring to;      // 非空 = 私聊消息的收件人
		bool mine = false;
		bool hasFile = false;
		std::wstring fileMd5;
		std::wstring fileName;
		std::wstring fileKind;   // "image" / "file"
		unsigned long long fileSize = 0;
		bool fileExpired = false;
	};
	struct ChatUser {
		std::wstring name;
		bool online = false;
	};
	struct ChatFileLink {
		std::wstring md5;
		std::wstring name;
		bool expired = false;
		RECT rect{};
	};
	bool chatLoggedIn = false;
	bool chatAuthPending = false;
	bool chatSending = false;
	bool chatPolling = false;
	bool chatFileDownloading = false;
	int chatAuthKind = 0;
	int chatAuthSurface = 0; // 0 = 聊天室登录卡片，1 = 应用市场登录卡片
	int chatAuthRequestSurface = 0; // 在途 login/register/me 是从哪个界面发起的（完成时按它落状态）
	unsigned int chatEpoch = 0;
	std::wstring chatName;
	std::wstring chatToken;
	std::wstring chatStatus;
	bool chatStatusError = false;
	std::wstring chatTarget;                 // 空 = 公共大厅；否则私聊对象昵称
	std::vector<ChatUser> chatUsers;         // 全部已注册用户，在线置顶
	int chatOnlineCount = 0;
	int chatUserScroll = 0;
	int chatUserVisibleRows = 0;
	std::vector<ChatMessage> chatMessages;
	long long chatLastId = 0;
	unsigned long long chatLastPollAt = 0;
	int chatScrollRows = 0;
	int chatVisibleRows = 0;
	int chatVisibleCount = 0;
	std::vector<ChatFileLink> chatFileLinks;
	std::wstring chatFileDownloadName;
	RECT chatListRect{};
	RECT chatNameRect{};
	RECT chatPassRect{};
	RECT chatInputRect{};
	RECT chatLoginRect{};
	RECT chatRegisterRect{};
	RECT chatSendRect{};
	RECT chatLogoutRect{};
	RECT chatBackPublicRect{};
	RECT chatPickFileRect{};
	RECT chatPickImageRect{};
	RECT chatOnlineRect{};
	std::array<RECT, 16> chatOnlineRowRects{};
	std::vector<std::wstring> chatOnlineRowNames;
	HWND chatNameEdit = nullptr;
	HWND chatPassEdit = nullptr;
	HWND chatInputEdit = nullptr;
	WNDPROC chatEditProc = nullptr;
	void EnterChatPage();
	void EnsureChatEdits();
	void PositionChatEdits();
	void SubmitChatAuth(bool registerAccount);
	void SendChatMessage();
	void PickChatFile(bool image);
	void OpenChatFile(size_t index);
	void LogoutChat();
	void StartChatRequest(int kind, const std::string& request);
	void FinishChatRequest(int kind, unsigned int epoch, bool ok, const std::string& body,
		const std::wstring& error);
	void PollChatIfDue();
	void PaintChat(Gdiplus::Graphics& g, int width, int height, int offsetY);
	int HitChatPageAt(POINT point) const;
	static LRESULT CALLBACK ChatEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
	// 「应用市场」页：清单由服务器加密下发，应用包是 zip；下载后校验 sha256、
	// 解压到 %LOCALAPPDATA%\DzjsTrainer\Market\apps\<id>\app 再运行。
	struct MarketReview {
		std::wstring name;
		int rating = 0;
		std::wstring text;
		std::wstring when;
	};
	struct MarketApp {
		std::wstring id;
		std::wstring name;
		std::wstring version;
		std::wstring author;
		std::wstring summary;
		std::wstring desc;
		std::wstring url;
		std::wstring sha256;
		std::wstring exe;
		std::wstring updated;
		unsigned long long size = 0;
		double rating = 0.0;
		int ratingCount = 0;
		int myRating = 0;
		std::wstring myReview;
		std::vector<MarketReview> reviews;
		bool installed = false;
		bool hasUpdate = false;
		bool downloading = false;
		int percent = -1;
		std::wstring status;
	};
	bool marketLoading = false;
	bool marketLoadFailed = false;
	bool marketBusyDownload = false;
	std::wstring marketStatus;
	bool marketStatusError = false;
	std::wstring marketNotice;
	std::vector<MarketApp> marketApps;
	// 授权：进入市场必须登录并同意授权；授权只在本次登录期间有效。
	bool marketAuthorized = false;
	std::wstring marketAuthName;
	bool marketAuthOpen = false;
	float marketDialogAppear = 0.0f;
	std::wstring marketAuthStatus;
	bool marketAuthStatusError = false;
	RECT marketAuthAllowRect{};
	RECT marketAuthDenyRect{};
	// 我的上传记录：一个账号只能上传一个应用，被驳回后可重新上传。
	bool marketHasMy = false;
	std::wstring marketMyId;
	std::wstring marketMyName;
	std::wstring marketMyVersion;
	std::wstring marketMyStatus;
	std::wstring marketMyNote;
	std::wstring marketMySummary;
	std::wstring marketMyDesc;
	std::wstring marketMyExe;
	std::wstring marketMyUpdateStatus;   // 空 / pending / rejected
	std::wstring marketMyUpdateVersion;
	std::wstring marketMyUpdateNote;
	// 上传 / 更新应用弹窗（表单 + 原生 EDIT）。
	bool marketUploadOpen = false;
	bool marketUploadInFlight = false;
	bool marketUploadIsUpdate = false;
	std::wstring marketUploadStatus;
	bool marketUploadStatusError = false;
	std::wstring marketUploadZipPath;
	RECT marketUploadButtonRect{};
	RECT marketUpPickRect{};
	RECT marketUpSubmitRect{};
	RECT marketUpCancelRect{};
	RECT upNameRect{};
	RECT upVersionRect{};
	RECT upSummaryRect{};
	RECT upDescRect{};
	RECT upExeRect{};
	HWND upNameEdit = nullptr;
	HWND upVersionEdit = nullptr;
	HWND upSummaryEdit = nullptr;
	HWND upDescEdit = nullptr;
	HWND upExeEdit = nullptr;
	WNDPROC marketEditProc = nullptr;
	// 评分与反馈弹窗。
	bool marketReviewOpen = false;
	bool marketReviewInFlight = false;
	std::wstring marketReviewAppId;
	std::wstring marketReviewAppName;
	int marketReviewRating = 0;
	std::wstring marketReviewStatus;
	bool marketReviewStatusError = false;
	RECT marketReviewTextRect{};
	RECT marketReviewSubmitRect{};
	RECT marketReviewCancelRect{};
	std::array<RECT, 5> marketReviewStarRects{};
	HWND marketReviewEdit = nullptr;
	int marketTop = 0;
	int marketVisibleCards = 0;
	RECT marketListRect{};
	RECT marketRefreshRect{};
	std::array<RECT, 8> marketPrimaryRects{};
	std::array<int, 8> marketPrimaryApp{};
	std::array<RECT, 8> marketDeleteRects{};
	std::array<int, 8> marketDeleteApp{};
	std::array<RECT, 8> marketReviewRects{};
	std::array<int, 8> marketReviewApp{};
	bool MarketAccessGranted() const {
		return chatLoggedIn && marketAuthorized &&
			lstrcmpiW(marketAuthName.c_str(), chatName.c_str()) == 0;
	}
	bool MarketDialogVisible() const { return marketAuthOpen || marketUploadOpen || marketReviewOpen; }
	void EnterMarketPage();
	void OpenMarketAuthDialog();
	void AllowMarketAuth();
	void DenyMarketAuth();
	void SetMarketMy(bool has, const std::wstring& id, const std::wstring& name,
		const std::wstring& version, const std::wstring& status, const std::wstring& note,
		const std::wstring& summary, const std::wstring& desc, const std::wstring& exe,
		const std::wstring& updateStatus, const std::wstring& updateVersion,
		const std::wstring& updateNote);
	void EnsureMarketEdits();
	void PositionMarketEdits();
	void OpenMarketUploadDialog();
	void CloseMarketUploadDialog();
	void PickMarketUploadFile();
	void SubmitMarketUpload();
	void FinishMarketUpload(bool ok, const std::string& body, const std::wstring& error);
	void OpenMarketReviewDialog(int appIndex);
	void CloseMarketReviewDialog();
	void SubmitMarketReview();
	void FinishMarketReview(bool ok, const std::string& body, const std::wstring& error);
	bool StartMarketApi(int op, std::string&& request);
	void PaintMarketDialog(Gdiplus::Graphics& g, int width, int height);
	int HitMarketDialogAt(POINT point) const;
	void HandleMarketDialogClick(POINT point);
	static LRESULT CALLBACK MarketEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
	void StartMarketFetch(bool userInitiated);
	void FinishMarketFetch(bool ok, const std::string& body, const std::wstring& error);
	void PaintMarket(Gdiplus::Graphics& g, int width, int height, int offsetY);
	int HitMarketPageAt(POINT point) const;
	void ScrollMarket(int notches);
	void StartMarketDownload(int appIndex);
	void FinishMarketDownload(const std::wstring& id, bool ok, const std::wstring& error);
	void RefreshMarketInstalledState();
	void RunMarketApp(int appIndex);
	void DeleteMarketApp(int appIndex);
	std::wstring MarketAppDir(const std::wstring& id) const;
	// 「系统修复」页：把常见的策略锁一条条放开。逐条点，也可以一次全修。
	// 不做预扫描 —— 用户来这一页是要「修」，点下去那一下顺手读一遍现状就够了。
	// 条目比窗口能摆下的多，左边列表按首行索引滚动，格数只装可见行 + 绝对下标。
	std::array<RECT, 40> repairRowRects{};
	std::array<RECT, 12> repairToolRects{};
	RECT repairAllRect{};
	RECT repairListRect{};        // 列表可视区域，滚轮只在它里面生效
	int repairListOffset = 0;     // 首行下标
	int repairVisibleRows = 0;    // 上次绘制算出来的可见行数
	std::wstring repairStatus;
	bool repairStatusError = false;
	void PaintRepair(Gdiplus::Graphics& g, int width, int height, int offsetY);
	int HitRepairPageAt(POINT point) const;
	// 列表滚轮：notches 为向上滚的格数，负数往下。
	void ScrollRepair(int notches);
	// 0 = 本来就没锁，1 = 已放开，2 = 写不进去（多半是没有管理员权限）
	int ApplyRepairEntry(int index, std::wstring* detail);
	void RunRepair(int index);
	void RunAllRepairs();
	void OpenRepairTool(int index);
	// 「驱动管理」页：全量枚举驱动服务 + 挂载点 + 签名归属，挂在设备栈上的全部按风险
	// 展示并标出推测用途；非微软签名的项可一键卸载（停服务 + 禁用，重启不再加载）。
	// 扫描在后台线程做，结果用 PostMessage(WM_DRIVER_SCAN_DONE) 交回 UI 线程。
	struct DmItem {
		bool header = false;
		std::wstring title;   // 分组标题 / 分组说明（仅 header 用）
		std::wstring sub;
		int driver = -1;      // dmDrivers 下标（driver 行用）
	};
	std::vector<DmDriver> dmDrivers;
	std::vector<DmItem> dmItems;
	bool dmHasResult = false;
	bool dmScanRunning = false;
	bool dmUnloadRunning = false;
	bool dmForceRunning = false;
	std::wstring dmScanNote;
	unsigned long long dmScanMs = 0;
	std::wstring dmActionStatus;
	bool dmActionFailed = false;
	RECT dmListRect{};
	RECT dmRefreshRect{};
	RECT dmTitleRefreshRect{};           // 清单卡标题行右侧的刷新按钮
	RECT dmOwnUnloadRect{};              // 「本程序驱动」面板里的卸载驱动按钮
	std::array<RECT, 10> dmRowRects{};   // 可见行的「卸载」按钮命中区（按可见槽位）
	std::array<int, 10> dmRowDriver{};   // 槽位 -> dmDrivers 下标
	int dmVisibleRowCount = 0;
	std::array<RECT, 10> dmForceRects{}; // 可见行的「强拆」按钮命中区（按可见槽位）
	std::array<int, 10> dmForceDriver{}; // 槽位 -> dmDrivers 下标
	int dmForceRowCount = 0;
	int dmTopItem = 0;
	int dmMaxTop = 0;
	void PaintDrivers(Gdiplus::Graphics& g, int width, int height, int offsetY);
	int HitDriversPageAt(POINT point) const;
	void StartDriverScan(bool force);
	void FinishDriverScan(DmScanResult* result);
	void ScrollDrivers(int notches);
	void UnloadDriverAt(int driverIndex);
	void FinishDriverUnload(DmUnloadResult* result);
	void ForceUnloadDriverAt(int driverIndex);
	void FinishDriverForce(DmForceResult* result);
	void OpenFeedbackDialog();
	void CloseFeedbackDialog();
	void EnsureFeedbackEdits();
	void PositionFeedbackEdits();
	void SubmitFeedback();
	std::wstring BuildFeedbackSystemInfo();
	void OnFeedbackSubmitted();
	int HitFeedbackDialogAt(POINT point) const;
	bool HandleFeedbackDialogClick(POINT point);
	void CycleFeedbackFocus(int from, int step);
	static LRESULT CALLBACK FeedbackEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
	// 一次探测还没回来时不再起第二次。两次并行探测会各弹一次结果，谁先到不确定；
	// 用户看到的就是「点了没动静，再点一下突然说已是最新版本」。
	std::atomic<bool> updateProbeInFlight{ false };
	void PaintUpdateDialog(Gdiplus::Graphics& g, int width, int height);
	void ShowUpdateConfirm(const UpdateProbeContext& probe, const std::wstring& currentVersion);
	void StartUpdateDownload();
	void CloseUpdateDialog();
	void FailUpdateDialog(const std::wstring& reason);
	bool HandleUpdateDialogClick(POINT point);
	int HitUpdateDialogAt(POINT point) const;
	// 原生子窗口（教师端宿主、输入框）由系统单独绘制，会盖在自绘弹窗上面，
	// 弹窗期间要先把它们藏起来，关掉后再按页面状态恢复。
	void ApplyDialogOcclusion();
	void RequestSuperTopmost();
	void SyncTopmostKeepTimer();
	void SelectPage(Page target);
	void PaintInjection(Gdiplus::Graphics& g, int width, int height, int offsetY);
	// 自绘进程选择器
	void PaintProcessPicker(Gdiplus::Graphics& g, int width, int height);
	void OpenProcessPicker(bool unload);
	void CloseProcessPicker();
	void RefreshProcessPicker();
	void RebuildProcessPickerVisible();
	int HitProcessPickerAt(POINT point) const;
	bool HandleProcessPickerClick(POINT point);
	bool HandleProcessPickerKey(UINT key, WPARAM wParam);
	void UpdateProcessPickerHover(POINT point);
	void CommitProcessPicker();
	// 搜索框：自绘的那个框接不到输入法，所以叠一个真 EDIT 上去。
	void EnsureProcessPickerSearchEdit();
	void PositionProcessPickerSearchEdit();
	void SyncProcessPickerFilterFromEdit();
	static LRESULT CALLBACK ProcessPickerSearchProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
	// 驱动状态框的数据源，带 1.5 秒缓存；点完加载/卸载调 Invalidate 立刻重采。
	const DriverStatusInfo& CurrentDriverStatus();
	void InvalidateDriverStatus() { driverStatus.sampledAt = 0; }
	void LayoutEmbeddedWindows();
	void CreateNetworkControls();
	void LayoutNetworkControls();
	void LaunchEmbeddedTeacherGui();
	void FinishEmbeddedTeacherLaunch(TeacherLaunchContext& context);
	void StopEmbeddedTeacherGui();
	void ShutdownEmbeddedTeacherGui();
	void ResetTeacherProcessState();
	void PollEmbeddedTeacherGui();
	void ResolveTeacherCrashReport();
	bool AttachEmbeddedTeacherGui();
	void EnterStandaloneTeacherGui();
	void LayoutEmbeddedTeacherGui();
	void StartTeacherService();
	void StopTeacherService();
	void PollTeacherService();
	void LayoutTeacherControls();
	void HandleTeacherCommand(int command);
	void CreateAdvancedControls();
	void LayoutAdvancedControls();
	void SetHotkeyValue(int index, int value);
	void HandleHotkeyKey(UINT virtualKey);
	void LoadAdvancedSettings();
	void SaveAdvancedSettings();
	void HandleNetworkCommand(int command);
	void AppendNetworkResult(LPCWSTR text);
	void ShowPowerMenu();
	// 概览页「结束电子教室」：弹出当前在跑的教室列表，按选中的那条结束。
	void ShowEduMenu();
	void ShowHelp();
	void ExportLogs();
	void ApplyTemporaryVideoProtection();
	bool ChooseTemporaryVideoMedia(bool image);
	void LoadTemporaryVideoPreview();
	void ShowFastTip(LPCWSTR text);
	void LoadSettings();
	void SaveSettings();
	void SaveSettingsOnQuit();
	void OnFirstShow();
	void OnWmCommand(WPARAM wParam);
	void OnWmTimer(WPARAM wParam);
	void OnWmHotKey(WPARAM wParam);
	void OnWmUser(WPARAM wParam, LPARAM lParam);
	void OnWmDestroy();
	bool InstallInputOriginHooks();
	void RemoveInputOriginHooks();
	void CreateTrayIcon();
	void EnsureTrayIcon();
	void ShowTrayBalloon(LPCWSTR title, LPCWSTR text);
	static void LogCallBack(const wchar_t* str, LogLevel level, LPARAM lParam);
	void WriteLogItem(const wchar_t* str, LogLevel level);
};

#endif
