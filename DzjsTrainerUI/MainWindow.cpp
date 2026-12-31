#include "stdafx.h"
#include "MainWindow.h"
#include <commdlg.h>
#include <cwctype>
#include <unordered_map>
#include "../DzjsTrainerUpdater/BuiltinUpdate.h"
#include "../DzjsTrainerUpdater/BuildStamp.h"
#include "../DzjsTrainerUpdater/RunEnvironment.h"
#include "../WindowCaptureProtection.h"
#include "resource.h"
#include "DzjsTrainerUI.h"
#include "../DzjsTrainerUpdater/DzjsTrainerUpdater.h"
#include "../DzjsTrainerUpdater/UpdaterIpc.h"
#include "../DzjsTrainer/AppPublic.h"
#include "../DzjsTrainer/EduProducts.h"

// 窗口默认从抓屏里排除（防极域/录屏）。排查 UI 视觉效果期间临时关掉，
// 这样截图工具能拍到真实界面；视觉调整完成后改回 1 即可恢复。
#ifndef DZJS_ENABLE_CAPTURE_EXCLUSION
#define DZJS_ENABLE_CAPTURE_EXCLUSION 1
#endif

// 进程 DPI 感知由 exe 清单声明为 Per-Monitor V2。GetDpiForWindow 是 1607 才有的
// 导出，静态导入会让程序在更早的系统上启动就报缺导入，所以按需取。
UINT QueryWindowDpi(HWND window)
{
	typedef UINT(WINAPI* GetDpiForWindowFn)(HWND);
	static GetDpiForWindowFn getDpiForWindow = reinterpret_cast<GetDpiForWindowFn>(
		GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
	if (getDpiForWindow != nullptr) {
		const UINT dpi = getDpiForWindow(window);
		if (dpi != 0) return dpi;
	}
	HDC dc = GetDC(window);
	if (dc == nullptr) return 96;
	const int dpi = GetDeviceCaps(dc, LOGPIXELSX);
	ReleaseDC(window, dc);
	return dpi > 0 ? static_cast<UINT>(dpi) : 96;
}

// 辅助窗口（输入提示、退出确认、三个选择器）要么堆原生控件，要么是固定像素的
// 自绘布局，都没有主窗口那套逻辑坐标系。这里按窗口所在监视器的 DPI 把 96 DPI
// 下写的数值换一遍：布局本身一个数不改，只换单位。
int AuxPx(HWND window, int value)
{
	return MulDiv(value, static_cast<int>(QueryWindowDpi(window)), 96);
}

float AuxScale(HWND window)
{
	return static_cast<float>(QueryWindowDpi(window)) / 96.0f;
}

// 原生控件的默认字体是 96 DPI 的位图字体，Per-Monitor 感知的进程里它不会自己
// 变大 —— 高 DPI 下这些窗口看起来就是「整块缩水」，原因一半在字体。取目标
// DPI 的 message font：100% 下和默认外观完全一致，高 DPI 下才是系统本来会给的那一档。
HFONT CreateAuxUiFont(HWND window)
{
	NONCLIENTMETRICSW metrics = {};
	metrics.cbSize = sizeof(metrics);
	typedef BOOL(WINAPI* ForDpiFn)(UINT, UINT, PVOID, UINT, UINT);
	static ForDpiFn forDpi = reinterpret_cast<ForDpiFn>(
		GetProcAddress(GetModuleHandleW(L"user32.dll"), "SystemParametersInfoForDpi"));
	BOOL ok = FALSE;
	if (forDpi != nullptr)
		ok = forDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, QueryWindowDpi(window));
	if (!ok) SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);
	return CreateFontIndirectW(&metrics.lfMessageFont);
}

void ApplyAuxFont(HWND parent, HFONT font)
{
	if (!font) return;
	EnumChildWindows(parent, [](HWND child, LPARAM value) -> BOOL {
		SendMessageW(child, WM_SETFONT, static_cast<WPARAM>(value), TRUE);
		return TRUE;
	}, reinterpret_cast<LPARAM>(font));
}

// 弹窗按「属主所在那块屏」的可用区域居中。SPI_GETWORKAREA 只给主显示器，
// 主窗口搬到副屏之后这些弹窗会跑到另一块屏上去。
RECT AuxWorkArea(HWND owner)
{
	MONITORINFO info = {};
	info.cbSize = sizeof(info);
	HMONITOR monitor = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
	if (monitor && GetMonitorInfoW(monitor, &info)) return info.rcWork;
	RECT area = {};
	SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
	return area;
}

// 居中到属主那块屏。width / height 是已经换算过的物理像素尺寸。
POINT AuxCenterOn(HWND owner, int width, int height)
{
	const RECT area = AuxWorkArea(owner);
	POINT point{};
	point.x = area.left + ((area.right - area.left) - width) / 2;
	point.y = area.top + ((area.bottom - area.top) - height) / 2;
	return point;
}

// 进程图标缓存定义在后面的「进程选择器」一节，析构路径上要先用到。
void ClearProcessIconCache();
// 启动动画的位图缓存（卡片 / 橙花 / 手型 / 头像）同样要在 GdiplusShutdown 前释放。
void ReleaseLaunchSplashAssets();

// The About page shows the version of the binary that is actually running, read
// from its own file version resource. A compile-time constant drifts from
// DzjsTrainerVersion.rc whenever only one of the two is bumped.
std::wstring ReadOwnFileVersion()
{
	WCHAR path[MAX_PATH] = {};
	if (!GetModuleFileNameW(nullptr, path, _countof(path))) return std::wstring();
	DWORD ignored = 0;
	const DWORD size = GetFileVersionInfoSizeW(path, &ignored);
	if (!size) return std::wstring();
	std::vector<BYTE> data(size);
	if (!GetFileVersionInfoW(path, 0, size, data.data())) return std::wstring();
	VS_FIXEDFILEINFO* info = nullptr;
	UINT length = 0;
	if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<LPVOID*>(&info), &length) || !info)
		return std::wstring();
	WCHAR buffer[32] = {};
	// All four components. This value is also what the update check compares
	// against the manifest, so dropping the build field used to make a 1.0.4.1
	// binary report itself as 1.0.4 and offer the same update forever.
	// Display code trims the trailing ".0" instead (see DisplayVersion).
	swprintf_s(buffer, L"%u.%u.%u.%u",
		HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
		HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
	return buffer;
}

// Drops the build field when it is zero: "1.0.4.0" reads better as "1.0.4",
// while a meaningful fourth component such as "1.0.4.1" stays visible.
std::wstring DisplayVersion(const std::wstring& version)
{
	std::wstring out = version;
	while (out.size() > 3 && out.compare(out.size() - 2, 2, L".0") == 0) {
		out.erase(out.size() - 2);
	}
	return out;
}

// Cached because PaintAbout runs from the animation timer.
const std::wstring& AboutVersionLine()
{
	static const std::wstring line = [] {
		std::wstring version = DisplayVersion(ReadOwnFileVersion());
		if (version.empty()) version = L"\u672a\u77e5";
		return std::wstring(L"\u7248\u672c  ") + version;
	}();
	return line;
}

// 关于页的第二行。日期来自 PE 头里的链接时间戳，不是编译期常量 —— 后者在
// 增量构建时会停在 BuildStamp.cpp 上次被重编的那天。见 BuildStamp.h。
const std::wstring& AboutBuildLine()
{
	static const std::wstring line = [] {
		return std::wstring(L"\u6784\u5efa  ") + JTBuildDateWide();
	}();
	return line;
}

// 关于页的第三行。系统版本不是装饰：抓屏排除的「透过」只有 Win10 2004 以后
// 成立，更早的系统上会退成「正常显示」，见 WindowCaptureProtection.h。
const std::wstring& AboutEnvironmentLine()
{
	static const std::wstring line = [] {
		return std::wstring(L"\u8fd0\u884c  ") + JTRunEnvSummary();
	}();
	return line;
}

// Same reason as AboutVersionLine: PaintNavigation also runs from the animation
// timer. The sidebar used to carry a hard-coded "v1.7.6" that drifted far away
// from the real file version, so it is read from the running binary now.
const std::wstring& NavVersionLine()
{
	static const std::wstring line = [] {
		std::wstring version = DisplayVersion(ReadOwnFileVersion());
		if (version.empty()) version = L"\u672a\u77e5";
		return std::wstring(L"v") + version + L"  \u00b7  \u672c\u673a";
	}();
	return line;
}

#include "../DzjsTrainer/DriverLoader.h"
#include "../DzjsTrainer/DriverSignaturePolicy.h"
#include "../DzjsTrainer/SysHlp.h"
#include "../DzjsTrainer/NetUtils.h"
#include "../DzjsTrainer/StringSplit.h"
#include "../DzjsTrainer/StringHlp.h"
#include "../DzjsTrainer/JyUdpAttack.h"
#include "TeacherEndpoint/teacher_service.hpp"
#include <dwmapi.h>
#include <windowsx.h>
#include <CommCtrl.h>
#include <TlHelp32.h>
#include <iphlpapi.h>
#include <psapi.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <winsvc.h>
#include <shobjidl.h>
#include <wintrust.h>
#include <softpub.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <algorithm>
#include <array>
#include <vector>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <map>
#include <memory>
#include <random>
#include <regex>

#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "shell32.lib")

using namespace Gdiplus;

extern JTApp* currentApp;
extern MainWindow* currentMainWindow;
Logger* currentLogger = nullptr;
int screenWidth = 0;
int screenHeight = 0;

namespace {
constexpr wchar_t kUiAccessRestartArgument[] = L"--uiaccess-restarted";
// 启动动画时间轴：动画本体约 2.68 秒，停一下再淡出到主界面。
constexpr ULONGLONG kLaunchSplashTotalMs = 3320;
constexpr ULONGLONG kLaunchSplashFadeMs = 320;
constexpr UINT WM_NATIVE_REFRESH = WM_APP + 41;
// 后台 worker 线程的回调排队到 UI 线程执行（见 MainWindow::RunOnUi）。
constexpr UINT WM_RUN_ON_UI = WM_APP + 70;
constexpr UINT WM_BLOCKED_INJECTED_INPUT = WM_APP + 42;
// 更新探测在工作线程里完成后，用它把结果交回 UI 线程。
constexpr UINT WM_UPDATE_PROBE_DONE = WM_APP + 44;
// 内置更新的下载进度/结果回到 UI 线程用。
constexpr UINT WM_UPDATE_DOWNLOAD_STATE = WM_APP + 45;
// 关机请求被拦下之后，回到 UI 线程再去弹提示（WM_QUERYENDSESSION 里不能慢）。
// 47 而不是 46：WM_APP+46 被 UpdaterIpc.h 的下载进度占了。
constexpr UINT WM_MY_SHUTDOWN_BLOCKED = WM_APP + 47;
// 反馈上传线程收工后回到 UI 线程。
constexpr UINT WM_MY_FEEDBACK_DONE = WM_APP + 48;
// 赞助名单拉取线程收工后回到 UI 线程。
constexpr UINT WM_SPONSORS_DONE = WM_APP + 49;
// 官网更新日志拉取线程收工后回到 UI 线程。
constexpr UINT WM_CHANGELOG_DONE = WM_APP + 50;
// 教师端启动线程（释放内嵌文件 + CreateProcess）把结果交回 UI 线程。
constexpr UINT WM_TEACHER_LAUNCH_DONE = WM_APP + 51;
// 驱动管理页的后台扫描线程把 DmScanResult* 交回 UI 线程（由 UI 线程释放）。
constexpr UINT WM_DRIVER_SCAN_DONE = WM_APP + 52;
// 驱动卸载线程把 DmUnloadResult* 交回 UI 线程（由 UI 线程释放）。
constexpr UINT WM_DRIVER_UNLOAD_DONE = WM_APP + 53;
// 驱动强拆线程把 DmForceResult* 交回 UI 线程（由 UI 线程释放）。
constexpr UINT WM_DRIVER_FORCE_DONE = WM_APP + 54;
// 聊天室/应用市场的加密 API 请求在工作线程里完成后交回 UI 线程。
constexpr UINT WM_CHAT_DONE = WM_APP + 55;
constexpr UINT WM_MARKET_DONE = WM_APP + 56;
constexpr UINT WM_MARKET_DOWNLOAD_DONE = WM_APP + 57;
constexpr UINT WM_MARKET_DOWNLOAD_PROGRESS = WM_APP + 58;
// 公告栏（purpose=notice）的加密 API 请求完成后交回 UI 线程。
constexpr UINT WM_NOTICE_DONE = WM_APP + 59;
// 启动画面结束且不在 WM_PAINT 里时，通知 UI 线程去弹许可协议 / 启动公告。
constexpr UINT WM_SPLASH_FINISHED = WM_APP + 60;

// 聊天室 / 应用市场的后台请求上下文。线程只写自己的结构，PostMessage 把指针
// 交回 UI 线程释放；PostMessage 失败（窗口已销毁）时由线程自己 delete。
struct ChatApiContext {
	HWND window = nullptr;
	int op = 0;
	unsigned int epoch = 0;
	std::string request;
	bool ok = false;
	std::string response;
	std::wstring error;
};
struct MarketApiContext {
	HWND window = nullptr;
	int op = 0; // 0 = list，1 = upload
	std::string request;
	bool ok = false;
	std::string response;
	std::wstring error;
};
struct NoticeApiContext {
	HWND window = nullptr;
	bool ok = false;
	std::string response;
	std::wstring error;
};
struct MarketDownloadContext {
	HWND window = nullptr;
	std::wstring id;
	std::wstring name;
	std::wstring url;
	std::wstring sha256;
	std::wstring exe;
	bool ok = false;
	std::wstring error;
};

// 教师端启动/关闭/崩溃探针的跨 tick 状态。放文件级静态而不是 MainWindow 成员：
// MainWindow.h 被 App.cpp 等多个编译单元包含，改类布局会让旧 .obj 按旧偏移
// 访问成员而崩；这几个状态只有主窗口自己在 200 ms 轮询和消息处理里碰。
bool g_teacherLaunchInProgress = false;
bool g_teacherStopRequested = false;
ULONGLONG g_teacherStopDeadline = 0;
TeacherCrashProbeResult* g_teacherCrashProbe = nullptr;

struct UpdateDownloadContext {
	HWND window = nullptr;
	std::wstring url;
	std::wstring packagePath;
	std::wstring sha256;
	int lastReportedPercent = -100;
	unsigned long long lastReportedBytes = 0;
};

// 进度回调跑在下载线程里，只能把数据打包丢回 UI 线程。用堆上的小结构体
// 而不是把数值塞进 wParam/lParam —— 窗口不大也塞不下，读起来也更容易错。
struct UpdateProgressPayload {
	int percent;
	unsigned long long done;
	unsigned long long total;
};

// 弹窗里的两个按钮和普通按钮共用一套 hover/press 机制，编号避开页面上的。
constexpr int kUpdateDialogPrimary = 120;
constexpr int kUpdateDialogSecondary = 121;
// 进程选择器：主操作 / 取消 / 刷新 / 全选。列表行不占 hover 槽位，直接用 hoverRow。
constexpr int kProcessPickerPrimary = 122;
constexpr int kProcessPickerSecondary = 123;
constexpr int kProcessPickerRefresh = 124;
constexpr int kProcessPickerSelectAll = 125;
// 搜索框的控件 ID。它不是自绘的按钮，只用来收 IDC 和 WM_CTLCOLOR 分支。
constexpr int kProcessPickerSearch = 126;
// 「防护状态」信息面板只有一颗关闭按钮，占 hoverProgress 的最后一格。
constexpr int kProtectDialogClose = 127;
// 「意见反馈」的两颗按钮，以及三个原生 EDIT 的控件 ID。EDIT 只用来收
// WM_CTLCOLOR 和键盘消息，不参与布局 —— 位置由 PositionFeedbackEdits 摆。
constexpr int kFeedbackCancel = 128;
constexpr int kFeedbackSubmit = 129;
// 关于页「意见反馈」那颗按钮。它不进弹窗，但要有 id 才能吃悬停态和 Tab 焦点。
constexpr int kAboutFeedback = 130;
// 关于页的「QQ 交流群」按钮，和意见反馈并排。点它切到交流群页，不再直接开浏览器。
constexpr int kAboutGroup = 145;
constexpr wchar_t kAboutGroupLabel[] = L"QQ \u4ea4\u6d41\u7fa4";
// 「交流群」页：进群、去官网看全部日志、取日志失败后的重试。
// id 接着 145 往后排，152 个槽位里放得下。
constexpr int kCommunityJoin = 146;
constexpr int kCommunitySite = 147;
constexpr int kCommunityRetry = 148;
constexpr wchar_t kCommunityNumber[] = L"1136828572";
constexpr wchar_t kCommunityUrl[] = L"https://qm.qq.com/q/b4NiN7OUNy";
constexpr wchar_t kCommunitySiteUrl[] = L"https://dzjstrainer.xn--9kq396ceqaq4si9m.cn/#changelog";
// 「系统修复」页的悬停槽位：一键修复 159，11 条修复行 160..170，右侧 12 颗
// 工具按钮 180..191。原来 hoverProgress 只有 152 格，这里一并扩到 200。
constexpr int kRepairAll = 159;
constexpr int kRepairRowFirst = 160;
constexpr int kRepairToolFirst = 180;
// 「驱动管理」页：重新扫描按钮 192、标题行右侧的刷新按钮 203，可见行的卸载按钮 193..202，
// 可见行的强拆按钮 204..213（hoverProgress 220 格）。
constexpr int kDriverRefresh = 192;
constexpr int kDriverRowFirst = 193;
constexpr int kDriverMaxRows = 10;
constexpr int kDriverTitleRefresh = 203;
constexpr int kDriverForceFirst = 204;
constexpr int kDriverOwnUnload = 214; // 「本程序驱动」面板里的卸载驱动按钮
// 总览页的五颗快捷卡。原来占 10..14，侧栏加上「赞助者」变成 11 项后，
// 导航序号 10 和第一颗快捷卡撞号，键盘走 TargetRect 会取到错的矩形，
// 于是整组挪到 140..144（致谢加到五行后，135..139 归致谢）。
constexpr int kOverviewActionFirst = 140;
// 关于页「致谢」里的五行，点一下打开项目主页。占 hoverProgress 的 135..139。
constexpr int kAboutCreditFirst = 135;
constexpr int kAboutCreditCount = 5;
// 顺序即展示顺序：都是记人情的地方，不按字母排。上游排在最前。
struct AboutCreditRow {
	const wchar_t* name;
	const wchar_t* note;
	const wchar_t* url;
};
const AboutCreditRow kAboutCredits[kAboutCreditCount] = {
	{ L"JiYu Trainer", L"本项目的上游，原作者 快乐的梦鱼", L"https://github.com/imengyu/JiYuTrainer" },
	{ L"Ksword 卡利剑", L"源码可见的 ARK 工具", L"https://github.com/KSwordDEV/KSword" },
	{ L"机房抗联", L"感谢其他成员的作品为本项目提供思路", L"https://clra.woen.pics/" },
	{ L"JiyuKiller2", L"朋友写的同类项目", L"https://github.com/111111edf/JiyuKiller2" },
	{ L"电子教室终结者", L"最早启发本项目的同类工具", L"https://dzjszjz.nkxingxh.top/" },
};
// 「赞助者」页的两颗按钮。它原来是一个只读弹层，弹层拆掉后编号沿用，
// 免得和页面上其它 id 撞。
constexpr int kSponsorRefresh = 133;
constexpr int kSponsorSupport = 134;
// 聊天室按钮：215..218；应用市场刷新 219，卡片主按钮 220..227，删除按钮 228..235
// 聊天室新增：返回大厅 236，用户名单行 240..255（最多 16 行可见）。
// 应用市场新增：上传按钮 260，授权弹窗允许/拒绝 261/262，上传弹窗选择/提交/取消 263..265。
// 聊天室发送文件/图片 266/267，消息里的文件链接 270..293（最多 24 条）。
// 应用市场卡片评价按钮 294..301，评价弹窗提交/取消 302/303，评分星星 304..308。
// hoverProgress 已扩到 320 格。
constexpr int kChatLogin = 215;
constexpr int kChatRegister = 216;
constexpr int kChatSend = 217;
constexpr int kChatLogout = 218;
constexpr int kChatBackPublic = 236;
constexpr int kChatOnlineRowFirst = 240;
constexpr int kChatOnlineMaxRows = 16;
constexpr int kChatPickFile = 266;
constexpr int kChatPickImage = 267;
constexpr int kChatFileFirst = 270;
constexpr int kChatFileMaxLinks = 24;
constexpr int kMarketRefresh = 219;
constexpr int kMarketMaxCards = 8;
constexpr int kMarketPrimaryFirst = 220;
constexpr int kMarketDeleteFirst = 228;
constexpr int kMarketUpload = 260;
constexpr int kMarketAuthAllow = 261;
constexpr int kMarketAuthDeny = 262;
constexpr int kMarketUpPick = 263;
constexpr int kMarketUpSubmit = 264;
constexpr int kMarketUpCancel = 265;
constexpr int kMarketReviewFirst = 294;
constexpr int kMarketReviewSubmit = 302;
constexpr int kMarketReviewCancel = 303;
constexpr int kMarketStarFirst = 304;
// 公告栏的刷新按钮。hoverProgress 320 格，309 还没人用。
constexpr int kNoticeRefresh = 309;
// 自绘弹窗的按钮：许可协议 / 通用提示确认 / 启动公告弹窗。
constexpr int kAgreementPrimary = 310;
constexpr int kAgreementSecondary = 311;
constexpr int kAppPromptPrimary = 312;
constexpr int kAppPromptSecondary = 313;
constexpr int kNoticePopupPrimary = 314;
constexpr int kNoticePopupSecondary = 315;
// 赞助页地址。键盘回车和按钮点击都往这里跳，只留一份。
constexpr wchar_t kSponsorSupportUrl[] = L"https://ifdian.net/a/yunsjxh";
constexpr int kFeedbackDescEdit = 47001;
constexpr int kFeedbackReproEdit = 47002;
constexpr int kFeedbackContactEdit = 47003;
// 聊天室的三个原生 EDIT（昵称 / 密码 / 输入框）；市场登录卡片复用昵称/密码框。
constexpr int kChatNameEdit = 47010;
constexpr int kChatPassEdit = 47011;
constexpr int kChatInputEdit = 47012;
// 上传 / 更新应用弹窗的五个原生 EDIT（名称 / 版本 / 简介 / 说明 / 启动程序）。
constexpr int kUpNameEdit = 47013;
constexpr int kUpVersionEdit = 47014;
constexpr int kUpSummaryEdit = 47015;
constexpr int kUpDescEdit = 47016;
constexpr int kUpExeEdit = 47017;
// 评价弹窗的输入框（最多 200 字）。
constexpr int kMarketReviewEdit = 47018;
constexpr int kProcessPickerMaxRows = 14;

std::wstring FormatByteSize(unsigned long long bytes)
{
	wchar_t buffer[64] = {};
	if (bytes >= 1024ull * 1024ull * 1024ull)
		swprintf_s(buffer, L"%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
	else if (bytes >= 1024ull * 1024ull)
		swprintf_s(buffer, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
	else if (bytes >= 1024ull)
		swprintf_s(buffer, L"%.0f KB", static_cast<double>(bytes) / 1024.0);
	else
		swprintf_s(buffer, L"%llu B", bytes);
	return buffer;
}

// 本进程内 WinHTTP 的 TLS 曾经起不来：SendRequest 直接返回
// SEC_E_SECPKG_NOT_FOUND (0x80090305)，而同一个库在独立进程里正常。
//
// 但"失败一次就本会话再也不走进程内"是错的：一次 DNS 抖动、一次 6 秒超时、
// 一次服务端重启，都会把后面几十分钟的请求全部推给子进程（子进程要落一份
// exe、再等它退出），用户看到的就是"网络怎么都不行"。
//
// 现在按次数和冷却处理：连续三次失败才降级，降级十分钟；十分钟后自动放行
// 一次，成功就恢复。偶发失败不改变路径。
int g_httpFailStreak = 0;
ULONGLONG g_httpBrokenUntil = 0;

bool HttpInProcessAvailable()
{
	if (g_httpBrokenUntil == 0) return true;
	if (GetTickCount64() < g_httpBrokenUntil) return false;
	// 冷却结束，把这条路径放回来试一次。
	g_httpBrokenUntil = 0;
	g_httpFailStreak = 0;
	return true;
}

void NoteHttpFailure()
{
	if (++g_httpFailStreak < 3) return;
	g_httpFailStreak = 0;
	g_httpBrokenUntil = GetTickCount64() + 10ull * 60ull * 1000ull;
	if (currentLogger) {
		currentLogger->LogWarn(L"进程内 HTTP 连续失败三次，接下来十分钟改走子进程");
	}
}

void NoteHttpSuccess()
{
	g_httpFailStreak = 0;
	g_httpBrokenUntil = 0;
}

void __stdcall UpdateProgressCallback(unsigned long long done, unsigned long long total, void* context)
{
	UpdateDownloadContext* data = static_cast<UpdateDownloadContext*>(context);
	if (!data || !data->window) return;
	const int percent = total ? static_cast<int>(done * 100 / total) : -1;
	// 百分比没变时也让字节数慢慢走，否则 5% 一跳的进度条看不出在动。
	// 这里按百分位 + 32 KB 双阈值节流，下载 3 MB 大约回几十次消息。
	if (percent >= 0 && percent == data->lastReportedPercent &&
		done < data->lastReportedBytes + 32768) return;
	data->lastReportedPercent = percent;
	data->lastReportedBytes = done;
	auto* payload = new (std::nothrow) UpdateProgressPayload{ percent, done, total };
	if (!payload) return;
	if (!PostMessageW(data->window, WM_UPDATE_DOWNLOAD_STATE, 1, reinterpret_cast<LPARAM>(payload))) {
		delete payload;
	}
}

DWORD WINAPI UpdateProbeThread(LPVOID parameter)
{
	UpdateProbeContext* context = static_cast<UpdateProbeContext*>(parameter);
	if (!context) return 0;
	// 新建线程会**继承创建线程的令牌**，包括模拟（impersonate）状态。主程序在提升
	// 置顶权限时曾模拟 SYSTEM，一旦这个线程继承了模拟令牌，它调用 CreateProcess
	// 就会失败并返回 ERROR_BAD_IMPERSONATION_LEVEL(1346)。
	// 本线程只做只读探测、不需要任何模拟身份，先撤掉。线程用完即退，无需恢复。
	RevertToSelf();
	context->startedAt = GetTickCount64();
	context->ok = false;
	// 和启动时那一次预热对照：启动成功、这时失败说明中间某个启动动作把
	// SSPI 弄坏了；两次都失败则是进程一出生就不行。两条线索指向完全不同的
	// 修法，所以必须分开记。
	const BOOL sspiNow = JUpdater_WarmupSspi();
	if (currentLogger) {
		// 两行对照：启动时那次（写不进日志文件，靠全局带过来）和现在这次。
		// 启动成功 + 现在失败 = 启动期有动作破坏了已建好的状态；
		// 两次都失败 = 进程一出生就没有可用 Schannel。0xFFFFFFFF 表示启动那次没跑。
		currentLogger->LogInfo(L"更新探测：SSPI 复测=%s（启动预热 schannel=0x%08X negotiate=0x%08X）",
			sspiNow ? L"可用" : L"不可用",
			g_sspiEarlySchannel, g_sspiEarlyNegotiate);
	}
	// 联网预检（WinINet 的 InternetGetConnectedState）不再调用。
	//
	// 它回答的是"系统认为有没有连接"，既不保证目标可达，又会在开启自动检测
	// 代理（WPAD）时阻塞十几秒 —— 而它阻塞的时间，就是用户点完"检查更新"到
	// 界面出现任何反应之间的空白。历史上它还被当成闸门：返回 FALSE 就直接
	// 判离线，后面的 WinHTTP 根本没机会跑。真正的判据只有一个：HTTPS 请求
	// 能不能拿到 200。
	//
	// 先在本进程里直接取清单（WinHTTP）。历史上这里只能让独立更新器代取，
	// 因为 WinINet 在 GUI 进程里会 ERROR_INTERNET_CANNOT_CONNECT；而那个更新器
	// 是控制台程序，代取时会 AllocConsole 弹一个黑窗口 —— 用户看到的就是它。
	// 清单获取改成 WinHTTP 后这条路不再需要子进程，取不到才退回更新器。
	// 线程本身不碰界面，只把结果投回 UI 线程。
	if (HttpInProcessAvailable()) {
		context->ok = JUpdater_FetchManifest(&context->manifest) != FALSE;
		if (context->ok) NoteHttpSuccess();
		else NoteHttpFailure();
	}
	if (!context->ok) {
		// 进程内 TLS 不通（或已知不通）时才退回子进程；更新器已被要求不建控制台。
		context->viaSubprocess = true;
		context->ok = JUpdater_ProbeManifest(&context->manifest) != FALSE;
	}
	// 线程本身不碰界面，只把结果投回 UI 线程。
	if (!PostMessageW(context->window, WM_UPDATE_PROBE_DONE, context->byUser ? 1 : 0,
		reinterpret_cast<LPARAM>(context))) {
		delete context;
	}
	return 0;
}
// ---------------------------------------------------------------- 赞助名单
//
// 名单的取法和服务端在 update-server/sponsors.php：上行用内置私钥签名，
// 下行验时效票据。两件事都在 JUpdater_FetchSponsors 里完成，这里只负责
// 起线程、收结果、填到页面上。
struct SponsorFetchContext {
	HWND window = nullptr;
	bool ok = false;
	std::string body;
	std::wstring error;
};

// 签名要先解一次私钥再 RSA 签名，几百毫秒；放 UI 线程会卡住整窗动画。
DWORD WINAPI SponsorFetchThread(LPVOID parameter)
{
	auto* context = static_cast<SponsorFetchContext*>(parameter);
	if (!context) return 0;
	// 与更新探测同理：新线程会继承创建线程的模拟令牌，这里先撤掉。
	RevertToSelf();

	std::vector<char> buffer(65536);
	wchar_t error[256] = {};
	context->ok = JUpdater_FetchSponsors(buffer.data(), buffer.size(),
		error, _countof(error)) != FALSE;
	if (context->ok) context->body.assign(buffer.data());
	else context->error = error;

	if (!PostMessageW(context->window, WM_SPONSORS_DONE, 0,
		reinterpret_cast<LPARAM>(context))) {
		delete context;
	}
	return 0;
}

// ---------------------------------------------------------------- 官网更新日志
//
// 和赞助名单同一套：起线程取，PostMessage 回 UI 线程。version.txt 是公开静态
// 文件，不签名也不验票据，比名单简单，但一样不能在 UI 线程同步等。
struct ChangelogFetchContext {
	HWND window = nullptr;
	bool ok = false;
	std::string body;
	std::wstring error;
};

DWORD WINAPI ChangelogFetchThread(LPVOID parameter)
{
	auto* context = static_cast<ChangelogFetchContext*>(parameter);
	if (!context) return 0;
	// 新线程会继承创建线程的模拟令牌，和更新探测一样先撤掉。
	RevertToSelf();

	// version.txt 现在 3 KB 上下，给 64 KB 足够容纳以后攒几版。
	std::vector<char> buffer(65536);
	wchar_t error[256] = {};
	context->ok = JUpdater_FetchChangelog(buffer.data(), buffer.size(),
		error, _countof(error)) != FALSE;
	if (context->ok) context->body.assign(buffer.data());
	else context->error = error;

	if (!PostMessageW(context->window, WM_CHANGELOG_DONE, 0,
		reinterpret_cast<LPARAM>(context))) {
		delete context;
	}
	return 0;
}

MainWindow* inputGuardWindow = nullptr;
volatile LONG inputGuardNoticePending = 0;

bool IsCurrentProcessUiAccessEnabled()
{
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
	DWORD enabled = 0;
	DWORD returned = 0;
	const bool result = GetTokenInformation(token, TokenUIAccess, &enabled, sizeof(enabled), &returned) != FALSE && enabled != 0;
	CloseHandle(token);
	return result;
}

bool IsWindowActuallyTopmost(HWND window)
{
	return window != nullptr &&
		(GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
}

struct UiAccessLaunchResult {
	bool success{};
	DWORD error{ ERROR_SUCCESS };
	std::wstring step;
};

bool EnableUiPrivilege(HANDLE token, LPCWSTR name, DWORD* errorCode = nullptr)
{
	if (errorCode) *errorCode = ERROR_SUCCESS;
	LUID luid{};
	if (!LookupPrivilegeValueW(nullptr, name, &luid)) {
		if (errorCode) *errorCode = GetLastError();
		return false;
	}
	TOKEN_PRIVILEGES privileges{};
	privileges.PrivilegeCount = 1;
	privileges.Privileges[0].Luid = luid;
	privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
	SetLastError(ERROR_SUCCESS);
	if (!AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr) ||
		GetLastError() != ERROR_SUCCESS) {
		if (errorCode) *errorCode = GetLastError();
		return false;
	}
	return true;
}

bool TokenBelongsToLocalSystem(HANDLE token)
{
	DWORD required = 0;
	GetTokenInformation(token, TokenUser, nullptr, 0, &required);
	if (required == 0) return false;
	std::vector<BYTE> buffer(required);
	if (!GetTokenInformation(token, TokenUser, buffer.data(), required, &required)) return false;
	BYTE systemSid[SECURITY_MAX_SID_SIZE]{};
	DWORD sidSize = sizeof(systemSid);
	if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, systemSid, &sidSize)) return false;
	const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(buffer.data());
	return EqualSid(tokenUser->User.Sid, systemSid) != FALSE;
}

DWORD FindSystemTokenSourceProcess(DWORD currentSessionId)
{
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) return 0;
	DWORD bestPid = 0;
	int bestRank = 0;
	PROCESSENTRY32W entry{};
	entry.dwSize = sizeof(entry);
	if (Process32FirstW(snapshot, &entry)) {
		do {
			DWORD sessionId = 0;
			ProcessIdToSessionId(entry.th32ProcessID, &sessionId);
			int rank = 0;
			if (_wcsicmp(entry.szExeFile, L"winlogon.exe") == 0)
				rank = sessionId == currentSessionId ? 40 : 30;
			else if (_wcsicmp(entry.szExeFile, L"services.exe") == 0)
				rank = sessionId == currentSessionId ? 20 : 10;
			if (rank > bestRank) {
				bestRank = rank;
				bestPid = entry.th32ProcessID;
			}
		} while (Process32NextW(snapshot, &entry));
	}
	CloseHandle(snapshot);
	return bestPid;
}

std::wstring QuoteCommandLineArgument(const std::wstring& argument)
{
	std::wstring quoted = L"\"";
	size_t backslashes = 0;
	for (wchar_t ch : argument) {
		if (ch == L'\\') {
			++backslashes;
			continue;
		}
		if (ch == L'\"') {
			quoted.append(backslashes * 2 + 1, L'\\');
			quoted.push_back(ch);
		}
		else {
			quoted.append(backslashes, L'\\');
			quoted.push_back(ch);
		}
		backslashes = 0;
	}
	quoted.append(backslashes * 2, L'\\');
	quoted.push_back(L'\"');
	return quoted;
}

UiAccessLaunchResult RelaunchWithUiAccess()
{
	UiAccessLaunchResult result;
	HANDLE currentToken = nullptr;
	HANDLE sourceProcess = nullptr;
	HANDLE sourceToken = nullptr;
	HANDLE systemImpersonationToken = nullptr;
	HANDLE uiAccessToken = nullptr;
	bool impersonating = false;
	auto fail = [&](LPCWSTR step, DWORD error = GetLastError()) {
		result.step = step;
		result.error = error;
	};

	do {
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ADJUST_PRIVILEGES, &currentToken)) {
			fail(L"OpenProcessToken(current)");
			break;
		}
		DWORD privilegeError = ERROR_SUCCESS;
		if (!EnableUiPrivilege(currentToken, SE_DEBUG_NAME, &privilegeError)) {
			fail(L"Enable SeDebugPrivilege", privilegeError);
			break;
		}
		DWORD sessionId = 0;
		if (!ProcessIdToSessionId(GetCurrentProcessId(), &sessionId)) {
			fail(L"ProcessIdToSessionId");
			break;
		}
		const DWORD sourcePid = FindSystemTokenSourceProcess(sessionId);
		if (sourcePid == 0) {
			fail(L"Find SYSTEM token source", ERROR_NOT_FOUND);
			break;
		}
		sourceProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, sourcePid);
		if (!sourceProcess) {
			fail(L"OpenProcess(SYSTEM source)");
			break;
		}
		if (!OpenProcessToken(sourceProcess, TOKEN_QUERY | TOKEN_DUPLICATE, &sourceToken)) {
			fail(L"OpenProcessToken(SYSTEM source)");
			break;
		}
		if (!TokenBelongsToLocalSystem(sourceToken)) {
			fail(L"Verify LocalSystem token", ERROR_INVALID_OWNER);
			break;
		}
		SECURITY_ATTRIBUTES attributes{};
		attributes.nLength = sizeof(attributes);
		if (!DuplicateTokenEx(sourceToken, MAXIMUM_ALLOWED, &attributes, SecurityImpersonation, TokenImpersonation, &systemImpersonationToken)) {
			fail(L"DuplicateTokenEx(SYSTEM impersonation)");
			break;
		}
		if (!ImpersonateLoggedOnUser(systemImpersonationToken)) {
			fail(L"ImpersonateLoggedOnUser(SYSTEM)");
			break;
		}
		impersonating = true;
		EnableUiPrivilege(systemImpersonationToken, SE_ASSIGNPRIMARYTOKEN_NAME);
		EnableUiPrivilege(systemImpersonationToken, SE_INCREASE_QUOTA_NAME);
		EnableUiPrivilege(systemImpersonationToken, SE_TCB_NAME);
		if (!DuplicateTokenEx(currentToken, MAXIMUM_ALLOWED, &attributes, SecurityImpersonation, TokenPrimary, &uiAccessToken)) {
			fail(L"DuplicateTokenEx(current primary)");
			break;
		}
		DWORD uiAccess = 1;
		if (!SetTokenInformation(uiAccessToken, TokenUIAccess, &uiAccess, sizeof(uiAccess))) {
			fail(L"SetTokenInformation(TokenUIAccess)");
			break;
		}
		DWORD verifiedUiAccess = 0;
		DWORD returned = 0;
		if (!GetTokenInformation(uiAccessToken, TokenUIAccess, &verifiedUiAccess, sizeof(verifiedUiAccess), &returned) || verifiedUiAccess == 0) {
			fail(L"Verify TokenUIAccess");
			break;
		}
		wchar_t path[32768]{};
		DWORD pathLength = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
		if (pathLength == 0 || pathLength >= ARRAYSIZE(path)) {
			fail(L"GetModuleFileNameW");
			break;
		}
		std::wstring executable(path, pathLength);
		std::wstring commandLine = QuoteCommandLineArgument(executable) + L" " + kUiAccessRestartArgument;
		STARTUPINFOW startup{};
		startup.cb = sizeof(startup);
		wchar_t desktop[] = L"winsta0\\default";
		startup.lpDesktop = desktop;
		PROCESS_INFORMATION process{};
		if (!CreateProcessAsUserW(uiAccessToken, executable.c_str(), commandLine.data(), nullptr, nullptr, FALSE,
			CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &startup, &process)) {
			fail(L"CreateProcessAsUserW(UIAccess)");
			break;
		}
		HANDLE launchedToken = nullptr;
		DWORD launchedUiAccess = 0;
		DWORD launchedReturned = 0;
		const bool openedLaunchedToken = OpenProcessToken(process.hProcess, TOKEN_QUERY, &launchedToken) != FALSE;
		const bool queriedLaunchedToken = openedLaunchedToken && GetTokenInformation(launchedToken, TokenUIAccess,
			&launchedUiAccess, sizeof(launchedUiAccess), &launchedReturned) != FALSE;
		const bool launchedWithUiAccess = queriedLaunchedToken && launchedUiAccess != 0;
		const DWORD verificationError = launchedWithUiAccess ? ERROR_SUCCESS :
			(queriedLaunchedToken ? ERROR_PRIVILEGE_NOT_HELD : GetLastError());
		if (launchedToken) CloseHandle(launchedToken);
		if (!launchedWithUiAccess) {
			TerminateProcess(process.hProcess, 1);
			CloseHandle(process.hThread);
			CloseHandle(process.hProcess);
			fail(L"Verify launched process TokenUIAccess", verificationError);
			break;
		}
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
		result.success = true;
	} while (false);
	if (impersonating) RevertToSelf();
	if (uiAccessToken) CloseHandle(uiAccessToken);
	if (systemImpersonationToken) CloseHandle(systemImpersonationToken);
	if (sourceToken) CloseHandle(sourceToken);
	if (sourceProcess) CloseHandle(sourceProcess);
	if (currentToken) CloseHandle(currentToken);
	return result;
}

using SetWindowBandFunction = BOOL(WINAPI*)(HWND, HWND, DWORD);

SetWindowBandFunction ResolveSetWindowBand()
{
	static SetWindowBandFunction function = [] {
		const HMODULE user32 = GetModuleHandleW(L"user32.dll");
		const FARPROC address = user32 ? GetProcAddress(user32, "SetWindowBand") : nullptr;
		return address ? std::bit_cast<SetWindowBandFunction>(address) : nullptr;
	}();
	return function;
}

// SetWindowBand 是未文档化 API，返回值约定不稳：可能是 BOOL（非 0 成功），
// 也可能是 NTSTATUS（0 才是成功）。按非 0 判成功会把成功误判成失败，
// 结果就是"窗口确实是超级置顶，状态却显示普通置顶"。
// 这里不再依赖返回值，改用 GetWindowBand 复核实际窗口带。
using GetWindowBandFunction = BOOL(WINAPI*)(HWND, PDWORD);

GetWindowBandFunction ResolveGetWindowBand()
{
	static GetWindowBandFunction function = [] {
		const HMODULE user32 = GetModuleHandleW(L"user32.dll");
		const FARPROC address = user32 ? GetProcAddress(user32, "GetWindowBand") : nullptr;
		return address ? std::bit_cast<GetWindowBandFunction>(address) : nullptr;
	}();
	return function;
}

bool ApplyHighestPermittedTopmost(HWND window, bool pinned, bool* uiAccessBandApplied = nullptr)
{
	if (uiAccessBandApplied) *uiAccessBandApplied = false;
	if (!window || !IsWindow(window)) return false;
	// 普通窗口的实际窗口带是 1（ZBID_DESKTOP），不是 0。
	constexpr DWORD kWindowBandDesktop = 1;
	constexpr DWORD kWindowBandUiAccess = 2;
	const bool uiAccessProcess = IsCurrentProcessUiAccessEnabled();

	// 先真正设成 topmost，再调 SetWindowBand。窗口带只对 topmost 窗口有意义，
	// 顺序反过来 win32k 会拒绝这次调用。
	if (!SetWindowPos(window, pinned ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER)) return false;
	if (pinned) BringWindowToTop(window);

	bool bandApplied = false;
	if (uiAccessProcess) {
		if (SetWindowBandFunction setWindowBand = ResolveSetWindowBand()) {
			// hWndInsertAfter 只接受 NULL（即 HWND_TOP）或一个有效窗口句柄。
			// 旧代码传 HWND_TOPMOST(-1) / HWND_NOTOPMOST(-2)，win32k 视为无效句柄，
			// 直接返回 FALSE —— 日志里 setResult=0、actual 一直停在 1 就是这个原因。
			const DWORD targetBand = pinned ? kWindowBandUiAccess : kWindowBandDesktop;
			GetWindowBandFunction getWindowBand = ResolveGetWindowBand();
			DWORD bandBefore = 0xFFFFFFFFUL;
			if (getWindowBand) getWindowBand(window, &bandBefore);
			SetLastError(ERROR_SUCCESS);
			const BOOL setResult = setWindowBand(window, HWND_TOP, targetBand);
			const DWORD setError = GetLastError();
			DWORD bandAfter = 0xFFFFFFFFUL;
			BOOL queryResult = FALSE;
			if (getWindowBand) {
				queryResult = getWindowBand(window, &bandAfter);
				if (queryResult != FALSE) bandApplied = bandAfter == targetBand;
			}
			if (currentLogger) {
				currentLogger->LogInfo(
					L"置顶带：pinned=%d target=%lu before=%lu setResult=%d setError=%lu query=%d after=%lu applied=%d",
					pinned ? 1 : 0, static_cast<unsigned long>(targetBand),
					static_cast<unsigned long>(bandBefore), static_cast<int>(setResult),
					static_cast<unsigned long>(setError), static_cast<int>(queryResult),
					static_cast<unsigned long>(bandAfter), bandApplied ? 1 : 0);
			}
		}
		else if (currentLogger) {
			currentLogger->LogWarn(L"置顶带：user32!SetWindowBand 未解析到");
		}
	}
	else if (currentLogger) {
		currentLogger->LogInfo(L"置顶带：当前进程不是 UIAccess，跳过窗口带设置");
	}

	// 显示文案的依据是「进程是否拿到 TokenUIAccess」，不是窗口带是否设置成功。
	// 实测 SetWindowBand 失败时超级置顶的效果依然在（UIAccess 进程的 topmost
	// 窗口本身就压得住普通 topmost），拿窗口带当判据会把成功显示成普通置顶。
	if (uiAccessBandApplied) *uiAccessBandApplied = uiAccessProcess && pinned;
	if (currentLogger && uiAccessProcess) {
		currentLogger->LogInfo(L"置顶带：窗口带 applied=%d（仅诊断用，不参与超级置顶判定）",
			bandApplied ? 1 : 0);
	}
	return true;
}
constexpr UINT WM_COPYGLOBALDATA_COMPAT = 0x0049;
constexpr UINT TIMER_ANIMATION = 20;
// 服务轮询和动画分开：轮询 5 次/秒足够，动画只在有东西在动时才跑 60 帧。
constexpr UINT TIMER_SERVICE_POLL = 23;
// 托盘修复原来和 TIMER_RERUN 都写了 21：SetTimer 互相顶掉，WM_TIMER 里先命中的
// 是 TIMER_RERUN 分支，修复分支永远走不到；更糟的是首次显示排的 2 秒修复会在
// 两秒后当成「重跑」调用一次 RunOperation。这里独占一个号。
constexpr UINT TIMER_TRAY_REPAIR = 25;
constexpr UINT TIMER_RERUN = 21;
constexpr UINT TIMER_AUTO_SHUT = 22;
// 更新替换完成后停一下再退出，让「更新完成」这一帧留得住。
constexpr UINT TIMER_UPDATE_RESTART = 24;
// 普通置顶靠每 50ms 重设一次 HWND_TOPMOST 压住别的 topmost 窗口；超级置顶
// 走 UIAccess 窗口带，用不上这个循环，切换时就把定时器停掉。
constexpr UINT TIMER_TOPMOST_KEEP = 26;
// 启动后自动查一次更新。延迟触发是为了让首帧、驱动加载、宿主巡查这些启动期
// 动作先跑完 —— 它们都要抢 CPU，叠在一起时探测反而更容易超时失败。
constexpr UINT TIMER_AUTO_UPDATE = 27;
// 聊天室轮询：每秒醒一次，实际请求间隔由 PollChatIfDue 按 3 秒节流。
constexpr UINT TIMER_CHAT_POLL = 28;
constexpr int CMD_POWER_SHUTDOWN = 41001;
constexpr int CMD_POWER_RESTART = 41002;
constexpr int CMD_POWER_EXIT = 41003;
// 「结束电子教室」的弹菜单：极域一条、每个产品一条（+100 偏移），最后是全部。
constexpr int CMD_END_JIYU = 41010;
constexpr int CMD_END_EDU_BASE = 41100;
constexpr int CMD_END_ALL = 41011;
// 启动那一半。极域走 Rerun()，其他教室按产品名走 StartEduHost()。
constexpr int CMD_START_JIYU = 41012;
constexpr int CMD_START_EDU_BASE = 41200;
constexpr int IDC_NET_IP = 42001;
constexpr int IDC_NET_PORT = 42002;
constexpr int IDC_NET_MESSAGE = 42003;
constexpr int IDC_NET_COMMAND = 42004;
constexpr int IDC_NET_DETECT_PORT = 42005;
constexpr int IDC_NET_SEND_MESSAGE = 42006;
constexpr int IDC_NET_SEND_COMMAND = 42007;
constexpr int IDC_NET_SHUTDOWN = 42008;
constexpr int IDC_NET_REBOOT = 42009;
constexpr int IDC_NET_SCAN = 42010;
constexpr int IDC_NET_RESULTS = 42011;
constexpr int IDC_NET_TEACHER = 42012;
constexpr int IDC_TEACHER_REFRESH = 43001;
constexpr int IDC_TEACHER_CHAT_INPUT = 43002;
constexpr int IDC_TEACHER_CHAT_SEND = 43007;
constexpr int IDC_TEACHER_BLACK = 43003;
constexpr int IDC_TEACHER_UNLOCK = 43004;
constexpr int IDC_TEACHER_SHUTDOWN = 43005;
constexpr int IDC_TEACHER_REBOOT = 43006;
constexpr int IDC_TEACHER_VIEW = 43008;
constexpr int IDC_TEACHER_STUDENTS = 43009;
constexpr int IDC_ADV_HOTKEY_FAKE = 44001;
constexpr int IDC_ADV_HOTKEY_SHOW = 44002;
constexpr int IDC_ADV_INTERVAL = 44003;
constexpr int IDC_EXIT_CONFIRM_OK = 46002;
constexpr int IDC_EXIT_CONFIRM_CANCEL = 46003;

HANDLE materialIconFontHandle = nullptr;
DWORD materialIconFontCount = 0;
std::unique_ptr<PrivateFontCollection> materialIconCollection;
std::unique_ptr<FontFamily> materialIconFamily;
std::map<int, std::unique_ptr<Font>> materialIconFonts;
std::unique_ptr<StringFormat> materialIconFormat;
std::array<bool, 19> materialIconGlyphs{};
bool materialIconFontUsable = false;

const wchar_t* MaterialIconGlyph(int icon);
void UnloadMaterialIconFont();

bool MaterialIconGlyphExists(const wchar_t* glyph)
{
	if (!glyph || !*glyph) return false;
	HDC dc = CreateCompatibleDC(nullptr);
	if (!dc) return false;
	HFONT font = CreateFontW(24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		DEFAULT_QUALITY, DEFAULT_PITCH, L"Material Icons");
	if (!font) {
		DeleteDC(dc);
		return false;
	}
	HGDIOBJ old = SelectObject(dc, font);
	WORD glyphIndex = 0;
	const DWORD result = GetGlyphIndicesW(dc, glyph, 1, &glyphIndex, GGI_MARK_NONEXISTING_GLYPHS);
	SelectObject(dc, old);
	DeleteObject(font);
	DeleteDC(dc);
	return result != GDI_ERROR && glyphIndex != 0 && glyphIndex != 0xFFFF;
}

bool LoadMaterialIconFont(HINSTANCE instance)
{
	if (materialIconFontHandle) return true;
	HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(153), RT_RCDATA);
	if (!resource) return false;
	HGLOBAL loaded = LoadResource(instance, resource);
	DWORD size = SizeofResource(instance, resource);
	void* data = loaded ? LockResource(loaded) : nullptr;
	if (!data || size == 0) return false;
	materialIconFontHandle = AddFontMemResourceEx(data, size, nullptr, &materialIconFontCount);
	if (!materialIconFontHandle || materialIconFontCount == 0) return false;
	materialIconCollection = std::make_unique<PrivateFontCollection>();
	materialIconFamily = std::make_unique<FontFamily>();
	INT familyCount = 0;
	if (!materialIconCollection || !materialIconFamily ||
		materialIconCollection->AddMemoryFont(data, static_cast<INT>(size)) != Ok ||
		materialIconCollection->GetFamilies(1, materialIconFamily.get(), &familyCount) != Ok ||
		familyCount != 1 || materialIconFamily->GetLastStatus() != Ok) {
		UnloadMaterialIconFont();
		return false;
	}
	for (int i = 0; i < static_cast<int>(materialIconGlyphs.size()); ++i)
		materialIconGlyphs[i] = MaterialIconGlyphExists(MaterialIconGlyph(i));
	materialIconFontUsable = std::any_of(materialIconGlyphs.begin(), materialIconGlyphs.end(),
		[](bool available) { return available; });
	if (materialIconFontUsable) {
		materialIconFormat = std::make_unique<StringFormat>();
		materialIconFormat->SetAlignment(StringAlignmentCenter);
		materialIconFormat->SetLineAlignment(StringAlignmentCenter);
	}
	return materialIconFontUsable;
}

void UnloadMaterialIconFont()
{
	materialIconFonts.clear();
	materialIconFormat.reset();
	materialIconFamily.reset();
	materialIconCollection.reset();
	materialIconFontUsable = false;
	materialIconGlyphs.fill(false);
	if (materialIconFontHandle) {
		RemoveFontMemResourceEx(materialIconFontHandle);
		materialIconFontHandle = nullptr;
		materialIconFontCount = 0;
	}
}

// 原生 owner-draw 按钮不会向父窗口汇报悬停，各自挂一个子类化过程记录状态，
// 再让 DrawNativeButton 按这个标志混色 —— 否则网络页的按钮是全界面唯一没有悬停的。
std::unordered_map<HWND, bool>& NativeButtonHoverMap()
{
	static std::unordered_map<HWND, bool> map;
	return map;
}

LRESULT CALLBACK NativeButtonHoverProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
	UINT_PTR, DWORD_PTR)
{
	switch (message) {
	case WM_MOUSEMOVE: {
		bool& hovered = NativeButtonHoverMap()[window];
		if (!hovered) {
			hovered = true;
			InvalidateRect(window, nullptr, FALSE);
		}
		TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, window, 0 };
		TrackMouseEvent(&track);
		return 0;
	}
	case WM_MOUSELEAVE:
		NativeButtonHoverMap()[window] = false;
		InvalidateRect(window, nullptr, FALSE);
		return 0;
	case WM_NCDESTROY:
		NativeButtonHoverMap().erase(window);
		RemoveWindowSubclass(window, NativeButtonHoverProc, 0);
		break;
	}
	return DefSubclassProc(window, message, wParam, lParam);
}

void EnableNativeButtonHover(HWND button)
{
	if (!button) return;
	SetWindowSubclass(button, NativeButtonHoverProc, 0, 0);
}

COLORREF BlendColorRef(COLORREF from, COLORREF to, double amount)
{
	auto mix = [amount](int a, int b) {
		return static_cast<int>(a + (b - a) * amount);
	};
	return RGB(mix(GetRValue(from), GetRValue(to)), mix(GetGValue(from), GetGValue(to)),
		mix(GetBValue(from), GetBValue(to)));
}

// 原生 owner-draw 按钮的窗口是直角的，自绘圆角之外那四块会露出**控件类擦背景**
// 留下的颜色 —— DefWindowProc 对 WM_CTLCOLORBTN 返回 COLOR_BTNFACE，也就是
// RGB(240,240,240)。深色卡片上就是按钮四角各一块近白三角，连起来像一圈白边。
// 所以 DrawNativeButton 必须先把整个按钮矩形按它所在的卡片色铺一遍。
COLORREF CardSurfaceColor(bool dark)
{
	return dark ? RGB(33, 40, 37) : RGB(255, 255, 255);
}

// 退出确认面板的底色。面板填充、输入框背景、按钮四角的补底都用它，别各写一份。
COLORREF ExitPanelColor(bool dark)
{
	return dark ? RGB(38, 45, 42) : RGB(255, 255, 255);
}

void DrawNativeButton(const DRAWITEMSTRUCT* item, HFONT font, bool dark, COLORREF surface, bool hover = false)
{
	const bool pressed = (item->itemState & ODS_SELECTED) != 0;
	const int id = static_cast<int>(item->CtlID);
	COLORREF fill = RGB(219, 238, 232);
	COLORREF textColor = RGB(0, 81, 72);
	if (id == IDC_NET_SEND_MESSAGE || id == IDC_NET_SEND_COMMAND) {
		fill = pressed ? RGB(0, 81, 72) : RGB(0, 107, 95);
		textColor = RGB(255, 255, 255);
	}
	else if (id == IDC_NET_SHUTDOWN || id == IDC_NET_REBOOT) {
		fill = pressed ? RGB(238, 220, 178) : RGB(255, 243, 205);
		textColor = RGB(91, 66, 0);
	}
	if (dark) {
		fill = RGB(43, 76, 69);
		textColor = RGB(177, 239, 228);
		if (id == IDC_NET_SEND_MESSAGE || id == IDC_NET_SEND_COMMAND) {
			fill = pressed ? RGB(95, 186, 171) : RGB(130, 213, 199);
			textColor = RGB(0, 55, 49);
		}
		else if (id == IDC_NET_SHUTDOWN || id == IDC_NET_REBOOT) {
			fill = RGB(64, 53, 28);
			textColor = RGB(255, 220, 141);
		}
	}
	if (!pressed) {
		// 悬停往深一档走；主色按钮压暗、浅色按钮加深一档，方向一致。
		if (id == IDC_NET_SEND_MESSAGE || id == IDC_NET_SEND_COMMAND) {
			fill = hover ? BlendColorRef(fill, dark ? RGB(110, 200, 186) : RGB(0, 86, 77), 0.65) : fill;
		}
		else if (id == IDC_NET_SHUTDOWN || id == IDC_NET_REBOOT) {
			fill = hover ? BlendColorRef(fill, dark ? RGB(82, 68, 36) : RGB(252, 231, 176), 0.65) : fill;
		}
		else {
			fill = hover ? BlendColorRef(fill, dark ? RGB(56, 96, 87) : RGB(203, 228, 219), 0.65) : fill;
		}
	}
	RECT rect = item->rcItem;
	// 先把圆角外面的四角铺成卡片色。RoundRect 只填圆角以内，剩下的就是上面
	// 说的那块 COLOR_BTNFACE —— 这一行是修白边的全部关键，别删。
	HBRUSH surfaceBrush = CreateSolidBrush(surface);
	FillRect(item->hDC, &rect, surfaceBrush);
	DeleteObject(surfaceBrush);

	HBRUSH brush = CreateSolidBrush(fill);
	HPEN pen = CreatePen(PS_NULL, 0, 0);
	HGDIOBJ oldBrush = SelectObject(item->hDC, brush);
	HGDIOBJ oldPen = SelectObject(item->hDC, pen);
	RoundRect(item->hDC, rect.left, rect.top, rect.right, rect.bottom, 22, 22);
	HGDIOBJ oldFont = SelectObject(item->hDC, font);
	SetBkMode(item->hDC, TRANSPARENT);
	SetTextColor(item->hDC, textColor);
	wchar_t text[64]{};
	GetWindowTextW(item->hwndItem, text, _countof(text));
	DrawTextW(item->hDC, text, -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
	SelectObject(item->hDC, oldFont);
	SelectObject(item->hDC, oldBrush);
	SelectObject(item->hDC, oldPen);
	DeleteObject(brush);
	DeleteObject(pen);
}

// 顺序必须与 MainWindow.h 的 Page 枚举逐项对齐（导航用 static_cast<int>(page) 反查）。
// 前 9 项是功能页（工作区），后 6 项是社区与帮助：公告栏在最前，接着聊天室、应用市场，
// 交流群/赞助者/关于软件收尾。
const wchar_t* kNavLabels[] = {
	L"状态总览", L"防护策略", L"替换画面", L"高级配置", L"进程注入", L"网络工具", L"系统修复", L"驱动管理", L"运行日志",
	L"公告栏", L"聊天室", L"应用市场", L"交流群", L"赞助者", L"关于软件"
};
const wchar_t* kPageTitles[] = {
	L"状态总览", L"防护策略", L"替换画面", L"高级配置", L"进程注入", L"网络工具", L"系统修复", L"驱动管理", L"运行日志",
	L"公告栏", L"聊天室", L"应用市场", L"QQ 交流群", L"赞助者", L"关于 Dzjs Trainer"
};
// 侧栏项数。三处循环（布局、悬停命中、点击命中）原本各写一个 11，
// 删页时漏改任何一处都会让最后一项点不动 —— 收成一个常量，由数组长度推出，
// 保证「标签表少一项」和「循环多跑一次」不会同时发生。
constexpr int kNavCount = static_cast<int>(sizeof(kNavLabels) / sizeof(kNavLabels[0]));
const wchar_t* kToggleLabels[] = {
	L"\u62e6\u622a\u8fdc\u7a0b\u8fd0\u884c\u7a0b\u5e8f", L"\u76f4\u63a5\u62d2\u7edd\u8fdc\u7a0b\u547d\u4ee4", L"\u5141\u8bb8\u5e7f\u64ad\u7a97\u53e3\u7f6e\u9876", L"\u963b\u6b62\u8fdc\u7a0b\u7ed3\u675f\u8fdb\u7a0b",
	L"\u5141\u8bb8\u6559\u5e08\u67e5\u770b\u5c4f\u5e55", L"\u963b\u6b62\u8fdc\u7a0b\u5173\u95ed\u7a97\u53e3", L"\u5141\u8bb8\u6559\u5e08\u63a7\u5236\u7535\u8111",
	L"\u62e6\u622a\u8fdc\u7a0b\u7a97\u53e3\u64cd\u4f5c", L"\u62e6\u622a\u6781\u57df\u9a71\u52a8\u8bbf\u95ee",
	// 强制窗口化：全屏请求改成工作区里的窗口，右边那颗胶囊是窗口大小档位。
	L"\u5f3a\u5236\u7a97\u53e3\u5316",
	L"\u89c6\u9891\u6d41\u4fdd\u62a4"
};
// 防护策略页的开关数量（第 11 项「视频流保护」不在这张表里，它走下面的媒体面板）。
constexpr int kProtectionToggleCount = 10;

Color C(bool dark, BYTE r, BYTE g, BYTE b, BYTE dr, BYTE dg, BYTE db, BYTE a = 255) {
	return Color(a, dark ? dr : r, dark ? dg : g, dark ? db : b);
}

Color Blend(const Color& from, const Color& to, float amount) {
	amount = std::max(0.0f, std::min(1.0f, amount));
	auto mix = [amount](BYTE a, BYTE b) {
		return static_cast<BYTE>(a + (b - a) * amount);
	};
	return Color(mix(from.GetA(), to.GetA()), mix(from.GetR(), to.GetR()),
		mix(from.GetG(), to.GetG()), mix(from.GetB(), to.GetB()));
}

void BuildRoundPath(GraphicsPath& path, const RectF& rect, float radius) {
	const float d = radius * 2.0f;
	path.AddArc(rect.X, rect.Y, d, d, 180, 90);
	path.AddArc(rect.GetRight() - d, rect.Y, d, d, 270, 90);
	path.AddArc(rect.GetRight() - d, rect.GetBottom() - d, d, d, 0, 90);
	path.AddArc(rect.X, rect.GetBottom() - d, d, d, 90, 90);
	path.CloseFigure();
}

void FillRound(Graphics& g, const RectF& rect, float radius, const Color& color) {
	SolidBrush brush(color);
	GraphicsPath path;
	BuildRoundPath(path, rect, radius);
	g.FillPath(&brush, &path);
}

void StrokeRound(Graphics& g, const RectF& rect, float radius, const Color& color, float width = 1.0f) {
	Pen pen(color, width);
	GraphicsPath path;
	BuildRoundPath(path, rect, radius);
	g.DrawPath(&pen, &path);
}

void FillRound(Graphics& g, const RectF& rect, float radius, Brush& brush) {
	GraphicsPath path;
	BuildRoundPath(path, rect, radius);
	g.FillPath(&brush, &path);
}

// 卡片投影。GDI+ 没有高斯模糊，用三层低透明度的外扩圆角矩形叠出柔和过渡。
// 实测单次 FillRound 约 0.01 ms，一页十来张卡片只多 0.3 ms，换来整页的立体感。
void SoftShadow(Graphics& g, const RectF& rect, float radius, bool dark, float strength = 1.0f)
{
	static const BYTE lightAlpha[3] = { 13, 8, 4 };
	static const BYTE darkAlpha[3] = { 30, 18, 9 };
	for (int layer = 2; layer >= 0; --layer) {
		const float spread = (layer + 1) * 2.5f;
		const int raw = static_cast<int>((dark ? darkAlpha[layer] : lightAlpha[layer]) * strength);
		if (raw <= 0) continue;
		FillRound(g,
			RectF(rect.X - spread, rect.Y - spread + 2.0f,
				rect.Width + spread * 2.0f, rect.Height + spread * 2.0f),
			radius + spread, Color(static_cast<BYTE>(raw > 255 ? 255 : raw), 0, 0, 0));
	}
}

const wchar_t* MaterialIconGlyph(int icon)
{
	// Google Material Icons code points. The hand-drawn implementation below
	// remains the fallback for systems where the embedded font cannot load.
	switch (icon) {
	case 0: return L"\uE871"; // dashboard
	case 1: return L"\uE32A"; // security
	case 2: return L"\uE3D7"; // list_alt
	case 3: return L"\uE88E"; // info
	case 4: return L"\uE0F3"; // push_pin
	case 5: return L"\uE30C"; // terminal
	case 6: return L"\uE429"; // tune
	case 7: return L"\uE8AC"; // power_settings_new
	case 8: return L"\uE518"; // light_mode
	case 9: return L"\uE51C"; // dark_mode
	// 更新弹窗用的三个图标。
	case 10: return L"\uE2C4"; // file_download
	case 11: return L"\uE86C"; // check_circle
	case 12: return L"\uE002"; // warning
	case 13: return L"\uE87D"; // favorite（赞助者）
	case 14: return L"\uE7EF"; // group（交流群）
	case 15: return L"\uE869"; // build（系统修复）
	case 16: return L"\uE322"; // memory（驱动管理）
	case 17: return L"\uE0B7"; // chat_bubble（聊天室）
	case 18: return L"\uE8D1"; // storefront（应用市场）
	case 19: return L"\uE85A"; // announcement（公告栏）
	default: return nullptr;
	}
}

void DrawIcon(Graphics& g, int icon, float x, float y, const Color& color, float size = 20.0f) {
	const wchar_t* glyph = MaterialIconGlyph(icon);
	if (materialIconFontUsable && glyph && icon >= 0 && icon < static_cast<int>(materialIconGlyphs.size()) && materialIconGlyphs[icon]) {
		const int pixelSize = std::max(1, static_cast<int>(std::lround(size)));
		auto found = materialIconFonts.find(pixelSize);
		if (found == materialIconFonts.end()) {
			auto font = std::make_unique<Font>(materialIconFamily.get(), static_cast<REAL>(pixelSize), FontStyleRegular, UnitPixel);
			if (font->GetLastStatus() == Ok)
				found = materialIconFonts.emplace(pixelSize, std::move(font)).first;
		}
		if (found != materialIconFonts.end() && materialIconFormat) {
			SolidBrush brush(color);
			if (g.DrawString(glyph, -1, found->second.get(), RectF(x, y, size, size), materialIconFormat.get(), &brush) == Ok)
				return;
		}
	}
	Pen pen(color, 1.8f);
	pen.SetStartCap(LineCapRound);
	pen.SetEndCap(LineCapRound);
	pen.SetLineJoin(LineJoinRound);
	const float s = size / 20.0f;
	auto X = [x, s](float value) { return x + value * s; };
	auto Y = [y, s](float value) { return y + value * s; };
	switch (icon) {
	case 0: // dashboard
		g.DrawRectangle(&pen, X(2), Y(2), 6 * s, 6 * s); g.DrawRectangle(&pen, X(12), Y(2), 6 * s, 6 * s);
		g.DrawRectangle(&pen, X(2), Y(12), 6 * s, 6 * s); g.DrawRectangle(&pen, X(12), Y(12), 6 * s, 6 * s); break;
	case 1: { // shield
		PointF points[] = { {X(10),Y(1)}, {X(17),Y(4)}, {X(16),Y(12)}, {X(10),Y(19)}, {X(4),Y(12)}, {X(3),Y(4)} };
		g.DrawPolygon(&pen, points, 6); g.DrawLine(&pen, X(7), Y(10), X(9), Y(12)); g.DrawLine(&pen, X(9), Y(12), X(13), Y(8)); break;
	}
	case 2: // logs
		g.DrawRectangle(&pen, X(3), Y(2), 14 * s, 16 * s);
		for (int i = 0; i < 3; ++i) {
			const float row = static_cast<float>(i * 4);
			g.DrawLine(&pen, X(7), Y(6.0f + row), X(14), Y(6.0f + row));
			g.DrawEllipse(&pen, X(5), Y(5.0f + row), 1 * s, 1 * s);
		} break;
	case 3: // info
		g.DrawEllipse(&pen, X(2), Y(2), 16 * s, 16 * s); g.DrawLine(&pen, X(10), Y(9), X(10), Y(14)); g.DrawEllipse(&pen, X(9.5f), Y(5), 1 * s, 1 * s); break;
	case 4: // pin
		g.DrawLine(&pen, X(5), Y(4), X(15), Y(14)); g.DrawLine(&pen, X(12), Y(3), X(17), Y(8));
		g.DrawLine(&pen, X(8), Y(9), X(3), Y(14)); g.DrawLine(&pen, X(8), Y(9), X(12), Y(13)); g.DrawLine(&pen, X(8), Y(13), X(4), Y(17)); break;
	case 5: // process
		g.DrawRectangle(&pen, X(3), Y(3), 14 * s, 14 * s); g.DrawLine(&pen, X(7), Y(10), X(13), Y(10)); break;
	case 6: // sliders
		g.DrawLine(&pen, X(3), Y(5), X(17), Y(5)); g.DrawEllipse(&pen, X(6), Y(3), 4 * s, 4 * s);
		g.DrawLine(&pen, X(3), Y(15), X(17), Y(15)); g.DrawEllipse(&pen, X(11), Y(13), 4 * s, 4 * s); break;
	case 7: // power
		g.DrawArc(&pen, X(3), Y(3), 14 * s, 14 * s, -55, 290); g.DrawLine(&pen, X(10), Y(1), X(10), Y(10)); break;
	case 8: // sun
		g.DrawEllipse(&pen, X(6), Y(6), 8 * s, 8 * s);
		g.DrawLine(&pen, X(10), Y(1), X(10), Y(4)); g.DrawLine(&pen, X(10), Y(16), X(10), Y(19));
		g.DrawLine(&pen, X(1), Y(10), X(4), Y(10)); g.DrawLine(&pen, X(16), Y(10), X(19), Y(10)); break;
	case 9: // moon
	{
		GraphicsPath moon;
		moon.StartFigure();
		moon.AddBezier(PointF(X(12), Y(2)), PointF(X(3), Y(3)), PointF(X(3), Y(17)), PointF(X(12), Y(18)));
		moon.AddBezier(PointF(X(12), Y(18)), PointF(X(8), Y(14)), PointF(X(8), Y(6)), PointF(X(12), Y(2)));
		moon.CloseFigure();
		SolidBrush fill(color);
		g.FillPath(&fill, &moon);
		break;
	}
	// 以下三个只给更新弹窗用：字体没加载成功时才走这里。
	case 10: // download
		g.DrawLine(&pen, X(10), Y(2), X(10), Y(13));
		g.DrawLine(&pen, X(10), Y(13), X(6), Y(9));
		g.DrawLine(&pen, X(10), Y(13), X(14), Y(9));
		g.DrawLine(&pen, X(3), Y(16), X(17), Y(16));
		break;
	case 11: // check_circle
		g.DrawEllipse(&pen, X(2), Y(2), 16 * s, 16 * s);
		g.DrawLine(&pen, X(6), Y(10), X(9), Y(13));
		g.DrawLine(&pen, X(9), Y(13), X(14), Y(7));
		break;
	case 12: // warning
		g.DrawEllipse(&pen, X(2), Y(2), 16 * s, 16 * s);
		g.DrawLine(&pen, X(10), Y(6), X(10), Y(12));
		g.DrawEllipse(&pen, X(9.5f), Y(14), 1 * s, 1 * s);
		break;
	case 13: // heart
	{
		GraphicsPath heart;
		heart.StartFigure();
		heart.AddBezier(PointF(X(10), Y(17)), PointF(X(2), Y(11)), PointF(X(2), Y(6)), PointF(X(5.5f), Y(4)));
		heart.AddBezier(PointF(X(5.5f), Y(4)), PointF(X(8), Y(2.5f)), PointF(X(10), Y(4.5f)), PointF(X(10), Y(5.5f)));
		heart.AddBezier(PointF(X(10), Y(5.5f)), PointF(X(10), Y(4.5f)), PointF(X(12), Y(2.5f)), PointF(X(14.5f), Y(4)));
		heart.AddBezier(PointF(X(14.5f), Y(4)), PointF(X(18), Y(6)), PointF(X(18), Y(11)), PointF(X(10), Y(17)));
		heart.CloseFigure();
		g.DrawPath(&pen, &heart);
		break;
	}
	case 14: // group（交流群）
		// 一个正脸 + 后面半个人。字体没加载成功时群卡左侧仍是个"人"，不是空心圆。
		g.DrawEllipse(&pen, X(7.5f), Y(2.5f), 6 * s, 6 * s);
		g.DrawArc(&pen, X(3.5f), Y(10.5f), 13 * s, 11 * s, 200, 140);
		g.DrawEllipse(&pen, X(14), Y(5), 4.5f * s, 4.5f * s);
		g.DrawArc(&pen, X(13), Y(11), 7 * s, 8 * s, 205, 125);
		break;
	case 15: // build（系统修复）：开口扳手，斜柄 + 顶端六角口
		g.DrawLine(&pen, X(4.5f), Y(16), X(11.5f), Y(9));
		g.DrawEllipse(&pen, X(2), Y(13.5f), 5 * s, 5 * s);
		g.DrawArc(&pen, X(9.5f), Y(1.5f), 8.5f * s, 8.5f * s, 120, 250);
		g.DrawLine(&pen, X(15), Y(8.5f), X(18), Y(5.5f));
		break;
	case 16: // memory（驱动管理）：芯片外框 + 引脚
		g.DrawRectangle(&pen, X(5), Y(5), 10 * s, 10 * s);
		g.DrawRectangle(&pen, X(8), Y(8), 4 * s, 4 * s);
		for (int pin = 0; pin < 3; ++pin) {
			const float offset = 7.0f + pin * 3.0f;
			g.DrawLine(&pen, X(offset), Y(2), X(offset), Y(5));
			g.DrawLine(&pen, X(offset), Y(15), X(offset), Y(18));
			g.DrawLine(&pen, X(2), Y(offset), X(5), Y(offset));
			g.DrawLine(&pen, X(15), Y(offset), X(18), Y(offset));
		}
		break;
	case 17: // chat bubble（聊天室）
		g.DrawArc(&pen, X(2), Y(3), 16 * s, 12 * s, 200, 300);
		g.DrawLine(&pen, X(5), Y(13), X(4), Y(17));
		g.DrawLine(&pen, X(4), Y(17), X(9), Y(14));
		break;
	case 18: // storefront（应用市场）
		g.DrawLine(&pen, X(2), Y(7), X(4), Y(3));
		g.DrawLine(&pen, X(4), Y(3), X(16), Y(3));
		g.DrawLine(&pen, X(16), Y(3), X(18), Y(7));
		g.DrawLine(&pen, X(2), Y(7), X(18), Y(7));
		g.DrawLine(&pen, X(4), Y(7), X(4), Y(17));
		g.DrawLine(&pen, X(16), Y(7), X(16), Y(17));
		g.DrawLine(&pen, X(4), Y(17), X(16), Y(17));
		g.DrawRectangle(&pen, X(8), Y(10), 4 * s, 7 * s);
		break;
	case 19: // announcement（公告栏）：喇叭 + 声波
		g.DrawLine(&pen, X(3), Y(8), X(6), Y(8));
		{
			PointF horn[] = { {X(6), Y(8)}, {X(16), Y(4)}, {X(16), Y(16)}, {X(6), Y(12)} };
			g.DrawPolygon(&pen, horn, 4);
		}
		g.DrawLine(&pen, X(8), Y(12), X(10), Y(17));
		g.DrawArc(&pen, X(11), Y(6), 5 * s, 8 * s, -50, 100);
		break;
	default: g.DrawEllipse(&pen, X(3), Y(3), 14 * s, 14 * s); break;
	}
}

// GDI+ 的 Font 构造要走一次字体库解析，单次约 0.15 ms。一帧里几十次 Text()
// 累计起来就是十几毫秒 —— 实测 60 次绘制从 9.2 ms 降到 1.8 ms。按
// (像素字号, 字形) 缓存，绘制线程只有一个，不需要加锁。
std::unordered_map<int, std::unique_ptr<Font>>& TextFontCache()
{
	static std::unordered_map<int, std::unique_ptr<Font>> cache;
	return cache;
}

Font* ResolveTextFont(float size, FontStyle style)
{
	const int pixelSize = std::max(1, static_cast<int>(std::lround(size)));
	const int key = pixelSize * 16 + static_cast<int>(style);
	auto& cache = TextFontCache();
	auto found = cache.find(key);
	if (found != cache.end()) return found->second.get();
	auto font = std::make_unique<Font>(L"Microsoft YaHei UI", static_cast<REAL>(pixelSize), style, UnitPixel);
	if (font->GetLastStatus() != Ok) return nullptr;
	Font* raw = font.get();
	cache.emplace(key, std::move(font));
	return raw;
}

// 静态缓存必须在 GdiplusShutdown 之前清空，否则进程退出时 Font 析构会碰到
// 已经拆掉的 GDI+ 状态而崩溃（和析构函数里那段注释是同一类问题）。
void ReleaseTextFontCache()
{
	TextFontCache().clear();
}

// StringFormat 同样有析构顺序问题，这里故意 new 出来不释放：进程退出时不需要
// 回收，也就不会在 GdiplusShutdown 之后被析构。
StringFormat* ResolveTextFormat(StringAlignment align)
{
	struct FormatSet {
		StringFormat nearFormat;
		StringFormat centerFormat;
		StringFormat farFormat;
		FormatSet()
		{
			nearFormat.SetAlignment(StringAlignmentNear);
			centerFormat.SetAlignment(StringAlignmentCenter);
			farFormat.SetAlignment(StringAlignmentFar);
			for (StringFormat* format : { &nearFormat, &centerFormat, &farFormat }) {
				format->SetLineAlignment(StringAlignmentNear);
				format->SetTrimming(StringTrimmingEllipsisCharacter);
			}
		}
	};
	static FormatSet* formats = new FormatSet();
	if (align == StringAlignmentCenter) return &formats->centerFormat;
	if (align == StringAlignmentFar) return &formats->farFormat;
	return &formats->nearFormat;
}

void Text(Graphics& g, const wchar_t* value, float x, float y, float width, float height,
	float size, FontStyle style, const Color& color, StringAlignment align = StringAlignmentNear) {
	Font* font = ResolveTextFont(size, style);
	if (!font) return;
	SolidBrush brush(color);
	g.DrawString(value ? value : L"", -1, font, RectF(x, y, width, height), ResolveTextFormat(align), &brush);
}

bool Hit(const RECT& rect, POINT point) {
	return PtInRect(&rect, point) != FALSE;
}

// 单行 + 省略号。日志里一条记录可能很长，普通 Text 会折行，
// 第二行落到 20px 行高之外被裁成半截字。
StringFormat* ResolveTextFormatSingleLine()
{
	static StringFormat* format = [] {
		auto created = new StringFormat();
		created->SetAlignment(StringAlignmentNear);
		created->SetLineAlignment(StringAlignmentNear);
		created->SetTrimming(StringTrimmingEllipsisCharacter);
		created->SetFormatFlags(StringFormatFlagsNoWrap);
		return created;
	}();
	return format;
}

void TextSingleLine(Graphics& g, const wchar_t* value, float x, float y, float width, float height,
	float size, FontStyle style, const Color& color)
{
	Font* font = ResolveTextFont(size, style);
	if (!font) return;
	SolidBrush brush(color);
	g.DrawString(value ? value : L"", -1, font, RectF(x, y, width, height), ResolveTextFormatSingleLine(), &brush);
}

constexpr wchar_t kExitConfirmClass[] = L"DzjsTrainerExitConfirm";

// 退出确认面板的布局。绘制（PaintExitConfirm）和原生控件（WM_CREATE）共用这一组
// 常量 —— 原来两边各写一套坐标，改一处必然错位。
// 面板里只剩标题、一行说明和两个按钮，所以要不了原来 350 的高度。
constexpr int kExitPanelWidth = 520;
constexpr int kExitPanelHeight = 220;
constexpr int kExitPadX = 34;
constexpr int kExitContentWidth = kExitPanelWidth - kExitPadX * 2;   // 452

constexpr int kExitTitleY = 30;
constexpr int kExitSubtitleY = 74;
constexpr int kExitHintY = 102;
constexpr int kExitButtonY = 152;
constexpr int kExitButtonWidth = 100;
constexpr int kExitButtonHeight = 36;
constexpr int kExitButtonGap = 10;

// 面板圆角：和主界面卡片同一档。
constexpr float kExitPanelRadius = 12.0f;

// 后备缓冲。整帧先在内存里画完，再**一次性** BitBlt 上屏。
//
// 为什么必须有：直接分步往窗口 DC 上画（铺底色 -> 贴壁纸 -> 压暗化 -> 盖面板）
// 时，每一步都是一次独立的写屏幕，而 DWM 会在任意两步之间合成一帧。
// 倒计时每秒跳一次，正好把那个「只画了底色」的中间态暴露出来 —— 实测抓帧
// 抓到过亮度 18 的帧（正好是 Clear 的 RGB(18,18,18)），就是用户看到的「黑一下」。
// 换成后备缓冲之后，窗口每次只收到一次 BitBlt，不存在中间态。
struct ExitBackBuffer {
	HDC dc = nullptr;
	HBITMAP bitmap = nullptr;
	HGDIOBJ oldBitmap = nullptr;
	std::unique_ptr<Gdiplus::Bitmap> surface;   // 包住 DIB 内存，供 GDI+ 直接画
	int width = 0;
	int height = 0;

	bool Create(int w, int h)
	{
		Destroy();
		if (w <= 0 || h <= 0) return false;
		dc = CreateCompatibleDC(nullptr);
		if (!dc) return false;
		BITMAPINFO info{};
		info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		info.bmiHeader.biWidth = w;
		info.bmiHeader.biHeight = -h;      // 负值 = 自上而下，和 GDI+ 坐标一致
		info.bmiHeader.biPlanes = 1;
		info.bmiHeader.biBitCount = 32;
		info.bmiHeader.biCompression = BI_RGB;
		void* bits = nullptr;
		bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
		if (!bitmap || !bits) {
			Destroy();
			return false;
		}
		oldBitmap = SelectObject(dc, bitmap);
		surface = std::make_unique<Gdiplus::Bitmap>(w, h, w * 4,
			PixelFormat32bppRGB, static_cast<BYTE*>(bits));
		if (!surface || surface->GetLastStatus() != Ok) {
			Destroy();
			return false;
		}
		width = w;
		height = h;
		return true;
	}

	void Destroy()
	{
		// Bitmap 只是包着 DIB 的内存，必须先于位图释放，否则析构会写到已释放的页。
		surface.reset();
		if (dc && oldBitmap) SelectObject(dc, oldBitmap);
		oldBitmap = nullptr;
		if (bitmap) {
			DeleteObject(bitmap);
			bitmap = nullptr;
		}
		if (dc) {
			DeleteDC(dc);
			dc = nullptr;
		}
		width = 0;
		height = 0;
	}
};

struct ExitConfirmContext {
	HWND owner = nullptr;
	HWND window = nullptr;
	HDESK desktop = nullptr;
	HANDLE readyEvent = nullptr;
	DWORD desktopFailure = ERROR_SUCCESS;
	std::unique_ptr<Gdiplus::Bitmap> blurredWallpaper;
	ExitBackBuffer backBuffer;
	std::wstring wallpaperPath;
	int panelX = 0;      // 逻辑坐标，绘制前统一 ScaleTransform
	int panelY = 0;
	float scale = 1.0f;
	HFONT font = nullptr;
	// owner-draw 按钮在 WM_DRAWITEM 之前要先擦一遍底，这个刷子就是面板色。
	HBRUSH surfaceBrush = nullptr;
	bool rawInputRegistered = false;
	// 只有真实硬件输入才置位；PostMessage 投来的点击、SendInput 造的按键都过不去。
	bool hardwareConfirm = false;
	bool darkMode = false;
	bool accepted = false;
};

std::unique_ptr<Bitmap> BuildExitWallpaper(LPCWSTR path)
{
	if (!path || path[0] == L'\0') return {};
	std::unique_ptr<Image> source(Image::FromFile(path, FALSE));
	if (!source || source->GetLastStatus() != Ok || source->GetWidth() == 0 || source->GetHeight() == 0)
		return {};
	const int targetWidth = 320;
	const int targetHeight = 180;
	std::unique_ptr<Bitmap> result = std::make_unique<Bitmap>(targetWidth, targetHeight, PixelFormat32bppARGB);
	if (!result || result->GetLastStatus() != Ok) return {};
	Graphics graphics(result.get());
	graphics.SetInterpolationMode(InterpolationModeHighQualityBicubic);
	// 这个底色只在壁纸比例对不上、四周露边时可见。原来是 RGB(25,32,29)，
	// 一片墨绿 —— 换成中性深灰，不参与调色。
	graphics.Clear(Color(255, 18, 18, 18));
	const REAL sourceAspect = static_cast<REAL>(source->GetWidth()) / static_cast<REAL>(source->GetHeight());
	const REAL targetAspect = static_cast<REAL>(targetWidth) / static_cast<REAL>(targetHeight);
	REAL drawWidth = static_cast<REAL>(targetWidth);
	REAL drawHeight = static_cast<REAL>(targetHeight);
	if (sourceAspect > targetAspect) drawWidth = drawHeight * sourceAspect;
	else drawHeight = drawWidth / sourceAspect;
	const REAL drawX = (static_cast<REAL>(targetWidth) - drawWidth) / 2.0f;
	const REAL drawY = (static_cast<REAL>(targetHeight) - drawHeight) / 2.0f;
	graphics.DrawImage(source.get(), drawX, drawY, drawWidth, drawHeight);

	BitmapData data{};
	const Rect bounds(0, 0, targetWidth, targetHeight);
	if (result->LockBits(&bounds, ImageLockModeRead | ImageLockModeWrite, PixelFormat32bppARGB, &data) != Ok)
		return result;
	std::vector<DWORD> sourcePixels(static_cast<size_t>(targetWidth) * targetHeight);
	for (int y = 0; y < targetHeight; ++y) {
		const auto* row = reinterpret_cast<const DWORD*>(reinterpret_cast<const BYTE*>(data.Scan0) + y * data.Stride);
		std::copy(row, row + targetWidth, sourcePixels.begin() + static_cast<size_t>(y) * targetWidth);
	}
	// 盒式模糊改成可分离两遍（先横后纵）。二维 (2r+1)² 采样和两次 (2r+1) 采样
	// 在数学上等价，复杂度从 O(r²) 降到 O(r)。半径同时从 4 降到 3：320x180 上
	// r=3 折算到 1080p 约 18px，比原来的 32px 收敛，桌面的大块结构能认出来，
	// 不至于糊成一片纯色。
	const int radius = 3;
	const int kernelSize = radius * 2 + 1;   // 不叫 window：这个文件里 window 全是 HWND
	std::vector<DWORD> temp(sourcePixels.size(), 0);

	for (int y = 0; y < targetHeight; ++y) {
		const DWORD* srcRow = &sourcePixels[static_cast<size_t>(y) * targetWidth];
		DWORD* dstRow = &temp[static_cast<size_t>(y) * targetWidth];
		for (int x = 0; x < targetWidth; ++x) {
			unsigned int blue = 0, green = 0, red = 0, alpha = 0;
			for (int dx = -radius; dx <= radius; ++dx) {
				const int sampleX = (std::max)(0, (std::min)(targetWidth - 1, x + dx));
				const DWORD pixel = srcRow[sampleX];
				blue += (pixel >> 0) & 0xff;
				green += (pixel >> 8) & 0xff;
				red += (pixel >> 16) & 0xff;
				alpha += (pixel >> 24) & 0xff;
			}
			dstRow[x] = ((alpha / kernelSize) << 24) | ((red / kernelSize) << 16) |
				((green / kernelSize) << 8) | (blue / kernelSize);
		}
	}
	for (int y = 0; y < targetHeight; ++y) {
		auto* row = reinterpret_cast<DWORD*>(reinterpret_cast<BYTE*>(data.Scan0) + y * data.Stride);
		for (int x = 0; x < targetWidth; ++x) {
			unsigned int blue = 0, green = 0, red = 0, alpha = 0;
			for (int dy = -radius; dy <= radius; ++dy) {
				const int sampleY = (std::max)(0, (std::min)(targetHeight - 1, y + dy));
				const DWORD pixel = temp[static_cast<size_t>(sampleY) * targetWidth + x];
				blue += (pixel >> 0) & 0xff;
				green += (pixel >> 8) & 0xff;
				red += (pixel >> 16) & 0xff;
				alpha += (pixel >> 24) & 0xff;
			}
			row[x] = ((alpha / kernelSize) << 24) | ((red / kernelSize) << 16) |
				((green / kernelSize) << 8) | (blue / kernelSize);
		}
	}
	result->UnlockBits(&data);
	return result;
}

DWORD WINAPI ExitConfirmDesktopThreadProc(LPVOID parameter)
{
	auto* context = reinterpret_cast<ExitConfirmContext*>(parameter);
	if (!context || !context->desktop) {
		if (context) {
			context->desktopFailure = ERROR_INVALID_HANDLE;
			SetEvent(context->readyEvent);
		}
		return ERROR_INVALID_HANDLE;
	}
	if (!SetThreadDesktop(context->desktop)) {
		context->desktopFailure = GetLastError();
		if (currentLogger) currentLogger->LogWarn(L"Exit confirm: SetThreadDesktop failed err=%lu", context->desktopFailure);
		SetEvent(context->readyEvent);
		return context->desktopFailure;
	}

	const int screenWidth = GetSystemMetrics(SM_CXSCREEN);
	const int screenHeight = GetSystemMetrics(SM_CYSCREEN);
	context->blurredWallpaper = BuildExitWallpaper(context->wallpaperPath.c_str());
	// 去掉 WS_EX_DLGMODALFRAME 和 WS_BORDER：这是个铺满整屏的窗口，系统会在
	// 暗化后的壁纸边缘画一圈 1px 边框，看起来像一道黑线。
	context->window = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_TOPMOST,
		kExitConfirmClass, L"确认退出", WS_POPUP,
		0, 0, screenWidth, screenHeight, nullptr, nullptr, GetModuleHandleW(nullptr), context);
	if (!context->window) {
		context->desktopFailure = GetLastError();
		if (currentLogger) currentLogger->LogWarn(L"Exit confirm: CreateWindowEx failed err=%lu", context->desktopFailure);
		SetEvent(context->readyEvent);
		return context->desktopFailure;
	}
	// 键盘和鼠标一起注册：确认只认真实硬件输入，两者都挡注入。
	// （SendInput 造出来的 WM_INPUT 事件没有设备句柄，见下面两个处理函数。）
	RAWINPUTDEVICE devices[2]{};
	devices[0].usUsagePage = 0x01;
	devices[0].usUsage = 0x06;   // keyboard
	devices[0].dwFlags = RIDEV_INPUTSINK;
	devices[0].hwndTarget = context->window;
	devices[1].usUsagePage = 0x01;
	devices[1].usUsage = 0x02;   // mouse
	devices[1].dwFlags = RIDEV_INPUTSINK;
	devices[1].hwndTarget = context->window;
	context->rawInputRegistered = RegisterRawInputDevices(devices, 2, sizeof(devices[0])) != FALSE;
	ShowWindow(context->window, SW_SHOW);
	UpdateWindow(context->window);
	SetEvent(context->readyEvent);

	MSG message{};
	while (GetMessageW(&message, nullptr, 0, 0) > 0) {
		if (!IsDialogMessageW(context->window, &message)) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}
	if (context->rawInputRegistered) {
		for (auto& device : devices) {
			device.dwFlags = RIDEV_REMOVE;
			device.hwndTarget = nullptr;
		}
		RegisterRawInputDevices(devices, 2, sizeof(devices[0]));
		context->rawInputRegistered = false;
	}
	return ERROR_SUCCESS;
}

// 输入只认真货。PostMessage 直接投的鼠标消息根本不会产生 WM_INPUT，过不了
// hardwareConfirm 这一关。
//
// 鼠标不能看 hDevice：RAWINPUTHEADER 文档写明精密触控板（precision touchpad）
// 送来的输入 hDevice 恒为空。以前拿「hDevice 非空」当非注入判据，结果笔记本
// 用触控板点确认面板上的「退出程序」永远没反应 —— 真实点击被当成模拟输入吞了。
// 确认面板激活时，普通桌面上的线程调 SendInput 会直接失败（实测 ERROR_ACCESS_DENIED），
// 注入输入进不到这块私有桌面；PostMessage 又造不出 WM_INPUT，所以鼠标只看
// 「确有 WM_INPUT 鼠标按键事件」就够了。键盘的内置/外接键盘都给得到设备句柄，
// 保留原判据。
bool IsHardwareInput(const RAWINPUT& raw)
{
	if (raw.header.dwType == RIM_TYPEMOUSE) return true;
	return raw.header.hDevice != nullptr;
}

void HandleExitConfirmKeyboard(HWND window, ExitConfirmContext* context, const RAWINPUT& raw)
{
	const RAWKEYBOARD& keyboard = raw.data.keyboard;
	if (!context || (keyboard.Flags & RI_KEY_BREAK) != 0) return;
	// 只剩两个键有意义：回车确认，Esc 取消。走 RawInput 是为了不受焦点影响 ——
	// 弹窗刚出来时焦点还没落稳，靠 WM_KEYDOWN 会漏掉第一下。
	if (keyboard.VKey == VK_RETURN) {
		if (!IsHardwareInput(raw)) return;
		context->hardwareConfirm = true;
		PostMessageW(window, WM_COMMAND, MAKEWPARAM(IDC_EXIT_CONFIRM_OK, BN_CLICKED), 0);
		return;
	}
	// 取消不设门槛：模拟出来的 Esc 最多少退一次，不值得为它挡掉真键盘。
	if (keyboard.VKey == VK_ESCAPE)
		PostMessageW(window, WM_COMMAND, MAKEWPARAM(IDC_EXIT_CONFIRM_CANCEL, BN_CLICKED), 0);
}

void HandleExitConfirmMouse(HWND window, ExitConfirmContext* context, const RAWINPUT& raw)
{
	if (!context) return;
	if ((raw.data.mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN) == 0) return;
	if (!IsHardwareInput(raw)) return;
	POINT cursor{};
	if (!GetCursorPos(&cursor)) return;
	// 「取消」自己有按钮窗口，点在它身上不算确认。
	HWND cancel = GetDlgItem(window, IDC_EXIT_CONFIRM_CANCEL);
	RECT cancelRect{};
	if (cancel && GetWindowRect(cancel, &cancelRect) && PtInRect(&cancelRect, cursor)) return;
	// 窗口是铺满整屏的 WS_POPUP，客户区原点和屏幕原点重合，所以光标位置
	// 除以缩放比就是面板用的逻辑坐标。
	const float scale = context->scale > 0.0f ? context->scale : 1.0f;
	const float logicalX = static_cast<float>(cursor.x) / scale;
	const float logicalY = static_cast<float>(cursor.y) / scale;
	if (logicalX < context->panelX || logicalX > context->panelX + kExitPanelWidth) return;
	if (logicalY < context->panelY || logicalY > context->panelY + kExitPanelHeight) return;
	context->hardwareConfirm = true;
	PostMessageW(window, WM_COMMAND, MAKEWPARAM(IDC_EXIT_CONFIRM_OK, BN_CLICKED), 0);
}

void PaintExitConfirm(HWND window, ExitConfirmContext* context)
{
	PAINTSTRUCT ps{};
	HDC dc = BeginPaint(window, &ps);
	RECT client{};
	GetClientRect(window, &client);
	const int pixelWidth = client.right;
	const int pixelHeight = client.bottom;
	// 面板按 96 DPI 的逻辑坐标画，绘制前统一缩放 —— 和主窗口一个路数。
	// 后备缓冲和脏矩形仍然是物理像素，只有绘制坐标系是逻辑的。
	const float scale = context->scale > 0.0f ? context->scale : 1.0f;
	const float width = static_cast<float>(pixelWidth) / scale;
	const float height = static_cast<float>(pixelHeight) / scale;
	ExitBackBuffer& back = context->backBuffer;
	if (!back.surface || back.width != pixelWidth || back.height != pixelHeight) {
		if (!back.Create(pixelWidth, pixelHeight)) {
			// 拿不到后备缓冲就退回直接画。会有中间态，但总比不画强。
			Graphics fallback(dc);
			fallback.Clear(Color(255, 18, 18, 18));
			EndPaint(window, &ps);
			return;
		}
	}
	// 只渲染脏矩形，别每秒把 1920x1080 整屏重画一遍。
	Graphics graphics(back.surface.get());
	if (scale != 1.0f) graphics.ScaleTransform(scale, scale);
	// rcPaint 是物理坐标，先折算回逻辑坐标再设裁剪，否则高 DPI 下只画左上角一块。
	graphics.SetClip(RectF(static_cast<REAL>(ps.rcPaint.left) / scale, static_cast<REAL>(ps.rcPaint.top) / scale,
		static_cast<REAL>(ps.rcPaint.right - ps.rcPaint.left) / scale,
		static_cast<REAL>(ps.rcPaint.bottom - ps.rcPaint.top) / scale));
	// 抗锯齿只影响边缘质量，不改任何几何或配色：圆角不再有台阶，小字不再发虚。
	graphics.SetSmoothingMode(SmoothingModeAntiAlias);
	graphics.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
	const bool d = context->darkMode;

	// 底色和暗化层原来是 RGB(25,32,29) / RGB(12,22,19)（浅色是 RGB(22,42,35)），
	// 三个都带绿 —— 叠在蓝调壁纸上就成了「墨绿一片」，看不出是桌面模糊。
	// 换成中性深灰，壁纸自己的颜色才能透出来。
	graphics.Clear(Color(255, 18, 18, 18));
	if (context->blurredWallpaper && context->blurredWallpaper->GetLastStatus() == Ok)
		graphics.DrawImage(context->blurredWallpaper.get(), 0.0f, 0.0f, width, height);
	SolidBrush dimmer(Color(d ? 172 : 136, 10, 10, 10));
	graphics.FillRectangle(&dimmer, 0.0f, 0.0f, width, height);

	const float panelX = static_cast<float>(context->panelX);
	const float panelY = static_cast<float>(context->panelY);
	const RectF panel(panelX, panelY,
		static_cast<float>(kExitPanelWidth), static_cast<float>(kExitPanelHeight));
	FillRound(graphics, panel, kExitPanelRadius, C(d, 255, 255, 255, 38, 45, 42));

	Text(graphics, L"退出 Dzjs Trainer？", panelX + kExitPadX, panelY + kExitTitleY,
		static_cast<float>(kExitContentWidth), 30, 19, FontStyleBold,
		C(d, 30, 36, 33, 225, 233, 229));
	Text(graphics, L"退出后 Dzjs Trainer 停止拦截，教室软件可以重新接管这台电脑。",
		panelX + kExitPadX, panelY + kExitSubtitleY,
		static_cast<float>(kExitContentWidth), 22, 11, FontStyleRegular,
		C(d, 81, 91, 86, 171, 183, 177));
	Text(graphics, L"点一下面板任意处即退出，Esc 取消；只认真实鼠标，模拟输入无效。",
		panelX + kExitPadX, panelY + kExitHintY,
		static_cast<float>(kExitContentWidth), 22, 11, FontStyleRegular,
		C(d, 91, 70, 20, 232, 211, 162), StringAlignmentCenter);

	// 内存里已经画完整了，这里一次性搬上屏 —— 窗口只收到这一次写操作，
	// 不会出现「只画了底色」或「壁纸还没盖上面板」的中间帧。
	BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top,
		ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
		back.dc, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);

	EndPaint(window, &ps);
}

LRESULT CALLBACK ExitConfirmProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	ExitConfirmContext* context = reinterpret_cast<ExitConfirmContext*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (message == WM_NCCREATE) {
		const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
		context = static_cast<ExitConfirmContext*>(create->lpCreateParams);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(context));
		context->window = window;
		JiYuWindowCapture::ApplyCapturePolicy(window);
	}
	if (!context) return DefWindowProcW(window, message, wParam, lParam);
	switch (message) {
	case WM_CREATE: {
		context->scale = AuxScale(window);
		{
			// 面板在逻辑坐标里居中：窗口铺满整块屏，除以缩放比就是逻辑客户区。
			RECT client{};
			GetClientRect(window, &client);
			const float logicalWidth = static_cast<float>(client.right) / context->scale;
			const float logicalHeight = static_cast<float>(client.bottom) / context->scale;
			context->panelX = static_cast<int>(lround((logicalWidth - kExitPanelWidth) / 2.0));
			context->panelY = static_cast<int>(lround((logicalHeight - kExitPanelHeight) / 2.0));
		}
		context->font = CreateFontW(AuxPx(window, 16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
		// owner-draw 按钮擦底用，和面板同色，四角才不会露出系统灰。
		context->surfaceBrush = CreateSolidBrush(ExitPanelColor(context->darkMode));
		const int buttonY = context->panelY + kExitButtonY;
		const int cancelX = context->panelX + kExitPadX + kExitContentWidth - kExitButtonWidth;
		const int okX = cancelX - kExitButtonGap - kExitButtonWidth;
		HWND okButton = CreateWindowExW(0, L"BUTTON", L"退出程序",
			WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
			AuxPx(window, okX), AuxPx(window, buttonY),
			AuxPx(window, kExitButtonWidth), AuxPx(window, kExitButtonHeight), window,
			reinterpret_cast<HMENU>(IDC_EXIT_CONFIRM_OK), GetModuleHandleW(nullptr), nullptr);
		HWND cancelButton = CreateWindowExW(0, L"BUTTON", L"取消",
			WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
			AuxPx(window, cancelX), AuxPx(window, buttonY),
			AuxPx(window, kExitButtonWidth), AuxPx(window, kExitButtonHeight), window,
			reinterpret_cast<HMENU>(IDC_EXIT_CONFIRM_CANCEL), GetModuleHandleW(nullptr), nullptr);
		EnableNativeButtonHover(okButton);
		EnableNativeButtonHover(cancelButton);
		if (context->font) {
			SendMessageW(okButton, WM_SETFONT, reinterpret_cast<WPARAM>(context->font), TRUE);
			SendMessageW(cancelButton, WM_SETFONT, reinterpret_cast<WPARAM>(context->font), TRUE);
		}
		SetFocus(okButton);
		return 0;
	}
	case WM_LBUTTONDOWN: {
		// 真点击已经在 WM_INPUT 里判过设备句柄，这条消息谁都能 Post，不当真。
		// 只有 RawInput 没注册上的机器（极少数）才退回这里点哪算哪。
		if (context->rawInputRegistered) return 0;
		const int x = GET_X_LPARAM(lParam);
		const int y = GET_Y_LPARAM(lParam);
		const float scale = context->scale > 0.0f ? context->scale : 1.0f;
		const float logicalX = static_cast<float>(x) / scale;
		const float logicalY = static_cast<float>(y) / scale;
		if (logicalX >= context->panelX && logicalX <= context->panelX + kExitPanelWidth &&
			logicalY >= context->panelY && logicalY <= context->panelY + kExitPanelHeight) {
			SendMessageW(window, WM_COMMAND, MAKEWPARAM(IDC_EXIT_CONFIRM_OK, BN_CLICKED), 0);
		}
		return 0;
	}
	case WM_PAINT:
		PaintExitConfirm(window, context);
		return 0;
	case WM_ERASEBKGND:
		return 1;
	case WM_NCHITTEST:
		return HTCLIENT;
	case WM_WINDOWPOSCHANGING: {
		// The confirmation desktop is a fixed full-screen surface.  Ignore any
		// move or resize request so the verification panel cannot be displaced.
		auto* position = reinterpret_cast<WINDOWPOS*>(lParam);
		if (position) {
			position->x = 0;
			position->y = 0;
			position->cx = GetSystemMetrics(SM_CXSCREEN);
			position->cy = GetSystemMetrics(SM_CYSCREEN);
			position->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
		}
		return 0;
	}
	case WM_INPUT: {
		// 鼠标注册成 INPUTSINK 之后这条消息是高频的（每次移动都来一次），
		// 用栈上的 RAWINPUT 接，别每次 new 一块 buffer。
		RAWINPUT raw{};
		UINT size = static_cast<UINT>(sizeof(raw));
		const UINT copied = GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &raw, &size,
			sizeof(RAWINPUTHEADER));
		if (copied != static_cast<UINT>(-1) && copied == size) {
			if (raw.header.dwType == RIM_TYPEKEYBOARD)
				HandleExitConfirmKeyboard(window, context, raw);
			else if (raw.header.dwType == RIM_TYPEMOUSE)
				HandleExitConfirmMouse(window, context, raw);
		}
		return 0;
	}
	case WM_COMMAND:
		if (LOWORD(wParam) == IDC_EXIT_CONFIRM_OK) {
			// 按钮的 BN_CLICKED 分不出来源，所以门槛放在这里：没有真实输入打过招呼，
			// 就算把 WM_COMMAND 直接投进来也不退。RawInput 没注册上的机器退回旧行为。
			if (context->rawInputRegistered && !context->hardwareConfirm) return 0;
			if (context->accepted) return 0;
			context->accepted = true;
			DestroyWindow(window);
			return 0;
		}
		if (LOWORD(wParam) == IDC_EXIT_CONFIRM_CANCEL) {
			DestroyWindow(window);
			return 0;
		}
		break;
	case WM_CLOSE:
		DestroyWindow(window);
		return 0;
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	case WM_CTLCOLORBTN: {
		// BTN 也要接管：owner-draw 按钮在 WM_DRAWITEM 之前会先用这个画刷擦一遍底，
		// 不接管就是系统灰 RGB(240,240,240)，深色面板上一眼就看见。
		HDC dc = reinterpret_cast<HDC>(wParam);
		SetTextColor(dc, context->darkMode ? RGB(222, 230, 226) : RGB(35, 42, 39));
		SetBkColor(dc, ExitPanelColor(context->darkMode));
		return reinterpret_cast<LRESULT>(context->surfaceBrush);
	}
	case WM_DRAWITEM: {
		const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
		if (item && (item->CtlID == IDC_EXIT_CONFIRM_OK || item->CtlID == IDC_EXIT_CONFIRM_CANCEL)) {
			// 补上悬停状态（见 WM_CREATE 里的 EnableNativeButtonHover）。
			// surface 传面板色：按钮四角露出来的就是面板，白边才不会出现。
			DrawNativeButton(item, context->font, context->darkMode, ExitPanelColor(context->darkMode),
				NativeButtonHoverMap()[item->hwndItem]);
			return TRUE;
		}
		break;
	}
	case WM_NCDESTROY:
		if (context->surfaceBrush) {
			DeleteObject(context->surfaceBrush);
			context->surfaceBrush = nullptr;
		}
		if (context->font) {
			DeleteObject(context->font);
			context->font = nullptr;
		}
		context->backBuffer.Destroy();
		context->window = nullptr;
		break;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

bool ConfirmExit(HWND owner, bool darkMode)
{
	static bool registered = false;
	if (!registered) {
		WNDCLASSEXW cls{};
		cls.cbSize = sizeof(cls);
		cls.lpfnWndProc = ExitConfirmProc;
		cls.hInstance = GetModuleHandleW(nullptr);
		cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		cls.lpszClassName = kExitConfirmClass;
		if (!RegisterClassExW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
			if (currentLogger) currentLogger->LogWarn(L"Exit confirm: RegisterClassEx failed err=%lu", GetLastError());
			return false;
		}
		registered = true;
	}
	ExitConfirmContext context;
	context.owner = owner;
	context.darkMode = darkMode;
	wchar_t wallpaperPath[MAX_PATH] = {};
	if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, _countof(wallpaperPath), wallpaperPath, 0))
		context.wallpaperPath = wallpaperPath;
	context.readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!context.readyEvent) {
		if (currentLogger) currentLogger->LogWarn(L"Exit confirm: CreateEvent failed err=%lu", GetLastError());
		return false;
	}
	wchar_t desktopName[96] = {};
	swprintf_s(desktopName, L"DzjsTrainerPassword_%lu_%lu",
		static_cast<unsigned long>(GetCurrentProcessId()),
		static_cast<unsigned long>(GetTickCount()));
	context.desktop = CreateDesktopW(desktopName, nullptr, nullptr, 0,
		DESKTOP_CREATEWINDOW | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_SWITCHDESKTOP,
		nullptr);
	if (!context.desktop) {
		if (currentLogger) currentLogger->LogWarn(L"Exit confirm: CreateDesktop failed err=%lu", GetLastError());
		CloseHandle(context.readyEvent);
		context.readyEvent = nullptr;
		return false;
	}
	HDESK previousDesktop = OpenInputDesktop(0, FALSE,
		DESKTOP_SWITCHDESKTOP | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
	if (!previousDesktop) {
		if (currentLogger) currentLogger->LogWarn(L"Exit confirm: OpenInputDesktop failed err=%lu", GetLastError());
		CloseDesktop(context.desktop);
		CloseHandle(context.readyEvent);
		context.desktop = nullptr;
		context.readyEvent = nullptr;
		return false;
	}
	if (owner && IsWindowEnabled(owner)) EnableWindow(owner, FALSE);
	HANDLE thread = CreateThread(nullptr, 0, ExitConfirmDesktopThreadProc, &context, 0, nullptr);
	if (!thread) {
		if (currentLogger) currentLogger->LogWarn(L"Exit confirm: CreateThread failed err=%lu", GetLastError());
		if (owner && IsWindow(owner)) EnableWindow(owner, TRUE);
		CloseDesktop(context.desktop);
		CloseHandle(previousDesktop);
		CloseHandle(context.readyEvent);
		return false;
	}
	WaitForSingleObject(context.readyEvent, INFINITE);
	bool switched = false;
	if (context.desktopFailure == ERROR_SUCCESS && context.window)
		switched = SwitchDesktop(context.desktop) != FALSE;
	if (currentLogger) {
		if (switched) currentLogger->LogInfo(L"Exit confirm: desktop switched");
		else if (context.desktopFailure != ERROR_SUCCESS || !context.window)
			currentLogger->LogWarn(L"Exit confirm: panel setup failed err=%lu", context.desktopFailure);
		else
			currentLogger->LogWarn(L"Exit confirm: SwitchDesktop failed err=%lu", GetLastError());
	}
	if (switched) {
		SetForegroundWindow(context.window);
		WaitForSingleObject(thread, INFINITE);
	}
	else {
		if (context.window) PostMessageW(context.window, WM_CLOSE, 0, 0);
		WaitForSingleObject(thread, INFINITE);
	}
	CloseHandle(thread);
	bool restored = !switched;
	if (switched) {
		// Switching back can briefly fail while win32k finishes the last window
		// transition. Never close the private desktop until restoration succeeds.
		for (int attempt = 0; attempt < 20 && !restored; ++attempt) {
			restored = SwitchDesktop(previousDesktop) != FALSE;
			if (!restored) Sleep(50);
		}
		if (!restored && currentLogger)
			currentLogger->LogWarn(L"Exit confirm: restore desktop failed err=%lu", GetLastError());
	}
	if (owner && IsWindow(owner)) {
		EnableWindow(owner, TRUE);
		if (restored) SetForegroundWindow(owner);
	}
	if (restored) CloseDesktop(context.desktop);
	CloseHandle(previousDesktop);
	CloseHandle(context.readyEvent);
	return context.accepted;
}

std::wstring JoinSamplePath(const std::wstring& directory, const std::wstring& name)
{
	if (directory.empty()) return name;
	if (directory.back() == L'\\' || directory.back() == L'/') return directory + name;
	return directory + L"\\" + name;
}

constexpr wchar_t kLogSavePickerClass[] = L"DzjsTrainerLogSavePicker";
constexpr int IDC_LOG_SAVE_PATH = 62001;
constexpr int IDC_LOG_SAVE_GO = 62002;
constexpr int IDC_LOG_SAVE_UP = 62003;
constexpr int IDC_LOG_SAVE_LIST = 62004;
constexpr int IDC_LOG_SAVE_STATUS = 62005;
constexpr int IDC_LOG_SAVE_NAME = 62006;
constexpr int IDC_LOG_SAVE_REFRESH = 62007;
constexpr int IDC_LOG_SAVE_OK = 62008;
constexpr int IDC_LOG_SAVE_CANCEL = 62009;
constexpr int IDC_LOG_SAVE_LABEL = 62010;

struct LogSavePickerEntry {
	std::wstring name;
	std::wstring path;
	bool directory = false;
};

struct LogSavePickerContext {
	HWND owner = nullptr;
	HWND window = nullptr;
	HWND pathEdit = nullptr;
	HWND nameEdit = nullptr;
	HWND list = nullptr;
	HWND status = nullptr;
	HFONT font = nullptr;
	std::wstring currentDirectory;
	std::wstring initialName = L"DzjsTrainer-log.txt";
	std::vector<LogSavePickerEntry> entries;
	std::wstring selectedPath;
	bool accepted = false;
};

void SetLogSavePickerStatus(LogSavePickerContext* context, LPCWSTR text)
{
	if (context && context->status) SetWindowTextW(context->status, text ? text : L"");
}

void PopulateLogSavePickerList(LogSavePickerContext* context)
{
	if (!context || !context->list) return;
	ListView_DeleteAllItems(context->list);
	for (size_t index = 0; index < context->entries.size(); ++index) {
		const auto& entry = context->entries[index];
		LVITEMW item = {};
		item.mask = LVIF_TEXT | LVIF_PARAM;
		item.iItem = static_cast<int>(index);
		item.pszText = const_cast<LPWSTR>(entry.name.c_str());
		item.lParam = static_cast<LPARAM>(index);
		const int row = ListView_InsertItem(context->list, &item);
		ListView_SetItemText(context->list, row, 1,
			const_cast<LPWSTR>(entry.directory ? L"文件夹" : L"文件"));
	}
}

bool NavigateLogSavePicker(LogSavePickerContext* context, const std::wstring& requestedPath)
{
	if (!context) return false;
	context->entries.clear();

	if (requestedPath.empty()) {
		wchar_t drives[512] = {};
		const DWORD length = GetLogicalDriveStringsW(_countof(drives), drives);
		if (length == 0 || length >= _countof(drives)) {
			SetLogSavePickerStatus(context, L"无法枚举本机磁盘");
			return false;
		}
		for (const wchar_t* drive = drives; *drive; drive += wcslen(drive) + 1)
			context->entries.push_back({ drive, drive, true });
		context->currentDirectory.clear();
		SetWindowTextW(context->pathEdit, L"此电脑");
		SetLogSavePickerStatus(context, L"选择保存位置");
		PopulateLogSavePickerList(context);
		return true;
	}

	wchar_t fullPath[32768] = {};
	const DWORD fullLength = GetFullPathNameW(
		requestedPath.c_str(), _countof(fullPath), fullPath, nullptr);
	if (fullLength == 0 || fullLength >= _countof(fullPath)) {
		SetLogSavePickerStatus(context, L"路径无效或过长");
		return false;
	}
	const DWORD attributes = GetFileAttributesW(fullPath);
	if (attributes == INVALID_FILE_ATTRIBUTES) {
		SetLogSavePickerStatus(context, L"路径不存在或当前无法访问");
		return false;
	}
	if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
		const wchar_t* slash = wcsrchr(fullPath, L'\\');
		if (!slash) {
			SetLogSavePickerStatus(context, L"请输入文件夹路径");
			return false;
		}
		SetWindowTextW(context->nameEdit, slash + 1);
		return NavigateLogSavePicker(context,
			std::wstring(fullPath, static_cast<size_t>(slash - fullPath)));
	}

	std::wstring directory(fullPath);
	while (directory.size() > 3 && (directory.back() == L'\\' || directory.back() == L'/'))
		directory.pop_back();
	WIN32_FIND_DATAW data = {};
	HANDLE find = FindFirstFileW(JoinSamplePath(directory, L"*").c_str(), &data);
	if (find == INVALID_HANDLE_VALUE) {
		SetLogSavePickerStatus(context, L"无法读取该目录");
		return false;
	}
	do {
		if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0)
			continue;
		const bool isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		context->entries.push_back({ data.cFileName, JoinSamplePath(directory, data.cFileName), isDirectory });
	} while (FindNextFileW(find, &data));
	FindClose(find);
	std::sort(context->entries.begin(), context->entries.end(),
		[](const LogSavePickerEntry& left, const LogSavePickerEntry& right) {
			if (left.directory != right.directory) return left.directory > right.directory;
			return CompareStringOrdinal(left.name.c_str(), -1, right.name.c_str(), -1, TRUE) == CSTR_LESS_THAN;
		});
	context->currentDirectory = directory;
	SetWindowTextW(context->pathEdit, directory.c_str());
	SetLogSavePickerStatus(context, L"选择文件名后点击保存");
	PopulateLogSavePickerList(context);
	return true;
}

void AcceptLogSavePicker(LogSavePickerContext* context)
{
	if (!context) return;
	wchar_t name[32768] = {};
	GetWindowTextW(context->nameEdit, name, _countof(name));
	std::wstring fileName(name);
	while (!fileName.empty() && iswspace(fileName.front())) fileName.erase(fileName.begin());
	while (!fileName.empty() && iswspace(fileName.back())) fileName.pop_back();
	if (fileName.empty()) {
		SetLogSavePickerStatus(context, L"请输入文件名");
		SetFocus(context->nameEdit);
		return;
	}
	if (context->currentDirectory.empty()) {
		SetLogSavePickerStatus(context, L"请先进入一个保存文件夹");
		return;
	}
	if (fileName.find_first_of(L"<>:\"/\\|?*") != std::wstring::npos) {
		SetLogSavePickerStatus(context, L"文件名包含无效字符");
		return;
	}
	if (fileName.find_last_of(L'.') == std::wstring::npos)
		fileName += L".txt";
	const std::wstring target = JoinSamplePath(context->currentDirectory, fileName);
	if (target.size() >= 32768) {
		SetLogSavePickerStatus(context, L"目标路径过长");
		return;
	}
	const DWORD targetAttributes = GetFileAttributesW(target.c_str());
	if (targetAttributes != INVALID_FILE_ATTRIBUTES) {
		if ((targetAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
			SetLogSavePickerStatus(context, L"目标名称是文件夹，请重新输入文件名");
			return;
		}
		if (MessageBoxW(context->window, L"文件已存在，是否覆盖？", L"导出日志",
			MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) != IDYES)
			return;
	}
	context->selectedPath = target;
	context->accepted = true;
	DestroyWindow(context->window);
}

LRESULT CALLBACK LogSavePickerProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	auto* context = reinterpret_cast<LogSavePickerContext*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (message == WM_NCCREATE) {
		context = reinterpret_cast<LogSavePickerContext*>(
			reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(context));
		if (context) context->window = window;
		JiYuWindowCapture::ApplyCapturePolicy(window);
	}
	if (!context) return DefWindowProcW(window, message, wParam, lParam);
	switch (message) {
	case WM_CREATE: {
		context->font = CreateFontW(-AuxPx(window, 15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
			DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
			DEFAULT_PITCH, L"Microsoft YaHei UI");
		context->pathEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
			WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 0, 0,
			window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_PATH), nullptr, nullptr);
		CreateWindowExW(0, L"BUTTON", L"转到", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
			0, 0, 0, 0, window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_GO), nullptr, nullptr);
		CreateWindowExW(0, L"BUTTON", L"上一级", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
			0, 0, 0, 0, window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_UP), nullptr, nullptr);
		context->list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
			WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS,
			0, 0, 0, 0, window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_LIST), nullptr, nullptr);
		context->status = CreateWindowExW(0, L"STATIC", L"",
			WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 0, 0,
			window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_STATUS), nullptr, nullptr);
		CreateWindowExW(0, L"STATIC", L"文件名:", WS_CHILD | WS_VISIBLE | SS_LEFT,
			0, 0, 0, 0, window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_LABEL), nullptr, nullptr);
		context->nameEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", context->initialName.c_str(),
			WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 0, 0,
			window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_NAME), nullptr, nullptr);
		CreateWindowExW(0, L"BUTTON", L"刷新", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
			0, 0, 0, 0, window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_REFRESH), nullptr, nullptr);
		CreateWindowExW(0, L"BUTTON", L"保存", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
			0, 0, 0, 0, window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_OK), nullptr, nullptr);
		CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
			0, 0, 0, 0, window, reinterpret_cast<HMENU>(IDC_LOG_SAVE_CANCEL), nullptr, nullptr);
		EnumChildWindows(window, [](HWND child, LPARAM font) -> BOOL {
			SendMessageW(child, WM_SETFONT, static_cast<WPARAM>(font), TRUE);
			return TRUE;
		}, reinterpret_cast<LPARAM>(context->font));
		ListView_SetExtendedListViewStyle(context->list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
		LVCOLUMNW column = {};
		column.mask = LVCF_TEXT | LVCF_WIDTH;
		column.cx = AuxPx(window, 520); column.pszText = const_cast<LPWSTR>(L"名称");
		ListView_InsertColumn(context->list, 0, &column);
		column.cx = AuxPx(window, 120); column.pszText = const_cast<LPWSTR>(L"类型");
		ListView_InsertColumn(context->list, 1, &column);
		// 导出的日志也默认落在 logs 目录，和按天写的运行日志放在一起。
		std::wstring startDir;
		const wchar_t* todayLog = currentApp ? currentApp->GetPartFullPath(PART_LOG) : nullptr;
		if (todayLog && *todayLog) {
			startDir = todayLog;
			const size_t separator = startDir.find_last_of(L"\\/");
			if (separator != std::wstring::npos) startDir.resize(separator);
			if (GetFileAttributesW(startDir.c_str()) == INVALID_FILE_ATTRIBUTES) startDir.clear();
		}
		if (startDir.empty()) {
			wchar_t modulePath[32768] = {};
			GetModuleFileNameW(nullptr, modulePath, _countof(modulePath));
			wchar_t* slash = wcsrchr(modulePath, L'\\');
			if (slash) *slash = L'\0';
			startDir = slash ? modulePath : L"";
		}
		NavigateLogSavePicker(context, startDir);
		SetFocus(context->nameEdit);
		SendMessageW(context->nameEdit, EM_SETSEL, 0, -1);
		return 0;
	}
	case WM_SIZE: {
		const int width = LOWORD(lParam);
		const int height = HIWORD(lParam);
		MoveWindow(context->pathEdit, AuxPx(window, 16), AuxPx(window, 16),
			(std::max)(AuxPx(window, 160), width - AuxPx(window, 190)), AuxPx(window, 30), TRUE);
		MoveWindow(GetDlgItem(window, IDC_LOG_SAVE_GO), width - AuxPx(window, 164), AuxPx(window, 16),
			AuxPx(window, 68), AuxPx(window, 30), TRUE);
		MoveWindow(GetDlgItem(window, IDC_LOG_SAVE_UP), width - AuxPx(window, 88), AuxPx(window, 16),
			AuxPx(window, 72), AuxPx(window, 30), TRUE);
		MoveWindow(context->list, AuxPx(window, 16), AuxPx(window, 58), width - AuxPx(window, 32),
			(std::max)(AuxPx(window, 120), height - AuxPx(window, 180)), TRUE);
		MoveWindow(context->status, AuxPx(window, 18), height - AuxPx(window, 150),
			width - AuxPx(window, 36), AuxPx(window, 24), TRUE);
		MoveWindow(GetDlgItem(window, IDC_LOG_SAVE_LABEL), AuxPx(window, 18), height - AuxPx(window, 112),
			AuxPx(window, 48), AuxPx(window, 30), TRUE);
		MoveWindow(GetDlgItem(window, IDC_LOG_SAVE_NAME), AuxPx(window, 72), height - AuxPx(window, 112),
			(std::max)(AuxPx(window, 180), width - AuxPx(window, 440)), AuxPx(window, 30), TRUE);
		MoveWindow(GetDlgItem(window, IDC_LOG_SAVE_REFRESH), width - AuxPx(window, 350), height - AuxPx(window, 112),
			AuxPx(window, 78), AuxPx(window, 30), TRUE);
		MoveWindow(GetDlgItem(window, IDC_LOG_SAVE_OK), width - AuxPx(window, 256), height - AuxPx(window, 112),
			AuxPx(window, 88), AuxPx(window, 30), TRUE);
		MoveWindow(GetDlgItem(window, IDC_LOG_SAVE_CANCEL), width - AuxPx(window, 158), height - AuxPx(window, 112),
			AuxPx(window, 88), AuxPx(window, 30), TRUE);
		return 0;
	}
	case WM_DPICHANGED: {
		// 同「录入版本样本」：换屏只换字号和列宽，几何交给 DefWindowProc。
		HFONT replacement = CreateFontW(-AuxPx(window, 15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
			DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
			DEFAULT_PITCH, L"Microsoft YaHei UI");
		if (replacement) {
			if (context->font) DeleteObject(context->font);
			context->font = replacement;
			ApplyAuxFont(window, context->font);
		}
		ListView_SetColumnWidth(context->list, 0, AuxPx(window, 520));
		ListView_SetColumnWidth(context->list, 1, AuxPx(window, 120));
		break;
	}
	case WM_COMMAND:
		switch (LOWORD(wParam)) {
		case IDC_LOG_SAVE_GO: {
			wchar_t path[32768] = {};
			GetWindowTextW(context->pathEdit, path, _countof(path));
			NavigateLogSavePicker(context, wcscmp(path, L"此电脑") == 0 ? L"" : path);
			return 0;
		}
		case IDC_LOG_SAVE_UP: {
			if (context->currentDirectory.empty()) NavigateLogSavePicker(context, L"");
			else if (context->currentDirectory.size() <= 3 && context->currentDirectory[1] == L':')
				NavigateLogSavePicker(context, L"");
			else {
				const size_t slash = context->currentDirectory.find_last_of(L"\\/");
				NavigateLogSavePicker(context, slash == std::wstring::npos ? L"" :
					context->currentDirectory.substr(0, slash == 2 ? 3 : slash));
			}
			return 0;
		}
		case IDC_LOG_SAVE_REFRESH: NavigateLogSavePicker(context, context->currentDirectory); return 0;
		case IDC_LOG_SAVE_OK:
		case IDOK:
			AcceptLogSavePicker(context);
			return 0;
		case IDC_LOG_SAVE_CANCEL:
		case IDCANCEL:
			DestroyWindow(window);
			return 0;
		}
		break;
	case WM_NOTIFY:
		if (reinterpret_cast<NMHDR*>(lParam)->idFrom == IDC_LOG_SAVE_LIST &&
			reinterpret_cast<NMHDR*>(lParam)->code == NM_DBLCLK) {
			const int index = reinterpret_cast<const NMITEMACTIVATE*>(lParam)->iItem;
			if (index >= 0 && index < static_cast<int>(context->entries.size())) {
				const auto& entry = context->entries[static_cast<size_t>(index)];
				if (entry.directory) NavigateLogSavePicker(context, entry.path);
				else SetWindowTextW(context->nameEdit, entry.name.c_str());
			}
			return 0;
		}
		break;
	case WM_CLOSE: DestroyWindow(window); return 0;
	case WM_DESTROY:
		if (context->font) {
			DeleteObject(context->font);
			context->font = nullptr;
		}
		return 0;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

bool ChooseLogSavePath(HWND owner, std::wstring* path)
{
	if (!path) return false;
	static bool registered = false;
	if (!registered) {
		WNDCLASSEXW windowClass = {};
		windowClass.cbSize = sizeof(windowClass);
		windowClass.lpfnWndProc = LogSavePickerProc;
		windowClass.hInstance = JTAppGetInstanceDirect();
		windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		windowClass.hIcon = LoadIconW(windowClass.hInstance, MAKEINTRESOURCEW(IDI_APP));
		windowClass.hIconSm = windowClass.hIcon;
		windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
		windowClass.lpszClassName = kLogSavePickerClass;
		if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
		registered = true;
	}
	LogSavePickerContext context;
	context.owner = owner;
	context.initialName = *path;
	RECT workArea = AuxWorkArea(owner);
	RECT ownerRect = workArea;
	if (owner) GetWindowRect(owner, &ownerRect);
	const int width = AuxPx(owner, 760);
	const int height = AuxPx(owner, 540);
	const int x = (std::max)(workArea.left,
		(std::min)(workArea.right - width, ownerRect.left + (ownerRect.right - ownerRect.left - width) / 2));
	const int y = (std::max)(workArea.top,
		(std::min)(workArea.bottom - height, ownerRect.top + (ownerRect.bottom - ownerRect.top - height) / 2));
	// 主窗口是置顶的（TopMost）。这个选择器如果不跟着置顶、也不挂 owner，
	// 创建出来必然被主窗口盖住 —— 用户点了「导出日志」却什么都看不到。
	// 既挂上 owner，又加 WS_EX_TOPMOST，保证它出现在主窗口之上。
	HWND window = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_APPWINDOW | WS_EX_TOPMOST,
		kLogSavePickerClass, L"导出日志", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_SIZEBOX,
		x, y, width, height, owner, nullptr, JTAppGetInstanceDirect(), &context);
	if (!window) return false;
	SetWindowPos(window, HWND_TOPMOST, x, y, width, height, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
	const BOOL ownerWasEnabled = owner && IsWindowEnabled(owner);
	if (ownerWasEnabled) EnableWindow(owner, FALSE);
	ShowWindow(window, SW_SHOW);
	UpdateWindow(window);
	SetForegroundWindow(window);
	MSG message = {};
	while (IsWindow(window) && GetMessageW(&message, nullptr, 0, 0) > 0) {
		if (!IsDialogMessageW(window, &message)) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}
	if (ownerWasEnabled && IsWindow(owner)) {
		EnableWindow(owner, TRUE);
		SetForegroundWindow(owner);
	}
	if (!context.accepted) return false;
	*path = std::move(context.selectedPath);
	return true;
}

// A compact, owner-drawn browser used by the session-only media controls.
// Keeping the file browser in-process avoids falling back to the system file dialog.
constexpr wchar_t kMediaPickerClass[] = L"DzjsTrainerMediaPicker";

struct MediaPickerEntry {
	std::wstring name;
	std::wstring path;
	bool directory = false;
};

struct MediaPickerContext {
	HWND owner = nullptr;
	HWND window = nullptr;
	HFONT font = nullptr;
	HFONT titleFont = nullptr;
	bool image = true;
	std::wstring currentDirectory;
	std::vector<MediaPickerEntry> entries;
	std::wstring selectedPath;
	int selectedIndex = -1;
	int scrollOffset = 0;
	bool accepted = false;
	RECT upRect{};
	RECT useRect{};
	RECT cancelRect{};
	RECT listRect{};
};

bool IsSupportedMediaName(const std::wstring& name, bool image)
{
	const size_t dot = name.find_last_of(L'.');
	if (dot == std::wstring::npos) return false;
	const wchar_t* extension = name.c_str() + dot;
	if (image)
		return _wcsicmp(extension, L".bmp") == 0 || _wcsicmp(extension, L".jpg") == 0 ||
			_wcsicmp(extension, L".jpeg") == 0 || _wcsicmp(extension, L".png") == 0;
	return _wcsicmp(extension, L".mp4") == 0 || _wcsicmp(extension, L".wmv") == 0 ||
		_wcsicmp(extension, L".avi") == 0 || _wcsicmp(extension, L".mov") == 0 ||
		_wcsicmp(extension, L".mkv") == 0;
}

// requestedPath 必须按值收：双击目录时调用方传进来的是 entries 元素的引用
// （MediaPickerAccept 里 entry.path），而本函数会替换 entries —— 按引用收的话
// 读到的是释放后的 string，多数时候变成空串，走成「回到此电脑」；之后列表
// 里只剩盘符，再双击同样中招，表现为「进不去任何文件夹」。
void MediaPickerNavigate(MediaPickerContext* context, std::wstring requestedPath)
{
	if (!context) return;
	// 先在新容器里排好，全部成功才替换。任何一步失败（路径不存在、没有权限）
	// 都退回原样，别把当前列表清空成「此位置没有可选文件」。
	std::vector<MediaPickerEntry> entries;
	std::wstring nextDirectory;
	if (requestedPath.empty()) {
		wchar_t drives[512] = {};
		const DWORD length = GetLogicalDriveStringsW(_countof(drives), drives);
		if (length != 0 && length < _countof(drives)) {
			for (const wchar_t* drive = drives; *drive; drive += wcslen(drive) + 1)
				entries.push_back({ drive, drive, true });
		}
	}
	else {
		wchar_t fullPath[32768] = {};
		const DWORD length = GetFullPathNameW(requestedPath.c_str(), _countof(fullPath), fullPath, nullptr);
		if (length == 0 || length >= _countof(fullPath)) return;
		const DWORD attributes = GetFileAttributesW(fullPath);
		if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) return;
		std::wstring directory(fullPath);
		while (directory.size() > 3 && (directory.back() == L'\\' || directory.back() == L'/')) directory.pop_back();
		WIN32_FIND_DATAW data{};
		HANDLE find = FindFirstFileW(JoinSamplePath(directory, L"*").c_str(), &data);
		if (find == INVALID_HANDLE_VALUE) return;
		do {
			if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
			const bool isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
			if (isDirectory || IsSupportedMediaName(data.cFileName, context->image))
				entries.push_back({ data.cFileName, JoinSamplePath(directory, data.cFileName), isDirectory });
		} while (FindNextFileW(find, &data));
		FindClose(find);
		std::sort(entries.begin(), entries.end(),
			[](const MediaPickerEntry& left, const MediaPickerEntry& right) {
				if (left.directory != right.directory) return left.directory > right.directory;
				return CompareStringOrdinal(left.name.c_str(), -1, right.name.c_str(), -1, TRUE) == CSTR_LESS_THAN;
			});
		nextDirectory = std::move(directory);
	}
	context->entries = std::move(entries);
	context->currentDirectory = std::move(nextDirectory);
	context->selectedIndex = -1;
	context->scrollOffset = 0;
	InvalidateRect(context->window, nullptr, FALSE);
}

void MediaPickerDrawButton(HDC dc, const RECT& rect, LPCWSTR text, bool primary, HFONT font)
{
	HBRUSH brush = CreateSolidBrush(primary ? RGB(0, 107, 95) : RGB(224, 235, 230));
	FillRect(dc, &rect, brush);
	DeleteObject(brush);
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, primary ? RGB(255, 255, 255) : RGB(0, 81, 72));
	HFONT previous = static_cast<HFONT>(SelectObject(dc, font));
	RECT content = rect;
	DrawTextW(dc, text, -1, &content, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
	SelectObject(dc, previous);
}

void MediaPickerPaint(MediaPickerContext* context, HDC dc)
{
	RECT client{};
	GetClientRect(context->window, &client);
	// 这个窗口整块是固定像素画的，没有逻辑坐标系可借。所有字面量都是 96 DPI
	// 下的数值，统一走 px() 换算 —— 换完仍然是物理像素，命中测试不用反算。
	const auto px = [window = context->window](int value) { return AuxPx(window, value); };
	HBRUSH background = CreateSolidBrush(RGB(245, 249, 247));
	FillRect(dc, &client, background);
	DeleteObject(background);

	RECT header{ 0, 0, client.right, px(72) };
	HBRUSH headerBrush = CreateSolidBrush(RGB(24, 50, 44));
	FillRect(dc, &header, headerBrush);
	DeleteObject(headerBrush);
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, RGB(255, 255, 255));
	HFONT oldTitle = static_cast<HFONT>(SelectObject(dc, context->titleFont));
	RECT title{ px(22), px(15), client.right - px(22), px(40) };
	DrawTextW(dc, context->image ? L"选择图片" : L"选择视频", -1, &title, DT_SINGLELINE | DT_VCENTER);
	SelectObject(dc, oldTitle);
	SetTextColor(dc, RGB(197, 222, 214));
	HFONT oldFont = static_cast<HFONT>(SelectObject(dc, context->font));
	RECT subtitle{ px(22), px(42), client.right - px(22), px(64) };
	DrawTextW(dc, context->image ? L"BMP / JPG / PNG" : L"MP4 / WMV / AVI / MOV / MKV", -1, &subtitle, DT_SINGLELINE | DT_VCENTER);

	RECT path{ px(22), px(90), client.right - px(122), px(122) };
	HBRUSH pathBrush = CreateSolidBrush(RGB(255, 255, 255));
	FillRect(dc, &path, pathBrush);
	DeleteObject(pathBrush);
	FrameRect(dc, &path, static_cast<HBRUSH>(GetStockObject(LTGRAY_BRUSH)));
	SetTextColor(dc, RGB(53, 67, 62));
	RECT pathText{ path.left + px(10), path.top, path.right - px(10), path.bottom };
	const wchar_t* location = context->currentDirectory.empty() ? L"此电脑" : context->currentDirectory.c_str();
	DrawTextW(dc, location, -1, &pathText, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
	context->upRect = { client.right - px(108), px(90), client.right - px(22), px(122) };
	MediaPickerDrawButton(dc, context->upRect, L"上一级", false, context->font);

	context->listRect = { px(22), px(140), client.right - px(22), client.bottom - px(76) };
	HBRUSH listBrush = CreateSolidBrush(RGB(255, 255, 255));
	FillRect(dc, &context->listRect, listBrush);
	DeleteObject(listBrush);
	FrameRect(dc, &context->listRect, static_cast<HBRUSH>(GetStockObject(LTGRAY_BRUSH)));
	const int rowHeight = px(32);
	const int visibleRows = (std::max)(1, static_cast<int>((context->listRect.bottom - context->listRect.top) / rowHeight));
	const int first = (std::min)(context->scrollOffset, (std::max)(0, static_cast<int>(context->entries.size()) - visibleRows));
	context->scrollOffset = first;
	for (int slot = 0; slot < visibleRows; ++slot) {
		const int index = first + slot;
		if (index >= static_cast<int>(context->entries.size())) break;
		RECT row{ context->listRect.left + px(1), context->listRect.top + slot * rowHeight + px(1),
			context->listRect.right - px(1), context->listRect.top + (slot + 1) * rowHeight };
		if (index == context->selectedIndex) {
			HBRUSH selectedBrush = CreateSolidBrush(RGB(216, 238, 231));
			FillRect(dc, &row, selectedBrush);
			DeleteObject(selectedBrush);
		}
		SetTextColor(dc, context->entries[index].directory ? RGB(0, 98, 84) : RGB(53, 67, 62));
		RECT name{ row.left + px(12), row.top, row.right - px(110), row.bottom };
		DrawTextW(dc, context->entries[index].name.c_str(), -1, &name, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
		SetTextColor(dc, RGB(112, 125, 120));
		RECT type{ row.right - px(96), row.top, row.right - px(12), row.bottom };
		DrawTextW(dc, context->entries[index].directory ? L"文件夹" : L"媒体文件", -1, &type, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
	}
	if (context->entries.empty()) {
		SetTextColor(dc, RGB(112, 125, 120));
		RECT empty = context->listRect;
		DrawTextW(dc, L"此位置没有可选文件", -1, &empty, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
	}

	context->cancelRect = { client.right - px(118), client.bottom - px(54), client.right - px(22), client.bottom - px(20) };
	context->useRect = { client.right - px(224), client.bottom - px(54), client.right - px(128), client.bottom - px(20) };
	MediaPickerDrawButton(dc, context->useRect, L"使用文件", true, context->font);
	MediaPickerDrawButton(dc, context->cancelRect, L"取消", false, context->font);
	SetTextColor(dc, RGB(86, 101, 95));
	RECT hint{ px(22), client.bottom - px(54), client.right - px(238), client.bottom - px(20) };
	DrawTextW(dc, L"双击文件夹进入，双击媒体文件选择", -1, &hint, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
	SelectObject(dc, oldFont);
}

void MediaPickerAccept(MediaPickerContext* context)
{
	if (!context || context->selectedIndex < 0 || context->selectedIndex >= static_cast<int>(context->entries.size())) return;
	// 拷一份再导航：Navigate 会置换 entries，留着元素引用传进去就是悬垂。
	const MediaPickerEntry entry = context->entries[context->selectedIndex];
	if (entry.directory) {
		MediaPickerNavigate(context, entry.path);
		return;
	}
	context->selectedPath = entry.path;
	context->accepted = true;
	DestroyWindow(context->window);
}

LRESULT CALLBACK MediaPickerProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	auto* context = reinterpret_cast<MediaPickerContext*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (message == WM_NCCREATE) {
		context = reinterpret_cast<MediaPickerContext*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(context));
		if (context) context->window = window;
		JiYuWindowCapture::ApplyCapturePolicy(window);
	}
	if (!context) return DefWindowProcW(window, message, wParam, lParam);
	switch (message) {
	case WM_CREATE:
		context->font = CreateFontW(-AuxPx(window, 15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
		context->titleFont = CreateFontW(-AuxPx(window, 20), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
		{
			wchar_t modulePath[32768] = {};
			GetModuleFileNameW(nullptr, modulePath, _countof(modulePath));
			wchar_t* slash = wcsrchr(modulePath, L'\\');
			if (slash) *slash = L'\0';
			MediaPickerNavigate(context, slash ? modulePath : L"");
		}
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT paint{};
		HDC dc = BeginPaint(window, &paint);
		MediaPickerPaint(context, dc);
		EndPaint(window, &paint);
		return 0;
	}
	case WM_KEYDOWN:
		// 这个窗口没有原生控件，Esc 只能自己接。
		if (wParam == VK_ESCAPE) { DestroyWindow(window); return 0; }
		break;
	case WM_MOUSEWHEEL: {
		const int notches = GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
		context->scrollOffset = (std::max)(0, context->scrollOffset - notches * 3);
		InvalidateRect(window, nullptr, FALSE);
		return 0;
	}
	case WM_LBUTTONDOWN:
	case WM_LBUTTONDBLCLK: {
		POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		// 按钮只认「按下」：双击的第三次消息会再走一遍，双击「上一级」会一次退两级。
		if (message == WM_LBUTTONDOWN && PtInRect(&context->upRect, point)) {
			if (context->currentDirectory.empty()) MediaPickerNavigate(context, L"");
			else if (context->currentDirectory.size() <= 3 && context->currentDirectory[1] == L':') MediaPickerNavigate(context, L"");
			else {
				const size_t slash = context->currentDirectory.find_last_of(L"\\/");
				MediaPickerNavigate(context, slash == std::wstring::npos ? L"" : context->currentDirectory.substr(0, slash == 2 ? 3 : slash));
			}
			return 0;
		}
		if (message == WM_LBUTTONDOWN && PtInRect(&context->useRect, point)) { MediaPickerAccept(context); return 0; }
		if (message == WM_LBUTTONDOWN && PtInRect(&context->cancelRect, point)) { DestroyWindow(window); return 0; }
		if (PtInRect(&context->listRect, point)) {
			const int rowHeight = AuxPx(window, 32);
			const int row = rowHeight > 0 ? (point.y - context->listRect.top) / rowHeight : -1;
			const int index = context->scrollOffset + row;
			if (index >= 0 && index < static_cast<int>(context->entries.size())) {
				context->selectedIndex = index;
				if (message == WM_LBUTTONDBLCLK) MediaPickerAccept(context);
				else InvalidateRect(window, nullptr, FALSE);
			}
			return 0;
		}
		break;
	}
	case WM_DPICHANGED: {
		// 几何全在 WM_PAINT 里按 AuxPx 现算，换屏只要把两档字号换掉。
		HFONT replacement = CreateFontW(-AuxPx(window, 15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
		HFONT replacementTitle = CreateFontW(-AuxPx(window, 20), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
		if (replacement) {
			if (context->font) DeleteObject(context->font);
			context->font = replacement;
		}
		if (replacementTitle) {
			if (context->titleFont) DeleteObject(context->titleFont);
			context->titleFont = replacementTitle;
		}
		InvalidateRect(window, nullptr, TRUE);
		break;
	}
	case WM_CLOSE: DestroyWindow(window); return 0;
	case WM_DESTROY:
		if (context->font) DeleteObject(context->font);
		if (context->titleFont) DeleteObject(context->titleFont);
		context->font = nullptr;
		context->titleFont = nullptr;
		return 0;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

bool ChooseMediaPath(HWND owner, bool image, std::wstring* path)
{
	if (!path) return false;
	static bool registered = false;
	if (!registered) {
		WNDCLASSEXW windowClass{};
		windowClass.cbSize = sizeof(windowClass);
		// 列表是自绘的，进入子目录/选中媒体全靠 WM_LBUTTONDBLCLK；
		// 不注册 CS_DBLCLKS 时系统只发两次 WM_LBUTTONDOWN，双击永远进不去下一级。
		windowClass.style = CS_DBLCLKS;
		windowClass.lpfnWndProc = MediaPickerProc;
		windowClass.hInstance = JTAppGetInstanceDirect();
		windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		windowClass.hIcon = LoadIconW(windowClass.hInstance, MAKEINTRESOURCEW(IDI_APP));
		windowClass.hIconSm = windowClass.hIcon;
		windowClass.lpszClassName = kMediaPickerClass;
		if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
		registered = true;
	}
	MediaPickerContext context;
	context.owner = owner;
	context.image = image;
	const int width = AuxPx(owner, 720);
	const int height = AuxPx(owner, 560);
	const POINT origin = AuxCenterOn(owner, width, height);
	HWND window = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_APPWINDOW | WS_EX_TOPMOST, kMediaPickerClass,
		image ? L"选择图片" : L"选择视频", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_SIZEBOX,
		origin.x, origin.y, width, height, owner, nullptr, JTAppGetInstanceDirect(), &context);
	if (!window) return false;
	const BOOL ownerWasEnabled = owner && IsWindowEnabled(owner);
	if (ownerWasEnabled) EnableWindow(owner, FALSE);
	ShowWindow(window, SW_SHOW);
	UpdateWindow(window);
	SetForegroundWindow(window);
	// 焦点要落在窗口上：滚轮和键盘都只投给焦点窗口，靠点一下才拿到焦点的话
	// 打开后先用滚轮是没有反应的。
	SetFocus(window);
	MSG message{};
	while (IsWindow(window) && GetMessageW(&message, nullptr, 0, 0) > 0) {
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
	if (ownerWasEnabled && IsWindow(owner)) {
		EnableWindow(owner, TRUE);
		SetForegroundWindow(owner);
	}
	if (!context.accepted) return false;
	*path = std::move(context.selectedPath);
	return true;
}

std::unique_ptr<Bitmap> TeacherBitmapFromFrame(const jiyu::RemoteFrame& frame)
{
	if (frame.width <= 0 || frame.height <= 0 ||
		frame.rgb.size() < static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height) * 3u)
		return {};
	auto bitmap = std::make_unique<Bitmap>(frame.width, frame.height, PixelFormat32bppARGB);
	if (!bitmap || bitmap->GetLastStatus() != Ok) return {};
	BitmapData data{};
	const Rect rect(0, 0, frame.width, frame.height);
	if (bitmap->LockBits(&rect, ImageLockModeWrite, PixelFormat32bppARGB, &data) != Ok) return {};
	for (int y = 0; y < frame.height; ++y) {
		auto* dst = reinterpret_cast<std::uint8_t*>(data.Scan0) + static_cast<size_t>(y) * data.Stride;
		const auto* src = frame.rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(frame.width) * 3u;
		for (int x = 0; x < frame.width; ++x) {
			dst[x * 4 + 0] = src[x * 3 + 2];
			dst[x * 4 + 1] = src[x * 3 + 1];
			dst[x * 4 + 2] = src[x * 3 + 0];
			dst[x * 4 + 3] = 255;
		}
	}
	bitmap->UnlockBits(&data);
	return bitmap;
}

std::wstring StripMarkup(LPCWSTR input) {
	std::wstring result;
	bool inTag = false;
	bool lineBreak = false;
	for (const wchar_t* p = input ? input : L""; *p; ++p) {
		if (*p == L'<') { inTag = true; lineBreak = false; continue; }
		if (*p == L'>') {
			inTag = false;
			// <br> 不能像 <b> 那样直接抹掉。原来「已在此计算机上找到极域电子教室」
			// 和「你可以点击…」会粘成一句，读起来像漏了标点。
			if (lineBreak) result.push_back(L'\n');
			continue;
		}
		if (inTag) {
			if ((*p == L'b' || *p == L'B') && (p[1] == L'r' || p[1] == L'R')) lineBreak = true;
			continue;
		}
		result.push_back(*p);
	}
	return result;
}

struct TeacherWindowSearch {
	DWORD processId = 0;
	HWND window = nullptr;
	// 类名不是 FLTK 的候选。教师端 exe 换过几轮，注册的窗口类名不一定永远叫
	// "FLTK"；只认一个名字时，窗口明明已经在跑，我们却一直抓不到它，10 秒后
	// 才退到「独立运行」——表现出来就是「点了没反应」。所以留一个兜底：只要是
	// 子进程自己的、没有属主的顶层窗口，客户区大到不像消息框，就算候选。
	HWND fallback = nullptr;
	// 独立运行模式下要把控制台留着给用户看，不能再扫一遍藏起来。
	bool hideConsole = true;
};

BOOL CALLBACK FindTeacherWindow(HWND hwnd, LPARAM parameter)
{
	auto* search = reinterpret_cast<TeacherWindowSearch*>(parameter);
	if (!search) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	wchar_t className[64]{};
	if (pid != search->processId || GetClassNameW(hwnd, className, _countof(className)) == 0)
		return TRUE;
	// JiYuTeacherGui is a console-subsystem executable. Its console is not part
	// of the teacher UI and must never become visible beside the embedded FLTK
	// window, even if it ignored the hidden STARTUPINFO show state.
	if (lstrcmpW(className, L"ConsoleWindowClass") == 0) {
		if (search->hideConsole) ShowWindow(hwnd, SW_HIDE);
		return TRUE;
	}
	if (search->window || GetWindow(hwnd, GW_OWNER) != nullptr)
		return TRUE;
	RECT client{};
	if (!GetClientRect(hwnd, &client) || client.right < 320 || client.bottom < 200)
		return TRUE;
	if (lstrcmpW(className, L"FLTK") == 0) search->window = hwnd;
	else if (!search->fallback) search->fallback = hwnd;
	return TRUE;
}

struct TeacherWindowDump {
	DWORD processId = 0;
	int count = 0;
};

// 抓不到窗口时把子进程的顶层窗口原样记一遍：日志里能直接看出是没有窗口
// （进程起来就退了 / 被杀软拦了）、类名不是 FLTK、还是尺寸被当成对话框滤掉。
BOOL CALLBACK LogTeacherWindow(HWND hwnd, LPARAM parameter)
{
	auto* dump = reinterpret_cast<TeacherWindowDump*>(parameter);
	if (!dump) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid != dump->processId) return TRUE;
	wchar_t className[64]{};
	GetClassNameW(hwnd, className, _countof(className));
	RECT client{};
	GetClientRect(hwnd, &client);
	++dump->count;
	if (currentLogger) {
		// 不读标题：跨进程 GetWindowText 会给对方发消息，教师端卡住时这里
		// 也会跟着卡。
		currentLogger->LogInfo(L"教师端窗口 hwnd=%p class=%s client=%ldx%ld visible=%d owner=%d",
			hwnd, className, client.right - client.left, client.bottom - client.top,
			IsWindowVisible(hwnd) ? 1 : 0, GetWindow(hwnd, GW_OWNER) ? 1 : 0);
	}
	return TRUE;
}

// 教师端被运行时打死时，我们能拿到的只有退出码（0xC0000005 之类），它说不出
// 崩在哪个模块。Windows 会把每一次崩溃记进「应用程序」日志（来源 Application
// Error，事件 1000），那条记录里正好有出错模块名、版本和偏移。
//
// 这里用老式的 ReadEventLogW 而不是 EvtQuery：只用 advapi32，倒着读、命中一条
// 就停，几十行就够。事件 1000 的参数是固定顺序的插入字符串，按位置取可以不
// 受系统语言影响 —— 中文系统里它们叫「错误模块名称」，英文系统叫 Faulting
// module name，按名字匹配反而不可靠。
//
// 一个坑：新格式日志（Win7 起的 .evtx）在记录里放的是 UTF-16 字符串，不是
// ANSI。按 char 读会得到一串单字母，什么都匹配不上。插入字符串的起点以记录头
// 的 StringOffset 为准，不要自己顺着「来源名 + 计算机名 + SID」往后数。
struct TeacherCrashReport {
	bool valid = false;
	std::wstring module;
	std::wstring moduleVersion;
	std::wstring code;
	std::wstring offset;
	std::wstring modulePath;
};

// 64 位 FILETIME 里，事件记录的 TimeGenerated 是 1970 起的秒数。
unsigned long long EventTimeToFileTime(DWORD seconds)
{
	return static_cast<unsigned long long>(seconds) * 10000000ULL + 116444736000000000ULL;
}

// 只认「刚刚发生」的那条：进程退出到我们轮询之间最多几秒，留十分钟余量，
// 免得把昨天那次崩溃当成现在的。
bool ReadTeacherCrashReport(const wchar_t* exeName, TeacherCrashReport& report)
{
	report = TeacherCrashReport();
	if (!exeName || !*exeName) return false;

	HANDLE log = OpenEventLogW(nullptr, L"Application");
	if (!log) return false;

	FILETIME nowFileTime{};
	GetSystemTimeAsFileTime(&nowFileTime);
	const unsigned long long now = (static_cast<unsigned long long>(nowFileTime.dwHighDateTime) << 32) |
		nowFileTime.dwLowDateTime;
	const unsigned long long oldest = now > 6000000000ULL ? now - 6000000000ULL : 0;

	std::vector<BYTE> buffer(64 * 1024);
	bool found = false;
	// 一次最多翻八轮（每轮 64 KB 起）。日志通常远到不了这里，翻不到就收手。
	for (int round = 0; round < 8 && !found; ++round) {
		DWORD read = 0;
		DWORD needed = 0;
		if (!ReadEventLogW(log, EVENTLOG_BACKWARDS_READ | EVENTLOG_SEQUENTIAL_READ, 0,
			buffer.data(), static_cast<DWORD>(buffer.size()), &read, &needed)) {
			if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && needed > buffer.size()) {
				buffer.resize(needed);
				continue;
			}
			break;
		}
		if (read == 0) break;

		size_t cursor = 0;
		while (cursor + sizeof(EVENTLOGRECORD) <= read) {
			const auto* record = reinterpret_cast<const EVENTLOGRECORD*>(buffer.data() + cursor);
			if (record->Length < sizeof(EVENTLOGRECORD) || cursor + record->Length > read) break;
			const size_t recordLength = record->Length;
			const BYTE* base = buffer.data() + cursor;
			const WORD eventId = static_cast<WORD>(record->EventID & 0xFFFF);

			if (eventId == 1000 && record->NumStrings >= 8 &&
				EventTimeToFileTime(record->TimeGenerated) >= oldest) {
				// 记录头（56 字节）后面先是来源名，也是 UTF-16。
				std::wstring sourceName;
				for (size_t pos = sizeof(EVENTLOGRECORD); pos + sizeof(wchar_t) <= recordLength;
					pos += sizeof(wchar_t)) {
					const wchar_t ch = *reinterpret_cast<const wchar_t*>(base + pos);
					if (ch == 0) break;
					sourceName.push_back(ch);
				}
				// 插入字符串从 StringOffset 开始，逐条读到 0 结尾。
				std::vector<std::wstring> fields;
				fields.reserve(record->NumStrings);
				size_t pos = record->StringOffset;
				for (WORD i = 0; i < record->NumStrings; ++i) {
					std::wstring field;
					bool terminated = false;
					while (pos + sizeof(wchar_t) <= recordLength) {
						const wchar_t ch = *reinterpret_cast<const wchar_t*>(base + pos);
						pos += sizeof(wchar_t);
						if (ch == 0) { terminated = true; break; }
						field.push_back(ch);
					}
					if (!terminated) break;
					fields.push_back(field);
				}
				// fields[0] 应用程序名、[3] 出错模块、[4] 模块版本、[6] 异常代码、
				// [7] 偏移、[11] 出错模块全路径。
				if (fields.size() >= 8 && lstrcmpiW(sourceName.c_str(), L"Application Error") == 0 &&
					lstrcmpiW(fields[0].c_str(), exeName) == 0) {
					report.valid = true;
					report.module = fields[3];
					report.moduleVersion = fields[4];
					report.code = fields[6];
					report.offset = fields[7];
					if (fields.size() > 11) report.modulePath = fields[11];
					found = true;
				}
			}
			if (found) break;
			cursor += recordLength;
		}
	}
	CloseEventLog(log);
	return report.valid;
}

// 崩溃详情那次事件日志读取的后台线程。只写 probe，不碰界面；写完置 done
// 之后不再碰它，UI 线程看到 done 才接管内容。
DWORD WINAPI TeacherCrashProbeThread(LPVOID parameter)
{
	auto* probe = static_cast<TeacherCrashProbeResult*>(parameter);
	if (!probe) return 0;
	RevertToSelf();
	TeacherCrashReport report;
	if (ReadTeacherCrashReport(L"JiYuTeacherGui.exe", report)) {
		probe->found = true;
		probe->module = report.module;
		probe->moduleVersion = report.moduleVersion;
		probe->code = report.code;
		probe->offset = report.offset;
		probe->modulePath = report.modulePath;
	}
	probe->done.store(true, std::memory_order_release);
	return 0;
}

// 教师端启动线程：校验/释放内嵌的 JiYuTeacherGui.exe 与 msvcp140.dll、再
// CreateProcessW。全是可能被磁盘或杀软拖慢的同步 I/O，放在 UI 线程上页面
// 就会白屏/无响应；这里只填 context，由 WM_TEACHER_LAUNCH_DONE 交回 UI 线程。
DWORD WINAPI TeacherLaunchThread(LPVOID parameter)
{
	auto* context = static_cast<TeacherLaunchContext*>(parameter);
	if (!context) return 0;
	// 与更新探测同理：新线程会继承创建线程的模拟令牌，先撤掉。
	RevertToSelf();

	wchar_t modulePath[MAX_PATH] = {};
	if (!GetModuleFileNameW(nullptr, modulePath, _countof(modulePath))) {
		context->error = GetLastError();
	} else {
		std::wstring base = modulePath;
		const size_t slash = base.find_last_of(L"\\/");
		base = slash == std::wstring::npos ? L"." : base.substr(0, slash);

		std::wstring executable;
		// 先让内嵌资源过一遍：按内容比对补齐 TeacherEndpoint（含 msvcp140.dll），
		// 旧的、缺的会在这里被覆盖。
		const wchar_t* embedded = JTAppEnsureTeacherGuiDirect();
		if (embedded && *embedded && GetFileAttributesW(embedded) != INVALID_FILE_ATTRIBUTES)
			executable = embedded;
		const std::wstring candidates[] = {
			base + L"\\TeacherEndpoint\\JiYuTeacherGui.exe",
			base + L"\\JiYuTeacherGui.exe"
		};
		for (const auto& candidate : candidates) {
			if (!executable.empty()) break;
			if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
				executable = candidate;
				break;
			}
		}
		if (executable.empty()) {
			const wchar_t* why = JTAppTeacherGuiFailureDirect();
			if (why && *why) context->failure = why;
		} else {
			context->executable = executable;
			WIN32_FILE_ATTRIBUTE_DATA info{};
			if (GetFileAttributesExW(executable.c_str(), GetFileExInfoStandard, &info)) {
				context->hasFileInfo = true;
				context->fileSize =
					(static_cast<unsigned long long>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
				context->writtenHigh = info.ftLastWriteTime.dwHighDateTime;
				context->writtenLow = info.ftLastWriteTime.dwLowDateTime;
			}
			std::wstring commandLine = L"\"" + executable + L"\"";
			std::wstring workingDirectory = executable;
			const size_t executableSlash = workingDirectory.find_last_of(L"\\/");
			workingDirectory = executableSlash == std::wstring::npos ? base : workingDirectory.substr(0, executableSlash);
			std::vector<wchar_t> command(commandLine.begin(), commandLine.end());
			command.push_back(L'\0');
			STARTUPINFOW startup{ sizeof(startup) };
			startup.dwFlags = STARTF_USESHOWWINDOW;
			startup.wShowWindow = SW_HIDE;
			PROCESS_INFORMATION process{};
			// 不再用 CREATE_NO_WINDOW：那样连控制台都不创建，嵌入失败后没有窗口能交给
			// 用户。改成创建一个隐藏的控制台，嵌入成功就扫掉，失败就把它显示出来。
			if (CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
				CREATE_NEW_PROCESS_GROUP, nullptr, workingDirectory.c_str(), &startup, &process)) {
				CloseHandle(process.hThread);
				context->created = true;
				context->process = process.hProcess;
				context->processId = process.dwProcessId;
			} else {
				context->error = GetLastError();
			}
		}
	}

	if (!PostMessageW(context->window, WM_TEACHER_LAUNCH_DONE, 0, reinterpret_cast<LPARAM>(context))) {
		// 窗口已经销毁，没人来接管：把刚拉起来的孩子收掉，别留孤儿进程。
		if (context->process) {
			TerminateProcess(context->process, 0);
			CloseHandle(context->process);
		}
		delete context;
	}
	return 0;
}

struct TeacherStandaloneSearch {
	DWORD processId = 0;
	HWND console = nullptr;
	HWND other = nullptr;
};

// 没等到 FLTK 窗口时用：优先把控制台翻出来（Python 版只有控制台），
// 没有控制台就找教师端自己的顶层窗口。只认无主窗口，子窗口不碰。
BOOL CALLBACK FindStandaloneTeacherWindow(HWND hwnd, LPARAM parameter)
{
	auto* search = reinterpret_cast<TeacherStandaloneSearch*>(parameter);
	if (!search) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid != search->processId || GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
	wchar_t className[64]{};
	if (GetClassNameW(hwnd, className, _countof(className)) == 0) return TRUE;
	if (lstrcmpW(className, L"ConsoleWindowClass") == 0) {
		if (!search->console) search->console = hwnd;
		return TRUE;
	}
	if (!search->other) {
		RECT client{};
		if (GetClientRect(hwnd, &client) && client.right >= 160 && client.bottom >= 80)
			search->other = hwnd;
	}
	return TRUE;
}

}

struct MainWindow::TeacherBackend {
	jiyu::TeacherService service;
	jiyu::TeacherServiceOptions options;
	std::vector<jiyu::StudentInfo> students;
	std::vector<jiyu::RemoteFrame> remote_frames;
	std::string list_signature;
	std::string selected_ip;
	std::filesystem::path latest_preview;
	std::filesystem::path displayed_preview;
	std::unique_ptr<Bitmap> preview_bitmap;
	std::unique_ptr<Bitmap> remote_bitmap;
	std::string remote_ip;
	std::uint32_t remote_sequence = 0;
	bool running = false;
};

// 系统是浅色还是深色：AppsUseLightTheme 控制"应用"模式，SystemUsesLightTheme 控制
// 任务栏/开始菜单。用户可能只改了其中一个，所以先读 Apps，读不到再退回 System；
// 两个键都没有的老系统按浅色处理（和改动前的行为一致）。
bool SystemPrefersDarkTheme()
{
	auto readDword = [](LPCWSTR name, DWORD* value) {
		DWORD data = 0;
		DWORD size = sizeof(data);
		if (RegGetValueW(HKEY_CURRENT_USER,
			L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
			name, RRF_RT_REG_DWORD, nullptr, &data, &size) != ERROR_SUCCESS)
			return false;
		*value = data;
		return true;
	};
	DWORD appsLight = 1;
	if (readDword(L"AppsUseLightTheme", &appsLight)) return appsLight == 0;
	DWORD systemLight = 1;
	if (readDword(L"SystemUsesLightTheme", &systemLight)) return systemLight == 0;
	return false;
}

// 标题栏属于非客户区，由 DWM 绘制；不显式声明的话深色主题下顶上仍是一条白条。
// Win10 20H1 起是属性 20，更早的版本是 19，先试新的再退回旧的。
void ApplyDarkTitleBar(HWND hwnd, bool dark)
{
	if (!hwnd) return;
	BOOL value = dark ? TRUE : FALSE;
	if (FAILED(DwmSetWindowAttribute(hwnd, 20, &value, sizeof(value))))
		DwmSetWindowAttribute(hwnd, 19, &value, sizeof(value));
	// 属性改了 DWM 不一定会立刻重画边框，戳一下让它刷。
	SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

MainWindow::MainWindow()
{
	// Register the object before CreateWindowExW can synchronously deliver WM_NCCREATE.
	// The window manager's CREATESTRUCT payload was observed corrupted in the failing
	// build, while the constructor's this pointer is still valid at this point.
	currentMainWindow = this;
	uiThreadId = GetCurrentThreadId();
	// 首帧就按系统色调画，避免先闪一下浅色再切过去。
	darkMode = SystemPrefersDarkTheme();
	screenWidth = GetSystemMetrics(SM_CXSCREEN);
	screenHeight = GetSystemMetrics(SM_CYSCREEN);
	GdiplusStartupInput input;
	GdiplusStartup(&gdiplusToken, &input, nullptr);
	if (!RegisterWindowClass()) return;

	// 默认客户区 1120×760 是逻辑像素；真正建窗口时换成当前 DPI 的物理像素。
	uiScale = static_cast<float>(QueryWindowDpi(nullptr)) / 96.0f;
	RECT desired{ 0, 0, ToPhysical(1120), ToPhysical(760) };
	AdjustWindowRectEx(&desired, WS_OVERLAPPEDWINDOW, FALSE, 0);
	int windowWidth = desired.right - desired.left;
	int windowHeight = desired.bottom - desired.top;
	// 150% 的 1080p 上，逻辑 1120×760 换算是 1680×1140，比屏幕还高。
	// 夹到工作区，宁可让页面内容挤一点，也不要开出来就有一截在屏幕外。
	RECT work{};
	if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
		const int workWidth = work.right - work.left;
		const int workHeight = work.bottom - work.top;
		if (workWidth > 0) windowWidth = (std::min)(windowWidth, workWidth);
		if (workHeight > 0) windowHeight = (std::min)(windowHeight, workHeight);
	}
	_hWnd = CreateWindowExW(0, MAIN_WND_CLS_NAME, MAIN_WND_NAME, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
		CW_USEDEFAULT, CW_USEDEFAULT, windowWidth, windowHeight,
		nullptr, nullptr, JTAppGetInstanceDirect(), this);
	if (!_hWnd) return;

	Initialize();
	ShowWindow(_hWnd, JTAppGetShowCmdDirect());
	// 启动动画放在主窗口里播：首次显示即开始计时，被隐藏/最小化启动时不浪费这 3 秒。
	if (IsWindowVisible(_hWnd) && !IsIconic(_hWnd)) {
		launchSplashStart = GetTickCount64();
		launchSplashActive = true;
		EnsureAnimationTimer();
	}
	UpdateWindow(_hWnd);
	// 启动后自动检查公告：后台线程在启动画面播放期间就把结果取回来，
	// 播完若还没同意协议，公告弹窗会排在协议后面。
	StartNoticeFetch(false, true);
	if (!launchSplashActive) {
		PromptAgreementIfNeeded();
		TryShowNoticePopup();
	}
}

void MainWindow::ApplyDpiChange(int dpi, const RECT* suggested)
{
	if (dpi <= 0) return;
	const float scale = static_cast<float>(dpi) / 96.0f;
	if (fabsf(scale - uiScale) < 0.001f) return;
	uiScale = scale;
	// 建议矩形已经是物理像素、也含非客户区，直接采用，别按逻辑尺寸重推一遍。
	if (suggested != nullptr) {
		SetWindowPos(_hWnd, nullptr, suggested->left, suggested->top,
			suggested->right - suggested->left, suggested->bottom - suggested->top,
			SWP_NOZORDER | SWP_NOACTIVATE);
	}
	// 原生控件用的是像素高度的 HFONT，不重建的话到了新 DPI 下字会小一半。
	RebuildControlFont();
	LayoutEmbeddedWindows();
	PositionProcessPickerSearchEdit();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::PointToLogical(POINT& point) const
{
	if (uiScale <= 0.0f || fabsf(uiScale - 1.0f) < 0.001f) return;
	point.x = static_cast<LONG>(lround(static_cast<double>(point.x) / uiScale));
	point.y = static_cast<LONG>(lround(static_cast<double>(point.y) / uiScale));
}

void MainWindow::RebuildControlFont()
{
	HFONT font = CreateFontW(-ToPhysical(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
		DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
	if (font == nullptr) return;
	HFONT previous = controlFont;
	controlFont = font;
	for (HWND control : networkControls)
		if (control) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	for (HWND control : advancedControls)
		if (control) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	if (processPickerSearchEdit)
		SendMessageW(processPickerSearchEdit, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	if (teacherLaunchButton)
		SendMessageW(teacherLaunchButton, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	if (previous) DeleteObject(previous);
}

// 切换浅色/深色。fromSystem = true 表示这是系统设置变更触发的，
// 手动选过主题之后就不该再被系统顶掉；fromSystem = false 表示用户点了主题按钮。
void MainWindow::ApplyTheme(bool dark, bool fromSystem)
{
	if (fromSystem && !themeFollowsSystem) return;
	if (!fromSystem) themeFollowsSystem = false;
	const bool changed = darkMode != dark;
	darkMode = dark;
	ApplyDarkTitleBar(_hWnd, dark);
	// 原生控件的底色来自这两支画刷，切主题必须重建，否则编辑框还是旧底色。
	if (controlSurfaceBrush) DeleteObject(controlSurfaceBrush);
	controlSurfaceBrush = CreateSolidBrush(dark ? RGB(38, 45, 42) : RGB(255, 255, 255));
	if (advancedFieldBrush) DeleteObject(advancedFieldBrush);
	advancedFieldBrush = CreateSolidBrush(dark ? RGB(26, 33, 30) : RGB(255, 255, 255));
	if (processPickerFieldBrush) DeleteObject(processPickerFieldBrush);
	processPickerFieldBrush = CreateSolidBrush(dark ? RGB(26, 33, 30) : RGB(255, 255, 255));
	if (feedbackFieldBrush) DeleteObject(feedbackFieldBrush);
	feedbackFieldBrush = CreateSolidBrush(dark ? RGB(38, 45, 42) : RGB(243, 247, 245));
	for (HWND control : networkControls) if (control) InvalidateRect(control, nullptr, TRUE);
	for (HWND control : advancedControls) if (control) InvalidateRect(control, nullptr, TRUE);
	if (processPickerSearchEdit) InvalidateRect(processPickerSearchEdit, nullptr, TRUE);
	if (changed && _hWnd) InvalidateRect(_hWnd, nullptr, FALSE);
}

MainWindow::~MainWindow()
{
	// worker 的周期扫描还在后台线程跑：先切断回调并等它把在手任务做完，
	// 后面的成员析构和释放才不会撞上正在进来的回调。
	if (currentWorker) currentWorker->SetUpdateInfoCallback(nullptr);
	if (currentLogger) {
		// App::ExitClear and background workers can log after the UI loop exits.
		// Detach before any member is torn down so no callback reaches this object.
		currentLogger->SetLogOutPutCallback(nullptr, 0);
		currentLogger->SetLogOutPut(LogOutPutFile);
		currentLogger->LogInfo(L"UI teardown started; logger restored to file output");
	}
	// 退出路径：轮询定时器马上失效，教师端在这里做有界的收尾（最多等 150 ms）。
	ShutdownEmbeddedTeacherGui();
	// 崩溃探针若是后台线程已读完的，顺手释放；还在跑的那份留给进程退出回收，
	// 不能在它写的时候 delete。
	if (g_teacherCrashProbe) {
		if (g_teacherCrashProbe->done.load(std::memory_order_acquire)) delete g_teacherCrashProbe;
		g_teacherCrashProbe = nullptr;
	}
	StopTeacherService();
	if (controlSurfaceBrush) DeleteObject(controlSurfaceBrush);
	if (advancedFieldBrush) DeleteObject(advancedFieldBrush);
	if (processPickerFieldBrush) DeleteObject(processPickerFieldBrush);
	if (feedbackFieldBrush) DeleteObject(feedbackFieldBrush);
	if (controlFont) DeleteObject(controlFont);
	ReleaseBackBuffer();
	// Member destructors run AFTER this body, so every object holding a GDI+ type
	// must be released here. Destroying one after GdiplusShutdown touches torn-down
	// GDI+ state and crashes on exit — this is why quitting used to crash whenever a
	// replacement image had been picked (temporaryVideoPreview non-null) or the
	// teacher preview had loaded a frame (teacherBackend bitmaps non-null).
	temporaryVideoPreview.reset();
	if (teacherBackend) {
		teacherBackend->preview_bitmap.reset();
		teacherBackend->remote_bitmap.reset();
	}
	// 文本字体是文件级静态缓存，同样要在 GdiplusShutdown 之前清掉。
	ReleaseLaunchSplashAssets();
	ReleaseTextFontCache();
	ClearProcessIconCache();
	UnloadMaterialIconFont();
	if (gdiplusToken) GdiplusShutdown(gdiplusToken);
	if (currentMainWindow == this) currentMainWindow = nullptr;
}

bool MainWindow::RegisterWindowClass()
{
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	// 不要再加 CS_HREDRAW/CS_VREDRAW：那会让窗口每拖动一个像素就整窗重绘，
	// 配合整页 GDI+ 重画，拖拽缩放时明显掉帧。WM_SIZE 里已经自己 Invalidate 了。
	wc.style = CS_DBLCLKS;
	wc.lpfnWndProc = WndProc;
	wc.hInstance = JTAppGetInstanceDirect();
	wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(IDI_APP));
	wc.hIconSm = wc.hIcon;
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = MAIN_WND_CLS_NAME;
	return RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

bool MainWindow::Initialize()
{
	LoadSettings();
	// 原生控件画刷在 ApplyTheme 里建；启动时不调一次，深色模式下 EDIT 全是白底。
	ApplyTheme(darkMode, true);
	LoadMaterialIconFont(JTAppGetInstanceDirect());
	currentLogger = JTAppGetLoggerDirect();
	::currentLogger = currentLogger;
	currentLogger->SetLogOutPut(LogOutPutCallback);
	currentLogger->SetLogOutPutCallback(LogCallBack, reinterpret_cast<LPARAM>(this));
	currentWorker = JTAppGetTrainerWorkerDirect();
	if (currentWorker) currentWorker->SetUpdateInfoCallback(this);
	// WM_COPYDATA uses WM_COPYGLOBALDATA internally when data crosses integrity levels.
	CHANGEFILTERSTRUCT copyDataFilter{ sizeof(copyDataFilter) };
	SetLastError(ERROR_SUCCESS);
	const BOOL copyDataAllowed = ChangeWindowMessageFilterEx(
		_hWnd, WM_COPYDATA, MSGFLT_ALLOW, &copyDataFilter);
	const DWORD copyDataError = GetLastError();

	CHANGEFILTERSTRUCT globalDataFilter{ sizeof(globalDataFilter) };
	SetLastError(ERROR_SUCCESS);
	const BOOL globalDataAllowed = ChangeWindowMessageFilterEx(
		_hWnd, WM_COPYGLOBALDATA_COMPAT, MSGFLT_ALLOW, &globalDataFilter);
	const DWORD globalDataError = GetLastError();

	// 排查时第一件要确认的事：什么系统、什么位数、有没有提权。放在日志最前面，
	// 省得对着一份日志先猜环境。
	currentLogger->LogInfo(L"运行环境：%s", JTRunEnvDetail());

	currentLogger->LogInfo(
		L"Control reply filter copyData=%d error=%lu status=%lu globalData=%d error=%lu status=%lu",
		copyDataAllowed, copyDataError, copyDataFilter.ExtStatus,
		globalDataAllowed, globalDataError, globalDataFilter.ExtStatus);

	{
		const DWORD affinity = JiYuWindowCapture::ApplyCapturePolicy(_hWnd);
		const wchar_t* applied = L"正常显示";
		if (affinity == JiYuWindowCapture::kSeeThrough) applied = L"透过";
		else if (affinity == JiYuWindowCapture::kBlackBlock) applied = L"黑块";
		currentLogger->LogInfo(L"抓屏排除：策略=%d 生效=0x%X（%s）",
			JiYuWindowCapture::CapturePolicy(), affinity, applied);
	}
	CreateNetworkControls();
	CreateAdvancedControls();
	EnsureChatEdits();
	EnsureMarketEdits();
	InstallInputOriginHooks();

	SetTimer(_hWnd, TIMER_SERVICE_POLL, 200, nullptr);
	SetTimer(_hWnd, TIMER_CHAT_POLL, 1000, nullptr);
	// 打开就查一次更新。用户没勾掉这项才查；查到新版本才出声，失败静默
	// （见 FinishUpdateProbe 的 byUser 分支）。
	if (advAlwaysUpdate) SetTimer(_hWnd, TIMER_AUTO_UPDATE, 2500, nullptr);
	int corner = 2;
	DwmSetWindowAttribute(_hWnd, 33, &corner, sizeof(corner));
	ApplyDarkTitleBar(_hWnd, darkMode);
	OnFirstShow();
	return true;
}

bool MainWindow::IsProtectedInputTarget(HWND target, DWORD* targetPid)
{
	if (!target) return false;
	HWND root = GetAncestor(target, GA_ROOT);
	if (root) target = root;
	DWORD pid = 0;
	GetWindowThreadProcessId(target, &pid);
	if (targetPid) *targetPid = pid;
	// Guard this program's own windows only. Synthetic input aimed at any other
	// application — StudentMain included — is deliberately left alone: the guard
	// exists to keep automation from driving our own UI, not to interfere with
	// other software's windows.
	return pid != 0 && pid == GetCurrentProcessId();
}

void MainWindow::NotifyInjectedInput(bool mouse, DWORD targetPid)
{
	MainWindow* self = inputGuardWindow;
	if (!self || !self->_hWnd) return;
	if (InterlockedCompareExchange(&inputGuardNoticePending, 1, 0) != 0) return;
	PostMessageW(self->_hWnd, WM_BLOCKED_INJECTED_INPUT, mouse ? 1 : 0, targetPid);
}

LRESULT CALLBACK MainWindow::KeyboardInputProc(int code, WPARAM wParam, LPARAM lParam)
{
	if (code >= 0 && lParam) {
		const KBDLLHOOKSTRUCT* event = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
		const bool injected = (event->flags & (LLKHF_INJECTED | LLKHF_LOWER_IL_INJECTED)) != 0;
		if (injected) {
			DWORD targetPid = 0;
			if (IsProtectedInputTarget(GetForegroundWindow(), &targetPid)) {
				NotifyInjectedInput(false, targetPid);
				return 1;
			}
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK MainWindow::MouseInputProc(int code, WPARAM wParam, LPARAM lParam)
{
	if (code >= 0 && lParam) {
		const MSLLHOOKSTRUCT* event = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
		const bool injected = (event->flags & LLMHF_INJECTED) != 0;
		const bool click = wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONUP ||
			wParam == WM_RBUTTONDOWN || wParam == WM_RBUTTONUP ||
			wParam == WM_MBUTTONDOWN || wParam == WM_MBUTTONUP ||
			wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP;
		if (injected && click) {
			DWORD targetPid = 0;
			if (IsProtectedInputTarget(WindowFromPoint(event->pt), &targetPid)) {
				NotifyInjectedInput(true, targetPid);
				return 1;
			}
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

DWORD WINAPI MainWindow::InputHookThreadProc(LPVOID parameter)
{
	MainWindow* self = static_cast<MainWindow*>(parameter);
	if (!self) return ERROR_INVALID_PARAMETER;
	MSG message{};
	PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
	HINSTANCE module = JTAppGetInstanceDirect();
	self->keyboardInputHook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardInputProc, module, 0);
	self->mouseInputHook = SetWindowsHookExW(WH_MOUSE_LL, MouseInputProc, module, 0);
	self->inputHookInstallError = (!self->keyboardInputHook || !self->mouseInputHook)
		? GetLastError() : ERROR_SUCCESS;
	if (self->inputHookReadyEvent) SetEvent(self->inputHookReadyEvent);

	if (self->keyboardInputHook && self->mouseInputHook) {
		while (GetMessageW(&message, nullptr, 0, 0) > 0) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}
	if (self->keyboardInputHook) {
		UnhookWindowsHookEx(self->keyboardInputHook);
		self->keyboardInputHook = nullptr;
	}
	if (self->mouseInputHook) {
		UnhookWindowsHookEx(self->mouseInputHook);
		self->mouseInputHook = nullptr;
	}
	return self->inputHookInstallError;
}

bool MainWindow::InstallInputOriginHooks()
{
	if (inputHookThread && keyboardInputHook && mouseInputHook) return true;
	inputGuardWindow = this;
	inputHookInstallError = ERROR_SUCCESS;
	inputHookReadyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!inputHookReadyEvent) {
		currentLogger->LogError2(L"Unable to create input hook ready event: %lu", GetLastError());
		return false;
	}
	inputHookThread = CreateThread(nullptr, 0, InputHookThreadProc, this, 0, &inputHookThreadId);
	if (!inputHookThread || WaitForSingleObject(inputHookReadyEvent, 3000) != WAIT_OBJECT_0 ||
		!keyboardInputHook || !mouseInputHook) {
		const DWORD error = inputHookInstallError != ERROR_SUCCESS ? inputHookInstallError : GetLastError();
		RemoveInputOriginHooks();
		currentLogger->LogError2(L"Unable to install input origin hooks: %lu", error);
		return false;
	}
	CloseHandle(inputHookReadyEvent);
	inputHookReadyEvent = nullptr;
	currentLogger->LogInfo(L"Input origin guard installed on worker thread=%lu", inputHookThreadId);
	return true;
}

void MainWindow::RemoveInputOriginHooks()
{
	if (inputHookThread && inputHookThreadId) {
		PostThreadMessageW(inputHookThreadId, WM_QUIT, 0, 0);
		WaitForSingleObject(inputHookThread, 3000);
		CloseHandle(inputHookThread);
		inputHookThread = nullptr;
	}
	if (inputHookReadyEvent) CloseHandle(inputHookReadyEvent);
	inputHookReadyEvent = nullptr;
	inputHookThreadId = 0;
	inputHookInstallError = ERROR_SUCCESS;
	inputGuardWindow = nullptr;
	InterlockedExchange(&inputGuardNoticePending, 0);
}
MainWindow* MainWindow::FromWindow(HWND hwnd)
{
	return reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

LRESULT CALLBACK MainWindow::WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	MainWindow* self = FromWindow(hwnd);
	if (message == WM_NCCREATE) {
		auto cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
		// CreateWindowExW invokes WM_NCCREATE synchronously. Prefer the object
		// registered by the constructor and only fall back to lpCreateParams for
		// callers that create this class through the normal Win32 convention.
		self = currentMainWindow;
		if (!self && cs) self = static_cast<MainWindow*>(cs->lpCreateParams);
		if (!self) return FALSE;
		self->_hWnd = hwnd;
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
#if DZJS_ENABLE_CAPTURE_EXCLUSION
		JiYuWindowCapture::ApplyCapturePolicy(hwnd);
#endif
	}
	if (!self) return DefWindowProcW(hwnd, message, wParam, lParam);
	if (self->WM_TASKBARCREATED != 0 && message == static_cast<UINT>(self->WM_TASKBARCREATED)) {
		self->CreateTrayIcon();
		return 0;
	}

	switch (message) {
	case WM_ERASEBKGND: return 1;
	case WM_SETTINGCHANGE:
		// 不去解引用 lParam：别的进程广播过来的字符串指针在本进程里无效，
		// 拿它做 wcscmp 就是一次野指针读。直接重读注册表，值没变时不会重绘。
		self->ApplyTheme(SystemPrefersDarkTheme(), true);
		break;
	case WM_THEMECHANGED:
		self->ApplyTheme(SystemPrefersDarkTheme(), true);
		break;
	case WM_PAINT: self->Paint(); return 0;
	case WM_SIZE: {
		// 最小化时客户区是 0x0，没必要重排控件，也避免把后备缓冲建成 0 尺寸。
		if (wParam == SIZE_MINIMIZED) return 0;
		self->LayoutEmbeddedWindows();
		// 搜索框是原生子窗口，几何跟着卡片走，缩放时要跟着挪。
		self->PositionProcessPickerSearchEdit();
		self->PositionFeedbackEdits();
		self->PositionChatEdits();
		InvalidateRect(hwnd, nullptr, FALSE);
		return 0;
	}
	case WM_GETMINMAXINFO: {
		auto info = reinterpret_cast<MINMAXINFO*>(lParam);
		// 和默认客户区一样按逻辑像素写，换算成物理像素交给系统。
		int minWidth = self->ToPhysical(960);
		int minHeight = self->ToPhysical(760);
		// 高缩放下这两个值可能超过屏幕（150% 时最小高就是 1140），窗口会被
		// 顶到屏幕外、底部永远看不见。上限夹到当前显示器工作区。
		MONITORINFO monitor{};
		monitor.cbSize = sizeof(monitor);
		if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) {
			const int workWidth = monitor.rcWork.right - monitor.rcWork.left;
			const int workHeight = monitor.rcWork.bottom - monitor.rcWork.top;
			if (workWidth > 0) minWidth = (std::min)(minWidth, workWidth);
			if (workHeight > 0) minHeight = (std::min)(minHeight, workHeight);
		}
		info->ptMinTrackSize = { minWidth, minHeight };
		return 0;
	}
	case WM_DPICHANGED: {
		self->ApplyDpiChange(HIWORD(wParam), reinterpret_cast<const RECT*>(lParam));
		return 0;
	}
	case WM_MOUSEMOVE: {
		if (self->launchSplashActive) return 0;
		POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		self->PointToLogical(point);
		self->UpdateHover(point);
		if (!self->mouseTracking) {
			TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, hwnd, 0 };
			self->mouseTracking = TrackMouseEvent(&track) != FALSE;
		}
		return 0;
	}
	case WM_MOUSELEAVE:
		if (self->launchSplashActive) return 0;
		self->mouseTracking = false;
		self->hoverTarget = -1;
		self->pressTarget = -1;
		self->processPicker.hoverRow = -1;
		self->EnsureAnimationTimer();
		InvalidateRect(hwnd, nullptr, FALSE);
		return 0;
	case WM_MOUSEWHEEL: {
		if (self->launchSplashActive) return 0;
		POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		ScreenToClient(hwnd, &point);
		self->PointToLogical(point);
		if (self->AgreementDialogVisible()) return 0;
		if (self->AppPromptVisible()) {
			self->ScrollAppPrompt(GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA);
			return 0;
		}
		if (self->NoticePopupVisible()) {
			self->ScrollNoticePopup(GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA);
			return 0;
		}
		if (self->ProcessPickerVisible()) {
			const int notches = GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
			const int rows = (std::max)(1, self->processPicker.rowCount);
			const int maxScroll = (std::max)(0, static_cast<int>(self->processPicker.visible.size()) - rows);
			self->processPicker.scroll = (std::max)(0,
				(std::min)(maxScroll, self->processPicker.scroll - notches * 3));
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}
		if (self->page == Page::Repair && PtInRect(&self->repairListRect, point)) {
			self->ScrollRepair(GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA);
			return 0;
		}
		if (self->page == Page::DriverMgr && PtInRect(&self->dmListRect, point)) {
			self->ScrollDrivers(GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA);
			return 0;
		}
		if (self->page == Page::Market && PtInRect(&self->marketListRect, point)) {
			self->ScrollMarket(GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA);
			return 0;
		}
		if (self->page == Page::Notice && PtInRect(&self->noticeViewportRect, point)) {
			self->ScrollNotice(GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA);
			return 0;
		}
		if (self->page == Page::Chat && PtInRect(&self->chatOnlineRect, point)) {
			const int delta = GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
			const int total = static_cast<int>(self->chatUsers.size());
			const int visible = (std::max)(1, self->chatUserVisibleRows);
			const int maxScroll = (std::max)(0, total - visible);
			const int next = (std::max)(0, (std::min)(maxScroll, self->chatUserScroll - delta));
			if (next != self->chatUserScroll) {
				self->chatUserScroll = next;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		if (self->page == Page::Chat && PtInRect(&self->chatListRect, point)) {
			const int delta = GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
			const int total = self->chatVisibleCount;
			const int visible = (std::max)(1, self->chatVisibleRows);
			const int maxScroll = (std::max)(0, total - visible);
			const int next = (std::max)(0, (std::min)(maxScroll, self->chatScrollRows + delta));
			if (next != self->chatScrollRows) {
				self->chatScrollRows = next;
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		break;
	}
	case WM_NCLBUTTONDOWN:
		if (wParam == HTCLOSE) {
			self->closeButtonClickPending = true;
		}
		break;
	case WM_NCLBUTTONUP:
		if (wParam == HTCLOSE) {
			// Keep the marker through WM_SYSCOMMAND/SC_CLOSE. Any close message
			// without this real non-client gesture is treated as external.
			self->closeButtonClickPending = true;
		}
		else {
			self->closeButtonClickPending = false;
		}
		break;
	case WM_SYSCOMMAND:
		if ((wParam & 0xFFF0) == SC_CLOSE && !self->closeButtonClickPending)
			return 0;
		break;
	case WM_LBUTTONDOWN: {
		// 启动动画期间点一下直接跳过；这一下不传给下面的界面。
		if (self->launchSplashActive) {
			self->FinishLaunchSplash();
			return 0;
		}
		// 只是记住按下的目标，用来给按钮画"按下去"的样子；真正的动作仍在抬起时执行。
		POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		self->PointToLogical(point);
		if (self->AgreementDialogVisible()) {
			self->pressTarget = self->HitAgreementDialogAt(point);
			if (self->pressTarget >= 0) {
				self->EnsureAnimationTimer();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		if (self->AppPromptVisible()) {
			self->pressTarget = self->HitAppPromptAt(point);
			if (self->pressTarget >= 0) {
				self->EnsureAnimationTimer();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		if (self->NoticePopupVisible()) {
			self->pressTarget = self->HitNoticePopupAt(point);
			if (self->pressTarget >= 0) {
				self->EnsureAnimationTimer();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		if (self->ProcessPickerVisible()) {
			self->pressTarget = self->HitProcessPickerAt(point);
			if (self->pressTarget >= 0) {
				self->EnsureAnimationTimer();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		if (self->FeedbackDialogVisible()) {
			self->pressTarget = self->HitFeedbackDialogAt(point);
			if (self->pressTarget >= 0) {
				self->EnsureAnimationTimer();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		if (self->ProtectDialogVisible()) {
			self->pressTarget = self->HitProtectDialogAt(point);
			if (self->pressTarget >= 0) {
				self->EnsureAnimationTimer();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		if (self->UpdateDialogVisible()) {
			self->pressTarget = self->HitUpdateDialogAt(point);
			if (self->pressTarget >= 0) {
				self->EnsureAnimationTimer();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		if (self->page == Page::Market && self->MarketDialogVisible()) {
			self->pressTarget = self->HitMarketDialogAt(point);
			if (self->pressTarget >= 0) {
				self->EnsureAnimationTimer();
				InvalidateRect(hwnd, nullptr, FALSE);
			}
			return 0;
		}
		self->focusTarget = -1;
		self->pressTarget = self->HitTargetAt(point);
		if (self->pressTarget >= 0) {
			self->EnsureAnimationTimer();
			InvalidateRect(hwnd, nullptr, FALSE);
		}
		return 0;
	}
	case WM_LBUTTONUP: {
		if (self->launchSplashActive) return 0;
		POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		self->PointToLogical(point);
		self->HandleClick(point);
		self->pressTarget = -1;
		self->EnsureAnimationTimer();
		return 0;
	}
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN:
		// 启动动画期间按任意键跳过。
		if (self->launchSplashActive) {
			self->FinishLaunchSplash();
			return 0;
		}
		// 许可协议是最高优先级模态弹窗：Tab 在同意/不同意之间转，回车或空格触发；
		// Esc 不当作不同意，退出必须有明确的一次点击或 Enter，避免误按直接关程序。
		if (self->AgreementDialogVisible()) {
			if (wParam == VK_TAB) {
				self->MoveFocus((GetKeyState(VK_SHIFT) & 0x8000) != 0);
				return 0;
			}
			if (wParam == VK_RETURN || wParam == VK_SPACE) self->ActivateFocus();
			return 0;
		}
		if (self->AppPromptVisible()) {
			if (wParam == VK_TAB) {
				self->MoveFocus((GetKeyState(VK_SHIFT) & 0x8000) != 0);
				return 0;
			}
			if (wParam == VK_RETURN || wParam == VK_SPACE) self->ActivateFocus();
			else if (wParam == VK_ESCAPE) self->CloseAppPrompt();
			return 0;
		}
		if (self->NoticePopupVisible()) {
			if (wParam == VK_TAB) {
				self->MoveFocus((GetKeyState(VK_SHIFT) & 0x8000) != 0);
				return 0;
			}
			if (wParam == VK_RETURN || wParam == VK_SPACE) self->ActivateFocus();
			else if (wParam == VK_ESCAPE) self->CloseNoticePopup();
			return 0;
		}
		// 进程选择器是模态的：上下选行、回车执行、Esc 取消，其余按键全吃掉。
		if (self->ProcessPickerVisible()) {
			// Tab 在弹窗自己的按钮之间转 —— 原来被下面那句"全吃掉"一起吞了，
			// 键盘用户除了上下键没有别的出路。
			if (wParam == VK_TAB) {
				self->MoveFocus((GetKeyState(VK_SHIFT) & 0x8000) != 0);
				return 0;
			}
			self->HandleProcessPickerKey(message, wParam);
			return 0;
		}
		// 反馈弹窗里焦点一般在 EDIT 上，那边自己处理 Esc；这条是焦点
		// 停在按钮上时的兜底。
		if (self->FeedbackDialogVisible()) {
			if (wParam == VK_ESCAPE) {
				self->CloseFeedbackDialog();
				return 0;
			}
			if (wParam == VK_TAB) {
				// 焦点落在主窗口上，说明停在按钮那两站；站号接在输入框后面。
				const int from = self->focusTarget == kFeedbackSubmit ? 3 : 4;
				self->CycleFeedbackFocus(from, (GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1);
				return 0;
			}
			if (wParam == VK_RETURN || wParam == VK_SPACE) {
				if (self->focusTarget == kFeedbackSubmit) self->SubmitFeedback();
				else if (self->focusTarget == kFeedbackCancel) self->CloseFeedbackDialog();
				return 0;
			}
			return 0;
		}
		// 防护信息面板只有一个「关闭」，Esc 和回车都当关掉。
		if (self->ProtectDialogVisible()) {
			if (wParam == VK_ESCAPE || wParam == VK_RETURN || wParam == VK_SPACE) {
				self->CloseProtectDialog();
				return 0;
			}
			if (wParam == VK_TAB) {
				self->MoveFocus((GetKeyState(VK_SHIFT) & 0x8000) != 0);
				return 0;
			}
			return 0;
		}
		// 录制快捷键时，主键先归这里，别让 DefWindowProc 抢去（Alt 会拉系统菜单）。
		if (self->hotkeyCaptureIndex >= 0) {
			self->HandleHotkeyKey(static_cast<UINT>(wParam));
			return 0;
		}
		// 弹窗上的 Esc：等同关掉/取消，不让它去清焦点环。
		if (self->UpdateDialogVisible() && wParam == VK_ESCAPE) {
			if (self->updateDialog.mode == UpdateDialogMode::Confirm) {
				self->CloseUpdateDialog();
				self->ShowFastTip(L"已取消更新");
			}
			else if (self->updateDialog.mode == UpdateDialogMode::Failed) {
				self->CloseUpdateDialog();
			}
			return 0;
		}
		// 应用市场弹窗（授权 / 上传 / 评价）：Esc 关、Tab 换按钮、回车触发。
		if (self->page == Page::Market && self->MarketDialogVisible()) {
			if (wParam == VK_ESCAPE) {
				if (self->marketAuthOpen) self->DenyMarketAuth();
				else if (self->marketReviewOpen) self->CloseMarketReviewDialog();
				else self->CloseMarketUploadDialog();
				return 0;
			}
			if (wParam == VK_TAB) {
				self->MoveFocus((GetKeyState(VK_SHIFT) & 0x8000) != 0);
				return 0;
			}
			if (wParam == VK_RETURN || wParam == VK_SPACE) {
				self->ActivateFocus();
				return 0;
			}
			return 0;
		}
		// 键盘操作：Tab 走焦点，Enter/Space 触发，Esc 取消。
		if (wParam == VK_TAB) {
			self->MoveFocus((GetKeyState(VK_SHIFT) & 0x8000) != 0);
			return 0;
		}
		if ((wParam == VK_RETURN || wParam == VK_SPACE) && self->ActivateFocus()) {
			return 0;
		}
		if (wParam == VK_ESCAPE && self->focusTarget >= 0) {
			self->focusTarget = -1;
			InvalidateRect(hwnd, nullptr, FALSE);
			return 0;
		}
		break;
	case WM_CHAR:
		if (self->launchSplashActive) return 0;
		if (self->AgreementDialogVisible() || self->AppPromptVisible() || self->NoticePopupVisible()) return 0;
		// 搜索框是自绘的，没有原生 EDIT 帮忙收字符，只能在这里取。
		if (self->ProcessPickerVisible()) {
			self->HandleProcessPickerKey(message, wParam);
			return 0;
		}
		break;
	case WM_KILLFOCUS:
		if (self->hotkeyCaptureIndex >= 0) {
			self->hotkeyCaptureIndex = -1;
			InvalidateRect(hwnd, nullptr, FALSE);
		}
		break;
	case WM_TIMER: self->OnWmTimer(wParam); return 0;
	case WM_SPLASH_FINISHED: self->OnLaunchSplashFinished(); return 0;
	case WM_COMMAND: self->OnWmCommand(wParam); return 0;
	case WM_DRAWITEM: {
		auto item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
		if (item && ((item->CtlID >= IDC_NET_DETECT_PORT && item->CtlID <= IDC_NET_SCAN) || item->CtlID == IDC_NET_TEACHER ||
			(item->CtlID >= IDC_TEACHER_REFRESH && item->CtlID <= IDC_TEACHER_REBOOT) || item->CtlID == IDC_TEACHER_VIEW || item->CtlID == IDC_TEACHER_CHAT_SEND)) {
			DrawNativeButton(item, self->controlFont, self->darkMode, CardSurfaceColor(self->darkMode),
				NativeButtonHoverMap()[item->hwndItem]);
			return TRUE;
		}
		break;
	}
	case WM_CTLCOLOREDIT:
	case WM_CTLCOLORLISTBOX:
	// STATIC 也要接管，否则教师端宿主框（WS_EX_CLIENTEDGE）会用系统灰
	// COLOR_BTNFACE 画底，把下面自绘的圆角卡片盖成一个灰方块。
	// BTN 同理：owner-draw 按钮在 WM_DRAWITEM 之前用这个画刷擦底，
	// 不接管就是 RGB(240,240,240)，深色卡片上按钮四角会露出白边。
	case WM_CTLCOLORBTN:
	case WM_CTLCOLORSTATIC: {
		HDC controlDc = reinterpret_cast<HDC>(wParam);
		// 高级配置页的输入框要跟自绘的圆角框同色，否则控件那块方底色会顶出来。
		const int controlId = GetDlgCtrlID(reinterpret_cast<HWND>(lParam));
		if (controlId == kFeedbackDescEdit || controlId == kFeedbackReproEdit ||
			controlId == kFeedbackContactEdit || controlId == kChatNameEdit ||
			controlId == kChatPassEdit || controlId == kChatInputEdit ||
			controlId == kUpNameEdit || controlId == kUpVersionEdit ||
			controlId == kUpSummaryEdit || controlId == kUpDescEdit ||
			controlId == kUpExeEdit || controlId == kMarketReviewEdit) {
			SetTextColor(controlDc, self->darkMode ? RGB(232, 238, 235) : RGB(26, 30, 28));
			SetBkColor(controlDc, self->darkMode ? RGB(38, 45, 42) : RGB(243, 247, 245));
			if (!self->feedbackFieldBrush) break;
			return reinterpret_cast<LRESULT>(self->feedbackFieldBrush);
		}
		if (controlId == kProcessPickerSearch) {
			// 搜索框的方底色必须和自绘的圆角填充一模一样，否则圆角里会露出一个白/灰方块。
			SetTextColor(controlDc, self->darkMode ? RGB(232, 238, 235) : RGB(26, 30, 28));
			SetBkColor(controlDc, self->darkMode ? RGB(26, 33, 30) : RGB(255, 255, 255));
			if (!self->processPickerFieldBrush) break;
			return reinterpret_cast<LRESULT>(self->processPickerFieldBrush);
		}
		if (controlId == IDC_ADV_INTERVAL) {
			SetTextColor(controlDc, self->darkMode ? RGB(222, 230, 226) : RGB(35, 42, 39));
			SetBkColor(controlDc, self->darkMode ? RGB(26, 33, 30) : RGB(255, 255, 255));
			if (!self->advancedFieldBrush) break;
			return reinterpret_cast<LRESULT>(self->advancedFieldBrush);
		}
		SetTextColor(controlDc, self->darkMode ? RGB(222, 230, 226) : RGB(35, 42, 39));
		SetBkColor(controlDc, self->darkMode ? RGB(38, 45, 42) : RGB(255, 255, 255));
		if (!self->controlSurfaceBrush) break;
		return reinterpret_cast<LRESULT>(self->controlSurfaceBrush);
	}
	case WM_COPYDATA: {
		auto data = reinterpret_cast<PCOPYDATASTRUCT>(lParam);
		if (!data || !data->lpData || data->cbData < sizeof(wchar_t)) return FALSE;
		wchar_t messageBuffer[256]{};
		const size_t sourceChars = data->cbData / sizeof(wchar_t);
		const size_t copyChars = std::min(sourceChars, _countof(messageBuffer) - 1);
		memcpy(messageBuffer, data->lpData, copyChars * sizeof(wchar_t));
		messageBuffer[copyChars] = L'\0';
		if (self->currentWorker) self->currentWorker->HandleMessageFromVirus(messageBuffer);
		return TRUE;
	}
	case WM_HOTKEY: self->OnWmHotKey(wParam); return 0;
	case WM_USER: self->OnWmUser(wParam, lParam); return 0;
	case WM_NATIVE_REFRESH: InvalidateRect(hwnd, nullptr, FALSE); return 0;
	case WM_RUN_ON_UI: self->DrainUiTasks(); return 0;
	case WM_UPDATE_DOWNLOAD_STATE:
		self->OnUpdateDownloadState(wParam, lParam);
		return 0;
	case WM_JUP_DOWNLOAD_PROGRESS:
		// 下载子进程发来的真实进度。跨进程消息，wParam/lParam 里只有数值。
		self->OnChildDownloadProgress(wParam, lParam);
		return 0;
	case WM_UPDATE_PROBE_DONE: {
		// 探测线程把结果投回来了。上下文由本线程负责释放。
		UpdateProbeContext* context = reinterpret_cast<UpdateProbeContext*>(lParam);
		if (context) {
			self->FinishUpdateProbe(*context);
			delete context;
		}
		return 0;
	}
	case WM_TEACHER_LAUNCH_DONE: {
		// 教师端启动线程把结果投回来了。上下文由本线程负责释放。
		TeacherLaunchContext* context = reinterpret_cast<TeacherLaunchContext*>(lParam);
		if (context) {
			self->FinishEmbeddedTeacherLaunch(*context);
			delete context;
		}
		return 0;
	}
	case WM_BLOCKED_INJECTED_INPUT: {
		InterlockedExchange(&inputGuardNoticePending, 0);
		// 以前这里是 MessageBox：模态、必须点掉，脚本反复注入时能叠出一屏对话框，
		// 挡住的还正好是本程序窗口，越拦越没法操作。改成底部那条提示，
		// 看一眼就知道被拦了，不打断手上的事。
		self->ShowFastTip(wParam
			? L"已拦截针对本程序窗口的模拟鼠标点击"
			: L"已拦截针对本程序窗口的模拟键盘输入");
		return 0;
	}
	case WM_MY_GET_SM_TICP_PORT_FINISH:
		if (wParam == NOT_FOUND_JY_PORT) self->AppendNetworkResult(L"\u672a\u627e\u5230 StudentMain \u8fdb\u7a0b");
		else if (wParam == FAILED_FOUND_JY_PORT) self->AppendNetworkResult(L"\u83b7\u53d6 TCP \u7aef\u53e3\u5931\u8d25");
		else {
			wchar_t port[16]{};
			swprintf_s(port, L"%u", static_cast<unsigned int>(wParam));
			SetWindowTextW(GetDlgItem(hwnd, IDC_NET_PORT), port);
			self->AppendNetworkResult(L"\u5df2\u68c0\u6d4b\u5230 StudentMain \u7aef\u53e3");
		}
		return 0;
	case WM_MY_SEND_ADD_RESULT: {
		auto result = reinterpret_cast<std::wstring*>(wParam);
		if (result) { self->AppendNetworkResult(result->c_str()); delete result; }
		return 0;
	}
	case WM_MY_SCAN_IP_ADD: {
		auto data = reinterpret_cast<JyNetworkIP*>(wParam);
		if (data) {
			std::wstring line = data->ipAddress;
			if (!data->hostName.empty()) line += L"  \u00b7  " + data->hostName;
			self->AppendNetworkResult(line.c_str());
			delete data;
		}
		return 0;
	}
	case WM_MY_SCAN_IP_FINISH: self->AppendNetworkResult(L"\u5c40\u57df\u7f51\u626b\u63cf\u5b8c\u6210"); return 0;
	case WM_QUERYENDSESSION: {
		// 只要不是电源菜单发起的关机，一律投否决票 —— 极域远程关机、别的程序
		// 调 ExitWindowsEx 都会走到这里。返回 FALSE 之后系统会撤掉这次关机，
		// 并在关机界面上显示下面这句原因。ENDSESSION_CRITICAL 是系统自己
		// 要关（更新重启之类），拦也拦不住，别白拦。
		//
		// 这一层只能挡住**没带 EWX_FORCE** 的关机。教师端的关机基本都带 force，
		// 那时系统照样结束进程、照样关 —— 2026-11-21 那次「拦截没成功」就是这个
		// 原因：日志里有 Blocked，机器还是关了。真正拦住的是 Hooks 里在
		// ExitWindowsEx / InitiateSystemShutdownEx 上做的那组（blockShutdown）。
		// 这里保留，是因为开始菜单、计划任务这些走的是正常协商路径。
		if (self->allowShutdown || (lParam & ENDSESSION_CRITICAL) != 0) return TRUE;
		ShutdownBlockReasonCreate(hwnd, L"Dzjs Trainer \u5df2\u62e6\u622a\u672c\u6b21\u5173\u673a\u8bf7\u6c42");
		// InitiateSystemShutdownEx 起的关机可以用 AbortSystemShutdown 撤掉；
		// 对普通 ExitWindowsEx 会报「没有正在进行的关机」，无害。
		AbortSystemShutdownW(nullptr);
		PostMessageW(hwnd, WM_MY_SHUTDOWN_BLOCKED, (lParam & ENDSESSION_LOGOFF) ? 1 : 0, 0);
		return FALSE;
	}
	case WM_ENDSESSION:
		// wParam 为 FALSE 表示关机被取消了，原因文本要跟着撤掉，否则下次
		// 关机屏幕上会挂一句过期的话。
		if (!wParam) ShutdownBlockReasonDestroy(hwnd);
		return 0;
	case WM_MY_FEEDBACK_DONE:
		self->OnFeedbackSubmitted();
		return 0;
	case WM_SPONSORS_DONE: {
		// 线程把结果连上下文一起投回来，这里负责释放。
		SponsorFetchContext* context = reinterpret_cast<SponsorFetchContext*>(lParam);
		if (context) {
			self->FinishSponsorRefresh(context->ok, context->body, context->error);
			delete context;
		}
		return 0;
	}
	case WM_CHANGELOG_DONE: {
		ChangelogFetchContext* context = reinterpret_cast<ChangelogFetchContext*>(lParam);
		if (context) {
			self->FinishChangelogFetch(context->ok, context->body, context->error);
			delete context;
		}
		return 0;
	}
	case WM_DRIVER_SCAN_DONE: {
		// 扫描线程把结果整包投回来，由 UI 线程接管并释放。
		DmScanResult* result = reinterpret_cast<DmScanResult*>(lParam);
		self->FinishDriverScan(result);
		return 0;
	}
	case WM_DRIVER_UNLOAD_DONE: {
		DmUnloadResult* result = reinterpret_cast<DmUnloadResult*>(lParam);
		self->FinishDriverUnload(result);
		return 0;
	}
	case WM_DRIVER_FORCE_DONE: {
		DmForceResult* result = reinterpret_cast<DmForceResult*>(lParam);
		self->FinishDriverForce(result);
		return 0;
	}
	case WM_CHAT_DONE: {
		ChatApiContext* context = reinterpret_cast<ChatApiContext*>(lParam);
		if (context) {
			self->FinishChatRequest(context->op, context->epoch, context->ok,
				context->response, context->error);
			delete context;
		}
		return 0;
	}
	case WM_MARKET_DONE: {
		MarketApiContext* context = reinterpret_cast<MarketApiContext*>(lParam);
		if (context) {
			if (context->op == 1 || context->op == 3) {
				self->FinishMarketUpload(context->ok, context->response, context->error);
			}
			else if (context->op == 2) {
				self->FinishMarketReview(context->ok, context->response, context->error);
			}
			else {
				self->FinishMarketFetch(context->ok, context->response, context->error);
			}
			delete context;
		}
		return 0;
	}
	case WM_MARKET_DOWNLOAD_PROGRESS: {
		MarketDownloadContext* context = reinterpret_cast<MarketDownloadContext*>(lParam);
		if (context) {
			for (MainWindow::MarketApp& app : self->marketApps) {
				if (app.id == context->id) {
					app.percent = static_cast<int>(wParam);
					app.status = app.percent >= 0
						? (L"下载中 " + std::to_wstring(app.percent) + L"%")
						: std::wstring(L"正在下载…");
					InvalidateRect(hwnd, nullptr, FALSE);
					break;
				}
			}
		}
		return 0;
	}
	case WM_MARKET_DOWNLOAD_DONE: {
		MarketDownloadContext* context = reinterpret_cast<MarketDownloadContext*>(lParam);
		if (context) {
			self->FinishMarketDownload(context->id, context->ok, context->error);
			delete context;
		}
		return 0;
	}
	case WM_NOTICE_DONE: {
		NoticeApiContext* context = reinterpret_cast<NoticeApiContext*>(lParam);
		if (context) {
			self->FinishNoticeFetch(context->ok, context->response, context->error);
			delete context;
		}
		return 0;
	}
	case WM_MY_SHUTDOWN_BLOCKED: {
		const bool logoff = wParam != 0;
		if (self->currentLogger) {
			self->currentLogger->LogWarn(logoff ? L"Blocked a logoff request from another process"
				: L"Blocked a shutdown/restart request from another process");
		}
		if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
		SetForegroundWindow(hwnd);
		self->ShowFastTip(logoff ? L"\u5df2\u62e6\u622a\u6ce8\u9500\u8bf7\u6c42\uff1b\u8981\u6ce8\u9500\u8bf7\u5148\u9000\u51fa Dzjs Trainer"
			: L"\u5df2\u62e6\u622a\u5173\u673a\u8bf7\u6c42\uff1b\u8981\u5173\u673a\u8bf7\u7528 \u7535\u6e90\u63a7\u5236");
		return 0;
	}
	case WM_CLOSE:
		if (!self->closeButtonClickPending) return 0;
		self->closeButtonClickPending = false;
		ShowWindow(hwnd, SW_HIDE);
		if (!self->hideTipShowed) {
		self->ShowTrayBalloon(L"Dzjs Trainer", L"\u7a0b\u5e8f\u5df2\u7f29\u5c0f\u5230\u901a\u77e5\u533a\u57df\uff0c\u53cc\u51fb\u56fe\u6807\u53ef\u6062\u590d\u3002");
			self->hideTipShowed = true;
		}
		return 0;
	case WM_DESTROY: self->OnWmDestroy(); return 0;
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

void MainWindow::ReleaseBackBuffer()
{
	// Bitmap 只是包住 DIB 的内存，必须先于 DIB 释放，否则析构时会碰到已回收的像素。
	delete backBuffer;
	backBuffer = nullptr;
	if (backBufferDc) {
		if (backBufferPreviousBitmap) SelectObject(backBufferDc, backBufferPreviousBitmap);
		backBufferPreviousBitmap = nullptr;
		DeleteDC(backBufferDc);
		backBufferDc = nullptr;
	}
	if (backBufferDib) {
		DeleteObject(backBufferDib);
		backBufferDib = nullptr;
	}
	backBufferBits = nullptr;
	backBufferWidth = 0;
	backBufferHeight = 0;
}

bool MainWindow::EnsureBackBuffer(int width, int height)
{
	if (backBuffer && backBufferWidth == width && backBufferHeight == height) return true;
	ReleaseBackBuffer();
	BITMAPINFO info{};
	info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	info.bmiHeader.biWidth = width;
	info.bmiHeader.biHeight = -height; // 负值 = 自上而下，行序与 GDI+ 一致
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;
	HDC screen = GetDC(nullptr);
	if (!screen) return false;
	backBufferDib = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &backBufferBits, nullptr, 0);
	backBufferDc = CreateCompatibleDC(screen);
	ReleaseDC(nullptr, screen);
	if (!backBufferDib || !backBufferDc || !backBufferBits) {
		ReleaseBackBuffer();
		return false;
	}
	backBufferPreviousBitmap = SelectObject(backBufferDc, backBufferDib);
	backBuffer = new Bitmap(width, height, width * 4, PixelFormat32bppPARGB,
		static_cast<BYTE*>(backBufferBits));
	if (backBuffer->GetLastStatus() != Ok) {
		ReleaseBackBuffer();
		return false;
	}
	backBufferWidth = width;
	backBufferHeight = height;
	return true;
}

// ---------------------------------------------------------------- 启动动画
// 主窗口首次显示时在窗口里播放一遍：左侧是图标分层滑入（卡片 → 五条斜带 →
// 橙花 → 手型 → 高光 → 回弹），右侧是品牌名、标语和开发者头像 / 名称。
// 时间轴、缓动和叠放顺序与 design/launch-animation/index.html 保持一致。

namespace {

struct SplashMatrix {
	float a, b, c, d, e, f;
};

SplashMatrix SplashMul(const SplashMatrix& l, const SplashMatrix& r)
{
	// 先应用 r 再应用 l，等价于 GDI+ 的 prepend。
	return {
		l.a * r.a + l.c * r.b,
		l.b * r.a + l.d * r.b,
		l.a * r.c + l.c * r.d,
		l.b * r.c + l.d * r.d,
		l.a * r.e + l.c * r.f + l.e,
		l.b * r.e + l.d * r.f + l.f,
	};
}

SplashMatrix SplashTranslate(float tx, float ty) { return { 1, 0, 0, 1, tx, ty }; }
SplashMatrix SplashScale(float scale) { return { scale, 0, 0, scale, 0, 0 }; }
SplashMatrix SplashRotate(float degrees)
{
	const float rad = degrees * 3.14159265358979f / 180.0f;
	const float c = cosf(rad), s = sinf(rad);
	return { c, s, -s, c, 0, 0 };
}
SplashMatrix SplashAround(float cx, float cy, const SplashMatrix& inner)
{
	return SplashMul(SplashTranslate(cx, cy), SplashMul(inner, SplashTranslate(-cx, -cy)));
}
PointF SplashApply(const SplashMatrix& m, float x, float y)
{
	return PointF(m.a * x + m.c * y + m.e, m.b * x + m.d * y + m.f);
}
void SplashSetMatrix(Graphics& g, const SplashMatrix& m, float uiScale = 1.0f)
{
	// Paint() 开头给整个 Graphics 设了 uiScale 的 ScaleTransform，这里用 SetTransform
	// 会把它顶掉，所以把 DPI 缩放并进矩阵里（坐标仍按逻辑像素）。
	Matrix matrix(m.a * uiScale, m.b * uiScale, m.c * uiScale, m.d * uiScale,
		m.e * uiScale, m.f * uiScale);
	g.SetTransform(&matrix);
}
void SplashSetIdentity(Graphics& g, float uiScale)
{
	SplashSetMatrix(g, SplashMatrix{ 1, 0, 0, 1, 0, 0 }, uiScale);
}

// CSS cubic-bezier(x1, y1, x2, y2)：先用二分反解时间参数，再算 y。
// y 允许超出 [0,1]（卡片那一下就是 y2 = 1.04 的回弹）。
float SplashBezier(float x1, float y1, float x2, float y2, float x)
{
	if (x <= 0.0f) return 0.0f;
	if (x >= 1.0f) return 1.0f;
	auto solveX = [x1, x2](float t) {
		const float u = 1.0f - t;
		return 3.0f * u * u * t * x1 + 3.0f * u * t * t * x2 + t * t * t;
	};
	float lo = 0.0f, hi = 1.0f, t = x;
	for (int i = 0; i < 26; ++i) {
		const float xt = solveX(t);
		if (fabsf(xt - x) < 0.00001f) break;
		if (xt < x) lo = t;
		else hi = t;
		t = (lo + hi) * 0.5f;
	}
	const float u = 1.0f - t;
	return 3.0f * u * u * t * y1 + 3.0f * u * t * t * y2 + t * t * t;
}
float SplashEaseOut(float x) { return SplashBezier(0.0f, 0.0f, 0.58f, 1.0f, x); }
float SplashProgress(double elapsed, double delay, double duration)
{
	if (elapsed <= delay) return 0.0f;
	if (elapsed >= delay + duration) return 1.0f;
	return static_cast<float>((elapsed - delay) / duration);
}
BYTE SplashByte(float value)
{
	if (value <= 0.0f) return 0;
	if (value >= 255.0f) return 255;
	return static_cast<BYTE>(lroundf(value));
}
Color SplashColor(BYTE r, BYTE g, BYTE b, float alpha01)
{
	return Color(SplashByte(alpha01 * 255.0f), r, g, b);
}

struct SplashAssets {
	std::unique_ptr<Bitmap> card;
	std::unique_ptr<Bitmap> flower;
	std::unique_ptr<Bitmap> hand;
	std::unique_ptr<Bitmap> avatar;
	std::unique_ptr<Bitmap> avatarMengyu;
	bool attempted = false;
};

SplashAssets& SplashAssetStore()
{
	static SplashAssets store;
	return store;
}

std::unique_ptr<Bitmap> LoadSplashPng(int resourceId)
{
	HINSTANCE instance = JTAppGetInstanceDirect();
	if (!instance) return nullptr;
	HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(resourceId), RT_RCDATA);
	if (!resource) return nullptr;
	const DWORD size = SizeofResource(instance, resource);
	HGLOBAL loaded = LoadResource(instance, resource);
	const void* data = loaded ? LockResource(loaded) : nullptr;
	if (!data || size == 0) return nullptr;
	IStream* stream = SHCreateMemStream(static_cast<const BYTE*>(data), size);
	if (!stream) return nullptr;
	std::unique_ptr<Bitmap> image(Bitmap::FromStream(stream));
	stream->Release();
	if (!image || image->GetLastStatus() != Ok) return nullptr;
	return image;
}

SplashAssets& EnsureSplashAssets()
{
	SplashAssets& assets = SplashAssetStore();
	if (assets.attempted) return assets;
	assets.attempted = true;
	assets.card = LoadSplashPng(154);
	assets.flower = LoadSplashPng(155);
	assets.hand = LoadSplashPng(156);
	assets.avatar = LoadSplashPng(157);
	assets.avatarMengyu = LoadSplashPng(158);
	return assets;
}

void SplashDrawSprite(Graphics& g, Bitmap* image, const SplashMatrix& matrix, float opacity,
	float uiScale)
{
	if (!image || opacity <= 0.002f) return;
	SplashSetMatrix(g, matrix, uiScale);
	const float alpha = (std::max)(0.0f, (std::min)(1.0f, opacity));
	const REAL w = static_cast<REAL>(image->GetWidth());
	const REAL h = static_cast<REAL>(image->GetHeight());
	if (alpha >= 0.998f) {
		g.DrawImage(image, RectF(0, 0, 256, 256), 0, 0, w, h, UnitPixel);
		return;
	}
	ColorMatrix colorMatrix;
	memset(&colorMatrix, 0, sizeof(colorMatrix));
	colorMatrix.m[0][0] = 1.0f;
	colorMatrix.m[1][1] = 1.0f;
	colorMatrix.m[2][2] = 1.0f;
	colorMatrix.m[3][3] = alpha;
	colorMatrix.m[4][4] = 1.0f;
	ImageAttributes attributes;
	attributes.SetColorMatrix(&colorMatrix);
	g.DrawImage(image, RectF(0, 0, 256, 256), 0, 0, w, h, UnitPixel, &attributes);
}

void SplashGlow(Graphics& g, float cx, float cy, float rx, float ry,
	BYTE r, BYTE gr, BYTE b, float alpha, float master, float uiScale)
{
	if (rx <= 0.5f || ry <= 0.5f || alpha <= 0.0f || master <= 0.0f) return;
	GraphicsPath path;
	path.AddEllipse(cx - rx, cy - ry, rx * 2.0f, ry * 2.0f);
	PathGradientBrush brush(&path);
	brush.SetCenterPoint(PointF(cx, cy));
	brush.SetCenterColor(Color(SplashByte(alpha * master * 255.0f), r, gr, b));
	Color surround[1] = { Color(0, r, gr, b) };
	int count = 1;
	brush.SetSurroundColors(surround, &count);
	SplashSetIdentity(g, uiScale);
	g.FillPath(&brush, &path);
}

void SplashText(Graphics& g, const wchar_t* value, float x, float y, float width, float height,
	float size, FontStyle style, BYTE r, BYTE gr, BYTE b, float opacity,
	float uiScale, StringAlignment align = StringAlignmentNear)
{
	if (opacity <= 0.002f) return;
	Font* font = ResolveTextFont(size, style);
	if (!font) return;
	SolidBrush brush(Color(SplashByte(opacity * 255.0f), r, gr, b));
	SplashSetIdentity(g, uiScale);
	g.DrawString(value ? value : L"", -1, font, RectF(x, y, width, height),
		ResolveTextFormat(align), &brush);
}

} // namespace

void ReleaseLaunchSplashAssets()
{
	SplashAssets& assets = SplashAssetStore();
	assets.card.reset();
	assets.flower.reset();
	assets.hand.reset();
	assets.avatar.reset();
	assets.avatarMengyu.reset();
	assets.attempted = false;
}

void MainWindow::PaintLaunchSplash(Graphics& g, int width, int height, float masterOpacity)
{
	if (width <= 0 || height <= 0) return;
	masterOpacity = (std::max)(0.0f, (std::min)(1.0f, masterOpacity));
	const double elapsed = static_cast<double>(GetTickCount64() - launchSplashStart);
	SplashAssets& assets = EnsureSplashAssets();
	SplashSetIdentity(g, uiScale);
	g.SetSmoothingMode(SmoothingModeAntiAlias);
	g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
	g.SetPixelOffsetMode(PixelOffsetModeHighQuality);

	// 深青底 + 三点柔光，和设计稿的舞台一致。淡出时整块按 masterOpacity 叠加。
	SolidBrush background(Color(SplashByte(masterOpacity * 255.0f), 11, 26, 24));
	g.FillRectangle(&background, 0.0f, 0.0f, static_cast<REAL>(width), static_cast<REAL>(height));
	const float vmax = static_cast<float>((std::max)(width, height));
	SplashGlow(g, width * 0.50f, height * 0.35f, vmax * 0.58f * 0.62f, vmax * 0.44f * 0.62f,
		49, 215, 125, 0.17f, masterOpacity, uiScale);
	SplashGlow(g, width * 0.80f, height * 0.84f, vmax * 0.44f * 0.62f, vmax * 0.36f * 0.62f,
		255, 153, 0, 0.12f, masterOpacity, uiScale);
	SplashGlow(g, width * 0.14f, height * 0.82f, vmax * 0.38f * 0.62f, vmax * 0.32f * 0.62f,
		49, 215, 125, 0.09f, masterOpacity, uiScale);

	// 版式：左边图标、右边品牌列，整体居中；窗口缩放时按逻辑尺寸重新排版。
	const float iconSize = (std::max)(120.0f, (std::min)(320.0f,
		(std::min)(width * 0.30f, height * 0.52f)));
	const float titleSize = (std::min)(46.0f, iconSize * 0.145f);
	const float taglineSize = (std::min)(18.0f, iconSize * 0.05625f);
	const float avatarSize = 48.0f;
	const float devRowGap = 12.0f;
	// 品牌列按最宽的一行（标题 “Dzjs Trainer”）留宽，整组才真正水平居中。
	const float brandWidth = 270.0f;
	const float gap = 54.0f;
	float groupX = (width - (iconSize + gap + brandWidth)) * 0.5f;
	if (groupX < 24.0f) groupX = 24.0f;
	const float iconX = groupX;
	const float iconY = (height - iconSize) * 0.5f;
	const float colX = iconX + iconSize + gap;
	const float titleBoxHeight = titleSize * 1.22f;
	const float taglineBoxHeight = taglineSize * 1.45f;
	// 开发者两行：头像 + 名称 + GitHub，上下各一位。
	const float devBlockHeight = avatarSize * 2.0f + devRowGap;
	const float blockHeight = titleBoxHeight + 6.0f + taglineBoxHeight + 34.0f + devBlockHeight;
	const float blockTop = (height - blockHeight) * 0.5f;
	const float titleY = blockTop;
	const float taglineY = titleY + titleBoxHeight + 6.0f;
	const float devY = taglineY + taglineBoxHeight + 34.0f;

	// 图标：局部坐标沿用 PSD 的 256×256，整体通过 base 矩阵缩放并应用收尾回弹。
	float iconPulse = 1.0f;
	{
		const float p = SplashProgress(elapsed, 2010, 560);
		if (p > 0.0f && p < 1.0f) {
			if (p <= 0.3f) {
				const float e = SplashBezier(0.42f, 0.0f, 1.0f, 1.0f, p / 0.3f);
				iconPulse = 1.0f + (0.955f - 1.0f) * e;
			} else if (p <= 0.68f) {
				const float e = SplashBezier(0.3f, 0.1f, 0.3f, 1.0f, (p - 0.3f) / 0.38f);
				iconPulse = 0.955f + (1.04f - 0.955f) * e;
			} else {
				const float e = SplashEaseOut((p - 0.68f) / 0.32f);
				iconPulse = 1.04f + (1.0f - 1.04f) * e;
			}
		}
	}
	const float iconScale = iconSize / 256.0f;
	SplashMatrix base = SplashMul(SplashTranslate(iconX, iconY), SplashScale(iconScale));
	base = SplashMul(base, SplashAround(128.0f, 128.0f, SplashScale(iconPulse)));

	// 1. 白色卡片从上方落下（带一点旋转和回弹）
	{
		const float p = SplashProgress(elapsed, 0, 620);
		const float e = SplashBezier(0.18f, 0.86f, 0.24f, 1.04f, p);
		const float opacity = p <= 0.5f
			? SplashBezier(0.18f, 0.86f, 0.24f, 1.04f, p / 0.5f) : 1.0f;
		const float ty = -58.0f * (1.0f - e);
		const float scale = 0.8f + 0.2f * e;
		const float rotation = -7.0f * (1.0f - e);
		const SplashMatrix local = SplashAround(128.0f, 128.0f,
			SplashMul(SplashTranslate(0.0f, ty), SplashMul(SplashScale(scale), SplashRotate(rotation))));
		SplashDrawSprite(g, assets.card.get(), SplashMul(base, local), opacity * masterOpacity, uiScale);
	}

	// 2/5. 斜带容器：内区圆角矩形（12,12 起 232×232，圆角 72）。
	// 五条斜带从各自最近的一侧滑入，高光再扫一遍；都被这个圆角窗口裁切。
	{
		const PointF corner0 = SplashApply(base, 12.0f, 12.0f);
		const PointF corner1 = SplashApply(base, 244.0f, 244.0f);
		const RectF innerRect(corner0.X, corner0.Y, corner1.X - corner0.X, corner1.Y - corner0.Y);
		const float innerRadius = 72.0f * iconScale * iconPulse;
		GraphicsPath innerPath;
		BuildRoundPath(innerPath, innerRect, innerRadius);
		const GraphicsState clipState = g.Save();
		SplashSetIdentity(g, uiScale);
		g.SetClip(&innerPath, CombineModeIntersect);

		static const struct { float cx, cy, length, width, angle; BYTE r, g, b; } bands[5] = {
			{ 53.0f, 43.0f, 211.2f, 71.9f, 140.34f, 50, 177, 108 },
			{ 86.5f, 121.5f, 338.7f, 115.3f, 140.24f, 49, 215, 125 },
			{ 141.5f, 158.5f, 338.7f, 115.3f, 140.24f, 84, 215, 49 },
			{ 176.5f, 215.5f, 338.7f, 115.3f, 140.24f, 204, 195, 51 },
			{ 224.0f, 269.5f, 412.5f, 140.3f, 140.33f, 255, 153, 0 },
		};
		const float PX = 0.6397f, PY = 0.7686f, DIST = 240.0f;
		for (int i = 0; i < 5; ++i) {
			const double delay = 230.0 + static_cast<double>(i) * 88.0;
			if (elapsed <= delay) continue;
			const float p = SplashProgress(elapsed, delay, 640.0);
			const float e = SplashBezier(0.2f, 0.82f, 0.22f, 1.0f, p);
			const float offset = (bands[i].cx - 128.0f) * PX + (bands[i].cy - 128.0f) * PY;
			const float dir = offset < 0.0f ? -1.0f : 1.0f;
			const float dx = dir * PX * DIST * (1.0f - e);
			const float dy = dir * PY * DIST * (1.0f - e);
			const SplashMatrix local = SplashAround(bands[i].cx, bands[i].cy,
				SplashMul(SplashTranslate(dx, dy), SplashRotate(bands[i].angle)));
			SplashSetMatrix(g, SplashMul(base, local), uiScale);
			SolidBrush brush(SplashColor(bands[i].r, bands[i].g, bands[i].b, masterOpacity));
			g.FillRectangle(&brush,
				bands[i].cx - bands[i].length * 0.5f, bands[i].cy - bands[i].width * 0.5f,
				bands[i].length, bands[i].width);
		}
		// 高光斜扫：一条 114° 的白色亮带从左扫到右。
		{
			const float p = SplashProgress(elapsed, 1640, 760);
			if (p > 0.0f && p < 1.0f) {
				const float e = SplashBezier(0.3f, 0.1f, 0.3f, 1.0f, p);
				const float sheenSize = 232.0f * 1.6f;
				const float tx = -1.25f * sheenSize + 2.5f * sheenSize * e;
				const float x0 = 12.0f - 232.0f * 0.3f + tx;
				const float y0 = 12.0f - 232.0f * 0.3f;
				SplashSetMatrix(g, base, uiScale);
				LinearGradientBrush sheen(RectF(x0, y0, sheenSize, sheenSize),
					Color(0, 255, 255, 255), Color(0, 255, 255, 255), 24.0f, FALSE);
				Color stops[5] = {
					SplashColor(255, 255, 255, 0.0f),
					SplashColor(255, 255, 255, 0.0f),
					SplashColor(255, 255, 255, 0.62f * masterOpacity),
					SplashColor(255, 255, 255, 0.0f),
					SplashColor(255, 255, 255, 0.0f),
				};
				REAL positions[5] = { 0.0f, 0.41f, 0.5f, 0.59f, 1.0f };
				sheen.SetInterpolationColors(stops, positions, 5);
				g.FillRectangle(&sheen, x0, y0, sheenSize, sheenSize);
			}
		}
		g.Restore(clipState);
	}

	// 3. 橙花从上方弹出，带一点回弹
	{
		const float p = SplashProgress(elapsed, 1120, 700);
		float ty = -72.0f, rotation = -30.0f, scale = 0.36f, opacity = 0.0f;
		if (p > 0.0f) {
			if (p <= 0.62f) {
				const float e = SplashBezier(0.2f, 0.9f, 0.3f, 1.0f, p / 0.62f);
				ty = -72.0f + (3.0f + 72.0f) * e;
				rotation = -30.0f + 34.0f * e;
				scale = 0.36f + (1.04f - 0.36f) * e;
				opacity = e;
			} else {
				const float e = SplashEaseOut((p - 0.62f) / 0.38f);
				ty = 3.0f * (1.0f - e);
				rotation = 4.0f * (1.0f - e);
				scale = 1.04f + (1.0f - 1.04f) * e;
				opacity = 1.0f;
			}
		}
		const SplashMatrix local = SplashAround(128.0f, 128.0f,
			SplashMul(SplashTranslate(0.0f, ty), SplashMul(SplashRotate(rotation), SplashScale(scale))));
		SplashDrawSprite(g, assets.flower.get(), SplashMul(base, local), opacity * masterOpacity, uiScale);
	}

	// 4. 手型从下方滑入，落到指花的位置
	{
		const float p = SplashProgress(elapsed, 1320, 720);
		float ty = 92.0f, scale = 0.86f, opacity = 0.0f;
		if (p > 0.0f) {
			if (p <= 0.66f) {
				const float e = SplashBezier(0.16f, 0.86f, 0.24f, 1.0f, p / 0.66f);
				ty = 92.0f + (-5.0f - 92.0f) * e;
				scale = 0.86f + (1.025f - 0.86f) * e;
				opacity = e;
			} else {
				const float e = SplashEaseOut((p - 0.66f) / 0.34f);
				ty = -5.0f + 5.0f * e;
				scale = 1.025f + (1.0f - 1.025f) * e;
				opacity = 1.0f;
			}
		}
		const SplashMatrix local = SplashAround(128.0f, 128.0f,
			SplashMul(SplashTranslate(0.0f, ty), SplashScale(scale)));
		SplashDrawSprite(g, assets.hand.get(), SplashMul(base, local), opacity * masterOpacity, uiScale);
	}

	// 收尾轮廓环：从图标边缘向外扩散淡出
	{
		const float p = SplashProgress(elapsed, 2040, 640);
		if (p > 0.0f && p < 1.0f) {
			const float e = SplashBezier(0.2f, 0.7f, 0.3f, 1.0f, p);
			const float scale = 0.94f + 0.4f * e;
			const float opacity = 0.75f * (1.0f - e) * masterOpacity;
			const SplashMatrix local = SplashAround(128.0f, 128.0f, SplashScale(scale));
			SplashSetMatrix(g, SplashMul(base, local), uiScale);
			Pen pen(SplashColor(255, 255, 255, opacity), 3.0f);
			GraphicsPath ripple;
			BuildRoundPath(ripple, RectF(1.5f, 1.5f, 253.0f, 253.0f), 76.5f);
			g.DrawPath(&pen, &ripple);
		}
	}

	// 右侧品牌列：标题 → 标语 → 开发者（头像 + 名称）
	{
		const float titleP = SplashProgress(elapsed, 1860, 520);
		const float titleE = SplashBezier(0.2f, 0.8f, 0.2f, 1.0f, titleP);
		SplashText(g, L"Dzjs Trainer", colX, titleY + (1.0f - titleE) * 14.0f, brandWidth + 60.0f,
			titleBoxHeight + 10.0f, titleSize, FontStyleBold, 238, 248, 245,
			titleE * masterOpacity, uiScale);

		const float tagP = SplashProgress(elapsed, 1940, 520);
		const float tagE = SplashBezier(0.2f, 0.8f, 0.2f, 1.0f, tagP);
		SplashText(g, L"开源最强的反电子教室软件", colX, taglineY + (1.0f - tagE) * 14.0f,
			brandWidth + 60.0f, taglineBoxHeight + 8.0f, taglineSize, FontStyleRegular, 158, 198, 190,
			tagE * masterOpacity, uiScale);

		// 开发者：维护者 云散皆星河在前、原作者 快乐的梦鱼在后，各占一行。
		const struct {
			Bitmap* avatar;
			const wchar_t* name;
			const wchar_t* handle;
			double delay;
		} developers[2] = {
			{ assets.avatar.get(), L"云散皆星河", L"GitHub · yunsjxh", 2040.0 },
			{ assets.avatarMengyu.get(), L"快乐的梦鱼", L"GitHub · imengyu", 2120.0 },
		};
		const float devTextX = colX + avatarSize + 14.0f;
		for (int i = 0; i < 2; ++i) {
			const float rowY = devY + static_cast<float>(i) * (avatarSize + devRowGap);
			const float devP = SplashProgress(elapsed, developers[i].delay, 520);
			const float devE = SplashBezier(0.2f, 0.8f, 0.2f, 1.0f, devP);
			const float devRise = (1.0f - devE) * 14.0f;
			const float devOpacity = devE * masterOpacity;
			if (devOpacity <= 0.002f) continue;
			if (developers[i].avatar) {
				SplashSetMatrix(g, SplashTranslate(colX, rowY + devRise), uiScale);
				ColorMatrix colorMatrix;
				memset(&colorMatrix, 0, sizeof(colorMatrix));
				colorMatrix.m[0][0] = 1.0f;
				colorMatrix.m[1][1] = 1.0f;
				colorMatrix.m[2][2] = 1.0f;
				colorMatrix.m[3][3] = devOpacity;
				colorMatrix.m[4][4] = 1.0f;
				ImageAttributes attributes;
				attributes.SetColorMatrix(&colorMatrix);
				const REAL avatarSource = static_cast<REAL>(developers[i].avatar->GetWidth());
				g.DrawImage(developers[i].avatar, RectF(0, 0, avatarSize, avatarSize),
					0, 0, avatarSource, avatarSource, UnitPixel, &attributes);
				SplashSetIdentity(g, uiScale);
				Pen ring(SplashColor(255, 255, 255, 0.26f * devOpacity), 1.5f);
				g.DrawEllipse(&ring, colX + 0.75f, rowY + devRise + 0.75f,
					avatarSize - 1.5f, avatarSize - 1.5f);
			}
			SplashText(g, developers[i].name, devTextX, rowY + 2.0f + devRise, 240.0f, 25.0f,
				16.5f, FontStyleBold, 238, 248, 245, devOpacity, uiScale);
			SplashText(g, developers[i].handle, devTextX, rowY + 25.0f + devRise, 240.0f, 19.0f,
				12.0f, FontStyleRegular, 130, 164, 157, devOpacity, uiScale);
		}
	}

	// 跳过提示
	{
		const float hintP = SplashProgress(elapsed, 650, 420);
		SplashText(g, L"点击或按任意键跳过", width - 236.0f, height - 34.0f, 210.0f, 20.0f,
			11.0f, FontStyleRegular, 130, 164, 157, hintP * 0.55f * masterOpacity, uiScale,
			StringAlignmentFar);
	}
	g.ResetTransform();
}

void MainWindow::Paint()
{
	static LARGE_INTEGER frequency{};
	if (frequency.QuadPart == 0) QueryPerformanceFrequency(&frequency);
	LARGE_INTEGER paintStarted{};
	QueryPerformanceCounter(&paintStarted);
	PAINTSTRUCT ps{};
	HDC dc = BeginPaint(_hWnd, &ps);
	{
		const ULONGLONG now = GetTickCount64();
		if (lastPaintTick != 0) {
			const double delta = static_cast<double>(now - lastPaintTick) / 1000.0;
			frameDelta = (std::max)(0.001, (std::min)(0.05, delta));
		}
		lastPaintTick = now;
	}
	RECT client{};
	GetClientRect(_hWnd, &client);
	// 位图按物理像素建，绘制坐标按逻辑像素给，两者之间只差这一次 ScaleTransform。
	// 于是所有 Paint* 里的硬编码数字不用改，125% / 150% 下自动等比放大。
	const int pixelWidth = client.right;
	const int pixelHeight = client.bottom;
	if (pixelWidth <= 0 || pixelHeight <= 0 || !EnsureBackBuffer(pixelWidth, pixelHeight)) {
		EndPaint(_hWnd, &ps);
		return;
	}
	Graphics g(backBuffer);
	g.SetSmoothingMode(SmoothingModeAntiAlias);
	// ClearType assumes an opaque target; the ARGB back buffer needs alpha-safe antialiasing.
	g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
	// 三层表面明度：侧栏 (226,234,230) 低于 画布 (237,242,239) 低于 卡片 (255,255,255)。
	// 原来画布 (246,248,246) 与白卡只差 9 级，卡片完全浮不起来。
	g.Clear(C(darkMode, 237, 242, 239, 15, 18, 17));
	if (fabsf(uiScale - 1.0f) > 0.001f) g.ScaleTransform(uiScale, uiScale);
	const int width = ToLogical(pixelWidth);
	const int height = ToLogical(pixelHeight);

	bool splashThisFrame = false;
	double splashElapsed = 0.0;
	if (launchSplashActive) {
		splashElapsed = static_cast<double>(GetTickCount64() - launchSplashStart);
		if (splashElapsed >= static_cast<double>(kLaunchSplashTotalMs)) {
			launchSplashActive = false;
			// 启动画面恰好在绘制期间走完：弹窗不能从 WM_PAINT 里同步开，
			// 投递回去，等这一帧画完再问协议 / 弹公告。
			PostMessageW(_hWnd, WM_SPLASH_FINISHED, 0, 0);
		} else {
			splashThisFrame = true;
		}
	}
	// 启动动画占满整窗时不先画主界面；只有最后淡出那几百毫秒才把主界面垫在
	// 下面，动画淡完直接露出正常页面。
	const bool splashOnly = splashThisFrame &&
		splashElapsed < static_cast<double>(kLaunchSplashTotalMs - kLaunchSplashFadeMs);
	if (!splashOnly) {
		PaintNavigation(g, height);
		PaintHeader(g, width);
		const double easedMotion = 1.0 - pow(1.0 - pageMotion, 4.0);
		const int offset = static_cast<int>((1.0 - easedMotion) * 22.0);
		switch (page) {
		case Page::Overview: PaintOverview(g, width, height, offset); break;
		case Page::Protection: PaintProtection(g, width, height, offset); break;
		case Page::Replacement: PaintProtection(g, width, height, offset); break;
		case Page::Advanced: PaintAdvanced(g, width, height, offset); break;
		case Page::Network: PaintNetwork(g, width, height, offset); break;
		case Page::Repair: PaintRepair(g, width, height, offset); break;
		case Page::DriverMgr: PaintDrivers(g, width, height, offset); break;
		case Page::Logs: PaintLogs(g, width, height, offset); break;
		case Page::About: PaintAbout(g, width, height, offset); break;
		case Page::Community: PaintCommunity(g, width, height, offset); break;
		case Page::Sponsors: PaintSponsors(g, width, height, offset); break;
		case Page::Chat: PaintChat(g, width, height, offset); break;
		case Page::Market: PaintMarket(g, width, height, offset); break;
		case Page::Notice: PaintNotice(g, width, height, offset); break;
		case Page::Injection: PaintInjection(g, width, height, offset); break;
		}
		// 键盘焦点环。只在 Tab 导航时出现，鼠标点击会清掉。
		// 更新弹窗有自己的一套焦点环（画在卡片里），这里跳过，免得环被卡片盖住。
		if (focusTarget >= 0 && !ModalDialogVisible()) {
			RECT focusRect{};
			if (TargetRect(focusTarget, &focusRect)) {
				const RectF ring(static_cast<REAL>(focusRect.left) - 3.0f, static_cast<REAL>(focusRect.top) - 3.0f,
					static_cast<REAL>(focusRect.right - focusRect.left) + 6.0f,
					static_cast<REAL>(focusRect.bottom - focusRect.top) + 6.0f);
				const float ringRadius = (std::min)(ring.Height / 2.0f, 20.0f);
				StrokeRound(g, ring, ringRadius, C(darkMode, 0, 107, 95, 130, 213, 199), 2.0f);
			}
		}
		PaintToast(g, width, height);
		// 弹窗画在最后：提示条、页面内容、焦点环都得在它下面。
		PaintUpdateDialog(g, width, height);
		PaintProtectDialog(g, width, height);
		PaintFeedbackDialog(g, width, height);
		PaintProcessPicker(g, width, height);
		PaintMarketDialog(g, width, height);
		// 新一套自绘弹窗：公告提示 → 通用提示/确认 → 许可协议（优先级从低到高）。
		PaintNoticePopup(g, width, height);
		PaintAppPrompt(g, width, height);
		PaintAgreementDialog(g, width, height);
	}
	if (splashThisFrame) {
		float master = 1.0f;
		if (!splashOnly) {
			const double fadeLeft = static_cast<double>(kLaunchSplashTotalMs) - splashElapsed;
			master = static_cast<float>(fadeLeft / static_cast<double>(kLaunchSplashFadeMs));
			master = (std::max)(0.0f, (std::min)(1.0f, master));
		}
		PaintLaunchSplash(g, width, height, master);
	}
	// 直接 BitBlt 到窗口 DC：比 Graphics::DrawImage 快约 45 倍。
	// BeginPaint 拿到的 DC 已经按更新区裁剪，被子控件挡住的部分不会覆盖。
	BitBlt(dc, 0, 0, pixelWidth, pixelHeight, backBufferDc, 0, 0, SRCCOPY);
	EndPaint(_hWnd, &ps);
	LARGE_INTEGER paintEnded{};
	QueryPerformanceCounter(&paintEnded);
	LogPaintDuration(static_cast<double>(paintEnded.QuadPart - paintStarted.QuadPart) * 1000.0 /
		static_cast<double>(frequency.QuadPart));
}

void MainWindow::LogPaintDuration(double milliseconds)
{
	// 只在连续动画（悬停渐变、翻页）期间才有参考价值，所以按帧数汇总，
	// 每 300 帧输出一行，平时几乎不会写日志。
	static double totalMs = 0.0;
	static double worstMs = 0.0;
	static int frames = 0;
	totalMs += milliseconds;
	if (milliseconds > worstMs) worstMs = milliseconds;
	if (++frames < 300) return;
	if (currentLogger) {
		currentLogger->LogInfo(L"UI 帧耗时：平均 %.2f ms / 最慢 %.2f ms（%d 帧）",
			totalMs / frames, worstMs, frames);
	}
	totalMs = 0.0;
	worstMs = 0.0;
	frames = 0;
}

namespace {
// 侧栏品牌块直接画程序图标本身（IDI_APP 就是 exe 里那个 DzjsTrainerLogo.ico）。
// 原来是自己拼的渐变方块加字母 J，跟任务栏、文件关联图标都对不上。
// 取 128 那一帧做缓存：100% 下缩到 44、150% 下放大到 66，两个方向都够用。
Bitmap* SharedAppIcon()
{
	static Bitmap* cached = nullptr;
	static bool resolved = false;
	if (resolved) return cached;
	resolved = true;
	HICON icon = static_cast<HICON>(LoadImageW(JTAppGetInstanceDirect(), MAKEINTRESOURCEW(IDI_APP),
		IMAGE_ICON, 128, 128, LR_DEFAULTCOLOR));
	if (icon == nullptr) return nullptr;
	cached = Bitmap::FromHICON(icon);
	DestroyIcon(icon);
	if (cached == nullptr || cached->GetLastStatus() != Ok) {
		delete cached;
		cached = nullptr;
	}
	return cached;
}
}

void MainWindow::PaintNavigation(Graphics& g, int height)
{
	const bool d = darkMode;
	SolidBrush side(C(d, 226, 234, 230, 24, 29, 27));
	g.FillRectangle(&side, 0, 0, 220, height);

	{
		Bitmap* appIcon = SharedAppIcon();
		if (appIcon != nullptr) {
			// 图标自带圆角与透明边，直接贴过去就好；插值调高一点，
			// 44 逻辑像素下边缘才不会出现台阶。
			g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
			g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
			g.DrawImage(appIcon, RectF(20, 18, 44, 44), 0, 0,
				static_cast<REAL>(appIcon->GetWidth()), static_cast<REAL>(appIcon->GetHeight()), UnitPixel);
			g.SetInterpolationMode(InterpolationModeDefault);
			g.SetPixelOffsetMode(PixelOffsetModeDefault);
		} else {
			// 资源读不到时的退路，保持以前的样子，不至于开天窗。
			LinearGradientBrush logoBrush(PointF(20.0f, 18.0f), PointF(64.0f, 62.0f),
				C(d, 0, 133, 117, 148, 233, 219), C(d, 0, 76, 67, 100, 186, 173));
			FillRound(g, RectF(20, 18, 44, 44), 12, logoBrush);
			Text(g, L"J", 20, 24, 44, 32, 21, FontStyleBold, C(d, 255, 255, 255, 0, 55, 49), StringAlignmentCenter);
		}
	}
	Text(g, L"Dzjs Trainer", 76, 21, 128, 24, 15, FontStyleBold, C(d, 26, 29, 28, 226, 232, 229));
	Text(g, L"\u8bbe\u5907\u9632\u62a4\u4e2d\u5fc3", 76, 44, 128, 18, 11, FontStyleRegular, C(d, 67, 72, 70, 191, 200, 196));

	// 15 项分两组：前 9 项功能页，后 6 项社区与帮助，中间留分组标题的位置。
	// 步进跟着窗口高度收，760 高时约 33 / 31，最后一项仍停在左下角状态卡上面。
	constexpr int kNavGroup2Start = 9;
	constexpr float kNavGroupGap = 32.0f;
	const float step = (std::min)(42.0f,
		(static_cast<float>(height) - 240.0f - kNavGroupGap) / static_cast<float>(kNavCount));
	const float itemH = (std::min)(38.0f, step - 2.0f);
	auto navY = [step](float index) -> float {
		if (index < static_cast<float>(kNavGroup2Start)) return 110.0f + index * step;
		return 110.0f + static_cast<float>(kNavGroup2Start) * step + kNavGroupGap +
			(index - static_cast<float>(kNavGroup2Start)) * step;
	};
	const Color groupColor = C(d, 91, 97, 94, 164, 174, 169);
	Text(g, L"\u5de5\u4f5c\u533a", 24, 94, 150, 18, 11, FontStyleBold, groupColor);
	Text(g, L"\u793e\u533a", 24, navY(static_cast<float>(kNavGroup2Start)) - 22.0f, 150, 18, 11,
		FontStyleBold, groupColor);
	const int navIcons[] = { 0, 1, 5, 6, 6, 0, 3, 16, 15, 19, 17, 18, 14, 13, 6 };
	static_assert(sizeof(navIcons) / sizeof(navIcons[0]) == sizeof(kNavLabels) / sizeof(kNavLabels[0]),
		"navIcons and kNavLabels must have the same length");
	for (int i = 0; i < kNavCount; ++i) {
		const float y = navY(static_cast<float>(i));
		navRects[i] = { 12, static_cast<LONG>(y), 208, static_cast<LONG>(y + itemH) };
		const bool active = static_cast<int>(page) == i;
		if (!active && hoverProgress[i] > 0.002f) {
			// 两个端点必须落在侧栏底色的同一侧。原来起点比底色亮、终点比底色暗，
			// 浅色主题下悬停会先亮一下再暗回去，看着像两套配色打架。现在起点就是
			// 底色本身，终点按主题往「远离底色」的方向走：深色加亮、浅色压暗。
			FillRound(g, RectF(12, y, 196, itemH), itemH * 0.5f,
				Blend(C(d, 226, 234, 230, 24, 29, 27), C(d, 212, 224, 218, 41, 50, 47), hoverProgress[i]));
		}
	}
	{
		// 选中胶囊按浮点位置绘制，翻页时从上一项滑到下一项，不是瞬间跳。
		const float pillY = navY(navIndicator);
		FillRound(g, RectF(12, pillY, 196, itemH), itemH * 0.5f, C(d, 183, 232, 222, 42, 79, 72));
	}
	for (int i = 0; i < kNavCount; ++i) {
		const float y = navY(static_cast<float>(i));
		const bool active = static_cast<int>(page) == i;
		const Color navColor = active ? C(d, 0, 81, 72, 156, 240, 225) : C(d, 58, 64, 61, 197, 207, 202);
		DrawIcon(g, navIcons[i], 30, y + (itemH - 18.0f) * 0.5f, navColor, 18);
		Text(g, kNavLabels[i], 66, y + (itemH - 22.0f) * 0.5f, 126, 22, 11,
			active ? FontStyleBold : FontStyleRegular, navColor);
	}

	FillRound(g, RectF(16, static_cast<float>(height - 82), 188, 62), 12, C(d, 255, 255, 255, 33, 40, 37));
	StrokeRound(g, RectF(16, static_cast<float>(height - 82), 188, 62), 12, C(d, 216, 228, 222, 48, 56, 52));
	SolidBrush online(C(d, 0, 107, 95, 130, 213, 199));
	g.FillEllipse(&online, 32, height - 59, 10, 10);
	Text(g, L"\u9632\u62a4\u670d\u52a1\u5df2\u5c31\u7eea", 54, static_cast<float>(height - 66), 136, 20, 11, FontStyleBold, C(d, 35, 42, 39, 222, 230, 226));
	Text(g, NavVersionLine().c_str(), 54, static_cast<float>(height - 45), 136, 16, 10, FontStyleRegular, C(d, 91, 99, 95, 166, 177, 171));
}

void MainWindow::PaintHeader(Graphics& g, int width)
{
	const int pageIndex = static_cast<int>(page);
	const bool topMostEnabled = setTopMost && IsWindowActuallyTopmost(_hWnd);
	const wchar_t* topMostText = !topMostEnabled
		? L"\u8d85\u7ea7\u7f6e\u9876\uff1a\u672a\u5f00\u542f"
		: (topMostUiAccessBand ? L"\u8d85\u7ea7\u7f6e\u9876\uff1a\u5df2\u5f00\u542f" : L"\u666e\u901a\u7f6e\u9876\uff1a\u5df2\u5f00\u542f");
	Text(g, kPageTitles[pageIndex], 248, 22, 430, 34, 23, FontStyleBold, C(darkMode, 28, 32, 30, 227, 233, 230));
	Text(g, page == Page::Overview ? L"\u5f53\u524d\u8bbe\u5907\u7684\u8fd0\u884c\u4e0e\u9632\u62a4\u72b6\u6001" : L"Dzjs Trainer  \u00b7  \u672c\u673a", 248, 55, 440, 18, 11 ,
		FontStyleRegular, C(darkMode, 86, 92, 89, 174, 184, 179));

	superTopMostRect = { width - 224, 20, width - 92, 68 };
	const float superX = static_cast<float>(width - 218);
	const bool superHover = hoverTarget == 80;
	FillRound(g, RectF(superX, 26, 126, 36), 18,
		topMostEnabled ? C(darkMode, 185, 226, 217, 43, 76, 69) :
			(superHover ? C(darkMode, 220, 237, 231, 49, 63, 58) : C(darkMode, 251, 253, 252, 33, 40, 37)));
	if (!topMostEnabled) {
		StrokeRound(g, RectF(superX, 26, 126, 36), 18, C(darkMode, 219, 228, 223, 48, 56, 52));
	}
	Text(g, topMostText, superX, 36, 126, 18, 11, FontStyleBold,
		topMostEnabled ? C(darkMode, 0, 81, 72, 155, 239, 224) : C(darkMode, 42, 48, 45, 220, 229, 225), StringAlignmentCenter);
	themeRect = { width - 80, 20, width - 24, 68 };
	const bool themeHover = hoverTarget == 41;
	// 常驻一个浅色圆形底，否则月亮图标孤零零浮在标题栏里，看不出是可点的按钮。
	FillRound(g, RectF(static_cast<float>(width - 78), 22, 44, 44), 22,
		themeHover ? C(darkMode, 224, 233, 228, 41, 50, 46) : C(darkMode, 246, 249, 247, 30, 36, 34));
	DrawIcon(g, darkMode ? 8 : 9, static_cast<float>(width - 66), 34, C(darkMode, 52, 59, 56, 205, 215, 210), 20);
}

void MainWindow::PaintButton(Graphics& g, const RectF& rect, LPCWSTR label, int hoverId,
	ButtonStyle style, float radius, int icon, bool enabled)
{
	// 四种语义色 + 三态（常态/悬停/按下）。所有自绘按钮都走这里，
	// 免得每个页面各拼一套颜色，hover 有的一有的一无。
	const bool pressed = enabled && pressTarget == hoverId;
	const float hover = enabled ? hoverProgress[hoverId] : 0.0f;
	const float sink = pressed ? 1.0f : 0.0f;
	Color fill;
	Color textColor;
	switch (style) {
	case ButtonStyle::Primary:
		fill = pressed ? C(darkMode, 0, 74, 66, 108, 186, 173)
			: Blend(C(darkMode, 0, 107, 95, 130, 213, 199), C(darkMode, 0, 82, 73, 154, 232, 217), hover);
		textColor = C(darkMode, 255, 255, 255, 0, 55, 49);
		break;
	case ButtonStyle::Tonal:
		fill = pressed ? C(darkMode, 190, 222, 212, 42, 71, 64)
			: Blend(C(darkMode, 226, 241, 234, 43, 76, 69), C(darkMode, 206, 232, 222, 56, 98, 88), hover);
		textColor = C(darkMode, 0, 81, 72, 177, 239, 228);
		break;
	case ButtonStyle::Danger:
		fill = pressed ? C(darkMode, 232, 190, 182, 96, 52, 46)
			: Blend(C(darkMode, 246, 221, 214, 52, 50, 48), C(darkMode, 236, 198, 190, 76, 59, 54), hover);
		textColor = C(darkMode, 165, 48, 37, 240, 172, 158);
		break;
	default: // Ghost
		fill = pressed ? C(darkMode, 230, 237, 233, 40, 47, 44)
			: Blend(C(darkMode, 247, 250, 248, 32, 38, 35), C(darkMode, 233, 240, 236, 45, 53, 49), hover);
		textColor = C(darkMode, 52, 62, 57, 214, 224, 219);
		break;
	}
	if (!enabled) {
		fill = C(darkMode, 240, 244, 241, 34, 39, 37);
		textColor = C(darkMode, 156, 165, 160, 110, 120, 115);
	}
	const RectF body(rect.X, rect.Y + sink, rect.Width, rect.Height);
	if (enabled && (style == ButtonStyle::Primary || style == ButtonStyle::Tonal)) {
		SoftShadow(g, body, radius, darkMode, (pressed ? 0.30f : 0.50f) + hover * 0.40f);
	}
	FillRound(g, body, radius, fill);
	if (style == ButtonStyle::Ghost) {
		StrokeRound(g, body, radius, enabled ? C(darkMode, 219, 228, 223, 46, 55, 51)
			: C(darkMode, 232, 237, 234, 40, 47, 43));
	}
	const float textTop = rect.Y + sink + (rect.Height - 20.0f) / 2.0f;
	if (icon >= 0) {
		const Color iconColor = style == ButtonStyle::Primary ? textColor
			: (style == ButtonStyle::Danger ? textColor : C(darkMode, 0, 107, 95, 130, 213, 199));
		DrawIcon(g, icon, rect.X + 14.0f, rect.Y + sink + (rect.Height - 16.0f) / 2.0f,
			enabled ? iconColor : textColor, 16);
		Text(g, label, rect.X + 38.0f, textTop, rect.Width - 52.0f, 20, 11, FontStyleBold, textColor);
	}
	else {
		Text(g, label, rect.X + 6.0f, textTop, rect.Width - 12.0f, 20, 11, FontStyleBold, textColor,
			StringAlignmentCenter);
	}
}

void MainWindow::PaintPrimaryButton(Graphics& g, const RectF& rect, LPCWSTR label, int hoverId, float radius)
{
	PaintButton(g, rect, label, hoverId, ButtonStyle::Primary, radius);
}

void MainWindow::SyncTopmostKeepTimer()
{
	// 只有「普通置顶」需要这个循环：它只是把自己的窗口设成 topmost，别人
	// 同样设了 topmost（极域广播、前台强制上浮）就能盖上来，只能靠不停地
	// 重新置顶把位置抢回来。超级置顶是 UIAccess 的窗口带，本身就压得住，
	// 再跑一遍反而是白费。
	const bool wanted = setTopMost && !topMostUiAccessBand;
	if (wanted == topmostKeepTimerRunning) return;
	if (wanted) {
		topmostKeepTimerRunning = SetTimer(_hWnd, TIMER_TOPMOST_KEEP, 50, nullptr) != 0;
	}
	else {
		KillTimer(_hWnd, TIMER_TOPMOST_KEEP);
		topmostKeepTimerRunning = false;
	}
}

void MainWindow::RequestSuperTopmost()
{
	const bool currentlyEnabled = setTopMost && IsWindowActuallyTopmost(_hWnd);
	if (currentlyEnabled) {
		if (!ApplyHighestPermittedTopmost(_hWnd, false)) {
			ShowFastTip(L"\u8d85\u7ea7\u7f6e\u9876\u5207\u6362\u5931\u8d25");
			return;
		}
		setTopMost = false;
		topMostUiAccessBand = false;
		SaveSettings();
		SyncTopmostKeepTimer();
		ShowFastTip(L"\u5df2\u53d6\u6d88\u7f6e\u9876");
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	// 普通置顶只能设 HWND_TOPMOST，挡不住「前台窗口强制上浮」这类竞争。
	// 要拿到不受影响的窗口带，进程必须带 TokenUIAccess，那就得重启自身一次。
	// 这段与 v1.0.2 一致：那一版就是靠它让"超级置顶"真正生效的。
	if (!IsCurrentProcessUiAccessEnabled()) {
		const UiAccessLaunchResult launch = RelaunchWithUiAccess();
		if (launch.success) {
			if (auto settings = JTAppGetSettingsDirect())
				settings->SetSettingBool(L"TopMost", true);
			isUserCancel = true;
			DestroyWindow(_hWnd);
			return;
		}
		const std::wstring detail = launch.step + L" 失败，错误码: " +
			std::to_wstring(static_cast<unsigned long>(launch.error));
		ShowFastTip(L"超级置顶启动失败");
		if (currentLogger) currentLogger->LogError(L"超级置顶启动失败: %s", detail.c_str());
		ShowAppAlert(L"超级置顶启动失败", detail);
		return;
	}
	bool bandApplied = false;
	if (!ApplyHighestPermittedTopmost(_hWnd, true, &bandApplied)) {
		ShowFastTip(L"\u7f6e\u9876\u5207\u6362\u5931\u8d25");
		return;
	}
	setTopMost = true;
	topMostUiAccessBand = bandApplied;
	SaveSettings();
	SyncTopmostKeepTimer();
	ShowFastTip(bandApplied ? L"\u5df2\u542f\u7528\u8d85\u7ea7\u7f6e\u9876" : L"\u5df2\u542f\u7528\u666e\u901a\u7f6e\u9876");
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::PaintOverview(Graphics& g, int width, int height, int offsetY)
{
	std::lock_guard<std::mutex> guard(stateMutex);
	const float contentX = 248.0f;
	const float contentW = static_cast<float>(width - 276);
	const float top = 94.0f + offsetY;
	const Color primary = C(darkMode, 0, 107, 95, 130, 213, 199);
	const Color onPrimary = C(darkMode, 255, 255, 255, 0, 55, 49);
	SoftShadow(g, RectF(contentX, top, contentW, 170), 12, darkMode);
	FillRound(g, RectF(contentX, top, contentW, 170), 12, C(darkMode, 219, 239, 233, 28, 55, 50));
	FillRound(g, RectF(contentX + 24, top + 22, 96, 28), 14, C(darkMode, 185, 226, 217, 43, 76, 69));
	Text(g, L"\u9632\u62a4\u4e2d", contentX + 24, top + 29, 96, 18, 11, FontStyleBold, C(darkMode, 0, 81, 72, 155, 239, 224), StringAlignmentCenter);
	Text(g, statusTitle.c_str(), contentX + 24, top + 64, contentW - 230, 38, 23, FontStyleBold, C(darkMode, 25, 35, 32, 225, 236, 232));
	Text(g, statusDetail.c_str(), contentX + 24, top + 108, contentW - 230, 38, 11, FontStyleRegular, C(darkMode, 65, 79, 74, 178, 197, 190));

	const float badgeX = contentX + contentW - 152;
	const float badgeY = top + 29;
	FillRound(g, RectF(badgeX, badgeY, 120, 112), 20, primary);
	DrawIcon(g, 1, badgeX + 46, badgeY + 18, onPrimary, 28);
	// 极域没起来、但其他教室的学生端已经接管时，这里再写「待检测 / 进程未运行」
	// 就是在骗人：防护其实在工作，只是对象换了一个。
	const bool eduOnly = !studentRunning && eduHostCount > 0;
	// 进程在跑、还没轮到接管（守护进程刚把它拉起来，或者自动接管被关掉）。
	// 工作线程在这时候把产品名放进 summary，count 仍是 0。
	const bool eduPending = !studentRunning && eduHostCount == 0 && !eduHostSummary.empty();
	// 装了但没起：冷识别到的「已安装未运行」。和「待接管」分开，措辞不能写成
	// 进程在运行。
	const bool eduInstalledOnly = !studentRunning && eduHostCount == 0 && !eduPending
		&& !eduInstalledSummary.empty();
	WCHAR eduBadge[32] = {};
	if (eduOnly) swprintf_s(eduBadge, L"\u5176\u4ed6\u6559\u5ba4 %d \u4e2a", eduHostCount);
	Text(g, studentRunning ? L"\u5df2\u8fde\u63a5" : (eduOnly ? L"\u5df2\u63a5\u7ba1"
			: (eduPending ? L"\u5f85\u63a5\u7ba1" : (eduInstalledOnly ? L"\u5df2\u5b89\u88c5" : L"\u5f85\u68c0\u6d4b"))),
		badgeX + 8, badgeY + 56, 104, 26, 15, FontStyleBold, onPrimary, StringAlignmentCenter);
	Text(g, studentRunning ? L"StudentMain" : (eduOnly ? eduBadge : (eduPending ? L"\u8fdb\u7a0b\u5728\u8fd0\u884c" : L"\u8fdb\u7a0b\u672a\u8fd0\u884c")),
		badgeX + 8, badgeY + 84, 104, 18, 10, FontStyleRegular, onPrimary, StringAlignmentCenter);

	const float gap = 12.0f;
	const float cardW = (contentW - gap * 2) / 3.0f;
	const float metricsY = top + 186;
	for (int i = 0; i < 3; ++i) {
		const float x = contentX + i * (cardW + gap);
		SoftShadow(g, RectF(x, metricsY, cardW, 94), 12, darkMode);
		FillRound(g, RectF(x, metricsY, cardW, 94), 12, C(darkMode, 255, 255, 255, 28, 33, 31));
		StrokeRound(g, RectF(x, metricsY, cardW, 94), 12, C(darkMode, 222, 228, 224, 52, 60, 56));
	}
	Text(g, L"\u9632\u62a4\u72b6\u6001", contentX + 18, metricsY + 15, cardW - 32, 18, 11, FontStyleRegular, C(darkMode, 91, 97, 94, 169, 179, 174));
	Text(g, currentControlled ? L"\u5b8c\u6574\u9632\u62a4" : L"\u6b63\u5728\u76d1\u63a7", contentX + 18, metricsY + 42, cardW - 32, 28, 16, FontStyleBold, C(darkMode, 24, 30, 27, 226, 233, 229));
	// 这张卡原来只写极域，装了其他教室的机器会一直显示「未运行」，看着像没生效。
	// 现在把两边合在一起：有极域就给 PID，没有就报其他教室的数量，下面一行补产品名。
	wchar_t pidText[64];
	swprintf_s(pidText, L"PID  %lu", static_cast<unsigned long>(studentPid));
	Text(g, L"\u53d7\u63a7\u5bbf\u4e3b", contentX + cardW + gap + 18, metricsY + 15, cardW - 32, 18, 11, FontStyleRegular, C(darkMode, 91, 97, 94, 169, 179, 174));
	const wchar_t* hostValue = studentRunning ? pidText
		: (eduHostCount > 0 ? L"\u5176\u4ed6\u6559\u5ba4"
			: (eduPending ? L"\u5f85\u63a5\u7ba1"
				: (eduInstalledOnly ? L"\u5df2\u5b89\u88c5" : L"\u672a\u8fd0\u884c")));
	Text(g, hostValue, contentX + cardW + gap + 18, metricsY + 42, cardW - 32, 26, 16, FontStyleBold, C(darkMode, 24, 30, 27, 226, 233, 229));
	if (eduHostCount > 0 || eduPending) {
		Text(g, eduHostSummary.c_str(), contentX + cardW + gap + 18, metricsY + 70, cardW - 34, 16, 9,
			FontStyleRegular, C(darkMode, 91, 97, 94, 169, 179, 174));
	}
	else if (eduInstalledOnly) {
		const std::wstring installedLine = L"\u5df2\u5b89\u88c5\uff1a" + eduInstalledSummary;
		Text(g, installedLine.c_str(), contentX + cardW + gap + 18, metricsY + 70, cardW - 34, 16, 9,
			FontStyleRegular, C(darkMode, 91, 97, 94, 169, 179, 174));
	}
	// 只装了别家教室的机器上极域路径是空的，这张卡原来就那么空着。
	// 有宿主接管时改报产品名，三张卡才都说得上话。只装了没起也报冷识别结果。
	const bool hasJiYuPath = !studentPath.empty() && studentPath != L"\u672a\u68c0\u6d4b\u5230";
	const bool showProducts = !hasJiYuPath && (eduHostCount > 0 || eduPending || eduInstalledOnly);
	const std::wstring productsText = !eduHostSummary.empty() ? eduHostSummary : eduInstalledSummary;
	const wchar_t* productsLabel = showProducts
		? (eduHostSummary.empty() ? L"\u5df2\u5b89\u88c5\u4ea7\u54c1" : L"\u53d7\u63a7\u4ea7\u54c1")
		: L"\u68c0\u6d4b\u8def\u5f84";
	Text(g, productsLabel, contentX + (cardW + gap) * 2 + 18, metricsY + 15, cardW - 32, 18, 11, FontStyleRegular, C(darkMode, 91, 97, 94, 169, 179, 174));
	Text(g, showProducts ? productsText.c_str() : studentPath.c_str(), contentX + (cardW + gap) * 2 + 18, metricsY + 40, cardW - 34, 38, 11, FontStyleBold, C(darkMode, 24, 30, 27, 226, 233, 229));

	const float actionsY = metricsY + 110;
	const float actionGap = 12.0f;
	const float actionW = (contentW - 40 - actionGap * 4) / 5.0f;
	const float actionH = 116.0f;
	// 卡片按内容收缩（标题 64 + 按钮 + 底部 24）。撑满窗口会让这一页下半截
	// 空出一大块 —— 空白的画布比空白的大卡片看起来自然得多。
	const float actionsH = 64.0f + actionH + 24.0f;
	SoftShadow(g, RectF(contentX, actionsY, contentW, actionsH), 12, darkMode);
	FillRound(g, RectF(contentX, actionsY, contentW, actionsH), 12, C(darkMode, 255, 255, 255, 33, 40, 37));
	StrokeRound(g, RectF(contentX, actionsY, contentW, actionsH), 12, C(darkMode, 236, 241, 238, 45, 53, 49));
	Text(g, L"\u5feb\u6377\u64cd\u4f5c", contentX + 20, actionsY + 18, 180, 24, 14, FontStyleBold, C(darkMode, 24, 30, 27, 226, 233, 229));
	Text(g, L"\u5e38\u7528\u7684\u8fd0\u884c\u63a7\u5236\u548c\u8bbe\u5907\u5de5\u5177", contentX + 20, actionsY + 44, 340, 18, 10, FontStyleRegular, C(darkMode, 91, 99, 95, 166, 177, 171));
	// 这一格不写「结束」也不写「重启」：它既是结束也是启动，写哪一半都会让
	// 另一半像是坏掉了。点开之后按当前在跑的是谁决定能点什么。
	const wchar_t* labels[] = { L"\u9632\u62a4\u72b6\u6001", setTopMost ? L"\u53d6\u6d88\u7f6e\u9876" : L"\u5f00\u542f\u7f6e\u9876", L"\u7535\u5b50\u6559\u5ba4\u64cd\u4f5c", L"\u63a7\u5236\u4e0e\u8bbe\u7f6e", L"\u7535\u6e90\u63a7\u5236" };
	const float actionY = actionsY + 64.0f;
	for (int i = 0; i < 5; ++i) {
		const float x = contentX + 20 + i * (actionW + actionGap);
		actionRects[i] = { static_cast<LONG>(x), static_cast<LONG>(actionY),
			static_cast<LONG>(x + actionW), static_cast<LONG>(actionY + actionH) };
		const float hover = hoverProgress[kOverviewActionFirst + i];
		const bool pressed = pressTarget == kOverviewActionFirst + i;
		const float sink = pressed ? 1.0f : 0.0f;
		const Color base = i == 4 ? C(darkMode, 255, 246, 224, 58, 49, 28) : C(darkMode, 243, 248, 245, 39, 46, 43);
		const Color over = i == 4 ? C(darkMode, 255, 236, 194, 76, 63, 34) : C(darkMode, 224, 240, 233, 51, 66, 60);
		// 悬停时投影跟着加重一格，卡片才算"浮起来"；按下再压回去。
		SoftShadow(g, RectF(x, actionY + sink, actionW, actionH), 12, darkMode,
			pressed ? 0.3f : 0.35f + hover * 0.45f);
		FillRound(g, RectF(x, actionY + sink, actionW, actionH), 12, Blend(base, over, hover));
		const Color iconColor = i == 4 ? C(darkMode, 121, 86, 0, 241, 194, 98) : primary;
		// 图标在上、文字在下，两者水平居中 —— 原来图标靠左、文字跟在右边，
		// 按钮右侧会空掉一半。
		DrawIcon(g, i == 0 ? 1 : i == 1 ? 4 : i == 2 ? 5 : i == 3 ? 6 : 7,
			x + actionW / 2.0f - 14.0f, actionY + 24.0f + sink, iconColor, 28);
		Text(g, labels[i], x + 8, actionY + 68 + sink, actionW - 16, 26, 12, FontStyleBold,
			C(darkMode, 42, 48, 45, 220, 229, 225), StringAlignmentCenter);
	}
}

// 「防护策略」右上角驱动状态框的数据。XDriverLoaded() 看的是本进程持有的设备
// 句柄，驱动被别的实例加载（或者本进程刚启动还没打开）时它是 FALSE；这时再查
// 一次 SCM，才能把「服务在跑但没连上」和「服务没起来」分开。
const MainWindow::DriverStatusInfo& MainWindow::CurrentDriverStatus()
{
	const unsigned long long now = GetTickCount64();
	if (driverStatus.sampledAt != 0 && now - driverStatus.sampledAt < 1500) return driverStatus;

	driverStatus.handleOpen = XDriverLoaded() != FALSE;
	LPCWSTR name = XGetDriverServiceName();
	driverStatus.serviceName = (name != nullptr && name[0] != L'\0') ? name : L"";
	driverStatus.serviceExists = false;
	driverStatus.serviceRunning = false;
	if (!driverStatus.serviceName.empty()) {
		SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
		if (manager != nullptr) {
			SC_HANDLE service = OpenServiceW(manager, driverStatus.serviceName.c_str(), SERVICE_QUERY_STATUS);
			if (service != nullptr) {
				SERVICE_STATUS status{};
				if (QueryServiceStatus(service, &status)) {
					driverStatus.serviceExists = true;
					driverStatus.serviceRunning = status.dwCurrentState == SERVICE_RUNNING;
				}
				CloseServiceHandle(service);
			}
			CloseServiceHandle(manager);
		}
	}
	driverStatus.latencyUs = driverStatus.handleOpen ? XMeasureDriverLatencyUs() : -1;
	// sampledAt 用 0 当哨兵，开机 1.5 秒内 GetTickCount64 可能真的落在 0 附近。
	driverStatus.sampledAt = now != 0 ? now : 1;
	return driverStatus;
}

void MainWindow::PaintProtection(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const bool replacementPage = page == Page::Replacement;
	// 防护策略页这里是标题 + 5 行开关（内容到 y+470），卡片按内容收缩；
	// 替换画面页下方还有整块预览面板，需要撑满可用高度。
	// 固定 68px 行距时卡片只占 384px，窗口剩下的 250px 全是空白画布，
	// 页面看着像没画完。改成按可用高度把五行开关均匀铺开。
	const float fillHeight = (std::max)(320.0f, static_cast<float>(height) - y - 20.0f);
	const float protectionCardH = replacementPage ? fillHeight : (std::min)(fillHeight, 560.0f);
	// 标题区 88 + 底部留白 24，剩下按 5 个槽位平分。
	const float toggleSlot = replacementPage ? 68.0f
		: (std::max)(68.0f, (protectionCardH - 112.0f) / 5.0f);
	// 行卡片在槽位里居中，槽位够大时最多长到 80，避免细长条看着像空行。
	const float toggleRowH = (std::max)(62.0f, (std::min)(80.0f, toggleSlot - 14.0f));
	SoftShadow(g, RectF(x, y, w, protectionCardH), 12, darkMode);
	FillRound(g, RectF(x, y, w, protectionCardH), 12, C(darkMode, 255, 255, 255, 33, 40, 37));
	// 页面顶部这一行要放三样东西：标题 + 副标题、「驱动状态」框、驱动按钮。
	// 按钮是个开关：驱动在跑就是「卸载主驱动」，没跑就是「加载主驱动」。
	// 状态框贴在按钮左边，窄窗口放不下就整块收起，副标题按剩余宽度截断，
	// 免得三块叠在一起。
	const float driverBtnW = 126.0f;
	const float driverBtnX = x + w - 24.0f - driverBtnW;
	const float driverBtnY = y + 20.0f;
	const float statusW = 292.0f;
	const float statusX = driverBtnX - 12.0f - statusW;
	// 放得下就显示，放不下整块收起；阈值按副标题还能留出一整行来定。
	const bool showDriverStatus = statusX - (x + 24.0f) >= 300.0f;
	const float headingRight = showDriverStatus ? statusX - 16.0f : driverBtnX - 16.0f;
	if (!replacementPage) {
		Text(g, L"\u884c\u4e3a\u63a7\u5236", x + 24, y + 20, 200, 28, 16, FontStyleBold, C(darkMode, 24, 30, 27, 226, 233, 229));
		Text(g, L"\u9ed8\u8ba4\u53ea\u8bb0\u5f55\u4e0d\u62e6\u622a\uff1b\u6253\u5f00\u54ea\u4e00\u9879\uff0c\u5bf9\u5e94\u7684\u62e6\u622a\u624d\u4f1a\u751f\u6548",
			x + 24, y + 50, (std::max)(220.0f, headingRight - (x + 24.0f)), 20, 11, FontStyleRegular,
			C(darkMode, 91, 99, 95, 166, 177, 171));
		bool values[] = { !setAllowAllRunOp, setBandAllRunOp, setAllowGbTop, setProhibitKillProcess, setAllowMonitor, setProhibitCloseWindow, setAllowControl, setBlockWindowOps, setBlockDriverAccess, setForceWindowed };
		const float cardW = (w - 62) / 2.0f;
		for (int i = 0; i < kProtectionToggleCount; ++i) {
			const int col = i % 2;
			const int row = i / 2;
			const float cardX = x + 24 + col * (cardW + 14);
			// 十个开关正好铺满五排两列，最后一行也按槽位对齐。
			const float cardY = y + 88 + row * toggleSlot + (toggleSlot - toggleRowH) / 2.0f;
			toggleRects[i] = { static_cast<LONG>(cardX), static_cast<LONG>(cardY),
				static_cast<LONG>(cardX + cardW), static_cast<LONG>(cardY + toggleRowH) };
			FillRound(g, RectF(cardX, cardY, cardW, toggleRowH), 12 ,
				Blend(C(darkMode, 248, 251, 249, 31, 37, 35), C(darkMode, 223, 238, 232, 48, 60, 56), hoverProgress[20 + i]));
			const float toggleTextY = cardY + toggleRowH / 2.0f - 12.0f;
			// 最后一项（强制窗口化）右边除了开关，还要塞一个百分比胶囊，文字让出位置。
			const bool pctCard = (i == kProtectionToggleCount - 1);
			Text(g, kToggleLabels[i], cardX + 18, toggleTextY, cardW - (pctCard ? 232.0f : 100.0f), 25, 12, FontStyleRegular,
				C(darkMode, 40, 46, 43, 220, 229, 225));
			if (pctCard) {
				const float pctW = 56.0f;
				const float pctH = 24.0f;
				const float pctX = cardX + cardW - 62 - 12 - pctW;
				const float pctY = cardY + toggleRowH / 2.0f - pctH / 2.0f;
				// 「询问 / 直改」：全屏请求先问一句，还是直接改成窗口。点一下互换。
				const float askW = 52.0f;
				const float askX = pctX - 8 - askW;
				windowedAskRect = { static_cast<LONG>(askX), static_cast<LONG>(pctY),
					static_cast<LONG>(askX + askW), static_cast<LONG>(pctY + pctH) };
				FillRound(g, RectF(askX, pctY, askW, pctH), 12,
					setAskFullScreen ? C(darkMode, 246, 238, 222, 60, 50, 34)
						: C(darkMode, 230, 240, 235, 44, 56, 52));
				Text(g, setAskFullScreen ? L"\u8be2\u95ee" : L"\u76f4\u6539", askX, pctY + 3.0f, askW, 18, 11, FontStyleBold,
					setAskFullScreen ? C(darkMode, 150, 96, 0, 236, 190, 118)
						: C(darkMode, 0, 107, 95, 130, 213, 199), StringAlignmentCenter);

				windowedPctRect = { static_cast<LONG>(pctX), static_cast<LONG>(pctY),
					static_cast<LONG>(pctX + pctW), static_cast<LONG>(pctY + pctH) };
				FillRound(g, RectF(pctX, pctY, pctW, pctH), 12,
					C(darkMode, 230, 240, 235, 44, 56, 52));
				WCHAR pctText[8];
				swprintf_s(pctText, L"%d%%", setWindowedPercent);
				Text(g, pctText, pctX, pctY + 3.0f, pctW, 18, 11, FontStyleBold,
					C(darkMode, 0, 107, 95, 130, 213, 199), StringAlignmentCenter);
			}
			const float switchY = cardY + toggleRowH / 2.0f - 13.0f;
			// 滑块按插值走，不是瞬间跳；轨道颜色跟着一起过渡。
			const float motion = AnimateToggle(i, values[i]);
			FillRound(g, RectF(cardX + cardW - 62, switchY, 44, 26), 13,
				Blend(C(darkMode, 116, 124, 120, 97, 108, 103), C(darkMode, 0, 107, 95, 130, 213, 199), motion));
			SolidBrush knob(Blend(C(darkMode, 245, 247, 245, 219, 225, 222), C(darkMode, 255, 255, 255, 0, 55, 49), motion));
			g.FillEllipse(&knob, RectF(cardX + cardW - (58.0f - motion * 18.0f), switchY + 4.0f, 18.0f, 18.0f));
		}
		driverLoadRect = {};
		driverUnloadRect = {};
		saveSettingsRect = {};
	}
	else {
		for (RECT& rect : toggleRects) rect = {};
		driverLoadRect = {};
		saveSettingsRect = {};
		// 替换画面页没有这两颗胶囊，不清掉的话点在原位置仍会命中。
		windowedPctRect = {};
		windowedAskRect = {};
	}
	if (!replacementPage) {
		const DriverStatusInfo& status = CurrentDriverStatus();
		// 服务还在跑（哪怕句柄不在本进程）就算已加载，这时给的动作是卸载；
		// 反过来按钮换成主色 —— 绿底一眼看出这是下一步该点的。
		const bool driverActive = status.handleOpen || status.serviceRunning;
		const RECT driverButton = { static_cast<LONG>(driverBtnX), static_cast<LONG>(driverBtnY),
			static_cast<LONG>(driverBtnX + driverBtnW), static_cast<LONG>(driverBtnY + 36) };
		if (driverActive) {
			driverLoadRect = {};
			driverUnloadRect = driverButton;
			PaintButton(g, RectF(driverBtnX, driverBtnY, driverBtnW, 36), L"\u5378\u8f7d\u4e3b\u9a71\u52a8", 44,
				ButtonStyle::Danger, 18);
		}
		else {
			driverLoadRect = driverButton;
			driverUnloadRect = {};
			PaintButton(g, RectF(driverBtnX, driverBtnY, driverBtnW, 36), L"\u52a0\u8f7d\u4e3b\u9a71\u52a8", 43,
				ButtonStyle::Primary, 18);
		}
		// 驱动状态框：跟按钮竖直居中，动手之前先看清现在到底连没连上。
		if (showDriverStatus) {
			const float boxY = driverBtnY - 5.0f;
			FillRound(g, RectF(statusX, boxY, statusW, 46), 10, C(darkMode, 245, 248, 246, 43, 49, 46));
			StrokeRound(g, RectF(statusX, boxY, statusW, 46), 10, C(darkMode, 226, 234, 229, 44, 52, 48));
			Color stateColor;
			const wchar_t* headline;
			if (status.handleOpen) {
				stateColor = C(darkMode, 0, 127, 112, 130, 213, 199);
				headline = L"驱动已加载";
			}
			else if (status.serviceRunning) {
				// 服务在跑、本进程却没句柄：这能解释"点了没反应"那类现象，
				// 不能笼统写成未加载。
				stateColor = C(darkMode, 184, 130, 23, 239, 198, 101);
				headline = L"驱动在运行";
			}
			else {
				stateColor = C(darkMode, 120, 128, 124, 150, 162, 156);
				headline = L"驱动未加载";
			}
			FillRound(g, RectF(statusX + 14, boxY + 10, 10, 10), 5, stateColor);
			Text(g, headline, statusX + 32, boxY + 6, statusW - 44, 18, 11, FontStyleBold, stateColor);
			std::wstring detail;
			if (status.serviceName.empty()) {
				detail = L"本次运行还没有创建服务";
			}
			else {
				detail = L"服务 " + status.serviceName;
				if (status.handleOpen) detail += L" · 已连接";
				else if (status.serviceRunning) detail += L" · 已启动";
				else if (status.serviceExists) detail += L" · 未启动";
			}
			TextSingleLine(g, detail.c_str(), statusX + 32, boxY + 25, statusW - 44, 16, 10,
				FontStyleRegular, C(darkMode, 91, 99, 95, 166, 177, 171));
		}
		temporaryVideoEnableRect = {};
		temporaryVideoImageModeRect = {};
		temporaryVideoFileModeRect = {};
		temporaryVideoImagePickerRect = {};
		temporaryVideoFilePickerRect = {};
		temporaryVideoLoopRect = {};
		temporaryVideoPreviewRect = {};
		restoreTeacherViewRect = {};
		return;
	}

	const float panelY = replacementPage ? y + 18 : y + 404;
	const float panelH = (std::max)(154.0f, static_cast<float>(height) - panelY - 34.0f);
	// ────────────────────────────────────────────────────────────────────
	// 面板排版：顶部一行放标题 + 高级设置，下面分左右两列。
	// 预览图从 panelY+72 开始，不再压住右上角的高级设置按钮。
	// 这段代码同时服务于「替换画面」页（panelY=y+18，面板高）和「防护策略」页
	// 下方的同名面板（panelY=y+404，只有 228px 高），所以纵向必须控制在 226px 内。
	// ────────────────────────────────────────────────────────────────────
	FillRound(g, RectF(x + 24, panelY, w - 48, panelH), 12, C(darkMode, 248, 251, 249, 31, 37, 35));

	Text(g, page == Page::Replacement ? L"\u66ff\u6362\u753b\u9762" : L"\u4fe1\u606f\u6d41\u4fdd\u62a4", x + 42, panelY + 12, 200, 24, 13, FontStyleBold, C(darkMode, 24, 30, 27, 226, 233, 229));
	Text(g, L"开启后教师端看到你选的图片/视频；未选媒体时为纯黑。", x + 42, panelY + 46, 420, 17, 10, FontStyleRegular, C(darkMode, 91, 99, 95, 166, 177, 171));
	// Keep the main-driver action visible on the same protection surface.
	driverUnloadRect = {};

	advancedSettingsRect = { static_cast<LONG>(x + w - 250), static_cast<LONG>(panelY + 12), static_cast<LONG>(x + w - 144), static_cast<LONG>(panelY + 44) };
	PaintButton(g, RectF(x + w - 250, panelY + 12, 106, 32), L"高级设置", 42, ButtonStyle::Tonal, 16);

	const bool imageMode = temporaryVideoMode == L"image" || temporaryVideoMode == L"photo";
	const float controlX = x + 42;

	// 左列 · 信息流保护开关（原先在右上角，被预览图整块盖住，用户看不到）
	Text(g, L"信息流保护", controlX, panelY + 78, 80, 18, 11, FontStyleBold, C(darkMode, 24, 30, 27, 226, 233, 229));
	temporaryVideoEnableRect = { static_cast<LONG>(controlX + 86), static_cast<LONG>(panelY + 72), static_cast<LONG>(controlX + 178), static_cast<LONG>(panelY + 100) };
	FillRound(g, RectF(controlX + 86, panelY + 72, 92, 28), 14,
		temporaryVideoProtection ? C(darkMode, 0, 107, 95, 130, 213, 199) : C(darkMode, 116, 124, 120, 97, 108, 103));
	Text(g, temporaryVideoProtection ? L"已启用" : L"已关闭", controlX + 86, panelY + 79, 92, 18, 11, FontStyleBold,
		temporaryVideoProtection ? C(darkMode, 255, 255, 255, 0, 55, 49) : C(darkMode, 245, 247, 245, 219, 225, 222), StringAlignmentCenter);

	// 左列 · 模式
	Text(g, L"模式", controlX, panelY + 112, 40, 18, 11, FontStyleRegular, C(darkMode, 91, 99, 95, 166, 177, 171));
	temporaryVideoImageModeRect = { static_cast<LONG>(controlX + 46), static_cast<LONG>(panelY + 106), static_cast<LONG>(controlX + 110), static_cast<LONG>(panelY + 134) };
	temporaryVideoFileModeRect = { static_cast<LONG>(controlX + 116), static_cast<LONG>(panelY + 106), static_cast<LONG>(controlX + 180), static_cast<LONG>(panelY + 134) };
	auto drawMode = [&](RECT rect, LPCWSTR label, bool selected, int hoverId) {
		const float hover = selected ? 0.0f : hoverProgress[hoverId];
		const float sink = pressTarget == hoverId ? 1.0f : 0.0f;
		FillRound(g, RectF(static_cast<REAL>(rect.left), static_cast<REAL>(rect.top) + sink,
			static_cast<REAL>(rect.right - rect.left), static_cast<REAL>(rect.bottom - rect.top)), 14,
			selected ? C(darkMode, 183, 232, 222, 42, 79, 72)
				: Blend(C(darkMode, 225, 232, 228, 39, 47, 44), C(darkMode, 208, 230, 221, 54, 74, 67), hover));
		Text(g, label, static_cast<float>(rect.left), static_cast<float>(rect.top + 7) + sink, static_cast<float>(rect.right - rect.left), 18, 10 ,
			selected ? FontStyleBold : FontStyleRegular, selected ? C(darkMode, 0, 81, 72, 156, 240, 225) : C(darkMode, 60, 68, 64, 197, 207, 202), StringAlignmentCenter);
	};
	drawMode(temporaryVideoImageModeRect, L"图片", imageMode, 75);
	drawMode(temporaryVideoFileModeRect, L"视频", !imageMode, 76);

	// 左列 · 选择媒体 + 循环
	temporaryVideoImagePickerRect = { static_cast<LONG>(controlX), static_cast<LONG>(panelY + 140), static_cast<LONG>(controlX + 100), static_cast<LONG>(panelY + 170) };
	temporaryVideoFilePickerRect = { static_cast<LONG>(controlX + 106), static_cast<LONG>(panelY + 140), static_cast<LONG>(controlX + 206), static_cast<LONG>(panelY + 170) };
	auto drawPicker = [&](RECT rect, LPCWSTR label, bool selected, int hoverId) {
		const float hover = hoverProgress[hoverId];
		const float sink = pressTarget == hoverId ? 1.0f : 0.0f;
		FillRound(g, RectF(static_cast<REAL>(rect.left), static_cast<REAL>(rect.top) + sink,
			static_cast<REAL>(rect.right - rect.left), static_cast<REAL>(rect.bottom - rect.top)), 10,
			Blend(C(darkMode, 219, 238, 232, 43, 76, 69), C(darkMode, 196, 226, 217, 56, 100, 90),
				selected ? 1.0f : hover));
		Text(g, label, static_cast<float>(rect.left), static_cast<float>(rect.top + 7) + sink, static_cast<float>(rect.right - rect.left), 18, 10, FontStyleBold,
			C(darkMode, 0, 81, 72, 177, 239, 228), StringAlignmentCenter);
	};
	drawPicker(temporaryVideoImagePickerRect, L"选择图片", imageMode, 77);
	drawPicker(temporaryVideoFilePickerRect, L"选择视频", !imageMode, 78);

	temporaryVideoLoopRect = { static_cast<LONG>(controlX + 218), static_cast<LONG>(panelY + 140), static_cast<LONG>(controlX + 288), static_cast<LONG>(panelY + 170) };
	{
		const float sink = pressTarget == 79 ? 1.0f : 0.0f;
		FillRound(g, RectF(controlX + 218, panelY + 140 + sink, 70, 30), 10,
			temporaryVideoLoop ? C(darkMode, 183, 232, 222, 42, 79, 72)
				: Blend(C(darkMode, 225, 232, 228, 39, 47, 44), C(darkMode, 208, 230, 221, 54, 74, 67), hoverProgress[79]));
		Text(g, temporaryVideoLoop ? L"循环：开" : L"循环：关", controlX + 218, panelY + 147 + sink, 70, 18, 10, FontStyleBold,
			temporaryVideoLoop ? C(darkMode, 0, 81, 72, 156, 240, 225) : C(darkMode, 60, 68, 64, 197, 207, 202), StringAlignmentCenter);
	}

	// 左列 · 状态 / 警告
	const std::wstring& selectedPath = imageMode ? temporaryVideoImagePath : temporaryVideoFilePath;
	// 没选媒体时开启保护会回退成纯黑。明确写出来，别让用户以为是坏了。
	const bool noMedia = selectedPath.empty();
	const wchar_t* pathText = noMedia
		? (imageMode ? L"尚未选择图片 —— 此时开启保护，教师端会显示纯黑" : L"尚未选择视频 —— 此时开启保护，教师端会显示纯黑")
		: selectedPath.c_str();
	Text(g, pathText, controlX, panelY + 176, 340, 17, 10, FontStyleRegular,
		(noMedia && temporaryVideoProtection) ? C(darkMode, 198, 96, 40, 236, 146, 90) : C(darkMode, 91, 99, 95, 166, 177, 171));

	// 左列 · 一键恢复（遮挡有两个来源，只关一个教师端还是黑的）
	restoreTeacherViewRect = { static_cast<LONG>(controlX), static_cast<LONG>(panelY + 196), static_cast<LONG>(controlX + 152), static_cast<LONG>(panelY + 226) };
	PaintButton(g, RectF(controlX, panelY + 196, 152, 30), L"恢复教师画面", 81, ButtonStyle::Tonal, 10);

	// 右列 · 预览图（从 panelY+72 起，标题行与说明行都留给上方）
	// 原来最大只有 300px，在 860px 宽的卡片里像个小缩略图，右侧留白很别扭。
	const float previewW = (std::min)(384.0f, (std::max)(240.0f, w * 0.44f));
	const float previewH = (std::min)(360.0f, (std::max)(140.0f, panelH - 110.0f));
	temporaryVideoPreviewRect = { static_cast<LONG>(x + w - previewW - 42), static_cast<LONG>(panelY + 72), static_cast<LONG>(x + w - 42), static_cast<LONG>(panelY + 72 + previewH) };
	// 预览图不是按钮，但光标移上去时给一圈描边，说明"这里可以点开选片"。
	{
		const float previewHover = hoverProgress[85];
		FillRound(g, RectF(static_cast<REAL>(temporaryVideoPreviewRect.left), static_cast<REAL>(temporaryVideoPreviewRect.top), previewW, previewH), 12, C(darkMode, 29, 38, 34, 232, 240, 236));
		if (previewHover > 0.002f) {
			StrokeRound(g, RectF(static_cast<REAL>(temporaryVideoPreviewRect.left), static_cast<REAL>(temporaryVideoPreviewRect.top), previewW, previewH), 12,
				Blend(C(darkMode, 232, 238, 234, 40, 47, 44), C(darkMode, 0, 152, 132, 96, 200, 184), previewHover), 1.5f);
		}
	}
	if (temporaryVideoPreview && temporaryVideoPreview->GetLastStatus() == Ok) {
		const float imageW = static_cast<float>(temporaryVideoPreview->GetWidth());
		const float imageH = static_cast<float>(temporaryVideoPreview->GetHeight());
		const float scale = (std::min)((previewW - 12.0f) / imageW, (previewH - 12.0f) / imageH);
		const float drawW = imageW * scale;
		const float drawH = imageH * scale;
		g.DrawImage(temporaryVideoPreview.get(), x + w - previewW - 42 + (previewW - drawW) / 2.0f, panelY + 72 + (previewH - drawH) / 2.0f, drawW, drawH);
	}
	else {
		DrawIcon(g, imageMode ? 3 : 5, x + w - previewW / 2.0f - 52, panelY + 72 + previewH / 2.0f - 3, C(darkMode, 135, 156, 148, 116, 140, 130), 24);
		Text(g, imageMode ? L"图片预览" : L"视频文件", x + w - previewW - 42, panelY + 72 + previewH / 2.0f + 28, previewW, 18, 10, FontStyleRegular,
			C(darkMode, 135, 156, 148, 116, 140, 130), StringAlignmentCenter);
	}
}

// 高级配置页的纵向节奏。绘制和原生控件的 MoveWindow 都从这里取，
// 否则两边各写一套坐标，改一处就错位。
// 底部那段（说明条 + 保存按钮）从卡片底边往上排，快捷键卡挂在说明条上方，
// 窗口拉高时多出来的空白落在开关区和快捷键区之间，不会把按钮顶到半空。

// 把 HOTKEY 控件的编码翻成可读文字：HIBYTE 是修饰键位（1 Shift / 2 Ctrl / 4 Alt / 8 Ext），
// LOBYTE 是虚拟键码。
std::wstring HotkeyDisplayText(int value)
{
	if (value == 0) return L"\u672a\u8bbe\u7f6e";
	const int mods = (value >> 8) & 0xFF;
	const int key = value & 0xFF;
	std::wstring text;
	if (mods & 0x02) text += L"Ctrl + ";
	if (mods & 0x04) text += L"Alt + ";
	if (mods & 0x01) text += L"Shift + ";
	if (key >= 'A' && key <= 'Z') text += static_cast<wchar_t>(key);
	else if (key >= '0' && key <= '9') text += static_cast<wchar_t>(key);
	else if (key >= VK_F1 && key <= VK_F24) {
		text += L"F";
		text += std::to_wstring(key - VK_F1 + 1);
	}
	else {
		switch (key) {
		case VK_TAB: text += L"Tab"; break;
		case VK_SPACE: text += L"Space"; break;
		case VK_RETURN: text += L"Enter"; break;
		case VK_BACK: text += L"Backspace"; break;
		case VK_LEFT: text += L"\u2190"; break;
		case VK_RIGHT: text += L"\u2192"; break;
		case VK_UP: text += L"\u2191"; break;
		case VK_DOWN: text += L"\u2193"; break;
		case VK_HOME: text += L"Home"; break;
		case VK_END: text += L"End"; break;
		case VK_INSERT: text += L"Insert"; break;
		case VK_DELETE: text += L"Delete"; break;
		case VK_PRIOR: text += L"PageUp"; break;
		case VK_NEXT: text += L"PageDown"; break;
		default: {
			wchar_t buffer[16] = {};
			swprintf_s(buffer, L"VK %02X", static_cast<unsigned>(key));
			text += buffer;
			break;
		}
		}
	}
	return text;
}

float AdvancedSaveButtonY(float cardHeight) { return cardHeight - 54.0f; }

float AdvancedHintBannerY(float cardHeight) { return AdvancedSaveButtonY(cardHeight) - 90.0f; }

float AdvancedHotkeyCardY(float cardHeight) { return AdvancedHintBannerY(cardHeight) - 114.0f; }

float AdvancedToggleSlot(float cardHeight)
{
	// 三行开关平分 78 到快捷键卡之间的区域。
	return (std::max)(72.0f, (std::min)(104.0f, (AdvancedHotkeyCardY(cardHeight) - 94.0f) / 3.0f));
}

// ---- 进程选择器：布局与进程探测 -------------------------------------------
// 和更新弹窗共用一套"窗口内自绘模态卡片"的骨架，但内容区是一张可滚动的进程表。
struct PickerGeometry {
	RectF card;
	RectF search;
	RectF selectAll;
	RectF refresh;
	RectF list;
	float rowHeight = 36.0f;
	int rows = 1;
};

PickerGeometry ComputePickerGeometry(int width, int height)
{
	PickerGeometry geom;
	float cardW = (std::min)(680.0f, static_cast<float>(width) - 96.0f);
	cardW = (std::max)(cardW, 420.0f);
	float cardH = (std::min)(620.0f, static_cast<float>(height) - 80.0f);
	cardH = (std::max)(cardH, 360.0f);
	const float cardX = (static_cast<float>(width) - cardW) / 2.0f;
	const float cardY = (static_cast<float>(height) - cardH) / 2.0f;
	geom.card = RectF(cardX, cardY, cardW, cardH);
	const float right = cardX + cardW - 24.0f;
	geom.refresh = RectF(right - 76.0f, cardY + 84.0f, 76.0f, 38.0f);
	geom.selectAll = RectF(right - 76.0f - 8.0f - 76.0f, cardY + 84.0f, 76.0f, 38.0f);
	geom.search = RectF(cardX + 24.0f, cardY + 84.0f, geom.selectAll.X - 12.0f - (cardX + 24.0f), 38.0f);
	// 列表底部给页脚（状态行 + 两个按钮）留 82px。上下各留 6px 内边距。
	const float listTop = cardY + 136.0f;
	const float listBottom = cardY + cardH - 24.0f - 40.0f - 18.0f;
	const float available = (std::max)(geom.rowHeight + 12.0f, listBottom - listTop);
	int rows = static_cast<int>((available - 12.0f) / geom.rowHeight);
	rows = (std::max)(1, (std::min)(kProcessPickerMaxRows, rows));
	geom.rows = rows;
	geom.list = RectF(cardX + 24.0f, listTop, cardW - 48.0f, geom.rowHeight * rows + 12.0f);
	return geom;
}

// 只把训练器自己标成不可注入：hooks 装进本进程会把自己的文件/注册表调用一起钩住。
// 系统关键进程不再"豁免"—— 目标可能是人工添加的，拦不拦该由用户决定；
// 这里只给一个「系统」标签提示风险，注入本身照常尝试，失败由注入器给真实错误码。
bool IsPickerSelfProcess(DWORD pid)
{
	return pid == GetCurrentProcessId();
}

bool IsCriticalPickerProcess(const std::wstring& name)
{
	static const wchar_t* kCritical[] = {
		L"System", L"[System Process]", L"System Idle Process", L"smss.exe", L"csrss.exe",
		L"wininit.exe", L"services.exe", L"lsass.exe", L"winlogon.exe", L"svchost.exe",
		L"fontdrvhost.exe", L"dwm.exe", L"audiodg.exe", L"conhost.exe", L"MsMpEng.exe",
		L"Registry", L"Memory Compression"
	};
	for (size_t i = 0; i < _countof(kCritical); ++i)
		if (_wcsicmp(name.c_str(), kCritical[i]) == 0) return true;
	return false;
}

// 位数和映像路径一次 OpenProcess 拿全。位数只是列表展示用，失败就记成"未知"
// （UI 是 32 位进程，遇到受保护进程打不开句柄很正常）。
void ProbePickerProcess(DWORD pid, std::wstring* path, bool* is64, bool* known)
{
	*is64 = false;
	*known = false;
	path->clear();
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!process) return;
	WCHAR imagePath[MAX_PATH] = {};
	DWORD imageSize = _countof(imagePath);
	if (QueryFullProcessImageNameW(process, 0, imagePath, &imageSize))
		path->assign(imagePath, imageSize);
	typedef BOOL(WINAPI *IsWow64Process2Fn)(HANDLE, USHORT*, USHORT*);
	static IsWow64Process2Fn isWow64Process2 = []() -> IsWow64Process2Fn {
		const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
		return kernel32
			? reinterpret_cast<IsWow64Process2Fn>(GetProcAddress(kernel32, "IsWow64Process2"))
			: nullptr;
	}();
	if (isWow64Process2) {
		USHORT machine = 0, native = 0;
		if (isWow64Process2(process, &machine, &native)) {
			*is64 = machine == IMAGE_FILE_MACHINE_AMD64 || machine == IMAGE_FILE_MACHINE_ARM64
				|| (machine == IMAGE_FILE_MACHINE_UNKNOWN && native != IMAGE_FILE_MACHINE_I386);
			*known = true;
			CloseHandle(process);
			return;
		}
	}
	BOOL wow64 = FALSE;
	if (IsWow64Process(process, &wow64)) {
		*is64 = !wow64;
		*known = true;
	}
	CloseHandle(process);
}

// 把 HICON 转成带正确 alpha 的 32bpp 位图。
//
// 不能用 Bitmap::FromHICON：对没有 alpha 通道的旧式图标，它会带出一块不透明的
// 黑底/白底方块，压在青色选中行上就是一个突兀的色块 —— 这就是"图标底色和背景
// 不匹配"的来源。这里改用「同一图标分别画在黑底和白底上，再反推 alpha」：
//   colorOnWhite = C·a + 255·(1-a)，colorOnBlack = C·a
//   → a = 1 - (white - black)/255，C = black / a
// 掩码、调色板、32 位 alpha 三种图标都能统一处理，不需要读 mask 位图。
std::shared_ptr<Bitmap> MakeIconBitmap(HICON icon, int size)
{
	if (!icon || size <= 0) return nullptr;
	auto renderOn = [icon, size](BYTE background, std::vector<BYTE>* out) {
		BITMAPINFO bmi{};
		bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bmi.bmiHeader.biWidth = size;
		bmi.bmiHeader.biHeight = -size;   // 负高度 = 自上而下，和位图内存顺序一致
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 32;
		bmi.bmiHeader.biCompression = BI_RGB;
		void* bits = nullptr;
		HDC screen = GetDC(nullptr);
		HDC mem = CreateCompatibleDC(screen);
		HBITMAP dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
		bool ok = dib && bits;
		if (ok) {
			HGDIOBJ old = SelectObject(mem, dib);
			memset(bits, background, static_cast<size_t>(size) * size * 4);
			DrawIconEx(mem, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);
			GdiFlush();
			const size_t bytes = static_cast<size_t>(size) * size * 4;
			out->assign(static_cast<BYTE*>(bits), static_cast<BYTE*>(bits) + bytes);
			SelectObject(mem, old);
		}
		if (dib) DeleteObject(dib);
		DeleteDC(mem);
		ReleaseDC(nullptr, screen);
		return ok;
	};

	std::vector<BYTE> onBlack, onWhite;
	if (!renderOn(0, &onBlack) || !renderOn(255, &onWhite)) return nullptr;
	auto bitmap = std::make_shared<Bitmap>(size, size, PixelFormat32bppARGB);
	if (!bitmap || bitmap->GetLastStatus() != Ok) return nullptr;
	Rect lockRect(0, 0, size, size);
	BitmapData data{};
	if (bitmap->LockBits(&lockRect, ImageLockModeWrite, PixelFormat32bppARGB, &data) != Ok)
		return nullptr;
	for (int y = 0; y < size; ++y) {
		BYTE* dst = static_cast<BYTE*>(data.Scan0) + static_cast<ptrdiff_t>(y) * data.Stride;
		for (int x = 0; x < size; ++x) {
			const size_t i = static_cast<size_t>(y * size + x) * 4;
			// diff 是"被背景透出来的量"，最大通道最能代表真实的透明度。
			int spill = 0;
			for (int c = 0; c < 3; ++c) {
				const int diff = static_cast<int>(onWhite[i + c]) - static_cast<int>(onBlack[i + c]);
				if (diff > spill) spill = diff;
			}
			if (spill < 0) spill = 0;
			const int opacity = 255 - spill;
			if (opacity <= 0) {
				dst[x * 4 + 0] = dst[x * 4 + 1] = dst[x * 4 + 2] = dst[x * 4 + 3] = 0;
				continue;
			}
			for (int c = 0; c < 3; ++c) {
				// onBlack 是 C·a，除回去才是直通 alpha 的颜色。
				int value = static_cast<int>(onBlack[i + c]) * 255 / opacity;
				dst[x * 4 + c] = static_cast<BYTE>(value > 255 ? 255 : value);
			}
			dst[x * 4 + 3] = static_cast<BYTE>(opacity);
		}
	}
	bitmap->UnlockBits(&data);
	return bitmap;
}

// 进程图标缓存：按 exe 路径缓存 16x16 位图。
// 只在真正画到某一行时才去问 Shell，所以打开列表只需为可见的十来行付代价，
// 不会因为系统里有 300 个进程就先等 300 次 SHGetFileInfo。
std::unordered_map<std::wstring, std::shared_ptr<Bitmap>>& ProcessIconCache()
{
	static std::unordered_map<std::wstring, std::shared_ptr<Bitmap>> cache;
	return cache;
}

Bitmap* ProcessIconFor(const std::wstring& path)
{
	if (path.empty()) return nullptr;
	std::wstring key = path;
	for (wchar_t& ch : key) ch = static_cast<wchar_t>(towlower(ch));
	auto& cache = ProcessIconCache();
	const auto found = cache.find(key);
	if (found != cache.end()) return found->second.get();
	std::shared_ptr<Bitmap> bitmap;
	SHFILEINFOW info{};
	if (SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_ICON | SHGFI_SMALLICON)
		&& info.hIcon) {
		bitmap = MakeIconBitmap(info.hIcon, 16);
		DestroyIcon(info.hIcon);
	}
	// 失败也记进缓存（存空指针），避免每次重绘都再问一遍受保护进程。
	cache.emplace(key, bitmap);
	return bitmap.get();
}

// 和字体缓存一样，位图必须在 GdiplusShutdown 之前释放。
void ClearProcessIconCache()
{
	ProcessIconCache().clear();
}

void MainWindow::PaintInjection(Gdiplus::Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const float h = static_cast<float>(height) - y - 20;
	const Color surface = C(darkMode, 248, 251, 249, 31, 37, 35);
	const Color titleColor = C(darkMode, 42, 49, 46, 220, 229, 225);
	const Color secondary = C(darkMode, 98, 106, 102, 159, 171, 165);
	const Color hairline = C(darkMode, 226, 234, 229, 44, 52, 48);
	// 宿主数量由工作线程回调写入，绘制前拷一份，免得 wstring 读到一半被改。
	bool eduOn = true;
	int eduCount = 0;
	std::wstring eduSummary;
	std::wstring eduInstalled;
	{
		std::lock_guard<std::mutex> guard(stateMutex);
		eduOn = eduCompatAutoInject;
		eduCount = eduHostCount;
		eduSummary = eduHostSummary;
		eduInstalled = eduInstalledSummary;
	}
	SoftShadow(g, RectF(x, y, w, h), 12, darkMode);
	FillRound(g, RectF(x, y, w, h), 12, C(darkMode, 255, 255, 255, 33, 40, 37));
	Text(g, L"\u8fdb\u7a0b\u6ce8\u5165\u4e0e\u7535\u5b50\u6559\u5ba4", x + 24, y + 22, w - 48, 26, 15, FontStyleBold, titleColor);
	Text(g, L"\u628a hooks DLL \u6ce8\u5165\u5230\u4f60\u9009\u4e2d\u7684\u8fdb\u7a0b\uff1a\u70b9\u4e0b\u65b9\u6309\u94ae\u4f1a\u6253\u5f00\u8fdb\u7a0b\u5217\u8868\uff0c\u6309\u540d\u79f0\u6216 PID \u8fc7\u6ee4\u540e\u9009\u4e2d\u5373\u53ef\uff0c32 / 64 \u4f4d\u81ea\u52a8\u8bc6\u522b\u3002", x + 24, y + 54, w - 48, 22, 11, FontStyleRegular, secondary);
	Text(g, L"\u9ed8\u8ba4\u88c5 34 \u9879\u6709\u5e8f\u8868\uff1bini [CustomInject] Mode=minimal \u53ef\u8df3\u8fc7\u6781\u57df\u4e13\u5c5e\u94a9\u5b50\u3002\u7cfb\u7edf\u5173\u952e\u8fdb\u7a0b\u4e5f\u53ef\u9009\uff0c\u6807\u300c\u7cfb\u7edf\u300d\u4ec5\u4f5c\u63d0\u793a\u3002", x + 24, y + 78, w - 48, 22, 11, FontStyleRegular, secondary);

	// 自动接管开关。以前只能改 ini 的 EduCompatAutoInject，界面上没有入口，
	// 用户既不知道程序会自己往别的教室进程里注东西，也没法关掉。
	{
		const float cardX = x + 24;
		const float cardY = y + 108;
		const float cardW = w - 48;
		eduCompatToggleRect = { static_cast<LONG>(cardX), static_cast<LONG>(cardY),
			static_cast<LONG>(cardX + cardW), static_cast<LONG>(cardY + 64) };
		FillRound(g, RectF(cardX, cardY, cardW, 64), 12,
			Blend(C(darkMode, 248, 251, 249, 31, 37, 35),
				C(darkMode, 220, 237, 231, 49, 63, 58), hoverProgress[113]));
		Text(g, L"\u81ea\u52a8\u63a5\u7ba1\u5176\u4ed6\u7535\u5b50\u6559\u5ba4", cardX + 16, cardY + 10, cardW - 100, 20, 11,
			FontStyleBold, titleColor);
		std::wstring detail;
		if (!eduOn)
			detail = L"\u5df2\u5173\u95ed\uff1a\u4e0d\u4f1a\u81ea\u52a8\u6ce8\u5165\u65b0\u8fdb\u7a0b\uff0c\u4e0b\u9762\u7684\u624b\u52a8\u6ce8\u5165\u4e0d\u53d7\u5f71\u54cd";
		else if (!eduSummary.empty())
			detail = eduCount > 0 ? (L"\u5f53\u524d\u5df2\u63a5\u7ba1 " + eduSummary)
				: (L"\u68c0\u6d4b\u5230 " + eduSummary + L" \u5728\u8fd0\u884c\uff0c\u7b49\u5f85\u63a5\u7ba1");
		else if (!eduInstalled.empty())
			detail = L"\u5df2\u5b89\u88c5\u672a\u8fd0\u884c\uff1a" + eduInstalled + L"\uff08\u83dc\u5355\u53ef\u542f\u52a8\uff09";
		else
			detail = L"\u8bc6\u522b\u5230 \u4f3d\u5361\u4ed6\u5361 / \u7ea2\u8718\u86db / \u8054\u60f3\u4f20\u5947 \u5b66\u751f\u7aef\u65f6\u81ea\u52a8\u6ce8\u5165\uff0c\u4e0d\u7528\u624b\u52a8\u9009";
		Text(g, detail.c_str(), cardX + 16, cardY + 36, cardW - 100, 17, 10, FontStyleRegular, secondary);
		const float knobMotion = AnimateToggle(20, eduOn);
		FillRound(g, RectF(cardX + cardW - 60, cardY + 19, 44, 26), 13,
			Blend(C(darkMode, 116, 124, 120, 97, 108, 103),
				C(darkMode, 0, 107, 95, 130, 213, 199), knobMotion));
		SolidBrush knob(Blend(C(darkMode, 245, 247, 245, 219, 225, 222),
			C(darkMode, 255, 255, 255, 0, 55, 49), knobMotion));
		g.FillEllipse(&knob, RectF(cardX + cardW - (56.0f - knobMotion * 18.0f), cardY + 23, 18, 18));
	}

	const float by = y + 188;
	const float bw = 150.0f;
	const wchar_t* labels[] = { L"\u6ce8\u5165\u5230\u6307\u5b9a\u8fdb\u7a0b", L"\u5378\u8f7d", L"\u5237\u65b0\u5217\u8868" };
	for (int i = 0; i < 3; ++i) {
		const float bx = x + 24 + i * (bw + 12.0f);
		customInjectRects[i] = { static_cast<LONG>(bx), static_cast<LONG>(by),
			static_cast<LONG>(bx + bw), static_cast<LONG>(by + 40) };
		PaintButton(g, RectF(bx, by, bw, 40), labels[i], 110 + i,
			i == 1 ? ButtonStyle::Danger : (i == 0 ? ButtonStyle::Primary : ButtonStyle::Tonal), 10.0f);
	}
	Text(g, customInjectStatus.c_str(), x + 24, y + 244, w - 48, 24, 11, FontStyleBold, titleColor);
	const float listY = y + 278;
	const float listH = (std::max)(110.0f, h - 312.0f);
	FillRound(g, RectF(x + 24, listY, w - 48, listH), 12, surface);
	StrokeRound(g, RectF(x + 24, listY, w - 48, listH), 12, hairline);
	const std::wstring list = customInjectList.empty()
		? std::wstring(L"\uff08\u6682\u65e0\u81ea\u5b9a\u4e49\u6ce8\u5165\u8fdb\u7a0b\uff09") : customInjectList;
	size_t start = 0;
	float lineY = listY + 16;
	while (start < list.size() && lineY < listY + listH - 18) {
		const size_t end = list.find(L'\n', start);
		const std::wstring line = list.substr(start,
			end == std::wstring::npos ? std::wstring::npos : end - start);
		Text(g, line.c_str(), x + 40, lineY, w - 80, 20, 11, FontStyleRegular, titleColor);
		if (end == std::wstring::npos) break;
		start = end + 1;
		lineY += 22.0f;
	}
}

// ---- 进程选择器 -----------------------------------------------------------
// 原先用原生输入框让用户自己敲 PID 或进程名：敲错就得重来，
// 而且那个框是直角灰底 + 系统标题栏，和这套圆角卡片是两套皮。
// 现在改成窗口内自绘模态：搜索框 + 可滚动进程表 + 页脚动作区。

void MainWindow::OpenProcessPicker(bool unload)
{
	processPicker.mode = unload ? ProcessPickerMode::Unload : ProcessPickerMode::Inject;
	processPicker.appear = 0.0f;
	processPicker.filter.clear();
	processPicker.status.clear();
	processPicker.cursor = -1;
	processPicker.anchor = -1;
	processPicker.scroll = 0;
	processPicker.hoverRow = -1;
	if (hotkeyCaptureIndex >= 0) hotkeyCaptureIndex = -1;
	RefreshProcessPicker();
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	SetForegroundWindow(_hWnd);
	SetFocus(_hWnd);
	// 搜索框必须是真控件才收得到输入法：自绘的矩形框没有焦点、没有光标、
	// 也不在任何输入上下文中，中文输入时的组合串（WM_IME_CHAR）一律丢掉。
	EnsureProcessPickerSearchEdit();
	if (processPickerSearchEdit) {
		SetWindowTextW(processPickerSearchEdit, L"");
		PositionProcessPickerSearchEdit();
		ShowWindow(processPickerSearchEdit, SW_SHOW);
		SetFocus(processPickerSearchEdit);
	}
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::CloseProcessPicker()
{
	// 后台注入/卸载还没跑完：不让关。结果按弹窗条目逐个回来，中途关掉
	// 后面的回调就没有落点了，用户也看不到哪些失败。
	if (processPicker.busy) return;
	if (processPickerSearchEdit) {
		ShowWindow(processPickerSearchEdit, SW_HIDE);
		if (GetFocus() == processPickerSearchEdit) SetFocus(_hWnd);
	}
	processPicker.mode = ProcessPickerMode::None;
	processPicker.appear = 0.0f;
	processPicker.hoverRow = -1;
	processPicker.status.clear();
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

// 搜索框的输入部分交给原生 EDIT，父窗口只负责画圆角底和描边。
// 之前它是纯自绘的：没有焦点、没有光标、Tab 顺序里也没有它，主窗口只接 WM_CHAR。
// 用中文输入法时字母先被 IME 吃掉，提交后才发 WM_IME_CHAR，这里没人处理 ——
// 所以那个框在中文输入法下"点了没反应"，看着就像拿不到焦点。
// 换成 EDIT 后光标、选区、系统剪贴板、右键菜单和输入法组合串都归系统管，
// 这边只需要把文本回灌给过滤器。
void MainWindow::EnsureProcessPickerSearchEdit()
{
	if (processPickerSearchEdit) return;
	processPickerSearchEdit = CreateWindowExW(0, L"EDIT", L"",
		WS_CHILD | ES_AUTOHSCROLL | ES_LEFT,
		0, 0, 10, 10, _hWnd,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(kProcessPickerSearch)),
		JTAppGetInstanceDirect(), nullptr);
	if (!processPickerSearchEdit) return;
	SendMessageW(processPickerSearchEdit, WM_SETFONT,
		reinterpret_cast<WPARAM>(controlFont), TRUE);
	// 占位符交给系统的 cue banner（comctl32 v6 由 App.cpp 的 manifestdependency 引入）。
	SendMessageW(processPickerSearchEdit, EM_SETCUEBANNER, TRUE,
		reinterpret_cast<LPARAM>(L"\u6309\u8fdb\u7a0b\u540d / PID \u8fc7\u6ee4"));
	processPickerSearchEditProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
		processPickerSearchEdit, GWLP_WNDPROC,
		reinterpret_cast<LONG_PTR>(ProcessPickerSearchProc)));
}

void MainWindow::PositionProcessPickerSearchEdit()
{
	if (!processPickerSearchEdit || !ProcessPickerVisible()) return;
	RECT client{};
	GetClientRect(_hWnd, &client);
	const PickerGeometry geom = ComputePickerGeometry(ToLogical(client.right), ToLogical(client.bottom));
	RECT target{};
	target.left = ToPhysical(static_cast<int>(geom.search.X));
	target.top = ToPhysical(static_cast<int>(geom.search.Y));
	target.right = ToPhysical(static_cast<int>(geom.search.GetRight()));
	target.bottom = ToPhysical(static_cast<int>(geom.search.GetBottom()));
	// 圆角画在父窗口上，EDIT 是方的：四周各让 10 / 7 像素，贴边会把圆角削掉。
	InflateRect(&target, -ToPhysical(10), -ToPhysical(7));
	RECT current{};
	GetWindowRect(processPickerSearchEdit, &current);
	MapWindowPoints(HWND_DESKTOP, _hWnd, reinterpret_cast<POINT*>(&current), 2);
	if (EqualRect(&current, &target)) return;
	SetWindowPos(processPickerSearchEdit, HWND_TOP, target.left, target.top,
		target.right - target.left, target.bottom - target.top, SWP_NOACTIVATE);
}

void MainWindow::SyncProcessPickerFilterFromEdit()
{
	if (!processPickerSearchEdit) return;
	wchar_t buffer[64] = {};
	GetWindowTextW(processPickerSearchEdit, buffer, _countof(buffer));
	std::wstring text(buffer);
	// 上限和原来手打时一致，免得整段粘进来把匹配拖慢。
	if (text.size() > 32) text.resize(32);
	if (text == processPicker.filter) return;
	processPicker.filter = std::move(text);
	RebuildProcessPickerVisible();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

LRESULT CALLBACK MainWindow::ProcessPickerSearchProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	MainWindow* self = currentMainWindow;
	switch (message) {
	case WM_KEYDOWN:
		if (self) {
			switch (wParam) {
			// 这些键归列表：光标行、翻页、执行、取消。EDIT 只管文字和左右移动。
			case VK_UP:
			case VK_DOWN:
			case VK_PRIOR:
			case VK_NEXT:
			case VK_RETURN:
			case VK_ESCAPE:
				self->HandleProcessPickerKey(WM_KEYDOWN, wParam);
				return 0;
			case VK_TAB:
				self->MoveFocus((GetKeyState(VK_SHIFT) & 0x8000) != 0);
				return 0;
			default:
				break;
			}
		}
		break;
	case WM_CHAR:
		// 上面已经处理过的控制字符别再漏进文本框。
		if (wParam == L'\r' || wParam == L'\n' || wParam == L'\t' || wParam == 0x1B) return 0;
		break;
	case WM_MOUSEWHEEL:
		// EDIT 会把滚轮当成滚文本，这里改成滚列表。lParam 本来就是屏幕坐标，
		// 父窗口的 WM_MOUSEWHEEL 分支自己会转换。
		PostMessageW(self ? self->_hWnd : GetParent(hwnd), WM_MOUSEWHEEL, wParam, lParam);
		return 0;
	default:
		break;
	}
	WNDPROC base = (self && self->processPickerSearchEditProc)
		? self->processPickerSearchEditProc : DefWindowProcW;
	return CallWindowProcW(base, hwnd, message, wParam, lParam);
}

void MainWindow::RefreshProcessPicker()
{
	processPicker.entries.clear();
	int injectedCount = 0;
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot != INVALID_HANDLE_VALUE) {
		PROCESSENTRY32W entry{};
		entry.dwSize = sizeof(entry);
		if (Process32FirstW(snapshot, &entry)) {
			do {
				ProcessPickerEntry item;
				item.pid = entry.th32ProcessID;
				item.name = entry.szExeFile;
				if (item.name.empty()) continue;
				item.self = IsPickerSelfProcess(item.pid);
				item.critical = IsCriticalPickerProcess(item.name);
				item.injected = currentWorker && currentWorker->IsCustomInjected(item.pid);
				if (item.injected) ++injectedCount;
				// 系统进程也探测：它们照样能被选中注入，位数得显示出来。
				ProbePickerProcess(item.pid, &item.path, &item.is64, &item.bitnessKnown);
				processPicker.entries.push_back(std::move(item));
			} while (Process32NextW(snapshot, &entry));
		}
		CloseHandle(snapshot);
	}
	// 已注入的排最前（卸载时第一眼就能看到），训练器自身垫底，中间按名字排。
	std::stable_sort(processPicker.entries.begin(), processPicker.entries.end(),
		[](const ProcessPickerEntry& left, const ProcessPickerEntry& right) {
			if (left.self != right.self) return !left.self;
			if (left.injected != right.injected) return left.injected;
			return _wcsicmp(left.name.c_str(), right.name.c_str()) < 0;
		});
	processPicker.scroll = 0;
	// 列表重建了，勾选位跟着重建：宁可让用户重勾，也不能让下标和别的进程错位。
	processPicker.checked.assign(processPicker.entries.size(), 0);
	RebuildProcessPickerVisible();
	WCHAR summary[128] = {};
	swprintf_s(summary, L"\u5171 %d \u4e2a\u8fdb\u7a0b\uff0c\u5df2\u6ce8\u5165 %d \u4e2a",
		static_cast<int>(processPicker.entries.size()), injectedCount);
	processPicker.status = summary;
}

void MainWindow::RebuildProcessPickerVisible()
{
	processPicker.visible.clear();
	std::wstring filter = processPicker.filter;
	for (wchar_t& ch : filter) ch = static_cast<wchar_t>(towlower(ch));
	for (int index = 0; index < static_cast<int>(processPicker.entries.size()); ++index) {
		const ProcessPickerEntry& item = processPicker.entries[static_cast<size_t>(index)];
		if (filter.empty()) {
			processPicker.visible.push_back(index);
			continue;
		}
		std::wstring name = item.name;
		for (wchar_t& ch : name) ch = static_cast<wchar_t>(towlower(ch));
		std::wstring path = item.path;
		for (wchar_t& ch : path) ch = static_cast<wchar_t>(towlower(ch));
		const std::wstring pid = std::to_wstring(item.pid);
		if (name.find(filter) != std::wstring::npos || path.find(filter) != std::wstring::npos
			|| pid.find(filter) != std::wstring::npos)
			processPicker.visible.push_back(index);
	}
	// 过滤条件变了，焦点行不一定还在；落到第一个可注入的进程上。勾选不受影响。
	processPicker.cursor = -1;
	for (int i = 0; i < static_cast<int>(processPicker.visible.size()); ++i) {
		const ProcessPickerEntry& item =
			processPicker.entries[static_cast<size_t>(processPicker.visible[static_cast<size_t>(i)])];
		if (!item.self) { processPicker.cursor = i; break; }
	}
	processPicker.anchor = processPicker.cursor;
	processPicker.scroll = 0;
}

int MainWindow::HitProcessPickerAt(POINT point) const
{
	if (!ProcessPickerVisible()) return -1;
	if (!IsRectEmpty(&processPickerPrimaryRect) && Hit(processPickerPrimaryRect, point))
		return kProcessPickerPrimary;
	if (!IsRectEmpty(&processPickerSecondaryRect) && Hit(processPickerSecondaryRect, point))
		return kProcessPickerSecondary;
	if (!IsRectEmpty(&processPickerRefreshRect) && Hit(processPickerRefreshRect, point))
		return kProcessPickerRefresh;
	if (!IsRectEmpty(&processPickerSelectAllRect) && Hit(processPickerSelectAllRect, point))
		return kProcessPickerSelectAll;
	return -1;
}

void MainWindow::UpdateProcessPickerHover(POINT point)
{
	if (!ProcessPickerVisible()) return;
	const int target = HitProcessPickerAt(point);
	int row = -1;
	if (Hit(processPickerListRect, point)) {
		for (int i = 0; i < processPicker.rowCount; ++i) {
			if (!IsRectEmpty(&processPickerRowRects[static_cast<size_t>(i)]) &&
				Hit(processPickerRowRects[static_cast<size_t>(i)], point)) {
				row = i;
				break;
			}
		}
	}
	SetCursor(LoadCursorW(nullptr, (target >= 0 || row >= 0) ? IDC_HAND : IDC_ARROW));
	if (row != processPicker.hoverRow) {
		processPicker.hoverRow = row;
		InvalidateRect(_hWnd, nullptr, FALSE);
	}
	if (target != hoverTarget) {
		hoverTarget = target;
		EnsureAnimationTimer();
		InvalidateRect(_hWnd, nullptr, FALSE);
	}
}

bool MainWindow::HandleProcessPickerClick(POINT point)
{
	if (!ProcessPickerVisible()) return false;
	const int target = HitProcessPickerAt(point);
	if (target == kProcessPickerPrimary) {
		CommitProcessPicker();
		return true;
	}
	if (target == kProcessPickerSecondary) {
		CloseProcessPicker();
		return true;
	}
	if (target == kProcessPickerRefresh) {
		RefreshProcessPicker();
		InvalidateRect(_hWnd, nullptr, FALSE);
		return true;
	}
	if (target == kProcessPickerSelectAll) {
		// 全选只作用于当前过滤结果：用户搜了 "chrome" 之后点全选，不该把整机都勾上。
		bool allChecked = true;
		for (int index : processPicker.visible) {
			const ProcessPickerEntry& item = processPicker.entries[static_cast<size_t>(index)];
			if (item.self) continue;
			if (!processPicker.checked[static_cast<size_t>(index)]) { allChecked = false; break; }
		}
		for (int index : processPicker.visible) {
			const ProcessPickerEntry& item = processPicker.entries[static_cast<size_t>(index)];
			if (item.self) continue;
			processPicker.checked[static_cast<size_t>(index)] = allChecked ? 0 : 1;
		}
		InvalidateRect(_hWnd, nullptr, FALSE);
		return true;
	}
	if (Hit(processPickerListRect, point)) {
		for (int row = 0; row < processPicker.rowCount; ++row) {
			if (IsRectEmpty(&processPickerRowRects[static_cast<size_t>(row)]) ||
				!Hit(processPickerRowRects[static_cast<size_t>(row)], point)) continue;
			const int index = processPicker.scroll + row;
			if (index < 0 || index >= static_cast<int>(processPicker.visible.size())) break;
			const size_t entryIndex = static_cast<size_t>(processPicker.visible[static_cast<size_t>(index)]);
			const ProcessPickerEntry& item = processPicker.entries[entryIndex];
			if (item.self) {
				processPicker.status = L"\u4e0d\u80fd\u6ce8\u5165 Dzjs Trainer \u81ea\u8eab";
				InvalidateRect(_hWnd, nullptr, FALSE);
				return true;
			}
			const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
			if (shift && processPicker.anchor >= 0) {
				// Shift 连选：从锚点到当前行整段勾上（锚点那行原本没勾就全勾，勾了就全取消）。
				const size_t anchorIndex = static_cast<size_t>(
					processPicker.visible[static_cast<size_t>(processPicker.anchor)]);
				const unsigned char want = processPicker.checked[anchorIndex] ? 0 : 1;
				const int from = (std::min)(processPicker.anchor, index);
				const int to = (std::max)(processPicker.anchor, index);
				for (int i = from; i <= to; ++i) {
					const size_t target2 = static_cast<size_t>(
						processPicker.visible[static_cast<size_t>(i)]);
					if (!processPicker.entries[target2].self)
						processPicker.checked[target2] = want;
				}
			}
			else {
				// 单击（含 Ctrl+单击）就是切换这一行 —— 这套列表没有单独的复选框列，
				// 点一下即勾选比"先选中再按空格"少一步。
				processPicker.checked[entryIndex] = processPicker.checked[entryIndex] ? 0 : 1;
				processPicker.anchor = index;
			}
			processPicker.cursor = index;
			InvalidateRect(_hWnd, nullptr, FALSE);
			return true;
		}
		return true;
	}
	// 点卡片外的遮罩等于取消，和 MD3 的 scrim 行为一致。
	if (!Hit(processPickerCardRect, point)) {
		CloseProcessPicker();
		return true;
	}
	return true;
}

bool MainWindow::HandleProcessPickerKey(UINT key, WPARAM wParam)
{
	if (!ProcessPickerVisible()) return false;
	const int count = static_cast<int>(processPicker.visible.size());
	const int rows = (std::max)(1, processPicker.rowCount);
	auto clampScroll = [&]() {
		const int maxScroll = (std::max)(0, count - rows);
		processPicker.scroll = (std::max)(0, (std::min)(maxScroll, processPicker.scroll));
	};
	auto moveCursor = [&](int step) {
		if (count <= 0) return;
		int index = processPicker.cursor < 0 ? (step > 0 ? -1 : 0) : processPicker.cursor;
		for (int guard = 0; guard < count; ++guard) {
			index += step;
			if (index < 0) index = count - 1;
			if (index >= count) index = 0;
			const ProcessPickerEntry& item = processPicker.entries[
				static_cast<size_t>(processPicker.visible[static_cast<size_t>(index)])];
			if (!item.self) { processPicker.cursor = index; break; }
		}
		if (processPicker.cursor >= 0) {
			if (processPicker.cursor < processPicker.scroll)
				processPicker.scroll = processPicker.cursor;
			else if (processPicker.cursor >= processPicker.scroll + rows)
				processPicker.scroll = processPicker.cursor - rows + 1;
		}
		clampScroll();
		InvalidateRect(_hWnd, nullptr, FALSE);
	};
	// 空格 / Ctrl+空格：切换光标行的勾选；按住 Shift 时从锚点连选到光标行。
	auto toggleCursor = [&]() {
		if (processPicker.cursor < 0 || processPicker.cursor >= count) return;
		const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
		if (shift && processPicker.anchor >= 0) {
			const size_t anchorIndex = static_cast<size_t>(
				processPicker.visible[static_cast<size_t>(processPicker.anchor)]);
			const unsigned char want = processPicker.checked[anchorIndex] ? 0 : 1;
			const int from = (std::min)(processPicker.anchor, processPicker.cursor);
			const int to = (std::max)(processPicker.anchor, processPicker.cursor);
			for (int i = from; i <= to; ++i) {
				const size_t index = static_cast<size_t>(processPicker.visible[static_cast<size_t>(i)]);
				if (!processPicker.entries[index].self) processPicker.checked[index] = want;
			}
		}
		else {
			const size_t index = static_cast<size_t>(
				processPicker.visible[static_cast<size_t>(processPicker.cursor)]);
			processPicker.checked[index] = processPicker.checked[index] ? 0 : 1;
			processPicker.anchor = processPicker.cursor;
		}
		InvalidateRect(_hWnd, nullptr, FALSE);
	};
	auto toggleSelectAll = [&]() {
		bool allChecked = true;
		for (int index : processPicker.visible) {
			const ProcessPickerEntry& item = processPicker.entries[static_cast<size_t>(index)];
			if (item.self) continue;
			if (!processPicker.checked[static_cast<size_t>(index)]) { allChecked = false; break; }
		}
		for (int index : processPicker.visible) {
			const ProcessPickerEntry& item = processPicker.entries[static_cast<size_t>(index)];
			if (item.self) continue;
			processPicker.checked[static_cast<size_t>(index)] = allChecked ? 0 : 1;
		}
		InvalidateRect(_hWnd, nullptr, FALSE);
	};

	// 焦点在弹窗按钮上时字符走主窗口的 WM_CHAR，会和 EDIT 里的文本分叉；
	// 这里把 EDIT 拉回来对齐，免得下次点进搜索框看见的还是旧内容。
	auto syncEditText = [this]() {
		if (!processPickerSearchEdit) return;
		wchar_t current[64] = {};
		GetWindowTextW(processPickerSearchEdit, current, _countof(current));
		if (processPicker.filter != current)
			SetWindowTextW(processPickerSearchEdit, processPicker.filter.c_str());
	};

	if (key == WM_CHAR) {
		const wchar_t ch = static_cast<wchar_t>(wParam);
		if (ch == L'\b') {
			if (!processPicker.filter.empty()) {
				processPicker.filter.pop_back();
				RebuildProcessPickerVisible();
				syncEditText();
				InvalidateRect(_hWnd, nullptr, FALSE);
			}
			return true;
		}
		// 回车 / Esc / Tab 由 WM_KEYDOWN 统一处理，这里别重复插入控制字符。
		if (ch >= 0x20 && ch != 0x7F && processPicker.filter.size() < 32) {
			processPicker.filter.push_back(ch);
			RebuildProcessPickerVisible();
			syncEditText();
			InvalidateRect(_hWnd, nullptr, FALSE);
		}
		return true;
	}

	switch (wParam) {
	case VK_ESCAPE: CloseProcessPicker(); return true;
	case VK_RETURN: CommitProcessPicker(); return true;
	case VK_UP: moveCursor(-1); return true;
	case VK_DOWN: moveCursor(1); return true;
	case VK_SPACE: toggleCursor(); return true;
	case VK_PRIOR:
		processPicker.scroll -= rows;
		clampScroll();
		InvalidateRect(_hWnd, nullptr, FALSE);
		return true;
	case VK_NEXT:
		processPicker.scroll += rows;
		clampScroll();
		InvalidateRect(_hWnd, nullptr, FALSE);
		return true;
	case 'A':
		if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) { toggleSelectAll(); return true; }
		return true;
	default:
		// 弹窗是模态的：其余按键一律吃掉，别漏到底下的页面去。
		return true;
	}
}

void MainWindow::CommitProcessPicker()
{
	if (!ProcessPickerVisible()) return;
	// 勾了的全都做；一个都没勾时退回光标行 —— 单选用鼠标点一下、回车就走，不用再按空格。
	std::vector<size_t> targets;
	for (size_t i = 0; i < processPicker.checked.size() && i < processPicker.entries.size(); ++i)
		if (processPicker.checked[i] && !processPicker.entries[i].self) targets.push_back(i);
	if (targets.empty() && processPicker.cursor >= 0
		&& processPicker.cursor < static_cast<int>(processPicker.visible.size())) {
		const size_t index = static_cast<size_t>(
			processPicker.visible[static_cast<size_t>(processPicker.cursor)]);
		if (!processPicker.entries[index].self) targets.push_back(index);
	}
	if (targets.empty()) {
		processPicker.status = L"\u5148\u52fe\u9009\u4e00\u4e2a\u8fdb\u7a0b";
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (!currentWorker) {
		processPicker.status = L"\u63a7\u5236\u5668\u672a\u5c31\u7eea";
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (processPicker.busy) return;
	// 用 PID 而不是名字：同名进程可能有多个实例，按名字会命中不确定的那个。
	// 目标快照在这里定下来，之后刷新列表不影响这一轮。
	processPicker.busy = true;
	processPicker.jobUnload = processPicker.mode == ProcessPickerMode::Unload;
	processPicker.jobItems.clear();
	for (size_t index : targets) {
		if (index >= processPicker.entries.size()) continue;
		ProcessPickerState::JobItem job;
		job.pid = processPicker.entries[index].pid;
		job.name = processPicker.entries[index].name;
		processPicker.jobItems.push_back(std::move(job));
	}
	processPicker.jobNext = 0;
	processPicker.jobSucceeded = 0;
	processPicker.jobFailed.clear();
	processPicker.jobLastStatus.clear();
	StartNextProcessPickerJob();
}

void MainWindow::StartNextProcessPickerJob()
{
	if (!processPicker.busy) return;
	if (!currentWorker || processPicker.jobNext >= processPicker.jobItems.size()) {
		FinishProcessPickerJob();
		return;
	}
	// 每个目标都可能要等 64 位助手最多 40 秒：只发请求给 worker 后台线程，
	// UI 线程画完「正在处理 x/y」立刻回去泵消息，窗口不会因此卡成未响应。
	WCHAR progress[96] = {};
	swprintf_s(progress, processPicker.jobUnload ? L"\u6b63\u5728\u5378\u8f7d %d/%d\u2026" : L"\u6b63\u5728\u6ce8\u5165 %d/%d\u2026",
		static_cast<int>(processPicker.jobNext + 1), static_cast<int>(processPicker.jobItems.size()));
	processPicker.status = progress;
	InvalidateRect(_hWnd, nullptr, FALSE);
	currentWorker->RequestCustomInject(processPicker.jobItems[processPicker.jobNext].pid, processPicker.jobUnload);
}

void MainWindow::OnCustomInjectResult(DWORD pid, bool unload, bool ok, LPCWSTR status)
{
	const std::wstring statusCopy = status ? status : L"";
	RunOnUi([this, pid, unload, ok, statusCopy] {
		if (!processPicker.busy) return;
		if (processPicker.jobNext >= processPicker.jobItems.size()) return;
		const ProcessPickerState::JobItem& item = processPicker.jobItems[processPicker.jobNext];
		if (item.pid != pid) return;
		const std::wstring lastStatus = statusCopy.empty()
			? (ok ? std::wstring(L"\u64cd\u4f5c\u5b8c\u6210") : std::wstring(L"\u64cd\u4f5c\u5931\u8d25")) : statusCopy;
		processPicker.jobLastStatus = lastStatus;
		if (ok) ++processPicker.jobSucceeded;
		else processPicker.jobFailed.push_back(item.name);
		if (currentLogger)
			currentLogger->LogInfo(L"CustomInject ui unload=%d pid=%lu name=%s result=%d status=%s",
				unload, pid, item.name.c_str(), ok, lastStatus.c_str());
		++processPicker.jobNext;
		StartNextProcessPickerJob();
	});
}

void MainWindow::FinishProcessPickerJob()
{
	processPicker.busy = false;
	const bool unload = processPicker.jobUnload;
	const int succeeded = processPicker.jobSucceeded;
	const int total = static_cast<int>(processPicker.jobItems.size());
	const std::vector<std::wstring> failed = processPicker.jobFailed;
	const std::wstring lastStatus = processPicker.jobLastStatus;
	customInjectList = currentWorker ? currentWorker->GetCustomInjectedList() : L"";
	WCHAR summary[256] = {};
	if (failed.empty()) {
		swprintf_s(summary, unload ? L"\u5df2\u5378\u8f7d %d \u4e2a\u8fdb\u7a0b" : L"\u5df2\u6ce8\u5165 %d \u4e2a\u8fdb\u7a0b", total);
		customInjectStatus = summary;
		ShowFastTip(customInjectStatus.c_str());
		CloseProcessPicker();
		return;
	}
	if (succeeded == 0) {
		// 全部失败时把第一个失败原因整句摆出来，那比"N 个失败"有用得多。
		swprintf_s(summary, L"%d \u4e2a\u8fdb\u7a0b\u5168\u90e8\u5931\u8d25", total);
		customInjectStatus = summary;
		RefreshProcessPicker();
		processPicker.status = lastStatus.empty() ? customInjectStatus : lastStatus;
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	std::wstring names;
	for (size_t i = 0; i < failed.size() && i < 3; ++i) {
		if (!names.empty()) names += L"\u3001";
		names += failed[i];
	}
	if (failed.size() > 3) names += L" \u7b49";
	swprintf_s(summary, L"\u6210\u529f %d \u4e2a\uff0c\u5931\u8d25 %d \u4e2a\uff1a", succeeded,
		static_cast<int>(failed.size()));
	customInjectStatus = std::wstring(summary) + names;
	// 部分失败就留在弹窗里，让用户看到具体是哪些没成功。
	RefreshProcessPicker();
	processPicker.status = customInjectStatus;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::PaintAdvanced(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const float h = static_cast<float>(height) - y - 20;
	const Color surface = C(darkMode, 248, 251, 249, 31, 37, 35);
	const Color titleColor = C(darkMode, 42, 49, 46, 220, 229, 225);
	const Color secondary = C(darkMode, 98, 106, 102, 159, 171, 165);
	const Color fieldFill = C(darkMode, 255, 255, 255, 26, 33, 30);
	const Color hairline = C(darkMode, 226, 234, 229, 44, 52, 48);
	SoftShadow(g, RectF(x, y, w, h), 12, darkMode);
	FillRound(g, RectF(x, y, w, h), 12, C(darkMode, 255, 255, 255, 33, 40, 37));
	const wchar_t* tabs[] = { L"\u5e38\u89c4\u4e0e\u5feb\u6377\u952e", L"\u8c03\u8bd5\u4e0e\u517c\u5bb9\u6027" };
	for (int i = 0; i < 2; ++i) {
		const float tabX = x + 24 + i * 166.0f;
		advancedTabRects[i] = { static_cast<LONG>(tabX), static_cast<LONG>(y + 18), static_cast<LONG>(tabX + 156), static_cast<LONG>(y + 58) };
		const Color idle = Blend(C(darkMode, 235, 241, 238, 36, 43, 40), C(darkMode, 222, 231, 226, 45, 53, 49), hoverProgress[70 + i]);
		FillRound(g, RectF(tabX, y + 18, 156, 40), 20,
			advancedTab == i ? C(darkMode, 183, 232, 222, 42, 79, 72) : idle);
		Text(g, tabs[i], tabX, y + 29, 156, 20, 11, advancedTab == i ? FontStyleBold : FontStyleRegular,
			advancedTab == i ? C(darkMode, 0, 81, 72, 156, 240, 225) : C(darkMode, 60, 68, 64, 197, 207, 202), StringAlignmentCenter);
	}
	auto drawToggle = [&](int index, float cardX, float cardY, float cardW, LPCWSTR title, LPCWSTR detail, bool enabled) {
		advancedToggleRects[index] = { static_cast<LONG>(cardX), static_cast<LONG>(cardY), static_cast<LONG>(cardX + cardW), static_cast<LONG>(cardY + 64) };
		FillRound(g, RectF(cardX, cardY, cardW, 64), 12 ,
			Blend(C(darkMode, 248, 251, 249, 31, 37, 35), C(darkMode, 220, 237, 231, 49, 63, 58), hoverProgress[50 + index]));
		Text(g, title, cardX + 16, cardY + 12, cardW - 92, 20, 11, FontStyleBold, C(darkMode, 42, 49, 46, 220, 229, 225));
		Text(g, detail, cardX + 16, cardY + 36, cardW - 92, 17, 10, FontStyleRegular, C(darkMode, 98, 106, 102, 159, 171, 165));
		const float knobMotion = AnimateToggle(8 + index, enabled);
		FillRound(g, RectF(cardX + cardW - 60, cardY + 19, 44, 26), 13,
			Blend(C(darkMode, 116, 124, 120, 97, 108, 103), C(darkMode, 0, 107, 95, 130, 213, 199), knobMotion));
		SolidBrush knob(Blend(C(darkMode, 245, 247, 245, 219, 225, 222), C(darkMode, 255, 255, 255, 0, 55, 49), knobMotion));
		g.FillEllipse(&knob, RectF(cardX + cardW - (56.0f - knobMotion * 18.0f), cardY + 23, 18, 18));
	};
	// 原生控件自己带方形边框，所以这里先画一块圆角输入框，把控件放在框内 4px，
	// 控件背景色和框内填充色一致（见 WM_CTLCOLOR 里的分支），边缘就看不出来了。
	auto drawField = [&](const RectF& field, HWND control) {
		const bool focused = control && GetFocus() == control;
		FillRound(g, field, 10, fieldFill);
		StrokeRound(g, field, 10, focused ? C(darkMode, 0, 107, 95, 130, 213, 199) : hairline);
	};
	const float gap = 12.0f;
	const float cardW = (w - 60) / 2.0f;
	if (advancedTab == 0) {
		const wchar_t* titles[] = { L"\u7981\u7528\u5185\u6838\u9a71\u52a8", L"\u9a71\u52a8\u5c42\u81ea\u6211\u4fdd\u62a4", L"\u81ea\u52a8\u5f3a\u5236\u6e05\u7406", L"\u4e25\u683c\u7a97\u53e3\u63a7\u5236", L"\u9690\u85cf\u63a7\u5236\u8f93\u51fa", L"\u9690\u85cf\u4efb\u52a1\u680f\u56fe\u6807" };
		const wchar_t* details[] = { L"32 \u4f4d\u7cfb\u7edf\u9009\u9879", L"\u4ec5 32 \u4f4d\u7cfb\u7edf\u6709\u6548", L"\u64cd\u4f5c\u5931\u8d25\u65f6\u7ed3\u675f\u76f8\u5173\u8fdb\u7a0b", L"\u63a7\u5236\u6240\u6709\u6781\u57df\u7a97\u53e3", L"\u9690\u85cf\u5de6\u4e0a\u89d2\u8f93\u51fa\u7a97\u53e3", L"\u4ecd\u53ef\u4f7f\u7528\u5feb\u6377\u952e\u5524\u8d77" };
		bool values[] = { advDisableDriver, advSelfProtect, advAutoForceKill, advStrictWindow, advHideOutput, advHideTaskbar };
		const float slot = AdvancedToggleSlot(h);
		for (int i = 0; i < 6; ++i) {
			const int col = i % 2, row = i / 2;
			// 行卡片在槽位里垂直居中，槽位变大时不会贴着上一行。
			drawToggle(i, x + 24 + col * (cardW + gap),
				y + 78 + row * slot + (slot - 64.0f) / 2.0f, cardW, titles[i], details[i], values[i]);
		}
		const float hotkeyY = y + AdvancedHotkeyCardY(h);
		FillRound(g, RectF(x + 24, hotkeyY - 15.0f, w - 48, 1), 0.5f, hairline);
		const wchar_t* hotkeyTitles[] = { L"\u7d27\u6025\u5168\u5c4f\u5feb\u6377\u952e", L"\u663e\u793a / \u9690\u85cf\u4e3b\u7a97\u53e3" };
		const wchar_t* hotkeyHints[] = { L"\u628a\u6559\u5e08\u7aef\u753b\u9762\u5207\u5230\u66ff\u6362\u753b\u9762", L"\u4ece\u4efb\u610f\u754c\u9762\u5524\u56de\u8fd9\u4e2a\u7a97\u53e3" };
		for (int i = 0; i < 2; ++i) {
			const float cardX = x + 24 + i * (cardW + gap);
			FillRound(g, RectF(cardX, hotkeyY, cardW, 96), 12, surface);
			StrokeRound(g, RectF(cardX, hotkeyY, cardW, 96), 12, hairline);
			Text(g, hotkeyTitles[i], cardX + 16, hotkeyY + 12, cardW - 32, 20, 11, FontStyleBold, titleColor);
			Text(g, hotkeyHints[i], cardX + 16, hotkeyY + 33, cardW - 32, 17, 10, FontStyleRegular, secondary);
			const RectF field(cardX + 16, hotkeyY + 57, cardW - 32, 30);
			advancedHotkeyRect[i] = { static_cast<LONG>(field.X), static_cast<LONG>(field.Y),
				static_cast<LONG>(field.GetRight()), static_cast<LONG>(field.GetBottom()) };
			const bool capturing = hotkeyCaptureIndex == i;
			FillRound(g, field, 10, capturing ? C(darkMode, 232, 247, 242, 30, 56, 49) : fieldFill);
			StrokeRound(g, field, 10, capturing ? C(darkMode, 0, 152, 132, 106, 220, 203)
				: C(darkMode, 216, 226, 220, 46, 55, 51));
			const int value = i == 0 ? hotkeyFakeFullValue : hotkeyShowHideValue;
			const std::wstring label = capturing ? L"\u8bf7\u6309\u4e0b\u7ec4\u5408\u952e" : HotkeyDisplayText(value);
			Text(g, label.c_str(), field.X + 12, field.Y + 6, field.Width - 24, 20, 11,
				capturing ? FontStyleRegular : FontStyleBold,
				capturing ? C(darkMode, 0, 107, 95, 130, 213, 199) : C(darkMode, 38, 46, 43, 226, 234, 230));
		}
	}
	else {
		Text(g, L"\u7ed3\u675f\u8fdb\u7a0b\u65b9\u5f0f", x + 24, y + 78, 180, 22, 11, FontStyleBold, titleColor);
		const wchar_t* killLabels[] = { L"TerminateProcess", L"NtTerminateProcess", L"Kernel Mode" };
		for (int i = 0; i < 3; ++i) {
			const float bx = x + 24 + i * 154.0f;
			const bool pressed = pressTarget == 64 + i;
			const float sink = pressed ? 1.0f : 0.0f;
			advancedKillRects[i] = { static_cast<LONG>(bx), static_cast<LONG>(y + 108), static_cast<LONG>(bx + 144), static_cast<LONG>(y + 146) };
			FillRound(g, RectF(bx, y + 108 + sink, 144, 38), 19,
				advancedKillMode == i ? C(darkMode, 183, 232, 222, 42, 79, 72)
					: Blend(surface, C(darkMode, 226, 238, 232, 46, 58, 53), hoverProgress[64 + i]));
			Text(g, killLabels[i], bx, y + 118 + sink, 144, 18, 10, advancedKillMode == i ? FontStyleBold : FontStyleRegular,
				C(darkMode, 0, 81, 72, 177, 239, 228), StringAlignmentCenter);
		}
		Text(g, L"\u6ce8\u5165\u65b9\u5f0f", x + 24, y + 166, 180, 22, 11, FontStyleBold, titleColor);
		const wchar_t* injectLabels[] = { L"RemoteThread", L"HookDllStub" };
		for (int i = 0; i < 2; ++i) {
			const float bx = x + 24 + i * 154.0f;
			const bool pressed = pressTarget == 67 + i;
			const float sink = pressed ? 1.0f : 0.0f;
			advancedInjectRects[i] = { static_cast<LONG>(bx), static_cast<LONG>(y + 196), static_cast<LONG>(bx + 144), static_cast<LONG>(y + 234) };
			FillRound(g, RectF(bx, y + 196 + sink, 144, 38), 19,
				advancedInjectMode == i ? C(darkMode, 183, 232, 222, 42, 79, 72)
					: Blend(surface, C(darkMode, 226, 238, 232, 46, 58, 53), hoverProgress[67 + i]));
			Text(g, injectLabels[i], bx, y + 206 + sink, 144, 18, 10, advancedInjectMode == i ? FontStyleBold : FontStyleRegular,
				C(darkMode, 0, 81, 72, 177, 239, 228), StringAlignmentCenter);
		}
		const float intervalX = x + w - 214;
		Text(g, L"\u68c0\u6d4b\u95f4\u9694 (ms)", intervalX, y + 166, 190, 20, 11, FontStyleBold, titleColor);
		drawField(RectF(intervalX, y + 188, 190, 38), advancedControls[2]);
		const wchar_t* titles[] = { L"\u542f\u7528\u63a7\u5236\u5668", L"\u59cb\u7ec8\u68c0\u67e5\u66f4\u65b0", L"\u5f3a\u5236\u5b89\u88c5\u5230\u5f53\u524d\u76ee\u5f55", L"\u7981\u7528 WatchDog", L"\u6ce8\u5165 Master Helper", L"\u6ce8\u5165 64 \u4f4d Helper" };
		bool values[] = { advController, advAlwaysUpdate, advForceCurrentDir, advDisableWatchdog, advInjectMaster, advInject64 };
		// 六个开关铺到说明条上方，别都挤在页面上半截。
		const float compatSlot = (std::max)(68.0f, (std::min)(104.0f, (AdvancedHintBannerY(h) - 278.0f) / 3.0f));
		for (int i = 0; i < 6; ++i) {
			const int col = i % 2, row = i / 2;
			drawToggle(i, x + 24 + col * (cardW + gap),
				y + 260 + row * compatSlot + (compatSlot - 64.0f) / 2.0f,
				cardW, titles[i], L"\u9ad8\u7ea7\u9009\u9879\uff0c\u4fee\u6539\u540e\u8bf7\u4fdd\u5b58", values[i]);
		}
	}
	const float bannerY = y + AdvancedHintBannerY(h);
	FillRound(g, RectF(x + 24, bannerY, w - 48, 66), 12, surface);
	DrawIcon(g, 3, x + 44, bannerY + 24, C(darkMode, 0, 107, 95, 130, 213, 199), 18);
	Text(g, advancedTab == 0
		? L"\u5feb\u6377\u952e\u5728\u4efb\u610f\u754c\u9762\u90fd\u751f\u6548\uff1b\u70b9\u8f93\u5165\u6846\u540e\u76f4\u63a5\u6309\u4e0b\u7ec4\u5408\u952e\u5373\u53ef\u5f55\u5236\uff0cEsc \u6e05\u9664\u3002"
		: L"\u7ed3\u675f\u65b9\u5f0f\u4e0e\u6ce8\u5165\u65b9\u5f0f\u5f71\u54cd\u9a71\u52a8\u5c42\u884c\u4e3a\uff0c\u4fee\u6539\u540e\u4fdd\u5b58\u5e76\u91cd\u542f\u4e3b\u7a0b\u5e8f\u624d\u4f1a\u751f\u6548\u3002",
		x + 76, bannerY + 22, w - 128, 22, 10, FontStyleRegular, secondary);
	const float saveY = y + AdvancedSaveButtonY(h);
	advancedSaveRect = { static_cast<LONG>(x + w - 148), static_cast<LONG>(saveY), static_cast<LONG>(x + w - 24), static_cast<LONG>(saveY + 40) };
	PaintPrimaryButton(g, RectF(x + w - 148, saveY, 124, 40), L"\u4fdd\u5b58\u9ad8\u7ea7\u8bbe\u7f6e", 69);
}

void MainWindow::PaintNetwork(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const float h = static_cast<float>(height) - y - 20;
	// The original Teacher GUI is hosted as a child window inside this shell.
	{
		const Color surface = C(darkMode, 255, 255, 255, 33, 40, 37);
		const Color title = C(darkMode, 35, 42, 39, 222, 230, 226);
		const Color secondary = C(darkMode, 91, 99, 95, 166, 177, 171);
		SoftShadow(g, RectF(x, y, w, h), 12, darkMode);
		FillRound(g, RectF(x, y, w, h), 12, surface);
		const int hostX = 264;
		const int hostY = 170;
		// hostX 是卡片左内边距 16 处的 264，右边缘也要留同样的 16，
		// 原来减 24 会让宿主区比卡片宽出 4px，右上角露出一道白缝。
		const int hostW = std::max(560, width - hostX - 44);
		const int hostH = std::max(320, height - hostY - 24);
		teacherLaunchRect = { hostX, 120, hostX + 144, 154 };
		FillRound(g, RectF(static_cast<float>(hostX), static_cast<float>(hostY), static_cast<float>(hostW), static_cast<float>(hostH)), 12 ,
			C(darkMode, 248, 251, 249, 31, 37, 35));
		const bool teacherRunning = teacherProcess != nullptr && teacherChildWindow != nullptr;
		if (teacherRunning) {
			Text(g, L"\u5df2\u5d4c\u5165\u539f\u6559\u5e08\u7aef\u7a97\u53e3", hostX + 168, 126, w - 192, 24, 11, FontStyleBold, title);
			Text(g, L"\u4e0b\u65b9\u533a\u57df\u4e3a\u539f\u7a97\u53e3\u5185\u5bb9\uff0c\u53ef\u76f4\u63a5\u64cd\u4f5c\u3002", hostX + 168, 148, w - 192, 20, 10, FontStyleRegular, secondary);
		}
		else {
			// 宿主区没嵌入窗口时是一大片空白，这里补一个居中的空状态，
			// 否则整个页面看起来像加载失败。按钮旁边不再重复写一遍，
			// 否则同一句话在页面上出现两次。
			const float hostCenterX = hostX + hostW / 2.0f;
			const float hostCenterY = hostY + hostH / 2.0f;
			FillRound(g, RectF(hostCenterX - 34, hostCenterY - 86, 68, 68), 20,
				C(darkMode, 232, 241, 236, 41, 48, 44));
			DrawIcon(g, 5, hostCenterX - 15, hostCenterY - 67,
				C(darkMode, 96, 118, 110, 140, 156, 148), 30);
			Text(g, L"\u539f\u6559\u5e08\u7aef\u5df2\u5c31\u7eea\uff0c\u7b49\u5f85\u542f\u52a8",
				hostCenterX - 220, hostCenterY, 440, 28, 15, FontStyleBold, title, StringAlignmentCenter);
			Text(g, L"\u70b9\u51fb\u5de6\u4e0a\u89d2\u7684\u300c\u542f\u52a8\u6559\u5e08\u670d\u52a1\u300d\uff0c\u539f\u7aef\u7a97\u53e3\u4f1a\u5d4c\u5165\u5230\u8fd9\u4e2a\u533a\u57df",
				hostCenterX - 260, hostCenterY + 32, 520, 22, 11, FontStyleRegular, secondary, StringAlignmentCenter);
		}
		return;
	}
	// The teacher endpoint is rendered by this GDI+ page; its service is only a
	// native backend and never creates a second window.
	{
		const Color surface = C(darkMode, 255, 255, 255, 33, 40, 37);
		const Color field = C(darkMode, 248, 251, 249, 31, 37, 35);
		const Color title = C(darkMode, 35, 42, 39, 222, 230, 226);
		const Color secondary = C(darkMode, 91, 99, 95, 166, 177, 171);
		SoftShadow(g, RectF(x, y, w, h), 12, darkMode);
		FillRound(g, RectF(x, y, w, h), 12, surface);
		const int topY = static_cast<int>(y + 78);
		FillRound(g, RectF(x + 16, static_cast<float>(topY), w - 32, 54), 12, field);
		const bool teacherRunning = teacherBackend && teacherBackend->running;
		Text(g, teacherRunning ? L"\u6559\u5e08\u670d\u52a1\u8fd0\u884c\u4e2d" : L"\u6559\u5e08\u670d\u52a1\u672a\u542f\u52a8", x + 32, static_cast<float>(topY + 12), 180, 22, 11, FontStyleBold, title);
		Text(g, teacherRunning ? L"\u5df2\u76d1\u542c 4705 / \u4f1a\u8bdd\u7ec4\u64ad\uff0c\u6b63\u5728\u63a5\u6536\u5b66\u751f\u5217\u8868" : L"\u70b9\u51fb\u542f\u52a8\u6559\u5e08\u670d\u52a1\u5f00\u59cb\u81ea\u52a8\u53d1\u73b0", x + 220, static_cast<float>(topY + 14), w - 360, 20, 10, FontStyleRegular, secondary);
		const float cardY = y + 148;
		const float listW = std::min(520.0f, w * 0.46f);
		FillRound(g, RectF(x + 16, cardY, listW, h - 170), 12, field);
		FillRound(g, RectF(x + 28 + listW, cardY, w - listW - 44, h - 170), 12, field);
		Text(g, L"\u5b66\u751f\u5217\u8868", x + 32, cardY + 14, 180, 22, 11, FontStyleBold, title);
		Text(g, L"\u81ea\u52a8\u53d1\u73b0\u3001\u9884\u89c8\u3001\u4fe1\u606f\u3001\u804a\u5929\u548c\u8fdc\u7a0b\u63a7\u5236", x + 32, cardY + 38, listW - 32, 18, 10, FontStyleRegular, secondary);
		Text(g, L"\u5b66\u751f\u64cd\u4f5c", x + 44 + listW, cardY + 14, 180, 22, 11, FontStyleBold, title);
		Text(g, L"\u9009\u62e9\u5de6\u4fa7\u5b66\u751f\u540e\u53d1\u9001\u64cd\u4f5c", x + 44 + listW, cardY + 38, w - listW - 76, 18, 10, FontStyleRegular, secondary);
		const float previewX = x + 44 + listW;
		const float previewY = cardY + 252;
		const float previewW = std::max(260.0f, w - listW - 76.0f);
		const float previewH = std::max(132.0f, h - 170.0f - (previewY - cardY) - 16.0f);
		FillRound(g, RectF(previewX, previewY, previewW, previewH), 12, C(darkMode, 20, 25, 23, 255, 28, 25));
		Text(g, L"\u5c4f\u5e55\u9884\u89c8", previewX + 14, previewY + 12, 120, 20, 11, FontStyleBold, C(darkMode, 210, 218, 214, 190, 199, 194));
		Bitmap* preview = nullptr;
		if (teacherBackend) {
			if (teacherBackend->remote_bitmap && teacherBackend->remote_ip == teacherBackend->selected_ip) preview = teacherBackend->remote_bitmap.get();
			else if (!teacherBackend->latest_preview.empty() && teacherBackend->latest_preview != teacherBackend->displayed_preview) {
				teacherBackend->preview_bitmap = std::make_unique<Bitmap>(teacherBackend->latest_preview.wstring().c_str());
				teacherBackend->displayed_preview = teacherBackend->latest_preview;
				if (!teacherBackend->preview_bitmap || teacherBackend->preview_bitmap->GetLastStatus() != Ok) teacherBackend->preview_bitmap.reset();
				preview = teacherBackend->preview_bitmap.get();
			}
			else preview = teacherBackend->preview_bitmap.get();
		}
		if (preview && preview->GetWidth() > 0 && preview->GetHeight() > 0) {
			const float scale = std::min((previewW - 20.0f) / preview->GetWidth(), (previewH - 46.0f) / preview->GetHeight());
			const float drawW = preview->GetWidth() * std::max(0.05f, scale);
			const float drawH = preview->GetHeight() * std::max(0.05f, scale);
			g.DrawImage(preview, RectF(previewX + (previewW - drawW) * 0.5f, previewY + 38.0f + (previewH - 38.0f - drawH) * 0.5f, drawW, drawH));
		}
		else Text(g, L"\u9009\u62e9\u5b66\u751f\u540e\u70b9\u51fb\u5237\u65b0\u9884\u89c8", previewX + 16, previewY + previewH * 0.5f - 8, previewW - 32, 24, 11, FontStyleRegular,
			C(darkMode, 142, 151, 146, 150, 161, 155), StringAlignmentCenter);
		return;
	}
#if 0
	const float panelX = x + 16;
	const float panelW = w - 32;
	const float innerX = x + 32;
	const float innerW = w - 64;
	const float fieldW = std::max(174.0f, innerW - 422.0f);
	const Color surface = C(darkMode, 255, 255, 255, 33, 40, 37);
	const Color field = C(darkMode, 248, 251, 249, 31, 37, 35);
	const Color outline = C(darkMode, 116, 124, 120, 101, 113, 107);
	const Color title = C(darkMode, 35, 42, 39, 222, 230, 226);
	const Color secondary = C(darkMode, 91, 99, 95, 166, 177, 171);
	SoftShadow(g, RectF(x, y, w, h), 12, darkMode);
	FillRound(g, RectF(x, y, w, h), 12, surface);
	Text(g, L"\u7f51\u7edc\u8bca\u65ad\u4e0e\u6d88\u606f", innerX, y + 18, 300, 28, 17, FontStyleBold, title);
	Text(g, L"\u4f7f\u7528\u5c40\u57df\u7f51\u626b\u63cf\u3001\u7aef\u53e3\u68c0\u6d4b\u548c UDP \u5de5\u5177", innerX, y + 48, 420, 18, 10, FontStyleRegular, secondary);

	FillRound(g, RectF(panelX, y + 76, panelW, 72), 12, field);
	Text(g, L"\u76ee\u6807 IP", innerX, y + 100, 64, 20, 11, FontStyleBold, title);
	FillRound(g, RectF(innerX + 70, y + 91, fieldW + 8, 38), 12, field);
	StrokeRound(g, RectF(innerX + 70, y + 91, fieldW + 8, 38), 12, outline);
	Text(g, L"\u7aef\u53e3", innerX + 88 + fieldW, y + 100, 42, 20, 11, FontStyleBold, title);
	FillRound(g, RectF(innerX + 132 + fieldW, y + 91, 80, 38), 12, field);
	StrokeRound(g, RectF(innerX + 132 + fieldW, y + 91, 80, 38), 12, outline);

	FillRound(g, RectF(panelX, y + 156, panelW, 58), 12, field);
	Text(g, L"\u6d88\u606f", innerX, y + 177, 64, 20, 11, FontStyleBold, title);
	FillRound(g, RectF(innerX + 70, y + 166, innerW - 180, 38), 12, field);
	StrokeRound(g, RectF(innerX + 70, y + 166, innerW - 180, 38), 12, outline);

	FillRound(g, RectF(panelX, y + 222, panelW, 58), 12, field);
	Text(g, L"\u547d\u4ee4", innerX, y + 243, 64, 20, 11, FontStyleBold, title);
	FillRound(g, RectF(innerX + 70, y + 232, innerW - 180, 38), 12, field);
	StrokeRound(g, RectF(innerX + 70, y + 232, innerW - 180, 38), 12, outline);

	Text(g, L"\u5feb\u6377\u64cd\u4f5c", innerX, y + 300, 120, 20, 11, FontStyleBold, title);
	Text(g, L"\u8fd0\u884c\u7ed3\u679c", innerX, y + 356, 120, 20, 11, FontStyleBold, title);
	FillRound(g, RectF(panelX, y + 382, panelW, std::max(72.0f, h - 398)), 12, field);
	StrokeRound(g, RectF(panelX, y + 382, panelW, std::max(72.0f, h - 398)), 12, C(darkMode, 199, 205, 201, 67, 75, 71));

	FillRound(g, RectF(x + 8, y + 8, w - 16, h - 16), 12 ,
		darkMode ? Color(232, 17, 20, 19) : Color(232, 246, 248, 246));
	const float centerY = y + h * 0.5f - 82.0f;
	FillRound(g, RectF(x + w * 0.5f - 28, centerY, 56, 56), 12, C(darkMode, 219, 238, 232, 43, 76, 69));
	DrawIcon(g, 6, x + w * 0.5f - 10, centerY + 18, C(darkMode, 0, 81, 72, 177, 239, 228), 20);
	Text(g, L"\u65b0\u7248\u53cd\u63a7\u5de5\u5177\u6b63\u5728\u5f00\u53d1\u4e2d", x + 40, centerY + 76, w - 80, 34, 20, FontStyleBold,
		C(darkMode, 35, 42, 39, 222, 230, 226), StringAlignmentCenter);
	Text(g, L"\u8bf7\u524d\u5f80 GitHub \u9879\u76ee\u67e5\u770b\u5f00\u53d1\u8fdb\u5ea6\u4e0e\u72ec\u7acb\u7248\u672c", x + 40, centerY + 116, w - 80, 24, 11, FontStyleRegular,
		C(darkMode, 91, 99, 95, 166, 177, 171), StringAlignmentCenter);
	const float linkW = std::min(360.0f, w - 80.0f);
	const float linkX = x + (w - linkW) * 0.5f;
	networkProjectRect = { static_cast<LONG>(linkX), static_cast<LONG>(centerY + 158), static_cast<LONG>(linkX + linkW), static_cast<LONG>(centerY + 202) };
	FillRound(g, RectF(linkX, centerY + 158, linkW, 44), 22,
		Blend(C(darkMode, 183, 232, 222, 42, 79, 72), C(darkMode, 157, 220, 207, 55, 96, 87), hoverProgress[72]));
	Text(g, L"GitHub  /  yunsjxh/Third-party-JiYu-Teacher-Endpoint", linkX + 16, centerY + 170, linkW - 32, 20, 11, FontStyleBold,
		C(darkMode, 0, 81, 72, 177, 239, 228), StringAlignmentCenter);
	const int hostX = 264;
		const int hostY = 170;
	const int hostW = std::max(560, width - hostX - 24);
	const int hostH = std::max(320, height - hostY - 24);
	FillRound(g, RectF(static_cast<float>(hostX), static_cast<float>(hostY), static_cast<float>(hostW), static_cast<float>(hostH)), 12 ,
		C(darkMode, 248, 251, 249, 31, 37, 35));
	teacherLaunchRect = { hostX, 120, hostX + 144, 154 };
	const bool teacherRunning = teacherProcess != nullptr && teacherChildWindow != nullptr;
	Text(g, teacherRunning ? L"\u6559\u5e08\u7aef\u5df2\u5d4c\u5165\u8fd0\u884c" : L"\u6559\u5e08\u7aef\u5c1a\u672a\u542f\u52a8", hostX + 168, 126, w - 192, 24, 11, FontStyleBold,
		C(darkMode, 35, 42, 39, 222, 230, 226));
	Text(g, teacherRunning ? L"\u7a97\u53e3\u548c\u7f51\u7edc\u670d\u52a1\u5728\u6b64\u533a\u57df\u5185\u8fd0\u884c\u3002" : L"\u70b9\u51fb\u4e0a\u65b9\u6309\u94ae\u542f\u52a8\u5e76\u5d4c\u5165 cpp-gui\u3002", hostX + 168, 148, w - 192, 20, 10, FontStyleRegular,
	C(darkMode, 91, 99, 95, 166, 177, 171));
#endif
}

void MainWindow::PaintLogs(Graphics& g, int width, int height, int offsetY)
{
	std::lock_guard<std::mutex> guard(stateMutex);
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const float h = static_cast<float>(height) - y - 20;
	SoftShadow(g, RectF(x, y, w, h), 12, darkMode);
	// 日志面板原来是纯深色，浅色主题里像贴了一块黑板。改成浅色"纸面"卡片，
	// 深色主题下才用深底，四档日志颜色按各自主题给。
	FillRound(g, RectF(x, y, w, h), 12, C(darkMode, 246, 250, 247, 25, 30, 28));
	StrokeRound(g, RectF(x, y, w, h), 12, C(darkMode, 228, 236, 231, 44, 52, 48));
	Text(g, L"\u5b9e\u65f6\u8f93\u51fa", x + 20, y + 18, 160, 20, 11, FontStyleBold, C(darkMode, 0, 107, 95, 130, 213, 199));
	exportLogRect = { static_cast<LONG>(x + w - 134), static_cast<LONG>(y + 12), static_cast<LONG>(x + w - 18), static_cast<LONG>(y + 44) };
	PaintButton(g, RectF(x + w - 134, y + 12, 116, 32), L"\u5bfc\u51fa\u65e5\u5fd7", 40, ButtonStyle::Tonal, 16);
	// 一条日志里可能自带换行（例如 "… (2)\r\n[In] xxx.cpp (704) : 函数名"）。
	// 原来整条丢给 DrawString，22px 行高里会被压成两行，和下一行叠在一起。
	// 这里先摊平成「显示行」再按固定行高排版。缓存只在条目数变化时重建。
	static std::vector<std::wstring> rowText;
	static std::vector<int> rowLevel;
	static size_t builtCount = static_cast<size_t>(-1);
	if (builtCount != logs.size()) {
		rowText.clear();
		rowLevel.clear();
		rowText.reserve(logs.size() + 8);
		rowLevel.reserve(logs.size() + 8);
		for (const auto& entry : logs) {
			const std::wstring& line = entry.text;
			size_t begin = 0;
			while (true) {
				size_t end = line.find(L'\n', begin);
				const bool last = end == std::wstring::npos;
				if (last) end = line.size();
				size_t stop = end;
				if (stop > begin && line[stop - 1] == L'\r') --stop;
				rowText.push_back(line.substr(begin, stop - begin));
				rowLevel.push_back(static_cast<int>(entry.level));
				if (last) break;
				begin = end + 1;
			}
		}
		builtCount = logs.size();
	}
	const int rowCount = static_cast<int>(rowText.size());
	const int visible = std::max(1, static_cast<int>((h - 58) / 20));
	const int start = std::max(0, rowCount - visible);
	for (int i = start; i < rowCount; ++i) {
		const float rowY = y + 50 + (i - start) * 20.0f;
		Color color = C(darkMode, 74, 84, 80, 197, 207, 202);
		if (rowLevel[i] == static_cast<int>(LogLevelInfo)) color = C(darkMode, 0, 118, 104, 130, 213, 199);
		else if (rowLevel[i] == static_cast<int>(LogLevelWarn)) color = C(darkMode, 146, 102, 0, 241, 194, 98);
		else if (rowLevel[i] == static_cast<int>(LogLevelError)) color = C(darkMode, 186, 34, 30, 255, 180, 171);
		TextSingleLine(g, rowText[i].c_str(), x + 20, rowY, w - 40, 20, 11, FontStyleRegular, color);
	}
}

void MainWindow::PaintAbout(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const float h = static_cast<float>(height) - y - 20;
	const Color titleColor = C(darkMode, 30, 36, 33, 225, 233, 229);
	const Color bodyColor = C(darkMode, 81, 91, 86, 171, 183, 177);
	const Color surface = C(darkMode, 248, 251, 249, 31, 37, 35);
	SoftShadow(g, RectF(x, y, w, h), 12, darkMode);
	FillRound(g, RectF(x, y, w, h), 12, C(darkMode, 255, 255, 255, 33, 40, 37));
	FillRound(g, RectF(x + 42, y + 42, 84, 84), 12, C(darkMode, 0, 107, 95, 130, 213, 199));
	Text(g, L"J", x + 42, y + 56, 84, 62, 40, FontStyleBold, C(darkMode, 255, 255, 255, 0, 55, 49), StringAlignmentCenter);
	Text(g, L"Dzjs Trainer", x + 154, y + 46, 420, 40, 27, FontStyleBold, titleColor);
	Text(g, L"Windows \u8bbe\u5907\u9632\u62a4\u4e2d\u5fc3", x + 154, y + 89, 420, 24, 12, FontStyleRegular, C(darkMode, 84, 93, 88, 171, 183, 177));
	Text(g, L"\u7531\u8001 JiYu Trainer \u5347\u7ea7\u800c\u6765\u3002\u4f5c\u8005\uff1a\u4e91\u6563\u7686\u661f\u6cb3 & \u5feb\u4e50\u7684\u68a6\u9c7c\uff08\u539f\u4f5c\u8005\uff09", x + 154, y + 116, 520, 22, 11, FontStyleRegular, bodyColor);
	// 版本和构建日期叠成两行，高度与右侧「检查更新」按钮对齐（y+153 起，44 高）。
	FillRound(g, RectF(x + 42, y + 153, 142, 44), 12, C(darkMode, 219, 238, 232, 43, 76, 69));
	Text(g, AboutVersionLine().c_str(), x + 42, y + 160, 142, 16, 11, FontStyleBold, C(darkMode, 0, 81, 72, 177, 239, 228), StringAlignmentCenter);
	Text(g, AboutBuildLine().c_str(), x + 42, y + 178, 142, 14, 9, FontStyleRegular, C(darkMode, 30, 114, 103, 140, 208, 195), StringAlignmentCenter);
	aboutUpdateRect = { static_cast<LONG>(x + 204), static_cast<LONG>(y + 153), static_cast<LONG>(x + 334), static_cast<LONG>(y + 193) };
	// 运行环境紧跟徽章与按钮这一组，横跨整行。9 号字高 14，到 y+213 结束，
	// 不会压到 y+215 起的描述文字。
	TextSingleLine(g, AboutEnvironmentLine().c_str(), x + 42, y + 199, w - 84, 14, 9, FontStyleRegular,
		C(darkMode, 116, 125, 120, 146, 158, 152));
	// 探测期间按钮改成「检查中…」并置灰。浮层只活 4 秒，而一次探测最坏要走一遍
	// 子进程；中间这段时间如果没有持续可见的状态，看起来就是点了没反应。
	const bool probing = updateProbeInFlight.load();
	PaintButton(g, RectF(x + 204, y + 153, 130, 40),
		probing ? L"\u68c0\u67e5\u4e2d\u2026" : L"\u68c0\u67e5\u66f4\u65b0",
		74, ButtonStyle::Tonal, 20, 2, !probing);
	Text(g, L"\u9762\u5411 Windows \u8bbe\u5907\u7684\u672c\u5730\u9632\u62a4\u4e0e\u8fd0\u7ef4\u5de5\u5177\uff0c\u96c6\u4e2d\u63d0\u4f9b\u72b6\u6001\u76d1\u63a7\u548c\u8fdc\u7a0b\u884c\u4e3a\u63a7\u5236\u3002", x + 42, y + 215, w - 84, 38, 11, FontStyleRegular, bodyColor);

	const float columnGap = 14.0f;
	const float columnW = (w - 84.0f - columnGap) * 0.5f;
	const float cardsY = y + 256.0f;
	FillRound(g, RectF(x + 42, cardsY, columnW, 122), 12, surface);
	FillRound(g, RectF(x + 42 + columnW + columnGap, cardsY, columnW, 122), 12, surface);
	Text(g, L"\u6838\u5fc3\u529f\u80fd", x + 62, cardsY + 16, columnW - 40, 22, 12, FontStyleBold, titleColor);
	Text(g, L"\u2022 \u5b9e\u65f6\u663e\u793a\u5b66\u751f\u7aef\u8fd0\u884c\u72b6\u6001", x + 62, cardsY + 46, columnW - 40, 20, 11, FontStyleRegular, bodyColor);
	Text(g, L"\u2022 \u8fdc\u7a0b\u64cd\u4f5c\u3001\u7a97\u53e3\u548c\u8f93\u5165\u9632\u62a4", x + 62, cardsY + 74, columnW - 40, 20, 11, FontStyleRegular, bodyColor);
	Text(g, L"\u2022 \u89c6\u9891\u6d41\u7167\u7247 / \u89c6\u9891\u66ff\u6362\u6a21\u5f0f", x + 62, cardsY + 102, columnW - 40, 20, 11, FontStyleRegular, bodyColor);
	const float rightX = x + 42 + columnW + columnGap;
	Text(g, L"\u8fd0\u884c\u65b9\u5f0f", rightX + 20, cardsY + 16, columnW - 40, 22, 12, FontStyleBold, titleColor);
	Text(g, L"\u2022 \u539f\u751f Win32 \u754c\u9762\uff0c\u4f4e\u5360\u7528\u3001\u5feb\u901f\u54cd\u5e94", rightX + 20, cardsY + 46, columnW - 40, 20, 11, FontStyleRegular, bodyColor);
	Text(g, L"\u2022 \u9632\u62a4\u7b56\u7565\u53ef\u5728\u8fd0\u884c\u4e2d\u4fdd\u5b58\u5e76\u5e94\u7528", rightX + 20, cardsY + 74, columnW - 40, 20, 11, FontStyleRegular, bodyColor);

	FillRound(g, RectF(x + 42, y + 386, w - 84, 64), 12, C(darkMode, 255, 243, 205, 64, 53, 28));
	Text(g, L"\u4f7f\u7528\u63d0\u793a", x + 64, y + 398, 120, 22, 12, FontStyleBold, C(darkMode, 91, 66, 0, 255, 220, 141));
	Text(g, L"\u8bf7\u4ec5\u5728\u5408\u6cd5\u3001\u6388\u6743\u7684\u73af\u5883\u4e2d\u4f7f\u7528\uff0c\u64cd\u4f5c\u524d\u8bf7\u9605\u8bfb\u5e2e\u52a9\u548c\u5f53\u524d\u65e5\u5fd7\u3002", x + 64, y + 424, w - 128, 22, 11, FontStyleRegular, C(darkMode, 91, 70, 20, 232, 211, 162));

	// 致谢：五个项目各一行，点名字开主页。名字和说明分成两列，
	// 中文名长短差得多，跟着名字走会参差不齐。
	// 五行比四行多占 10px，卡高 122→130、行距 20→18，卡底落在 y+588，
	// 给 y+590 起的「退出软件」留出两像素距离。
	const Color creditPrimary = C(darkMode, 0, 107, 95, 130, 213, 199);
	FillRound(g, RectF(x + 42, y + 458, w - 84, 130), 12, surface);
	Text(g, L"致谢", x + 64, y + 466, 120, 22, 12, FontStyleBold, titleColor);
	for (int i = 0; i < kAboutCreditCount; ++i) {
		const float rowY = y + 492.0f + i * 18.0f;
		const bool hot = hoverTarget == kAboutCreditFirst + i || focusTarget == kAboutCreditFirst + i;
		aboutCreditRects[i] = { static_cast<LONG>(x + 42), static_cast<LONG>(rowY - 2),
			static_cast<LONG>(x + w - 42), static_cast<LONG>(rowY + 16) };
		TextSingleLine(g, kAboutCredits[i].name, x + 64, rowY, 150, 18, 11, FontStyleBold,
			hot ? creditPrimary : titleColor);
		TextSingleLine(g, kAboutCredits[i].note, x + 214, rowY, w - 256, 18, 11, FontStyleRegular,
			hot ? creditPrimary : bodyColor);
	}

	// 「检查更新」旁边再放两个次要动作。反馈和 QQ 群都是低频操作，用 Ghost 描边，
	// 不和那个实心按钮抢注意力。三颗按钮的宽度都收到 130/146，为了 960 的最小
	// 窗口宽度下这一排不越界（内容右边界是 x+w-42）。
	aboutFeedbackRect = { static_cast<LONG>(x + 346), static_cast<LONG>(y + 153),
		static_cast<LONG>(x + 476), static_cast<LONG>(y + 193) };
	PaintButton(g, RectF(x + 346, y + 153, 130, 40), L"问题上报", kAboutFeedback, ButtonStyle::Ghost, 20, 3);
	// QQ 群：群号直接印在按钮上，不用点开才知道进的是哪个群。
	aboutGroupRect = { static_cast<LONG>(x + 488), static_cast<LONG>(y + 153),
		static_cast<LONG>(x + 634), static_cast<LONG>(y + 193) };
	PaintButton(g, RectF(x + 488, y + 153, 146, 40), kAboutGroupLabel, kAboutGroup, ButtonStyle::Ghost, 20, -1);
	aboutExitRect = { static_cast<LONG>(x + w - 184), static_cast<LONG>(y + h - 56), static_cast<LONG>(x + w - 42), static_cast<LONG>(y + h - 14) };
	PaintButton(g, RectF(x + w - 184, y + h - 56, 142, 42), L"\u9000\u51fa\u8f6f\u4ef6", 73, ButtonStyle::Danger, 21, 5);
}

void MainWindow::PaintToast(Graphics& g, int width, int height)
{
	const ULONGLONG now = GetTickCount64();
	if (toastText.empty() || now > toastUntil) return;
	// 淡入 130 ms、最后 260 ms 淡出，同时从上方 8px 处滑下来。
	const float fadeIn = static_cast<float>((std::min)(1.0, static_cast<double>(now - toastStart) / 130.0));
	const float fadeOut = static_cast<float>((std::min)(1.0,
		static_cast<double>(toastUntil > now ? toastUntil - now : 0) / 260.0));
	const float alpha = (std::max)(0.0f, (std::min)(fadeIn, fadeOut));
	if (alpha <= 0.0f) return;
	auto faded = [alpha](const Color& color) {
		return Color(static_cast<BYTE>(color.GetA() * alpha), color.GetR(), color.GetG(), color.GetB());
	};
	// 提示条放底部居中（MD3 的 snackbar 位置）。原来贴在顶部，
	// 正好压住高级配置页的两个标签，提示一出现就没法点标签。
	const float w = (std::min)(520.0f, static_cast<float>(width - 320));
	const float x = 220.0f + (static_cast<float>(width - 220) - w) / 2.0f;
	const float y = static_cast<float>(height) - 62.0f + (1.0f - fadeIn) * 10.0f;
	// C(dark, r,g,b, dr,dg,db): 前三个是浅色主题的值，后三个是深色主题的值。
	// 这两行原来把两组写反了 —— 深色模式下取到浅底浅字，于是提示条一直是白的。
	FillRound(g, RectF(x, y, w, 44), 22, faded(C(darkMode, 214, 222, 218, 44, 51, 48, 246)));
	Text(g, toastText.c_str(), x + 18, y + 12, w - 36, 22, 11, FontStyleRegular,
		faded(C(darkMode, 36, 43, 40, 232, 238, 235)), StringAlignmentCenter);
}

// 更新对话框 —— 按 MD3 规范重做：
// 容器 surfaceContainerHigh / 28 圆角 / 24 内边距 / 全窗 32% scrim /
// headlineSmall 标题 + bodyMedium 正文 / 动作区右对齐（主操作 Filled，次操作 Text）。
// 四种形态共用同一套骨架，只换正文区。
void MainWindow::PaintUpdateDialog(Graphics& g, int width, int height)
{
	if (!UpdateDialogVisible()) return;
	const bool d = darkMode;
	const float appear = (std::max)(0.0f, (std::min)(1.0f, updateDialog.appear));
	auto fade = [appear](const Color& color) {
		return Color(static_cast<BYTE>(color.GetA() * appear), color.GetR(), color.GetG(), color.GetB());
	};
	const UpdateDialogMode mode = updateDialog.mode;

	// M3 颜色角色，跟主界面同一套 teal 种子色。
	const Color onSurface = C(d, 26, 30, 28, 232, 238, 235);
	const Color onSurfaceVariant = C(d, 96, 104, 100, 168, 179, 174);
	const Color outline = C(d, 130, 139, 134, 138, 149, 144);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color container = C(d, 243, 247, 245, 38, 45, 42);

	// MD3 scrim：整窗一层，不再分区压暗。
	{
		SolidBrush veil(Color(static_cast<BYTE>((d ? 115.0f : 82.0f) * appear), 0, 0, 0));
		g.FillRectangle(&veil, 0, 0, width, height);
	}

	const bool hasActions = mode == UpdateDialogMode::Confirm || mode == UpdateDialogMode::Failed;
	float bodyH = 66.0f;
	if (mode == UpdateDialogMode::Confirm) bodyH = 18.0f + 60.0f + 12.0f + 16.0f;
	else if (mode == UpdateDialogMode::Download) bodyH = 36.0f + 20.0f + 16.0f + 22.0f + 16.0f;
	else if (mode == UpdateDialogMode::Done) bodyH = 36.0f + 20.0f + 16.0f;

	const float cardH = 24.0f + 26.0f + 4.0f + 16.0f + 16.0f + bodyH +
		(hasActions ? 20.0f + 40.0f : 0.0f) + 24.0f;
	float cardW = (std::min)(560.0f, static_cast<float>(width) - 96.0f);
	cardW = (std::max)(cardW, 360.0f);
	const float cardX = (static_cast<float>(width) - cardW) / 2.0f;
	const float cardY = (static_cast<float>(height) - cardH) / 2.0f + (1.0f - appear) * 10.0f;

	// elevation level 3：靠多层低透明度外扩模拟。
	SoftShadow(g, RectF(cardX, cardY, cardW, cardH), 28.0f, d, 1.6f * appear);
	FillRound(g, RectF(cardX, cardY, cardW, cardH), 28.0f, fade(container));

	// 头部：24px 图标 + 标题 + 副标题。
	const int icon = mode == UpdateDialogMode::Failed ? 12 : (mode == UpdateDialogMode::Done ? 11 : 10);
	DrawIcon(g, icon, cardX + 24.0f, cardY + 26.0f, fade(primary), 24);
	LPCWSTR title = L"发现新版本";
	if (mode == UpdateDialogMode::Download) title = L"正在下载更新";
	else if (mode == UpdateDialogMode::Done) title = L"更新完成";
	else if (mode == UpdateDialogMode::Failed) title = L"更新失败";
	const std::wstring current = updateDialog.currentVersion.empty() ? L"未知" : updateDialog.currentVersion;
	std::wstring subtitle;
	if (mode == UpdateDialogMode::Confirm || mode == UpdateDialogMode::Download) {
		subtitle = current + L"  →  " + updateDialog.version;
	}
	else if (mode == UpdateDialogMode::Done) {
		subtitle = L"已切换到 " + updateDialog.version + L"，正在重启";
	}
	else {
		subtitle = L"下载或替换没有完成";
	}
	Text(g, title, cardX + 58.0f, cardY + 24.0f, cardW - 82.0f, 26.0f, 20, FontStyleBold, fade(onSurface));
	Text(g, subtitle.c_str(), cardX + 24.0f, cardY + 54.0f, cardW - 48.0f, 18.0f, 12, FontStyleRegular,
		fade(onSurfaceVariant));

	const float contentX = cardX + 24.0f;
	const float contentW = cardW - 48.0f;
	const float contentTop = cardY + 86.0f;

	if (mode == UpdateDialogMode::Confirm) {
		Text(g, L"更新说明", contentX, contentTop, 200.0f, 14.0f, 11, FontStyleBold, fade(onSurfaceVariant));
		// 说明可能很长，只留三行位置；多的裁掉，别顶到动作区。
		Region clip(Rect(static_cast<INT>(contentX), static_cast<INT>(contentTop + 18.0f),
			static_cast<INT>(contentW), 60));
		g.SetClip(&clip, CombineModeIntersect);
		const wchar_t* notes = updateDialog.notes.empty() ? L"这次更新没有附带说明。" : updateDialog.notes.c_str();
		Text(g, notes, contentX, contentTop + 18.0f, contentW, 60.0f, 12, FontStyleRegular,
			fade(onSurfaceVariant));
		g.ResetClip();
		Text(g, L"下载完成后会自动替换并重启程序", contentX, contentTop + 90.0f, contentW, 16.0f, 11,
			FontStyleRegular, fade(outline));
	}
	else if (mode == UpdateDialogMode::Download || mode == UpdateDialogMode::Done) {
		const bool indeterminate = mode == UpdateDialogMode::Download && updateDialog.percent < 0;
		const float ratio = (std::max)(0.0f, (std::min)(1.0f, updateDialog.progress));
		if (mode == UpdateDialogMode::Done || updateDialog.percent >= 0) {
			wchar_t percentText[16] = {};
			swprintf_s(percentText, L"%d%%", mode == UpdateDialogMode::Done ? 100 : updateDialog.percent);
			Text(g, percentText, contentX, contentTop - 2.0f, 160.0f, 34.0f, 24, FontStyleBold, fade(onSurface));
			if (updateDialog.total > 0) {
				const unsigned long long shown = mode == UpdateDialogMode::Done
					? updateDialog.total : updateDialog.done;
				const std::wstring bytes = FormatByteSize(shown) + L" / " + FormatByteSize(updateDialog.total);
				Text(g, bytes.c_str(), cardX + cardW - 24.0f - 220.0f, contentTop + 10.0f, 220.0f, 16.0f, 11,
					FontStyleRegular, fade(onSurfaceVariant), StringAlignmentFar);
			}
		}
		else {
			Text(g, L"准备中…", contentX, contentTop, 160.0f, 30.0f, 18, FontStyleBold, fade(outline));
			Text(g, L"总大小未知", cardX + cardW - 24.0f - 220.0f, contentTop + 10.0f, 220.0f, 16.0f, 11,
				FontStyleRegular, fade(onSurfaceVariant), StringAlignmentFar);
		}

		// MD3 linear progress indicator：track 与 indicator 同高，两端全圆角。
		const float barY = contentTop + 36.0f;
		const float barH = 6.0f;
		FillRound(g, RectF(contentX, barY, contentW, barH), 3.0f, fade(C(d, 226, 232, 229, 58, 68, 63)));
		if (indeterminate) {
			// 总长度未知时一段高光来回走，段宽 34%。
			const float piece = contentW * 0.34f;
			const float origin = contentX + (contentW - piece) * updateDialog.sweep;
			FillRound(g, RectF(origin, barY, piece, barH), 3.0f, fade(primary));
		}
		else if (ratio > 0.0f) {
			const float piece = (std::max)(barH, contentW * ratio);
			FillRound(g, RectF(contentX, barY, piece, barH), 3.0f, fade(primary));
		}

		if (mode == UpdateDialogMode::Done) {
			Text(g, L"安装包已校验，正在切换到新版本", contentX, barY + 20.0f, contentW, 16.0f, 12,
				FontStyleRegular, fade(onSurfaceVariant));
		}
		else {
			Text(g, updateDialog.status.c_str(), contentX, barY + 20.0f, contentW, 16.0f, 12,
				FontStyleRegular, fade(onSurfaceVariant));
			Text(g, L"期间请不要关闭程序", contentX, barY + 44.0f, contentW, 16.0f, 11,
				FontStyleRegular, fade(outline));
		}
	}
	else {
		Region clip(Rect(static_cast<INT>(contentX), static_cast<INT>(contentTop),
			static_cast<INT>(contentW), 66));
		g.SetClip(&clip, CombineModeIntersect);
		Text(g, updateDialog.status.c_str(), contentX, contentTop, contentW, 66.0f, 12, FontStyleRegular,
			fade(onSurfaceVariant));
		g.ResetClip();
	}

	// 动作区：右对齐，主操作在最右。120/121 两种 id 已在 hoverProgress 里留位。
	updateDialogPrimaryRect = {};
	updateDialogSecondaryRect = {};
	const float buttonH = 40.0f;
	const float buttonY = cardY + cardH - 24.0f - buttonH;
	auto setRect = [&](int id, const RectF& rect) {
		const RECT hit = { static_cast<LONG>(rect.X), static_cast<LONG>(rect.Y),
			static_cast<LONG>(rect.X + rect.Width), static_cast<LONG>(rect.Y + rect.Height) };
		if (id == kUpdateDialogPrimary) updateDialogPrimaryRect = hit;
		else updateDialogSecondaryRect = hit;
	};
	// 次操作按 MD3 text button：无底色，悬停 8%、按下 12% 主色蒙层。
	auto placeTextButton = [&](float right, float w, LPCWSTR label, int id) {
		const RectF rect(right - w, buttonY, w, buttonH);
		const float press = pressTarget == id ? 1.0f : 0.0f;
		const float overlay = press > 0.0f ? 0.12f : 0.08f * hoverProgress[id];
		if (overlay > 0.003f) {
			FillRound(g, rect, 20.0f, Color(static_cast<BYTE>(255.0f * overlay * appear),
				primary.GetR(), primary.GetG(), primary.GetB()));
		}
		Text(g, label, rect.X, rect.Y + (buttonH - 20.0f) / 2.0f, rect.Width, 20.0f, 12, FontStyleBold,
			fade(primary), StringAlignmentCenter);
		setRect(id, rect);
		return right - w - 8.0f;
	};
	auto placeFilledButton = [&](float right, float w, LPCWSTR label, int id) {
		const RectF rect(right - w, buttonY, w, buttonH);
		PaintButton(g, rect, label, id, ButtonStyle::Primary, 20.0f);
		setRect(id, rect);
		return right - w - 8.0f;
	};

	if (mode == UpdateDialogMode::Confirm) {
		const float right = placeFilledButton(cardX + cardW - 24.0f, 108.0f, L"立即更新", kUpdateDialogPrimary);
		placeTextButton(right, 76.0f, L"稍后", kUpdateDialogSecondary);
	}
	else if (mode == UpdateDialogMode::Failed) {
		const float right = placeFilledButton(cardX + cardW - 24.0f, 148.0f, L"改用独立更新器", kUpdateDialogPrimary);
		placeTextButton(right, 76.0f, L"关闭", kUpdateDialogSecondary);
	}

	if (focusTarget == kUpdateDialogPrimary || focusTarget == kUpdateDialogSecondary) {
		const RECT& ringSource = focusTarget == kUpdateDialogPrimary
			? updateDialogPrimaryRect : updateDialogSecondaryRect;
		if (!IsRectEmpty(&ringSource)) {
			StrokeRound(g, RectF(static_cast<REAL>(ringSource.left) - 3.0f, static_cast<REAL>(ringSource.top) - 3.0f,
				static_cast<REAL>(ringSource.right - ringSource.left) + 6.0f,
				static_cast<REAL>(ringSource.bottom - ringSource.top) + 6.0f), 23.0f,
				fade(primary), 2.0f);
		}
	}
}

// 「防护状态」快捷卡点开的信息面板。概览页那张卡只放得下一个结论，
// 用户想知道这个结论是怎么来的时没地方可点 —— 这里把运行时快照摊开。
// 全部只读，没有开关：要改设置去「防护策略」页，这里不抢那份活。
void MainWindow::PaintProtectDialog(Graphics& g, int width, int height)
{
	if (!protectDialogVisible) return;
	const bool d = darkMode;
	const float appear = (std::max)(0.0f, (std::min)(1.0f, protectDialogAppear));
	auto fade = [appear](const Color& color) {
		return Color(static_cast<BYTE>(color.GetA() * appear), color.GetR(), color.GetG(), color.GetB());
	};
	const Color onSurface = C(d, 26, 30, 28, 232, 238, 235);
	const Color onSurfaceVariant = C(d, 96, 104, 100, 168, 179, 174);
	const Color outline = C(d, 130, 139, 134, 138, 149, 144);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color container = C(d, 243, 247, 245, 38, 45, 42);

	// 和更新弹窗同一层 scrim，底下那页按住不动。
	{
		SolidBrush veil(Color(static_cast<BYTE>((d ? 115.0f : 82.0f) * appear), 0, 0, 0));
		g.FillRectangle(&veil, 0, 0, width, height);
	}

	const float rowHeight = 34.0f;
	const float tableTop = 100.0f;
	const float cardW = (std::max)(420.0f, (std::min)(560.0f, static_cast<float>(width) - 96.0f));
	const float rowsHeight = rowHeight * static_cast<float>(protectRows.size());
	const float cardH = tableTop + rowsHeight + 16.0f + 40.0f + 24.0f;
	const float cardX = (static_cast<float>(width) - cardW) / 2.0f;
	const float cardY = (static_cast<float>(height) - cardH) / 2.0f + (1.0f - appear) * 10.0f;

	SoftShadow(g, RectF(cardX, cardY, cardW, cardH), 28.0f, d, 1.6f * appear);
	FillRound(g, RectF(cardX, cardY, cardW, cardH), 28.0f, fade(container));

	DrawIcon(g, 1, cardX + 24.0f, cardY + 26.0f, fade(primary), 24);
	Text(g, protectHeadline.c_str(), cardX + 58.0f, cardY + 24.0f, cardW - 82.0f, 26.0f, 20,
		FontStyleBold, fade(onSurface));
	TextSingleLine(g, protectSummary.c_str(), cardX + 24.0f, cardY + 56.0f, cardW - 48.0f, 18.0f, 12,
		FontStyleRegular, fade(onSurfaceVariant));
	{
		Pen pen(fade(outline), 1.0f);
		g.DrawLine(&pen, cardX + 24.0f, cardY + 88.0f, cardX + cardW - 24.0f, cardY + 88.0f);
	}

	// 左标签右值。值里可能带服务名或产品名，用单行省略号收尾，别折行顶到下一行。
	const float labelWidth = 104.0f;
	const float valueX = cardX + 24.0f + labelWidth + 12.0f;
	const float valueW = cardW - 48.0f - labelWidth - 12.0f;
	for (size_t i = 0; i < protectRows.size(); ++i) {
		const float rowY = cardY + tableTop + rowHeight * static_cast<float>(i);
		TextSingleLine(g, protectRows[i].label.c_str(), cardX + 24.0f, rowY + 8.0f, labelWidth, 18.0f,
			11, FontStyleRegular, fade(onSurfaceVariant));
		TextSingleLine(g, protectRows[i].value.c_str(), valueX, rowY + 7.0f, valueW, 20.0f,
			12, FontStyleBold, fade(onSurface));
	}

	const float buttonW = 88.0f;
	const float buttonH = 40.0f;
	const RectF closeRect(cardX + cardW - 24.0f - buttonW, cardY + cardH - 24.0f - buttonH,
		buttonW, buttonH);
	PaintButton(g, closeRect, L"\u5173\u95ed", kProtectDialogClose, ButtonStyle::Ghost, 20.0f);
	protectDialogCloseRect = { static_cast<LONG>(closeRect.X), static_cast<LONG>(closeRect.Y),
		static_cast<LONG>(closeRect.X + closeRect.Width), static_cast<LONG>(closeRect.Y + closeRect.Height) };

	if (focusTarget == kProtectDialogClose) {
		StrokeRound(g, RectF(closeRect.X - 3.0f, closeRect.Y - 3.0f, closeRect.Width + 6.0f,
			closeRect.Height + 6.0f), 23.0f, fade(primary), 2.0f);
	}
}

void MainWindow::OpenProtectDialog()
{
	// 先问驱动状态：它要碰 SCM，别把它关在状态锁里。
	// 这里用 CurrentDriverStatus() 而不是 XDriverLoaded() —— 后者只看本进程有没有
	// 设备句柄，驱动被别的实例加载时会误报成没装。
	const DriverStatusInfo& driver = CurrentDriverStatus();
	std::wstring driverText;
	if (driver.handleOpen) {
		driverText = driver.serviceName.empty() ? L"\u5df2\u52a0\u8f7d"
			: (L"\u5df2\u52a0\u8f7d \u00b7 " + driver.serviceName);
	}
	else if (driver.serviceRunning) {
		driverText = driver.serviceName.empty() ? L"\u670d\u52a1\u5728\u8fd0\u884c\uff0c\u672c\u8fdb\u7a0b\u672a\u8fde\u63a5"
			: (L"\u670d\u52a1 " + driver.serviceName + L" \u5728\u8fd0\u884c\uff0c\u672c\u8fdb\u7a0b\u672a\u8fde\u63a5");
	}
	else if (driver.serviceExists) {
		driverText = driver.serviceName.empty() ? L"\u670d\u52a1\u5df2\u5b89\u88c5\uff0c\u672a\u8fd0\u884c"
			: (L"\u670d\u52a1 " + driver.serviceName + L" \u5df2\u5b89\u88c5\uff0c\u672a\u8fd0\u884c");
	}
	else {
		driverText = L"\u672a\u5b89\u88c5";
	}

	// 快照这段要在状态锁里读，和 PaintOverview 一个口径。抓完立刻放锁：
	// 下面 SetForegroundWindow / SetFocus 会同步回调窗口过程，那些路径也走
	// stateMutex，持着锁进去就是自己等自己。
	{
		std::lock_guard<std::mutex> guard(stateMutex);
		protectRows.clear();
		auto addRow = [this](const wchar_t* label, const std::wstring& value) {
			if (value.empty()) return;
			ProtectInfoRow row;
			row.label = label;
			row.value = value;
			protectRows.push_back(std::move(row));
		};

		std::wstring hostText;
		if (studentRunning) {
			wchar_t buffer[64] = {};
			swprintf_s(buffer, L"StudentMain.exe \u00b7 PID %lu", static_cast<unsigned long>(studentPid));
			hostText = buffer;
		}
		else if (eduHostCount > 0) {
			hostText = L"\u5176\u4ed6\u6559\u5ba4 " + std::to_wstring(eduHostCount) + L" \u4e2a";
		}
		else if (!eduHostSummary.empty()) {
			hostText = L"\u5f85\u63a5\u7ba1\uff08\u8fdb\u7a0b\u5728\u8fd0\u884c\uff09";
		}
		else if (!eduInstalledSummary.empty()) {
			hostText = L"\u672a\u8fd0\u884c\uff08\u5df2\u5b89\u88c5 " + eduInstalledSummary + L"\uff09";
		}
		else {
			hostText = L"\u672a\u8fd0\u884c";
		}

		// 五个阻止类开关里开了几个。这里不做成一行一项：它只回答
		// 我上次关掉的那个是不是还关着，逐项明细在「防护策略」页。
		int blocked = 0;
		if (setProhibitKillProcess) ++blocked;
		if (setProhibitCloseWindow) ++blocked;
		if (setBandAllRunOp) ++blocked;
		if (setBlockWindowOps) ++blocked;
		if (setBlockDriverAccess) ++blocked;
		wchar_t blockText[32] = {};
		swprintf_s(blockText, L"%d / 5 \u9879", blocked);

		std::wstring version = DisplayVersion(ReadOwnFileVersion());
		addRow(L"\u603b\u4f53\u72b6\u6001", currentControlled ? L"\u5b8c\u6574\u9632\u62a4" : L"\u6b63\u5728\u76d1\u63a7");
		addRow(L"\u53d7\u63a7\u5bbf\u4e3b", hostText);
		if (!eduHostSummary.empty()) addRow(L"\u5df2\u63a5\u7ba1\u6559\u5ba4", eduHostSummary);
		if (!eduInstalledSummary.empty()) addRow(L"\u5df2\u5b89\u88c5\u672a\u8fd0\u884c", eduInstalledSummary);
		addRow(L"\u4e3b\u9a71\u52a8", driverText);
		addRow(L"\u81ea\u6211\u4fdd\u62a4", advSelfProtect ? L"\u5df2\u5f00\u542f" : L"\u5df2\u5173\u95ed");
		addRow(L"\u62e6\u622a\u7b56\u7565", blockText);
		addRow(L"\u7248\u672c", version.empty() ? L"\u672a\u77e5" : version);
		addRow(L"\u6784\u5efa\u65f6\u95f4", JTBuildDateWide());

		protectSummary = currentControlled
			? L"\u94a9\u5b50\u4e0e\u5185\u6838\u4fdd\u62a4\u90fd\u5728\u5de5\u4f5c\uff0c\u7ed3\u675f\u8fdb\u7a0b\u3001\u5173\u673a\u548c\u6293\u5c4f\u8bf7\u6c42\u4f1a\u88ab\u62e6\u4e0b"
			: L"\u9632\u62a4\u670d\u52a1\u6b63\u5728\u76d1\u63a7\uff0c\u90e8\u5206\u80fd\u529b\u8981\u7b49\u4e3b\u9a71\u52a8\u52a0\u8f7d\u540e\u624d\u751f\u6548";
	}

	protectHeadline = L"\u9632\u62a4\u72b6\u6001";
	protectDialogVisible = true;
	protectDialogAppear = 0.0f;
	protectDialogCloseRect = {};
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	SetForegroundWindow(_hWnd);
	SetFocus(_hWnd);
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::CloseProtectDialog()
{
	protectDialogVisible = false;
	protectDialogAppear = 0.0f;
	protectDialogCloseRect = {};
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

int MainWindow::HitProtectDialogAt(POINT point) const
{
	if (!protectDialogVisible) return -1;
	if (!IsRectEmpty(&protectDialogCloseRect) && Hit(protectDialogCloseRect, point))
		return kProtectDialogClose;
	return -1;
}

bool MainWindow::HandleProtectDialogClick(POINT point)
{
	if (!protectDialogVisible) return false;
	// 卡片外点一下也关：这面板没有别的操作，留在屏幕上只会挡住概览。
	// 所以命中的是关闭按钮还是空白，结果一样。
	CloseProtectDialog();
	(void)point;
	return true;
}

// ---------------------------------------------------------------- feedback
//
// 「意见反馈」：自绘卡片 + 三个原生 EDIT。输入必须是真控件 —— 中文输入法的
// 组合串、光标、选区、右键菜单、剪贴板只有真控件才走系统那套（进程选择器当年
// 就是自绘输入框，在中文输入法下等于死的，见 EnsureProcessPickerSearchEdit）。
//
// 打包和上传都放在后台线程：日志可能几 MB，压缩几百毫秒，上传还得看网络。
// 这一整套压在主线程上，窗口会直接白掉。

namespace
{
	// 一个待打包的文件：source 是磁盘上的实际路径，zipName 是包内名字。
	// zipName 保持纯 ASCII —— 包里没必要出现中文，出问题时要靠肉眼读、
	// 靠脚本查，名字越简单越好。
	struct FeedbackBundleEntry {
		std::wstring source;
		std::wstring zipName;
	};

	// 一次提交作业。UI 线程填好字段，工作线程只读；结果在最后用 mutex 交接。
	struct FeedbackJob {
		HWND window = nullptr;
		std::wstring tempDir;
		std::wstring bundlePath;
		std::wstring metaJson;
		std::wstring systemText;
		std::wstring feedbackText;
		std::vector<FeedbackBundleEntry> entries;
		std::mutex mutex;
		bool ok = false;
		std::wstring message;
	};

	std::shared_ptr<FeedbackJob> g_feedbackJob;

	struct FeedbackGeometry {
		RectF card;
		RectF descLabel;
		RectF descBox;
		RectF reproLabel;
		RectF reproBox;
		RectF contactLabel;
		RectF contactBox;
	};

	// 卡片几何两处共用：PaintFeedbackDialog 画框，PositionFeedbackEdits 把
	// EDIT 摆进框里。分开算的话改一个数字就要同步两处，迟早错位。
	FeedbackGeometry ComputeFeedbackGeometry(int width, int height)
	{
		FeedbackGeometry geo;
		float cardW = 600.0f;
		if (static_cast<float>(width) - 96.0f < cardW) cardW = static_cast<float>(width) - 96.0f;
		if (cardW < 420.0f) cardW = 420.0f;
		const float cardH = 588.0f;
		geo.card = RectF((static_cast<float>(width) - cardW) / 2.0f,
			(static_cast<float>(height) - cardH) / 2.0f, cardW, cardH);
		const float x = geo.card.X + 24.0f;
		const float y = geo.card.Y;
		const float w = cardW - 48.0f;
		geo.descLabel = RectF(x, y + 116.0f, w, 18.0f);
		geo.descBox = RectF(x, y + 138.0f, w, 92.0f);
		geo.reproLabel = RectF(x, y + 240.0f, w, 18.0f);
		geo.reproBox = RectF(x, y + 262.0f, w, 104.0f);
		geo.contactLabel = RectF(x, y + 376.0f, w, 18.0f);
		geo.contactBox = RectF(x, y + 398.0f, w, 36.0f);
		return geo;
	}

	RECT ToRect(const RectF& rect)
	{
		RECT out{};
		out.left = static_cast<LONG>(rect.X);
		out.top = static_cast<LONG>(rect.Y);
		out.right = static_cast<LONG>(rect.X + rect.Width);
		out.bottom = static_cast<LONG>(rect.Y + rect.Height);
		return out;
	}

	std::wstring JsonEscape(const std::wstring& text)
	{
		std::wstring out;
		out.reserve(text.size() + 32);
		for (wchar_t ch : text) {
			switch (ch) {
			case L'"': out += L"\\\""; break;
			case L'\\': out += L"\\\\"; break;
			case L'\n': out += L"\\n"; break;
			case L'\r': out += L"\\r"; break;
			case L'\t': out += L"\\t"; break;
			default:
				if (ch < 0x20 || ch == 0x7F) {
					wchar_t buffer[8] = {};
					swprintf_s(buffer, L"\\u%04X", static_cast<unsigned>(ch));
					out += buffer;
				}
				else {
					out.push_back(ch);
				}
				break;
			}
		}
		return out;
	}

	std::wstring ReadControlText(HWND edit)
	{
		if (!edit) return std::wstring();
		const int length = GetWindowTextLengthW(edit);
		if (length <= 0) return std::wstring();
		std::vector<wchar_t> buffer(static_cast<size_t>(length) + 1, L'\0');
		GetWindowTextW(edit, buffer.data(), length + 1);
		return std::wstring(buffer.data(), static_cast<size_t>(length));
	}

	// 去掉首尾空白，统一换行成 \n，再按上限截断。后面要塞进 JSON，
	// 两套换行混着只会让服务端多一层判断。
	std::wstring NormalizeMultiline(const std::wstring& text, size_t limit)
	{
		std::wstring out;
		out.reserve(text.size());
		for (wchar_t ch : text) {
			if (ch == L'\r') continue;
			out.push_back(ch);
		}
		const size_t begin = out.find_first_not_of(L" \t\n");
		if (begin == std::wstring::npos) return std::wstring();
		const size_t end = out.find_last_not_of(L" \t\n");
		out = out.substr(begin, end - begin + 1);
		if (out.size() > limit) {
			out.resize(limit);
			out += L"…";
		}
		return out;
	}

	bool WriteUtf8File(const std::wstring& path, const std::wstring& text)
	{
		std::string bytes;
		if (!text.empty()) {
			const int count = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
				static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
			if (count <= 0) return false;
			bytes.resize(static_cast<size_t>(count));
			WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
				&bytes[0], count, nullptr, nullptr);
		}
		HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) return false;
		DWORD written = 0;
		const bool ok = bytes.empty() ||
			(WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
				written == bytes.size());
		CloseHandle(file);
		return ok;
	}

	// 日志超过 limit 时只取尾部。崩溃、注入失败这些要查的东西都在最后几屏，
	// 前面是几小时的正常运行记录；整包带上去只是给服务器添个几十 MB 的包袱。
	bool AddLogEntry(std::vector<FeedbackBundleEntry>& entries, const std::wstring& source,
		const std::wstring& zipName, const std::wstring& tempDir, unsigned long long limit,
		unsigned int serial)
	{
		WIN32_FILE_ATTRIBUTE_DATA info{};
		if (!GetFileAttributesExW(source.c_str(), GetFileExInfoStandard, &info)) return false;
		const unsigned long long size = (static_cast<unsigned long long>(info.nFileSizeHigh) << 32) |
			info.nFileSizeLow;
		if (size <= limit) {
			entries.push_back({ source, zipName });
			return true;
		}

		HANDLE file = CreateFileW(source.c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) return false;
		LARGE_INTEGER offset{};
		offset.QuadPart = static_cast<LONGLONG>(size - limit);
		std::string tail;
		if (SetFilePointerEx(file, offset, nullptr, FILE_BEGIN)) {
			tail.resize(static_cast<size_t>(limit));
			DWORD read = 0;
			if (ReadFile(file, &tail[0], static_cast<DWORD>(tail.size()), &read, nullptr))
				tail.resize(read);
			else
				tail.clear();
		}
		CloseHandle(file);
		if (tail.empty()) return false;

		wchar_t name[64] = {};
		swprintf_s(name, L"tail-%u.log", serial);
		const std::wstring tempPath = tempDir + L"\\" + name;
		HANDLE out = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (out == INVALID_HANDLE_VALUE) return false;
		DWORD written = 0;
		const bool ok = WriteFile(out, tail.data(), static_cast<DWORD>(tail.size()), &written,
			nullptr) && written == tail.size();
		CloseHandle(out);
		if (!ok) return false;
		entries.push_back({ tempPath, zipName });
		return true;
	}

	// 反馈包统一从 logs 目录收集：主程序运行日志、注入端 debug/crash 日志、
	// 崩溃转储 .dmp 与错误报告 .txt 都在这一个文件夹里。服务端整包上限 8 MB，
	// 这里留出余量；文本按单文件上限截尾部，转储文件必须完整带上，放不下就跳过
	// —— 截断的 minidump 打不开。
	constexpr unsigned long long kFeedbackLogBudget = 7ull * 1024 * 1024;
	constexpr unsigned long long kFeedbackDumpLimit = 4ull * 1024 * 1024;

	bool IsCrashDumpName(const std::wstring& name)
	{
		const size_t dot = name.find_last_of(L'.');
		return dot != std::wstring::npos && _wcsicmp(name.c_str() + dot, L".dmp") == 0;
	}

	unsigned long long FeedbackLogFileLimit(const std::wstring& name,
		const std::wstring& todayMainName)
	{
		if (_wcsicmp(name.c_str(), todayMainName.c_str()) == 0) return 1536ull * 1024;
		if (IsCrashDumpName(name)) return kFeedbackDumpLimit;
		if (name.find(L"Hooks-debug") != std::wstring::npos) return 384ull * 1024;
		if (name.find(L"Hooks-crash") != std::wstring::npos) return 256ull * 1024;
		if (name.find(L"CrashInfo") != std::wstring::npos) return 512ull * 1024;
		return 512ull * 1024;
	}

	void AddLogFolderEntries(std::vector<FeedbackBundleEntry>& entries, const std::wstring& logDir,
		const std::wstring& todayMainName, const std::wstring& tempDir)
	{
		struct LogFile {
			std::wstring name;
			unsigned long long size = 0;
			FILETIME written{};
			int rank = 5;
		};
		std::vector<LogFile> files;
		WIN32_FIND_DATAW data{};
		HANDLE find = FindFirstFileW((logDir + L"\\*").c_str(), &data);
		if (find != INVALID_HANDLE_VALUE) {
			do {
				if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
				std::wstring name = data.cFileName;
				if (name == L"." || name == L"..") continue;
				const unsigned long long size =
					(static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
				int rank = 5;
				if (_wcsicmp(name.c_str(), todayMainName.c_str()) == 0) rank = 0;
				else if (name.find(L"CrashInfo") != std::wstring::npos) rank = 1;
				else if (name.find(L"Hooks-crash") != std::wstring::npos) rank = 2;
				else if (name.find(L"Hooks-debug") != std::wstring::npos) rank = 3;
				else if (IsCrashDumpName(name)) rank = 4;
				LogFile file;
				file.name = std::move(name);
				file.size = size;
				file.written = data.ftLastWriteTime;
				file.rank = rank;
				files.push_back(std::move(file));
			} while (FindNextFileW(find, &data));
			FindClose(find);
		}
		std::sort(files.begin(), files.end(), [](const LogFile& left, const LogFile& right) {
			if (left.rank != right.rank) return left.rank < right.rank;
			const LONG order = CompareFileTime(&left.written, &right.written);
			if (order != 0) return order > 0;
			return left.name > right.name;
		});

		unsigned long long remaining = kFeedbackLogBudget;
		unsigned int serial = 1;
		for (const LogFile& file : files) {
			if (remaining == 0) break;
			const std::wstring source = logDir + L"\\" + file.name;
			const std::wstring zipName = L"logs/" + file.name;
			if (IsCrashDumpName(file.name)) {
				if (file.size > kFeedbackDumpLimit || file.size > remaining) continue;
				if (AddLogEntry(entries, source, zipName, tempDir, kFeedbackDumpLimit, serial)) {
					++serial;
					remaining -= file.size;
				}
				continue;
			}
			unsigned long long limit = FeedbackLogFileLimit(file.name, todayMainName);
			if (limit > remaining) limit = remaining;
			if (limit == 0) break;
			if (AddLogEntry(entries, source, zipName, tempDir, limit, serial)) {
				++serial;
				remaining -= file.size <= limit ? file.size : limit;
			}
		}
	}

	// 自己写一个 store-only 的 zip。仓库里的 XZip 没编进工程，而它那套
	// info-zip 派生的代码只为「加几个文件」引进来不划算；这边只用到四种结构：
	// 本地文件头、中央目录项、目录结束记录，外加一个 CRC-32。
	//
	// 不压缩是权衡后的选择：当天日志限到 1.5 MB，压不压都在 2 MB 上下，
	// 换来的是不引依赖、包内名字完全可控（纯 ASCII，不会在别的工具里乱码）。
	void AppendLe16(std::string& out, unsigned value)
	{
		out.push_back(static_cast<char>(value & 0xFF));
		out.push_back(static_cast<char>((value >> 8) & 0xFF));
	}

	void AppendLe32(std::string& out, unsigned value)
	{
		AppendLe16(out, value & 0xFFFF);
		AppendLe16(out, (value >> 16) & 0xFFFF);
	}

	unsigned Crc32(const unsigned char* data, size_t size)
	{
		static unsigned table[256] = {};
		static bool ready = false;
		// 只在反馈打包线程里调用，静态初始化不存在并发问题。
		if (!ready) {
			for (unsigned i = 0; i < 256; ++i) {
				unsigned value = i;
				for (int bit = 0; bit < 8; ++bit)
					value = (value & 1) ? (0xEDB88320u ^ (value >> 1)) : (value >> 1);
				table[i] = value;
			}
			ready = true;
		}
		unsigned crc = 0xFFFFFFFFu;
		for (size_t i = 0; i < size; ++i)
			crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
		return crc ^ 0xFFFFFFFFu;
	}

	std::string Utf8Of(const std::wstring& text)
	{
		if (text.empty()) return std::string();
		const int count = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
			static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
		if (count <= 0) return std::string();
		std::string out(static_cast<size_t>(count), '\0');
		WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
			&out[0], count, nullptr, nullptr);
		return out;
	}

	bool ReadFileBytes(const std::wstring& path, size_t limit, std::string& out)
	{
		out.clear();
		HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) return false;
		LARGE_INTEGER size{};
		if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
			static_cast<unsigned long long>(size.QuadPart) > limit) {
			CloseHandle(file);
			return false;
		}
		out.resize(static_cast<size_t>(size.QuadPart));
		DWORD read = 0;
		const bool ok = ReadFile(file, &out[0], static_cast<DWORD>(out.size()), &read, nullptr) &&
			read == out.size();
		CloseHandle(file);
		if (!ok) out.clear();
		return ok;
	}

	bool WriteStoredZip(const std::wstring& zipPath,
		const std::vector<FeedbackBundleEntry>& entries)
	{
		HANDLE out = CreateFileW(zipPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (out == INVALID_HANDLE_VALUE) return false;

		SYSTEMTIME now{};
		GetLocalTime(&now);
		const unsigned dosTime = (now.wHour << 11) | (now.wMinute << 5) | (now.wSecond / 2);
		const unsigned dosDate = ((now.wYear - 1980) << 9) | (now.wMonth << 5) | now.wDay;

		unsigned offset = 0;
		auto write = [out](const void* data, size_t size) {
			DWORD written = 0;
			return WriteFile(out, data, static_cast<DWORD>(size), &written, nullptr) != FALSE &&
				written == size;
		};

		struct CentralEntry {
			std::string name;
			unsigned crc = 0;
			unsigned size = 0;
			unsigned offset = 0;
		};
		std::vector<CentralEntry> central;
		bool ok = true;
		for (const FeedbackBundleEntry& entry : entries) {
			std::string bytes;
			if (!ReadFileBytes(entry.source, 8u << 20, bytes)) continue;
			const std::string name = Utf8Of(entry.zipName);
			if (name.empty() || name.size() > 200) continue;
			const unsigned crc = Crc32(reinterpret_cast<const unsigned char*>(bytes.data()),
				bytes.size());

			std::string head;
			AppendLe32(head, 0x04034B50u);
			AppendLe16(head, 20);              // version needed
			AppendLe16(head, 0x0800);          // flags：名字是 UTF-8
			AppendLe16(head, 0);               // method：store
			AppendLe16(head, dosTime);
			AppendLe16(head, dosDate);
			AppendLe32(head, crc);
			AppendLe32(head, static_cast<unsigned>(bytes.size()));
			AppendLe32(head, static_cast<unsigned>(bytes.size()));
			AppendLe16(head, static_cast<unsigned>(name.size()));
			AppendLe16(head, 0);
			ok = write(head.data(), head.size()) && write(name.data(), name.size()) &&
				write(bytes.data(), bytes.size());
			if (!ok) break;
			central.push_back({ name, crc, static_cast<unsigned>(bytes.size()), offset });
			offset += static_cast<unsigned>(head.size() + name.size() + bytes.size());
		}

		const unsigned centralStart = offset;
		for (const CentralEntry& entry : central) {
			if (!ok) break;
			std::string head;
			AppendLe32(head, 0x02014B50u);
			AppendLe16(head, 20);              // version made by
			AppendLe16(head, 20);              // version needed
			AppendLe16(head, 0x0800);
			AppendLe16(head, 0);
			AppendLe16(head, dosTime);
			AppendLe16(head, dosDate);
			AppendLe32(head, entry.crc);
			AppendLe32(head, entry.size);
			AppendLe32(head, entry.size);
			AppendLe16(head, static_cast<unsigned>(entry.name.size()));
			AppendLe16(head, 0);
			AppendLe16(head, 0);
			AppendLe16(head, 0);
			AppendLe16(head, 0);
			AppendLe32(head, 0);
			AppendLe32(head, entry.offset);
			ok = write(head.data(), head.size()) && write(entry.name.data(), entry.name.size());
			offset += static_cast<unsigned>(head.size() + entry.name.size());
		}

		if (ok) {
			std::string end;
			AppendLe32(end, 0x06054B50u);
			AppendLe16(end, 0);
			AppendLe16(end, 0);
			AppendLe16(end, static_cast<unsigned>(central.size()));
			AppendLe16(end, static_cast<unsigned>(central.size()));
			AppendLe32(end, offset - centralStart);
			AppendLe32(end, centralStart);
			AppendLe16(end, 0);
			ok = write(end.data(), end.size());
		}
		CloseHandle(out);
		if (!ok || central.empty()) {
			DeleteFileW(zipPath.c_str());
			return false;
		}
		return true;
	}

	DWORD WINAPI FeedbackUploadThreadProc(LPVOID parameter)
	{
		std::unique_ptr<std::shared_ptr<FeedbackJob>> holder(
			static_cast<std::shared_ptr<FeedbackJob>*>(parameter));
		const std::shared_ptr<FeedbackJob> job = holder ? *holder : nullptr;
		if (!job) return 1;

		CreateDirectoryW(job->tempDir.c_str(), nullptr);
		bool ok = false;
		std::wstring message;

		const std::wstring systemPath = job->tempDir + L"\\system.txt";
		const std::wstring feedbackPath = job->tempDir + L"\\feedback.txt";
		if (!WriteUtf8File(systemPath, job->systemText)) {
			message = L"无法写入系统信息";
		}
		else if (!WriteUtf8File(feedbackPath, job->feedbackText)) {
			message = L"无法写入反馈内容";
		}
		else {
			std::vector<FeedbackBundleEntry> entries = job->entries;
			entries.insert(entries.begin(), { feedbackPath, L"feedback.txt" });
			entries.insert(entries.begin(), { systemPath, L"system.txt" });
			if (!WriteStoredZip(job->bundlePath, entries)) {
				message = L"无法生成反馈包";
			}
			else {
				wchar_t error[512] = {};
				ok = JUpdater_SubmitFeedback(job->bundlePath.c_str(), job->metaJson.c_str(),
					error, _countof(error), 120000) != FALSE;
				if (!ok) message = error[0] ? error : L"上传失败";
			}
		}

		DeleteFileW(job->bundlePath.c_str());
		DeleteFileW(systemPath.c_str());
		DeleteFileW(feedbackPath.c_str());
		for (const FeedbackBundleEntry& entry : job->entries) {
			// 只有截断出来的临时文件在 tempDir 里，原始日志一个字节都不能动。
			if (entry.source.compare(0, job->tempDir.size(), job->tempDir) == 0)
				DeleteFileW(entry.source.c_str());
		}
		RemoveDirectoryW(job->tempDir.c_str());

		{
			std::lock_guard<std::mutex> guard(job->mutex);
			job->ok = ok;
			job->message = ok ? L"已上报" : (message.empty() ? L"提交失败" : message);
		}
		if (job->window) PostMessageW(job->window, WM_MY_FEEDBACK_DONE, 0, 0);
		return ok ? 0 : 1;
	}

	std::wstring QueryCpuName()
	{
		HKEY key = nullptr;
		if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
			L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_QUERY_VALUE,
			&key) != ERROR_SUCCESS) {
			return std::wstring();
		}
		wchar_t buffer[256] = {};
		DWORD size = sizeof(buffer);
		DWORD type = 0;
		const LONG status = RegQueryValueExW(key, L"ProcessorNameString", nullptr, &type,
			reinterpret_cast<LPBYTE>(buffer), &size);
		RegCloseKey(key);
		if (status != ERROR_SUCCESS || type != REG_SZ) return std::wstring();
		std::wstring name(buffer);
		while (!name.empty() && name.back() == L' ') name.pop_back();
		return name;
	}
}

// ---------------------------------------------------------------- 赞助者
//
// 名单从服务器来，两个方向都签名（见 update-server/sponsors.php）。
// 界面上只做三件事：显示名单、按需刷新、点"去爱发电"打开浏览器。
//
// 不做本地缓存：赞助随时会变，缓存只会让"名单是空的"和"上次拿到的名单"
// 混在一起。每次打开就取一次，取不到就直说取不到。

namespace {
constexpr char kSponsorKeyLollipop[] = "lollipop";
constexpr char kSponsorKeyMilktea[] = "milktea";

std::wstring TrimSpaces(const std::wstring& text)
{
	size_t begin = 0;
	size_t end = text.size();
	while (begin < end && (text[begin] == L' ' || text[begin] == L'\t')) ++begin;
	while (end > begin && (text[end - 1] == L' ' || text[end - 1] == L'\t' ||
		text[end - 1] == L'\r')) --end;
	return text.substr(begin, end - begin);
}
}

void MainWindow::ApplySponsorText(const std::string& utf8)
{
	sponsorLollipop.clear();
	sponsorMilktea.clear();
	if (utf8.empty()) return;

	const int wideCount = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
		static_cast<int>(utf8.size()), nullptr, 0);
	if (wideCount <= 0) return;
	std::wstring text(static_cast<size_t>(wideCount), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()),
		&text[0], wideCount);

	size_t begin = 0;
	while (begin <= text.size()) {
		const size_t end = text.find(L'\n', begin);
		std::wstring line = text.substr(begin,
			end == std::wstring::npos ? std::wstring::npos : end - begin);
		line = TrimSpaces(line);
		// 注释行和空行都不参与。文件名、说明都写在注释里，改了不影响解析。
		if (!line.empty() && line[0] != L'#') {
			const size_t equal = line.find(L'=');
			if (equal != std::wstring::npos) {
				const std::wstring key = TrimSpaces(line.substr(0, equal));
				const std::wstring value = TrimSpaces(line.substr(equal + 1));
				if (!value.empty()) {
					if (key == L"lollipop") {
						SponsorEntry entry;
						entry.name = value;
						sponsorLollipop.push_back(entry);
					}
					else if (key == L"milktea") {
						// 竖线后面是想说的话。没有竖线就是只留名，与 1 元档一样。
						const size_t bar = value.find(L'|');
						SponsorEntry entry;
						entry.name = TrimSpaces(bar == std::wstring::npos
							? value : value.substr(0, bar));
						if (bar != std::wstring::npos) entry.note = TrimSpaces(value.substr(bar + 1));
						if (!entry.name.empty()) sponsorMilktea.push_back(entry);
					}
				}
			}
		}
		if (end == std::wstring::npos) break;
		begin = end + 1;
	}
}

void MainWindow::StartSponsorRefresh(bool userInitiated)
{
	if (sponsorLoading) return;
	sponsorLoading = true;
	sponsorStatus = L"正在刷新…";

	auto* context = new (std::nothrow) SponsorFetchContext;
	if (!context) {
		sponsorLoading = false;
		sponsorStatus = L"内存不足，无法刷新";
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	context->window = _hWnd;

	HANDLE thread = CreateThread(nullptr, 0, SponsorFetchThread, context, 0, nullptr);
	if (!thread) {
		delete context;
		sponsorLoading = false;
		sponsorStatus = L"无法创建刷新线程";
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	CloseHandle(thread);

	if (currentLogger) {
		currentLogger->LogInfo(L"赞助名单：开始刷新（%s）", userInitiated ? L"手动" : L"进入页面");
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FinishSponsorRefresh(bool ok, const std::string& body, const std::wstring& error)
{
	sponsorLoading = false;
	if (ok && !body.empty()) {
		ApplySponsorText(body);
		sponsorLoadFailed = false;
		// 不写"已更新"这种没人关心的状态：名单有没有变，用户看一眼就知道。
		sponsorStatus.clear();
		if (currentLogger) currentLogger->LogInfo(L"赞助名单：刷新成功");
	}
	else {
		sponsorLoadFailed = true;
		// 上一轮拿到的名单留着，只在下面说一句失败原因。把旧名单清掉换成
		// 一片空白，等于因为一次网络抖动而假装没人赞助过。
		sponsorStatus = L"刷新失败：" + (error.empty() ? L"服务器没有返回内容" : error);
		if (currentLogger) {
			currentLogger->LogWarn(L"赞助名单：刷新失败 —— %s", error.c_str());
		}
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::OpenSponsorsPage()
{
	sponsorStatus.clear();
	sponsorLoadFailed = false;
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	// 不做本地缓存：名单只在服务器上维护，进这一页就取一次。
	// 上一轮拿到的名单先留着，刷新期间不清空，免得页面空一下再填回来。
	if (!sponsorLoading) StartSponsorRefresh(false);
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::PaintSponsors(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const bool d = darkMode;
	const Color titleColor = C(d, 30, 36, 33, 225, 233, 229);
	const Color bodyColor = C(d, 81, 91, 86, 171, 183, 177);
	const Color mutedColor = C(d, 116, 125, 120, 146, 158, 152);
	const Color surface = C(d, 248, 251, 249, 31, 37, 35);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);

	// 顶部一张说明卡：为什么有这一页，钱去哪了，名单从哪来。
	// 卡片与「关于」页同一套样式，不另起一套视觉。
	const float headH = 168.0f;
	SoftShadow(g, RectF(x, y, w, headH), 12, d);
	FillRound(g, RectF(x, y, w, headH), 12, C(d, 255, 255, 255, 33, 40, 37));
	DrawIcon(g, 13, x + 42, y + 38, primary, 24);
	Text(g, L"请作者吃根棒棒糖，或者一杯奶茶", x + 80, y + 34, w - 160, 30, 20,
		FontStyleBold, titleColor);
	TextSingleLine(g, L"软件免费、开源、无广告。赞助完全自愿，不影响任何功能。名单由服务器签名下发，进这一页时实时获取。",
		x + 42, y + 76, w - 84, 20, 11, FontStyleRegular, bodyColor);
	TextSingleLine(g, L"1 元档只留名，5.99 元档可以带一句想说的话；名单人工维护。",
		x + 42, y + 100, w - 84, 20, 11, FontStyleRegular, mutedColor);

	sponsorSupportRect = ToRect(RectF(x + 42, y + 126, 148, 40));
	sponsorRefreshRect = ToRect(RectF(x + 202, y + 126, 88, 40));
	PaintButton(g, RectF(x + 42, y + 126, 148, 40), L"去爱发电支持", kSponsorSupport,
		ButtonStyle::Tonal, 20, -1, true);
	PaintButton(g, RectF(x + 202, y + 126, 88, 40),
		sponsorLoading ? L"刷新中…" : L"刷新", kSponsorRefresh, ButtonStyle::Ghost,
		20, -1, !sponsorLoading);

	// 两个档位并排。左边只留名，右边留名 + 一句话。
	const float gap = 14.0f;
	const float cardW = (w - 84.0f - gap) * 0.5f;
	const float cardsY = y + headH + 22.0f;

	// 卡片高度跟着名单长。奶茶档的留言单独占两行，原来一律按 210 截死，
	// 一句话没写完就被省略号切掉；名单长了就长高，长到窗口放不下为止，
	// 放不下的照旧折成「还有 N 位」。
	const float listTop = 104.0f;              // 卡片顶部到名单起点
	const float listPad = 18.0f;               // 名单到底边
	const float moreH = 22.0f;                 // 「还有 N 位」那行
	const float nameH = 20.0f;                 // 有留言时，名字单占一行
	// 行高按字体实际量出来的算，别写死：中文字体的行距跟字号不是简单的倍数，
	// 写小一点第二行就被裁掉半个字，写大一点两张卡之间空一截。
	Font* noteFont = ResolveTextFont(10, FontStyleRegular);
	const float noteBoxH = noteFont ? noteFont->GetHeight(&g) * 2.0f + 2.0f : 34.0f;
	const float noteSlotH = nameH + noteBoxH + 4.0f;
	auto entryHeight = [&](const SponsorEntry& entry) {
		return entry.note.empty() ? 22.0f : noteSlotH;
	};

	// 高度上限有两个：340 是观感上的极限，height - 96 是窗口下面还要留两行说明。
	// 下限仍是 210，名单再少卡片也不缩，跟以前一样。
	const float maxCardH = (std::max)(150.0f,
		(std::min)(340.0f, static_cast<float>(height) - cardsY - 96.0f));
	float wantedH = listTop + listPad;
	for (const SponsorEntry& entry : sponsorMilktea) wantedH += entryHeight(entry);
	const float cardH = (std::min)(maxCardH, (std::max)(210.0f, wantedH));

	// 这个高度里放得下几条。放得下全部就不留「还有 N 位」那一行；放不下才把
	// 那 22 像素让出来重新数一遍，否则卡片明明按全员算高了，最后一条还是被切掉。
	auto fitEntries = [&](float room) {
		size_t count = 0;
		float used = 0.0f;
		for (; count < sponsorMilktea.size(); ++count) {
			const float h = entryHeight(sponsorMilktea[count]);
			if (used + h > room) break;
			used += h;
		}
		return count;
	};
	const float fullRoom = cardH - listTop - listPad;
	size_t shown = fitEntries(fullRoom);
	if (shown < sponsorMilktea.size()) shown = fitEntries(fullRoom - moreH);

	for (int i = 0; i < 2; ++i) {
		const float cx = x + 42 + i * (cardW + gap);
		FillRound(g, RectF(cx, cardsY, cardW, cardH), 12, surface);
	}

	// 空名单有三种可能，别混成一句话：还在路上、真没人、这次没取到。
	const std::wstring emptyLine = sponsorLoading ? L"正在获取…"
		: (sponsorLoadFailed ? L"名单暂时取不到，稍后点刷新" : L"虚位以待");
	const Color emptyColor = sponsorLoadFailed ? errorColor : bodyColor;

	const float leftX = x + 62;
	Text(g, L"TIER 01 · ¥1", leftX, cardsY + 20, cardW - 40, 18, 10, FontStyleBold, mutedColor);
	Text(g, L"棒棒糖", leftX, cardsY + 40, cardW - 40, 26, 17, FontStyleBold, titleColor);
	TextSingleLine(g, L"只留名", leftX, cardsY + 70, cardW - 40, 18, 11, FontStyleRegular, bodyColor);
	std::wstring lollipopLine;
	for (size_t i = 0; i < sponsorLollipop.size(); ++i) {
		if (i) lollipopLine += L"、";
		lollipopLine += sponsorLollipop[i].name;
	}
	if (lollipopLine.empty()) {
		Text(g, emptyLine.c_str(), leftX, cardsY + 104, cardW - 40, cardH - 120, 11,
			FontStyleRegular, emptyColor);
	}
	else {
		Text(g, lollipopLine.c_str(), leftX, cardsY + 104, cardW - 40, cardH - 120, 11,
			FontStyleRegular, bodyColor);
	}

	const float rightX = leftX + cardW + gap;
	Text(g, L"TIER 02 · ¥5.99", rightX, cardsY + 20, cardW - 40, 18, 10, FontStyleBold, primary);
	Text(g, L"奶茶", rightX, cardsY + 40, cardW - 40, 26, 17, FontStyleBold, titleColor);
	TextSingleLine(g, L"留名，并附一句想说的话", rightX, cardsY + 70, cardW - 40, 18, 11,
		FontStyleRegular, bodyColor);
	if (sponsorMilktea.empty()) {
		Text(g, emptyLine.c_str(), rightX, cardsY + 104, cardW - 40, cardH - 120, 11,
			FontStyleRegular, emptyColor);
	}
	else {
		float rowY = cardsY + listTop;
		for (size_t i = 0; i < shown; ++i) {
			const SponsorEntry& entry = sponsorMilktea[i];
			// 没有留言的照旧一行；有留言的让名字单占一行，留言换行写在下面，
			// 这样一句话才写得下，不必挤成「名字 —— 前半句…」。
			if (entry.note.empty()) {
				TextSingleLine(g, entry.name.c_str(), rightX, rowY, cardW - 40, 20, 11,
					FontStyleRegular, bodyColor);
				rowY += 22.0f;
				continue;
			}
			TextSingleLine(g, entry.name.c_str(), rightX, rowY, cardW - 40, nameH, 11,
				FontStyleBold, bodyColor);
			Text(g, entry.note.c_str(), rightX, rowY + nameH, cardW - 40, noteBoxH, 10,
				FontStyleRegular, mutedColor);
			rowY += noteSlotH;
		}
		if (shown < sponsorMilktea.size()) {
			wchar_t more[64] = {};
			swprintf_s(more, L"还有 %zu 位，完整名单见官网", sponsorMilktea.size() - shown);
			TextSingleLine(g, more, rightX, rowY, cardW - 40, 20, 10, FontStyleRegular, mutedColor);
		}
	}

	// 状态行只在刷新中或失败时出现。成功后清空，不留"已是最新"这种噪音。
	if (!sponsorStatus.empty()) {
		Text(g, sponsorStatus.c_str(), x + 42, cardsY + cardH + 12.0f, w - 84.0f, 34, 10,
			sponsorLoadFailed ? FontStyleBold : FontStyleRegular,
			sponsorLoadFailed ? errorColor : mutedColor);
	}
	TextSingleLine(g, L"赞助后把昵称告诉我；选奶茶的，再附上那句话。完整名单在官网上。",
		x + 42, cardsY + cardH + 52.0f, w - 84.0f, 18, 10, FontStyleRegular, mutedColor);
}

int MainWindow::HitSponsorsPageAt(POINT point) const
{
	if (page != Page::Sponsors) return -1;
	if (Hit(sponsorSupportRect, point)) return kSponsorSupport;
	if (Hit(sponsorRefreshRect, point)) return kSponsorRefresh;
	return -1;
}

int MainWindow::HitCommunityPageAt(POINT point) const
{
	if (page != Page::Community) return -1;
	if (Hit(communityJoinRect, point)) return kCommunityJoin;
	if (Hit(communitySiteRect, point)) return kCommunitySite;
	// 重试按钮只在"一条日志都没拿到"时画出来，命中范围跟着同一个条件。
	if (changelogFailed && changelogEntries.empty() && Hit(communityRetryRect, point)) {
		return kCommunityRetry;
	}
	return -1;
}

// --------------------------------------------------------------- 系统修复
// 机房软件锁东西用的是同一批策略键：任务管理器、注册表编辑器、命令提示符、
// 运行框、控制面板、驱动器盘符、右键菜单……这里一条条对过去。修的方式统一
// 是「把那个值删掉」；只有文件扩展名例外 —— 它属于资源管理器的视图选项而不是
// 策略，删掉会回到「隐藏」，必须显式写 0。
constexpr wchar_t kSysPolicyKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
constexpr wchar_t kExplorerPolicyKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer";
constexpr wchar_t kCmdPolicyKey[] = L"SOFTWARE\\Policies\\Microsoft\\Windows\\System";
constexpr wchar_t kExplorerAdvancedKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";
constexpr wchar_t kUninstallPolicyKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\Uninstall";
constexpr wchar_t kStoragePolicyKey[] = L"SYSTEM\\CurrentControlSet\\Control\\StorageDevicePolicies";
constexpr wchar_t kSearchKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Search";
constexpr wchar_t kExplorerRunKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer";
constexpr wchar_t kEdgePolicyKey[] = L"SOFTWARE\\Policies\\Microsoft\\Edge";
constexpr wchar_t kStorePolicyKey[] = L"SOFTWARE\\Policies\\Microsoft\\WindowsStore";
constexpr wchar_t kShowAllKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced\\Folder\\Hidden\\SHOWALL";
constexpr wchar_t kChromePolicyKey[] = L"SOFTWARE\\Policies\\Google\\Chrome";
constexpr wchar_t kFirefoxPolicyKey[] = L"SOFTWARE\\Policies\\Mozilla\\Firefox";
constexpr wchar_t kIeZones3Key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings\\Zones\\3";
constexpr wchar_t kIeRestrictionsKey[] = L"Software\\Policies\\Microsoft\\Internet Explorer\\Restrictions";
constexpr wchar_t kIeLegacyPolicyKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Internet Explorer";
// 映像劫持：别的程序可以把某个 exe 的调试器换掉，双击它就变成启动另一个程序，
// 甚至直接返回、什么都不做。路径是 IFEO 键下一层子键，只能拼字面量，所以用宏。
#define DZJS_IFEO_KEY(exe) L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\" exe

struct RepairOp {
	HKEY root;              // 空表示这条没用上（数组后面几格）
	const wchar_t* key;
	const wchar_t* name;
	DWORD value;            // remove 为 false 时才写
	bool remove;
	bool removeKey = false; // true 时删整个子键（name 不用填），用于 IFEO 残留
	const wchar_t* text = nullptr; // 非空时按 REG_SZ 写这个串（其余按 DWORD 写 value）
	const wchar_t* filePath = nullptr; // 非空时删这个文件（可带 %APPDATA% 等环境变量），不看 root/key
};

constexpr int kRepairOpMax = 16;

struct RepairEntry {
	const wchar_t* title;
	const wchar_t* detail;
	RepairOp ops[kRepairOpMax];
};

const RepairEntry kRepairEntries[] = {
	{ L"任务管理器", L"打开就提示「已被管理员禁用」。",
		{ { HKEY_CURRENT_USER, kSysPolicyKey, L"DisableTaskMgr", 0, true },
		  { HKEY_LOCAL_MACHINE, kSysPolicyKey, L"DisableTaskMgr", 0, true } } },
	{ L"注册表编辑器", L"regedit 一闪就关，或者直接报禁用。",
		{ { HKEY_CURRENT_USER, kSysPolicyKey, L"DisableRegistryTools", 0, true },
		  { HKEY_LOCAL_MACHINE, kSysPolicyKey, L"DisableRegistryTools", 0, true } } },
	{ L"命令提示符", L"cmd 刚开就消失，批处理跑不起来。",
		{ { HKEY_CURRENT_USER, kCmdPolicyKey, L"DisableCMD", 0, true },
		  { HKEY_LOCAL_MACHINE, kCmdPolicyKey, L"DisableCMD", 0, true } } },
	{ L"「运行」对话框", L"Win+R 弹「操作由于限制被取消」。",
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoRun", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoRun", 0, true } } },
	{ L"控制面板", L"control 和系统设置里的入口都打不开。",
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoControlPanel", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoControlPanel", 0, true } } },
	{ L"文件夹选项", L"「查看 → 选项」整项消失。",
		// 三个键管的是同一件事的不同入口：NoFolderOptions 藏「选项」按钮本身，
		// NoSetFolders 把控制面板里的「文件夹选项」和旧式「工具」菜单一起去掉，
		// NoFileMenu 干脆摘掉整个菜单栏。机房软件经常两个一起写，只删一个还是看不见。
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoFolderOptions", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoFolderOptions", 0, true },
		  { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoSetFolders", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoSetFolders", 0, true },
		  { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoFileMenu", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoFileMenu", 0, true } } },
	{ L"驱动器盘符", L"只有 C 盘，其它盘不见或者打不开。",
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoDrives", 0, true },
		  { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoViewOnDrive", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoDrives", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoViewOnDrive", 0, true } } },
	{ L"桌面右键菜单", L"右键桌面只剩「刷新」，新建都没有。",
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoViewContextMenu", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoViewContextMenu", 0, true } } },
	{ L"桌面图标", L"桌面一片空白，只剩任务栏和墙纸。",
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoDesktop", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoDesktop", 0, true } } },
	{ L"文件扩展名", L"所有文件都不显示后缀，分不清类型。",
		{ { HKEY_CURRENT_USER, kExplorerAdvancedKey, L"HideFileExt", 0, false } } },
	{ L"隐藏文件", L"隐藏文件和系统文件都看不见。",
		// 这一条和上面相反：原来是靠策略强行藏（NoHidden），删掉策略还不够，
		// 必须把视图开关本身写回「显示」，否则删完还是隐藏状态。
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoHidden", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoHidden", 0, true },
		  { HKEY_CURRENT_USER, kExplorerAdvancedKey, L"Hidden", 1, false },
		  { HKEY_CURRENT_USER, kExplorerAdvancedKey, L"ShowSuperHidden", 1, false },
		  { HKEY_LOCAL_MACHINE, kShowAllKey, L"CheckedValue", 1, false } } },
	{ L"显示设置", L"右键里的「显示设置」和控制面板的显示项被拿掉。",
		{ { HKEY_CURRENT_USER, kSysPolicyKey, L"NoDispCPL", 0, true },
		  { HKEY_LOCAL_MACHINE, kSysPolicyKey, L"NoDispCPL", 0, true } } },
	{ L"关机与注销", L"关机、重启、注销都找不到，只能长按电源。",
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoClose", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoClose", 0, true } } },
	{ L"Win 键", L"Win 键和 Win+R、Win+E 全都没反应。",
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoWinKeys", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoWinKeys", 0, true } } },
	// 机房管理助手不看系统策略，自己在 HKCU\Software\jfglzs 下记一个字符串开关
	// win_jian=on 拦掉 Win 键和任务栏右键；恢复就是写回 off，再把任务栏右键策略清零。
	{ L"Win 键与任务栏右键", L"Win 键按了没反应，右键任务栏也弹不出菜单。",
		{ { HKEY_CURRENT_USER, L"Software\\jfglzs", L"win_jian", 0, false, false, L"off" },
		  { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoTrayContextMenu", 0, false },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoTrayContextMenu", 0, false } } },
	// 键盘布局表整张 Scancode Map 删掉才恢复；写进去的左右 Win 都被映射成空，注销/重启生效。
	{ L"Win 键扫码映射", L"Win 键彻底按不出来，连 Win+L 都锁不了屏。",
		{ { HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Keyboard Layout", L"Scancode Map", 0, true } } },
	{ L"UAC 用户账户控制", L"提权再也不弹框，安全桌面被直接关掉。",
		{ { HKEY_LOCAL_MACHINE, kSysPolicyKey, L"EnableLUA", 1, false } } },
	{ L"切换用户入口", L"开始菜单关机旁边没有「切换用户」。",
		{ { HKEY_LOCAL_MACHINE, kSysPolicyKey, L"HideFastUserSwitching", 0, true } } },
	// 机器里多出来的「取得所有权」右键命令，整条 shell 子键删掉。
	{ L"右键管理员取得所有权", L"右键菜单多出「取得所有权」，要管理员权限才能用。",
		{ { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\*\\shell\\runas", nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\exefile\\shell\\runas2", nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\Directory\\shell\\runas", nullptr, 0, true, true },
		  { HKEY_CURRENT_USER, L"Software\\Classes\\*\\shell\\runas", nullptr, 0, true, true },
		  { HKEY_CURRENT_USER, L"Software\\Classes\\exefile\\shell\\runas2", nullptr, 0, true, true },
		  { HKEY_CURRENT_USER, L"Software\\Classes\\Directory\\shell\\runas", nullptr, 0, true, true } } },
	{ L"Windows Defender", L"自带杀毒被策略关死，还留了带空格的假键。",
		{ { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender", L"DisableAntiSpyware", 0, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender", L"DisableAntiVirus", 0, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender", L"ServiceKeepAlive", 0, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\Real-Time Protection", L"DisableRealtimeMonitoring", 0, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\ Real-Time Protection", L" DisableRealtimeMonitoring", 0, true } } },
	{ L"IE 主页被锁", L"IE 打开就是推广主页，选项里改不动。",
		{ { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\IE\\Main", L"Start Page", 0, true },
		  { HKEY_CURRENT_USER, L"SOFTWARE\\Policies\\Microsoft\\IE\\Main", L"Start Page", 0, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\IE\\MAIN", L"Start Page", 0, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Microsoft\\IE\\Main", L"Start Page", 0, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Baidu\\BaiduProtect\\LockIEStartPage", L"Start Page", 0, true },
		  { HKEY_CURRENT_USER, L"Software\\Microsoft\\IE\\Main", L"Start Page", 0, true },
		  { HKEY_USERS, L".DEFAULT\\SOFTWARE\\Microsoft\\IE\\Main", L"Start Page", 0, true },
		  { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Software\\Microsoft\\IE\\Main", L"Start Page", 0, true } } },
	// 禁下载/禁另存：IE 是 Zones\3 的 1803(文件下载) 和 2200(自动提示)，加 NoBrowserSaveAs；
	// Chrome/Edge 是 DownloadRestrictions 和 SaveAs；Firefox 是 DisableDownloads/BlockAboutDownloads。
	{ L"IE 下载与另存", L"IE 里点下载或「另存为」没反应，菜单是灰的。",
		{ { HKEY_CURRENT_USER, kIeZones3Key, L"1803", 0, true },
		  { HKEY_CURRENT_USER, kIeZones3Key, L"2200", 0, true },
		  { HKEY_CURRENT_USER, kIeRestrictionsKey, L"NoBrowserSaveAs", 0, true },
		  { HKEY_LOCAL_MACHINE, kIeRestrictionsKey, L"NoBrowserSaveAs", 0, true },
		  { HKEY_CURRENT_USER, kIeLegacyPolicyKey, L"NoBrowserSaveAs", 0, true },
		  { HKEY_LOCAL_MACHINE, kIeLegacyPolicyKey, L"NoBrowserSaveAs", 0, true } } },
	{ L"Chrome/Edge/Firefox 下载限制", L"浏览器下不了文件，也没有「另存为」。",
		{ { HKEY_CURRENT_USER, kChromePolicyKey, L"DownloadRestrictions", 0, true },
		  { HKEY_LOCAL_MACHINE, kChromePolicyKey, L"DownloadRestrictions", 0, true },
		  { HKEY_CURRENT_USER, kChromePolicyKey, L"SaveAs", 0, true },
		  { HKEY_LOCAL_MACHINE, kChromePolicyKey, L"SaveAs", 0, true },
		  { HKEY_CURRENT_USER, kEdgePolicyKey, L"DownloadRestrictions", 0, true },
		  { HKEY_LOCAL_MACHINE, kEdgePolicyKey, L"DownloadRestrictions", 0, true },
		  { HKEY_CURRENT_USER, kEdgePolicyKey, L"SaveAs", 0, true },
		  { HKEY_LOCAL_MACHINE, kEdgePolicyKey, L"SaveAs", 0, true },
		  { HKEY_CURRENT_USER, kFirefoxPolicyKey, L"DisableDownloads", 0, true },
		  { HKEY_LOCAL_MACHINE, kFirefoxPolicyKey, L"DisableDownloads", 0, true },
		  { HKEY_CURRENT_USER, kFirefoxPolicyKey, L"BlockAboutDownloads", 0, true },
		  { HKEY_LOCAL_MACHINE, kFirefoxPolicyKey, L"BlockAboutDownloads", 0, true } } },
	{ L"浏览器开发者工具", L"F12 和「开发者工具」菜单全被策略关掉。",
		{ { HKEY_CURRENT_USER, kChromePolicyKey, L"DeveloperToolsAvailability", 0, true },
		  { HKEY_LOCAL_MACHINE, kChromePolicyKey, L"DeveloperToolsAvailability", 0, true },
		  { HKEY_CURRENT_USER, kEdgePolicyKey, L"DeveloperToolsAvailability", 0, true },
		  { HKEY_LOCAL_MACHINE, kEdgePolicyKey, L"DeveloperToolsAvailability", 0, true },
		  { HKEY_CURRENT_USER, kFirefoxPolicyKey, L"DeveloperToolsAvailability", 0, true },
		  { HKEY_LOCAL_MACHINE, kFirefoxPolicyKey, L"DeveloperToolsAvailability", 0, true },
		  { HKEY_CURRENT_USER, kFirefoxPolicyKey, L"DisableDeveloperTools", 0, true },
		  { HKEY_LOCAL_MACHINE, kFirefoxPolicyKey, L"DisableDeveloperTools", 0, true } } },
	// 断网之后的离线小游戏：Chrome 恐龙、Edge 冲浪都靠这个策略关。
	{ L"浏览器离线小游戏", L"断网时的恐龙和冲浪小游戏被禁了。",
		{ { HKEY_CURRENT_USER, kChromePolicyKey, L"AllowDinosaurEasterEgg", 0, true },
		  { HKEY_LOCAL_MACHINE, kChromePolicyKey, L"AllowDinosaurEasterEgg", 0, true },
		  { HKEY_CURRENT_USER, kEdgePolicyKey, L"AllowSurfGame", 0, true },
		  { HKEY_LOCAL_MACHINE, kEdgePolicyKey, L"AllowSurfGame", 0, true } } },
	{ L"任务栏右键", L"右键任务栏是空的，从这里进任务管理器也不行。",
		{ { HKEY_CURRENT_USER, kExplorerPolicyKey, L"NoTrayContextMenu", 0, true },
		  { HKEY_LOCAL_MACHINE, kExplorerPolicyKey, L"NoTrayContextMenu", 0, true } } },
	{ L"添加或删除程序", L"控制面板里卸载程序的入口不见了。",
		{ { HKEY_CURRENT_USER, kUninstallPolicyKey, L"NoAddRemovePrograms", 0, true },
		  { HKEY_LOCAL_MACHINE, kUninstallPolicyKey, L"NoAddRemovePrograms", 0, true } } },
	{ L"U 盘写保护与禁用", L"U 盘能读不能写，或者插了完全没反应。",
		{ { HKEY_LOCAL_MACHINE, kStoragePolicyKey, L"WriteProtect", 0, false },
		  { HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\USBSTOR", L"Start", 3, false },
		  { HKEY_LOCAL_MACHINE, L"SYSTEM\\ControlSet001\\Services\\USBSTOR", L"Start", 3, false },
		  { HKEY_LOCAL_MACHINE, L"SYSTEM\\ControlSet002\\Services\\USBSTOR", L"Start", 3, false },
		  { HKEY_LOCAL_MACHINE, L"SYSTEM\\ControlSet003\\Services\\USBSTOR", L"Start", 3, false },
		  { HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\UASPStor", L"Start", 3, false } } },
	{ L"任务视图按钮", L"任务栏上的任务视图图标被隐藏了。",
		{ { HKEY_CURRENT_USER, kExplorerAdvancedKey, L"ShowTaskViewButton", 1, false } } },
	{ L"任务栏搜索框", L"任务栏上的搜索框不见了。",
		{ { HKEY_CURRENT_USER, kSearchKey, L"SearchboxTaskbarMode", 1, false } } },
	{ L"Edge 小组件", L"Edge 新标签页侧边的小组件入口被策略关掉。",
		{ { HKEY_LOCAL_MACHINE, kEdgePolicyKey, L"WebWidgetAllowed", 0, true } } },
	{ L"Microsoft Store", L"应用商店入口被策略移除。",
		{ { HKEY_LOCAL_MACHINE, kStorePolicyKey, L"RemoveWindowsStore", 0, true } } },
	{ L"桌面独立进程", L"explorer 桌面被限制和外壳挤在同一个进程里。",
		{ { HKEY_CURRENT_USER, kExplorerRunKey, L"DesktopProcess", 0, true } } },
	// 旧版小游戏走的是 IFEO：直接给游戏 exe 挂上调试器，双击就被劫走。整条子键删掉。
	{ L"旧版小游戏", L"扫雷、纸牌这些老游戏点开没反应，IFEO 里留着劫持项。",
		{ { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"sidebar"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"Chess"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"FreeCell"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"Hearts"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"Minesweeper"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"PurblePlace"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"Mahjong"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"SpiderSolitaire"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"bckgzm"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"chkrzm"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"shvlzm"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"Solitaire"), nullptr, 0, true, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"winmine"), nullptr, 0, true, true } } },
	// 机房管理助手清空快速启动/任务栏固定/收藏夹 links，再塞自己的假 IE 和导航 .url。
	// 被清掉的原快捷方式找不回来，这里只删假文件并把 LinksBar 开关关掉。
	{ L"假 IE 与导航快捷方式", L"任务栏固定栏和收藏夹 links 被清空，只剩假的 IE 和百度导航。",
		{ { nullptr, nullptr, nullptr, 0, false, false, nullptr, L"%APPDATA%\\Microsoft\\Internet Explorer\\Quick Launch\\Internet Explore.lnk" },
		  { nullptr, nullptr, nullptr, 0, false, false, nullptr, L"%APPDATA%\\Microsoft\\Internet Explorer\\Quick Launch\\zy\\Internet Explore.lnk" },
		  { nullptr, nullptr, nullptr, 0, false, false, nullptr, L"%APPDATA%\\Microsoft\\Internet Explorer\\Quick Launch\\User Pinned\\TaskBar\\Internet Explore.lnk" },
		  { nullptr, nullptr, nullptr, 0, false, false, nullptr, L"%APPDATA%\\Microsoft\\Internet Explorer\\Quick Launch\\User Pinned\\TaskBar\\zy\\Internet Explore.lnk" },
		  { nullptr, nullptr, nullptr, 0, false, false, nullptr, L"%USERPROFILE%\\Favorites\\links\\zy\\百度搜索&网址导航.url" },
		  { nullptr, nullptr, nullptr, 0, false, false, nullptr, L"%USERPROFILE%\\Favorites\\links\\百度搜索&网址导航.url" },
		  { HKEY_CURRENT_USER, L"Software\\Microsoft\\Internet Explorer\\LinksBar", L"Enabled", 0, false } } },
	{ L"锁屏", L"按 Win+L 没反应，锁屏入口被策略关了。",
		{ { HKEY_CURRENT_USER, kSysPolicyKey, L"DisableLockWorkstation", 0, true },
		  { HKEY_LOCAL_MACHINE, kSysPolicyKey, L"DisableLockWorkstation", 0, true } } },
	{ L"Windows 防火墙", L"防火墙三个配置档都被关掉了。",
		{ { HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\SharedAccess\\Parameters\\FirewallPolicy\\DomainProfile", L"EnableFirewall", 1, false },
		  { HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\SharedAccess\\Parameters\\FirewallPolicy\\StandardProfile", L"EnableFirewall", 1, false },
		  { HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\SharedAccess\\Parameters\\FirewallPolicy\\PublicProfile", L"EnableFirewall", 1, false } } },
	{ L"IPv6 被禁用", L"DisabledComponents 写成了 255，IPv6 栈整个关掉。",
		{ { HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Tcpip6\\Parameters", L"DisabledComponents", 0, true } } },
	{ L"触摸键盘图标", L"任务栏右下角的触摸键盘图标被隐藏了。",
		{ { HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\TabletTip\\1.7", L"TipbandDesiredVisibility", 0, true } } },
	// 劫持是「点开没反应」，不是「提示被禁用」，前面那些策略项一条都盖不住。
	// 只清这几个常见目标的 Debugger 值，子键本身留着 —— 别的软件可能要靠它工作。
	{ L"程序被劫持", L"任务管理器、regedit、cmd 点开没反应或弹出别的程序。",
		{ { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"taskmgr.exe"), L"Debugger", 0, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"regedit.exe"), L"Debugger", 0, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"cmd.exe"), L"Debugger", 0, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"msconfig.exe"), L"Debugger", 0, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"control.exe"), L"Debugger", 0, true },
		  // 放大镜、粘滞键被挂空调试器：辅助功能提权通道一起堵了。
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"Magnify.exe"), L"Debugger", 0, true },
		  { HKEY_LOCAL_MACHINE, DZJS_IFEO_KEY(L"sethc.exe"), L"Debugger", 0, true } } },
};
#undef DZJS_IFEO_KEY
constexpr int kRepairEntryCount = static_cast<int>(sizeof(kRepairEntries) / sizeof(kRepairEntries[0]));

struct RepairTool {
	const wchar_t* label;
	const wchar_t* command;
};

// 右边那排入口。都是系统自带的老面孔，写死命令比去猜快捷方式位置可靠。
const RepairTool kRepairTools[] = {
	{ L"控制面板", L"control.exe" },
	{ L"任务管理器", L"taskmgr.exe" },
	{ L"设备管理器", L"devmgmt.msc" },
	{ L"服务", L"services.msc" },
	{ L"事件查看器", L"eventvwr.msc" },
	{ L"注册表", L"regedit.exe" },
	{ L"组策略", L"gpedit.msc" },
	{ L"防火墙", L"wf.msc" },
	{ L"系统信息", L"msinfo32.exe" },
	{ L"磁盘管理", L"diskmgmt.msc" },
	{ L"命令提示符", L"cmd.exe" },
	{ L"程序和功能", L"appwiz.cpl" },
};
constexpr int kRepairToolCount = static_cast<int>(sizeof(kRepairTools) / sizeof(kRepairTools[0]));
// 这两个数组的格数写死在 MainWindow.h 里（命中矩形要提前占位），条目数变了
// 就会越界写，所以在这里卡住。
static_assert(kRepairEntryCount == 40, "repairRowRects 是 40 格，改条目数要同步");
static_assert(kRepairToolCount == 12, "repairToolRects 是 12 格，改工具数要同步");

// 策略改完，外壳不会主动重读。广播一次比要求用户注销温和，超时就放弃 ——
// 这一下不该把界面卡住超过 0.6 秒。
void NotifyPolicyChanged()
{
	SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
		reinterpret_cast<LPARAM>(L"Policy"), SMTO_ABORTIFHUNG, 600, nullptr);
}

void MainWindow::PaintRepair(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const bool d = darkMode;
	const Color titleColor = C(d, 30, 36, 33, 225, 233, 229);
	const Color mutedColor = C(d, 116, 125, 120, 146, 158, 152);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);

	const float cardH = static_cast<float>(height) - y - 20.0f;
	// 右侧工具卡固定宽度，左边吃剩下的。960 的最小宽度下左边还有 388。
	const float toolsW = 268.0f;
	const float leftW = w - toolsW - 16.0f;

	SoftShadow(g, RectF(x, y, leftW, cardH), 12, d);
	FillRound(g, RectF(x, y, leftW, cardH), 12, C(d, 255, 255, 255, 33, 40, 37));
	DrawIcon(g, 15, x + 30, y + 24, primary, 20);
	Text(g, L"被锁住的项", x + 60, y + 18, 220, 26, 16, FontStyleBold, titleColor);
	TextSingleLine(g, L"逐条点右边放开，也可以一次全修。", x + 60, y + 44, leftW - 250, 18, 10,
		FontStyleRegular, mutedColor);

	repairAllRect = ToRect(RectF(x + leftW - 166, y + 18, 134, 40));
	PaintButton(g, RectF(x + leftW - 166, y + 18, 134, 40), L"一键修复", kRepairAll,
		ButtonStyle::Primary, 20, 11);

	const float rowTop = y + 74.0f;
	const float rowH = 44.0f;
	const float rowStep = 50.0f;
	const float bottomReserve = 44.0f;
	// 条目比卡片能摆下的多，列表按首行下标滚动。可见行数每次绘制都重算，
	// 窗口拉高就多露几行，滚到底也不会留下半行。
	const float listH = (std::max)(rowStep, y + cardH - bottomReserve - rowTop);
	repairVisibleRows = (std::max)(1, (std::min)(kRepairEntryCount,
		static_cast<int>(listH / rowStep)));
	const int maxOffset = kRepairEntryCount - repairVisibleRows;
	repairListOffset = (std::max)(0, (std::min)(repairListOffset, maxOffset));
	repairListRect = ToRect(RectF(x + 18, rowTop, leftW - 36, repairVisibleRows * rowStep));
	// 滚出去的行把命中矩形清掉，否则点状态栏那一片会误触到最后一条。
	for (RECT& rect : repairRowRects) rect = {};
	for (int row = 0; row < repairVisibleRows; ++row) {
		const int i = repairListOffset + row;
		const RepairEntry& entry = kRepairEntries[i];
		const float ry = rowTop + row * rowStep;
		FillRound(g, RectF(x + 18, ry, leftW - 36, rowH), 10, C(d, 247, 250, 248, 42, 50, 47));
		// 标题和说明合成一块 34 高的文字，整体垂直居中。
		const float textTop = ry + (rowH - 34.0f) * 0.5f;
		TextSingleLine(g, entry.title, x + 34, textTop, leftW - 142, 17, 12, FontStyleBold, titleColor);
		TextSingleLine(g, entry.detail, x + 34, textTop + 17, leftW - 142, 15, 10, FontStyleRegular, mutedColor);
		repairRowRects[i] = ToRect(RectF(x + leftW - 96, ry + (rowH - 28.0f) * 0.5f, 60, 28));
		PaintButton(g, RectF(x + leftW - 96, ry + (rowH - 28.0f) * 0.5f, 60, 28), L"修复",
			kRepairRowFirst + i, ButtonStyle::Tonal, 14, -1);
	}
	if (maxOffset > 0) {
		const float trackY = rowTop + 6.0f;
		const float trackH = repairVisibleRows * rowStep - 12.0f;
		const float thumbH = (std::max)(24.0f,
			trackH * repairVisibleRows / static_cast<float>(kRepairEntryCount));
		const float thumbY = trackY + (trackH - thumbH) * repairListOffset / static_cast<float>(maxOffset);
		FillRound(g, RectF(x + leftW - 14, trackY, 4, trackH), 2, C(d, 212, 220, 216, 69, 78, 74));
		FillRound(g, RectF(x + leftW - 14, thumbY, 4, thumbH), 2, primary);
	}
	if (!repairStatus.empty()) {
		TextSingleLine(g, repairStatus.c_str(), x + 30, y + cardH - 32.0f, leftW - 60, 20, 10,
			repairStatusError ? FontStyleBold : FontStyleRegular,
			repairStatusError ? errorColor : primary);
	}

	const float tx = x + leftW + 16.0f;
	const float chipGap = 8.0f;
	const float chipW = (toolsW - 36.0f - chipGap) * 0.5f;
	const float chipH = 34.0f;
	const float toolRows = static_cast<float>((kRepairToolCount + 1) / 2);
	const float toolsCardH = (std::min)(cardH, 62.0f + toolRows * (chipH + chipGap) + 46.0f);
	SoftShadow(g, RectF(tx, y, toolsW, toolsCardH), 12, d);
	FillRound(g, RectF(tx, y, toolsW, toolsCardH), 12, C(d, 255, 255, 255, 33, 40, 37));
	DrawIcon(g, 2, tx + 22, y + 20, C(d, 70, 78, 74, 190, 202, 196), 18);
	Text(g, L"系统工具", tx + 50, y + 17, 160, 24, 14, FontStyleBold, titleColor);
	for (int i = 0; i < kRepairToolCount; ++i) {
		const float cx = tx + 18 + (i % 2) * (chipW + chipGap);
		const float cy = y + 54 + (i / 2) * (chipH + chipGap);
		repairToolRects[i] = ToRect(RectF(cx, cy, chipW, chipH));
		PaintButton(g, RectF(cx, cy, chipW, chipH), kRepairTools[i].label,
			kRepairToolFirst + i, ButtonStyle::Ghost, 10, -1);
	}
	Text(g, L"改完的项多数要注销或重开资源管理器才彻底生效。", tx + 18,
		y + toolsCardH - 38.0f, toolsW - 36, 32, 10, FontStyleRegular, mutedColor);
}

int MainWindow::HitRepairPageAt(POINT point) const
{
	if (page != Page::Repair) return -1;
	if (Hit(repairAllRect, point)) return kRepairAll;
	for (int i = 0; i < kRepairEntryCount; ++i) {
		if (Hit(repairRowRects[i], point)) return kRepairRowFirst + i;
	}
	for (int i = 0; i < kRepairToolCount; ++i) {
		if (Hit(repairToolRects[i], point)) return kRepairToolFirst + i;
	}
	return -1;
}

void MainWindow::ScrollRepair(int notches)
{
	if (notches == 0) return;
	const int maxOffset = (std::max)(0, kRepairEntryCount - repairVisibleRows);
	const int next = (std::max)(0, (std::min)(maxOffset, repairListOffset - notches * 3));
	if (next == repairListOffset) return;
	repairListOffset = next;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

// 0 = 本来就没锁，1 = 已放开，2 = 写不进去（多半是没有管理员权限）。
int MainWindow::ApplyRepairEntry(int index, std::wstring* detail)
{
	if (index < 0 || index >= kRepairEntryCount) return 0;
	const RepairEntry& entry = kRepairEntries[index];
	int locked = 0;
	int changed = 0;
	DWORD lastError = ERROR_SUCCESS;
	for (int i = 0; i < kRepairOpMax; ++i) {
		const RepairOp& op = entry.ops[i];
		if (op.filePath != nullptr) {
			wchar_t path[MAX_PATH] = {};
			if (!ExpandEnvironmentStringsW(op.filePath, path, MAX_PATH)) continue;
			const DWORD attr = GetFileAttributesW(path);
			if (attr == INVALID_FILE_ATTRIBUTES) continue;
			++locked;
			if (attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path, attr & ~FILE_ATTRIBUTE_READONLY);
			if (DeleteFileW(path) || GetLastError() == ERROR_FILE_NOT_FOUND) ++changed;
			else lastError = GetLastError();
			continue;
		}
		if (op.key == nullptr) continue;
		if (!op.removeKey && op.name == nullptr) continue;
		if (op.removeKey) {
			// 整条子键删掉：只对 IFEO 那种「子键本身就是劫持」的项用。
			// 必须带 KEY_SET_VALUE：RegDeleteTree 删值时会按这个权限打开，只给
			// DELETE/QUERY 的话对只有值的叶子键也返回 ERROR_ACCESS_DENIED。
			REGSAM access = KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE | KEY_SET_VALUE | DELETE;
			if (op.root == HKEY_LOCAL_MACHINE) access |= KEY_WOW64_64KEY;
			HKEY key = nullptr;
			if (RegOpenKeyExW(op.root, op.key, 0, access, &key) != ERROR_SUCCESS) continue;
			++locked;
			LONG status = RegDeleteTreeW(key, nullptr);
			RegCloseKey(key);
			if (status == ERROR_SUCCESS) {
				const REGSAM view = op.root == HKEY_LOCAL_MACHINE ? KEY_WOW64_64KEY : 0;
				const LONG del = RegDeleteKeyExW(op.root, op.key, view, 0);
				if (del != ERROR_SUCCESS && del != ERROR_FILE_NOT_FOUND) status = del;
			}
			if (status == ERROR_SUCCESS) ++changed;
			else lastError = static_cast<DWORD>(status);
			continue;
		}
		HKEY handle = nullptr;
		// 只是清一个值，不用整个键的写权限；键打不开说明这一项本来就没被锁。
		// 主程序是 32 位：HKLM\SOFTWARE 会被重定向到 WOW6432Node，而策略值在
		// 64 位视图里，必须显式要 KEY_WOW64_64KEY，否则读不到也删不掉。
		REGSAM access = KEY_QUERY_VALUE | KEY_SET_VALUE;
		if (op.root == HKEY_LOCAL_MACHINE) access |= KEY_WOW64_64KEY;
		if (RegOpenKeyExW(op.root, op.key, 0, access, &handle) != ERROR_SUCCESS) {
			continue;
		}
		DWORD type = 0;
		DWORD size = 0;
		const LONG query = RegQueryValueExW(handle, op.name, nullptr, &type, nullptr, &size);
		if (query != ERROR_SUCCESS && query != ERROR_MORE_DATA) {
			RegCloseKey(handle);
			continue;
		}
		++locked;
		LONG status = ERROR_SUCCESS;
		if (op.remove) {
			status = RegDeleteValueW(handle, op.name);
		} else if (op.text != nullptr) {
			status = RegSetValueExW(handle, op.name, 0, REG_SZ,
				reinterpret_cast<const BYTE*>(op.text),
				static_cast<DWORD>((wcslen(op.text) + 1) * sizeof(wchar_t)));
		} else {
			const DWORD data = op.value;
			status = RegSetValueExW(handle, op.name, 0, REG_DWORD,
				reinterpret_cast<const BYTE*>(&data), sizeof(data));
		}
		RegCloseKey(handle);
		if (status == ERROR_SUCCESS) ++changed;
		else lastError = static_cast<DWORD>(status);
	}
	if (locked == 0) {
		if (detail) *detail = L" —— 本来就没被锁";
		return 0;
	}
	if (changed == 0) {
		if (detail) *detail = lastError == ERROR_ACCESS_DENIED
			? L" —— 没有权限，用管理员身份运行"
			: L" —— 写入失败";
		return 2;
	}
	if (detail) *detail = L" —— 已放开";
	return 1;
}

void MainWindow::RunRepair(int index)
{
	if (index < 0 || index >= kRepairEntryCount) return;
	std::wstring detail;
	const int result = ApplyRepairEntry(index, &detail);
	repairStatus = std::wstring(L"「") + kRepairEntries[index].title + L"」" + detail;
	repairStatusError = result == 2;
	if (currentLogger) {
		if (result == 1) currentLogger->LogInfo(L"系统修复：%s 已放开", kRepairEntries[index].title);
		else if (result == 2) currentLogger->LogWarn(L"系统修复：%s 写入失败", kRepairEntries[index].title);
	}
	NotifyPolicyChanged();
	ShowFastTip(repairStatus.c_str());
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::RunAllRepairs()
{
	int fixedCount = 0;
	int cleanCount = 0;
	int failedCount = 0;
	std::wstring failedNames;
	for (int i = 0; i < kRepairEntryCount; ++i) {
		const int result = ApplyRepairEntry(i, nullptr);
		if (result == 1) ++fixedCount;
		else if (result == 0) ++cleanCount;
		else {
			++failedCount;
			if (!failedNames.empty()) failedNames += L"、";
			failedNames += kRepairEntries[i].title;
		}
	}
	wchar_t text[192] = {};
	if (failedCount == 0) {
		swprintf_s(text, L"已放开 %d 项，%d 项本来就是正常的", fixedCount, cleanCount);
	} else {
		swprintf_s(text, L"已放开 %d 项，%d 项没改动（需要管理员权限）", fixedCount, failedCount);
	}
	repairStatus = text;
	repairStatusError = failedCount > 0;
	if (currentLogger) {
		if (failedCount == 0)
			currentLogger->LogInfo(L"系统修复：全量执行，放开 %d 项、正常 %d 项、失败 0 项",
				fixedCount, cleanCount);
		else
			currentLogger->LogInfo(L"系统修复：全量执行，放开 %d 项、正常 %d 项、失败 %d 项（%s）",
				fixedCount, cleanCount, failedCount, failedNames.c_str());
	}
	NotifyPolicyChanged();
	ShowFastTip(repairStatus.c_str());
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::OpenRepairTool(int index)
{
	if (index < 0 || index >= kRepairToolCount) return;
	const wchar_t* command = kRepairTools[index].command;
	const HINSTANCE result = ShellExecuteW(_hWnd, L"open", command, nullptr, nullptr, SW_SHOWNORMAL);
	if (reinterpret_cast<INT_PTR>(result) <= 32) {
		// gpedit.msc 在家庭版上本来就不存在，照实说，别装成"已打开"。
		repairStatus = std::wstring(L"打不开「") + kRepairTools[index].label + L"」";
		repairStatusError = true;
		if (currentLogger) currentLogger->LogWarn(L"系统工具：%s 启动失败", command);
		ShowFastTip(repairStatus.c_str());
		InvalidateRect(_hWnd, nullptr, FALSE);
	}
}

void MainWindow::PaintCommunity(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const bool d = darkMode;
	const Color titleColor = C(d, 30, 36, 33, 225, 233, 229);
	const Color bodyColor = C(d, 81, 91, 86, 171, 183, 177);
	const Color mutedColor = C(d, 116, 125, 120, 146, 158, 152);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);

	// 群卡。这一页的整个用意就是让人一眼看见群号，所以底色不再用白卡片，
	// 直接用主色浅调铺满上半屏 —— 位置、字号、配色三样一起往"显眼"上走。
	const float heroH = 198.0f;
	SoftShadow(g, RectF(x, y, w, heroH), 12, d);
	{
		LinearGradientBrush hero(PointF(x, y), PointF(x + w, y + heroH),
			C(d, 219, 238, 232, 41, 73, 66), C(d, 199, 228, 218, 30, 56, 50));
		FillRound(g, RectF(x, y, w, heroH), 12, hero);
	}
	FillRound(g, RectF(x + 36, y + 44, 92, 92), 26, primary);
	DrawIcon(g, 14, x + 62, y + 70, C(d, 255, 255, 255, 0, 55, 49), 40);

	Text(g, L"QQ \u4ea4\u6d41\u7fa4", x + 156, y + 28, 420, 38, 27, FontStyleBold, titleColor);
	Text(g, kCommunityNumber, x + 154, y + 68, 420, 46, 32, FontStyleBold, primary);
	TextSingleLine(g, L"\u88c5\u597d\u4e4b\u540e\u9047\u5230\u95ee\u9898\uff0c\u76f4\u63a5\u8fdb\u7fa4\u95ee\uff1b\u53cd\u9988\u524d\u5148\u770b\u4e0b\u9762\u7684\u66f4\u65b0\u65e5\u5fd7\u3002",
		x + 156, y + 116, w - 240, 20, 11, FontStyleRegular, bodyColor);

	communityJoinRect = ToRect(RectF(x + 156, y + 142, 168, 42));
	PaintButton(g, RectF(x + 156, y + 142, 168, 42), L"\u52a0\u5165\u7fa4\u804a", kCommunityJoin,
		ButtonStyle::Primary, 21, 14);

	// 更新日志卡，占满剩余高度。内容来自官网 version.txt，只在进页面时取一次。
	const float logY = y + heroH + 18.0f;
	const float logH = static_cast<float>(height) - logY - 20.0f;
	SoftShadow(g, RectF(x, logY, w, logH), 12, d);
	FillRound(g, RectF(x, logY, w, logH), 12, C(d, 255, 255, 255, 33, 40, 37));
	Text(g, L"\u66f4\u65b0\u65e5\u5fd7", x + 42, logY + 18, 120, 24, 14, FontStyleBold, titleColor);
	TextSingleLine(g, L"\u53d6\u81ea\u5b98\u7f51\uff0c\u53ea\u663e\u793a\u6700\u8fd1\u51e0\u7248", x + 126, logY + 23,
		240, 18, 10, FontStyleRegular, mutedColor);
	communitySiteRect = ToRect(RectF(x + w - 176, logY + 14, 134, 32));
	PaintButton(g, RectF(x + w - 176, logY + 14, 134, 32), L"\u5b98\u7f51\u770b\u5168\u90e8", kCommunitySite,
		ButtonStyle::Ghost, 16, -1);
	{
		Pen line(C(d, 226, 233, 229, 48, 56, 52), 1.0f);
		g.DrawLine(&line, x + 42, logY + 56, x + w - 42, logY + 56);
	}

	const float contentX = x + 42.0f;
	const float contentY = logY + 68.0f;
	const float contentW = w - 84.0f;
	if (changelogEntries.empty()) {
		const wchar_t* line = changelogLoading ? L"\u6b63\u5728\u4ece\u5b98\u7f51\u83b7\u53d6\u66f4\u65b0\u65e5\u5fd7\u2026"
			: (changelogFailed ? (changelogStatus.empty() ? L"\u6ca1\u80fd\u8fde\u4e0a\u5b98\u7f51" : changelogStatus.c_str())
				: L"\u5b98\u7f51\u6682\u65f6\u6ca1\u6709\u53ef\u663e\u793a\u7684\u65e5\u5fd7\u3002");
		Text(g, line, contentX, contentY + 34, contentW, 24, 12, FontStyleRegular,
			changelogFailed && !changelogLoading ? errorColor : mutedColor, StringAlignmentCenter);
		if (changelogFailed && !changelogLoading) {
			communityRetryRect = ToRect(RectF(x + (w - 120.0f) / 2.0f, contentY + 74, 120, 38));
			PaintButton(g, RectF(x + (w - 120.0f) / 2.0f, contentY + 74, 120, 38), L"\u91cd\u8bd5",
				kCommunityRetry, ButtonStyle::Tonal, 19, -1);
		}
	} else {
		float rowY = contentY;
		for (size_t i = 0; i < changelogEntries.size(); ++i) {
			const ChangelogEntry& entry = changelogEntries[i];
			TextSingleLine(g, entry.version.c_str(), contentX, rowY, 90, 22, 13, FontStyleBold, primary);
			TextSingleLine(g, entry.date.c_str(), contentX + 92, rowY + 3, 110, 18, 10,
				FontStyleRegular, mutedColor);
			rowY += 24.0f;
			const int shown = static_cast<int>((std::min)(entry.items.size(), static_cast<size_t>(4)));
			for (int k = 0; k < shown; ++k) {
				const std::wstring line = std::wstring(L"\u00b7 ") + entry.items[static_cast<size_t>(k)];
				TextSingleLine(g, line.c_str(), contentX + 2, rowY, contentW - 2, 18, 11,
					FontStyleRegular, bodyColor);
				rowY += 19.0f;
			}
			rowY += 12.0f;
			if (rowY > logY + logH - 44.0f) break;
		}
		if (changelogLoading) {
			TextSingleLine(g, L"\u6b63\u5728\u5237\u65b0\u2026", contentX, logY + logH - 30.0f,
				contentW, 18, 10, FontStyleRegular, mutedColor);
		}
	}
}

void MainWindow::StartChangelogFetch(bool userInitiated)
{
	if (changelogLoading) return;
	// 已经有一份日志时，除非用户自己点重试，否则不反复打扰服务器。
	if (!userInitiated && !changelogEntries.empty()) return;
	changelogLoading = true;
	changelogFailed = false;
	changelogStatus.clear();
	if (userInitiated) changelogEntries.clear();

	auto* context = new (std::nothrow) ChangelogFetchContext();
	if (context == nullptr) {
		changelogLoading = false;
		changelogFailed = true;
		changelogStatus = L"\u5185\u5b58\u4e0d\u8db3\uff0c\u6ca1\u80fd\u53d1\u8d77\u83b7\u53d6";
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	context->window = _hWnd;
	HANDLE thread = CreateThread(nullptr, 0, ChangelogFetchThread, context, 0, nullptr);
	if (thread) {
		CloseHandle(thread);
	} else {
		delete context;
		changelogLoading = false;
		changelogFailed = true;
		changelogStatus = L"\u6ca1\u80fd\u542f\u52a8\u83b7\u53d6\u7ebf\u7a0b";
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FinishChangelogFetch(bool ok, const std::string& body, const std::wstring& error)
{
	changelogLoading = false;
	if (ok) {
		ApplyChangelogText(body);
		changelogFailed = changelogEntries.empty();
		if (changelogFailed) changelogStatus = L"\u5b98\u7f51\u8fd4\u56de\u7684\u65e5\u5fd7\u662f\u7a7a\u7684";
	} else {
		changelogFailed = true;
		changelogStatus = error.empty() ? L"\u6ca1\u80fd\u8fde\u4e0a\u5b98\u7f51" : error;
		if (currentLogger) currentLogger->LogWarn(L"更新日志：获取失败 —— %s", changelogStatus.c_str());
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

// version.txt 的结构：一块一个版本，首行 "vX.Y.Z"，次行日期，"新增与修复"
// 之类的分组标题，然后是 "- 条目"。块与块之间有时没有空行，所以靠首行的
// 版本号切，不能靠空行切。
void MainWindow::ApplyChangelogText(const std::string& utf8)
{
	changelogEntries.clear();
	if (utf8.empty()) return;
	const int chars = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
		static_cast<int>(utf8.size()), nullptr, 0);
	if (chars <= 0) return;
	std::wstring text(static_cast<size_t>(chars), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), &text[0], chars);

	auto isVersionLine = [](const std::wstring& line) {
		return line.size() >= 2 && (line[0] == L'v' || line[0] == L'V') && iswdigit(line[1]) != 0;
	};
	auto isDateLine = [](const std::wstring& line) {
		// 2026.12.05 这种形状，长度和点号位置都卡住，免得把条目里的数字认成日期。
		if (line.size() < 8) return false;
		int digits = 0;
		for (size_t i = 0; i < line.size() && i < 10; ++i) {
			if (iswdigit(line[i])) { ++digits; continue; }
			if (line[i] != L'.') return false;
		}
		return digits >= 6;
	};

	ChangelogEntry current;
	bool inBlock = false;
	auto flush = [&]() {
		if (inBlock && !current.version.empty() && !current.items.empty()) {
			if (current.items.size() > 6) current.items.resize(6);
			changelogEntries.push_back(current);
		}
		current = ChangelogEntry();
		inBlock = false;
	};

	size_t begin = 0;
	while (begin <= text.size()) {
		size_t end = text.find(L'\n', begin);
		if (end == std::wstring::npos) end = text.size();
		std::wstring line = text.substr(begin, end - begin);
		if (!line.empty() && line.back() == L'\r') line.pop_back();
		while (!line.empty() && (line.front() == L' ' || line.front() == L'\t')) line.erase(line.begin());
		if (isVersionLine(line)) {
			flush();
			current.version = line;
			current.date.clear();
			inBlock = true;
		} else if (inBlock) {
			if (current.date.empty() && isDateLine(line)) {
				current.date = line;
			} else if (!line.empty() && line[0] == L'-') {
				std::wstring item = line.substr(1);
				while (!item.empty() && (item.front() == L' ' || item.front() == L'\t')) item.erase(item.begin());
				if (!item.empty()) current.items.push_back(item);
			}
		}
		if (end >= text.size()) break;
		begin = end + 1;
	}
	flush();
	// 页面只有一屏，三块足够；再多也画不下，不如把位置留给官网链接。
	if (changelogEntries.size() > 3) changelogEntries.resize(3);
}

void MainWindow::PaintFeedbackDialog(Graphics& g, int width, int height)
{
	if (!feedbackDialogVisible) return;
	const bool d = darkMode;
	const float appear = (std::max)(0.0f, (std::min)(1.0f, feedbackDialogAppear));
	auto fade = [appear](const Color& color) {
		return Color(static_cast<BYTE>(color.GetA() * appear), color.GetR(), color.GetG(), color.GetB());
	};
	const Color onSurface = C(d, 26, 30, 28, 232, 238, 235);
	const Color onSurfaceVariant = C(d, 96, 104, 100, 168, 179, 174);
	const Color outline = C(d, 130, 139, 134, 138, 149, 144);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color container = C(d, 243, 247, 245, 38, 45, 42);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);

	{
		SolidBrush veil(Color(static_cast<BYTE>((d ? 115.0f : 82.0f) * appear), 0, 0, 0));
		g.FillRectangle(&veil, 0, 0, width, height);
	}

	const FeedbackGeometry geo = ComputeFeedbackGeometry(width, height);
	const float cardX = geo.card.X;
	const float cardY = geo.card.Y;
	const float cardW = geo.card.Width;
	const float cardH = geo.card.Height;

	SoftShadow(g, geo.card, 28.0f, d, 1.6f * appear);
	FillRound(g, geo.card, 28.0f, fade(container));

	DrawIcon(g, 2, cardX + 24.0f, cardY + 26.0f, fade(primary), 24);
	Text(g, L"问题上报", cardX + 58.0f, cardY + 24.0f, cardW - 82.0f, 28.0f, 20, FontStyleBold,
		fade(onSurface));
	TextSingleLine(g, L"写清问题和复现步骤，日志、崩溃报告与系统信息会一并附上",
		cardX + 24.0f, cardY + 58.0f, cardW - 48.0f, 18.0f, 12, FontStyleRegular,
		fade(onSurfaceVariant));
	{
		Pen pen(fade(outline), 1.0f);
		g.DrawLine(&pen, cardX + 24.0f, cardY + 90.0f, cardX + cardW - 24.0f, cardY + 90.0f);
	}

	auto label = [&](const RectF& rect, const wchar_t* text, bool required) {
		TextSingleLine(g, text, rect.X, rect.Y, rect.Width - 56.0f, rect.Height, 11,
			FontStyleBold, fade(onSurfaceVariant));
		if (required) {
			TextSingleLine(g, L"必填", rect.X + rect.Width - 52.0f, rect.Y, 52.0f, rect.Height, 10,
				FontStyleRegular, fade(primary));
		}
	};
	label(geo.descLabel, L"问题描述", true);
	label(geo.reproLabel, L"复现步骤", true);
	label(geo.contactLabel, L"联系方式（可选）", false);

	// 输入框：EDIT 盖在中间，这里只画圆角底和一圈描边。填充色必须和
	// feedbackFieldBrush 完全一致，否则圆角里会露出一个色差方块。
	auto field = [&](const RectF& box, bool focused) {
		FillRound(g, box, 12.0f, fade(C(d, 243, 247, 245, 38, 45, 42)));
		StrokeRound(g, box, 12.0f, focused ? fade(primary) : fade(outline), focused ? 1.6f : 1.0f);
	};
	field(geo.descBox, GetFocus() == feedbackDescEdit);
	field(geo.reproBox, GetFocus() == feedbackReproEdit);
	field(geo.contactBox, GetFocus() == feedbackContactEdit);

	// 写清"会上传什么"，比一句"我们重视你的隐私"有用。
	TextSingleLine(g, L"附带内容：运行日志、注入与崩溃报告、系统版本与硬件信息、当前防护状态。不含个人文件。",
		cardX + 24.0f, cardY + 446.0f, cardW - 48.0f, 18.0f, 10, FontStyleRegular,
		fade(onSurfaceVariant));

	if (!feedbackStatus.empty()) {
		Text(g, feedbackStatus.c_str(), cardX + 24.0f, cardY + 470.0f, cardW - 48.0f, 38.0f, 11,
			feedbackSubmitFailed ? FontStyleBold : FontStyleRegular,
			feedbackSubmitFailed ? fade(errorColor) : fade(onSurfaceVariant));
	}

	const float buttonY = cardY + cardH - 24.0f - 40.0f;
	const float submitW = 120.0f;
	const float cancelW = 88.0f;
	const float gap = 10.0f;
	const float submitX = cardX + cardW - 24.0f - submitW;
	const float cancelX = submitX - gap - cancelW;
	feedbackSubmitRect = ToRect(RectF(submitX, buttonY, submitW, 40.0f));
	feedbackCancelRect = ToRect(RectF(cancelX, buttonY, cancelW, 40.0f));
	PaintButton(g, RectF(submitX, buttonY, submitW, 40.0f),
		feedbackSubmitting ? L"提交中…" : L"提交上报", kFeedbackSubmit,
		ButtonStyle::Primary, 20.0f, -1, !feedbackSubmitting);
	PaintButton(g, RectF(cancelX, buttonY, cancelW, 40.0f), L"取消", kFeedbackCancel,
		ButtonStyle::Ghost, 20.0f, -1, !feedbackSubmitting);

	// 弹窗期间通用的焦点环被 ModalDialogVisible() 关掉了，这里自己画一圈。
	if (focusTarget == kFeedbackSubmit || focusTarget == kFeedbackCancel) {
		const RECT& source = focusTarget == kFeedbackSubmit ? feedbackSubmitRect : feedbackCancelRect;
		if (!IsRectEmpty(&source)) {
			StrokeRound(g, RectF(static_cast<REAL>(source.left) - 3.0f, static_cast<REAL>(source.top) - 3.0f,
				static_cast<REAL>(source.right - source.left) + 6.0f,
				static_cast<REAL>(source.bottom - source.top) + 6.0f), 23.0f,
				fade(primary), 2.0f);
		}
	}
}

void MainWindow::OpenFeedbackDialog()
{
	feedbackDialogVisible = true;
	feedbackDialogAppear = 0.0f;
	feedbackSubmitting = false;
	feedbackSubmitFailed = false;
	feedbackStatus.clear();
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;

	EnsureFeedbackEdits();
	if (feedbackDescEdit) SetWindowTextW(feedbackDescEdit, L"");
	if (feedbackReproEdit) SetWindowTextW(feedbackReproEdit, L"");
	if (feedbackContactEdit) SetWindowTextW(feedbackContactEdit, L"");

	ApplyDialogOcclusion();
	SetForegroundWindow(_hWnd);
	SetFocus(_hWnd);
	PositionFeedbackEdits();
	if (feedbackDescEdit) SetFocus(feedbackDescEdit);
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::CloseFeedbackDialog()
{
	// 上传中途不给关：关了也看不到结果，而那一轮请求还在服务器那边跑。
	if (feedbackSubmitting) return;
	feedbackDialogVisible = false;
	feedbackStatus.clear();
	feedbackSubmitFailed = false;
	for (HWND edit : { feedbackDescEdit, feedbackReproEdit, feedbackContactEdit }) {
		if (edit) ShowWindow(edit, SW_HIDE);
	}
	if (GetFocus() == feedbackDescEdit || GetFocus() == feedbackReproEdit ||
		GetFocus() == feedbackContactEdit) {
		SetFocus(_hWnd);
	}
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	// 关掉之后这两块矩形要清空：它们只在 Paint 里赋值，留着会让
	// TargetRect(kFeedbackSubmit) 继续命中一个已经不存在的按钮。
	feedbackSubmitRect = {};
	feedbackCancelRect = {};
	ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

// 三个 EDIT 建一次就够，之后只挪位置。多行框要 ES_WANTRETURN，否则回车会被
// 当成"默认按钮"吞掉；滚动条只在内容超出时才有事可做。
void MainWindow::EnsureFeedbackEdits()
{
	auto ensure = [this](HWND& edit, int id, DWORD style) {
		if (edit) return;
		edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_TABSTOP | style,
			0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
			JTAppGetInstanceDirect(), nullptr);
		if (!edit) return;
		if (controlFont) SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	};
	ensure(feedbackDescEdit, kFeedbackDescEdit,
		ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | ES_NOHIDESEL | WS_VSCROLL);
	ensure(feedbackReproEdit, kFeedbackReproEdit,
		ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | ES_NOHIDESEL | WS_VSCROLL);
	ensure(feedbackContactEdit, kFeedbackContactEdit, ES_AUTOHSCROLL);

	if (feedbackDescEdit) SendMessageW(feedbackDescEdit, EM_SETLIMITTEXT, 1600, 0);
	if (feedbackReproEdit) SendMessageW(feedbackReproEdit, EM_SETLIMITTEXT, 3200, 0);
	if (feedbackContactEdit) SendMessageW(feedbackContactEdit, EM_SETLIMITTEXT, 120, 0);

	if (feedbackEditProc) return;
	for (HWND edit : { feedbackDescEdit, feedbackReproEdit, feedbackContactEdit }) {
		if (!edit) continue;
		feedbackEditProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(edit, GWLP_WNDPROC,
			reinterpret_cast<LONG_PTR>(FeedbackEditProc)));
	}
}

void MainWindow::PositionFeedbackEdits()
{
	if (!feedbackDialogVisible) return;
	RECT client{};
	GetClientRect(_hWnd, &client);
	const FeedbackGeometry geo = ComputeFeedbackGeometry(ToLogical(client.right),
		ToLogical(client.bottom));
	const bool revealed = feedbackDialogAppear > 0.35f;

	auto place = [&](HWND edit, const RectF& box) {
		if (!edit) return;
		// 圆角画在父窗口上，EDIT 是方的：四周各让 10 / 6 像素，贴边会削掉圆角。
		RECT target{};
		target.left = ToPhysical(static_cast<int>(box.X) + 10);
		target.top = ToPhysical(static_cast<int>(box.Y) + 6);
		target.right = ToPhysical(static_cast<int>(box.X + box.Width) - 10);
		target.bottom = ToPhysical(static_cast<int>(box.Y + box.Height) - 6);
		RECT current{};
		GetWindowRect(edit, &current);
		MapWindowPoints(HWND_DESKTOP, _hWnd, reinterpret_cast<POINT*>(&current), 2);
		if (!EqualRect(&current, &target)) {
			SetWindowPos(edit, HWND_TOP, target.left, target.top, target.right - target.left,
				target.bottom - target.top, SWP_NOACTIVATE);
		}
		// 卡片是淡入的，原生控件没法跟着淡：等底色铺开再露头，免得出现
		// "白框浮在空地上"的一帧。
		if (revealed) {
			if (!IsWindowVisible(edit)) ShowWindow(edit, SW_SHOW);
		}
		else if (IsWindowVisible(edit)) {
			ShowWindow(edit, SW_HIDE);
		}
	};
	place(feedbackDescEdit, geo.descBox);
	place(feedbackReproEdit, geo.reproBox);
	place(feedbackContactEdit, geo.contactBox);
}

void MainWindow::SubmitFeedback()
{
	if (feedbackSubmitting) return;

	const std::wstring description = NormalizeMultiline(ReadControlText(feedbackDescEdit), 1500);
	const std::wstring repro = NormalizeMultiline(ReadControlText(feedbackReproEdit), 3000);
	const std::wstring contact = NormalizeMultiline(ReadControlText(feedbackContactEdit), 120);
	if (description.empty()) {
		feedbackStatus = L"请先写一下遇到了什么问题。";
		feedbackSubmitFailed = true;
		if (feedbackDescEdit) SetFocus(feedbackDescEdit);
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (repro.empty()) {
		feedbackStatus = L"请补充复现步骤 —— 在哪一步出的问题，越具体越好。";
		feedbackSubmitFailed = true;
		if (feedbackReproEdit) SetFocus(feedbackReproEdit);
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}

	feedbackSubmitting = true;
	feedbackSubmitFailed = false;
	feedbackStatus = L"正在打包日志并上传，请稍候…";
	InvalidateRect(_hWnd, nullptr, FALSE);

	const std::wstring currentDir = JTAppGetCurrentDirDirect() ? JTAppGetCurrentDirDirect() : L"";
	const std::wstring logDir = currentDir + L"\\logs";
	SYSTEMTIME now{};
	GetLocalTime(&now);
	wchar_t logName[64] = {};
	swprintf_s(logName, L"DzjsTrainer-%04d-%02d-%02d.log", now.wYear, now.wMonth, now.wDay);

	auto job = std::make_shared<FeedbackJob>();
	job->window = _hWnd;

	WCHAR tempRoot[MAX_PATH] = {};
	if (!GetTempPathW(_countof(tempRoot), tempRoot)) tempRoot[0] = L'\0';
	wchar_t folder[80] = {};
	swprintf_s(folder, L"DzjsTrainer-feedback-%lu-%llu",
		static_cast<unsigned long>(GetCurrentProcessId()),
		static_cast<unsigned long long>(GetTickCount64()));
	job->tempDir = (tempRoot[0] ? std::wstring(tempRoot) : std::wstring()) + folder;
	job->bundlePath = job->tempDir + L"\\bundle.zip";

	// 日志目录里的全部日志、注入端日志、崩溃转储与报告都带上，总预算 7 MB。
	AddLogFolderEntries(job->entries, logDir, logName, job->tempDir);

	std::wstring fileList;
	for (const FeedbackBundleEntry& entry : job->entries) {
		WIN32_FILE_ATTRIBUTE_DATA info{};
		if (!GetFileAttributesExW(entry.source.c_str(), GetFileExInfoStandard, &info)) continue;
		const unsigned long long size = (static_cast<unsigned long long>(info.nFileSizeHigh) << 32) |
			info.nFileSizeLow;
		if (!fileList.empty()) fileList += L", ";
		fileList += entry.zipName + L" (" + std::to_wstring((size + 1023) / 1024) + L" KB)";
	}

	wchar_t stamp[64] = {};
	swprintf_s(stamp, L"%04d-%02d-%02d %02d:%02d:%02d", now.wYear, now.wMonth, now.wDay,
		now.wHour, now.wMinute, now.wSecond);

	job->systemText = BuildFeedbackSystemInfo();
	job->feedbackText = L"Dzjs Trainer 用户反馈\r\n提交时间：" + std::wstring(stamp) +
		L"\r\n\r\n【问题描述】\r\n" + description +
		L"\r\n\r\n【复现步骤】\r\n" + repro +
		(contact.empty() ? L"" : L"\r\n\r\n【联系方式】\r\n" + contact) + L"\r\n";

	auto jsonField = [](const wchar_t* name, const std::wstring& value, bool comma) {
		std::wstring out = L"  \"";
		out += name;
		out += L"\": \"";
		out += JsonEscape(value);
		out += L"\"";
		out += comma ? L",\r\n" : L"\r\n";
		return out;
	};
	job->metaJson =
		L"{\r\n" +
		jsonField(L"client", L"DzjsTrainer", true) +
		jsonField(L"version", DisplayVersion(ReadOwnFileVersion()), true) +
		jsonField(L"build", JTBuildDateWide(), true) +
		jsonField(L"environment", JTRunEnvDetail(), true) +
		jsonField(L"description", description, true) +
		jsonField(L"repro", repro, true) +
		jsonField(L"contact", contact, true) +
		jsonField(L"system", job->systemText, true) +
		jsonField(L"files", fileList, true) +
		jsonField(L"submitted_at", stamp, false) +
		L"}\r\n";

	g_feedbackJob = job;
	auto* holder = new std::shared_ptr<FeedbackJob>(job);
	HANDLE thread = CreateThread(nullptr, 0, FeedbackUploadThreadProc, holder, 0, nullptr);
	if (thread) {
		CloseHandle(thread);
	}
	else {
		delete holder;
		g_feedbackJob.reset();
		feedbackSubmitting = false;
		feedbackSubmitFailed = true;
		feedbackStatus = L"无法启动上传线程。";
		InvalidateRect(_hWnd, nullptr, FALSE);
	}
}

void MainWindow::OnFeedbackSubmitted()
{
	std::shared_ptr<FeedbackJob> job = g_feedbackJob;
	g_feedbackJob.reset();
	if (!job) return;
	bool ok = false;
	std::wstring message;
	{
		std::lock_guard<std::mutex> guard(job->mutex);
		ok = job->ok;
		message = job->message;
	}
	feedbackSubmitting = false;
	feedbackSubmitFailed = !ok;
	feedbackStatus = message;
	if (ok) {
		CloseFeedbackDialog();
		ShowFastTip(L"问题已上报，谢谢");
		return;
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

int MainWindow::HitFeedbackDialogAt(POINT point) const
{
	if (!feedbackDialogVisible) return -1;
	if (Hit(feedbackSubmitRect, point)) return kFeedbackSubmit;
	if (Hit(feedbackCancelRect, point)) return kFeedbackCancel;
	return -1;
}

bool MainWindow::HandleFeedbackDialogClick(POINT point)
{
	if (!feedbackDialogVisible) return false;
	const int target = HitFeedbackDialogAt(point);
	if (target == kFeedbackSubmit) SubmitFeedback();
	else if (target == kFeedbackCancel) CloseFeedbackDialog();
	// 点在卡片外面什么也不做：这里装着用户刚敲进去的几百字，
	// 误点一下就把内容丢掉，比"关不掉"更难受。
	return true;
}

// 反馈弹窗的焦点环：0/1/2 是三个输入框，3 是提交、4 是取消。输入框有原生焦点
// 和光标，按钮的焦点环画在主窗口上，所以这里要来回换 SetFocus 的目标 ——
// 两边各管一段，但必须是同一个环，否则从按钮回不到输入框，键盘用户就卡在环里。
void MainWindow::CycleFeedbackFocus(int from, int step)
{
	HWND fields[3] = { feedbackDescEdit, feedbackReproEdit, feedbackContactEdit };
	int next = ((from + step) % 5 + 5) % 5;
	// 输入框没建出来时跳过那一站，不要停在空处。
	for (int guard = 0; guard < 5 && next < 3 && !fields[next]; ++guard) {
		next = ((next + step) % 5 + 5) % 5;
	}
	if (next < 3 && fields[next]) {
		focusTarget = -1;
		SetFocus(fields[next]);
		// 输入框那圈高亮是按 GetFocus() 现算的，焦点一换就得重画。
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	focusTarget = next == 3 ? kFeedbackSubmit : kFeedbackCancel;
	SetFocus(_hWnd);
	InvalidateRect(_hWnd, nullptr, FALSE);
}

LRESULT CALLBACK MainWindow::FeedbackEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	MainWindow* self = currentMainWindow;
	if (self && message == WM_KEYDOWN) {
		if (wParam == VK_ESCAPE) {
			self->CloseFeedbackDialog();
			return 0;
		}
		if (wParam == VK_RETURN && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
			self->SubmitFeedback();
			return 0;
		}
		if (wParam == VK_TAB) {
			// 多行 EDIT 默认把 Tab 当制表符，这里改成在三个框和两颗按钮之间转圈。
			HWND order[3] = { self->feedbackDescEdit, self->feedbackReproEdit, self->feedbackContactEdit };
			int current = 0;
			for (int i = 0; i < 3; ++i) if (order[i] == hwnd) current = i;
			self->CycleFeedbackFocus(current, (GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1);
			return 0;
		}
	}
	if (self && self->feedbackEditProc)
		return CallWindowProcW(self->feedbackEditProc, hwnd, message, wParam, lParam);
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

// 系统信息采一份纯文本快照。写进包里是给人看的 —— 用户在反馈里说"注入失败"，
// 这里能立刻看出是 Win11 还是 Win7、是不是 32 位进程、驱动到底加载没有。
std::wstring MainWindow::BuildFeedbackSystemInfo()
{
	std::wstring text;
	auto add = [&text](const wchar_t* label, const std::wstring& value) {
		if (value.empty()) return;
		text += label;
		text += L"\t";
		text += value;
		text += L"\r\n";
	};

	add(L"程序版本", DisplayVersion(ReadOwnFileVersion()));
	add(L"构建时间", JTBuildDateWide());
	add(L"运行环境", JTRunEnvDetail());

	wchar_t buffer[160] = {};
	const UINT dpi = QueryWindowDpi(_hWnd);
	swprintf_s(buffer, L"%u (%u%%)", dpi, dpi * 100 / 96);
	add(L"窗口 DPI", buffer);
	swprintf_s(buffer, L"%d x %d", GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
	add(L"屏幕分辨率", buffer);
	add(L"CPU", QueryCpuName());

	MEMORYSTATUSEX memory{};
	memory.dwLength = sizeof(memory);
	if (GlobalMemoryStatusEx(&memory)) {
		swprintf_s(buffer, L"%.1f GB", memory.ullTotalPhys / (1024.0 * 1024.0 * 1024.0));
		add(L"物理内存", buffer);
	}

	// 驱动状态用 CurrentDriverStatus()：XDriverLoaded() 只看本进程有没有设备句柄，
	// 驱动被别的实例加载时会误报"没装"。
	const DriverStatusInfo& driver = CurrentDriverStatus();
	std::wstring driverText;
	if (driver.handleOpen) {
		driverText = driver.serviceName.empty() ? L"已加载" : (L"已加载 · " + driver.serviceName);
	}
	else if (driver.serviceRunning) {
		driverText = driver.serviceName.empty() ? L"服务在运行，本进程未连接"
			: (L"服务 " + driver.serviceName + L" 在运行，本进程未连接");
	}
	else if (driver.serviceExists) {
		driverText = driver.serviceName.empty() ? L"服务已安装，未运行"
			: (L"服务 " + driver.serviceName + L" 已安装，未运行");
	}
	else {
		driverText = L"未安装";
	}
	add(L"主驱动", driverText);
	add(L"自我保护", advSelfProtect ? L"已开启" : L"已关闭");

	int blocked = 0;
	if (setProhibitKillProcess) ++blocked;
	if (setProhibitCloseWindow) ++blocked;
	if (setBandAllRunOp) ++blocked;
	if (setBlockWindowOps) ++blocked;
	if (setBlockDriverAccess) ++blocked;
	swprintf_s(buffer, L"%d / 5 项", blocked);
	add(L"拦截策略", buffer);

	std::wstring hostText;
	if (studentRunning) {
		swprintf_s(buffer, L"StudentMain.exe · PID %lu", static_cast<unsigned long>(studentPid));
		hostText = buffer;
	}
	else if (eduHostCount > 0) {
		hostText = L"其他教室 " + std::to_wstring(eduHostCount) + L" 个";
	}
	else if (!eduHostSummary.empty()) {
		hostText = L"待接管（进程在运行）";
	}
	else if (!eduInstalledSummary.empty()) {
		hostText = L"未运行（已安装 " + eduInstalledSummary + L"）";
	}
	else {
		hostText = L"未运行";
	}
	add(L"教室接管", hostText);

	add(L"日志目录", std::wstring(JTAppGetCurrentDirDirect() ? JTAppGetCurrentDirDirect() : L"")
		+ L"\\logs");
	return text;
}

// 进程选择器：和更新弹窗同一套模态骨架（scrim / 28 圆角 / 24 内边距），
// 内容区换成「搜索框 + 进程表 + 页脚动作区」。
void MainWindow::PaintProcessPicker(Graphics& g, int width, int height)
{
	if (!ProcessPickerVisible()) return;
	const bool d = darkMode;
	const float appear = (std::max)(0.0f, (std::min)(1.0f, processPicker.appear));
	auto fade = [appear](const Color& color) {
		return Color(static_cast<BYTE>(color.GetA() * appear), color.GetR(), color.GetG(), color.GetB());
	};
	const bool unloadMode = processPicker.mode == ProcessPickerMode::Unload;

	const Color onSurface = C(d, 26, 30, 28, 232, 238, 235);
	const Color onSurfaceVariant = C(d, 96, 104, 100, 168, 179, 174);
	const Color outline = C(d, 130, 139, 134, 138, 149, 144);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color container = C(d, 243, 247, 245, 38, 45, 42);
	const Color hairline = C(d, 226, 234, 229, 44, 52, 48);
	const Color fieldFill = C(d, 255, 255, 255, 26, 33, 30);

	{
		SolidBrush veil(Color(static_cast<BYTE>((d ? 115.0f : 82.0f) * appear), 0, 0, 0));
		g.FillRectangle(&veil, 0, 0, width, height);
	}

	const PickerGeometry geom = ComputePickerGeometry(width, height);
	auto toRect = [](const RectF& rect) {
		RECT result{};
		result.left = static_cast<LONG>(rect.X);
		result.top = static_cast<LONG>(rect.Y);
		result.right = static_cast<LONG>(rect.X + rect.Width);
		result.bottom = static_cast<LONG>(rect.Y + rect.Height);
		return result;
	};
	processPickerCardRect = toRect(geom.card);
	processPickerSearchRect = toRect(geom.search);
	processPickerRefreshRect = toRect(geom.refresh);
	processPickerSelectAllRect = toRect(geom.selectAll);
	processPickerListRect = toRect(geom.list);
	processPicker.rowCount = geom.rows;
	processPickerRowRects.fill(RECT{});

	SoftShadow(g, geom.card, 28.0f, d, 1.6f * appear);
	FillRound(g, geom.card, 28.0f, fade(container));

	// 头部：图标 + 标题 + 一句说明。
	DrawIcon(g, 5, geom.card.X + 24.0f, geom.card.Y + 24.0f, fade(primary), 24);
	Text(g, unloadMode ? L"\u5378\u8f7d\u81ea\u5b9a\u4e49\u6ce8\u5165" : L"\u9009\u62e9\u8981\u6ce8\u5165\u7684\u8fdb\u7a0b",
		geom.card.X + 58.0f, geom.card.Y + 22.0f, geom.card.Width - 82.0f, 26.0f, 20,
		FontStyleBold, fade(onSurface));
	Text(g, unloadMode
			? L"\u53ef\u591a\u9009\uff1a\u70b9\u884c\u52fe\u9009\uff0cShift \u8fde\u9009\uff0cCtrl+A \u5168\u9009\uff1b\u9009\u597d\u540e\u70b9\u300c\u5378\u8f7d\u300d\u4e00\u6b21\u5904\u7406\u3002"
			: L"\u53ef\u591a\u9009\uff1a\u70b9\u884c\u52fe\u9009\uff0cShift \u8fde\u9009\uff0cCtrl+A \u5168\u9009\uff1b\u9009\u597d\u540e\u70b9\u300c\u6ce8\u5165\u300d\u4e00\u6b21\u5904\u7406\u300232 / 64 \u4f4d\u81ea\u52a8\u8bc6\u522b\u3002",
		geom.card.X + 24.0f, geom.card.Y + 52.0f, geom.card.Width - 48.0f, 18.0f, 12,
		FontStyleRegular, fade(onSurfaceVariant));

	// 搜索框：这里只画圆角底和描边，文字、光标、输入法组合串都交给叠在上面的原生 EDIT。
	// 子窗口的位置由 WM_SIZE 和打开时排定，不在绘制里挪窗口。
	FillRound(g, geom.search, 10.0f, fade(fieldFill));
	StrokeRound(g, geom.search, 10.0f, fade(primary));
	bool allChecked = true;
	bool anySelectable = false;
	for (int index : processPicker.visible) {
		if (processPicker.entries[static_cast<size_t>(index)].self) continue;
		anySelectable = true;
		if (!processPicker.checked[static_cast<size_t>(index)]) { allChecked = false; break; }
	}
	PaintButton(g, geom.selectAll, (!anySelectable || allChecked) ? L"\u5168\u9009" : L"\u5168\u4e0d\u9009",
		kProcessPickerSelectAll, ButtonStyle::Tonal, 10.0f, -1, anySelectable);
	PaintButton(g, geom.refresh, L"\u5237\u65b0", kProcessPickerRefresh, ButtonStyle::Tonal, 10.0f);

	// 进程表
	FillRound(g, geom.list, 12.0f, fade(C(d, 248, 251, 249, 31, 37, 35)));
	StrokeRound(g, geom.list, 12.0f, fade(hairline));
	const int total = static_cast<int>(processPicker.visible.size());
	{
		Region clip(Rect(static_cast<INT>(geom.list.X), static_cast<INT>(geom.list.Y),
			static_cast<INT>(geom.list.Width), static_cast<INT>(geom.list.Height)));
		g.SetClip(&clip, CombineModeIntersect);
		for (int row = 0; row < geom.rows; ++row) {
			const int index = processPicker.scroll + row;
			if (index >= total) break;
			const size_t entryIndex = static_cast<size_t>(processPicker.visible[static_cast<size_t>(index)]);
			const ProcessPickerEntry& item = processPicker.entries[entryIndex];
			const RectF rowRect(geom.list.X + 6.0f, geom.list.Y + 6.0f + row * geom.rowHeight,
				geom.list.Width - 12.0f, geom.rowHeight - 2.0f);
			processPickerRowRects[static_cast<size_t>(row)] = toRect(rowRect);
			const bool checked = processPicker.checked[entryIndex] != 0;
			const bool focusedRow = index == processPicker.cursor && !item.self;
			const bool hovered = row == processPicker.hoverRow && !item.self;
			if (checked)
				FillRound(g, rowRect, 10.0f, fade(C(d, 208, 238, 229, 40, 71, 63)));
			else if (hovered)
				FillRound(g, rowRect, 10.0f, fade(C(d, 243, 247, 245, 36, 43, 40)));
			// 键盘焦点行单独描一圈：勾选是"选了什么"，焦点是"光标在哪"，两件事要分得开。
			if (focusedRow)
				StrokeRound(g, rowRect, 10.0f, fade(C(d, 0, 107, 95, 130, 213, 199)), 1.4f);

			WCHAR pidText[16] = {};
			swprintf_s(pidText, L"%lu", item.pid);
			Text(g, pidText, rowRect.X + 10.0f, rowRect.Y + 9.0f, 54.0f, 18.0f, 10,
				FontStyleRegular, fade(item.self ? outline : onSurfaceVariant), StringAlignmentFar);
			// 进程图标：拿不到映像路径（受保护进程）时退回终端字形，保持列宽一致。
			const float iconX = rowRect.X + 70.0f;
			const float iconY = rowRect.Y + 9.0f;
			// 图标底板。有些 exe（以及 shell 给无图标进程的通用窗口图标）自带一层
			// 接近白色的方形底板，直接贴到选中行的薄荷底色上就露出一块白方块，
			// 看着像渲染坏了。统一垫一层浅色圆角底板，让这类图标和行背景之间
			// 始终隔着一层"设计过的"表面；透明图标垫上去也只是一个很淡的方片。
			FillRound(g, RectF(iconX - 3.0f, iconY - 3.0f, 22.0f, 22.0f), 7.0f,
				fade(C(d, 246, 250, 248, 48, 56, 52)));
			if (Bitmap* icon = ProcessIconFor(item.path)) {
				g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
				g.DrawImage(icon, RectF(iconX, iconY, 16.0f, 16.0f));
				g.SetInterpolationMode(InterpolationModeDefault);
			}
			else {
				DrawIcon(g, 5, iconX, iconY, fade(item.self ? outline : onSurfaceVariant), 16.0f);
			}
			TextSingleLine(g, item.name.c_str(), rowRect.X + 94.0f, rowRect.Y + 8.0f, 156.0f, 20.0f,
				11, FontStyleBold, fade(item.self ? outline : onSurface));
			const float pathW = rowRect.Width - 258.0f - 170.0f;
			if (pathW > 24.0f && !item.path.empty())
				TextSingleLine(g, item.path.c_str(), rowRect.X + 258.0f, rowRect.Y + 10.0f, pathW, 18.0f,
					10, FontStyleRegular, fade(outline));
			const wchar_t* bitness = !item.bitnessKnown ? L"\u2014"
				: (item.is64 ? L"64 \u4f4d" : L"32 \u4f4d");
			Text(g, bitness, rowRect.GetRight() - 166.0f, rowRect.Y + 9.0f, 44.0f, 18.0f, 10,
				FontStyleRegular, fade(onSurfaceVariant), StringAlignmentFar);
			// 右侧标签：已注入 > 系统关键（提示，不拦） > 训练器自身（唯一不可选）。
			if (item.injected || item.critical || item.self) {
				const RectF tag(rowRect.GetRight() - 110.0f, rowRect.Y + 7.0f, 72.0f, 20.0f);
				LPCWSTR label = L"\u5df2\u6ce8\u5165";
				Color tagFill = C(d, 183, 232, 222, 42, 79, 72);
				Color tagText = C(d, 0, 81, 72, 156, 240, 225);
				if (!item.injected && item.critical) {
					label = L"\u7cfb\u7edf";
					tagFill = C(d, 252, 238, 214, 66, 52, 34);
					tagText = C(d, 150, 98, 12, 240, 198, 132);
				}
				else if (!item.injected && item.self) {
					label = L"\u81ea\u8eab";
					tagFill = C(d, 238, 232, 230, 56, 44, 42);
					tagText = C(d, 140, 74, 66, 226, 170, 160);
				}
				FillRound(g, tag, 10.0f, fade(tagFill));
				Text(g, label, tag.X, tag.Y + 3.0f, tag.Width, 16.0f, 10, FontStyleBold,
					fade(tagText), StringAlignmentCenter);
			}
			// 勾选圆点。训练器自身不给画，免得看着像能选。
			if (!item.self) {
				const float checkX = rowRect.GetRight() - 30.0f;
				const float checkY = rowRect.Y + 8.0f;
				if (checked) {
					SolidBrush filled(fade(primary));
					g.FillEllipse(&filled, checkX, checkY, 18.0f, 18.0f);
					Pen tick(Color(static_cast<BYTE>(255.0f * appear), 255, 255, 255), 2.0f);
					tick.SetStartCap(LineCapRound);
					tick.SetEndCap(LineCapRound);
					g.DrawLine(&tick, checkX + 5.0f, checkY + 9.5f, checkX + 8.0f, checkY + 12.5f);
					g.DrawLine(&tick, checkX + 8.0f, checkY + 12.5f, checkX + 13.5f, checkY + 5.5f);
				}
				else {
					Pen ring(fade(C(d, 178, 186, 181, 96, 106, 101)), 1.4f);
					g.DrawEllipse(&ring, checkX + 0.5f, checkY + 0.5f, 17.0f, 17.0f);
				}
			}
		}
		if (total == 0) {
			const wchar_t* empty = processPicker.filter.empty()
				? L"\u6ca1\u6709\u53ef\u9009\u7684\u8fdb\u7a0b" : L"\u6ca1\u6709\u5339\u914d\u7684\u8fdb\u7a0b";
			Text(g, empty, geom.list.X, geom.list.Y + geom.list.Height / 2.0f - 12.0f, geom.list.Width,
				24.0f, 12, FontStyleRegular, fade(outline), StringAlignmentCenter);
		}
		g.ResetClip();
	}

	// 页脚：左边状态行，右边动作区（主操作最右）。
	const float buttonH = 40.0f;
	const float buttonY = geom.card.Y + geom.card.Height - 24.0f - buttonH;
	TextSingleLine(g, processPicker.status.c_str(), geom.card.X + 24.0f, buttonY + 12.0f,
		geom.card.Width - 48.0f - 330.0f, 18.0f, 10, FontStyleRegular, fade(onSurfaceVariant));

	processPickerPrimaryRect = {};
	processPickerSecondaryRect = {};
	int checkedCount = 0;
	for (size_t i = 0; i < processPicker.checked.size(); ++i) {
		if (processPicker.checked[i] && i < processPicker.entries.size()
			&& !processPicker.entries[i].self) ++checkedCount;
	}
	const bool cursorUsable = processPicker.cursor >= 0
		&& processPicker.cursor < static_cast<int>(processPicker.visible.size())
		&& !processPicker.entries[static_cast<size_t>(
			processPicker.visible[static_cast<size_t>(processPicker.cursor)])].self;
	const bool canCommit = checkedCount > 0 || cursorUsable;
	// 勾了多个就把数量写进按钮里：「注入 188 个」比一个笼统的「注入」更能让人停一下。
	const float primaryW = checkedCount > 1 ? 112.0f : 96.0f;
	WCHAR primaryLabel[48] = {};
	if (checkedCount > 1)
		swprintf_s(primaryLabel, unloadMode ? L"\u5378\u8f7d %d \u4e2a" : L"\u6ce8\u5165 %d \u4e2a", checkedCount);
	else
		wcscpy_s(primaryLabel, unloadMode ? L"\u5378\u8f7d" : L"\u6ce8\u5165");
	const float primaryRight = geom.card.X + geom.card.Width - 24.0f;
	const RectF primaryRect(primaryRight - primaryW, buttonY, primaryW, buttonH);
	PaintButton(g, primaryRect, primaryLabel, kProcessPickerPrimary,
		unloadMode ? ButtonStyle::Danger : ButtonStyle::Primary, 20.0f, -1, canCommit);
	processPickerPrimaryRect = toRect(primaryRect);

	const RectF secondaryRect(primaryRect.X - 8.0f - 76.0f, buttonY, 76.0f, buttonH);
	{
		const float press = pressTarget == kProcessPickerSecondary ? 1.0f : 0.0f;
		const float overlay = press > 0.0f ? 0.12f : 0.08f * hoverProgress[kProcessPickerSecondary];
		if (overlay > 0.003f)
			FillRound(g, secondaryRect, 20.0f, Color(static_cast<BYTE>(255.0f * overlay * appear),
				primary.GetR(), primary.GetG(), primary.GetB()));
		Text(g, L"\u53d6\u6d88", secondaryRect.X, secondaryRect.Y + (buttonH - 20.0f) / 2.0f,
			secondaryRect.Width, 20.0f, 12, FontStyleBold, fade(primary), StringAlignmentCenter);
	}
	processPickerSecondaryRect = toRect(secondaryRect);

	// 已选数量贴在动作区左边，随勾选实时变。
	if (checkedCount > 0) {
		WCHAR countText[48] = {};
		swprintf_s(countText, L"\u5df2\u9009 %d \u4e2a", checkedCount);
		Text(g, countText, secondaryRect.X - 104.0f, buttonY + 12.0f, 96.0f, 18.0f, 10,
			FontStyleBold, fade(primary), StringAlignmentFar);
	}

	if (focusTarget == kProcessPickerPrimary || focusTarget == kProcessPickerSecondary
		|| focusTarget == kProcessPickerRefresh || focusTarget == kProcessPickerSelectAll) {
		const RECT& source = focusTarget == kProcessPickerPrimary ? processPickerPrimaryRect
			: (focusTarget == kProcessPickerSecondary ? processPickerSecondaryRect
				: (focusTarget == kProcessPickerRefresh ? processPickerRefreshRect : processPickerSelectAllRect));
		if (!IsRectEmpty(&source)) {
			StrokeRound(g, RectF(static_cast<REAL>(source.left) - 3.0f,
				static_cast<REAL>(source.top) - 3.0f,
				static_cast<REAL>(source.right - source.left) + 6.0f,
				static_cast<REAL>(source.bottom - source.top) + 6.0f), 23.0f, fade(primary), 2.0f);
		}
	}
}

int MainWindow::HitTargetAt(POINT point)
{
	int target = -1;
	for (int i = 0; i < kNavCount; ++i) if (Hit(navRects[i], point)) target = i;
	if (page == Page::Overview) for (int i = 0; i < 5; ++i) if (Hit(actionRects[i], point)) target = kOverviewActionFirst + i;
	if (Hit(superTopMostRect, point)) target = 80;
	if (page == Page::Protection || page == Page::Replacement) {
		for (int i = 0; i < kProtectionToggleCount; ++i) if (Hit(toggleRects[i], point)) target = 20 + i;
		if (Hit(temporaryVideoEnableRect, point)) target = 74;
		if (Hit(temporaryVideoImageModeRect, point)) target = 75;
		if (Hit(temporaryVideoFileModeRect, point)) target = 76;
		if (Hit(temporaryVideoImagePickerRect, point)) target = 77;
		if (Hit(temporaryVideoFilePickerRect, point)) target = 78;
		if (Hit(temporaryVideoLoopRect, point)) target = 79;
		if (Hit(restoreTeacherViewRect, point)) target = 81;
	}
	if (page == Page::Logs && Hit(exportLogRect, point)) target = 40;
	if (page == Page::Injection) {
		for (int i = 0; i < 3; ++i) if (Hit(customInjectRects[i], point)) target = 110 + i;
		if (Hit(eduCompatToggleRect, point)) target = 113;
	}
	if (Hit(themeRect, point)) target = 41;
	if ((page == Page::Protection || page == Page::Replacement) && Hit(advancedSettingsRect, point)) target = 42;
	if (page == Page::Protection && Hit(driverLoadRect, point)) target = 43;
	if (page == Page::Protection && Hit(driverUnloadRect, point)) target = 44;
	if (page == Page::Advanced) {
		for (int i = 0; i < 12; ++i) if (Hit(advancedToggleRects[i], point)) target = 50 + i;
		for (int i = 0; i < 3; ++i) if (Hit(advancedKillRects[i], point)) target = 64 + i;
		for (int i = 0; i < 2; ++i) if (Hit(advancedInjectRects[i], point)) target = 67 + i;
		if (Hit(advancedTabRects[0], point)) target = 70;
		if (Hit(advancedTabRects[1], point)) target = 71;
		if (Hit(advancedSaveRect, point)) target = 69;
	}
	if (page == Page::Network && Hit(networkProjectRect, point)) target = 72;
	if (page == Page::About) {
		if (Hit(aboutUpdateRect, point)) target = 74;
		if (Hit(aboutFeedbackRect, point)) target = kAboutFeedback;
		if (Hit(aboutGroupRect, point)) target = kAboutGroup;
		for (int i = 0; i < kAboutCreditCount; ++i) {
			if (Hit(aboutCreditRects[i], point)) target = kAboutCreditFirst + i;
		}
		if (Hit(aboutExitRect, point)) target = 73;
	}
	if (page == Page::Community) {
		const int communityTarget = HitCommunityPageAt(point);
		if (communityTarget >= 0) target = communityTarget;
	}
	if (page == Page::Repair) {
		const int repairTarget = HitRepairPageAt(point);
		if (repairTarget >= 0) target = repairTarget;
	}
	if (page == Page::DriverMgr) {
		const int driverTarget = HitDriversPageAt(point);
		if (driverTarget >= 0) target = driverTarget;
	}
	if (page == Page::Sponsors) {
		if (Hit(sponsorSupportRect, point)) target = kSponsorSupport;
		if (Hit(sponsorRefreshRect, point)) target = kSponsorRefresh;
	}
	if (page == Page::Chat) {
		const int chatTarget = HitChatPageAt(point);
		if (chatTarget >= 0) target = chatTarget;
	}
	if (page == Page::Market) {
		const int marketTarget = HitMarketPageAt(point);
		if (marketTarget >= 0) target = marketTarget;
	}
	if (page == Page::Notice) {
		const int noticeTarget = HitNoticePageAt(point);
		if (noticeTarget >= 0) target = noticeTarget;
	}
	if ((page == Page::Protection || page == Page::Replacement) && Hit(temporaryVideoPreviewRect, point)) target = 85;
	return target;
}

bool MainWindow::TargetRect(int target, RECT* rect) const
{
	RECT found{};
	switch (target) {
	case 80: found = superTopMostRect; break;
	// 更新弹窗的两个按钮。Tab/Enter 走的是同一套命中判断，加进来就自动可用。
	case kUpdateDialogPrimary: found = updateDialogPrimaryRect; break;
	case kUpdateDialogSecondary: found = updateDialogSecondaryRect; break;
	case kProcessPickerPrimary: found = processPickerPrimaryRect; break;
	case kProcessPickerSecondary: found = processPickerSecondaryRect; break;
	case kProcessPickerRefresh: found = processPickerRefreshRect; break;
	case kProcessPickerSelectAll: found = processPickerSelectAllRect; break;
	// 面板上的按钮：Tab 转过去之后 ActivateFocus() 也是靠这里取矩形再仿一次点击，
	// 漏一个就等于那颗按钮只能鼠标点。
	case kProtectDialogClose: found = protectDialogCloseRect; break;
	case kAgreementPrimary: found = agreementPrimaryRect; break;
	case kAgreementSecondary: found = agreementSecondaryRect; break;
	case kAppPromptPrimary: found = appPrompt.primaryRect; break;
	case kAppPromptSecondary: found = appPrompt.secondaryRect; break;
	case kNoticePopupPrimary: found = noticePopupPrimaryRect; break;
	case kNoticePopupSecondary: found = noticePopupSecondaryRect; break;
	case kFeedbackCancel: found = feedbackCancelRect; break;
	case kFeedbackSubmit: found = feedbackSubmitRect; break;
	case 0: case 1: case 2: case 3: case 4:
	case 5: case 6: case 7: case 8: case 9: case 10:
	case 11: case 12: case 13: case 14:
		found = navRects[target];
		break;
	case kOverviewActionFirst: case 141: case 142: case 143: case 144:
		found = actionRects[target - kOverviewActionFirst];
		break;
	case 20: case 21: case 22: case 23: case 24: case 25: case 26:
		found = toggleRects[target - 20];
		break;
	case 40: found = exportLogRect; break;
	case 41: found = themeRect; break;
	case 42: found = advancedSettingsRect; break;
	case 43: found = driverLoadRect; break;
	case 44: found = driverUnloadRect; break;
	case 50: case 51: case 52: case 53: case 54: case 55: case 56:
	case 57: case 58: case 59: case 60: case 61:
		found = advancedToggleRects[target - 50];
		break;
	case 64: case 65: case 66: found = advancedKillRects[target - 64]; break;
	case 67: case 68: found = advancedInjectRects[target - 67]; break;
	case 110: case 111: case 112: found = customInjectRects[target - 110]; break;
	case 113: found = eduCompatToggleRect; break;
	case 69: found = advancedSaveRect; break;
	case 70: case 71: found = advancedTabRects[target - 70]; break;
	case 72: found = networkProjectRect; break;
	case 73: found = aboutExitRect; break;
	case 74: found = aboutUpdateRect; break;
	case kAboutFeedback: found = aboutFeedbackRect; break;
	case kAboutGroup: found = aboutGroupRect; break;
	case kAboutCreditFirst: case 136: case 137: case 138: case 139:
		found = aboutCreditRects[target - kAboutCreditFirst];
		break;
	case kSponsorRefresh: found = sponsorRefreshRect; break;
	case kSponsorSupport: found = sponsorSupportRect; break;
	case kChatLogin: found = chatLoginRect; break;
	case kChatRegister: found = chatRegisterRect; break;
	case kChatSend: found = chatSendRect; break;
	case kChatLogout: found = chatLogoutRect; break;
	case kChatBackPublic: found = chatBackPublicRect; break;
	case kChatPickFile: found = chatPickFileRect; break;
	case kChatPickImage: found = chatPickImageRect; break;
	case kChatFileFirst: case kChatFileFirst + 1: case kChatFileFirst + 2:
	case kChatFileFirst + 3: case kChatFileFirst + 4: case kChatFileFirst + 5:
	case kChatFileFirst + 6: case kChatFileFirst + 7: case kChatFileFirst + 8:
	case kChatFileFirst + 9: case kChatFileFirst + 10: case kChatFileFirst + 11:
	case kChatFileFirst + 12: case kChatFileFirst + 13: case kChatFileFirst + 14:
	case kChatFileFirst + 15: case kChatFileFirst + 16: case kChatFileFirst + 17:
	case kChatFileFirst + 18: case kChatFileFirst + 19: case kChatFileFirst + 20:
	case kChatFileFirst + 21: case kChatFileFirst + 22: case kChatFileFirst + 23: {
		const int index = target - kChatFileFirst;
		if (index >= 0 && index < static_cast<int>(chatFileLinks.size())) {
			found = chatFileLinks[static_cast<size_t>(index)].rect;
		}
		break;
	}
	case kChatOnlineRowFirst: case kChatOnlineRowFirst + 1: case kChatOnlineRowFirst + 2:
	case kChatOnlineRowFirst + 3: case kChatOnlineRowFirst + 4: case kChatOnlineRowFirst + 5:
	case kChatOnlineRowFirst + 6: case kChatOnlineRowFirst + 7: case kChatOnlineRowFirst + 8:
	case kChatOnlineRowFirst + 9: case kChatOnlineRowFirst + 10: case kChatOnlineRowFirst + 11:
	case kChatOnlineRowFirst + 12: case kChatOnlineRowFirst + 13: case kChatOnlineRowFirst + 14:
	case kChatOnlineRowFirst + 15:
		found = chatOnlineRowRects[target - kChatOnlineRowFirst];
		break;
	case kMarketRefresh: found = marketRefreshRect; break;
	case kMarketUpload: found = marketUploadButtonRect; break;
	case kMarketAuthAllow: found = marketAuthAllowRect; break;
	case kMarketAuthDeny: found = marketAuthDenyRect; break;
	case kMarketUpPick: found = marketUpPickRect; break;
	case kMarketUpSubmit: found = marketUpSubmitRect; break;
	case kMarketUpCancel: found = marketUpCancelRect; break;
	case kMarketReviewSubmit: found = marketReviewSubmitRect; break;
	case kMarketReviewCancel: found = marketReviewCancelRect; break;
	case kMarketStarFirst: case kMarketStarFirst + 1: case kMarketStarFirst + 2:
	case kMarketStarFirst + 3: case kMarketStarFirst + 4:
		found = marketReviewStarRects[target - kMarketStarFirst];
		break;
	case kMarketReviewFirst: case kMarketReviewFirst + 1: case kMarketReviewFirst + 2:
	case kMarketReviewFirst + 3: case kMarketReviewFirst + 4: case kMarketReviewFirst + 5:
	case kMarketReviewFirst + 6: case kMarketReviewFirst + 7:
		found = marketReviewRects[target - kMarketReviewFirst];
		break;
	case kMarketPrimaryFirst: case kMarketPrimaryFirst + 1: case kMarketPrimaryFirst + 2:
	case kMarketPrimaryFirst + 3: case kMarketPrimaryFirst + 4: case kMarketPrimaryFirst + 5:
	case kMarketPrimaryFirst + 6: case kMarketPrimaryFirst + 7:
		found = marketPrimaryRects[target - kMarketPrimaryFirst];
		break;
	case kMarketDeleteFirst: case kMarketDeleteFirst + 1: case kMarketDeleteFirst + 2:
	case kMarketDeleteFirst + 3: case kMarketDeleteFirst + 4: case kMarketDeleteFirst + 5:
	case kMarketDeleteFirst + 6: case kMarketDeleteFirst + 7:
		found = marketDeleteRects[target - kMarketDeleteFirst];
		break;
	case kNoticeRefresh: found = noticeRefreshRect; break;
	case kCommunityJoin: found = communityJoinRect; break;
	case kCommunitySite: found = communitySiteRect; break;
	case kCommunityRetry: found = communityRetryRect; break;
	case kRepairAll: found = repairAllRect; break;
	case 160: case 161: case 162: case 163: case 164: case 165: case 166:
	case 167: case 168: case 169: case 170:
		found = repairRowRects[target - kRepairRowFirst];
		break;
	case 180: case 181: case 182: case 183: case 184: case 185:
	case 186: case 187: case 188: case 189: case 190: case 191:
		found = repairToolRects[target - kRepairToolFirst];
		break;
	case kDriverRefresh: found = dmRefreshRect; break;
	case kDriverTitleRefresh: found = dmTitleRefreshRect; break;
	case kDriverOwnUnload: found = dmOwnUnloadRect; break;
	case kDriverRowFirst: case kDriverRowFirst + 1: case kDriverRowFirst + 2:
	case kDriverRowFirst + 3: case kDriverRowFirst + 4: case kDriverRowFirst + 5:
	case kDriverRowFirst + 6: case kDriverRowFirst + 7: case kDriverRowFirst + 8:
	case kDriverRowFirst + 9:
		found = dmRowRects[target - kDriverRowFirst];
		break;
	case kDriverForceFirst: case kDriverForceFirst + 1: case kDriverForceFirst + 2:
	case kDriverForceFirst + 3: case kDriverForceFirst + 4: case kDriverForceFirst + 5:
	case kDriverForceFirst + 6: case kDriverForceFirst + 7: case kDriverForceFirst + 8:
	case kDriverForceFirst + 9:
		found = dmForceRects[target - kDriverForceFirst];
		break;
	case 75: found = temporaryVideoEnableRect; break;
	case 76: found = temporaryVideoImageModeRect; break;
	case 77: found = temporaryVideoFileModeRect; break;
	case 78: found = temporaryVideoImagePickerRect; break;
	case 79: found = temporaryVideoFilePickerRect; break;
	case 81: found = restoreTeacherViewRect; break;
	case 85: found = temporaryVideoPreviewRect; break;
	default: return false;
	}
	if (IsRectEmpty(&found)) return false;
	if (rect) *rect = found;
	return true;
}

std::vector<int> MainWindow::FocusableTargets() const
{
	std::vector<int> list;
	// 弹窗是模态的：Tab 只在它自己的按钮之间转。
	if (AgreementDialogVisible()) {
		if (!IsRectEmpty(&agreementPrimaryRect)) list.push_back(kAgreementPrimary);
		if (!IsRectEmpty(&agreementSecondaryRect)) list.push_back(kAgreementSecondary);
		return list;
	}
	if (AppPromptVisible()) {
		if (!IsRectEmpty(&appPrompt.primaryRect)) list.push_back(kAppPromptPrimary);
		if (!IsRectEmpty(&appPrompt.secondaryRect)) list.push_back(kAppPromptSecondary);
		return list;
	}
	if (NoticePopupVisible()) {
		if (!IsRectEmpty(&noticePopupPrimaryRect)) list.push_back(kNoticePopupPrimary);
		if (!IsRectEmpty(&noticePopupSecondaryRect)) list.push_back(kNoticePopupSecondary);
		return list;
	}
	if (ProcessPickerVisible()) {
		if (TargetRect(kProcessPickerPrimary, nullptr)) list.push_back(kProcessPickerPrimary);
		if (TargetRect(kProcessPickerSecondary, nullptr)) list.push_back(kProcessPickerSecondary);
		if (TargetRect(kProcessPickerSelectAll, nullptr)) list.push_back(kProcessPickerSelectAll);
		if (TargetRect(kProcessPickerRefresh, nullptr)) list.push_back(kProcessPickerRefresh);
		return list;
	}
	if (FeedbackDialogVisible()) {
		// 输入框不在这个列表里：Tab 由 EDIT 自己的子类化处理，转给它们反而会
		// 把焦点环画到按钮上、和输入光标打架。
		if (!IsRectEmpty(&feedbackSubmitRect)) list.push_back(kFeedbackSubmit);
		if (!IsRectEmpty(&feedbackCancelRect)) list.push_back(kFeedbackCancel);
		return list;
	}
	if (ProtectDialogVisible()) {
		if (!IsRectEmpty(&protectDialogCloseRect)) list.push_back(kProtectDialogClose);
		return list;
	}
	if (UpdateDialogVisible()) {
		if (TargetRect(kUpdateDialogPrimary, nullptr)) list.push_back(kUpdateDialogPrimary);
		if (TargetRect(kUpdateDialogSecondary, nullptr)) list.push_back(kUpdateDialogSecondary);
		return list;
	}
	if (page == Page::Market && marketAuthOpen) {
		if (!IsRectEmpty(&marketAuthAllowRect)) list.push_back(kMarketAuthAllow);
		if (!IsRectEmpty(&marketAuthDenyRect)) list.push_back(kMarketAuthDeny);
		return list;
	}
	if (page == Page::Market && marketUploadOpen) {
		if (!marketUploadInFlight) {
			if (!IsRectEmpty(&marketUpPickRect)) list.push_back(kMarketUpPick);
			if (!IsRectEmpty(&marketUpSubmitRect)) list.push_back(kMarketUpSubmit);
			if (!IsRectEmpty(&marketUpCancelRect)) list.push_back(kMarketUpCancel);
		}
		return list;
	}
	if (page == Page::Market && marketReviewOpen) {
		if (!marketReviewInFlight) {
			for (int i = 0; i < 5; ++i) {
				if (!IsRectEmpty(&marketReviewStarRects[i])) list.push_back(kMarketStarFirst + i);
			}
			if (!IsRectEmpty(&marketReviewSubmitRect)) list.push_back(kMarketReviewSubmit);
			if (!IsRectEmpty(&marketReviewCancelRect)) list.push_back(kMarketReviewCancel);
		}
		return list;
	}
	for (int i = 0; i < kNavCount; ++i) list.push_back(i);
	list.push_back(80);   // 超级置顶
	list.push_back(41);   // 明暗主题
	auto push = [this, &list](int id) {
		if (TargetRect(id, nullptr)) list.push_back(id);
	};
	switch (page) {
	case Page::Overview:
		for (int i = 0; i < 5; ++i) push(kOverviewActionFirst + i);
		break;
	case Page::Protection:
	case Page::Replacement:
		for (int i = 0; i < 7; ++i) push(20 + i);
		push(42);
		push(44);
		push(75);
		push(76);
		push(77);
		push(78);
		push(79);
		push(81);
		push(85);
		break;
	case Page::Advanced:
		push(70); push(71);
		if (advancedTab == 0) {
			for (int i = 0; i < 6; ++i) push(50 + i);
		}
		else {
			for (int i = 0; i < 3; ++i) push(64 + i);
			for (int i = 0; i < 2; ++i) push(67 + i);
			for (int i = 0; i < 6; ++i) push(50 + i);
		}
		push(69);
		break;
	case Page::Network:
		push(72);
		break;
	case Page::Logs:
		push(40);
		break;
		case Page::About:
			push(74); push(kAboutFeedback); push(kAboutGroup);
		for (int i = 0; i < kAboutCreditCount; ++i) push(kAboutCreditFirst + i);
		push(73);
		break;
	case Page::Community:
		// 重试按钮只在取不到日志时存在，所以它是否进 Tab 序列要看当前状态。
		push(kCommunityJoin); push(kCommunitySite);
		if (changelogFailed && changelogEntries.empty()) push(kCommunityRetry);
		break;
	case Page::Repair:
		push(kRepairAll);
		// 列表是滚动的，Tab 只走露出来的那几行，否则焦点会落到看不见的按钮上。
		for (int i = 0; i < repairVisibleRows && repairListOffset + i < kRepairEntryCount; ++i)
			push(kRepairRowFirst + repairListOffset + i);
		for (int i = 0; i < kRepairToolCount; ++i) push(kRepairToolFirst + i);
		break;
	case Page::DriverMgr:
		push(kDriverRefresh);
		push(kDriverTitleRefresh);
		push(kDriverOwnUnload);
		// 只有能卸载的行才有按钮，没按钮的槽位 TargetRect 为空会被 push 跳过。
		for (int slot = 0; slot < dmVisibleRowCount && slot < kDriverMaxRows; ++slot) {
			push(kDriverRowFirst + slot);
		}
		for (int slot = 0; slot < dmForceRowCount && slot < kDriverMaxRows; ++slot) {
			push(kDriverForceFirst + slot);
		}
		break;
	case Page::Notice:
		push(kNoticeRefresh);
		break;
	case Page::Sponsors:
		push(kSponsorSupport); push(kSponsorRefresh);
		break;
	case Page::Chat:
		if (chatLoggedIn) {
			push(kChatSend); push(kChatLogout);
			push(kChatPickFile); push(kChatPickImage);
			if (!IsRectEmpty(&chatBackPublicRect)) push(kChatBackPublic);
			for (int i = 0; i < kChatOnlineMaxRows && i < static_cast<int>(chatOnlineRowNames.size()); ++i) {
				if (!IsRectEmpty(&chatOnlineRowRects[i])) push(kChatOnlineRowFirst + i);
			}
			for (int i = 0; i < kChatFileMaxLinks && i < static_cast<int>(chatFileLinks.size()); ++i) {
				if (!IsRectEmpty(&chatFileLinks[static_cast<size_t>(i)].rect)) push(kChatFileFirst + i);
			}
		}
		else { push(kChatLogin); push(kChatRegister); }
		break;
	case Page::Market:
		if (!chatLoggedIn) { push(kChatLogin); push(kChatRegister); }
		else if (!MarketAccessGranted()) { push(kMarketAuthAllow); }
		else {
			push(kMarketRefresh);
			if (!IsRectEmpty(&marketUploadButtonRect)) push(kMarketUpload);
			for (int slot = 0; slot < kMarketMaxCards; ++slot) {
				if (marketPrimaryApp[slot] >= 0) push(kMarketPrimaryFirst + slot);
				if (marketDeleteApp[slot] >= 0) push(kMarketDeleteFirst + slot);
				if (marketReviewApp[slot] >= 0) push(kMarketReviewFirst + slot);
			}
		}
		break;
	case Page::Injection:
		for (int i = 0; i < 3; ++i) push(110 + i);
		break;
	default:
		break;
	}
	return list;
}

void MainWindow::MoveFocus(bool backwards)
{
	const std::vector<int> list = FocusableTargets();
	if (list.empty()) return;
	int index = -1;
	for (size_t i = 0; i < list.size(); ++i) if (list[i] == focusTarget) { index = static_cast<int>(i); break; }
	if (index < 0) index = backwards ? 0 : -1;
	const int count = static_cast<int>(list.size());
	index = backwards ? (index - 1 + count) % count : (index + 1) % count;
	focusTarget = list[static_cast<size_t>(index)];
	SetFocus(_hWnd);
	InvalidateRect(_hWnd, nullptr, FALSE);
}

bool MainWindow::ActivateFocus()
{
	if (focusTarget < 0) return false;
	RECT rect{};
	if (!TargetRect(focusTarget, &rect)) return false;
	// 直接复用鼠标点击那条路径：命中判断本来就是按坐标做的。
	POINT point{ (rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2 };
	HandleClick(point);
	return true;
}

float MainWindow::AnimateToggle(int index, bool on)
{
	if (index < 0 || index >= static_cast<int>(toggleMotion.size())) return on ? 1.0f : 0.0f;
	float& value = toggleMotion[static_cast<size_t>(index)];
	const float target = on ? 1.0f : 0.0f;
	if (std::fabs(value - target) > 0.004f) {
		// 时间常数 70ms：约 150ms 走完，和网页里的开关一个手感。
		const float k = static_cast<float>(1.0 - std::exp(-frameDelta / 0.07));
		value += (target - value) * k;
		if (std::fabs(value - target) <= 0.004f) value = target;
		toggleAnimating = true;
		EnsureAnimationTimer();
	}
	else {
		value = target;
	}
	return value;
}

void MainWindow::UpdateHover(POINT point)
{
	// 弹窗期间只认弹窗里的控件，底下的界面不该再跟着鼠标亮。
	if (AgreementDialogVisible()) {
		const int dialogTarget = HitAgreementDialogAt(point);
		SetCursor(LoadCursorW(nullptr, dialogTarget >= 0 ? IDC_HAND : IDC_ARROW));
		if (dialogTarget != hoverTarget) { hoverTarget = dialogTarget; EnsureAnimationTimer(); InvalidateRect(_hWnd, nullptr, FALSE); }
		return;
	}
	if (AppPromptVisible()) {
		const int dialogTarget = HitAppPromptAt(point);
		SetCursor(LoadCursorW(nullptr, dialogTarget >= 0 ? IDC_HAND : IDC_ARROW));
		if (dialogTarget != hoverTarget) { hoverTarget = dialogTarget; EnsureAnimationTimer(); InvalidateRect(_hWnd, nullptr, FALSE); }
		return;
	}
	if (NoticePopupVisible()) {
		const int dialogTarget = HitNoticePopupAt(point);
		SetCursor(LoadCursorW(nullptr, dialogTarget >= 0 ? IDC_HAND : IDC_ARROW));
		if (dialogTarget != hoverTarget) { hoverTarget = dialogTarget; EnsureAnimationTimer(); InvalidateRect(_hWnd, nullptr, FALSE); }
		return;
	}
	if (ProcessPickerVisible()) {
		UpdateProcessPickerHover(point);
		return;
	}
	if (FeedbackDialogVisible()) {
		const int dialogTarget = HitFeedbackDialogAt(point);
		SetCursor(LoadCursorW(nullptr, dialogTarget >= 0 ? IDC_HAND : IDC_ARROW));
		if (dialogTarget != hoverTarget) {
			hoverTarget = dialogTarget;
			EnsureAnimationTimer();
			InvalidateRect(_hWnd, nullptr, FALSE);
		}
		return;
	}
	if (ProtectDialogVisible()) {
		const int dialogTarget = HitProtectDialogAt(point);
		SetCursor(LoadCursorW(nullptr, dialogTarget >= 0 ? IDC_HAND : IDC_ARROW));
		if (dialogTarget != hoverTarget) {
			hoverTarget = dialogTarget;
			EnsureAnimationTimer();
			InvalidateRect(_hWnd, nullptr, FALSE);
		}
		return;
	}
	if (UpdateDialogVisible()) {
		const int dialogTarget = HitUpdateDialogAt(point);
		SetCursor(LoadCursorW(nullptr, dialogTarget >= 0 ? IDC_HAND : IDC_ARROW));
		if (dialogTarget != hoverTarget) {
			hoverTarget = dialogTarget;
			EnsureAnimationTimer();
			InvalidateRect(_hWnd, nullptr, FALSE);
		}
		return;
	}
	if (page == Page::Market && MarketDialogVisible()) {
		const int dialogTarget = HitMarketDialogAt(point);
		SetCursor(LoadCursorW(nullptr, dialogTarget >= 0 ? IDC_HAND : IDC_ARROW));
		if (dialogTarget != hoverTarget) {
			hoverTarget = dialogTarget;
			EnsureAnimationTimer();
			InvalidateRect(_hWnd, nullptr, FALSE);
		}
		return;
	}
	const int target = HitTargetAt(point);
	// 输入类区域给 I 形光标，其余可点区域给手形 —— 和浏览器里的习惯一致。
	const bool textTarget = page == Page::Advanced && advancedTab == 0 &&
		(Hit(advancedHotkeyRect[0], point) || Hit(advancedHotkeyRect[1], point));
	SetCursor(LoadCursorW(nullptr, textTarget ? IDC_IBEAM : (target >= 0 ? IDC_HAND : IDC_ARROW)));
	if (target != hoverTarget) {
		hoverTarget = target;
		EnsureAnimationTimer();
		InvalidateRect(_hWnd, nullptr, FALSE);
	}
}

void MainWindow::HandleClick(POINT point)
{
	// 模态弹窗吃掉所有点击，连空白处也不往下传。
	if (AgreementDialogVisible()) {
		HandleAgreementDialogClick(point);
		return;
	}
	if (AppPromptVisible()) {
		HandleAppPromptClick(point);
		return;
	}
	if (NoticePopupVisible()) {
		HandleNoticePopupClick(point);
		return;
	}
	if (ProcessPickerVisible()) {
		HandleProcessPickerClick(point);
		return;
	}
	if (FeedbackDialogVisible()) {
		HandleFeedbackDialogClick(point);
		return;
	}
	if (ProtectDialogVisible()) {
		HandleProtectDialogClick(point);
		return;
	}
	if (UpdateDialogVisible()) {
		HandleUpdateDialogClick(point);
		return;
	}
	// 点到别处就结束快捷键录制，避免键盘一直被这个框吃掉。
	if (hotkeyCaptureIndex >= 0) {
		hotkeyCaptureIndex = -1;
		InvalidateRect(_hWnd, nullptr, FALSE);
	}
	if (Hit(superTopMostRect, point)) {
		RequestSuperTopmost();
		return;
	}
	if (Hit(themeRect, point)) {
		ApplyTheme(!darkMode, false);
		return;
	}
	for (int i = 0; i < kNavCount; ++i) if (Hit(navRects[i], point)) { SelectPage(static_cast<Page>(i)); return; }
	if (page == Page::Injection) {
		if (Hit(eduCompatToggleRect, point)) {
			eduCompatAutoInject = !eduCompatAutoInject;
			// 落盘给注入端读，再直接改工作线程的开关，不用等下一次重读 ini。
			JTAppGetSettingsDirect()->SetSettingBool(L"EduCompatAutoInject", eduCompatAutoInject);
			if (currentWorker) currentWorker->SetEduCompatAutoInject(eduCompatAutoInject);
			ShowFastTip(eduCompatAutoInject
				? L"已开启：识别到其他电子教室学生端会自动注入"
				: L"已关闭：不再自动注入新进程，已注入的继续生效");
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		for (int i = 0; i < 3; ++i) if (Hit(customInjectRects[i], point)) {
			if (i == 2) {
				if (currentWorker) customInjectList = currentWorker->GetCustomInjectedList();
				InvalidateRect(_hWnd, nullptr, FALSE);
			}
			else OpenProcessPicker(i == 1);
			return;
		}
	}
	if (page == Page::Notice) {
		if (HitNoticePageAt(point) == kNoticeRefresh) StartNoticeFetch(true);
	}
	if (page == Page::Sponsors) {
		const int target = HitSponsorsPageAt(point);
		if (target == kSponsorRefresh) {
			StartSponsorRefresh(true);
			return;
		}
		if (target == kSponsorSupport) {
			// 用默认浏览器打开。失败不弹框：这个动作失败不影响任何功能，
			// 用户自己也能去官网找到链接。
			ShellExecuteW(_hWnd, L"open", kSponsorSupportUrl, nullptr, nullptr, SW_SHOWNORMAL);
			return;
		}
	}
	if (page == Page::Chat) {
		const int target = HitChatPageAt(point);
		if (target == kChatLogin) { SubmitChatAuth(false); return; }
		if (target == kChatRegister) { SubmitChatAuth(true); return; }
		if (target == kChatSend) { SendChatMessage(); return; }
		if (target == kChatLogout) { LogoutChat(); return; }
		if (target == kChatBackPublic) {
			chatTarget.clear();
			chatScrollRows = 0;
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (target >= kChatOnlineRowFirst && target < kChatOnlineRowFirst + kChatOnlineMaxRows) {
			const int row = target - kChatOnlineRowFirst;
			if (row >= 0 && row < static_cast<int>(chatOnlineRowNames.size())) {
				const std::wstring& name = chatOnlineRowNames[static_cast<size_t>(row)];
				if (!name.empty() && lstrcmpiW(name.c_str(), chatName.c_str()) != 0) {
					chatTarget = name;
					chatScrollRows = 0;
					InvalidateRect(_hWnd, nullptr, FALSE);
				}
			}
			return;
		}
		if (target == kChatPickFile) { PickChatFile(false); return; }
		if (target == kChatPickImage) { PickChatFile(true); return; }
		if (target >= kChatFileFirst && target < kChatFileFirst + kChatFileMaxLinks) {
			OpenChatFile(static_cast<size_t>(target - kChatFileFirst));
			return;
		}
	}
	if (page == Page::Market) {
		if (MarketDialogVisible()) {
			HandleMarketDialogClick(point);
			return;
		}
		const int target = HitMarketPageAt(point);
		if (target == kChatLogin) { SubmitChatAuth(false); return; }
		if (target == kChatRegister) { SubmitChatAuth(true); return; }
		if (target == kMarketAuthAllow) { AllowMarketAuth(); return; }
		if (target == kMarketRefresh) { StartMarketFetch(true); return; }
		if (target == kMarketUpload) { OpenMarketUploadDialog(); return; }
		if (target >= kMarketPrimaryFirst && target < kMarketPrimaryFirst + kMarketMaxCards) {
			const int slot = target - kMarketPrimaryFirst;
			const int appIndex = slot >= 0 && slot < kMarketMaxCards ? marketPrimaryApp[slot] : -1;
			if (appIndex >= 0 && appIndex < static_cast<int>(marketApps.size())) {
				if (marketApps[static_cast<size_t>(appIndex)].installed) RunMarketApp(appIndex);
				else StartMarketDownload(appIndex);
			}
			return;
		}
		if (target >= kMarketDeleteFirst && target < kMarketDeleteFirst + kMarketMaxCards) {
			const int slot = target - kMarketDeleteFirst;
			const int appIndex = slot >= 0 && slot < kMarketMaxCards ? marketDeleteApp[slot] : -1;
			if (appIndex >= 0 && appIndex < static_cast<int>(marketApps.size())) DeleteMarketApp(appIndex);
			return;
		}
		if (target >= kMarketReviewFirst && target < kMarketReviewFirst + kMarketMaxCards) {
			const int slot = target - kMarketReviewFirst;
			const int appIndex = slot >= 0 && slot < kMarketMaxCards ? marketReviewApp[slot] : -1;
			if (appIndex >= 0 && appIndex < static_cast<int>(marketApps.size())) OpenMarketReviewDialog(appIndex);
			return;
		}
	}
	if (page == Page::Community) {
		const int target = HitCommunityPageAt(point);
		if (target == kCommunityJoin) {
			ShellExecuteW(_hWnd, L"open", kCommunityUrl, nullptr, nullptr, SW_SHOWNORMAL);
			return;
		}
		if (target == kCommunitySite) {
			ShellExecuteW(_hWnd, L"open", kCommunitySiteUrl, nullptr, nullptr, SW_SHOWNORMAL);
			return;
		}
		if (target == kCommunityRetry) {
			StartChangelogFetch(true);
			return;
		}
	}
	if (page == Page::Repair) {
		const int target = HitRepairPageAt(point);
		if (target == kRepairAll) {
			RunAllRepairs();
			return;
		}
		if (target >= kRepairRowFirst && target < kRepairRowFirst + kRepairEntryCount) {
			RunRepair(target - kRepairRowFirst);
			return;
		}
		if (target >= kRepairToolFirst && target < kRepairToolFirst + kRepairToolCount) {
			OpenRepairTool(target - kRepairToolFirst);
			return;
		}
	}
	if (page == Page::DriverMgr) {
		const int target = HitDriversPageAt(point);
		if (target == kDriverOwnUnload) {
			if (!dmUnloadRunning && !dmForceRunning) {
				const DriverStatusInfo& before = CurrentDriverStatus();
				if (!before.handleOpen && !before.serviceRunning) {
					ShowFastTip(L"驱动未加载");
					return;
				}
				const bool unloaded = JTAppRunOperationDirect(AppOperationUnLoadDriver) != nullptr;
				InvalidateDriverStatus();
				const DriverStatusInfo& after = CurrentDriverStatus();
				if (!after.handleOpen && !after.serviceRunning) ShowFastTip(L"驱动已卸载");
				else ShowFastTip(unloaded ? L"驱动正在卸载，稍等再看" : L"驱动卸载失败");
				InvalidateRect(_hWnd, nullptr, FALSE);
				// 服务被停掉删掉后，左侧清单里的本程序驱动行也该跟着消失。
				if (!dmScanRunning) StartDriverScan(true);
			}
			return;
		}
		if (target == kDriverRefresh || target == kDriverTitleRefresh) {
			StartDriverScan(true);
			return;
		}
		if (target >= kDriverRowFirst && target < kDriverRowFirst + kDriverMaxRows) {
			const int slot = target - kDriverRowFirst;
			if (slot >= 0 && slot < kDriverMaxRows && dmRowDriver[slot] >= 0) {
				if (!dmUnloadRunning && !dmForceRunning) UnloadDriverAt(dmRowDriver[slot]);
			}
			return;
		}
		if (target >= kDriverForceFirst && target < kDriverForceFirst + kDriverMaxRows) {
			const int slot = target - kDriverForceFirst;
			if (slot >= 0 && slot < kDriverMaxRows && dmForceDriver[slot] >= 0) {
				if (!dmForceRunning && !dmUnloadRunning) ForceUnloadDriverAt(dmForceDriver[slot]);
			}
			return;
		}
	}
	if (page == Page::About && Hit(aboutUpdateRect, point)) {
		CheckForUpdate(true);
		return;
	}
	if (page == Page::About && Hit(aboutFeedbackRect, point)) {
		OpenFeedbackDialog();
		return;
	}
	if (page == Page::About && Hit(aboutGroupRect, point)) {
		// 群号、入群链接、更新日志都在交流群页，这里只负责跳过去。
		SelectPage(Page::Community);
		return;
	}
	// 致谢里的一行：点名字开项目主页，跟赞助页那颗「去爱发电」一样走默认浏览器。
	if (page == Page::About) {
		for (int i = 0; i < kAboutCreditCount; ++i) {
			if (Hit(aboutCreditRects[i], point)) {
				ShellExecuteW(_hWnd, L"open", kAboutCredits[i].url, nullptr, nullptr, SW_SHOWNORMAL);
				return;
			}
		}
	}
	if (page == Page::About && Hit(aboutExitRect, point)) {
		OnWmCommand(CMD_POWER_EXIT);
		return;
	}
	if (page == Page::Overview) {
		for (int i = 0; i < 5; ++i) if (Hit(actionRects[i], point)) {
			switch (i) {
			case 0: OpenProtectDialog(); break;
			case 1: RequestSuperTopmost(); break;
			// 「电子教室操作」弹选择框：机器上可能同时接着极域、红蜘蛛、伽卡他卡，
			// 直接全停容易误伤，交给用户挑。结束和启动都在这一个菜单里。
			case 2:
				ShowEduMenu();
				break;
			case 3: SelectPage(Page::Protection); break;
			case 4: ShowPowerMenu(); break;
			}
			return;
		}
	}
	if (page == Page::Protection || page == Page::Replacement) {
		if (Hit(temporaryVideoEnableRect, point)) {
			temporaryVideoProtection = !temporaryVideoProtection;
			ApplyTemporaryVideoProtection();
			ShowFastTip(temporaryVideoProtection ? L"信息流保护：本次运行已启用" : L"信息流保护：本次运行已关闭");
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (Hit(temporaryVideoImageModeRect, point)) {
			temporaryVideoMode = L"image";
			LoadTemporaryVideoPreview();
			ApplyTemporaryVideoProtection();
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (Hit(temporaryVideoFileModeRect, point)) {
			temporaryVideoMode = L"video";
			LoadTemporaryVideoPreview();
			ApplyTemporaryVideoProtection();
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (Hit(temporaryVideoImagePickerRect, point)) {
			ChooseTemporaryVideoMedia(true);
			return;
		}
		if (Hit(temporaryVideoFilePickerRect, point)) {
			ChooseTemporaryVideoMedia(false);
			return;
		}
		if (Hit(temporaryVideoLoopRect, point)) {
			temporaryVideoLoop = !temporaryVideoLoop;
			ApplyTemporaryVideoProtection();
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (Hit(restoreTeacherViewRect, point)) {
			// 遮挡有两个来源，而且是"或"的关系：
			//   replaceFrame = !allowMonitor || m_EnableModifyVideoStream
			// 只关其中一个教师端还是黑的，所以这里一次把两个都解除。
			temporaryVideoProtection = false;
			setAllowMonitor = true;
			SaveSettings();
			ApplyTemporaryVideoProtection();
			ShowFastTip(L"已恢复：教师端可以正常看到画面");
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (Hit(driverLoadRect, point)) {
			JTAppRunOperationDirect(AppOperationForceLoadDriver);
			// 状态框有 1.5 秒缓存，这一步之后立刻重采，不然按钮要等下一次
			// 重绘才从「加载」翻回「卸载」。
			InvalidateDriverStatus();
			const DriverStatusInfo& status = CurrentDriverStatus();
			if (status.handleOpen) ShowFastTip(L"驱动已加载");
			else if (status.serviceRunning) ShowFastTip(L"驱动已在运行，但没连上");
			else ShowFastTip(L"驱动加载失败");
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (Hit(driverUnloadRect, point)) {
			const bool unloaded = JTAppRunOperationDirect(AppOperationUnLoadDriver) != nullptr;
			InvalidateDriverStatus();
			const DriverStatusInfo& status = CurrentDriverStatus();
			// 卸干净了按钮就翻成绿色「加载主驱动」；还在 STOP_PENDING 时别急着改口。
			if (!status.handleOpen && !status.serviceRunning) ShowFastTip(L"驱动已卸载");
			else ShowFastTip(unloaded ? L"驱动正在卸载，稍等再看" : L"驱动卸载失败");
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		// 询问 / 直改：只在「强制窗口化」打开时可点。
		if (setForceWindowed && Hit(windowedAskRect, point)) {
			setAskFullScreen = !setAskFullScreen;
			SaveSettings();
			ShowFastTip(setAskFullScreen ? L"全屏请求：先询问" : L"全屏请求：直接改成窗口");
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		// 百分比胶囊：点一下换下一档。只在"强制窗口化"打开时可点，
		// 关掉之后整块区域不响应，免得用户以为改了尺寸、实际什么都没发生。
		if (setForceWindowed && Hit(windowedPctRect, point)) {
			static const int kPcts[] = { 50, 60, 70, 80, 90 };
			int next = kPcts[0];
			for (int i = 0; i < _countof(kPcts); ++i) {
				if (kPcts[i] == setWindowedPercent) {
					next = kPcts[(i + 1) % _countof(kPcts)];
					break;
				}
			}
			setWindowedPercent = next;
			SaveSettings();
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		for (int i = 0; i < kProtectionToggleCount; ++i) if (Hit(toggleRects[i], point)) {
			switch (i) {
			case 0: setAllowAllRunOp = !setAllowAllRunOp; break;
			case 1: setBandAllRunOp = !setBandAllRunOp; break;
			case 2: setAllowGbTop = !setAllowGbTop; break;
			case 3: setProhibitKillProcess = !setProhibitKillProcess; break;
			case 4: setAllowMonitor = !setAllowMonitor; break;
			case 5: setProhibitCloseWindow = !setProhibitCloseWindow; break;
			case 6: setAllowControl = !setAllowControl; break;
			case 7: setBlockWindowOps = !setBlockWindowOps; break;
			case 8: setBlockDriverAccess = !setBlockDriverAccess; break;
			case 9: setForceWindowed = !setForceWindowed; break;
			}
			SaveSettings();
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (Hit(saveSettingsRect, point)) { SaveSettings(); ShowFastTip(L"\u8bbe\u7f6e\u5df2\u4fdd\u5b58"); }
		if (Hit(advancedSettingsRect, point)) {
			SelectPage(Page::Advanced);
			return;
		}
	}
	if (page == Page::Advanced) {
		for (int i = 0; i < 2; ++i) if (Hit(advancedTabRects[i], point)) {
			advancedTab = i;
			LayoutAdvancedControls();
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (advancedTab == 0) {
			for (int i = 0; i < 2; ++i) if (Hit(advancedHotkeyRect[i], point)) {
				hotkeyCaptureIndex = i;
				SetFocus(_hWnd);
				ShowFastTip(L"\u76f4\u63a5\u6309\u4e0b\u7ec4\u5408\u952e\uff0cEsc \u6e05\u9664");
				InvalidateRect(_hWnd, nullptr, FALSE);
				return;
			}
		}
		const int toggleCount = 6;
		for (int i = 0; i < toggleCount; ++i) if (Hit(advancedToggleRects[i], point)) {
			if (advancedTab == 0) {
				switch (i) {
				case 0: advDisableDriver = !advDisableDriver; break;
				case 1: advSelfProtect = !advSelfProtect; break;
				case 2: advAutoForceKill = !advAutoForceKill; break;
				case 3: advStrictWindow = !advStrictWindow; break;
				case 4: advHideOutput = !advHideOutput; break;
				case 5: advHideTaskbar = !advHideTaskbar; break;
				}
			}
			else {
				switch (i) {
				case 0: advController = !advController; break;
				case 1: advAlwaysUpdate = !advAlwaysUpdate; break;
				case 2: advForceCurrentDir = !advForceCurrentDir; break;
				case 3: advDisableWatchdog = !advDisableWatchdog; break;
				case 4: advInjectMaster = !advInjectMaster; break;
				case 5: advInject64 = !advInject64; break;
				}
			}
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (advancedTab == 1) {
			for (int i = 0; i < 3; ++i) if (Hit(advancedKillRects[i], point)) { advancedKillMode = i; InvalidateRect(_hWnd, nullptr, FALSE); return; }
			for (int i = 0; i < 2; ++i) if (Hit(advancedInjectRects[i], point)) { advancedInjectMode = i; InvalidateRect(_hWnd, nullptr, FALSE); return; }
		}
		if (Hit(advancedSaveRect, point)) { SaveAdvancedSettings(); InvalidateRect(_hWnd, nullptr, FALSE); return; }
	}
	if (page == Page::Network && Hit(networkProjectRect, point)) {
		SysHlp::OpenUrl(L"https://github.com/yunsjxh/Third-party-JiYu-Teacher-Endpoint");
		return;
	}
	if (page == Page::Logs && Hit(exportLogRect, point)) ExportLogs();
}

void MainWindow::CheckForUpdate(bool byUser)
{
	// 并发门。原子交换保证只有第一次点击会起线程：第二次点击如果探测还在跑，
	// 直接提示并返回，而不是再起一个线程 —— 两个线程各自弹一次结果，先后无法
	// 保证，表现出来就是「点了没反应，再点一下忽然说已是最新版本」。
	if (updateProbeInFlight.exchange(true)) {
		if (byUser) ShowFastTip(L"\u6b63\u5728\u68c0\u67e5\u66f4\u65b0\uff0c\u8bf7\u7a0d\u5019");
		return;
	}

	// 联网预检曾经放在这里，走的是 WinINet；本进程里 WinINet 是坏的，它可能卡住
	// UI 线程好几秒。现在挪进探测线程（见 UpdateProbeThread），点下去立刻有反应。

	// 探测放到**工作线程**里跑，原因有两条：
	//
	// 1) 正确性。WinINet 在 GUI 线程上依赖消息泵（内部会创建隐藏窗口、用消息做
	//    异步通知）。如果直接在 UI 线程里同步调用，消息循环被阻塞，连接会直接
	//    失败 —— 实测报 ERROR_INTERNET_CANNOT_CONNECT，而且 PRECONFIG / DIRECT
	//    两档都一样。控制台程序（没有消息循环）同样代码却能正常连通，可佐证。
	// 2) 体验。探测最坏要等几秒，放在 UI 线程会把界面冻住。
	UpdateProbeContext* context = new (std::nothrow) UpdateProbeContext();
	if (!context) {
		updateProbeInFlight = false;
		if (byUser) ShowFastTip(L"\u5185\u5b58\u4e0d\u8db3\uff0c\u65e0\u6cd5\u68c0\u67e5\u66f4\u65b0");
		return;
	}
	context->window = _hWnd;
	context->byUser = byUser;

	HANDLE thread = CreateThread(nullptr, 0, UpdateProbeThread, context, 0, nullptr);
	if (!thread) {
		delete context;
		updateProbeInFlight = false;
		if (byUser) ShowFastTip(L"\u65e0\u6cd5\u542f\u52a8\u66f4\u65b0\u68c0\u67e5");
		return;
	}
	CloseHandle(thread);
	// 按钮立刻换成「检查中…」并置灰，这是唯一能一直撑到结果回来的视觉反馈：
	// 浮层只有 4 秒，而一次探测最坏要走一遍子进程，中间那段原本是一片空白，
	// 看上去就是卡死。
	InvalidateRect(_hWnd, nullptr, FALSE);
	if (byUser) ShowFastTip(L"\u6b63\u5728\u68c0\u67e5\u66f4\u65b0\u2026");
}

// 探测结果回到 UI 线程后在这里处理：比对版本、弹确认框、必要时启动更新器。
DWORD WINAPI MainWindow::UpdateDownloadThreadProc(LPVOID parameter)
{
	std::unique_ptr<UpdateDownloadContext> context(static_cast<UpdateDownloadContext*>(parameter));
	if (!context) return 1;

	auto fail = [&](const std::wstring& reason) {
		auto* message = new std::wstring(reason);
		PostMessageW(context->window, WM_UPDATE_DOWNLOAD_STATE, 3, reinterpret_cast<LPARAM>(message));
		return 1UL;
	};

	bool downloaded = false;
	if (HttpInProcessAvailable()) {
		downloaded = JUpdater_DownloadPackage(context->url.c_str(), context->packagePath.c_str(),
			UpdateProgressCallback, context.get()) != FALSE;
		if (downloaded) NoteHttpSuccess();
		else NoteHttpFailure();
	}
	if (!downloaded) {
		// 进程内 TLS 不通时的退路：交给子进程下载。子进程不给进度，
		// 这边只报一个"总长度未知"（percent = -1），进度条改画来回走的高光。
		// 注意这里同样要传堆上的结构体：UI 线程统一按指针接管并释放。
		auto* pending = new (std::nothrow) UpdateProgressPayload{ -1, 0, 0 };
		if (pending && !PostMessageW(context->window, WM_UPDATE_DOWNLOAD_STATE, 1,
			reinterpret_cast<LPARAM>(pending))) {
			delete pending;
		}
		downloaded = JUpdater_LaunchDownload(context->url.c_str(), context->packagePath.c_str(),
			context->sha256.c_str(), 300000, context->window) != FALSE;
	}
	if (!downloaded) {
		return fail(L"下载失败，请检查网络或稍后重试");
	}

	if (!context->sha256.empty()) {
		WCHAR actual[65] = {};
		if (!JUpdater_FileSha256(context->packagePath.c_str(), actual, _countof(actual))) {
			// 把现场写进提示里：文件在不在、多少字节、Win32 错误码，
			// 省得下次只能靠猜。
			const DWORD openError = GetLastError();
			WIN32_FILE_ATTRIBUTE_DATA info{};
			const BOOL exists = GetFileAttributesExW(context->packagePath.c_str(),
				GetFileExInfoStandard, &info);
			const unsigned long long size = exists
				? (static_cast<unsigned long long>(info.nFileSizeHigh) << 32) | info.nFileSizeLow : 0ULL;
			DeleteFileW(context->packagePath.c_str());
			wchar_t detail[160] = {};
			swprintf_s(detail, L"无法计算更新包校验值（错误 %lu，文件%s，%llu 字节）",
				static_cast<unsigned long>(openError), exists ? L"存在" : L"不存在", size);
			return fail(detail);
		}
		std::wstring expected = context->sha256;
		std::wstring got = actual;
		std::transform(expected.begin(), expected.end(), expected.begin(), towlower);
		std::transform(got.begin(), got.end(), got.begin(), towlower);
		if (expected != got) {
			DeleteFileW(context->packagePath.c_str());
			return fail(L"更新包校验失败（SHA-256 不匹配），已丢弃");
		}
	}

	// 先在本进程里换：只需要两次改名，不用拉第二个进程、也不用等谁退出。
	// 失败（文件被扫描器/调试器占着、目录不可写）再退回独立更新器 —— 那条路
	// 会先等本进程退出，退出后占用自然消失，所以两条路是互补的。
	WCHAR inPlaceError[512] = {};
	if (JUpdater_ApplyPackageInPlace(context->packagePath.c_str(), context->sha256.c_str(),
		inPlaceError, _countof(inPlaceError))) {
		DeleteFileW(context->packagePath.c_str());
		// 新版本已经起来了，本进程收尾退出即可。
		PostMessageW(context->window, WM_UPDATE_DOWNLOAD_STATE, 2, 0);
		return 0;
	}
	if (!JUpdater_LaunchApply(context->packagePath.c_str(), context->sha256.c_str())) {
		return fail(std::wstring(L"替换新版本失败：") +
			(inPlaceError[0] ? inPlaceError : L"未知原因"));
	}
	// 交给更新器等本进程退出；一退它就能动手。
	PostMessageW(context->window, WM_UPDATE_DOWNLOAD_STATE, 2, 0);
	return 0;
}

void MainWindow::OnUpdateDownloadState(WPARAM wParam, LPARAM lParam)
{
	switch (wParam) {
	case 1: {
		// 防呆：lParam 必须是堆上的载荷指针。历史上有一版把百分比直接塞在
		// lParam 里（-1），照指针接管就会去 delete 0xffffffff —— 直接 AV。
		std::unique_ptr<UpdateProgressPayload> payload;
		if (lParam > 0x10000) payload.reset(reinterpret_cast<UpdateProgressPayload*>(lParam));
		// 失败或已经收尾之后才到的进度消息直接丢掉（它只负责画进度条）。
		if (updateDialog.mode != UpdateDialogMode::Download) break;
		if (payload) {
			updateDialog.percent = payload->percent;
			updateDialog.done = payload->done;
			updateDialog.total = payload->total;
		}
		updateDialog.status = updateDialog.percent >= 100
			? L"下载完成，正在校验更新包…" : L"正在下载更新包…";
		EnsureAnimationTimer();
		InvalidateRect(_hWnd, nullptr, FALSE);
		break;
	}
	case 2:
		// 文件已经换好，新实例正在等互斥体。留一帧「更新完成」再退出，
		// 否则窗口突然消失，用户会以为程序崩了。
		updateDialog.mode = UpdateDialogMode::Done;
		updateDialog.percent = 100;
		updateDialog.progress = 1.0f;
		focusTarget = -1;
		hoverTarget = -1;
		EnsureAnimationTimer();
		InvalidateRect(_hWnd, nullptr, FALSE);
		SetTimer(_hWnd, TIMER_UPDATE_RESTART, 900, nullptr);
		break;
	case 3: {
		std::unique_ptr<std::wstring> reason(reinterpret_cast<std::wstring*>(lParam));
		std::wstring text = L"未知原因";
		if (reason && !reason->empty()) text = *reason;
		FailUpdateDialog(text);
		break;
	}
	default:
		break;
	}
}

void MainWindow::OnChildDownloadProgress(WPARAM wParam, LPARAM lParam)
{
	// 弹窗已经关掉／收尾之后再来的进度直接丢掉。
	if (updateDialog.mode != UpdateDialogMode::Download) return;
	const unsigned long long total = static_cast<unsigned long long>(wParam);
	const unsigned long long done = static_cast<unsigned long long>(lParam);
	updateDialog.total = total;
	updateDialog.done = done;
	updateDialog.percent = total ? static_cast<int>(done * 100 / total) : -1;
	updateDialog.status = updateDialog.percent >= 100
		? L"下载完成，正在校验更新包…" : L"正在下载更新包…";
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::ShowUpdateConfirm(const UpdateProbeContext& probe, const std::wstring& currentVersion)
{
	const JUpdaterManifestInfo& manifest = probe.manifest;
	updateDialog.mode = UpdateDialogMode::Confirm;
	updateDialog.url = manifest.url;
	updateDialog.version = manifest.version;
	updateDialog.currentVersion = currentVersion;
	updateDialog.notes = manifest.notes;
	updateDialog.sha256 = manifest.sha256;
	updateDialog.status.clear();
	updateDialog.percent = -1;
	updateDialog.done = 0;
	updateDialog.total = 0;
	updateDialog.progress = 0.0f;
	updateDialog.appear = 0.0f;
	// 焦点默认落在「立即更新」上：回车继续，Esc 等同「稍后」。
	focusTarget = kUpdateDialogPrimary;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	SetForegroundWindow(_hWnd);
	SetFocus(_hWnd);
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::CloseUpdateDialog()
{
	updateDialog.mode = UpdateDialogMode::None;
	updateDialog.appear = 0.0f;
	updateDialog.progress = 0.0f;
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FailUpdateDialog(const std::wstring& reason)
{
	updateDialog.mode = UpdateDialogMode::Failed;
	updateDialog.status = reason;
	updateDialog.percent = -1;
	focusTarget = kUpdateDialogPrimary;
	hoverTarget = -1;
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

int MainWindow::HitUpdateDialogAt(POINT point) const
{
	if (!UpdateDialogVisible()) return -1;
	if (!IsRectEmpty(&updateDialogPrimaryRect) && Hit(updateDialogPrimaryRect, point)) return kUpdateDialogPrimary;
	if (!IsRectEmpty(&updateDialogSecondaryRect) && Hit(updateDialogSecondaryRect, point)) return kUpdateDialogSecondary;
	return -1;
}

bool MainWindow::HandleUpdateDialogClick(POINT point)
{
	if (!UpdateDialogVisible()) return false;
	const int target = HitUpdateDialogAt(point);
	if (updateDialog.mode == UpdateDialogMode::Confirm) {
		if (target == kUpdateDialogPrimary) {
			StartUpdateDownload();
			return true;
		}
		if (target == kUpdateDialogSecondary) {
			CloseUpdateDialog();
			ShowFastTip(L"已取消更新");
			return true;
		}
	}
	else if (updateDialog.mode == UpdateDialogMode::Failed) {
		if (target == kUpdateDialogPrimary) {
			// 内置这条路走不通了：交给独立更新器从下载开始重做一遍。
			CloseUpdateDialog();
			if (JUpdater_LaunchUpdater()) ShowFastTip(L"已启动独立更新程序");
			else ShowFastTip(L"无法启动更新程序");
			return true;
		}
		if (target == kUpdateDialogSecondary) {
			CloseUpdateDialog();
			return true;
		}
	}
	// 下载中没有任何可点的东西，但点击也不能漏到底下的页面去 —— 弹窗是模态的。
	return true;
}

void MainWindow::StartUpdateDownload()
{
	WCHAR resolvedUrl[1024] = {};
	if (!JUpdater_ResolveUrl(updateDialog.url.c_str(), resolvedUrl, _countof(resolvedUrl))) {
		FailUpdateDialog(L"更新地址不被信任（只接受 https 和官方域名）");
		return;
	}
	WCHAR tempDir[MAX_PATH] = {};
	if (!GetTempPathW(_countof(tempDir), tempDir)) {
		FailUpdateDialog(L"无法取得临时目录");
		return;
	}
	const std::wstring packagePath = std::wstring(tempDir) +
		L"DzjsTrainer-" + updateDialog.version + L"-update.exe";
	DeleteFileW(packagePath.c_str());

	auto* context = new (std::nothrow) UpdateDownloadContext();
	if (!context) {
		FailUpdateDialog(L"内存不足，无法开始下载");
		return;
	}
	context->window = _hWnd;
	context->url = resolvedUrl;
	context->packagePath = packagePath;
	context->sha256 = updateDialog.sha256;

	updateDialog.mode = UpdateDialogMode::Download;
	updateDialog.percent = -1;
	updateDialog.done = 0;
	updateDialog.total = 0;
	updateDialog.progress = 0.0f;
	updateDialog.status = L"正在建立连接…";
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;

	HANDLE thread = CreateThread(nullptr, 0, UpdateDownloadThreadProc, context, 0, nullptr);
	if (!thread) {
		delete context;
		FailUpdateDialog(L"无法启动下载线程");
		return;
	}
	CloseHandle(thread);
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

// 原生子窗口不会跟着主窗口的位图一起被遮住：它们各自有 HWND，系统单独合成，
// 所以弹窗期间先全部藏起来，关掉后再让各页面按自己的状态恢复可见性。
void MainWindow::ApplyDialogOcclusion()
{
	if (!ModalDialogVisible()) {
		LayoutEmbeddedWindows();
		return;
	}
	for (HWND control : advancedControls) if (control) ShowWindow(control, SW_HIDE);
	for (HWND control : networkControls) if (control) ShowWindow(control, SW_HIDE);
	for (HWND control : { teacherHostWindow, teacherLaunchButton, teacherRefreshButton, teacherViewButton,
		teacherStudentList, teacherChatInput, teacherChatButton, teacherBlackButton, teacherUnlockButton,
		teacherShutdownButton, teacherRebootButton, chatNameEdit, chatPassEdit, chatInputEdit }) {
		if (control) ShowWindow(control, SW_HIDE);
	}
}

void MainWindow::FinishUpdateProbe(const UpdateProbeContext& probe)
{
	// 第一件事永远是解锁并发门并重绘按钮。放在最前面是因为下面每条路径都可能
	// 提前 return —— 漏掉一处，按钮就会永久停在「检查中…」，那比没有状态更糟。
	updateProbeInFlight = false;
	InvalidateRect(_hWnd, nullptr, FALSE);

	// 把这一轮的结果和耗时落进日志。之前这条链路只有失败才写日志，成功静默；
	// 于是「第一次点没反应」只能靠猜是握手慢、子进程慢还是读文件慢。
	if (currentLogger) {
		currentLogger->LogInfo(L"更新探测完成：ok=%d 路径=%s version=\"%s\" 耗时=%llu ms",
			probe.ok ? 1 : 0,
			probe.offline ? L"未联网" : (probe.viaSubprocess ? L"子进程" : L"进程内"),
			probe.manifest.version,
			static_cast<unsigned long long>(probe.startedAt ? GetTickCount64() - probe.startedAt : 0));
	}

	if (probe.offline) {
		if (probe.byUser) ShowFastTip(L"\u5f53\u524d\u6ca1\u6709\u53ef\u7528\u7684\u7f51\u7edc\u8fde\u63a5");
		return;
	}
	if (!probe.ok) {
		// 一句"无法获取更新信息"会把三种完全不同的失败混成同一个现象：
		// 网络不通、服务器没给时效票据、本机时间和服务器差太多。
		// 有具体原因就直接摆在卡片上，用户才好判断是等一会儿再试还是去对时。
		// 用户主动点的这次一律用卡片：浮层 4 秒就没了，失败容易看着像没反应。
		//
		// 启动时自动查的那次反过来：失败一律不出声。开机时网络还没起来、
		// 代理还在等 WPAD，都会走到这里，弹出来就是每次开程序多一个要关的框。
		// 失败原因照旧写日志（函数开头那条「更新探测完成」）。
		if (!probe.byUser) return;
		const std::wstring reason = probe.manifest.error;
		if (!reason.empty()) {
			FailUpdateDialog(L"无法获取更新信息：" + reason);
		}
		else {
			FailUpdateDialog(probe.viaSubprocess
				? L"无法获取更新信息：内置更新程序没有返回有效清单"
				: L"无法获取更新信息");
		}
		return;
	}
	const JUpdaterManifestInfo& manifest = probe.manifest;

	// 比较用完整四段版本（与清单同格式），显示再用去掉尾部 .0 的写法：
	// 两者混用会让 1.0.4.1 自认为 1.0.4，于是每次检查都提示同一个更新。
	const std::wstring current = ReadOwnFileVersion();
	if (!current.empty() && JUpdater_CompareVersion(manifest.version, current.c_str()) <= 0) {
		if (probe.byUser) ShowFastTip(L"\u5f53\u524d\u5df2\u662f\u6700\u65b0\u7248\u672c");
		return;
	}

	// 没有哈希就不更新：清单只要漏掉 sha256，等于「下载什么就装什么」。
	if (manifest.sha256[0] == L'\0') {
		FailUpdateDialog(L"更新清单缺少 sha256 校验值，已拒绝本次更新");
		return;
	}

	// 确认框也自己画：版本、更新说明、两个按钮都在窗口里的卡片上，
	// 用户点「立即更新」之后同一张卡片原地变成下载进度。
	ShowUpdateConfirm(probe, DisplayVersion(current));
}

void MainWindow::SelectPage(Page target)
{
	if (target == Page::Injection && currentWorker)
		customInjectList = currentWorker->GetCustomInjectedList();
	if (page == target) return;
	page = target;
	// 赞助者页每次进来都取一次名单：不做本地缓存，看到的就是服务器当前值。
	if (target == Page::Sponsors) OpenSponsorsPage();
	if (target == Page::Notice) EnterNoticePage();
	if (target == Page::Chat) EnterChatPage();
	if (target == Page::Market) EnterMarketPage();
	// 交流群页：日志只在进页面时取一次，已有结果就不重复请求。
	if (target == Page::Community) {
		focusTarget = -1;
		hoverTarget = -1;
		StartChangelogFetch(false);
	}
	// 驱动管理页：首次进入自动扫一次，结果留着后面复用，要刷新点页面上的按钮。
	if (target == Page::DriverMgr) {
		if (!dmUnloadRunning && !dmForceRunning) {
			dmActionStatus.clear();
			dmActionFailed = false;
		}
		StartDriverScan(false);
	}
	// 网络页里有真实的子窗口（教师端宿主），高级配置页里有原生热键控件，
	// 聊天室页有原生输入框：这些 HWND 不会跟着自绘内容一起平移，这几页跳过入场位移。
	pageMotion = (target == Page::Network || target == Page::Advanced ||
		target == Page::Chat || target == Page::Market) ? 1.0 : 0.0;
	pressTarget = -1;
	EnsureAnimationTimer();
	LayoutEmbeddedWindows();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::LayoutEmbeddedWindows()
{
	if (!_hWnd) return;
	LayoutNetworkControls();
	LayoutAdvancedControls();
	PositionChatEdits();
	PositionMarketEdits();
}

void MainWindow::CreateAdvancedControls()
{
	HINSTANCE instance = JTAppGetInstanceDirect();
	// 两个快捷键框已经改成自绘（见 PaintAdvanced / HandleHotkeyKey），
	// 原生 HOTKEY 控件会画自己的直角黑边，和圆角风格冲突，这里不再创建。
	advancedControls[2] = CreateWindowExW(0, L"EDIT", L"3100",
		WS_CHILD | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL | ES_CENTER, 0, 0, 10, 10, _hWnd,
		reinterpret_cast<HMENU>(IDC_ADV_INTERVAL), instance, nullptr);
	for (HWND control : advancedControls) {
		if (control) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	}
	LoadAdvancedSettings();
	LayoutAdvancedControls();
}

void MainWindow::LayoutAdvancedControls()
{
	if (!advancedControls[2]) return;
	RECT client{};
	GetClientRect(_hWnd, &client);
	const bool showCompat = page == Page::Advanced && advancedTab == 1;
	// 和 PaintAdvanced 用同一组公式（逻辑像素）；输入框缩进圆角框内 4px。
	MoveWindow(advancedControls[2], ToPhysical(ToLogical(client.right) - 238), ToPhysical(286),
		ToPhysical(182), ToPhysical(30), TRUE);
	ShowWindow(advancedControls[2], showCompat ? SW_SHOW : SW_HIDE);
}

void MainWindow::SetHotkeyValue(int index, int value)
{
	if (index == 0) hotkeyFakeFullValue = value;
	else hotkeyShowHideValue = value;
}

void MainWindow::HandleHotkeyKey(UINT virtualKey)
{
	if (hotkeyCaptureIndex < 0) return;
	const int index = hotkeyCaptureIndex;
	if (virtualKey == VK_ESCAPE) {
		SetHotkeyValue(index, 0);
		hotkeyCaptureIndex = -1;
		ShowFastTip(L"\u5df2\u6e05\u9664\u8be5\u5feb\u6377\u952e");
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	// 只按下修饰键不算一个组合，继续等主键；IME 的 ProcessKey 也忽略。
	if (virtualKey == VK_SHIFT || virtualKey == VK_CONTROL || virtualKey == VK_MENU ||
		virtualKey == VK_LSHIFT || virtualKey == VK_RSHIFT || virtualKey == VK_LCONTROL ||
		virtualKey == VK_RCONTROL || virtualKey == VK_LMENU || virtualKey == VK_RMENU ||
		virtualKey == VK_LWIN || virtualKey == VK_RWIN || virtualKey == VK_PROCESSKEY) {
		return;
	}
	int mods = 0;
	if (GetKeyState(VK_SHIFT) & 0x8000) mods |= 0x01;
	if (GetKeyState(VK_CONTROL) & 0x8000) mods |= 0x02;
	if (GetKeyState(VK_MENU) & 0x8000) mods |= 0x04;
	const int value = (mods << 8) | static_cast<int>(virtualKey & 0xFF);
	SetHotkeyValue(index, value);
	hotkeyCaptureIndex = -1;
	const std::wstring message = L"\u5feb\u6377\u952e\u5df2\u8bbe\u4e3a " + HotkeyDisplayText(value);
	ShowFastTip(message.c_str());
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::LoadAdvancedSettings()
{
	auto settings = JTAppGetSettingsDirect();
	advDisableDriver = settings->GetSettingBool(L"DisableDriver", false);
	advSelfProtect = settings->GetSettingBool(L"SelfProtect", true);
	// The hook consumes AutoForceKill; BandAllRunOp is a separate protection-policy flag.
	advAutoForceKill = settings->GetSettingBool(L"AutoForceKill", false);
	advStrictWindow = settings->GetSettingBool(L"AutoIncludeFullWindow", false);
	advHideOutput = settings->GetSettingBool(L"DoNotShowVirusWindow", true);
	advHideTaskbar = settings->GetSettingBool(L"DoNotShowTrayIcon", false);
	advController = currentWorker ? currentWorker->Running() : true;
	// 换了一个键，不是为了改名：老版本每次保存配置都把 AlwaysCheckUpdate=false
	// 写进 ini，沿用旧键的话所有升级上来的机器都还是关着，改动等于没做。
	// 新键不存在时取默认值 true，装过老版本的机器也变成默认检查。
	advAlwaysUpdate = settings->GetSettingBool(L"CheckUpdateOnStart", true);
	advForceCurrentDir = settings->GetSettingBool(L"ForceInstallInCurrentDir", false);
	advDisableWatchdog = settings->GetSettingBool(L"ForceDisableWatchDog", false);
	advInjectMaster = settings->GetSettingBool(L"InjectMasterHelper", false);
	advInject64 = settings->GetSettingBool(L"InjectProcHelper64", false);
	hotkeyFakeFullValue = settings->GetSettingInt(L"HotKeyFakeFull", 1606);
	hotkeyShowHideValue = settings->GetSettingInt(L"HotKeyShowHide", 1604);
	auto killMode = settings->GetSettingStrPtr(L"KillProcess", L"NtTerminateProcess");
	advancedKillMode = *killMode == L"TerminateProcess" ? 0 : (*killMode == L"KernelMode" ? 2 : 1);
	FreeStringPtr(killMode);
	auto injectMode = settings->GetSettingStrPtr(L"InjectMode", L"RemoteThread");
	advancedInjectMode = *injectMode == L"HookDllStub" ? 1 : 0;
	FreeStringPtr(injectMode);
	auto interval = settings->GetSettingStrPtr(L"CKInterval", L"3100");
	SetWindowTextW(advancedControls[2], interval->c_str());
	FreeStringPtr(interval);
}

void MainWindow::SaveAdvancedSettings()
{
	auto settings = JTAppGetSettingsDirect();
	// These are startup settings, but they must be persisted on both x86 and x64.
	settings->SetSettingBool(L"DisableDriver", advDisableDriver);
	settings->SetSettingBool(L"SelfProtect", advSelfProtect);
	settings->SetSettingBool(L"AutoForceKill", advAutoForceKill);
	settings->SetSettingBool(L"AutoIncludeFullWindow", advStrictWindow);
	settings->SetSettingBool(L"DoNotShowVirusWindow", advHideOutput);
	settings->SetSettingBool(L"DoNotShowTrayIcon", advHideTaskbar);
	settings->SetSettingBool(L"CheckUpdateOnStart", advAlwaysUpdate);
	settings->SetSettingBool(L"ForceInstallInCurrentDir", advForceCurrentDir);
	settings->SetSettingBool(L"ForceDisableWatchDog", advDisableWatchdog);
	settings->SetSettingBool(L"InjectMasterHelper", advInjectMaster);
	settings->SetSettingBool(L"InjectProcHelper64", advInject64);
	// Apply driver/self-protection switches immediately instead of leaving the
	// already-running process on its previous startup state.
	JTAppRunOperationDirect(AppOperationForceLoadDriver);
	settings->SetSettingInt(L"HotKeyFakeFull", hotkeyFakeFullValue);
	settings->SetSettingInt(L"HotKeyShowHide", hotkeyShowHideValue);
	settings->SetSettingStr(L"KillProcess", advancedKillMode == 0 ? L"TerminateProcess" : advancedKillMode == 2 ? L"KernelMode" : L"NtTerminateProcess");
	settings->SetSettingStr(L"InjectMode", advancedInjectMode == 1 ? L"HookDllStub" : L"RemoteThread");
	wchar_t intervalText[16]{};
	GetWindowTextW(advancedControls[2], intervalText, _countof(intervalText));
	int interval = _wtoi(intervalText);
	if (interval < 1000 || interval > 10000) { interval = 3100; SetWindowTextW(advancedControls[2], L"3100"); }
	wchar_t normalized[16]{};
	swprintf_s(normalized, L"%d", interval);
	settings->SetSettingStr(L"CKInterval", normalized);
	if (currentWorker) {
		if (currentWorker) {
			if (advController && !currentWorker->Running()) currentWorker->Start();
			else if (!advController && currentWorker->Running()) currentWorker->Stop();
			currentWorker->InitSettings();
		}
	}
	if (setDoNotShowTrayIcon != advHideTaskbar) {
		setDoNotShowTrayIcon = advHideTaskbar;
		if (setDoNotShowTrayIcon) {
			Shell_NotifyIconW(NIM_DELETE, &nid);
			trayIconRegistered = false;
		}
		else CreateTrayIcon();
	}
	LoadSettings();
	ShowFastTip(L"\u9ad8\u7ea7\u8bbe\u7f6e\u5df2\u4fdd\u5b58");
}

void MainWindow::CreateNetworkControls()
{
	controlSurfaceBrush = CreateSolidBrush(darkMode ? RGB(38, 45, 42) : RGB(255, 255, 255));
	advancedFieldBrush = CreateSolidBrush(darkMode ? RGB(26, 33, 30) : RGB(255, 255, 255));
	processPickerFieldBrush = CreateSolidBrush(darkMode ? RGB(26, 33, 30) : RGB(255, 255, 255));
	// 像素高度必须跟着当前 DPI 走：RebuildControlFont 只在 WM_DPICHANGED 里调用，
	// 首帧若还是写死 -14，150% 下原生控件里的字会明显比周边自绘文字小一圈。
	controlFont = CreateFontW(-ToPhysical(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
		DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
	auto make = [this](int index, LPCWSTR cls, LPCWSTR text, DWORD style, int id, DWORD exStyle = 0) {
		networkControls[index] = CreateWindowExW(exStyle, cls, text, WS_CHILD | style,
			0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), JTAppGetInstanceDirect(), nullptr);
		SendMessageW(networkControls[index], WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
		if (style & BS_OWNERDRAW) EnableNativeButtonHover(networkControls[index]);
	};
	make(0, L"STATIC", L"\u76ee\u6807 IP", SS_LEFT, 0);
	make(1, L"EDIT", L"127.0.0.1", ES_AUTOHSCROLL | WS_TABSTOP, IDC_NET_IP);
	make(2, L"STATIC", L"\u7aef\u53e3", SS_LEFT, 0);
	make(3, L"EDIT", L"4705", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, IDC_NET_PORT);
	make(4, L"BUTTON", L"\u68c0\u6d4b\u7aef\u53e3", BS_OWNERDRAW | WS_TABSTOP, IDC_NET_DETECT_PORT);
	make(5, L"STATIC", L"\u6d88\u606f\u5185\u5bb9", SS_LEFT, 0);
	make(6, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_NET_MESSAGE);
	make(7, L"BUTTON", L"\u53d1\u9001\u6d88\u606f", BS_OWNERDRAW | WS_TABSTOP, IDC_NET_SEND_MESSAGE);
	make(8, L"STATIC", L"\u8fdc\u7a0b\u547d\u4ee4", SS_LEFT, 0);
	make(9, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_NET_COMMAND);
	make(10, L"BUTTON", L"\u6267\u884c\u547d\u4ee4", BS_OWNERDRAW | WS_TABSTOP, IDC_NET_SEND_COMMAND);
	make(11, L"BUTTON", L"\u626b\u63cf\u5c40\u57df\u7f51", BS_OWNERDRAW | WS_TABSTOP, IDC_NET_SCAN);
	make(12, L"BUTTON", L"\u5173\u673a", BS_OWNERDRAW | WS_TABSTOP, IDC_NET_SHUTDOWN);
	make(13, L"BUTTON", L"\u91cd\u542f", BS_OWNERDRAW | WS_TABSTOP, IDC_NET_REBOOT);
	make(14, L"LISTBOX", L"", LBS_NOINTEGRALHEIGHT | WS_VSCROLL | WS_TABSTOP, IDC_NET_RESULTS);
	teacherHostWindow = CreateWindowExW(WS_EX_CLIENTEDGE, L"STATIC", L"",
		WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0, 10, 10, _hWnd,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_NET_TEACHER + 1)), JTAppGetInstanceDirect(), nullptr);
	teacherLaunchButton = CreateWindowExW(0, L"BUTTON", L"\u542f\u52a8\u6559\u5e08\u670d\u52a1",
		WS_CHILD | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, _hWnd,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_NET_TEACHER)), JTAppGetInstanceDirect(), nullptr);
	SendMessageW(teacherLaunchButton, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	EnableNativeButtonHover(teacherLaunchButton);
	teacherRefreshButton = CreateWindowExW(0, L"BUTTON", L"\u5237\u65b0\u5217\u8868", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
		0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TEACHER_REFRESH)), JTAppGetInstanceDirect(), nullptr);
	teacherViewButton = CreateWindowExW(0, L"BUTTON", L"\u5b9e\u65f6\u753b\u9762", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
		0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TEACHER_VIEW)), JTAppGetInstanceDirect(), nullptr);
	// LBS_NOTIFY 不能省：没有它 LBN_SELCHANGE 根本不会发，点选学生后
	// selected_ip 一直是旧值，「实时画面」要等下一次刷新列表才跟上。
	teacherStudentList = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
		WS_CHILD | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL,
		0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TEACHER_STUDENTS)), JTAppGetInstanceDirect(), nullptr);
	teacherChatInput = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"\u8bf7\u8ba4\u771f\u542c\u8bfe", WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL,
		0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TEACHER_CHAT_INPUT)), JTAppGetInstanceDirect(), nullptr);
	teacherChatButton = CreateWindowExW(0, L"BUTTON", L"\u53d1\u9001\u804a\u5929", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
		0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TEACHER_CHAT_SEND)), JTAppGetInstanceDirect(), nullptr);
	teacherBlackButton = CreateWindowExW(0, L"BUTTON", L"\u9ed1\u5c4f 10 \u79d2", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
		0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TEACHER_BLACK)), JTAppGetInstanceDirect(), nullptr);
	teacherUnlockButton = CreateWindowExW(0, L"BUTTON", L"\u89e3\u9501", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
		0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TEACHER_UNLOCK)), JTAppGetInstanceDirect(), nullptr);
	teacherShutdownButton = CreateWindowExW(0, L"BUTTON", L"\u5173\u673a", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
		0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TEACHER_SHUTDOWN)), JTAppGetInstanceDirect(), nullptr);
	teacherRebootButton = CreateWindowExW(0, L"BUTTON", L"\u91cd\u542f", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
		0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TEACHER_REBOOT)), JTAppGetInstanceDirect(), nullptr);
	for (HWND control : { teacherRefreshButton, teacherViewButton, teacherStudentList, teacherChatInput, teacherChatButton, teacherBlackButton,
		teacherUnlockButton, teacherShutdownButton, teacherRebootButton })
		SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	for (HWND button : { teacherRefreshButton, teacherViewButton, teacherChatButton, teacherBlackButton,
		teacherUnlockButton, teacherShutdownButton, teacherRebootButton })
		EnableNativeButtonHover(button);
	SendMessageW(teacherChatInput, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(10, 10));
	for (int index : { 1, 3, 6, 9 })
		SendMessageW(networkControls[index], EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(10, 10));
	if (JyUdpAttack::currentJyUdpAttack)
		JyUdpAttack::currentJyUdpAttack->sendResultReceivehWnd = _hWnd;
	LayoutNetworkControls();
}

void MainWindow::LayoutNetworkControls()
{
	if (!networkControls[0]) return;
	RECT client{};
	GetClientRect(_hWnd, &client);
	// 公式按逻辑像素算，MoveWindow 之前再换成物理像素。
	const int clientWidth = ToLogical(client.right);
	const int clientHeight = ToLogical(client.bottom);
	const bool visible = false;
	const int x = 280;
	const int y = 185;
	const int w = clientWidth > 308 ? static_cast<int>(clientWidth - 308) : 596;
	const int fieldW = std::max(174, w - 422);
	auto place = [&](int index, int px, int py, int pw, int ph) {
		MoveWindow(networkControls[index], ToPhysical(px), ToPhysical(py), ToPhysical(pw), ToPhysical(ph), TRUE);
		ShowWindow(networkControls[index], visible ? SW_SHOW : SW_HIDE);
	};
	for (int index : { 0, 2, 5, 8 }) ShowWindow(networkControls[index], SW_HIDE);
	place(1, x + 74, y, fieldW, 30);
	place(3, x + 136 + fieldW, y, 72, 30);
	place(4, x + 218 + fieldW, y - 2, 104, 34);
	place(6, x + 74, y + 75, w - 184, 30);
	place(7, x + w - 100, y + 73, 100, 34);
	place(9, x + 74, y + 141, w - 184, 30);
	place(10, x + w - 100, y + 139, 100, 34);
	place(11, x, y + 199, 126, 36);
	place(12, x + 136, y + 199, 84, 36);
	place(13, x + 230, y + 199, 84, 36);
	place(14, x, y + 291, w, std::max(72, clientHeight - y - 319));
	LayoutTeacherControls();
}

void MainWindow::LayoutTeacherControls()
{
	if (!teacherLaunchButton) return;
	{
	RECT client{};
	GetClientRect(_hWnd, &client);
	const int clientWidth = ToLogical(client.right);
	const int clientHeight = ToLogical(client.bottom);
	const bool visible = page == Page::Network;
	const int hostX = 264;
	const int hostY = 170;
	const int hostW = std::max(560, clientWidth - hostX - 24);
	const int hostH = std::max(320, clientHeight - hostY - 24);
	if (teacherHostWindow) {
		MoveWindow(teacherHostWindow, ToPhysical(hostX), ToPhysical(hostY), ToPhysical(hostW), ToPhysical(hostH), TRUE);
		// 只在真正嵌入原教师端窗口时才显示宿主框。没有嵌入时它是一个空的
		// WS_EX_CLIENTEDGE STATIC，会盖住 PaintNetwork 画好的圆角卡片。
		const bool hostVisible = visible && teacherChildWindow != nullptr && IsWindow(teacherChildWindow);
		ShowWindow(teacherHostWindow, hostVisible ? SW_SHOW : SW_HIDE);
	}
	MoveWindow(teacherLaunchButton, ToPhysical(hostX), ToPhysical(120), ToPhysical(144), ToPhysical(34), TRUE);
	ShowWindow(teacherLaunchButton, visible ? SW_SHOW : SW_HIDE);
	for (HWND control : { teacherRefreshButton, teacherViewButton, teacherStudentList, teacherChatInput, teacherChatButton,
		teacherBlackButton, teacherUnlockButton, teacherShutdownButton, teacherRebootButton })
		if (control) ShowWindow(control, SW_HIDE);
	LayoutEmbeddedTeacherGui();
	return;
	}
	RECT client{};
	GetClientRect(_hWnd, &client);
	const bool visible = page == Page::Network;
	const int left = 280;
	const int top = 184;
	const int right = std::max(left + 520, static_cast<int>(client.right) - 28);
	const int listRight = left + std::min(520, std::max(420, (right - left) * 46 / 100));
	const int listBottom = std::max(top + 240, static_cast<int>(client.bottom) - 36);
	auto show = [visible](HWND window, int x, int y, int w, int h) {
		if (!window) return;
		MoveWindow(window, x, y, w, h, TRUE);
		ShowWindow(window, visible ? SW_SHOW : SW_HIDE);
	};
	show(teacherLaunchButton, left, 120, 170, 34);
	show(teacherRefreshButton, left + 182, 120, 120, 34);
	show(teacherViewButton, left + 314, 120, 120, 34);
	show(teacherStudentList, left, top + 48, listRight - left, listBottom - top - 48);
	const int actionLeft = listRight + 28;
	const int actionWidth = std::max(300, right - actionLeft);
	show(teacherChatInput, actionLeft, top + 52, actionWidth - 116, 32);
	show(teacherChatButton, actionLeft + actionWidth - 108, top + 50, 108, 36);
	show(teacherBlackButton, actionLeft, top + 106, 126, 36);
	show(teacherUnlockButton, actionLeft + 138, top + 106, 100, 36);
	show(teacherShutdownButton, actionLeft, top + 162, 100, 36);
	show(teacherRebootButton, actionLeft + 112, top + 162, 100, 36);
	const auto viewState = teacherBackend && teacherBackend->running && !teacherBackend->selected_ip.empty()
		? teacherBackend->service.remoteViewState(teacherBackend->selected_ip) : jiyu::RemoteViewState{};
	if (teacherViewButton) SetWindowTextW(teacherViewButton, viewState.active ? L"\u505c\u6b62\u753b\u9762" : L"\u5b9e\u65f6\u753b\u9762");
}

static std::wstring teacherUtf8ToWide(const std::string& text)
{
	if (text.empty()) return {};
	const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
	std::wstring result(static_cast<size_t>(std::max(0, size)), L'\0');
	if (size > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
	return result;
}

static std::string teacherWideToUtf8(const std::wstring& text)
{
	if (text.empty()) return {};
	const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
	std::string result(static_cast<size_t>(std::max(0, size)), '\0');
	if (size > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
	return result;
}

void MainWindow::StartTeacherService()
{
	if (!teacherBackend) teacherBackend = std::make_unique<TeacherBackend>();
	if (teacherBackend->running) {
		StopTeacherService();
		return;
	}
	teacherBackend->options.preview_dir = std::filesystem::current_path() / "teacher_remote_view";
	teacherBackend->options.teacher_name = "1";
	teacherBackend->options.channel = 1;
	teacherBackend->options.tcp_mode = 1;
	teacherBackend->options.tcp_port = 4806;
	teacherBackend->options.remote_control_enabled = true;
	std::string error;
	if (!teacherBackend->service.start(teacherBackend->options, &error)) {
		const auto message = teacherUtf8ToWide(error.empty() ? "teacher service start failed" : error);
		AppendNetworkResult(message.c_str());
		return;
	}
	teacherBackend->running = true;
	SetWindowTextW(teacherLaunchButton, L"\u505c\u6b62\u6559\u5e08\u670d\u52a1");
	AppendNetworkResult(L"\u6559\u5e08\u670d\u52a1\u5df2\u542f\u52a8\uff0c\u6b63\u5728\u53d1\u73b0\u5b66\u751f");
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::StopTeacherService()
{
	if (!teacherBackend) return;
	if (teacherBackend->running) teacherBackend->service.stop();
	teacherBackend->running = false;
	teacherBackend->students.clear();
	teacherBackend->list_signature.clear();
	teacherDisplayedIps.clear();
	teacherBackend->selected_ip.clear();
	teacherBackend->latest_preview.clear();
	teacherBackend->displayed_preview.clear();
	teacherBackend->preview_bitmap.reset();
	teacherBackend->remote_bitmap.reset();
	teacherBackend->remote_ip.clear();
	teacherBackend->remote_sequence = 0;
	if (teacherLaunchButton) SetWindowTextW(teacherLaunchButton, L"\u542f\u52a8\u6559\u5e08\u670d\u52a1");
}

void MainWindow::PollTeacherService()
{
	if (!teacherBackend || !teacherBackend->running) return;
	bool visualChanged = false;
	const int oldSelected = teacherStudentList ? static_cast<int>(SendMessageW(teacherStudentList, LB_GETCURSEL, 0, 0)) : -1;
	teacherBackend->students = teacherBackend->service.studentsSnapshot();
	std::string listSignature;
	for (const auto& student : teacherBackend->students) {
		listSignature += student.ip;
		listSignature.push_back('|');
		listSignature += student.logged_in ? "1" : "0";
		listSignature.push_back('|');
		listSignature += student.preview_status;
		listSignature.push_back('|');
		listSignature += student.fixed_preview.u8string();
		listSignature.push_back('\n');
	}
	if (teacherStudentList) {
		if (listSignature != teacherBackend->list_signature) {
			SendMessageW(teacherStudentList, LB_RESETCONTENT, 0, 0);
			teacherDisplayedIps.clear();
			for (const auto& student : teacherBackend->students) {
				std::string line = student.ip + (student.logged_in ? "  | online | " : "  | seen | ") + student.preview_status;
				const auto wide = teacherUtf8ToWide(line);
				SendMessageW(teacherStudentList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide.c_str()));
				teacherDisplayedIps.push_back(student.ip);
			}
			teacherBackend->list_signature = listSignature;
			visualChanged = true;
		}
		if (oldSelected >= 0 && oldSelected < static_cast<int>(teacherDisplayedIps.size()))
			SendMessageW(teacherStudentList, LB_SETCURSEL, oldSelected, 0);
	}
	const int selected = teacherStudentList ? static_cast<int>(SendMessageW(teacherStudentList, LB_GETCURSEL, 0, 0)) : -1;
	const std::string previousIp = teacherBackend->selected_ip;
	teacherBackend->selected_ip = selected >= 0 && selected < static_cast<int>(teacherDisplayedIps.size()) ? teacherDisplayedIps[static_cast<size_t>(selected)] : std::string{};
	if (teacherBackend->selected_ip != previousIp) {
		teacherBackend->latest_preview.clear();
		teacherBackend->displayed_preview.clear();
		teacherBackend->preview_bitmap.reset();
		teacherBackend->remote_bitmap.reset();
		teacherBackend->remote_sequence = 0;
		visualChanged = true;
	}
	if (!teacherBackend->selected_ip.empty()) {
		for (const auto& student : teacherBackend->students) {
			if (student.ip == teacherBackend->selected_ip && !student.fixed_preview.empty()) {
				teacherBackend->latest_preview = student.fixed_preview;
				break;
			}
		}
	}
	for (const auto& event : teacherBackend->service.drainEvents()) {
		if (!event.fixed_preview_path.empty()) teacherBackend->latest_preview = event.fixed_preview_path;
		const auto wide = teacherUtf8ToWide(event.level + " " + event.message);
		AppendNetworkResult(wide.c_str());
		visualChanged = true;
	}
	teacherBackend->remote_frames = teacherBackend->service.drainRemoteFrames();
	for (const auto& frame : teacherBackend->remote_frames) {
		if (frame.student_ip == teacherBackend->selected_ip && frame.sequence != teacherBackend->remote_sequence) {
			teacherBackend->remote_bitmap = TeacherBitmapFromFrame(frame);
			teacherBackend->remote_ip = frame.student_ip;
			teacherBackend->remote_sequence = frame.sequence;
			visualChanged = true;
		}
	}
	if (visualChanged) {
		LayoutTeacherControls();
		InvalidateRect(_hWnd, nullptr, FALSE);
	}
}

void MainWindow::HandleTeacherCommand(int command)
{
	if (command == IDC_NET_TEACHER) { StartTeacherService(); return; }
	if (!teacherBackend || !teacherBackend->running) {
		AppendNetworkResult(L"\u8bf7\u5148\u542f\u52a8\u6559\u5e08\u670d\u52a1");
		return;
	}
	if (command == IDC_TEACHER_REFRESH) { teacherBackend->service.requestPreviewAll(); return; }
	const int selected = teacherStudentList ? static_cast<int>(SendMessageW(teacherStudentList, LB_GETCURSEL, 0, 0)) : -1;
	if (selected < 0 || selected >= static_cast<int>(teacherDisplayedIps.size())) {
		AppendNetworkResult(L"\u8bf7\u5148\u5728\u5b66\u751f\u5217\u8868\u4e2d\u9009\u62e9\u8bbe\u5907");
		return;
	}
	const std::string ip = teacherDisplayedIps[static_cast<size_t>(selected)];
	teacherBackend->selected_ip = ip;
	if (command == IDC_TEACHER_VIEW) {
		const auto state = teacherBackend->service.remoteViewState(ip);
		if (state.active) {
			teacherBackend->service.stopRemoteView(ip);
			teacherBackend->remote_bitmap.reset();
			AppendNetworkResult(L"\u5df2\u505c\u6b62\u5b9e\u65f6\u753b\u9762");
		}
		else {
			std::string error;
			if (!teacherBackend->service.startRemoteView(ip, teacherBackend->options.tcp_port, &error))
				AppendNetworkResult(teacherUtf8ToWide(error.empty() ? "remote view start failed" : error).c_str());
			else AppendNetworkResult(L"\u5df2\u8bf7\u6c42\u5b9e\u65f6\u753b\u9762");
		}
		LayoutTeacherControls();
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (command == IDC_TEACHER_CHAT_SEND) {
		wchar_t buffer[512]{};
		GetWindowTextW(teacherChatInput, buffer, _countof(buffer));
		teacherBackend->service.sendChat(ip, teacherWideToUtf8(buffer));
	} else if (command == IDC_TEACHER_BLACK) {
		teacherBackend->service.sendBlackscreen(ip, true, 10, "\u8bf7\u8ba4\u771f\u542c\u8bfe");
	} else if (command == IDC_TEACHER_UNLOCK) {
		teacherBackend->service.sendUnlock(ip);
	} else if (command == IDC_TEACHER_SHUTDOWN || command == IDC_TEACHER_REBOOT) {
		teacherBackend->service.sendShutdown(ip, command == IDC_TEACHER_REBOOT, 0, true, "\u8bf7\u4fdd\u5b58\u4f5c\u4e1a");
	}
}

void MainWindow::LayoutEmbeddedTeacherGui()
{
	if (!teacherChildWindow || !teacherHostWindow) return;
	RECT client{};
	GetClientRect(teacherHostWindow, &client);
	const int width = std::max(1L, client.right - client.left);
	const int height = std::max(1L, client.bottom - client.top);
	// 子窗口属于 JiYuTeacherGui 进程：对它的 SetWindowPos/ShowWindow 如果走同步
	// 发送，教师端那一下不应答就会把我们的 UI 线程一起拖住。尺寸没变就不发，
	// 要发也带 SWP_ASYNCWINDOWPOS 让系统改成投递。
	POINT origin{ 0, 0 };
	ClientToScreen(teacherHostWindow, &origin);
	RECT current{};
	const bool sameGeometry = GetWindowRect(teacherChildWindow, &current) &&
		current.left == origin.x && current.top == origin.y &&
		current.right - current.left == width && current.bottom - current.top == height;
	if (!sameGeometry) {
		SetWindowPos(teacherChildWindow, HWND_TOP, 0, 0, width, height,
			SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
	}
	// 宿主框默认是隐藏的（见 LayoutTeacherControls），嵌入成功后要显式打开，
	// 且只在网络页打开，避免轮询把它在别的页面上又翻出来。
	if (page == Page::Network) ShowWindow(teacherHostWindow, SW_SHOW);
}

bool MainWindow::AttachEmbeddedTeacherGui()
{
	if (!teacherProcess || !teacherProcessId || !teacherHostWindow) return false;
	if (!teacherChildWindow || !IsWindow(teacherChildWindow)) {
		TeacherWindowSearch search{ teacherProcessId, nullptr };
		EnumWindows(FindTeacherWindow, reinterpret_cast<LPARAM>(&search));
		teacherChildWindow = search.window ? search.window : search.fallback;
	}
	if (!teacherChildWindow) return false;

	LONG_PTR style = GetWindowLongPtrW(teacherChildWindow, GWL_STYLE);
	style &= ~(WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX |
		WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER);
	style |= WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
	SetWindowLongPtrW(teacherChildWindow, GWL_STYLE, style);

	LONG_PTR exStyle = GetWindowLongPtrW(teacherChildWindow, GWL_EXSTYLE);
	exStyle &= ~(WS_EX_APPWINDOW | WS_EX_TOOLWINDOW);
	exStyle |= WS_EX_CONTROLPARENT;
	SetWindowLongPtrW(teacherChildWindow, GWL_EXSTYLE, exStyle);

	SetLastError(ERROR_SUCCESS);
	SetParent(teacherChildWindow, teacherHostWindow);
	if (GetParent(teacherChildWindow) != teacherHostWindow) {
		const DWORD error = GetLastError();
		if (currentLogger)
			currentLogger->LogWarn(L"教师端挂接失败 hwnd=%p err=%lu", teacherChildWindow, error);
		teacherChildWindow = nullptr;
		return false;
	}
	// 同理：换完样式后的位置刷新和显示都投递出去，不等教师端线程应答。
	SetWindowPos(teacherChildWindow, HWND_TOP, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS);
	ShowWindowAsync(teacherChildWindow, SW_SHOW);
	if (currentLogger) {
		wchar_t className[64]{};
		GetClassNameW(teacherChildWindow, className, _countof(className));
		RECT rect{};
		GetWindowRect(teacherChildWindow, &rect);
		currentLogger->LogInfo(L"教师端已嵌入 hwnd=%p class=%s rect=%ld,%ld %ldx%ld",
			teacherChildWindow, className, rect.left, rect.top,
			rect.right - rect.left, rect.bottom - rect.top);
	}
	SetWindowTextW(teacherLaunchButton, L"关闭教师端");
	teacherLaunchPending = false;
	teacherStandalone = false;
	teacherLaunchDeadline = 0;
	LayoutEmbeddedTeacherGui();
	AppendNetworkResult(L"\u6559\u5e08\u7aef\u5df2\u5d4c\u5165\u5230\u7f51\u7edc\u5de5\u5177");
	InvalidateRect(_hWnd, nullptr, FALSE);
	return true;
}

void MainWindow::LaunchEmbeddedTeacherGui()
{
	if (teacherProcess) {
		StopEmbeddedTeacherGui();
		return;
	}
	// 启动线程还在路上：重复点击不排队，按钮上已经写着「正在启动教师端」。
	if (g_teacherLaunchInProgress) return;

	auto* context = new (std::nothrow) TeacherLaunchContext();
	if (!context) {
		AppendNetworkResult(L"启动教师端失败：内存不足");
		return;
	}
	context->window = _hWnd;
	// 释放内嵌文件（比对 2 MB 资源 + 写盘）和 CreateProcess 都在后台线程里做；
	// UI 线程这一下只负责把按钮切成「正在启动」并马上返回，页面照常响应。
	g_teacherLaunchInProgress = true;
	if (teacherLaunchButton) SetWindowTextW(teacherLaunchButton, L"正在启动教师端");
	AppendNetworkResult(L"正在启动教师端…");
	InvalidateRect(_hWnd, nullptr, FALSE);
	HANDLE thread = CreateThread(nullptr, 0, TeacherLaunchThread, context, 0, nullptr);
	if (thread) {
		CloseHandle(thread);
		return;
	}
	// 连线程都起不来（资源耗尽）：把状态原样退回去，别让按钮停在「正在启动」。
	g_teacherLaunchInProgress = false;
	if (teacherLaunchButton) SetWindowTextW(teacherLaunchButton, L"启动教师端");
	AppendNetworkResult(L"启动教师端失败：无法创建后台线程");
	delete context;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

// 启动线程把结果投回 UI 线程（WM_TEACHER_LAUNCH_DONE）。这里只做接管进程、
// 写日志、挂窗口，全是本进程内的轻量操作；等窗口出现交给 200 ms 轮询。
void MainWindow::FinishEmbeddedTeacherLaunch(TeacherLaunchContext& context)
{
	g_teacherLaunchInProgress = false;
	if (!context.created) {
		if (teacherLaunchButton) SetWindowTextW(teacherLaunchButton, L"启动教师端");
		if (!context.failure.empty()) {
			const std::wstring detail = L"教师端程序没有释放出来。\n\n" + context.failure;
			if (currentLogger) currentLogger->LogError2(L"启动教师端失败：%s", context.failure.c_str());
			ShowAppAlert(L"网络工具", detail);
		} else {
			if (currentLogger)
				currentLogger->LogError2(L"启动教师端失败 path=%s err=%lu",
					context.executable.c_str(), context.error);
			wchar_t detail[1024]{};
			swprintf_s(detail, L"启动教师端失败，请检查 TeacherEndpoint 文件和依赖库。\n\n%s\n错误码 %lu",
				context.executable.c_str(), context.error);
			ShowAppAlert(L"网络工具", detail);
		}
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (currentLogger) {
		currentLogger->LogInfo(L"启动教师端 path=%s", context.executable.c_str());
		if (context.hasFileInfo) {
			currentLogger->LogInfo(L"教师端文件 size=%llu written=%08lX%08lX",
				context.fileSize, context.writtenHigh, context.writtenLow);
		}
		currentLogger->LogInfo(L"教师端进程已启动 pid=%lu waitexpect=10000ms", context.processId);
	}
	teacherProcess = context.process;
	context.process = nullptr;
	teacherProcessId = context.processId;
	teacherLaunchPending = true;
	teacherLaunchDeadline = GetTickCount64() + 10000;
	teacherWindowDumpAt = 0;
	teacherLaunchTick = GetTickCount64();
	teacherCrashExplained = false;
	g_teacherStopRequested = false;
	g_teacherStopDeadline = 0;
	if (teacherLaunchButton) SetWindowTextW(teacherLaunchButton, L"取消启动");
	AppendNetworkResult(L"教师端进程已启动，正在等待窗口…");
	InvalidateRect(_hWnd, nullptr, FALSE);
	// 不在这里 WaitForInputIdle：新进程还在加载 DLL 时干等只会把 UI 拖住，
	// 窗口由 PollEmbeddedTeacherGui 在后续定时器 tick 里接回来。
	AttachEmbeddedTeacherGui();
}

void MainWindow::EnterStandaloneTeacherGui()
{
	teacherLaunchPending = false;
	teacherLaunchDeadline = 0;
	teacherStandalone = true;
	TeacherStandaloneSearch search{ teacherProcessId, nullptr, nullptr };
	EnumWindows(FindStandaloneTeacherWindow, reinterpret_cast<LPARAM>(&search));
	HWND target = search.console ? search.console : search.other;
	if (target) {
		ShowWindow(target, SW_SHOW);
		SetForegroundWindow(target);
	}
	if (currentLogger) {
		wchar_t className[64]{};
		if (target) GetClassNameW(target, className, _countof(className));
		currentLogger->LogInfo(L"教师端独立运行 pid=%lu target=%p class=%s",
			teacherProcessId, target, target ? className : L"-");
	}
	if (teacherLaunchButton) SetWindowTextW(teacherLaunchButton, L"关闭教师端");
	if (!target) {
		// 进程活着但一个窗口都没有。缺 64 位 VC++ 运行库、被杀软拦在半路、
		// 或者这个版本本来就只有控制台而控制台被别的策略吞掉，都会长这样。
		// 一句话告诉用户 pid 和该怎么办，别再让它静默地什么都不发生。
		wchar_t detail[512]{};
		swprintf_s(detail,
			L"教师端进程（pid %lu）在运行，但没有创建任何窗口。\n\n"
			L"先装一遍 64 位 VC++ 运行库（vc_redist.x64）；如果已经装过，多半是杀毒\n"
			L"软件把它拦了，把程序目录加成信任再试。\n\n"
			L"日志里会记下这个 pid 的窗口清单，导出来能给开发者看。",
			teacherProcessId);
		ShowAppAlert(L"网络工具", detail);
	}
	AppendNetworkResult(target
		? L"教师端没有 FLTK 窗口，已改为独立窗口运行"
		: L"教师端没有可嵌入的 FLTK 窗口，已在后台独立运行（没有可见窗口）");
	InvalidateRect(_hWnd, nullptr, FALSE);
}

// 清掉「当前这个教师端进程」在界面上的全部状态。调用方负责决定还要不要
// 写日志/提示；这里只复位字段和按钮文字。
void MainWindow::ResetTeacherProcessState()
{
	if (teacherProcess) {
		CloseHandle(teacherProcess);
		teacherProcess = nullptr;
	}
	teacherProcessId = 0;
	teacherChildWindow = nullptr;
	teacherLaunchPending = false;
	teacherStandalone = false;
	teacherLaunchDeadline = 0;
	teacherWindowDumpAt = 0;
	g_teacherStopRequested = false;
	g_teacherStopDeadline = 0;
	if (teacherLaunchButton) SetWindowTextW(teacherLaunchButton, L"启动教师端");
}

// UI 线程的「关闭教师端/取消启动」：只投递 WM_CLOSE，绝不等进程。
// 教师端自己退掉由 PollEmbeddedTeacherGui 下一个 tick 收尾；超过
// g_teacherStopDeadline 还没退就在轮询里 TerminateProcess，界面全程可响应。
void MainWindow::StopEmbeddedTeacherGui()
{
	if (!teacherProcess) {
		if (teacherLaunchButton && !g_teacherLaunchInProgress)
			SetWindowTextW(teacherLaunchButton, L"启动教师端");
		return;
	}
	if (g_teacherStopRequested) return;
	if (teacherChildWindow && IsWindow(teacherChildWindow))
		PostMessageW(teacherChildWindow, WM_CLOSE, 0, 0);
	if (teacherStandalone && teacherProcessId) {
		// 独立运行的是它自己的窗口，先让它自己收尾，关不掉再结束进程。
		TeacherStandaloneSearch search{ teacherProcessId, nullptr, nullptr };
		EnumWindows(FindStandaloneTeacherWindow, reinterpret_cast<LPARAM>(&search));
		HWND target = search.console ? search.console : search.other;
		if (target) PostMessageW(target, WM_CLOSE, 0, 0);
	}
	g_teacherStopRequested = true;
	g_teacherStopDeadline = GetTickCount64() + 1200;
	if (teacherLaunchButton) SetWindowTextW(teacherLaunchButton, L"正在关闭教师端");
	// 还没挂上任何窗口（刚拉起、FLTK 窗口还没出来）：没有对象能收 WM_CLOSE，
	// 直接结束，省掉 1.2 秒空等。
	if (!(teacherChildWindow && IsWindow(teacherChildWindow)) && !teacherStandalone) {
		TerminateProcess(teacherProcess, 0);
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

// 退出程序/析构时用：轮询定时器马上就没了，这里把进程收干净。只做有界
// 的短等（150 ms），不等它无限期挂着。
void MainWindow::ShutdownEmbeddedTeacherGui()
{
	if (!teacherProcess) return;
	if (teacherChildWindow && IsWindow(teacherChildWindow))
		PostMessageW(teacherChildWindow, WM_CLOSE, 0, 0);
	if (teacherStandalone && teacherProcessId) {
		TeacherStandaloneSearch search{ teacherProcessId, nullptr, nullptr };
		EnumWindows(FindStandaloneTeacherWindow, reinterpret_cast<LPARAM>(&search));
		HWND target = search.console ? search.console : search.other;
		if (target) PostMessageW(target, WM_CLOSE, 0, 0);
	}
	if (WaitForSingleObject(teacherProcess, 150) == WAIT_TIMEOUT)
		TerminateProcess(teacherProcess, 0);
	ResetTeacherProcessState();
	teacherCrashPending = false;
}

void MainWindow::PollEmbeddedTeacherGui()
{
	// 崩溃退出的收尾在事件日志落盘之后才做，那段单独跑。
	if (teacherCrashPending) {
		ResolveTeacherCrashReport();
		return;
	}
	if (!teacherProcess) return;
	DWORD exitCode = STILL_ACTIVE;
	if (!GetExitCodeProcess(teacherProcess, &exitCode) || exitCode != STILL_ACTIVE) {
		// 退出码是判定的关键：0xC0000135 是缺依赖库，0xC0000142 是 DLL 初始化失败，
		// 0xC0000005 是它自己崩了，杀软静默拦掉的通常没有退出码可言（进程根本没跑起来）。
		const ULONGLONG nowTick = GetTickCount64();
		const ULONGLONG elapsed = (teacherLaunchTick && nowTick >= teacherLaunchTick)
			? nowTick - teacherLaunchTick : 0;
		const bool launchPhase = teacherLaunchPending;
		const bool crashed = (exitCode & 0xC0000000u) == 0xC0000000u;
		const bool stopRequested = g_teacherStopRequested;
		const DWORD exitedPid = teacherProcessId;
		ResetTeacherProcessState();
		if (stopRequested) {
			// 用户点的关闭/取消：安静收尾，不当崩溃报，也不补崩溃说明。
			teacherCrashPending = false;
			if (currentLogger)
				currentLogger->LogInfo(L"教师端已关闭 pid=%lu exitCode=0x%08X", exitedPid, exitCode);
			AppendNetworkResult(L"教师端已关闭");
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		if (currentLogger)
			currentLogger->LogWarn(L"教师端已退出 pid=%lu exitCode=0x%08X alive=%llums launchPhase=%d",
				exitedPid, exitCode, elapsed, launchPhase ? 1 : 0);
		if (crashed && launchPhase) {
			// 事件日志由 WER 服务在进程死掉之后才写，通常几百毫秒，慢的时候
			// 两三秒。这里不傻等，挂起后由 200 ms 一次的轮询补读。
			teacherCrashPending = true;
			teacherCrashDeadline = nowTick + 8000;
			teacherCrashExitCode = exitCode;
			teacherCrashElapsed = elapsed;
			// 上一次崩溃遗留的探针（理论上不会有），有就丢掉重新读。
			if (g_teacherCrashProbe) {
				delete g_teacherCrashProbe;
				g_teacherCrashProbe = nullptr;
			}
		}

		std::wstring detail = L"教师端已退出（退出码 0x";
		{
			wchar_t code[16]{};
			swprintf_s(code, L"%08X）", exitCode);
			detail += code;
		}
		AppendNetworkResult(detail.c_str());
		if (crashed && launchPhase) {
			// 崩溃说明等 ResolveTeacherCrashReport 拿到模块名再一起给。
			AppendNetworkResult(L"正在从系统事件日志里取崩溃位置…");
		}
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (g_teacherStopRequested) {
		// 已经投递 WM_CLOSE，等它自己退；窗口关不掉/进程不理会才在 deadline 强杀。
		if (GetTickCount64() >= g_teacherStopDeadline) {
			const DWORD exitedPid = teacherProcessId;
			TerminateProcess(teacherProcess, 0);
			ResetTeacherProcessState();
			teacherCrashPending = false;
			if (currentLogger)
				currentLogger->LogWarn(L"教师端关闭超时，已强制结束 pid=%lu", exitedPid);
			AppendNetworkResult(L"教师端已关闭");
			InvalidateRect(_hWnd, nullptr, FALSE);
		}
		return;
	}
	// The endpoint can create its console after the FLTK window. Sweep on every
	// timer tick so a late console cannot remain visible after embedding.
	// 独立运行时反过来，控制台是用户唯一能操作的窗口，必须留着。
	TeacherWindowSearch consoleSweep;
	consoleSweep.processId = teacherProcessId;
	consoleSweep.hideConsole = !teacherStandalone;
	EnumWindows(FindTeacherWindow, reinterpret_cast<LPARAM>(&consoleSweep));
	if (teacherChildWindow && !IsWindow(teacherChildWindow)) {
		teacherChildWindow = nullptr;
		teacherLaunchPending = true;
		teacherLaunchDeadline = GetTickCount64() + 5000;
	}
	if (!teacherChildWindow) {
		if (AttachEmbeddedTeacherGui()) return;
		// 还没抓到时每秒把子进程的顶层窗口记一遍。日志里没有这一行，说明进程
		// 根本没建窗口；有这一行而 class 不是 FLTK，就是认类名认窄了。
		const ULONGLONG now = GetTickCount64();
		if (now - teacherWindowDumpAt >= 1000) {
			teacherWindowDumpAt = now;
			TeacherWindowDump dump{ teacherProcessId, 0 };
			EnumWindows(LogTeacherWindow, reinterpret_cast<LPARAM>(&dump));
			if (currentLogger && dump.count == 0)
				currentLogger->LogInfo(L"教师端暂无顶层窗口 pid=%lu pending=%d",
					teacherProcessId, teacherLaunchPending ? 1 : 0);
		}
		if (teacherLaunchPending && teacherLaunchDeadline && GetTickCount64() >= teacherLaunchDeadline) {
			// 不再 TerminateProcess：非 FLTK 的教师端（公开的 Python 版）根本没有
			// FLTK 窗口，杀掉它等于把唯一能用的界面也一起收走。
			EnterStandaloneTeacherGui();
			ShowFastTip(L"教师端未提供可嵌入窗口，已独立运行");
		}
		return;
	}
	if (GetParent(teacherChildWindow) != teacherHostWindow) {
		teacherLaunchPending = true;
		AttachEmbeddedTeacherGui();
	}
	else LayoutEmbeddedTeacherGui();
}

// 崩溃退出的收尾。进程刚死那一刻事件日志多半还没写进去，所以 WER 落盘要
// 几百毫秒到两三秒才看得到；读取本身（OpenEventLog/ReadEventLog 往回翻）
// 放到后台线程做，UI 线程每个轮询周期只看 done 标志，绝不在这里等日志。
void MainWindow::ResolveTeacherCrashReport()
{
	if (!teacherCrashPending) return;
	const ULONGLONG now = GetTickCount64();
	bool finished = false;
	bool found = false;

	if (!g_teacherCrashProbe) {
		auto* probe = new (std::nothrow) TeacherCrashProbeResult();
		if (probe) {
			probe->done.store(false, std::memory_order_relaxed);
			HANDLE thread = CreateThread(nullptr, 0, TeacherCrashProbeThread, probe, 0, nullptr);
			if (thread) {
				CloseHandle(thread);
				g_teacherCrashProbe = probe;
				// 线程在路上：等下个 tick 再看，UI 不会被这次读取拖住。
				return;
			}
			delete probe;
		}
		// 线程/内存都起不来：按「读不到」立刻收尾，界面不能一直挂着。
		finished = true;
	} else if (g_teacherCrashProbe->done.load(std::memory_order_acquire)) {
		finished = true;
		found = g_teacherCrashProbe->found;
	} else if (now >= teacherCrashDeadline) {
		// 八秒还没读完（事件日志异常巨大等）：按「没有记录」收尾。线程还在
		// 写这个结构，不能 delete —— 故意留着，进程退出自然回收。
		finished = true;
		g_teacherCrashProbe = nullptr;
	}
	if (!finished) return;

	TeacherCrashReport crash;
	const TeacherCrashProbeResult* probe = g_teacherCrashProbe;
	if (found && probe) {
		crash.valid = true;
		crash.module = probe->module;
		crash.moduleVersion = probe->moduleVersion;
		crash.code = probe->code;
		crash.offset = probe->offset;
		crash.modulePath = probe->modulePath;
	}
	if (probe) {
		if (probe->done.load(std::memory_order_acquire)) delete g_teacherCrashProbe;
		g_teacherCrashProbe = nullptr;
	}

	teacherCrashPending = false;
	if (currentLogger) {
		if (found)
			currentLogger->LogWarn(L"教师端崩溃详情：模块=%s 版本=%s 代码=%s 偏移=0x%s",
				crash.module.c_str(), crash.moduleVersion.c_str(),
				crash.code.c_str(), crash.offset.c_str());
		else
			currentLogger->LogWarn(L"教师端崩溃详情：事件日志里没有对应记录（WER 关闭或报告还没落盘）");
	}
	if (found) {
		std::wstring where = L"教师端崩溃位置：" + crash.module;
		if (!crash.offset.empty()) where += L"+0x" + crash.offset;
		AppendNetworkResult(where.c_str());
	}
	if (teacherCrashExplained) return;
	teacherCrashExplained = true;

	// 点了「启动教师端」、界面还没出来进程就没了 —— 只把按钮复位，看起来就是
	// 「点了没反应」。这一段把能查的东西一次说清楚。
	std::wstring message = L"教师端启动后崩溃了。\n\n";
	wchar_t line[256]{};
	swprintf_s(line, L"退出码 0x%08X，启动后 %.1f 秒结束。\n", teacherCrashExitCode,
		static_cast<double>(teacherCrashElapsed) / 1000.0);
	message += line;
	if (found) {
		message += L"出错模块：" + crash.module;
		if (!crash.moduleVersion.empty()) message += L" " + crash.moduleVersion;
		if (!crash.offset.empty()) message += L"，偏移 0x" + crash.offset;
		message += L"\n";
	}
	else {
		message += L"系统事件日志里没有这次崩溃的记录，多半是安全软件直接把它结束了。\n";
	}
	message +=
		L"\n同一个文件在开发机上是能正常出窗口的，所以问题多半出在这台机器的环境：\n"
		L"一是 64 位 VC++ 运行库（vc_redist.x64）版本太旧或残缺；\n"
		L"二是杀毒或安全软件在启动时拦了它。\n\n"
		L"要定位的话，把程序日志导出来就行，里面那行「教师端崩溃详情」写明了崩在哪个模块。";
	ShowAppAlert(L"网络工具", message);
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::AppendNetworkResult(LPCWSTR text)
{
	HWND list = GetDlgItem(_hWnd, IDC_NET_RESULTS);
	if (!list) return;
	const LRESULT index = SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text ? text : L""));
	SendMessageW(list, LB_SETTOPINDEX, index, 0);
}

void MainWindow::HandleNetworkCommand(int command)
{
	auto attack = JyUdpAttack::currentJyUdpAttack;
	if (!attack) { AppendNetworkResult(L"\u7f51\u7edc\u5de5\u5177\u672a\u521d\u59cb\u5316"); return; }
	if (command == IDC_NET_DETECT_PORT) {
		attack->CheckStudentMainTCPPort(_hWnd);
		AppendNetworkResult(L"\u6b63\u5728\u68c0\u6d4b StudentMain \u7aef\u53e3...");
		return;
	}
	if (command == IDC_NET_SCAN) {
		std::wstring all = NetUtils::GetIP(AF_INET);
		std::vector<std::wstring> localAddresses;
		SplitString(all, localAddresses, L"\n");
		if (localAddresses.empty()) { AppendNetworkResult(L"\u672a\u627e\u5230\u53ef\u7528\u7684 IPv4 \u5730\u5740"); return; }
		std::wstring current = localAddresses.front();
		const size_t dot = current.find_last_of(L'.');
		if (dot == std::wstring::npos) { AppendNetworkResult(L"IPv4 \u5730\u5740\u683c\u5f0f\u65e0\u6548"); return; }
		std::wstring host = current.substr(0, dot);
		std::wstring start = host + L".1";
		std::wstring end = host + L".254";
		SendMessageW(networkControls[14], LB_RESETCONTENT, 0, 0);
		AppendNetworkResult(L"\u6b63\u5728\u626b\u63cf\u5c40\u57df\u7f51...");
		attack->ScanNetworkIP(_hWnd, start, end, host, current);
		return;
	}
	auto read = [this](int id) {
		wchar_t buffer[1024]{};
		GetWindowTextW(GetDlgItem(_hWnd, id), buffer, _countof(buffer));
		return std::wstring(buffer);
	};
	std::wstring ipText = read(IDC_NET_IP);
	std::wstring portText = read(IDC_NET_PORT);
	std::vector<std::wstring> ips;
	SplitString(ipText, ips, L",");
	std::wregex ipv4(L"^(25[0-5]|2[0-4]\\d|[0-1]?\\d?\\d)(\\.(25[0-5]|2[0-4]\\d|[0-1]?\\d?\\d)){3}$");
	if (ips.empty()) { AppendNetworkResult(L"\u8bf7\u8f93\u5165\u76ee\u6807 IP"); return; }
	for (const auto& ip : ips) if (!std::regex_match(ip, ipv4)) { AppendNetworkResult(L"\u76ee\u6807 IPv4 \u5730\u5740\u683c\u5f0f\u4e0d\u6b63\u786e"); return; }
	const int portValue = _wtoi(portText.c_str());
	if (portValue < 1 || portValue > 65535) { AppendNetworkResult(L"\u7aef\u53e3\u5fc5\u987b\u5728 1-65535 \u4e4b\u95f4"); return; }
	DWORD port = static_cast<DWORD>(portValue);
	std::wstring payload;
	if (command == IDC_NET_SEND_MESSAGE) payload = read(IDC_NET_MESSAGE);
	else if (command == IDC_NET_SEND_COMMAND) payload = read(IDC_NET_COMMAND);
	if ((command == IDC_NET_SEND_MESSAGE || command == IDC_NET_SEND_COMMAND) && payload.empty()) {
		AppendNetworkResult(L"\u8bf7\u5148\u8f93\u5165\u5185\u5bb9"); return;
	}
	auto dispatch = [this, attack, command, port, payload, ips]() mutable {
		for (auto ip : ips) {
			if (command == IDC_NET_SEND_MESSAGE) attack->SendText(ip, port, payload);
			else if (command == IDC_NET_SEND_COMMAND) attack->SendCommand(ip, port, payload);
			else if (command == IDC_NET_SHUTDOWN) attack->SendShutdown(ip, port);
			else if (command == IDC_NET_REBOOT) attack->SendReboot(ip, port);
		}
		AppendNetworkResult(L"\u64cd\u4f5c\u5df2\u63d0\u4ea4");
	};
	if (command == IDC_NET_SHUTDOWN || command == IDC_NET_REBOOT) {
		ShowAppConfirm(L"确认操作", L"确定向目标设备发送该操作？", L"发送",
			std::move(dispatch), true, L"取消");
		return;
	}
	dispatch();
}

// ============================================================================
// 弹出菜单（Material 3）
//
// 原来这两处菜单都交给 TrackPopupMenu：方角、系统字体、灰底，跟整套圆角卡片
// 摆在一起像从别的程序里借来的。这里自己画一份：色调表面、16 圆角、悬停与
// 按下各压一层状态层，行高 42，键盘上下键 / 回车 / Esc 都能用。
//
// 窗口是分层的（UpdateLayeredWindow），圆角和投影才不会被方形窗口裁掉。
// 绘制走 GDI+ 的 Bitmap 而不是 DIB 的 DC：往 DC 上画时 GDI+ 不保证写 alpha，
// 分层窗口拿到的就是一块不透明的方块。画完 LockBits 拷进 DIB，顺便把颜色
// 乘上 alpha 变成预乘 —— 不乘的话圆角边缘会挂一圈发白。
// ============================================================================
namespace {

constexpr int kMd3MenuPad = 6;
constexpr int kMd3ItemHeight = 42;
constexpr int kMd3SeparatorHeight = 11;
constexpr int kMd3Radius = 16;
// 投影是往卡片外面画的（最远 7.5），窗口得比卡片大一圈。窗口和卡片一般大的话，
// 那三层投影全落在位图外面被裁掉，卡片外面就是纯透明 —— 后面是什么就透什么，
// 四个圆角看上去像被啃掉一块。
constexpr int kMd3ShadowPad = 10;
constexpr int kMd3TextInset = 16;
constexpr float kMd3FontSize = 13.0f;
constexpr wchar_t kMd3MenuClass[] = L"DzjsTrainerMd3Menu";

struct Md3MenuItem {
	std::wstring label;
	UINT command = 0;
	bool separator = false;
	bool danger = false;
};

struct Md3MenuState {
	HWND window = nullptr;
	HWND owner = nullptr;
	bool dark = false;
	float scale = 1.0f;
	std::vector<Md3MenuItem> items;
	std::vector<int> tops;        // 每条目在逻辑坐标里的 y，分隔条也占一行
	int widthLogical = 0;         // 卡片本身，不含投影边距
	int heightLogical = 0;
	int pad = 0;                  // 窗口比卡片大出来的一圈（逻辑像素）
	int widthPhysical = 0;        // 整窗尺寸，含两侧投影边距
	int heightPhysical = 0;
	POINT origin{};               // 物理坐标
	HBITMAP bitmap = nullptr;     // 提交给 UpdateLayeredWindow 的 DIB
	HDC memoryDc = nullptr;
	void* bits = nullptr;
	int hover = -1;
	int pressed = -1;
	UINT result = 0;
	bool finished = false;
};

// 命中判定要看 x，不能只看 y。菜单自己拿着鼠标捕获（SetCapture），光标从左右
// 两侧移出去之后消息还在往这个窗口送，只看 y 的话那一行会一直亮着；同样的原因，
// 在外面点一下也会被判成点中某一行，那就是误执行。
int Md3ItemAt(const Md3MenuState& state, int logicalX, int logicalY)
{
	// 传进来的是整窗的逻辑坐标，先减掉投影边距才是卡片里的坐标。
	logicalX -= state.pad;
	logicalY -= state.pad;
	if (logicalX < kMd3MenuPad || logicalX >= state.widthLogical - kMd3MenuPad) return -1;
	for (size_t i = 0; i < state.items.size(); ++i) {
		const int top = state.tops[i];
		const int height = state.items[i].separator ? kMd3SeparatorHeight : kMd3ItemHeight;
		if (logicalY >= top && logicalY < top + height)
			return state.items[i].separator ? -1 : static_cast<int>(i);
	}
	return -1;
}

// 键盘上下键用：跳过分隔条绕圈找下一个可选项。
int Md3NextItem(const Md3MenuState& state, int from, int step)
{
	const int count = static_cast<int>(state.items.size());
	if (count == 0) return -1;
	for (int offset = 1; offset <= count; ++offset) {
		const int index = ((from + step * offset) % count + count) % count;
		if (!state.items[index].separator) return index;
	}
	return -1;
}

void Md3Render(Md3MenuState& state)
{
	if (state.memoryDc == nullptr) return;

	Bitmap canvas(state.widthPhysical, state.heightPhysical, PixelFormat32bppARGB);
	{
		Graphics g(&canvas);
		if (g.GetLastStatus() != Ok) return;
		g.SetSmoothingMode(SmoothingModeAntiAlias);
		g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
		g.Clear(Color(0, 0, 0, 0));
		g.ScaleTransform(state.scale, state.scale);

		const bool dark = state.dark;
		const float pad = static_cast<float>(state.pad);
		const RectF container(pad + 0.5f, pad + 0.5f, static_cast<REAL>(state.widthLogical) - 1.0f,
			static_cast<REAL>(state.heightLogical) - 1.0f);
		const Color surface = C(dark, 255, 255, 255, 30, 36, 34);
		const Color outline = C(dark, 222, 228, 224, 58, 66, 62);
		const Color onSurface = C(dark, 24, 30, 27, 226, 233, 229);
		const Color dangerText = C(dark, 186, 26, 26, 255, 180, 171);
		// 状态层按 MD3 的口径：悬停 8%，按下 12% 的主色。
		const Color hoverLayer = dark ? Color(20, 130, 213, 199) : Color(18, 0, 107, 95);
		const Color pressLayer = dark ? Color(32, 130, 213, 199) : Color(30, 0, 107, 95);

		SoftShadow(g, container, static_cast<float>(kMd3Radius), dark, 1.3f);
		FillRound(g, container, static_cast<float>(kMd3Radius), surface);
		StrokeRound(g, container, static_cast<float>(kMd3Radius), outline);

		for (size_t i = 0; i < state.items.size(); ++i) {
			const Md3MenuItem& item = state.items[i];
			const float top = pad + static_cast<float>(state.tops[i]);
			if (item.separator) {
				const float y = top + kMd3SeparatorHeight / 2.0f;
				Pen pen(outline, 1.0f);
				g.DrawLine(&pen, pad + 16.0f, y,
					pad + static_cast<REAL>(state.widthLogical) - 16.0f, y);
				continue;
			}
			const RectF row(pad + static_cast<REAL>(kMd3MenuPad), top,
				static_cast<REAL>(state.widthLogical - kMd3MenuPad * 2), static_cast<REAL>(kMd3ItemHeight));
			if (static_cast<int>(i) == state.pressed) FillRound(g, row, 11.0f, pressLayer);
			else if (static_cast<int>(i) == state.hover) FillRound(g, row, 11.0f, hoverLayer);
			Text(g, item.label.c_str(), row.X + kMd3TextInset, top + 12.0f,
				row.Width - kMd3TextInset * 2, 18.0f, kMd3FontSize, FontStyleRegular,
				item.danger ? dangerText : onSurface);
		}
	}

	BitmapData data{};
	const Rect lockRect(0, 0, state.widthPhysical, state.heightPhysical);
	if (canvas.LockBits(&lockRect, ImageLockModeRead, PixelFormat32bppARGB, &data) != Ok) return;
	for (int y = 0; y < state.heightPhysical; ++y) {
		const BYTE* source = static_cast<const BYTE*>(data.Scan0) + static_cast<ptrdiff_t>(y) * data.Stride;
		BYTE* target = static_cast<BYTE*>(state.bits) + static_cast<ptrdiff_t>(y) * state.widthPhysical * 4;
		for (int x = 0; x < state.widthPhysical; ++x) {
			const BYTE alpha = source[x * 4 + 3];
			// 预乘：分层窗口按 alpha 混合，颜色本身还得先乘一遍。
			target[x * 4 + 0] = static_cast<BYTE>(source[x * 4 + 0] * alpha / 255);
			target[x * 4 + 1] = static_cast<BYTE>(source[x * 4 + 1] * alpha / 255);
			target[x * 4 + 2] = static_cast<BYTE>(source[x * 4 + 2] * alpha / 255);
			target[x * 4 + 3] = alpha;
		}
	}
	canvas.UnlockBits(&data);

	BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
	SIZE size{ state.widthPhysical, state.heightPhysical };
	POINT source{ 0, 0 };
	// pptDst 传 nullptr：位置由 Md3RunMenu 用 SetWindowPos 定，这里只更新内容。
	// 交给 UpdateLayeredWindow 去移动的话，窗口显示出之后的激活会把位置改掉。
	UpdateLayeredWindow(state.window, nullptr, nullptr, &size, state.memoryDc, &source, 0, &blend, ULW_ALPHA);
}

void Md3Dismiss(Md3MenuState* state, UINT command)
{
	if (state == nullptr || state->finished) return;
	state->result = command;
	state->finished = true;
	// 真销毁留给消息循环处理完这一条再做，避免在焦点 / 捕获回调里拆自己的窗口。
	if (IsWindow(state->window)) PostMessageW(state->window, WM_CLOSE, 0, 0);
}

LRESULT CALLBACK Md3MenuProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	Md3MenuState* state = reinterpret_cast<Md3MenuState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (message == WM_NCCREATE) {
		const CREATESTRUCTW* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
		state = static_cast<Md3MenuState*>(create->lpCreateParams);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
	}
	if (state == nullptr) return DefWindowProcW(window, message, wParam, lParam);

	switch (message) {
	case WM_MOUSEMOVE: {
		const int x = static_cast<int>(static_cast<short>(LOWORD(lParam)) / state->scale);
		const int y = static_cast<int>(static_cast<short>(HIWORD(lParam)) / state->scale);
		const int index = Md3ItemAt(*state, x, y);
		if (index != state->hover) {
			state->hover = index;
			Md3Render(*state);
		}
		TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, window, 0 };
		TrackMouseEvent(&track);
		return 0; }
	case WM_MOUSELEAVE:
		if (state->hover != -1) {
			state->hover = -1;
			Md3Render(*state);
		}
		return 0;
	case WM_LBUTTONDOWN: {
		const int x = static_cast<int>(static_cast<short>(LOWORD(lParam)) / state->scale);
		const int y = static_cast<int>(static_cast<short>(HIWORD(lParam)) / state->scale);
		state->pressed = Md3ItemAt(*state, x, y);
		if (state->pressed >= 0) Md3Render(*state);
		return 0; }
	case WM_LBUTTONUP: {
		const int x = static_cast<int>(static_cast<short>(LOWORD(lParam)) / state->scale);
		const int y = static_cast<int>(static_cast<short>(HIWORD(lParam)) / state->scale);
		const int index = Md3ItemAt(*state, x, y);
		const int pressed = state->pressed;
		state->pressed = -1;
		if (index >= 0 && index == pressed)
			Md3Dismiss(state, state->items[index].command);
		else if (index < 0)
			Md3Dismiss(state, 0);   // 点在投影或窗口外面：跟系统菜单一样关掉
		else
			Md3Render(*state);
		return 0; }
	case WM_RBUTTONDOWN:
		Md3Dismiss(state, 0);
		return 0;
	case WM_KEYDOWN:
		switch (wParam) {
		case VK_ESCAPE:
			Md3Dismiss(state, 0);
			return 0;
		case VK_RETURN:
			if (state->hover >= 0) Md3Dismiss(state, state->items[state->hover].command);
			return 0;
		case VK_UP:
		case VK_DOWN: {
			const int start = state->hover;
			const int next = Md3NextItem(*state, start < 0 ? (wParam == VK_UP ? 0 : -1) : start,
				wParam == VK_UP ? -1 : 1);
			if (next >= 0) {
				state->hover = next;
				Md3Render(*state);
			}
			return 0; }
		default: break;
		}
		break;
	case WM_KILLFOCUS:
		Md3Dismiss(state, 0);
		return 0;
	case WM_CAPTURECHANGED:
		if (reinterpret_cast<HWND>(lParam) != window) Md3Dismiss(state, 0);
		return 0;
	case WM_CLOSE:
		DestroyWindow(window);
		return 0;
	case WM_DESTROY:
		if (GetCapture() == window) ReleaseCapture();
		state->window = nullptr;
		return 0;
	default: break;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

bool RegisterMd3MenuClass()
{
	static bool registered = false;
	if (registered) return true;
	WNDCLASSEXW cls{ sizeof(cls) };
	cls.lpfnWndProc = Md3MenuProc;
	cls.hInstance = GetModuleHandleW(nullptr);
	cls.lpszClassName = kMd3MenuClass;
	cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	registered = RegisterClassExW(&cls) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
	return registered;
}

// anchor 是触发控件在屏幕上的物理矩形：菜单优先贴在它下面，放不下就翻到上面，
// 横向夹在工作区里。
UINT Md3RunMenu(HWND owner, const RECT& anchor, std::vector<Md3MenuItem> items, bool dark)
{
	if (items.empty() || owner == nullptr || !RegisterMd3MenuClass()) return 0;

	Md3MenuState state;
	state.owner = owner;
	state.dark = dark;
	state.items = std::move(items);
	state.scale = AuxScale(owner);

	// 量一遍最宽的标签。MeasureString 会带一点内边距，后面再留 10 像素余量。
	int widest = 0;
	{
		Bitmap probe(1, 1, PixelFormat32bppARGB);
		Graphics measure(&probe);
		Font* font = ResolveTextFont(kMd3FontSize, FontStyleRegular);
		for (const Md3MenuItem& item : state.items) {
			if (item.separator) continue;
			RectF bounds;
			if (measure.MeasureString(item.label.c_str(), -1, font, PointF(0, 0), &bounds) == Ok)
				widest = (std::max)(widest, static_cast<int>(bounds.Width + 0.5f));
		}
	}
	state.widthLogical = (std::max)(190, widest + kMd3MenuPad * 2 + kMd3TextInset * 2 + 10);
	state.heightLogical = kMd3MenuPad * 2;
	for (const Md3MenuItem& item : state.items) {
		state.tops.push_back(state.heightLogical);
		state.heightLogical += item.separator ? kMd3SeparatorHeight : kMd3ItemHeight;
	}

	// 窗口比卡片大一圈投影边距：卡片尺寸用来贴锚点，整窗尺寸才是窗口/DIB 的大小。
	state.pad = kMd3ShadowPad;
	const int padPhysical = (std::max)(1, static_cast<int>(std::lround(kMd3ShadowPad * state.scale)));
	const int cardWidth = (std::max)(1, static_cast<int>(std::lround(state.widthLogical * state.scale)));
	const int cardHeight = (std::max)(1, static_cast<int>(std::lround(state.heightLogical * state.scale)));
	state.widthPhysical = (std::max)(1, static_cast<int>(std::lround(
		(state.widthLogical + kMd3ShadowPad * 2) * state.scale)));
	state.heightPhysical = (std::max)(1, static_cast<int>(std::lround(
		(state.heightLogical + kMd3ShadowPad * 2) * state.scale)));

	const RECT work = AuxWorkArea(owner);
	int x = anchor.left;
	int y = anchor.bottom + 6;
	if (y + cardHeight > work.bottom - 8) y = anchor.top - cardHeight - 6;
	if (y < work.top + 8) y = work.top + 8;
	if (x + cardWidth > work.right - 8) x = work.right - 8 - cardWidth;
	if (x < work.left + 8) x = work.left + 8;
	state.origin.x = x - padPhysical;
	state.origin.y = y - padPhysical;

	BITMAPINFO info{};
	info.bmiHeader.biSize = sizeof(info.bmiHeader);
	info.bmiHeader.biWidth = state.widthPhysical;
	info.bmiHeader.biHeight = -state.heightPhysical;   // 自上而下，和 GDI+ 的行序一致
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;
	void* bits = nullptr;
	state.bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
	if (state.bitmap == nullptr || bits == nullptr) {
		if (state.bitmap) DeleteObject(state.bitmap);
		return 0;
	}
	state.bits = bits;
	state.memoryDc = CreateCompatibleDC(nullptr);
	if (state.memoryDc == nullptr) {
		DeleteObject(state.bitmap);
		return 0;
	}
	HGDIOBJ previous = SelectObject(state.memoryDc, state.bitmap);

	state.window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED, kMd3MenuClass, L"",
		WS_POPUP, state.origin.x, state.origin.y, state.widthPhysical, state.heightPhysical,
		owner, nullptr, GetModuleHandleW(nullptr), &state);
	if (state.window == nullptr) {
		SelectObject(state.memoryDc, previous);
		DeleteDC(state.memoryDc);
		DeleteObject(state.bitmap);
		return 0;
	}

	Md3Render(state);
	ShowWindow(state.window, SW_SHOWNA);
	SetFocus(state.window);
	SetCapture(state.window);
	// 激活这一步会把窗口挪到一个我们没给过的坐标（观察到的 SetWindowPos 带
	// SWP_NOSIZE|SWP_NOZORDER），菜单就跑到卡片左上角去了。所以在这一步之后
	// 再摆一次，位置以 state.origin 为准。
	SetWindowPos(state.window, HWND_TOPMOST, state.origin.x, state.origin.y,
		state.widthPhysical, state.heightPhysical, SWP_NOACTIVATE);

	// 用 TrackPopupMenu 的时候，这条循环是系统替我们跑的；现在得自己转。
	MSG message{};
	while (!state.finished) {
		const BOOL got = GetMessageW(&message, nullptr, 0, 0);
		if (got <= 0) {
			if (got == 0) PostQuitMessage(0);
			break;
		}
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}

	if (IsWindow(state.window)) DestroyWindow(state.window);
	SelectObject(state.memoryDc, previous);
	DeleteDC(state.memoryDc);
	DeleteObject(state.bitmap);
	return state.result;
}

}  // namespace

void MainWindow::ShowPowerMenu()
{
	// 和「电子教室操作」用同一套自绘菜单，免得一个圆角卡片风格的界面里跳出
	// 一个系统方角菜单。
	std::vector<Md3MenuItem> items;
	auto addItem = [&items](const wchar_t* label, UINT command, bool danger = false) {
		Md3MenuItem item;
		item.label = label;
		item.command = command;
		item.danger = danger;
		items.push_back(std::move(item));
	};
	addItem(L"\u5173\u95ed\u8ba1\u7b97\u673a", CMD_POWER_SHUTDOWN);
	addItem(L"\u91cd\u65b0\u542f\u52a8\u8ba1\u7b97\u673a", CMD_POWER_RESTART);
	{
		Md3MenuItem separator;
		separator.separator = true;
		items.push_back(std::move(separator));
	}
	addItem(L"\u9000\u51fa Dzjs Trainer", CMD_POWER_EXIT, true);

	POINT cursor{};
	GetCursorPos(&cursor);
	const RECT anchor{ cursor.x, cursor.y - 8, cursor.x, cursor.y - 8 };
	SetForegroundWindow(_hWnd);
	const UINT command = Md3RunMenu(_hWnd, anchor, std::move(items), darkMode);
	if (command != 0) PostMessageW(_hWnd, WM_COMMAND, MAKEWPARAM(command, 0), 0);
}

void MainWindow::ShowEduMenu()
{
	// 判据一律现查进程，不读界面缓存，也不读 worker 上一次扫描留下的 PID。
	// 那个 PID 是两秒前的结果：老师端刚把学生端拉起来、或者刚被别的方式结束，
	// 这条菜单就会给出反的那一项 —— 明明在跑却只给「启动」，点下去等于再开
	// 一个实例。
	//
	// 用户点过「结束」之后，进程还会被服务反复拉起来，这时候进程在也不能给
	// 「结束」：他已经结束过了，缺的是回来的入口。
	const bool jiYuStopped = currentWorker && currentWorker->IsEduStopped(kJiYuProductName);
	const bool hasJiYu = !jiYuStopped &&
		(currentWorker ? currentWorker->IsStudentMainRunningNow() : studentRunning);
	const bool jiYuLocated = hasJiYu || (currentWorker && currentWorker->IsStudentMainLocated());

	// 结束和启动共用一个菜单。分成两个入口的话，用户得先自己判断「它现在算不算
	// 在跑」才知道该点哪个，而这件事本来就是程序更清楚。
	//
	// 每条都带动词。「极域电子教室」「红蜘蛛」这种只有名字的条目，用户看不出
	// 点下去是开还是关 —— 菜单里同时有在跑的和没在跑的产品时就更猜不出来。
	std::vector<Md3MenuItem> items;
	auto addItem = [&items](std::wstring label, UINT command, bool danger = false) {
		Md3MenuItem item;
		item.label = std::move(label);
		item.command = command;
		item.danger = danger;
		items.push_back(std::move(item));
	};
	auto addSeparator = [&items]() {
		if (items.empty() || items.back().separator) return;
		Md3MenuItem item;
		item.separator = true;
		items.push_back(std::move(item));
	};

	int running = 0;
	if (hasJiYu) {
		addItem(L"\u7ed3\u675f\u6781\u57df\u7535\u5b50\u6559\u5ba4", CMD_END_JIYU, true);
		++running;
	}
	for (int i = 0; i < kEduProductCount; ++i) {
		const wchar_t* name = kEduProducts[i].name;
		// 抑制中的这款不进「结束」这一半：进程还会间歇存在，但用户已经点过
		// 结束了，他要的是「启动」。
		if (currentWorker && currentWorker->IsEduStopped(name)) continue;
		const int count = currentWorker ? currentWorker->GetEduHostCountOf(name) : 0;
		if (!(currentWorker && currentWorker->IsEduProductRunning(name))) continue;
		std::wstring label = L"\u7ed3\u675f" + std::wstring(name);
		if (count > 1) label += L" \u00d7" + std::to_wstring(count);
		addItem(label, CMD_END_EDU_BASE + i, true);
		++running;
	}
	// 只有一款在跑时，下面的「全部结束」和上面那条是同一件事，没必要占一行。
	if (running > 1) {
		addSeparator();
		addItem(L"\u7ed3\u675f\u5168\u90e8\u7535\u5b50\u6559\u5ba4", CMD_END_ALL, true);
	}

	// 启动这一半只列「没在跑」的。
	std::vector<int> startable;
	// 抑制中即使路径没定位到也给「启动」：用户刚点过结束，得留一个回来的入口，
	// Rerun 找不到 exe 会自己提示。
	if (!hasJiYu && (jiYuLocated || jiYuStopped)) startable.push_back(CMD_START_JIYU);
	if (currentWorker) {
		for (int i = 0; i < kEduProductCount; ++i) {
			const wchar_t* name = kEduProducts[i].name;
			// 抑制中的直接给「启动」——CanStartEduHost 会因为进程还在跑而返回
			// false，那是给「没在跑也没接管」用的判据。
			if (currentWorker->IsEduStopped(name) || currentWorker->CanStartEduHost(name))
				startable.push_back(CMD_START_EDU_BASE + i);
		}
	}
	if (!startable.empty()) {
		addSeparator();
		for (int command : startable) {
			if (command == CMD_START_JIYU)
				addItem(L"\u542f\u52a8\u6781\u57df\u7535\u5b50\u6559\u5ba4", command);
			else
				addItem(L"\u542f\u52a8" + std::wstring(kEduProducts[command - CMD_START_EDU_BASE].name), command);
		}
	}

	if (items.empty()) {
		ShowFastTip(L"\u6ca1\u6709\u68c0\u6d4b\u5230\u7535\u5b50\u6559\u5ba4");
		return;
	}

	// 以快捷卡为锚点。actionRects 存的是逻辑坐标（整帧绘制前 ScaleTransform
	// 过），ClientToScreen 要的是物理坐标，125% / 150% 下不换算会弹到左上角去。
	RECT anchor{};
	if (actionRects[2].right > actionRects[2].left) {
		POINT topLeft{ ToPhysical(actionRects[2].left), ToPhysical(actionRects[2].top) };
		POINT bottomRight{ ToPhysical(actionRects[2].right), ToPhysical(actionRects[2].bottom) };
		ClientToScreen(_hWnd, &topLeft);
		ClientToScreen(_hWnd, &bottomRight);
		anchor = RECT{ topLeft.x, topLeft.y, bottomRight.x, bottomRight.y };
	}
	else {
		POINT cursor{};
		GetCursorPos(&cursor);
		anchor = RECT{ cursor.x, cursor.y, cursor.x, cursor.y };
	}

	SetForegroundWindow(_hWnd);
	const UINT command = Md3RunMenu(_hWnd, anchor, std::move(items), darkMode);
	// 菜单自己的消息循环里已经把点击处理完了，命令回到主窗口的消息队列再走，
	// 免得在菜单销毁的半路上重入界面。
	if (command != 0) PostMessageW(_hWnd, WM_COMMAND, MAKEWPARAM(command, 0), 0);
}

void MainWindow::ShowHelp()
{
	ShowAppAlert(L"Dzjs Trainer 帮助",
		L"Dzjs Trainer 会自动检测并控制极域及其他电子教室的进程。\n\n"
		L"可在“防护策略”中调整远程操作权限，在“运行日志”中查看实时状态。");
}

void MainWindow::ExportLogs()
{
	SYSTEMTIME now{};
	GetLocalTime(&now);
	wchar_t defaultName[128]{};
	swprintf_s(defaultName, L"DzjsTrainer-log-%04d%02d%02d-%02d%02d%02d.txt",
		now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
	std::wstring fileName = defaultName;
	if (!ChooseLogSavePath(_hWnd, &fileName)) return;

	std::wstring content = L"Dzjs Trainer log\r\n";
	content += L"============================================================\r\n";
	{
		std::lock_guard<std::mutex> guard(stateMutex);
		for (const auto& entry : logs) {
			content += entry.text;
			content += L"\r\n";
		}
	}

	const int byteCount = WideCharToMultiByte(CP_UTF8, 0, content.c_str(),
		static_cast<int>(content.size()), nullptr, 0, nullptr, nullptr);
	std::vector<char> utf8(static_cast<size_t>(std::max(0, byteCount)));
	if (byteCount > 0) {
		WideCharToMultiByte(CP_UTF8, 0, content.c_str(), static_cast<int>(content.size()),
			utf8.data(), byteCount, nullptr, nullptr);
	}

	HANDLE file = CreateFileW(fileName.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		ShowFastTip(L"\u5bfc\u51fa\u65e5\u5fd7\u5931\u8d25");
		return;
	}
	const BYTE bom[] = { 0xEF, 0xBB, 0xBF };
	DWORD written = 0;
	BOOL success = WriteFile(file, bom, sizeof(bom), &written, nullptr);
	if (success && !utf8.empty()) {
		success = WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
	}
	CloseHandle(file);
	ShowFastTip(success ? L"\u65e5\u5fd7\u5df2\u5bfc\u51fa" : L"\u5bfc\u51fa\u65e5\u5fd7\u5931\u8d25");
}

void MainWindow::LoadTemporaryVideoPreview()
{
	temporaryVideoPreview.reset();
	if (temporaryVideoMode == L"image") {
		if (temporaryVideoImagePath.empty()) return;
		std::unique_ptr<Image> image(Image::FromFile(temporaryVideoImagePath.c_str(), FALSE));
		if (image && image->GetLastStatus() == Ok && image->GetWidth() > 0 && image->GetHeight() > 0)
			temporaryVideoPreview = std::move(image);
		return;
	}
	if (temporaryVideoFilePath.empty()) return;
	const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	IShellItemImageFactory* imageFactory = nullptr;
	HBITMAP thumbnail = nullptr;
	if (SUCCEEDED(SHCreateItemFromParsingName(temporaryVideoFilePath.c_str(), nullptr,
		IID_PPV_ARGS(&imageFactory))) && imageFactory) {
		SIZE requestedSize{ 320, 180 };
		if (SUCCEEDED(imageFactory->GetImage(requestedSize,
			SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &thumbnail)) && thumbnail) {
			std::unique_ptr<Bitmap> image(Bitmap::FromHBITMAP(thumbnail, nullptr));
			if (image && image->GetLastStatus() == Ok) temporaryVideoPreview = std::move(image);
			DeleteObject(thumbnail);
		}
		imageFactory->Release();
	}
	if (SUCCEEDED(initialized)) CoUninitialize();
}

void MainWindow::ApplyTemporaryVideoProtection()
{
	// Persist media locally; the hook reloads this file and does not depend on
	// Windows-drive-colon command parsing.
	//
	// Use the ini the settings object actually uses. Rebuilding the path here from
	// a hard-coded file name diverges whenever the exe is renamed or started with
	// -f, and the keys would land in a file the rest of the app never reads.
	//
	// The write must not be skipped when the worker is not running: these keys are
	// the only record of the choice, and the hooks read them on their next load.
	LPCWSTR iniPath = JTAppGetIniPathDirect();
	if (iniPath && iniPath[0] != L'\0') {
		WritePrivateProfileStringW(L"JTSettings", L"EnableVideoModify", temporaryVideoProtection ? L"TRUE" : L"FALSE", iniPath);
		WritePrivateProfileStringW(L"JTSettings", L"VideoModifyImage", temporaryVideoImagePath.c_str(), iniPath);
		WritePrivateProfileStringW(L"JTSettings", L"VideoModifyVideo", temporaryVideoFilePath.c_str(), iniPath);
		WritePrivateProfileStringW(L"JTSettings", L"VideoModifyMode", temporaryVideoMode.c_str(), iniPath);
		WritePrivateProfileStringW(L"JTSettings", L"VideoModifyLoop", temporaryVideoLoop ? L"TRUE" : L"FALSE", iniPath);
	}
	if (!currentWorker) return;
	if (!temporaryVideoImagePath.empty()) {
		const std::wstring message = L"hk:setvideoimage:" + temporaryVideoImagePath;
		currentWorker->SendMessageToVirus(message.c_str());
	}
	if (!temporaryVideoFilePath.empty()) {
		const std::wstring message = L"hk:setvideofile:" + temporaryVideoFilePath;
		currentWorker->SendMessageToVirus(message.c_str());
	}
	currentWorker->SendMessageToVirus(temporaryVideoLoop ? L"hk:setvideoloop:1" : L"hk:setvideoloop:0");
	const std::wstring mode = L"hk:setvideomode:" + temporaryVideoMode;
	currentWorker->SendMessageToVirus(mode.c_str());
	currentWorker->SendMessageToVirus(temporaryVideoProtection ? L"hk:setvideo:1" : L"hk:setvideo:0");
	// 上面几条只发给极域。其他教室的宿主不认这套命令，让它们重读一次 ini，
	// 否则界面切了「信息流保护」，教师端那边看到的还是旧画面。
	currentWorker->SyncCustomHosts();
}

bool MainWindow::ChooseTemporaryVideoMedia(bool image)
{
	std::wstring path;
	if (!ChooseMediaPath(_hWnd, image, &path)) return false;
	if (image) {
		temporaryVideoImagePath = std::move(path);
		temporaryVideoMode = L"image";
		temporaryVideoProtection = true;
		LoadTemporaryVideoPreview();
	}
	else {
		temporaryVideoFilePath = std::move(path);
		temporaryVideoMode = L"video";
		temporaryVideoProtection = true;
		LoadTemporaryVideoPreview();
	}
	ApplyTemporaryVideoProtection();
	ShowFastTip(image ? L"图片已选中，当前会话立即可用" : L"视频已选中，当前会话立即可用");
	InvalidateRect(_hWnd, nullptr, FALSE);
	return true;
}

// worker 在后台线程上跑完之后，所有碰窗口/GDI 的事都从这里排回 UI 线程。
// 已经在 UI 线程上就直接执行，行为和同步调用一致。
void MainWindow::RunOnUi(std::function<void()> fn)
{
	if (!fn) return;
	if (uiThreadId == 0 || GetCurrentThreadId() == uiThreadId) {
		fn();
		return;
	}
	if (!_hWnd) return;
	{
		std::lock_guard<std::mutex> guard(uiTaskMutex);
		uiTasks.push_back(std::move(fn));
	}
	PostMessageW(_hWnd, WM_RUN_ON_UI, 0, 0);
}

void MainWindow::DrainUiTasks()
{
	std::deque<std::function<void()>> local;
	{
		std::lock_guard<std::mutex> guard(uiTaskMutex);
		local.swap(uiTasks);
	}
	for (auto& fn : local)
		if (fn) fn();
}

void MainWindow::ShowFastTip(LPCWSTR text)
{
	// 桌面提示可能由后台线程触发（worker 的命令结果），统一切回 UI 线程，
	// 免得在非窗口线程上动动画定时器和重绘。
	if (uiThreadId != 0 && GetCurrentThreadId() != uiThreadId) {
		const std::wstring copy = text ? text : L"";
		RunOnUi([this, copy] { ShowFastTip(copy.c_str()); });
		return;
	}
	{
		std::lock_guard<std::mutex> guard(stateMutex);
		toastText = StripMarkup(text);
		toastStart = GetTickCount64();
		toastUntil = toastStart + 4000;
	}
	EnsureAnimationTimer();
	PostMessageW(_hWnd, WM_NATIVE_REFRESH, 0, 0);
}

void MainWindow::OnUpdateStudentMainInfo(bool running, LPCWSTR fullPath, DWORD pid, bool)
{
	{
		std::lock_guard<std::mutex> guard(stateMutex);
		studentRunning = running;
		studentPid = running ? pid : 0;
		// 路径是「定位结果」，不是「运行结果」。极域没跑但已经找到 exe 时，标题
		// 会写「已在此计算机上找到极域电子教室」，这张卡却写「未检测到」——
		// 同一屏两句话互相打脸。
		studentPath = (fullPath && fullPath[0]) ? fullPath : L"未检测到";
	}
	PostMessageW(_hWnd, WM_NATIVE_REFRESH, 0, 0);
}

void MainWindow::OnUpdateEduHosts(int count, LPCWSTR summary, LPCWSTR installed)
{
	{
		std::lock_guard<std::mutex> guard(stateMutex);
		eduHostCount = count;
		eduHostSummary = summary ? summary : L"";
		eduInstalledSummary = installed ? installed : L"";
	}
	PostMessageW(_hWnd, WM_NATIVE_REFRESH, 0, 0);
}

void MainWindow::OnUpdateState(TrainerStatus status, LPCWSTR textMain, LPCWSTR textMore)
{
	{
		std::lock_guard<std::mutex> guard(stateMutex);
		currentStatus = status;
		currentControlled = status == TrainerStatusControlled || status == TrainerStatusControlledAndUnLocked;
		statusTitle = textMain ? textMain : L"未知状态";
		statusDetail = StripMarkup(textMore);
	}
	if (status == TrainerStatusControlled || status == TrainerStatusControlledAndUnLocked) {
		// 这个回调现在来自 worker 线程：里面的 ini 写入、发消息都挪回 UI 线程。
		if (uiThreadId != 0 && GetCurrentThreadId() != uiThreadId)
			RunOnUi([this] { ApplyTemporaryVideoProtection(); });
		else
			ApplyTemporaryVideoProtection();
	}
	PostMessageW(_hWnd, WM_NATIVE_REFRESH, 0, 0);
}

void MainWindow::OnResolveBlackScreenWindow() { ShowFastTip(L"\u5df2\u5173\u95ed\u6781\u57df\u9ed1\u5c4f\u7a97\u53e3"); }
void MainWindow::OnBeforeSendStartConf()
{
	RunOnUi([this] { if (_hWnd) SetTimer(_hWnd, TIMER_RERUN, 1500, nullptr); });
}
void MainWindow::OnSimpleMessageCallback(LPCWSTR text) { ShowFastTip(text); }
void MainWindow::OnAllowGbTop()
{
	RunOnUi([this] { setAllowGbTop = true; SaveSettings(); });
}
void MainWindow::OnShowHelp() { RunOnUi([this] { ShowHelp(); }); }

void MainWindow::OnShutdownBlocked(LPCWSTR api)
{
	(void)api;   // 具体拦在哪个函数上已经进日志了，界面上不区分子类名
	RunOnUi([this] {
		// 这条来自注入的教室进程（Hooks 里 blockShutdown 那一组）。窗口缩在托盘时
		// 先露出来 —— 否则提示画在一个看不见的窗口上，等于没提示。已经在屏幕上
		// 就不抢焦点：用户可能正开着别的窗口，被弹一下已经很打扰了。
		if (!_hWnd) return;
		if (!IsWindowVisible(_hWnd)) {
			ShowWindow(_hWnd, SW_SHOW);
			SetForegroundWindow(_hWnd);
		}
		ShowFastTip(L"\u5df2\u62e6\u622a\u7535\u5b50\u6559\u5ba4\u7684\u5173\u673a / \u91cd\u542f\u8bf7\u6c42\uff1b\u8981\u5173\u673a\u8bf7\u7528 \u7535\u6e90\u63a7\u5236");
	});
}

void MainWindow::LoadSettings()
{
	auto settings = JTAppGetSettingsDirect();
	// Start with the strongest supported topmost mode unless the user changes it.
	setTopMost = settings->GetSettingBool(L"TopMost", true);
	setAllowAllRunOp = settings->GetSettingBool(L"AllowAllRunOp", true);
	setAllowMonitor = settings->GetSettingBool(L"AllowMonitor", true);
	// 自动接管其他电子教室。默认开，和工作线程里的默认值保持一致。
	eduCompatAutoInject = settings->GetSettingBool(L"EduCompatAutoInject", true);
	// 默认值必须和注入端 VInitSettings 的默认值一致，否则界面显示"已拦截"、
	// 钩子那边其实是放行，两边对不上。2026-11-14 起全部默认只记录。
	setAllowControl = settings->GetSettingBool(L"AllowControl", true);
	setAllowGbTop = settings->GetSettingBool(L"AllowGbTop", true);
	// 设置版本 1 = 旧版：窗口化必然摘置顶（BlockTopmost 跟着 ForceWindowed 写）。
	// 升到 2 时把「允许广播窗口置顶」打开一次 —— 旧 ini 里存的是 FALSE，
	// 不迁移的话新默认永远不会生效。
	if (settings->GetSettingInt(L"SettingsRev", 1) < 2) {
		setAllowGbTop = true;
		settings->SetSettingBool(L"AllowGbTop", true);
		settings->SetSettingBool(L"BlockTopmost", false);
		settings->SetSettingInt(L"SettingsRev", 2);
	}
	setProhibitKillProcess = settings->GetSettingBool(L"ProhibitKillProcess", false);
	setProhibitCloseWindow = settings->GetSettingBool(L"ProhibitCloseWindow", false);
	setBandAllRunOp = settings->GetSettingBool(L"BandAllRunOp", false);
	setBlockWindowOps = settings->GetSettingBool(L"BlockWindowOps", false);
	setBlockDriverAccess = settings->GetSettingBool(L"BlockDriverAccess", false);
	// 强制窗口化默认开，和注入端 VInitSettings 的默认值保持一致。
	setForceWindowed = settings->GetSettingBool(L"ForceWindowed", true);
	setWindowedPercent = settings->GetSettingInt(L"WindowedPercent", 70);
	if (setWindowedPercent < 25) setWindowedPercent = 25;
	if (setWindowedPercent > 95) setWindowedPercent = 95;
	// 默认关，和注入端 VInitSettings 的默认值保持一致。
	setAskFullScreen = settings->GetSettingBool(L"AskFullScreen", false);
	// 设置版本 3：旧 ini 里的 AskFullScreen 是出厂默认的 TRUE。不迁移的话新默认
	// 永远不生效，用户还得接着吃那几十秒的卡死。只迁一次；之后用户想把开关拨回
	// 「询问」，界面上改就行，不会被再覆盖。
	if (settings->GetSettingInt(L"SettingsRev", 1) < 3) {
		setAskFullScreen = false;
		settings->SetSettingBool(L"AskFullScreen", false);
		settings->SetSettingInt(L"SettingsRev", 3);
	}
	setDoNotShowTrayIcon = settings->GetSettingBool(L"DoNotShowTrayIcon", false);
	// These keys are written by ApplyTemporaryVideoProtection and are also what the
	// injected hooks read out of the same ini, so they have to be read back here.
	// Leaving them hard-coded made the page show defaults on every start while the
	// ini still held the saved values.
	temporaryVideoProtection = settings->GetSettingBool(L"EnableVideoModify", false);
	temporaryVideoMode = settings->GetSettingStr(L"VideoModifyMode", L"image", MAX_PATH);
	temporaryVideoImagePath = settings->GetSettingStr(L"VideoModifyImage", L"", MAX_PATH);
	temporaryVideoFilePath = settings->GetSettingStr(L"VideoModifyVideo", L"", MAX_PATH);
	temporaryVideoLoop = settings->GetSettingBool(L"VideoModifyLoop", true);
	temporaryVideoPreview.reset();
	// 聊天室：昵称留着方便下次登录；令牌在进入页面时用 me 校验一次，失效自动清掉。
	chatName = settings->GetSettingStr(L"ChatName", L"", 128);
	chatToken = settings->GetSettingStr(L"ChatToken", L"", 2048);
	chatLoggedIn = false;

	// 2026-11-14：钩子默认改成「只记录不拦截」。老版本把 ProhibitKillProcess /
	// ProhibitCloseWindow 默认写成 TRUE、AllowControl 写成 FALSE —— 这些是出厂默认，
	// 不是用户的选择。不迁移的话，升级后界面显示"已拦截"、和新默认自相矛盾，
	// 用户还会以为改坏了。用 EnforceMode 标记只迁移一次，之后用户怎么改都照存。
	if (settings->GetSettingStr(L"EnforceMode", L"", 32).empty()) {
		setAllowAllRunOp = true;
		setProhibitKillProcess = false;
		setProhibitCloseWindow = false;
		setAllowControl = true;
		setBlockWindowOps = false;
		setBlockDriverAccess = false;
		settings->SetSettingBool(L"AllowAllRunOp", true);
		settings->SetSettingBool(L"ProhibitKillProcess", false);
		settings->SetSettingBool(L"ProhibitCloseWindow", false);
		settings->SetSettingBool(L"AllowControl", true);
		settings->SetSettingBool(L"BlockWindowOps", false);
		settings->SetSettingBool(L"BlockDriverAccess", false);
		settings->SetSettingStr(L"EnforceMode", L"record");
	}
}

void MainWindow::SaveSettings()
{
	auto settings = JTAppGetSettingsDirect();
	settings->SetSettingBool(L"TopMost", setTopMost);
	settings->SetSettingBool(L"AllowAllRunOp", setAllowAllRunOp);
	settings->SetSettingBool(L"BandAllRunOp", setBandAllRunOp);
	settings->SetSettingBool(L"AllowGbTop", setAllowGbTop);
	settings->SetSettingBool(L"ProhibitKillProcess", setProhibitKillProcess);
	settings->SetSettingBool(L"ProhibitCloseWindow", setProhibitCloseWindow);
	settings->SetSettingBool(L"BlockWindowOps", setBlockWindowOps);
	settings->SetSettingBool(L"BlockDriverAccess", setBlockDriverAccess);
	settings->SetSettingBool(L"ForceWindowed", setForceWindowed);
	// 置顶跟着「允许广播窗口置顶」：默认允许，也就是小窗保持普通置顶。
	settings->SetSettingBool(L"BlockTopmost", !setAllowGbTop);
	// 版本号必须是「当前最高版本」。写回旧版本号会让下一次 LoadSettings 再跑一遍
	// 迁移，把用户手动拨回「询问」的选择又按回 FALSE。
	settings->SetSettingInt(L"SettingsRev", 3);
	settings->SetSettingInt(L"WindowedPercent", setWindowedPercent);
	settings->SetSettingBool(L"AskFullScreen", setAskFullScreen);
	settings->SetSettingBool(L"AllowMonitor", setAllowMonitor);
	settings->SetSettingBool(L"AllowControl", setAllowControl);
	if (currentWorker) {
		currentWorker->InitSettings();
		ApplyTemporaryVideoProtection();
	}
}

void MainWindow::SaveSettingsOnQuit()
{
	JTAppGetSettingsDirect()->SetSettingBool(L"TopMost", setTopMost);
	JTAppGetSettingsDirect()->SetSettingBool(L"AllowGbTop", setAllowGbTop);
}

void MainWindow::OnFirstShow()
{
	if (!firstShow) return;
	firstShow = false;
	hotkeyShowHide = GlobalAddAtomW(L"DzjsTrainerShowHide");
	hotkeySwFull = GlobalAddAtomW(L"DzjsTrainerFakeFull");
	UINT mod = 0, key = 0;
	auto settings = JTAppGetSettingsDirect();
	SysHlp::HotKeyCtlToKeyCode(settings->GetSettingInt(L"HotKeyShowHide", 1604), &mod, &key);
	RegisterHotKey(_hWnd, hotkeyShowHide, mod, key);
	SysHlp::HotKeyCtlToKeyCode(settings->GetSettingInt(L"HotKeyFakeFull", 1606), &mod, &key);
	RegisterHotKey(_hWnd, hotkeySwFull, mod, key);
	WM_TASKBARCREATED = RegisterWindowMessageW(L"TaskbarCreated");
	CreateTrayIcon();
	SetTimer(_hWnd, TIMER_TRAY_REPAIR, 2000, nullptr);
	hMenuTray = LoadMenuW(JTAppGetInstanceDirect(), MAKEINTRESOURCEW(IDR_MAINMENU));
	if (hMenuTray) {
		HMENU trayPopup = GetSubMenu(hMenuTray, 0);
		if (trayPopup) {
			// The legacy RC menu text was saved with the wrong code page. Replace
			// those labels at runtime with real wide strings before the menu is used.
			ModifyMenuW(trayPopup, IDM_SHOWMAIN, MF_BYCOMMAND | MF_STRING, IDM_SHOWMAIN, L"显示主窗口");
			ModifyMenuW(trayPopup, IDM_HELP, MF_BYCOMMAND | MF_STRING, IDM_HELP, L"帮助");
			ModifyMenuW(trayPopup, IDM_EXIT, MF_BYCOMMAND | MF_STRING, IDM_EXIT, L"退出程序");
		}
	}
	if (setTopMost) {
		bool bandApplied = false;
		if (!ApplyHighestPermittedTopmost(_hWnd, true, &bandApplied)) {
			setTopMost = false;
			topMostUiAccessBand = false;
		}
		else {
			topMostUiAccessBand = bandApplied;
		}
	}
	SyncTopmostKeepTimer();
	if (currentWorker) {
		currentWorker->Init();
		currentWorker->Start();
		advController = currentWorker->Running();
		currentLogger->LogInfo(L"Native controller started");
	}
	else {
		// Config/update windows can enter the UI without creating the worker.
		advController = false;
	}
}

void MainWindow::OnWmCommand(WPARAM wParam)
{
	const int command = LOWORD(wParam);
	if (command == kProcessPickerSearch) {
		// 搜索框的文本变了：同步回过滤器并重建列表。
		if (HIWORD(wParam) == EN_CHANGE) SyncProcessPickerFilterFromEdit();
		return;
	}
	if (command == IDC_TEACHER_STUDENTS && HIWORD(wParam) == LBN_SELCHANGE) {
		if (teacherBackend) {
			const int selected = static_cast<int>(SendMessageW(teacherStudentList, LB_GETCURSEL, 0, 0));
			teacherBackend->selected_ip = selected >= 0 && selected < static_cast<int>(teacherDisplayedIps.size())
				? teacherDisplayedIps[static_cast<size_t>(selected)] : std::string{};
			teacherBackend->latest_preview.clear();
			teacherBackend->displayed_preview.clear();
			teacherBackend->preview_bitmap.reset();
			teacherBackend->remote_bitmap.reset();
			teacherBackend->remote_sequence = 0;
		}
		LayoutTeacherControls();
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (command == IDC_NET_TEACHER) {
		LaunchEmbeddedTeacherGui();
		return;
	}
	// 区块里混着聊天输入框的 IDC_TEACHER_CHAT_INPUT：不过滤通知码的话，
	// 每敲一个字都会当成一次按钮命令，服务没开时结果栏会被「请先启动教师服务」刷满。
	if (HIWORD(wParam) == BN_CLICKED &&
		((command >= IDC_TEACHER_REFRESH && command <= IDC_TEACHER_REBOOT) ||
			command == IDC_TEACHER_VIEW || command == IDC_TEACHER_CHAT_SEND)) {
		HandleTeacherCommand(command);
		return;
	}
	switch (command) {
	case IDM_SHOWMAIN:
		ShowWindow(_hWnd, IsWindowVisible(_hWnd) ? SW_HIDE : SW_SHOW);
		if (IsWindowVisible(_hWnd)) SetForegroundWindow(_hWnd);
		break;
	case IDM_HELP:
		// 「使用帮助」页已删除，托盘这一项直接弹原有的帮助说明，
		// 不再跳转到已经不存在的页面（SelectPage(Page::Help) 现在编译不过）。
		ShowWindow(_hWnd, SW_SHOW);
		SetForegroundWindow(_hWnd);
		ShowHelp();
		break;
	case IDM_EXIT:
	case CMD_POWER_EXIT: {
		const bool exitConfirmed = ConfirmExit(_hWnd, darkMode);
		if (currentLogger) currentLogger->LogInfo(L"Exit confirm result=%d", exitConfirmed ? 1 : 0);
		if (!exitConfirmed) break;
		if (currentLogger) currentLogger->LogInfo(L"Exit requested from tray or power menu");
		isUserCancel = true;
		const BOOL cleanupCompleted = JTAppRequestRepositoryCleanupDirect();
		if (!cleanupCompleted && currentLogger)
			currentLogger->LogWarn(L"RepositoryCleanup: 用户退出清理未完全成功");
		DestroyWindow(_hWnd);
		break; }
	case CMD_POWER_SHUTDOWN:
		ShowAppConfirm(L"关闭计算机", L"确定关闭计算机？", L"关机", [this]() {
			// 拦的是"别人发起的关机"，自己点菜单当然要放行。
			allowShutdown = true;
			if (!ExitWindowsEx(EWX_SHUTDOWN | EWX_FORCE, 0)) {
				allowShutdown = false;
				ShowFastTip(L"关机请求没发出去，可能没有权限");
			}
		}, true, L"取消");
		break;
	case CMD_POWER_RESTART:
		ShowAppConfirm(L"重新启动计算机", L"确定重新启动计算机？", L"重启", [this]() {
			allowShutdown = true;
			if (!ExitWindowsEx(EWX_REBOOT | EWX_FORCE, 0)) {
				allowShutdown = false;
				ShowFastTip(L"重启请求没发出去，可能没有权限");
			}
		}, true, L"取消");
		break;
	case CMD_END_JIYU:
		// 「结束/启动」都是慢操作（杀进程、等退出、清扫上游、盯梢），一律排到
		// worker 后台线程：界面线程只发请求，结果和提示由 worker 回调推回来。
		if (currentWorker) {
			ShowFastTip(L"正在结束极域电子教室…");
			currentWorker->RequestEndEdu(kJiYuProductName);
		}
		break;
	case CMD_START_JIYU:
		if (currentWorker) {
			ShowFastTip(L"正在启动极域电子教室…");
			currentWorker->RequestStartEdu(kJiYuProductName);
		}
		break;
	case CMD_END_ALL:
		if (currentWorker) {
			ShowFastTip(L"正在结束全部电子教室…");
			currentWorker->RequestEndEdu(nullptr);
		}
		break;
	default:
		if (command >= CMD_END_EDU_BASE && command < CMD_END_EDU_BASE + kEduProductCount) {
			const wchar_t* product = kEduProducts[command - CMD_END_EDU_BASE].name;
			if (currentWorker) {
				ShowFastTip((L"正在结束" + std::wstring(product) + L"…").c_str());
				currentWorker->RequestEndEdu(product);
			}
			break;
		}
		if (command >= CMD_START_EDU_BASE && command < CMD_START_EDU_BASE + kEduProductCount) {
			const wchar_t* product = kEduProducts[command - CMD_START_EDU_BASE].name;
			if (currentWorker) {
				ShowFastTip((L"正在启动" + std::wstring(product) + L"…").c_str());
				currentWorker->RequestStartEdu(product);
			}
			break;
		}
		if (command >= IDC_NET_DETECT_PORT && command <= IDC_NET_SCAN)
			HandleNetworkCommand(command);
		break;
	}
}

void MainWindow::EnsureAnimationTimer()
{
	if (!_hWnd || animationTimerRunning) return;
	lastAnimationTick = GetTickCount64();
	animationTimerRunning = SetTimer(_hWnd, TIMER_ANIMATION, 16, nullptr) != 0;
}

void MainWindow::StartLaunchSplash()
{
	if (!_hWnd || launchSplashActive) return;
	if (!IsWindowVisible(_hWnd) || IsIconic(_hWnd)) return;
	launchSplashStart = GetTickCount64();
	launchSplashActive = true;
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FinishLaunchSplash()
{
	if (!launchSplashActive) return;
	launchSplashActive = false;
	if (_hWnd) InvalidateRect(_hWnd, nullptr, FALSE);
	OnLaunchSplashFinished();
}

void MainWindow::OnLaunchSplashFinished()
{
	// 顺序：许可协议优先（模态），同意后由 AcceptAgreement 接着尝试弹公告。
	PromptAgreementIfNeeded();
	TryShowNoticePopup();
}

void MainWindow::OnWmTimer(WPARAM timer)
{
	if (timer == TIMER_TOPMOST_KEEP) {
		if (!setTopMost || topMostUiAccessBand) {
			KillTimer(_hWnd, TIMER_TOPMOST_KEEP);
			topmostKeepTimerRunning = false;
			return;
		}
		// 菜单、AV 提示、进程选择器这些都是主窗口的 owned 弹窗，同样在
		// topmost 带上。这一拍再置顶会把它们压到主窗口下面，跳过。
		if (GetWindow(_hWnd, GW_ENABLEDPOPUP) != nullptr) return;
		if (!IsWindowVisible(_hWnd) || IsIconic(_hWnd)) return;
		SetWindowPos(_hWnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		return;
	}
	if (timer == TIMER_AUTO_UPDATE) {
		// 启动到托盘、或者被最小化着启动时先不查：更新确认是一张要人点的卡片，
		// 在看不见的窗口上弹出来只会一直挂到下次激活。等窗口真的露出来再查，
		// 定时器在这之前照旧每 2.5 秒回来看一眼。
		if (!IsWindowVisible(_hWnd) || IsIconic(_hWnd)) return;
		KillTimer(_hWnd, TIMER_AUTO_UPDATE);
		CheckForUpdate(false);
		return;
	}
	if (timer == TIMER_SERVICE_POLL) {
		PollEmbeddedTeacherGui();
		PollTeacherService();
		if (noticePopupPending) TryShowNoticePopup();
		return;
	}
	if (timer == TIMER_CHAT_POLL) {
		PollChatIfDue();
		return;
	}
	if (timer == TIMER_ANIMATION) {
		// 按真实时间推进，而不是每 tick 固定加一个量：定时器抖动时动画速度不变，
		// 从别的窗口切回来也不会突然"跳"一大步。
		const ULONGLONG now = GetTickCount64();
		const double delta = static_cast<double>(now - lastAnimationTick) / 1000.0;
		lastAnimationTick = now;
		const double dt = (std::max)(0.001, (std::min)(0.05, delta));
		bool needsPaint = false;

		// 启动动画在跑：每帧都要重画，时间到后交还给主界面。
		if (launchSplashActive) {
			if (now - launchSplashStart >= kLaunchSplashTotalMs) {
				launchSplashActive = false;
				OnLaunchSplashFinished();
			}
			needsPaint = true;
		}

		auto approach = [dt](float& value, float target, double timeConstant) {
			const float k = static_cast<float>(1.0 - std::exp(-dt / timeConstant));
			const float diff = target - value;
			if (std::fabs(diff) <= 0.002f) {
				const bool changed = value != target;
				value = target;
				return changed;
			}
			value += diff * k;
			return true;
		};

		if (pageMotion < 1.0) {
			pageMotion = (std::min)(1.0, pageMotion + dt / 0.26);
			needsPaint = true;
		}
		if (approach(navIndicator, static_cast<float>(static_cast<int>(page)), 0.075)) needsPaint = true;

		// 开关滑块还在路上就继续重绘；具体步进由 AnimateToggle 用 frameDelta 算。
		if (toggleAnimating) {
			toggleAnimating = false;
			needsPaint = true;
		}

		for (int i = 0; i < static_cast<int>(hoverProgress.size()); ++i) {
			const float target = hoverTarget == i ? 1.0f : 0.0f;
			if (approach(hoverProgress[i], target, 0.055)) needsPaint = true;
		}

		// 更新弹窗：入场淡入 + 进度条追赶目标值。目标由下载线程报回来，
		// 这里只做插值，进度条就不会一格一格地跳。
		if (UpdateDialogVisible()) {
			if (approach(updateDialog.appear, 1.0f, 0.06)) needsPaint = true;
			const float targetProgress = updateDialog.percent < 0
				? updateDialog.progress
				: (std::min)(1.0f, static_cast<float>(updateDialog.percent) / 100.0f);
			if (approach(updateDialog.progress, targetProgress, 0.09)) needsPaint = true;
			updateDialog.sweep += static_cast<float>(dt) * 0.55f;
			if (updateDialog.sweep >= 1.0f) updateDialog.sweep -= 1.0f;
			// 总长度未知时没有别的动画源，得自己续上重绘，否则高光停在原地。
			if (updateDialog.mode == UpdateDialogMode::Download && updateDialog.percent < 0) needsPaint = true;
		}

		// 进程选择器：只有入场淡入，没有持续动画。
		if (ProcessPickerVisible() && approach(processPicker.appear, 1.0f, 0.06)) needsPaint = true;
		if (ProtectDialogVisible() && approach(protectDialogAppear, 1.0f, 0.06)) needsPaint = true;
		if (AgreementDialogVisible() && approach(agreementDialogAppear, 1.0f, 0.06)) needsPaint = true;
		if (AppPromptVisible() && approach(appPrompt.appear, 1.0f, 0.06)) needsPaint = true;
		if (NoticePopupVisible() && approach(noticePopupAppear, 1.0f, 0.06)) needsPaint = true;
		// 有别的高优先级弹窗占着时公告先排队，等它关掉（定时器或关闭回调）再弹。
		if (noticePopupPending) TryShowNoticePopup();
		if (FeedbackDialogVisible() && approach(feedbackDialogAppear, 1.0f, 0.06)) {
			needsPaint = true;
			// 原生 EDIT 不能跟着淡入：底色铺到三成才露头，顺带把位置再校一次
			// （动画期间窗口可能被拖动或被系统改尺寸）。
			PositionFeedbackEdits();
		}
		if (page == Page::Market && MarketDialogVisible()) {
			if (approach(marketDialogAppear, 1.0f, 0.06)) needsPaint = true;
			PositionMarketEdits();
		}

		const bool toastAlive = !toastText.empty() && now <= toastUntil;
		if (!toastText.empty() && !toastAlive) {
			toastText.clear();
			needsPaint = true;
		}
		else if (toastAlive) {
			// 淡入和淡出都要逐帧重绘，最后 260 ms 才算结束。
			if (now < toastStart + 130 || now + 260 >= toastUntil) needsPaint = true;
		}

		if (!needsPaint) {
			// 没有任何动画在跑，停掉定时器；下次有交互动效时再开。
			KillTimer(_hWnd, TIMER_ANIMATION);
			animationTimerRunning = false;
			return;
		}
		if (IsWindowVisible(_hWnd) && !IsIconic(_hWnd))
			InvalidateRect(_hWnd, nullptr, FALSE);
	}
	else if (timer == TIMER_RERUN) {
		KillTimer(_hWnd, TIMER_RERUN);
		if (currentWorker) currentWorker->RunOperation(TrainerWorkerOp1);
	}
	else if (timer == TIMER_AUTO_SHUT && --autoShutSec < 0) {
		KillTimer(_hWnd, TIMER_AUTO_SHUT);
		ExitWindowsEx(EWX_SHUTDOWN | EWX_FORCE, 0);
	}
	else if (timer == TIMER_TRAY_REPAIR) {
		EnsureTrayIcon();
	}
	else if (timer == TIMER_UPDATE_RESTART) {
		// 「更新完成」露过一帧了，可以退场：新版本实例正等着互斥体接手。
		KillTimer(_hWnd, TIMER_UPDATE_RESTART);
		DestroyWindow(_hWnd);
	}
}

void MainWindow::OnWmHotKey(WPARAM id)
{
	if (id == static_cast<WPARAM>(hotkeyShowHide)) SendMessageW(_hWnd, WM_COMMAND, IDM_SHOWMAIN, 0);
	else if (id == static_cast<WPARAM>(hotkeySwFull) && currentWorker) currentWorker->SwitchFakeFull();
}

void MainWindow::OnWmUser(WPARAM, LPARAM lParam)
{
	if (lParam == WM_LBUTTONDBLCLK) SendMessageW(_hWnd, WM_COMMAND, IDM_SHOWMAIN, 0);
	else if (lParam == WM_RBUTTONDOWN && hMenuTray) {
		POINT point{};
		GetCursorPos(&point);
		SetForegroundWindow(_hWnd);
		TrackPopupMenu(GetSubMenu(hMenuTray, 0), TPM_RIGHTBUTTON, point.x, point.y, 0, _hWnd, nullptr);
	}
}

void MainWindow::OnWmDestroy()
{
	if (currentLogger) currentLogger->LogInfo(L"Main window destroy started");
	ShutdownEmbeddedTeacherGui();
	StopTeacherService();
	RemoveInputOriginHooks();
	SaveSettingsOnQuit();
	KillTimer(_hWnd, TIMER_ANIMATION);
	KillTimer(_hWnd, TIMER_SERVICE_POLL);
	KillTimer(_hWnd, TIMER_CHAT_POLL);
	animationTimerRunning = false;
	KillTimer(_hWnd, TIMER_TRAY_REPAIR);
	KillTimer(_hWnd, TIMER_TOPMOST_KEEP);
	KillTimer(_hWnd, TIMER_AUTO_UPDATE);
	topmostKeepTimerRunning = false;
	UnregisterHotKey(_hWnd, hotkeyShowHide);
	UnregisterHotKey(_hWnd, hotkeySwFull);
	if (trayIconRegistered) Shell_NotifyIconW(NIM_DELETE, &nid);
	trayIconRegistered = false;
	if (currentLogger) currentLogger->LogInfo(L"Main window destroy completed; leaving UI message loop");
	PostQuitMessage(0);
	_hWnd = nullptr;
}

void MainWindow::CreateTrayIcon()
{
	if (setDoNotShowTrayIcon || !_hWnd) return;
	nid.cbSize = sizeof(nid);
	nid.hWnd = _hWnd;
	nid.uID = 1;
	nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
	nid.uCallbackMessage = WM_USER;
	nid.hIcon = LoadIconW(JTAppGetInstanceDirect(), MAKEINTRESOURCEW(IDI_APP));
	wcscpy_s(nid.szTip, L"Dzjs Trainer");
	// Re-adding the same window/id is intentional: Explorer removes all
	// notification items when it restarts, and hostile software can remove an
	// item without affecting the owning process.
	trayIconRegistered = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
	if (trayIconRegistered) {
		Shell_NotifyIconW(NIM_MODIFY, &nid);
	}
}

void MainWindow::EnsureTrayIcon()
{
	if (setDoNotShowTrayIcon || !_hWnd) return;
	nid.cbSize = sizeof(nid);
	nid.hWnd = _hWnd;
	nid.uID = 1;
	nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
	nid.uCallbackMessage = WM_USER;
	nid.hIcon = LoadIconW(JTAppGetInstanceDirect(), MAKEINTRESOURCEW(IDI_APP));
	wcscpy_s(nid.szTip, L"Dzjs Trainer");
	if (trayIconRegistered && Shell_NotifyIconW(NIM_MODIFY, &nid)) return;
	trayIconRegistered = false;
	CreateTrayIcon();
}

void MainWindow::ShowTrayBalloon(LPCWSTR title, LPCWSTR text)
{
	if (setDoNotShowTrayIcon) return;
	nid.uFlags = NIF_INFO;
	nid.dwInfoFlags = NIIF_NONE;
	wcsncpy_s(nid.szInfoTitle, title, _TRUNCATE);
	wcsncpy_s(nid.szInfo, text, _TRUNCATE);
	Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void MainWindow::LogCallBack(const wchar_t* str, LogLevel level, LPARAM data)
{
	auto self = reinterpret_cast<MainWindow*>(data);
	if (self) self->WriteLogItem(str, level);
}

void MainWindow::WriteLogItem(const wchar_t* str, LogLevel level)
{
	{
		std::lock_guard<std::mutex> guard(stateMutex);
		logs.push_back({ str ? str : L"", level });
		if (logs.size() > 200) logs.erase(logs.begin(), logs.begin() + 50);
	}
	PostMessageW(_hWnd, WM_NATIVE_REFRESH, 0, 0);
}

int MainWindow::RunLoop()
{
	if (!isValid()) return -1;
	MSG message{};
	while (GetMessageW(&message, nullptr, 0, 0) > 0) {
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
	return static_cast<int>(message.wParam);
}

void MainWindow::Close()
{
	if (_hWnd) DestroyWindow(_hWnd);
}

// ---------------------------------------------------------------------------
// 「驱动管理」页
// ---------------------------------------------------------------------------

namespace {

struct DriverScanThreadParam {
	HWND window = nullptr;
};

DWORD WINAPI DriverScanThreadProc(LPVOID parameter)
{
	std::unique_ptr<DriverScanThreadParam> param(static_cast<DriverScanThreadParam*>(parameter));
	if (!param || !param->window) return 1;
	auto* result = new DmScanResult();
	DriverManager::Scan(result);
	if (!PostMessageW(param->window, WM_DRIVER_SCAN_DONE, 0, reinterpret_cast<LPARAM>(result))) {
		delete result;
	}
	return 0;
}

struct DriverUnloadThreadParam {
	HWND window = nullptr;
	DmDriver driver;
};

DWORD WINAPI DriverUnloadThreadProc(LPVOID parameter)
{
	std::unique_ptr<DriverUnloadThreadParam> param(static_cast<DriverUnloadThreadParam*>(parameter));
	if (!param || !param->window) return 1;
	auto* result = new DmUnloadResult();
	result->service = param->driver.service;
	result->ok = DriverManager::Unload(param->driver, &result->message);
	if (!PostMessageW(param->window, WM_DRIVER_UNLOAD_DONE, 0, reinterpret_cast<LPARAM>(result))) {
		delete result;
	}
	return 0;
}

struct DriverForceThreadParam {
	HWND window = nullptr;
	std::wstring service;
};

DWORD WINAPI DriverForceThreadProc(LPVOID parameter)
{
	std::unique_ptr<DriverForceThreadParam> param(static_cast<DriverForceThreadParam*>(parameter));
	if (!param || !param->window) return 1;
	auto* result = new DmForceResult();
	result->service = param->service;
	JTAppForceUnloadResult io = {};
	result->ok = JTAppForceUnloadDriverDirect(param->service.c_str(), &io) ? true : false;
	result->lastError = result->ok ? 0UL : GetLastError();
	result->status = io.status;
	result->detailStatus = io.detailStatus;
	result->stage = io.stage;
	result->resultFlags = io.resultFlags;
	result->devicesDeleted = io.devicesDeleted;
	// stage >= 3 说明 DriverUnload 已经成功跑过（抛异常时会停在 2）。
	result->unloaded = result->ok && result->stage >= 3UL;
	if (!PostMessageW(param->window, WM_DRIVER_FORCE_DONE, 0, reinterpret_cast<LPARAM>(result))) {
		delete result;
	}
	return 0;
}

const wchar_t* ForceFailureHint(LONG status)
{
	switch (static_cast<ULONG>(status)) {
	case 0xC0000034UL: return L"找不到该驱动的 DriverObject（可能未加载或已卸载）";
	case 0xC000003AUL: return L"找不到该驱动的对象路径";
	case 0xC0000061UL: return L"强拆授权令牌无效（内核验签未通过）";
	case 0xC0000022UL: return L"目标被拒绝强拆（系统关键驱动或本驱动自身）";
	case 0xC000007AUL: return L"该驱动没有 DriverUnload 例程";
	case 0xC0000184UL: return L"目标不是已加载的驱动映像";
	case 0xC00000A2UL: return L"设备对象仍被引用或挂载了下层设备，未删除";
	case 0xC0000024UL: return L"设备链不干净（设备不属于目标驱动），未删除";
	case 0xC0000010UL: return L"设备链成环，未删除";
	case 0x80000005UL: return L"设备对象超过 128 个，未删除";
	case 0x00000102UL: return L"等待拆解线程超时（15 秒），结果未知";
	case 0xC0000005UL: return L"DriverUnload 访问冲突";
	case 0xC000000DUL: return L"请求参数无效";
	case 0xC000009AUL: return L"内核内存不足";
	default: return L"";
	}
}


const wchar_t* DmGroupTitle(int group)
{
	switch (group) {
	case 0: return L"风险 · 正在挂载的过滤驱动";
	case 1: return L"其他第三方签名驱动（未挂载到设备栈）";
	default: return L"微软官方签名驱动（未挂载到设备栈）";
	}
}

} // namespace

void MainWindow::StartDriverScan(bool force)
{
	if (!_hWnd || dmScanRunning) return;
	if (!force && dmHasResult) return;
	auto* param = new DriverScanThreadParam();
	param->window = _hWnd;
	HANDLE thread = CreateThread(nullptr, 0, DriverScanThreadProc, param, 0, nullptr);
	if (!thread) {
		delete param;
		dmScanNote = L"无法启动扫描线程";
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	CloseHandle(thread);
	dmScanRunning = true;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FinishDriverScan(DmScanResult* result)
{
	dmScanRunning = false;
	if (!result) {
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	dmScanMs = result->elapsedMs;
	dmScanNote = result->scanNote;
	dmDrivers = std::move(result->drivers);
	delete result;
	dmHasResult = true;

	struct GroupCounts { int total = 0; int unloadable = 0; };
	GroupCounts groups[3];
	for (const DmDriver& driver : dmDrivers) {
		const int group = !driver.attachments.empty() ? 0 : (driver.trust == DmTrust::Microsoft ? 2 : 1);
		++groups[group].total;
		if (driver.canUnload) ++groups[group].unloadable;
	}

	dmItems.clear();
	int currentGroup = -1;
	for (int i = 0; i < static_cast<int>(dmDrivers.size()); ++i) {
		const DmDriver& driver = dmDrivers[static_cast<size_t>(i)];
		const int group = !driver.attachments.empty() ? 0 : (driver.trust == DmTrust::Microsoft ? 2 : 1);
		if (group != currentGroup) {
			currentGroup = group;
			DmItem header;
			header.header = true;
			header.title = DmGroupTitle(group);
			std::wstring count = L"共 " + std::to_wstring(groups[group].total) + L" 项";
			if (group == 0) {
				header.sub = count + L" · 全部按风险处理" +
					(groups[0].unloadable > 0
						? L"，其中非微软签名 " + std::to_wstring(groups[0].unloadable) + L" 项可卸载"
						: L"，均为微软官方组件");
			}
			else if (group == 1) {
				header.sub = count + L" · 均不是微软签名" +
					(groups[1].unloadable > 0 ? L"，" + std::to_wstring(groups[1].unloadable) + L" 项可卸载" : L"");
			}
			else {
				header.sub = count + L" · 仅列出，不提供卸载";
			}
			dmItems.push_back(std::move(header));
		}
		DmItem row;
		row.driver = i;
		dmItems.push_back(std::move(row));
	}
	dmTopItem = 0;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::ScrollDrivers(int notches)
{
	if (notches == 0 || dmMaxTop <= 0) return;
	const int next = (std::max)(0, (std::min)(dmMaxTop, dmTopItem - notches * 2));
	if (next == dmTopItem) return;
	dmTopItem = next;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::UnloadDriverAt(int driverIndex)
{
	if (dmUnloadRunning || dmForceRunning) return;
	if (driverIndex < 0 || driverIndex >= static_cast<int>(dmDrivers.size())) return;
	const DmDriver driver = dmDrivers[static_cast<size_t>(driverIndex)];
	if (driver.isOwn) {
		ShowFastTip(L"本程序驱动受保护，禁止卸载");
		return;
	}
	if (driver.trust == DmTrust::Microsoft || !driver.canUnload) return;
	std::wstring prompt = L"确定卸载驱动 " + driver.service + L"？\n\n"
		L"将先尝试停止该驱动，再删除它的服务注册（不可撤销）；"
		L"无法立即停止的会被标记删除，重启后彻底移除。\n"
		L"类过滤会先从 UpperFilters / LowerFilters 移除引用；"
		L"NDIS 过滤会先从网卡解绑；不删除驱动文件（.sys）。\n";
	if (driver.start <= 1) {
		prompt += L"\n注意：这是引导/系统启动类型驱动，卸载后重启若设备异常，需进安全模式或恢复环境处理。\n";
	}
	prompt += L"\n用途推测：" + driver.purpose + L"\n是否继续？";
	ShowAppConfirm(L"驱动管理 · 卸载确认", prompt, L"卸载", [this, driver]() {
		if (dmUnloadRunning || dmForceRunning) return;
		auto* param = new DriverUnloadThreadParam();
		param->window = _hWnd;
		param->driver = driver;
		dmUnloadRunning = true;
		dmActionStatus = L"正在卸载 " + driver.service + L"…";
		dmActionFailed = false;
		HANDLE thread = CreateThread(nullptr, 0, DriverUnloadThreadProc, param, 0, nullptr);
		if (!thread) {
			delete param;
			dmUnloadRunning = false;
			dmActionStatus = L"无法启动卸载线程";
			dmActionFailed = true;
		}
		else {
			CloseHandle(thread);
		}
		ShowFastTip(dmActionStatus.c_str());
		InvalidateRect(_hWnd, nullptr, FALSE);
	}, true, L"取消");
}

void MainWindow::FinishDriverUnload(DmUnloadResult* result)
{
	dmUnloadRunning = false;
	if (!result) {
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	const bool ok = result->ok;
	const std::wstring service = result->service;
	const std::wstring message = result->message;
	dmActionStatus = (ok ? L"已卸载 " : L"卸载失败 ") + service + L"：" + message;
	dmActionFailed = !ok;
	if (currentLogger) {
		if (ok) currentLogger->LogInfo(L"driver manager: unloaded %s (%s)", service.c_str(), message.c_str());
		else currentLogger->LogWarn(L"driver manager: unload %s failed: %s", service.c_str(), message.c_str());
	}
	delete result;
	ShowFastTip(dmActionStatus.c_str());
	// 卸载完立即重扫，清单里该行的状态 / 分组跟着更新。
	StartDriverScan(true);
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::ForceUnloadDriverAt(int driverIndex)
{
	if (dmForceRunning || dmUnloadRunning) return;
	if (driverIndex < 0 || driverIndex >= static_cast<int>(dmDrivers.size())) return;
	const DmDriver driver = dmDrivers[static_cast<size_t>(driverIndex)];
	if (driver.isOwn) {
		ShowFastTip(L"本程序驱动受保护，禁止强拆");
		return;
	}
	if (driver.trust == DmTrust::Microsoft) return;
	std::wstring prompt = L"确定对驱动 " + driver.service + L" 执行 DriverObject 强拆？\n\n"
		L"这会绕过 SCM / FltMgr 的停止握手，由内核直接操作该驱动的 DriverObject：\n"
		L"1. 封住 CREATE / READ / WRITE / DEVICE_CONTROL 入口\n"
		L"2. 直接调用该驱动的 DriverUnload\n"
		L"3. 删除残留的 DeviceObject，并把 DriverObject 标为临时对象\n"
		L"4. 不删除服务注册，也不删除 .sys 文件\n\n"
		L"驱动仍在处理 IRP、或仍有线程在驱动映像里运行时，强拆后可能立即蓝屏。\n"
		L"仅用于 SCM / FltMgr 拒绝卸载的第三方驱动，操作不可撤销。\n"
		L"内核会校验解锁令牌（ECDSA 签名，AES 加密内嵌），令牌无效直接拒绝。\n";
	if (!driver.attachments.empty()) {
		prompt += L"\n该驱动当前挂在设备栈上：" + driver.attachments[0].text + L"\n";
	}
	prompt += L"\n用途推测：" + driver.purpose + L"\n是否继续？";
	ShowAppConfirm(L"驱动管理 · 强拆确认", prompt, L"强拆", [this, driver]() {
		if (dmForceRunning || dmUnloadRunning) return;
		auto* param = new DriverForceThreadParam();
		param->window = _hWnd;
		param->service = driver.service;
		dmForceRunning = true;
		dmActionStatus = L"正在强拆 " + driver.service + L"…";
		dmActionFailed = false;
		HANDLE thread = CreateThread(nullptr, 0, DriverForceThreadProc, param, 0, nullptr);
		if (!thread) {
			delete param;
			dmForceRunning = false;
			dmActionStatus = L"无法启动强拆线程";
			dmActionFailed = true;
		}
		else {
			CloseHandle(thread);
		}
		ShowFastTip(dmActionStatus.c_str());
		InvalidateRect(_hWnd, nullptr, FALSE);
	}, true, L"取消");
}

void MainWindow::FinishDriverForce(DmForceResult* result)
{
	dmForceRunning = false;
	if (!result) {
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	const DmForceResult r = *result;
	delete result;

	std::wstring message;
	bool ok = false;
	if (!r.ok) {
		if (r.lastError == ERROR_INVALID_DATA) {
			message = L"解锁令牌缺失或无法解密，无法授权强拆";
		}
		else {
			wchar_t buffer[96] = {};
			swprintf_s(buffer, L"调用内核接口失败（错误 %lu）", r.lastError);
			message = buffer;
		}
	}
	else if (r.status >= 0 && r.stage >= 5UL) {
		ok = true;
		wchar_t buffer[160] = {};
		swprintf_s(buffer, L"已调用 DriverUnload，删除 %lu 个设备对象并设为临时对象", r.devicesDeleted);
		message = buffer;
	}
	else {
		const wchar_t* hint = ForceFailureHint(r.status);
		wchar_t code[32] = {};
		swprintf_s(code, L"0x%08lX", static_cast<unsigned long>(r.status));
		message = hint[0]
			? std::wstring(hint) + L"（" + code + L"）"
			: L"NTSTATUS " + std::wstring(code);
		if (r.unloaded) message = L"DriverUnload 已调用，但后续清理失败：" + message;
	}
	dmActionStatus = (ok ? L"已强拆 " : L"强拆失败 ") + r.service + L"：" + message;
	dmActionFailed = !ok;
	if (currentLogger) {
		if (ok) {
			currentLogger->LogInfo(
				L"driver manager: force unloaded %s (stage=%lu devices=%lu flags=0x%lX)",
				r.service.c_str(), r.stage, r.devicesDeleted, r.resultFlags);
		}
		else {
			currentLogger->LogWarn(
				L"driver manager: force unload %s failed: ok=%d status=0x%08lX detail=0x%08lX stage=%lu flags=0x%lX err=%lu",
				r.service.c_str(), r.ok ? 1 : 0,
				static_cast<unsigned long>(r.status),
				static_cast<unsigned long>(r.detailStatus),
				r.stage, r.resultFlags, r.lastError);
		}
	}
	ShowFastTip(dmActionStatus.c_str());
	StartDriverScan(true);
	InvalidateRect(_hWnd, nullptr, FALSE);
}

int MainWindow::HitDriversPageAt(POINT point) const
{
	if (page != Page::DriverMgr) return -1;
	if (Hit(dmOwnUnloadRect, point)) return kDriverOwnUnload;
	if (Hit(dmRefreshRect, point)) return kDriverRefresh;
	if (Hit(dmTitleRefreshRect, point)) return kDriverTitleRefresh;
	for (int slot = 0; slot < kDriverMaxRows; ++slot) {
		if (Hit(dmRowRects[slot], point)) return kDriverRowFirst + slot;
	}
	for (int slot = 0; slot < kDriverMaxRows; ++slot) {
		if (Hit(dmForceRects[slot], point)) return kDriverForceFirst + slot;
	}
	return -1;
}

void MainWindow::PaintDrivers(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const bool d = darkMode;
	const Color titleColor = C(d, 30, 36, 33, 225, 233, 229);
	const Color mutedColor = C(d, 116, 125, 120, 146, 158, 152);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);
	const Color warnColor = C(d, 146, 96, 14, 236, 189, 118);

	const float cardH = static_cast<float>(height) - y - 20.0f;
	const float sideW = 268.0f;
	const float leftW = w - sideW - 16.0f;

	// 左侧清单卡
	SoftShadow(g, RectF(x, y, leftW, cardH), 12, d);
	FillRound(g, RectF(x, y, leftW, cardH), 12, C(d, 255, 255, 255, 33, 40, 37));
	DrawIcon(g, 16, x + 26, y + 20, primary, 20);
	Text(g, L"驱动与过滤项", x + 56, y + 17, 200, 26, 16, FontStyleBold, titleColor);
	dmTitleRefreshRect = ToRect(RectF(x + leftW - 100.0f, y + 14.0f, 82.0f, 28.0f));
	PaintButton(g, RectF(x + leftW - 100.0f, y + 14.0f, 82.0f, 28.0f),
		dmScanRunning ? L"扫描中…" : L"刷新", kDriverTitleRefresh, ButtonStyle::Tonal, 12, -1, !dmScanRunning);

	int attached = 0, third = 0, ms = 0, unloadable = 0;
	for (const DmDriver& driver : dmDrivers) {
		if (!driver.attachments.empty()) ++attached;
		else if (driver.trust == DmTrust::Microsoft) ++ms;
		else ++third;
		if (driver.canUnload) ++unloadable;
	}
	wchar_t summary[256] = {};
	if (dmScanRunning) {
		wcscpy_s(summary, L"正在扫描驱动、挂载点和签名…");
	}
	else if (!dmHasResult) {
		wcscpy_s(summary, L"进入本页会自动扫描一次");
	}
	else {
		swprintf_s(summary, L"挂载风险 %d · 其他第三方 %d · 微软官方 %d（共 %zu 项，耗时 %llu ms）",
			attached, third, ms, dmDrivers.size(), dmScanMs);
	}
	TextSingleLine(g, summary, x + 56, y + 45, leftW - 78, 16, 10, FontStyleRegular, mutedColor);

	const float rowTop = y + 76.0f;
	const float bottomReserve = dmActionStatus.empty() ? 14.0f : 34.0f;
	const float listH = (std::max)(80.0f, y + cardH - bottomReserve - rowTop);
	dmListRect = ToRect(RectF(x + 18, rowTop, leftW - 44, listH));

	for (RECT& rect : dmRowRects) rect = {};
	for (int& slot : dmRowDriver) slot = -1;
	for (RECT& rect : dmForceRects) rect = {};
	for (int& slot : dmForceDriver) slot = -1;
	dmVisibleRowCount = 0;
	dmForceRowCount = 0;
	dmMaxTop = 0;

	if (dmHasResult && !dmItems.empty()) {
		auto itemHeight = [this](int index) -> float {
			return dmItems[static_cast<size_t>(index)].header ? 40.0f : 56.0f;
		};
		// 从末尾往前累加：滚到底时首项最远能停在哪。
		float tail = 0.0f;
		int maxTop = 0;
		const int itemCount = static_cast<int>(dmItems.size());
		for (int i = itemCount - 1; i >= 0; --i) {
			if (tail >= listH) { maxTop = i + 1; break; }
			tail += itemHeight(i);
		}
		dmMaxTop = (std::max)(0, (std::min)(maxTop, (std::max)(0, itemCount - 1)));
		dmTopItem = (std::max)(0, (std::min)(dmTopItem, dmMaxTop));

		const float rowX = x + 18.0f;
		const float rowW = leftW - 44.0f;
		float ry = rowTop;
		for (int i = dmTopItem; i < itemCount; ++i) {
			const float ih = itemHeight(i);
			if (ry + ih > rowTop + listH + 0.5f) break;
			const DmItem& item = dmItems[static_cast<size_t>(i)];
			if (item.header) {
				TextSingleLine(g, item.title.c_str(), rowX + 6, ry + 2, rowW - 12, 18, 12, FontStyleBold, titleColor);
				TextSingleLine(g, item.sub.c_str(), rowX + 6, ry + 20, rowW - 12, 16, 10, FontStyleRegular, mutedColor);
				ry += ih;
				continue;
			}
			const DmDriver& driver = dmDrivers[static_cast<size_t>(item.driver)];
			const bool risk = !driver.attachments.empty();
			const bool isThird = driver.trust != DmTrust::Microsoft;
			const Color accent = risk ? (isThird ? errorColor : warnColor) : (isThird ? primary : mutedColor);
			FillRound(g, RectF(rowX, ry, rowW, 50.0f), 10, C(d, 247, 250, 248, 42, 50, 47));
			FillRound(g, RectF(rowX, ry + 12.0f, 4.0f, 26.0f), 2, accent);

			const float nameW = (std::max)(96.0f, (std::min)(178.0f, rowW * 0.34f));
			TextSingleLine(g, driver.service.c_str(), rowX + 16, ry + 6, nameW, 20, 12, FontStyleBold, titleColor);
			const bool hasUnload = driver.canUnload && !driver.isOwn;
			const bool hasForce = driver.trust != DmTrust::Microsoft && !driver.isOwn;
			const bool twoButtons = hasUnload && hasForce;
			const float purposeReserve = twoButtons ? 158.0f : ((hasUnload || hasForce) ? 104.0f : 18.0f);
			const float detailReserve = twoButtons ? 136.0f : ((hasUnload || hasForce) ? 96.0f : 0.0f);
			const float purposeX = rowX + 16 + nameW + 8;
			const float purposeW = rowW - (purposeX - rowX) - purposeReserve;
			TextSingleLine(g, driver.purpose.c_str(), purposeX, ry + 7, (std::max)(40.0f, purposeW), 20, 11,
				FontStyleBold, accent);

			std::wstring detail;
			if (driver.isOwn) {
				detail = L"受保护：本程序驱动（禁止卸载/强拆） · ";
			}
			else if (driver.trust != DmTrust::Microsoft && !driver.canUnload && !driver.unloadBlock.empty()) {
				detail = L"无法卸载：" + driver.unloadBlock + L" · ";
			}
			detail += L"签名：" + driver.signer;
			if (!driver.vendor.empty() && _wcsicmp(driver.vendor.c_str(), L"Microsoft") != 0) {
				detail += L" · 归属：" + driver.vendor;
			}
			if (!driver.attachments.empty()) {
				detail += L" · ";
				for (size_t a = 0; a < driver.attachments.size(); ++a) {
					if (a) detail += L"；";
					detail += driver.attachments[a].text;
				}
			}
			else if (!driver.running) {
				detail += L" · 未运行";
			}
			if (!driver.resolvedPath.empty()) detail += L" · " + driver.resolvedPath;
			else if (!driver.imagePath.empty()) detail += L" · " + driver.imagePath;
			TextSingleLine(g, detail.c_str(), rowX + 16, ry + 28,
				(std::max)(60.0f, rowW - 32.0f - detailReserve), 16, 10, FontStyleRegular, mutedColor);

			const float rowRight = rowX + rowW;
			if (hasUnload && dmVisibleRowCount < kDriverMaxRows) {
				const int slot = dmVisibleRowCount;
				const RectF buttonRect = twoButtons
					? RectF(rowRight - 76.0f, ry + 11.0f, 62.0f, 28.0f)
					: RectF(rowRight - 92.0f, ry + 11.0f, 78.0f, 28.0f);
				dmRowRects[slot] = ToRect(buttonRect);
				dmRowDriver[slot] = item.driver;
				++dmVisibleRowCount;
				PaintButton(g, buttonRect, L"卸载", kDriverRowFirst + slot, ButtonStyle::Danger, 14, -1,
					!dmUnloadRunning && !dmForceRunning);
			}
			if (hasForce && dmForceRowCount < kDriverMaxRows) {
				const int slot = dmForceRowCount;
				const RectF buttonRect = twoButtons
					? RectF(rowRight - 146.0f, ry + 11.0f, 62.0f, 28.0f)
					: RectF(rowRight - 92.0f, ry + 11.0f, 78.0f, 28.0f);
				dmForceRects[slot] = ToRect(buttonRect);
				dmForceDriver[slot] = item.driver;
				++dmForceRowCount;
				PaintButton(g, buttonRect, L"强拆", kDriverForceFirst + slot, ButtonStyle::Danger, 14, -1,
					!dmForceRunning && !dmUnloadRunning);
			}
			ry += ih;
		}

		if (dmMaxTop > 0) {
			const float trackX = x + leftW - 13.0f;
			const float trackY = rowTop + 4.0f;
			const float trackH = listH - 8.0f;
			const float fraction = static_cast<float>(dmTopItem) / static_cast<float>(dmMaxTop);
			const float thumbH = (std::max)(24.0f, trackH * 10.0f / static_cast<float>(itemCount));
			const float thumbY = trackY + (trackH - thumbH) * fraction;
			FillRound(g, RectF(trackX, trackY, 4.0f, trackH), 2, C(d, 212, 220, 216, 69, 78, 74));
			FillRound(g, RectF(trackX, thumbY, 4.0f, thumbH), 2, primary);
		}
	}
	else if (dmHasResult) {
		Text(g, L"没有枚举到驱动", x + 26, rowTop + 18, leftW - 52, 20, 12, FontStyleRegular, mutedColor);
	}

	if (!dmActionStatus.empty()) {
		TextSingleLine(g, dmActionStatus.c_str(), x + 24, y + cardH - 27.0f, leftW - 48, 18, 10,
			dmActionFailed ? FontStyleBold : FontStyleRegular, dmActionFailed ? errorColor : primary);
	}
	else if (!dmScanNote.empty()) {
		TextSingleLine(g, dmScanNote.c_str(), x + 24, y + cardH - 27.0f, leftW - 48, 18, 10,
			FontStyleRegular, warnColor);
	}

	// 右侧：上半是「本程序驱动」单独状态面板，下半是扫描概况。
	const float tx = x + leftW + 16.0f;
	const float ownH = 176.0f;
	SoftShadow(g, RectF(tx, y, sideW, ownH), 12, d);
	FillRound(g, RectF(tx, y, sideW, ownH), 12, C(d, 255, 255, 255, 33, 40, 37));
	Text(g, L"本程序驱动", tx + 22, y + 14, 140, 24, 14, FontStyleBold, titleColor);
	{
		const DriverStatusInfo& status = CurrentDriverStatus();
		const wchar_t* stateText = L"未安装";
		Color stateColor = mutedColor;
		if (status.handleOpen || status.serviceRunning) {
			stateText = status.handleOpen ? L"已连接" : L"运行中";
			stateColor = primary;
		}
		else if (status.serviceExists) {
			stateText = L"已停止";
			stateColor = warnColor;
		}
		Text(g, stateText, tx + sideW - 104.0f, y + 18, 80.0f, 18, 11, FontStyleBold, stateColor, StringAlignmentFar);

		// 卸载驱动按钮：和防护策略页的主驱动开关同一套授权卸载。
		const bool active = status.handleOpen || status.serviceRunning;
		const RectF ownButton(tx + 18.0f, y + 46.0f, sideW - 36.0f, 36.0f);
		dmOwnUnloadRect = ToRect(ownButton);
		PaintButton(g, ownButton, L"卸载驱动", kDriverOwnUnload, ButtonStyle::Danger, 12, -1,
			active && !dmUnloadRunning && !dmForceRunning);

		const std::wstring service = status.serviceName.empty() ? std::wstring(L"—") : status.serviceName;
		const bool installed = status.serviceExists || status.serviceRunning || status.handleOpen;
		std::wstring latency = L"—";
		const bool latencyOk = status.handleOpen && status.latencyUs >= 0;
		if (latencyOk) {
			WCHAR text[32] = {};
			if (status.latencyUs < 1000) swprintf_s(text, L"%.2f ms", status.latencyUs / 1000.0);
			else if (status.latencyUs < 10000) swprintf_s(text, L"%.1f ms", status.latencyUs / 1000.0);
			else swprintf_s(text, L"%d ms", (status.latencyUs + 500) / 1000);
			latency = text;
		}
		const wchar_t* rowLabel[3] = { L"服务名", L"是否安装", L"通信延迟" };
		const std::wstring rowValue[3] = {
			service,
			installed ? L"已安装" : L"未安装",
			latency,
		};
		const Color rowColor[3] = {
			titleColor,
			installed ? primary : warnColor,
			latencyOk ? primary : mutedColor,
		};
		for (int i = 0; i < 3; ++i) {
			const float rowY = y + 94.0f + i * 26.0f;
			TextSingleLine(g, rowLabel[i], tx + 22, rowY, 64, 16, 10, FontStyleRegular, mutedColor);
			TextSingleLine(g, rowValue[i].c_str(), tx + 88, rowY - 1.0f, sideW - 110, 18, 11, FontStyleBold, rowColor[i]);
		}
	}

	const float scanY = y + ownH + 12.0f;
	const float scanH = (std::max)(240.0f, cardH - ownH - 12.0f);
	SoftShadow(g, RectF(tx, scanY, sideW, scanH), 12, d);
	FillRound(g, RectF(tx, scanY, sideW, scanH), 12, C(d, 255, 255, 255, 33, 40, 37));
	Text(g, L"扫描概况", tx + 22, scanY + 16, 200, 24, 14, FontStyleBold, titleColor);
	dmRefreshRect = ToRect(RectF(tx + 18, scanY + 52, sideW - 36, 38));
	PaintButton(g, RectF(tx + 18, scanY + 52, sideW - 36, 38),
		dmScanRunning ? L"正在扫描…" : L"重新扫描", kDriverRefresh, ButtonStyle::Tonal, 18, -1, !dmScanRunning);

	float sy = scanY + 108.0f;
	auto statRow = [&](const wchar_t* label, int value, const Color& valueColor) {
		wchar_t number[24] = {};
		swprintf_s(number, L"%d", value);
		TextSingleLine(g, label, tx + 22, sy + 2, sideW - 84, 18, 11, FontStyleRegular, mutedColor);
		Text(g, number, tx + sideW - 80, sy, 58, 20, 13, FontStyleBold, valueColor, StringAlignmentFar);
		sy += 30.0f;
	};
	statRow(L"风险（挂载中的过滤驱动）", attached, errorColor);
	statRow(L"其他第三方签名", third, primary);
	statRow(L"微软官方签名", ms, mutedColor);
	statRow(L"可卸载（非微软）", unloadable, titleColor);

	sy += 10.0f;
	Text(g, L"判定与操作", tx + 22, sy, 200, 22, 12, FontStyleBold, titleColor);
	sy += 24.0f;
	static const wchar_t* const kNotes[] = {
		L"· 风险项 = 挂在设备栈上的过滤驱动",
		L"  （minifilter / 类过滤 / NDIS / WFP）",
		L"· 归属看签名主体和已知电子教室驱动表",
		L"· 卸载 = 停驱动 + 删服务注册，不删 .sys",
		L"  类过滤先摘清单，NDIS 先解绑网卡",
		L"· 强拆 = 绕过 SCM 直接拆 DriverObject",
		L"  需解锁令牌授权；目标仍活动时可能蓝屏",
		L"· 本程序驱动禁止卸载 / 强拆",
	};
	for (const wchar_t* line : kNotes) {
		TextSingleLine(g, line, tx + 22, sy, sideW - 44, 16, 10, FontStyleRegular, mutedColor);
		sy += 20.0f;
	}
}

// ---------------------------------------------------------------------------
// 「聊天室」与「应用市场」
//
// 请求格式、加密信封与票据都在 DzjsTrainerUpdater（JUpdater_ApiCallUtf8）；
// 下载、SHA-256、URL 白名单同样复用更新器的导出。这里只负责：
//   · UTF-8 / JSON 编解码（响应很小，不引第三方库）
//   · 后台线程 + PostMessage 收结果
//   · 页面绘制、输入框、下载后的解压与运行
// ---------------------------------------------------------------------------

namespace {

constexpr int kChatOpLogin = 1;
constexpr int kChatOpRegister = 2;
constexpr int kChatOpSend = 3;
constexpr int kChatOpPoll = 4;
constexpr int kChatOpMe = 5;
constexpr int kChatOpFile = 6; // 下载聊天文件

std::string ChatUtf8(const std::wstring& text)
{
	if (text.size() > 0x7FFFFFFF) return std::string();
	const int count = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
		nullptr, 0, nullptr, nullptr);
	if (count <= 0) return std::string();
	std::string out(static_cast<size_t>(count), '\0');
	WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
		&out[0], count, nullptr, nullptr);
	return out;
}

std::wstring ChatWide(const std::string& text)
{
	if (text.size() > 0x7FFFFFFF) return std::wstring();
	const int count = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
		nullptr, 0);
	if (count <= 0) return std::wstring();
	std::wstring out(static_cast<size_t>(count), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
		&out[0], count);
	return out;
}

// 带引号的 JSON 字符串字面量（UTF-8 字节）。
std::string ChatQuote(const std::wstring& text)
{
	return std::string("\"") + ChatUtf8(JsonEscape(text)) + "\"";
}

std::wstring TrimText(const std::wstring& text)
{
	size_t begin = 0, end = text.size();
	while (begin < end && (text[begin] == L' ' || text[begin] == L'\t' ||
		text[begin] == L'\r' || text[begin] == L'\n')) ++begin;
	while (end > begin && (text[end - 1] == L' ' || text[end - 1] == L'\t' ||
		text[end - 1] == L'\r' || text[end - 1] == L'\n')) --end;
	return text.substr(begin, end - begin);
}

std::wstring FormatChatTime(long long unixSeconds)
{
	time_t value = static_cast<time_t>(unixSeconds);
	struct tm local{};
	if (localtime_s(&local, &value) != 0) return std::wstring();
	wchar_t text[16] = {};
	swprintf_s(text, L"%02d:%02d", local.tm_hour, local.tm_min);
	return text;
}

std::wstring FormatSizeText(unsigned long long bytes)
{
	wchar_t text[48] = {};
	if (bytes >= 1024ULL * 1024ULL) swprintf_s(text, L"%.1f MB", bytes / (1024.0 * 1024.0));
	else if (bytes >= 1024ULL) swprintf_s(text, L"%.0f KB", bytes / 1024.0);
	else swprintf_s(text, L"%llu B", bytes);
	return text;
}

bool ChatIsExpiredMessage(const std::wstring& message)
{
	return message.find(L"过期") != std::wstring::npos ||
		message.find(L"重新登录") != std::wstring::npos ||
		message.find(L"令牌") != std::wstring::npos;
}

template <typename MessageT>
bool ChatMessageVisibleIn(const MessageT& message, const std::wstring& target)
{
	if (target.empty()) return message.to.empty();
	if (message.to.empty()) return false;
	return lstrcmpiW(message.to.c_str(), target.c_str()) == 0 ||
		lstrcmpiW(message.name.c_str(), target.c_str()) == 0;
}

// 标准 base64（带 = 填充）。上传 zip 时把二进制塞进 JSON 字符串。
std::string ChatBase64(const std::string& bytes)
{
	static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve(((bytes.size() + 2) / 3) * 4);
	size_t i = 0;
	while (i + 2 < bytes.size()) {
		const unsigned value = (static_cast<unsigned char>(bytes[i]) << 16) |
			(static_cast<unsigned char>(bytes[i + 1]) << 8) |
			static_cast<unsigned char>(bytes[i + 2]);
		out.push_back(kTable[(value >> 18) & 63]);
		out.push_back(kTable[(value >> 12) & 63]);
		out.push_back(kTable[(value >> 6) & 63]);
		out.push_back(kTable[value & 63]);
		i += 3;
	}
	if (i < bytes.size()) {
		unsigned value = static_cast<unsigned char>(bytes[i]) << 16;
		if (i + 1 < bytes.size()) value |= static_cast<unsigned char>(bytes[i + 1]) << 8;
		out.push_back(kTable[(value >> 18) & 63]);
		out.push_back(kTable[(value >> 12) & 63]);
		out.push_back(i + 1 < bytes.size() ? kTable[(value >> 6) & 63] : '=');
		out.push_back('=');
	}
	return out;
}

bool ChatBase64Decode(const std::string& text, std::string& bytes)
{
	bytes.clear();
	if (text.empty()) return false;
	static const int kMap[256] = {
		-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
		-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, 62,-1,-1,-1, 63, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1,-1,-1,-1,-1,-1,
		-1,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, -1,-1,-1,-1,-1,
		-1, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1,-1,-1,-1,-1,
		-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
		-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
		-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
		-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
	};
	unsigned value = 0;
	int bits = 0;
	for (char ch : text) {
		if (ch == '=' || ch == '\r' || ch == '\n' || ch == ' ') continue;
		const int digit = kMap[static_cast<unsigned char>(ch)];
		if (digit < 0) return false;
		value = (value << 6) | static_cast<unsigned>(digit);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			bytes.push_back(static_cast<char>((value >> bits) & 0xFF));
		}
	}
	return !bytes.empty();
}

// 聊天文件保存在 %LOCALAPPDATA%\DzjsTrainer\ChatFiles；文件名前加 md5 前缀避免重名。
std::wstring ChatDownloadsRoot()
{
	wchar_t buffer[MAX_PATH] = {};
	DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, _countof(buffer));
	std::wstring base;
	if (length > 0 && length < _countof(buffer)) base.assign(buffer, length);
	else {
		length = GetEnvironmentVariableW(L"USERPROFILE", buffer, _countof(buffer));
		if (length > 0 && length < _countof(buffer)) { base.assign(buffer, length); base += L"\\AppData\\Local"; }
	}
	if (base.empty()) base = L".";
	return base + L"\\DzjsTrainer\\ChatFiles";
}

std::wstring ChatDownloadPath(const std::wstring& md5, const std::wstring& name)
{
	std::wstring clean;
	for (wchar_t ch : name) {
		if (ch < 0x20 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
			ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') clean.push_back(L'_');
		else clean.push_back(ch);
	}
	if (clean.empty()) clean = L"file";
	if (clean.size() > 80) clean.resize(80);
	const std::wstring prefix = md5.size() >= 8 ? md5.substr(0, 8) + L"_" : std::wstring();
	return ChatDownloadsRoot() + L"\\" + prefix + clean;
}

bool ReadFileBytesLimited(const std::wstring& path, unsigned long long maxBytes,
	std::string& bytes, std::wstring& error)
{
	bytes.clear();
	error.clear();
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		error = L"无法打开文件";
		return false;
	}
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0) {
		CloseHandle(file);
		error = L"文件是空的";
		return false;
	}
	if (static_cast<unsigned long long>(size.QuadPart) > maxBytes) {
		CloseHandle(file);
		error = L"文件太大了";
		return false;
	}
	bytes.resize(static_cast<size_t>(size.QuadPart));
	size_t done = 0;
	while (done < bytes.size()) {
		const DWORD want = static_cast<DWORD>((std::min)(bytes.size() - done, static_cast<size_t>(1u << 20)));
		DWORD read = 0;
		if (!ReadFile(file, &bytes[done], want, &read, nullptr) || read == 0) {
			CloseHandle(file);
			bytes.clear();
			error = L"读取文件失败";
			return false;
		}
		done += read;
	}
	CloseHandle(file);
	return true;
}

constexpr unsigned long long kMarketUploadMaxZip = 5ull * 1024ull * 1024ull;
constexpr unsigned long long kChatFileMax = 5ull * 1024ull * 1024ull; // 聊天文件 / 图片上限 5 MB

// ---------------------------------------------------------------- 极简 JSON
// 只覆盖对象/数组/字符串/数字/布尔/null。响应来自自家服务器，但仍按不可信
// 数据解析：深度上限、越界检查、非法转义一律返回失败。

struct JsonValue {
	enum class Type { Null, Bool, Number, String, Array, Object };
	Type type = Type::Null;
	bool boolean = false;
	double number = 0.0;
	std::wstring string;
	std::vector<JsonValue> array;
	std::vector<std::pair<std::wstring, JsonValue>> object;

	const JsonValue* Find(const wchar_t* key) const {
		if (type != Type::Object) return nullptr;
		for (const auto& entry : object) {
			if (entry.first == key) return &entry.second;
		}
		return nullptr;
	}
	std::wstring Str(const wchar_t* key, const wchar_t* fallback = L"") const {
		const JsonValue* value = Find(key);
		return value && value->type == Type::String ? value->string : std::wstring(fallback);
	}
	long long Int(const wchar_t* key, long long fallback = 0) const {
		const JsonValue* value = Find(key);
		if (!value) return fallback;
		if (value->type == Type::Number) return static_cast<long long>(value->number);
		if (value->type == Type::String) return _wtoi64(value->string.c_str());
		return fallback;
	}
	bool Bool(const wchar_t* key, bool fallback = false) const {
		const JsonValue* value = Find(key);
		if (!value) return fallback;
		if (value->type == Type::Bool) return value->boolean;
		if (value->type == Type::Number) return value->number != 0.0;
		return fallback;
	}
};

class JsonReader {
public:
	explicit JsonReader(const std::wstring& source) : text(source) {}
	bool Parse(JsonValue& out) {
		Skip();
		if (!ParseValue(out, 0)) return false;
		Skip();
		return true;
	}
private:
	const std::wstring& text;
	size_t pos = 0;

	void Skip() {
		while (pos < text.size() && (text[pos] == L' ' || text[pos] == L'\t' ||
			text[pos] == L'\r' || text[pos] == L'\n')) ++pos;
	}
	bool Literal(const wchar_t* word) {
		const size_t length = wcslen(word);
		if (pos + length > text.size()) return false;
		if (text.compare(pos, length, word) != 0) return false;
		pos += length;
		return true;
	}
	static int HexDigit(wchar_t ch) {
		if (ch >= L'0' && ch <= L'9') return ch - L'0';
		if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
		if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
		return -1;
	}
	bool ParseHex4(unsigned& value) {
		if (pos + 4 > text.size()) return false;
		value = 0;
		for (int i = 0; i < 4; ++i) {
			const int digit = HexDigit(text[pos + i]);
			if (digit < 0) return false;
			value = value * 16 + static_cast<unsigned>(digit);
		}
		pos += 4;
		return true;
	}
	bool ParseString(std::wstring& out) {
		if (pos >= text.size() || text[pos] != L'"') return false;
		++pos;
		out.clear();
		while (pos < text.size()) {
			const wchar_t ch = text[pos++];
			if (ch == L'"') return true;
			if (ch != L'\\') { out.push_back(ch); continue; }
			if (pos >= text.size()) return false;
			const wchar_t esc = text[pos++];
			switch (esc) {
			case L'"': out.push_back(L'"'); break;
			case L'\\': out.push_back(L'\\'); break;
			case L'/': out.push_back(L'/'); break;
			case L'b': out.push_back(L'\b'); break;
			case L'f': out.push_back(L'\f'); break;
			case L'n': out.push_back(L'\n'); break;
			case L'r': out.push_back(L'\r'); break;
			case L't': out.push_back(L'\t'); break;
			case L'u': {
				unsigned code = 0;
				if (!ParseHex4(code)) return false;
				if (code >= 0xD800 && code <= 0xDBFF && pos + 1 < text.size() &&
					text[pos] == L'\\' && text[pos + 1] == L'u') {
					const size_t save = pos;
					pos += 2;
					unsigned low = 0;
					if (ParseHex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
						code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
					}
					else {
						pos = save;
					}
				}
				if (code >= 0x10000) {
					code -= 0x10000;
					out.push_back(static_cast<wchar_t>(0xD800 + (code >> 10)));
					out.push_back(static_cast<wchar_t>(0xDC00 + (code & 0x3FF)));
				}
				else {
					out.push_back(static_cast<wchar_t>(code));
				}
				break;
			}
			default: return false;
			}
		}
		return false;
	}
	bool ParseValue(JsonValue& out, int depth) {
		if (depth > 24) return false;
		Skip();
		if (pos >= text.size()) return false;
		const wchar_t ch = text[pos];
		if (ch == L'{') {
			++pos;
			out.type = JsonValue::Type::Object;
			Skip();
			if (pos < text.size() && text[pos] == L'}') { ++pos; return true; }
			for (;;) {
				Skip();
				std::wstring key;
				if (!ParseString(key)) return false;
				Skip();
				if (pos >= text.size() || text[pos] != L':') return false;
				++pos;
				JsonValue value;
				if (!ParseValue(value, depth + 1)) return false;
				out.object.emplace_back(std::move(key), std::move(value));
				Skip();
				if (pos >= text.size()) return false;
				if (text[pos] == L',') { ++pos; continue; }
				if (text[pos] == L'}') { ++pos; return true; }
				return false;
			}
		}
		if (ch == L'[') {
			++pos;
			out.type = JsonValue::Type::Array;
			Skip();
			if (pos < text.size() && text[pos] == L']') { ++pos; return true; }
			for (;;) {
				JsonValue value;
				if (!ParseValue(value, depth + 1)) return false;
				out.array.push_back(std::move(value));
				Skip();
				if (pos >= text.size()) return false;
				if (text[pos] == L',') { ++pos; continue; }
				if (text[pos] == L']') { ++pos; return true; }
				return false;
			}
		}
		if (ch == L'"') { out.type = JsonValue::Type::String; return ParseString(out.string); }
		if (ch == L't' && Literal(L"true")) { out.type = JsonValue::Type::Bool; out.boolean = true; return true; }
		if (ch == L'f' && Literal(L"false")) { out.type = JsonValue::Type::Bool; out.boolean = false; return true; }
		if (ch == L'n' && Literal(L"null")) { out.type = JsonValue::Type::Null; return true; }
		const size_t start = pos;
		if (text[pos] == L'-') ++pos;
		bool digits = false;
		while (pos < text.size() && text[pos] >= L'0' && text[pos] <= L'9') { ++pos; digits = true; }
		if (pos < text.size() && text[pos] == L'.') {
			++pos;
			while (pos < text.size() && text[pos] >= L'0' && text[pos] <= L'9') ++pos;
		}
		if (pos < text.size() && (text[pos] == L'e' || text[pos] == L'E')) {
			++pos;
			if (pos < text.size() && (text[pos] == L'+' || text[pos] == L'-')) ++pos;
			while (pos < text.size() && text[pos] >= L'0' && text[pos] <= L'9') ++pos;
		}
		if (!digits) return false;
		const std::wstring numberText = text.substr(start, pos - start);
		out.type = JsonValue::Type::Number;
		out.number = wcstod(numberText.c_str(), nullptr);
		return true;
	}
};

bool ParseJsonUtf8(const std::string& utf8, JsonValue& root)
{
	const std::wstring wide = ChatWide(utf8);
	JsonReader reader(wide);
	return reader.Parse(root);
}

// ---------------------------------------------------------------- 后台线程
// JUpdater_ApiCallUtf8 是同步阻塞的（内部要签 RSA、等 TLS），只能放后台线程。
// 新线程会继承模拟令牌，先 RevertToSelf；结果连同上下文 PostMessage 回 UI。

DWORD WINAPI ChatApiThread(LPVOID parameter)
{
	ChatApiContext* context = static_cast<ChatApiContext*>(parameter);
	if (!context) return 0;
	RevertToSelf();
	// 下载聊天文件时响应里有几 MB 的 base64 数据，普通请求 256 KB 足够。
	const size_t bufferSize = context->op == kChatOpFile ? (10u * 1024u * 1024u) : 262144u;
	std::vector<char> buffer(bufferSize, 0);
	wchar_t error[256] = {};
	context->ok = JUpdater_ApiCallUtf8(L"chat", context->request.c_str(),
		buffer.data(), buffer.size(), error, _countof(error)) != FALSE;
	if (context->ok) context->response.assign(buffer.data());
	else context->error = error;
	if (!PostMessageW(context->window, WM_CHAT_DONE, 0, reinterpret_cast<LPARAM>(context))) {
		delete context;
	}
	return 0;
}

DWORD WINAPI MarketApiThread(LPVOID parameter)
{
	MarketApiContext* context = static_cast<MarketApiContext*>(parameter);
	if (!context) return 0;
	RevertToSelf();
	std::vector<char> buffer(262144, 0);
	wchar_t error[256] = {};
	context->ok = JUpdater_ApiCallUtf8(L"market", context->request.c_str(),
		buffer.data(), buffer.size(), error, _countof(error)) != FALSE;
	if (context->ok) context->response.assign(buffer.data());
	else context->error = error;
	if (!PostMessageW(context->window, WM_MARKET_DONE, 0, reinterpret_cast<LPARAM>(context))) {
		delete context;
	}
	return 0;
}

DWORD WINAPI NoticeApiThread(LPVOID parameter)
{
	NoticeApiContext* context = static_cast<NoticeApiContext*>(parameter);
	if (!context) return 0;
	RevertToSelf();
	std::vector<char> buffer(262144, 0);
	wchar_t error[256] = {};
	context->ok = JUpdater_ApiCallUtf8(L"notice", "{\"op\":\"list\"}",
		buffer.data(), buffer.size(), error, _countof(error)) != FALSE;
	if (context->ok) context->response.assign(buffer.data());
	else context->error = error;
	if (!PostMessageW(context->window, WM_NOTICE_DONE, 0, reinterpret_cast<LPARAM>(context))) {
		delete context;
	}
	return 0;
}

// ---------------------------------------------------------------- 市场下载/解压

bool EnsureDirectoryTree(const std::wstring& path)
{
	if (path.empty()) return false;
	std::wstring normalized = path;
	for (wchar_t& ch : normalized) if (ch == L'/') ch = L'\\';
	while (normalized.size() > 3 && normalized.back() == L'\\') normalized.pop_back();
	size_t pos = 0;
	if (normalized.size() >= 2 && normalized[1] == L':') pos = 3;
	for (;;) {
		const size_t slash = normalized.find(L'\\', pos);
		const std::wstring part = slash == std::wstring::npos ? normalized : normalized.substr(0, slash);
		if (!part.empty() && part != L"\\") {
			const DWORD attr = GetFileAttributesW(part.c_str());
			if (attr == INVALID_FILE_ATTRIBUTES) {
				if (!CreateDirectoryW(part.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
			}
			else if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
				return false;
			}
		}
		if (slash == std::wstring::npos) break;
		pos = slash + 1;
	}
	return true;
}

void RemoveDirectoryTree(const std::wstring& path)
{
	const DWORD attr = GetFileAttributesW(path.c_str());
	if (attr == INVALID_FILE_ATTRIBUTES) return;
	if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
		SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
		DeleteFileW(path.c_str());
		return;
	}
	WIN32_FIND_DATAW data{};
	HANDLE find = FindFirstFileW((path + L"\\*").c_str(), &data);
	if (find != INVALID_HANDLE_VALUE) {
		do {
			if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
			const std::wstring child = path + L"\\" + data.cFileName;
			if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
				RemoveDirectoryTree(child);
			}
			else {
				SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
				DeleteFileW(child.c_str());
			}
		} while (FindNextFileW(find, &data));
		FindClose(find);
	}
	RemoveDirectoryW(path.c_str());
}

bool ExtractZipArchive(const std::wstring& zipPath, const std::wstring& targetDir, std::wstring& error)
{
	wchar_t systemDir[MAX_PATH] = {};
	const UINT systemLength = GetSystemDirectoryW(systemDir, _countof(systemDir));
	if (systemLength == 0 || systemLength >= _countof(systemDir)) {
		error = L"无法定位系统目录";
		return false;
	}
	const std::wstring tar = std::wstring(systemDir) + L"\\tar.exe";
	if (GetFileAttributesW(tar.c_str()) == INVALID_FILE_ATTRIBUTES) {
		error = L"系统缺少 tar.exe，无法解压";
		return false;
	}
	std::wstring command = L"\"" + tar + L"\" -xf \"" + zipPath + L"\" -C \"" + targetDir + L"\"";
	std::vector<wchar_t> commandLine(command.begin(), command.end());
	commandLine.push_back(L'\0');
	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE,
		CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
		error = L"无法启动解压程序";
		return false;
	}
	WaitForSingleObject(process.hProcess, 120000);
	DWORD code = 1;
	GetExitCodeProcess(process.hProcess, &code);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	if (code != 0) {
		wchar_t message[64] = {};
		swprintf_s(message, L"解压失败（tar 退出码 %lu）", code);
		error = message;
		return false;
	}
	return true;
}

std::wstring MarketAppsRoot()
{
	wchar_t buffer[MAX_PATH] = {};
	DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, _countof(buffer));
	std::wstring base;
	if (length > 0 && length < _countof(buffer)) {
		base.assign(buffer, length);
	}
	else {
		length = GetEnvironmentVariableW(L"USERPROFILE", buffer, _countof(buffer));
		if (length > 0 && length < _countof(buffer)) {
			base.assign(buffer, length);
			base += L"\\AppData\\Local";
		}
	}
	if (base.empty()) base = L".";
	return base + L"\\DzjsTrainer\\Market\\apps";
}

void __stdcall MarketDownloadProgress(unsigned long long done, unsigned long long total, void* parameter)
{
	MarketDownloadContext* context = static_cast<MarketDownloadContext*>(parameter);
	if (!context || !context->window) return;
	int percent = -1;
	if (total > 0) percent = static_cast<int>((done * 100ULL) / total);
	if (percent > 100) percent = 100;
	PostMessageW(context->window, WM_MARKET_DOWNLOAD_PROGRESS,
		static_cast<WPARAM>(percent), reinterpret_cast<LPARAM>(context));
}

DWORD WINAPI MarketDownloadThread(LPVOID parameter)
{
	MarketDownloadContext* context = static_cast<MarketDownloadContext*>(parameter);
	if (!context) return 0;
	RevertToSelf();
	auto fail = [context](const std::wstring& message) {
		context->ok = false;
		context->error = message;
	};
	do {
		if (context->id.empty() || context->url.empty() || context->sha256.size() != 64) {
			fail(L"应用信息不完整");
			break;
		}
		wchar_t resolved[2048] = {};
		if (!JUpdater_ResolveUrl(context->url.c_str(), resolved, _countof(resolved))) {
			fail(L"下载地址无效");
			break;
		}
		const std::wstring root = MarketAppsRoot() + L"\\" + context->id;
		if (!EnsureDirectoryTree(root)) { fail(L"无法创建应用目录"); break; }
		const std::wstring zipPath = root + L"\\package.zip";
		DeleteFileW(zipPath.c_str());
		if (!JUpdater_DownloadPackage(resolved, zipPath.c_str(), MarketDownloadProgress, context)) {
			fail(L"下载失败（网络异常或服务器身份校验未通过）");
			DeleteFileW(zipPath.c_str());
			break;
		}
		wchar_t hash[80] = {};
		if (!JUpdater_FileSha256(zipPath.c_str(), hash, _countof(hash))) {
			fail(L"无法计算下载文件的 SHA-256");
			DeleteFileW(zipPath.c_str());
			break;
		}
		if (_wcsicmp(hash, context->sha256.c_str()) != 0) {
			fail(L"SHA-256 校验失败，已丢弃下载文件");
			DeleteFileW(zipPath.c_str());
			break;
		}
		const std::wstring appDir = root + L"\\app";
		RemoveDirectoryTree(appDir);
		if (!EnsureDirectoryTree(appDir)) {
			fail(L"无法创建解压目录");
			DeleteFileW(zipPath.c_str());
			break;
		}
		std::wstring extractError;
		if (!ExtractZipArchive(zipPath, appDir, extractError)) {
			RemoveDirectoryTree(appDir);
			DeleteFileW(zipPath.c_str());
			fail(extractError.empty() ? L"解压失败" : extractError);
			break;
		}
		DeleteFileW(zipPath.c_str());
		context->ok = true;
	} while (false);
	if (!PostMessageW(context->window, WM_MARKET_DOWNLOAD_DONE, 0, reinterpret_cast<LPARAM>(context))) {
		delete context;
	}
	return 0;
}

} // namespace

// ---------------------------------------------------------------- 公告栏实现

void MainWindow::EnterNoticePage()
{
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	// 进来先取一次：没缓存就拉；已有缓存时 StartNoticeFetch 会直接返回，不反复打扰服务器。
	StartNoticeFetch(false);
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::StartNoticeFetch(bool userInitiated, bool startup)
{
	if (noticeLoading) return;
	if (!userInitiated && !startup && !notices.empty()) return;
	noticeLoading = true;
	noticeLoadFailed = false;
	noticeStatus.clear();
	if (startup) noticeStartupFetchPending = true;
	auto* context = new (std::nothrow) NoticeApiContext();
	if (!context) {
		noticeLoading = false;
		noticeLoadFailed = true;
		noticeStartupFetchPending = false;
		noticeStatus = L"内存不足，没能发起获取";
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	context->window = _hWnd;
	HANDLE thread = CreateThread(nullptr, 0, NoticeApiThread, context, 0, nullptr);
	if (thread) {
		CloseHandle(thread);
	}
	else {
		delete context;
		noticeLoading = false;
		noticeLoadFailed = true;
		noticeStartupFetchPending = false;
		noticeStatus = L"无法创建网络线程";
	}
	if (currentLogger) {
		currentLogger->LogInfo(L"公告栏：开始获取公告（%s）",
			startup ? L"启动检查" : (userInitiated ? L"手动" : L"进入页面"));
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FinishNoticeFetch(bool ok, const std::string& body, const std::wstring& error)
{
	noticeLoading = false;
	const bool startupCheck = noticeStartupFetchPending;
	noticeStartupFetchPending = false;
	JsonValue root;
	const bool parsed = ok && ParseJsonUtf8(body, root);
	if (!parsed || !root.Bool(L"ok", false)) {
		const std::wstring apiError = parsed ? root.Str(L"error") : std::wstring();
		noticeLoadFailed = true;
		if (!apiError.empty()) noticeStatus = apiError;
		else if (!ok) noticeStatus = L"连不上服务器：" + (error.empty() ? std::wstring(L"网络错误") : error);
		else noticeStatus = L"服务器返回了无法解析的内容";
		if (currentLogger) currentLogger->LogWarn(L"公告栏：获取公告失败 —— %s", noticeStatus.c_str());
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	noticeLoadFailed = false;
	noticeStatus.clear();
	std::vector<NoticeItem> fresh;
	const JsonValue* list = root.Find(L"notices");
	if (list && list->type == JsonValue::Type::Array) {
		for (const JsonValue& item : list->array) {
			if (item.type != JsonValue::Type::Object) continue;
			NoticeItem notice;
			notice.id = item.Str(L"id");
			notice.title = item.Str(L"title");
			notice.body = item.Str(L"body");
			if (notice.title.empty() && notice.body.empty()) continue;
			notice.pinned = item.Bool(L"pinned", false);
			const long long stamp = item.Int(L"t", 0);
			if (stamp > 0) {
				time_t value = static_cast<time_t>(stamp);
				struct tm local{};
				if (localtime_s(&local, &value) == 0) {
					wchar_t buffer[40] = {};
					swprintf_s(buffer, L"%04d-%02d-%02d %02d:%02d",
						local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
						local.tm_hour, local.tm_min);
					notice.when = buffer;
				}
			}
			fresh.push_back(std::move(notice));
		}
	}
	notices = std::move(fresh);
	noticeScroll = 0;
	// 启动检查拿到公告就排队弹伪窗口；用户正在公告栏页时不必重复打扰。
	if (startupCheck && !notices.empty() && page != Page::Notice) {
		noticePopupPending = true;
		if (currentLogger) currentLogger->LogInfo(L"公告栏：启动检查到 %d 条公告，准备弹出提示",
			static_cast<int>(notices.size()));
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
	if (noticePopupPending) TryShowNoticePopup();
}

int MainWindow::HitNoticePageAt(POINT point) const
{
	if (page != Page::Notice) return -1;
	if (Hit(noticeRefreshRect, point)) return kNoticeRefresh;
	return -1;
}

void MainWindow::ScrollNotice(int notches)
{
	if (notices.empty()) return;
	const int viewH = static_cast<int>(noticeViewportRect.bottom - noticeViewportRect.top);
	const int maxScroll = (std::max)(0, static_cast<int>(noticeContentHeight) - (std::max)(0, viewH));
	noticeScroll -= notches * 66;
	if (noticeScroll < 0) noticeScroll = 0;
	if (noticeScroll > maxScroll) noticeScroll = maxScroll;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::PaintNotice(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const bool d = darkMode;
	const Color titleColor = C(d, 30, 36, 33, 225, 233, 229);
	const Color bodyColor = C(d, 81, 91, 86, 171, 183, 177);
	const Color mutedColor = C(d, 116, 125, 120, 146, 158, 152);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);
	const Color surface = C(d, 255, 255, 255, 33, 40, 37);

	noticeRefreshRect = {};
	noticeViewportRect = {};

	const float headH = 76.0f;
	SoftShadow(g, RectF(x, y, w, headH), 12, d);
	FillRound(g, RectF(x, y, w, headH), 12, surface);
	DrawIcon(g, 19, x + 24, y + 22, primary, 28);
	Text(g, L"公告栏", x + 66, y + 12, 200, 26, 16, FontStyleBold, titleColor);
	std::wstring headLine;
	if (!noticeStatus.empty()) headLine = noticeStatus;
	else if (!notices.empty()) headLine = L"共 " + std::to_wstring(notices.size()) + L" 条公告 · 置顶优先";
	else headLine = L"来自服务器的应用内公告";
	TextSingleLine(g, headLine.c_str(), x + 66, y + 42, w - 66.0f - 132.0f, 18, 10,
		(!noticeStatus.empty() && noticeLoadFailed) ? FontStyleBold : FontStyleRegular,
		(!noticeStatus.empty() && noticeLoadFailed) ? errorColor : mutedColor);
	noticeRefreshRect = ToRect(RectF(x + w - 116, y + 20, 96, 36));
	PaintButton(g, RectF(x + w - 116, y + 20, 96, 36),
		noticeLoading ? L"刷新中…" : L"刷新", kNoticeRefresh, ButtonStyle::Tonal, 18, -1, !noticeLoading);

	const float top = y + headH + 12.0f;
	const float bottom = static_cast<float>(height) - 20.0f;
	const float viewH = bottom - top;
	if (viewH < 60.0f) return;
	noticeViewportRect = ToRect(RectF(x, top, w, viewH));

	if (notices.empty()) {
		noticeContentHeight = 0.0f;
		noticeScroll = 0;
		const std::wstring line = noticeLoading ? std::wstring(L"正在获取公告…")
			: (noticeLoadFailed ? (noticeStatus.empty() ? std::wstring(L"暂时取不到公告") : noticeStatus)
				: std::wstring(L"暂时还没有公告"));
		Text(g, line.c_str(), x + 20, top + 80, w - 40, 30, 12, FontStyleRegular,
			noticeLoadFailed ? errorColor : mutedColor, StringAlignmentCenter);
		return;
	}

	const float scrollBarW = 10.0f;
	const float cardW = w - scrollBarW;
	const float padX = 20.0f;
	const float textW = cardW - padX * 2.0f;
	const float timeW = 118.0f;
	const float pinW = 44.0f;

	// 正文按卡片宽度量高度，卡片高度跟着内容走，长公告也不用截断。
	auto measureBody = [&g, textW](const std::wstring& body) -> float {
		if (body.empty()) return 0.0f;
		Font* font = ResolveTextFont(12, FontStyleRegular);
		if (!font) return 0.0f;
		RectF layout(0.0f, 0.0f, textW, 100000.0f);
		RectF bounds;
		if (g.MeasureString(body.c_str(), -1, font, layout,
			ResolveTextFormat(StringAlignmentNear), &bounds) != Ok) {
			return 20.0f;
		}
		return (std::max)(18.0f, bounds.Height);
	};

	const float gap = 10.0f;
	std::vector<float> cardHeights;
	cardHeights.reserve(notices.size());
	float total = 0.0f;
	for (const NoticeItem& item : notices) {
		const float cardH = 40.0f + measureBody(item.body) + 14.0f;
		cardHeights.push_back(cardH);
		total += cardH + gap;
	}
	if (total > 0.0f) total -= gap;
	noticeContentHeight = total;
	const float maxScroll = (std::max)(0.0f, total - viewH);
	if (static_cast<float>(noticeScroll) > maxScroll) noticeScroll = static_cast<int>(maxScroll);
	if (noticeScroll < 0) noticeScroll = 0;

	g.SetClip(RectF(x, top, w, viewH));
	float cy = top - static_cast<float>(noticeScroll);
	for (size_t i = 0; i < notices.size(); ++i) {
		const NoticeItem& item = notices[static_cast<size_t>(i)];
		const float cardH = cardHeights[i];
		if (cy + cardH >= top - 1.0f && cy <= bottom + 1.0f) {
			SoftShadow(g, RectF(x, cy, cardW, cardH), 12, d);
			FillRound(g, RectF(x, cy, cardW, cardH), 12, surface);
			const float titleW = textW - timeW - (item.pinned ? pinW + 8.0f : 0.0f);
			TextSingleLine(g, item.title.c_str(), x + padX, cy + 12, titleW, 24, 14, FontStyleBold, titleColor);
			const float timeX = x + padX + textW - timeW;
			Text(g, item.when.c_str(), timeX, cy + 15, timeW, 18, 10, FontStyleRegular, mutedColor, StringAlignmentFar);
			if (item.pinned) {
				const float pinX = timeX - pinW - 8.0f;
				FillRound(g, RectF(pinX, cy + 13, pinW, 20), 10, C(d, 226, 241, 234, 43, 76, 69));
				Text(g, L"置顶", pinX, cy + 16, pinW, 14, 10, FontStyleBold, primary, StringAlignmentCenter);
			}
			if (!item.body.empty()) {
				Text(g, item.body.c_str(), x + padX, cy + 40, textW, cardH - 40.0f - 8.0f, 12,
					FontStyleRegular, bodyColor);
			}
		}
		cy += cardH + gap;
	}
	g.ResetClip();

	if (maxScroll > 0.5f) {
		const float trackX = x + w - 6.0f;
		const float trackY = top + 2.0f;
		const float trackH = viewH - 4.0f;
		const float thumbH = (std::max)(28.0f, trackH * viewH / total);
		const float fraction = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(noticeScroll) / maxScroll));
		const float thumbY = trackY + (trackH - thumbH) * fraction;
		FillRound(g, RectF(trackX, trackY, 4.0f, trackH), 2, C(d, 212, 220, 216, 69, 78, 74));
		FillRound(g, RectF(trackX, thumbY, 4.0f, thumbH), 2, primary);
	}
}

// ---------------------------------------------------------------- 许可协议弹窗
//
// 原生 IDD_DIALOG_ARGEEMENT 是白底宋体的 Win32 对话框，和主界面摆在一起像两个
// 软件。协议改到启动画面播完之后在这里用同一套圆角卡片询问：驱动在动画之前
// 就已经加载好，用户点「我不同意」就把主驱动卸掉、直接关窗退出。

void MainWindow::PromptAgreementIfNeeded()
{
	if (agreementPrompted) return;
	if (launchSplashActive) return;
	if (!JTAppAgreementPendingDirect()) return;
	agreementPrompted = true;
	ShowAgreementDialog();
}

void MainWindow::ShowAgreementDialog()
{
	agreementDialogVisible = true;
	agreementDialogAppear = 0.0f;
	agreementPrimaryRect = {};
	agreementSecondaryRect = {};
	focusTarget = kAgreementPrimary;
	hoverTarget = -1;
	pressTarget = -1;
	if (currentLogger) currentLogger->LogInfo(L"许可协议：启动画面结束后询问用户");
	ApplyDialogOcclusion();
	SetForegroundWindow(_hWnd);
	SetFocus(_hWnd);
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::AcceptAgreement()
{
	JTAppAgreementAcceptDirect();
	agreementDialogVisible = false;
	agreementDialogAppear = 0.0f;
	agreementPrimaryRect = {};
	agreementSecondaryRect = {};
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	if (currentLogger) currentLogger->LogInfo(L"许可协议：用户已同意");
	ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
	TryShowNoticePopup();
}

void MainWindow::DeclineAgreement()
{
	if (currentLogger) currentLogger->LogInfo(L"许可协议：用户不同意，卸载驱动并关闭程序");
	agreementDialogVisible = false;
	agreementDialogAppear = 0.0f;
	agreementPrimaryRect = {};
	agreementSecondaryRect = {};
	// 本次启动的驱动/自保护已经建立，拒绝协议就必须撤掉，不能把驱动留在机器上。
	JTAppAgreementDeclineDirect();
	isUserCancel = true;
	// 直接销毁主窗口退出，不走正常退出的密码确认面板。
	if (_hWnd) DestroyWindow(_hWnd);
}

void MainWindow::PaintAgreementDialog(Graphics& g, int width, int height)
{
	if (!agreementDialogVisible) return;
	const bool d = darkMode;
	const float appear = (std::max)(0.0f, (std::min)(1.0f, agreementDialogAppear));
	auto fade = [appear](const Color& color) {
		return Color(static_cast<BYTE>(color.GetA() * appear), color.GetR(), color.GetG(), color.GetB());
	};
	const Color onSurface = C(d, 26, 30, 28, 232, 238, 235);
	const Color onSurfaceVariant = C(d, 96, 104, 100, 168, 179, 174);
	const Color outline = C(d, 130, 139, 134, 138, 149, 144);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color container = C(d, 243, 247, 245, 38, 45, 42);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);

	{
		SolidBrush veil(Color(static_cast<BYTE>((d ? 130.0f : 92.0f) * appear), 0, 0, 0));
		g.FillRectangle(&veil, 0, 0, width, height);
	}

	const float pad = 28.0f;
	float cardW = (std::min)(620.0f, static_cast<float>(width) - 96.0f);
	if (cardW < 420.0f) cardW = 420.0f;
	const float contentW = cardW - pad * 2.0f;
	auto measure = [&g](const std::wstring& value, float boxWidth, float size, FontStyle style) -> float {
		Font* font = ResolveTextFont(size, style);
		if (!font) return size * 1.5f;
		RectF layout(0.0f, 0.0f, boxWidth, 100000.0f);
		RectF bounds;
		if (g.MeasureString(value.c_str(), -1, font, layout, ResolveTextFormat(StringAlignmentNear), &bounds) != Ok)
			return size * 1.5f;
		return (std::max)(size * 1.35f, bounds.Height + 2.0f);
	};
	const std::wstring p1 = L"免责声明：本软件研发之初仅供学习交流使用，";
	const std::wstring p2 = L"严禁将该软件用于不符合法律、道德的行为，本软件仅供技术交流，擅自用于不正当行为所造成的后果将由您自行承担！";
	const std::wstring p3 = L"该软件商标与版权受到国际法的保护，任何人不得将本软件用于任何商业用途！您在传播、分发本软件的副本时不得删除本软件的任何所有权声明或商标。";
	const std::wstring p4 = L"自您使用本软件起，即表明您同意了该声明。";
	const float h1 = measure(p1, contentW, 12.0f, FontStyleRegular);
	const float h2 = measure(p2, contentW, 15.0f, FontStyleBold);
	const float h3 = measure(p3, contentW, 12.0f, FontStyleRegular);
	const float h4 = measure(p4, contentW, 12.0f, FontStyleRegular);
	const float bodyTopOffset = 104.0f;
	const float bodyH = h1 + 8.0f + h2 + 16.0f + h3 + 14.0f + h4;
	const float cardH = bodyTopOffset + bodyH + 22.0f + 40.0f + 24.0f;
	const float cardX = (static_cast<float>(width) - cardW) / 2.0f;
	const float cardY = (static_cast<float>(height) - cardH) / 2.0f + (1.0f - appear) * 10.0f;

	SoftShadow(g, RectF(cardX, cardY, cardW, cardH), 28.0f, d, 1.6f * appear);
	FillRound(g, RectF(cardX, cardY, cardW, cardH), 28.0f, fade(container));

	DrawIcon(g, 3, cardX + pad, cardY + 24.0f, fade(primary), 24);
	Text(g, L"用户许可协议", cardX + pad + 34.0f, cardY + 22.0f, contentW - 34.0f, 28.0f, 20,
		FontStyleBold, fade(onSurface));
	TextSingleLine(g, L"Dzjs Trainer · 使用前请阅读以下声明", cardX + pad, cardY + 54.0f, contentW, 18.0f,
		12.0f, FontStyleRegular, fade(onSurfaceVariant));
	{
		Pen pen(fade(outline), 1.0f);
		g.DrawLine(&pen, cardX + pad, cardY + 84.0f, cardX + cardW - pad, cardY + 84.0f);
	}

	float cy = cardY + bodyTopOffset;
	Text(g, p1.c_str(), cardX + pad, cy, contentW, h1 + 4.0f, 12.0f, FontStyleRegular, fade(onSurface));
	cy += h1 + 8.0f;
	Text(g, p2.c_str(), cardX + pad, cy, contentW, h2 + 4.0f, 15.0f, FontStyleBold, fade(errorColor));
	cy += h2 + 16.0f;
	Text(g, p3.c_str(), cardX + pad, cy, contentW, h3 + 4.0f, 12.0f, FontStyleRegular, fade(onSurfaceVariant));
	cy += h3 + 14.0f;
	Text(g, p4.c_str(), cardX + pad, cy, contentW, h4 + 4.0f, 12.0f, FontStyleRegular, fade(onSurface));

	const float buttonH = 40.0f;
	const float buttonY = cardY + cardH - 24.0f - buttonH;
	const float right = cardX + cardW - pad;
	const RectF primaryRect(right - 196.0f, buttonY, 196.0f, buttonH);
	PaintButton(g, primaryRect, L"我同意并开始使用软件", kAgreementPrimary, ButtonStyle::Primary, 20.0f);
	agreementPrimaryRect = ToRect(primaryRect);
	const RectF secondaryRect(primaryRect.X - 10.0f - 104.0f, buttonY, 104.0f, buttonH);
	PaintButton(g, secondaryRect, L"我不同意", kAgreementSecondary, ButtonStyle::Ghost, 20.0f);
	agreementSecondaryRect = ToRect(secondaryRect);

	auto ring = [&](int id, const RectF& rect) {
		if (focusTarget != id) return;
		StrokeRound(g, RectF(rect.X - 3.0f, rect.Y - 3.0f, rect.Width + 6.0f, rect.Height + 6.0f),
			23.0f, fade(primary), 2.0f);
	};
	ring(kAgreementPrimary, primaryRect);
	ring(kAgreementSecondary, secondaryRect);
}

int MainWindow::HitAgreementDialogAt(POINT point) const
{
	if (!agreementDialogVisible) return -1;
	if (!IsRectEmpty(&agreementPrimaryRect) && Hit(agreementPrimaryRect, point)) return kAgreementPrimary;
	if (!IsRectEmpty(&agreementSecondaryRect) && Hit(agreementSecondaryRect, point)) return kAgreementSecondary;
	return -1;
}

bool MainWindow::HandleAgreementDialogClick(POINT point)
{
	if (!agreementDialogVisible) return false;
	const int target = HitAgreementDialogAt(point);
	if (target == kAgreementPrimary) AcceptAgreement();
	else if (target == kAgreementSecondary) DeclineAgreement();
	// 点空白处什么也不做：必须明确表态，不能误点关掉后继续免费用。
	return true;
}

// ---------------------------------------------------------------- 通用提示/确认弹窗
//
// 原生 MessageBox 是直角的系统白框，标题栏写程序名、图标是系统那一套，和主界面
// 完全两个画风。这里用同一张圆角卡片替代所有操作类提示和二次确认。

void MainWindow::ShowAppPrompt(const std::wstring& title, const std::wstring& body,
	const std::wstring& confirmLabel, bool showCancel, const std::wstring& cancelLabel,
	bool danger, std::function<void()> onConfirm)
{
	appPrompt.visible = true;
	appPrompt.appear = 0.0f;
	appPrompt.title = title;
	appPrompt.body = body;
	appPrompt.confirmLabel = confirmLabel.empty() ? L"知道了" : confirmLabel;
	appPrompt.cancelLabel = cancelLabel;
	appPrompt.showCancel = showCancel;
	appPrompt.danger = danger;
	appPrompt.scroll = 0.0f;
	appPrompt.contentHeight = 0.0f;
	appPrompt.viewportRect = {};
	appPrompt.primaryRect = {};
	appPrompt.secondaryRect = {};
	appPrompt.onConfirm = std::move(onConfirm);
	// 危险操作（卸载/强拆/关机）默认焦点落在取消，回车不会误触发。
	focusTarget = (showCancel && danger) ? kAppPromptSecondary : kAppPromptPrimary;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	SetForegroundWindow(_hWnd);
	SetFocus(_hWnd);
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::ShowAppAlert(const std::wstring& title, const std::wstring& body)
{
	ShowAppPrompt(title, body, L"知道了", false, L"", false, nullptr);
}

void MainWindow::ShowAppConfirm(const std::wstring& title, const std::wstring& body,
	const std::wstring& confirmLabel, std::function<void()> onConfirm,
	bool danger, const std::wstring& cancelLabel)
{
	ShowAppPrompt(title, body, confirmLabel, true, cancelLabel, danger, std::move(onConfirm));
}

void MainWindow::CloseAppPrompt()
{
	appPrompt.visible = false;
	appPrompt.appear = 0.0f;
	appPrompt.viewportRect = {};
	appPrompt.primaryRect = {};
	appPrompt.secondaryRect = {};
	appPrompt.onConfirm = nullptr;
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
	if (noticePopupPending) TryShowNoticePopup();
}

void MainWindow::PaintAppPrompt(Graphics& g, int width, int height)
{
	if (!appPrompt.visible) return;
	const bool d = darkMode;
	const float appear = (std::max)(0.0f, (std::min)(1.0f, appPrompt.appear));
	auto fade = [appear](const Color& color) {
		return Color(static_cast<BYTE>(color.GetA() * appear), color.GetR(), color.GetG(), color.GetB());
	};
	const Color onSurface = C(d, 26, 30, 28, 232, 238, 235);
	const Color onSurfaceVariant = C(d, 96, 104, 100, 168, 179, 174);
	const Color outline = C(d, 130, 139, 134, 138, 149, 144);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color container = C(d, 243, 247, 245, 38, 45, 42);

	{
		SolidBrush veil(Color(static_cast<BYTE>((d ? 115.0f : 82.0f) * appear), 0, 0, 0));
		g.FillRectangle(&veil, 0, 0, width, height);
	}

	const float pad = 24.0f;
	float cardW = (std::min)(600.0f, static_cast<float>(width) - 96.0f);
	if (cardW < 380.0f) cardW = 380.0f;
	const float contentW = cardW - pad * 2.0f;
	float bodyNatural = 20.0f;
	if (!appPrompt.body.empty()) {
		Font* font = ResolveTextFont(12.0f, FontStyleRegular);
		if (font) {
			RectF layout(0.0f, 0.0f, contentW, 100000.0f);
			RectF bounds;
			if (g.MeasureString(appPrompt.body.c_str(), -1, font, layout,
				ResolveTextFormat(StringAlignmentNear), &bounds) == Ok) {
				bodyNatural = (std::max)(18.0f, bounds.Height + 2.0f);
			}
		}
	}
	const float maxBodyH = (std::max)(120.0f, static_cast<float>(height) - 264.0f);
	const float bodyH = (std::min)(bodyNatural, maxBodyH);
	const float cardH = 92.0f + bodyH + 20.0f + 40.0f + 24.0f;
	const float cardX = (static_cast<float>(width) - cardW) / 2.0f;
	const float cardY = (static_cast<float>(height) - cardH) / 2.0f + (1.0f - appear) * 10.0f;

	SoftShadow(g, RectF(cardX, cardY, cardW, cardH), 28.0f, d, 1.6f * appear);
	FillRound(g, RectF(cardX, cardY, cardW, cardH), 28.0f, fade(container));

	DrawIcon(g, appPrompt.danger ? 12 : 10, cardX + pad, cardY + 24.0f, fade(primary), 24);
	TextSingleLine(g, appPrompt.title.c_str(), cardX + pad + 34.0f, cardY + 23.0f, contentW - 34.0f,
		28.0f, 18.0f, FontStyleBold, fade(onSurface));
	{
		Pen pen(fade(outline), 1.0f);
		g.DrawLine(&pen, cardX + pad, cardY + 76.0f, cardX + cardW - pad, cardY + 76.0f);
	}

	const float bodyTop = cardY + 92.0f;
	appPrompt.contentHeight = bodyNatural;
	const float maxScroll = (std::max)(0.0f, bodyNatural - bodyH);
	if (appPrompt.scroll > maxScroll) appPrompt.scroll = maxScroll;
	if (appPrompt.scroll < 0.0f) appPrompt.scroll = 0.0f;
	appPrompt.viewportRect = ToRect(RectF(cardX + pad, bodyTop, contentW, bodyH));
	{
		const GraphicsState state = g.Save();
		g.SetClip(RectF(cardX + pad, bodyTop, contentW, bodyH));
		Text(g, appPrompt.body.c_str(), cardX + pad, bodyTop - appPrompt.scroll, contentW, bodyNatural + 4.0f,
			12.0f, FontStyleRegular, fade(onSurfaceVariant));
		g.Restore(state);
	}
	if (maxScroll > 0.5f) {
		const float trackX = cardX + cardW - 10.0f;
		const float trackY = bodyTop + 2.0f;
		const float trackH = bodyH - 4.0f;
		const float thumbH = (std::max)(24.0f, trackH * bodyH / bodyNatural);
		const float fraction = (std::max)(0.0f, (std::min)(1.0f, appPrompt.scroll / maxScroll));
		FillRound(g, RectF(trackX, trackY, 4.0f, trackH), 2.0f, C(d, 212, 220, 216, 69, 78, 74));
		FillRound(g, RectF(trackX, trackY + (trackH - thumbH) * fraction, 4.0f, thumbH), 2.0f, fade(primary));
	}

	const float buttonH = 40.0f;
	const float buttonY = cardY + cardH - 24.0f - buttonH;
	const float right = cardX + cardW - pad;
	const float primaryW = 116.0f;
	const RectF primaryRect(right - primaryW, buttonY, primaryW, buttonH);
	PaintButton(g, primaryRect, appPrompt.confirmLabel.c_str(), kAppPromptPrimary,
		appPrompt.danger ? ButtonStyle::Danger : ButtonStyle::Primary, 20.0f);
	appPrompt.primaryRect = ToRect(primaryRect);
	if (appPrompt.showCancel) {
		const RectF secondaryRect(primaryRect.X - 10.0f - 92.0f, buttonY, 92.0f, buttonH);
		PaintButton(g, secondaryRect, appPrompt.cancelLabel.empty() ? L"取消" : appPrompt.cancelLabel.c_str(),
			kAppPromptSecondary, ButtonStyle::Ghost, 20.0f);
		appPrompt.secondaryRect = ToRect(secondaryRect);
	}
	else {
		appPrompt.secondaryRect = {};
	}

	auto ring = [&](int id, const RectF& rect) {
		if (focusTarget != id) return;
		StrokeRound(g, RectF(rect.X - 3.0f, rect.Y - 3.0f, rect.Width + 6.0f, rect.Height + 6.0f),
			23.0f, fade(primary), 2.0f);
	};
	ring(kAppPromptPrimary, primaryRect);
	if (appPrompt.showCancel && !IsRectEmpty(&appPrompt.secondaryRect)) {
		const RECT r = appPrompt.secondaryRect;
		ring(kAppPromptSecondary, RectF(static_cast<REAL>(r.left), static_cast<REAL>(r.top),
			static_cast<REAL>(r.right - r.left), static_cast<REAL>(r.bottom - r.top)));
	}
}

int MainWindow::HitAppPromptAt(POINT point) const
{
	if (!appPrompt.visible) return -1;
	if (!IsRectEmpty(&appPrompt.primaryRect) && Hit(appPrompt.primaryRect, point)) return kAppPromptPrimary;
	if (!IsRectEmpty(&appPrompt.secondaryRect) && Hit(appPrompt.secondaryRect, point)) return kAppPromptSecondary;
	return -1;
}

bool MainWindow::HandleAppPromptClick(POINT point)
{
	if (!appPrompt.visible) return false;
	const int target = HitAppPromptAt(point);
	if (target == kAppPromptPrimary) {
		// 先把回调取出来再关窗：CloseAppPrompt 会清掉 onConfirm。
		std::function<void()> action = std::move(appPrompt.onConfirm);
		CloseAppPrompt();
		if (action) action();
		return true;
	}
	if (target == kAppPromptSecondary) CloseAppPrompt();
	// 模态弹窗：点空白处也不让下面的界面收到。
	return true;
}

void MainWindow::ScrollAppPrompt(int notches)
{
	if (!appPrompt.visible || notches == 0) return;
	const float viewH = static_cast<float>(appPrompt.viewportRect.bottom - appPrompt.viewportRect.top);
	const float maxScroll = (std::max)(0.0f, appPrompt.contentHeight - viewH);
	if (maxScroll <= 0.5f) return;
	appPrompt.scroll = (std::max)(0.0f, (std::min)(maxScroll, appPrompt.scroll - notches * 60.0f));
	InvalidateRect(_hWnd, nullptr, FALSE);
}

// ---------------------------------------------------------------- 启动公告弹窗
//
// 启动后自动检查公告；有新内容就以伪窗口（圆角卡片 + scrim）浮在主界面上。
// 不占系统对话框，样式和页内公告卡片一致。

void MainWindow::TryShowNoticePopup()
{
	if (!noticePopupPending || noticePopupVisible) return;
	if (launchSplashActive) return;
	if (AgreementDialogVisible() || AppPromptVisible()) return;
	if (UpdateDialogVisible() || ProcessPickerVisible() || ProtectDialogVisible() ||
		FeedbackDialogVisible() || (page == Page::Market && MarketDialogVisible())) return;
	if (page == Page::Notice || notices.empty()) {
		noticePopupPending = false;
		return;
	}
	noticePopupPending = false;
	OpenNoticePopup();
}

void MainWindow::OpenNoticePopup()
{
	if (notices.empty()) return;
	noticePopupItems = notices;
	noticePopupVisible = true;
	noticePopupAppear = 0.0f;
	noticePopupScroll = 0.0f;
	noticePopupContentHeight = 0.0f;
	noticePopupViewportRect = {};
	noticePopupPrimaryRect = {};
	noticePopupSecondaryRect = {};
	focusTarget = kNoticePopupPrimary;
	hoverTarget = -1;
	pressTarget = -1;
	if (currentLogger) currentLogger->LogInfo(L"公告弹窗：展示 %d 条公告",
		static_cast<int>(noticePopupItems.size()));
	ApplyDialogOcclusion();
	SetForegroundWindow(_hWnd);
	SetFocus(_hWnd);
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::CloseNoticePopup()
{
	noticePopupVisible = false;
	noticePopupAppear = 0.0f;
	noticePopupScroll = 0.0f;
	noticePopupViewportRect = {};
	noticePopupPrimaryRect = {};
	noticePopupSecondaryRect = {};
	noticePopupItems.clear();
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::ScrollNoticePopup(int notches)
{
	if (!noticePopupVisible || notches == 0) return;
	const float viewH = static_cast<float>(noticePopupViewportRect.bottom - noticePopupViewportRect.top);
	const float maxScroll = (std::max)(0.0f, noticePopupContentHeight - viewH);
	if (maxScroll <= 0.5f) return;
	noticePopupScroll = (std::max)(0.0f, (std::min)(maxScroll, noticePopupScroll - notches * 64.0f));
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::PaintNoticePopup(Graphics& g, int width, int height)
{
	if (!noticePopupVisible) return;
	const bool d = darkMode;
	const float appear = (std::max)(0.0f, (std::min)(1.0f, noticePopupAppear));
	auto fade = [appear](const Color& color) {
		return Color(static_cast<BYTE>(color.GetA() * appear), color.GetR(), color.GetG(), color.GetB());
	};
	const Color onSurface = C(d, 26, 30, 28, 232, 238, 235);
	const Color onSurfaceVariant = C(d, 96, 104, 100, 168, 179, 174);
	const Color outline = C(d, 130, 139, 134, 138, 149, 144);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color container = C(d, 243, 247, 245, 38, 45, 42);
	const Color pinSurface = C(d, 183, 232, 222, 42, 79, 72);

	{
		SolidBrush veil(Color(static_cast<BYTE>((d ? 115.0f : 82.0f) * appear), 0, 0, 0));
		g.FillRectangle(&veil, 0, 0, width, height);
	}

	const float pad = 24.0f;
	float cardW = (std::min)(600.0f, static_cast<float>(width) - 96.0f);
	if (cardW < 380.0f) cardW = 380.0f;
	const float contentW = cardW - pad * 2.0f;
	auto measureBody = [&g, contentW](const std::wstring& value) -> float {
		if (value.empty()) return 0.0f;
		Font* font = ResolveTextFont(12.0f, FontStyleRegular);
		if (!font) return 0.0f;
		RectF layout(0.0f, 0.0f, contentW, 100000.0f);
		RectF bounds;
		if (g.MeasureString(value.c_str(), -1, font, layout,
			ResolveTextFormat(StringAlignmentNear), &bounds) != Ok) {
			return 20.0f;
		}
		return (std::max)(18.0f, bounds.Height + 2.0f);
	};

	const float gap = 14.0f;
	std::vector<float> bodyHeights;
	bodyHeights.reserve(noticePopupItems.size());
	float total = 0.0f;
	for (const NoticeItem& item : noticePopupItems) {
		const float bh = measureBody(item.body);
		bodyHeights.push_back(bh);
		total += 24.0f + (bh > 0.0f ? 4.0f + bh : 0.0f) + gap;
	}
	if (total > 0.0f) total -= gap;
	const float maxBodyH = (std::max)(140.0f, static_cast<float>(height) - 264.0f);
	const float bodyH = (std::max)(24.0f, (std::min)(total, maxBodyH));
	const float cardH = 98.0f + bodyH + 20.0f + 40.0f + 24.0f;
	const float cardX = (static_cast<float>(width) - cardW) / 2.0f;
	const float cardY = (static_cast<float>(height) - cardH) / 2.0f + (1.0f - appear) * 10.0f;

	SoftShadow(g, RectF(cardX, cardY, cardW, cardH), 28.0f, d, 1.6f * appear);
	FillRound(g, RectF(cardX, cardY, cardW, cardH), 28.0f, fade(container));

	DrawIcon(g, 19, cardX + pad, cardY + 24.0f, fade(primary), 24);
	Text(g, L"公告", cardX + pad + 34.0f, cardY + 22.0f, contentW - 34.0f, 28.0f, 20,
		FontStyleBold, fade(onSurface));
	std::wstring subtitle = L"共 " + std::to_wstring(noticePopupItems.size()) + L" 条公告 · 置顶优先";
	TextSingleLine(g, subtitle.c_str(), cardX + pad, cardY + 54.0f, contentW, 18.0f, 12.0f,
		FontStyleRegular, fade(onSurfaceVariant));
	{
		Pen pen(fade(outline), 1.0f);
		g.DrawLine(&pen, cardX + pad, cardY + 84.0f, cardX + cardW - pad, cardY + 84.0f);
	}

	const float listTop = cardY + 98.0f;
	noticePopupContentHeight = total;
	const float maxScroll = (std::max)(0.0f, total - bodyH);
	if (noticePopupScroll > maxScroll) noticePopupScroll = maxScroll;
	if (noticePopupScroll < 0.0f) noticePopupScroll = 0.0f;
	noticePopupViewportRect = ToRect(RectF(cardX + pad, listTop, contentW, bodyH));
	{
		const GraphicsState state = g.Save();
		g.SetClip(RectF(cardX + pad, listTop, contentW, bodyH));
		float cy = listTop - noticePopupScroll;
		for (size_t i = 0; i < noticePopupItems.size(); ++i) {
			const NoticeItem& item = noticePopupItems[i];
			const float bh = bodyHeights[i];
			const float itemH = 24.0f + (bh > 0.0f ? 4.0f + bh : 0.0f);
			if (cy + itemH >= listTop - 1.0f && cy <= listTop + bodyH + 1.0f) {
				if (i > 0) {
					Pen sep(fade(outline), 1.0f);
					g.DrawLine(&sep, cardX + pad, cy - gap * 0.5f, cardX + cardW - pad, cy - gap * 0.5f);
				}
				float titleX = cardX + pad;
				float titleW = contentW;
				if (item.pinned) {
					const RectF pill(titleX, cy + 2.0f, 38.0f, 18.0f);
					FillRound(g, pill, 9.0f, fade(pinSurface));
					Text(g, L"置顶", pill.X, pill.Y + 1.0f, pill.Width, 16.0f, 10.0f, FontStyleBold,
						fade(primary), StringAlignmentCenter);
					titleX += 46.0f;
					titleW -= 46.0f;
				}
				if (!item.when.empty() && titleW > 130.0f) titleW -= 118.0f;
				TextSingleLine(g, item.title.c_str(), titleX, cy, titleW, 24.0f, 15.0f,
					FontStyleBold, fade(onSurface));
				if (!item.when.empty()) {
					Text(g, item.when.c_str(), cardX + cardW - pad - 118.0f, cy + 3.0f, 118.0f, 18.0f,
						10.5f, FontStyleRegular, fade(outline), StringAlignmentFar);
				}
				if (bh > 0.0f) {
					Text(g, item.body.c_str(), cardX + pad, cy + 28.0f, contentW, bh + 4.0f, 12.0f,
						FontStyleRegular, fade(onSurfaceVariant));
				}
			}
			cy += itemH + gap;
		}
		g.Restore(state);
	}
	if (maxScroll > 0.5f) {
		const float trackX = cardX + cardW - 10.0f;
		const float trackY = listTop + 2.0f;
		const float trackH = bodyH - 4.0f;
		const float thumbH = (std::max)(24.0f, trackH * bodyH / total);
		const float fraction = (std::max)(0.0f, (std::min)(1.0f, noticePopupScroll / maxScroll));
		FillRound(g, RectF(trackX, trackY, 4.0f, trackH), 2.0f, C(d, 212, 220, 216, 69, 78, 74));
		FillRound(g, RectF(trackX, trackY + (trackH - thumbH) * fraction, 4.0f, thumbH), 2.0f, fade(primary));
	}

	const float buttonH = 40.0f;
	const float buttonY = cardY + cardH - 24.0f - buttonH;
	const float right = cardX + cardW - pad;
	const RectF primaryRect(right - 100.0f, buttonY, 100.0f, buttonH);
	PaintButton(g, primaryRect, L"知道了", kNoticePopupPrimary, ButtonStyle::Primary, 20.0f);
	noticePopupPrimaryRect = ToRect(primaryRect);
	const RectF secondaryRect(primaryRect.X - 10.0f - 120.0f, buttonY, 120.0f, buttonH);
	PaintButton(g, secondaryRect, L"查看公告栏", kNoticePopupSecondary, ButtonStyle::Ghost, 20.0f);
	noticePopupSecondaryRect = ToRect(secondaryRect);

	auto ring = [&](int id, const RectF& rect) {
		if (focusTarget != id) return;
		StrokeRound(g, RectF(rect.X - 3.0f, rect.Y - 3.0f, rect.Width + 6.0f, rect.Height + 6.0f),
			23.0f, fade(primary), 2.0f);
	};
	ring(kNoticePopupPrimary, primaryRect);
	ring(kNoticePopupSecondary, secondaryRect);
}

int MainWindow::HitNoticePopupAt(POINT point) const
{
	if (!noticePopupVisible) return -1;
	if (!IsRectEmpty(&noticePopupPrimaryRect) && Hit(noticePopupPrimaryRect, point)) return kNoticePopupPrimary;
	if (!IsRectEmpty(&noticePopupSecondaryRect) && Hit(noticePopupSecondaryRect, point)) return kNoticePopupSecondary;
	return -1;
}

bool MainWindow::HandleNoticePopupClick(POINT point)
{
	if (!noticePopupVisible) return false;
	const int target = HitNoticePopupAt(point);
	if (target == kNoticePopupPrimary) {
		CloseNoticePopup();
		return true;
	}
	if (target == kNoticePopupSecondary) {
		CloseNoticePopup();
		SelectPage(Page::Notice);
		return true;
	}
	return true;
}

// ---------------------------------------------------------------- 聊天室实现

void MainWindow::EnsureChatEdits()
{
	auto ensure = [this](HWND& edit, int id, DWORD style) {
		if (edit) return;
		edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_TABSTOP | style,
			0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
			JTAppGetInstanceDirect(), nullptr);
		if (!edit) return;
		if (controlFont) SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	};
	ensure(chatNameEdit, kChatNameEdit, ES_AUTOHSCROLL);
	ensure(chatPassEdit, kChatPassEdit, ES_AUTOHSCROLL | ES_PASSWORD);
	ensure(chatInputEdit, kChatInputEdit, ES_AUTOHSCROLL);
	if (chatNameEdit) SendMessageW(chatNameEdit, EM_SETLIMITTEXT, 32, 0);
	if (chatPassEdit) SendMessageW(chatPassEdit, EM_SETLIMITTEXT, 64, 0);
	if (chatInputEdit) SendMessageW(chatInputEdit, EM_SETLIMITTEXT, 500, 0);
	if (chatEditProc) return;
	for (HWND edit : { chatNameEdit, chatPassEdit, chatInputEdit }) {
		if (!edit) continue;
		chatEditProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(edit, GWLP_WNDPROC,
			reinterpret_cast<LONG_PTR>(ChatEditProc)));
	}
}

void MainWindow::PositionChatEdits()
{
	const bool anyDialog = ModalDialogVisible();
	const bool chatActive = page == Page::Chat && !anyDialog;
	const bool marketLogin = page == Page::Market && !chatLoggedIn && !anyDialog;
	auto place = [this](HWND edit, const RECT& box, bool show) {
		if (!edit) return;
		if (!show || IsRectEmpty(&box)) {
			if (IsWindowVisible(edit)) ShowWindow(edit, SW_HIDE);
			return;
		}
		RECT target{};
		target.left = ToPhysical(static_cast<int>(box.left) + 12);
		target.top = ToPhysical(static_cast<int>(box.top) + 7);
		target.right = ToPhysical(static_cast<int>(box.right) - 12);
		target.bottom = ToPhysical(static_cast<int>(box.bottom) - 7);
		RECT current{};
		GetWindowRect(edit, &current);
		MapWindowPoints(HWND_DESKTOP, _hWnd, reinterpret_cast<POINT*>(&current), 2);
		if (!EqualRect(&current, &target)) {
			SetWindowPos(edit, HWND_TOP, target.left, target.top,
				target.right - target.left, target.bottom - target.top, SWP_NOACTIVATE);
		}
		if (!IsWindowVisible(edit)) ShowWindow(edit, SW_SHOW);
	};
	place(chatNameEdit, chatNameRect, (chatActive && !chatLoggedIn) || marketLogin);
	place(chatPassEdit, chatPassRect, (chatActive && !chatLoggedIn) || marketLogin);
	place(chatInputEdit, chatInputRect, chatActive && chatLoggedIn);
}

LRESULT CALLBACK MainWindow::ChatEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	MainWindow* self = currentMainWindow;
	if (self && message == WM_KEYDOWN) {
		if (wParam == VK_RETURN) {
			if (hwnd == self->chatInputEdit) self->SendChatMessage();
			else self->SubmitChatAuth(false);
			return 0;
		}
		if (wParam == VK_ESCAPE) {
			SetFocus(self->_hWnd);
			return 0;
		}
		if (wParam == VK_TAB) {
			HWND order[3] = { self->chatNameEdit, self->chatPassEdit, self->chatInputEdit };
			int current = 0;
			for (int i = 0; i < 3; ++i) if (order[i] == hwnd) current = i;
			const int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 2 : 1;
			for (int n = 1; n <= 3; ++n) {
				HWND candidate = order[(current + step * n) % 3];
				if (candidate && IsWindowVisible(candidate)) {
					SetFocus(candidate);
					break;
				}
			}
			return 0;
		}
	}
	if (self && self->chatEditProc) {
		return CallWindowProcW(self->chatEditProc, hwnd, message, wParam, lParam);
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

void MainWindow::EnterChatPage()
{
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	chatAuthSurface = 0;
	EnsureChatEdits();
	if (!chatLoggedIn && !chatToken.empty() && !chatAuthPending && !chatSending) {
		if (chatNameEdit && ReadControlText(chatNameEdit).empty() && !chatName.empty()) {
			SetWindowTextW(chatNameEdit, chatName.c_str());
		}
		const std::string json = "{\"op\":\"me\",\"token\":" + ChatQuote(chatToken) + "}";
		chatStatus = L"正在恢复上次登录…";
		chatStatusError = false;
		StartChatRequest(kChatOpMe, json);
	}
	else if (!chatLoggedIn && chatNameEdit && ReadControlText(chatNameEdit).empty() && !chatName.empty()) {
		SetWindowTextW(chatNameEdit, chatName.c_str());
	}
	if (chatLoggedIn) {
		chatLastPollAt = 0;
		PollChatIfDue();
	}
	PositionChatEdits();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::SubmitChatAuth(bool registerAccount)
{
	if (chatLoggedIn || chatAuthPending || chatSending) return;
	chatAuthSurface = (page == Page::Market) ? 1 : 0;
	auto setStatus = [this](const std::wstring& text, bool isError) {
		if (chatAuthSurface == 1) { marketAuthStatus = text; marketAuthStatusError = isError; }
		else { chatStatus = text; chatStatusError = isError; }
	};
	const std::wstring name = TrimText(ReadControlText(chatNameEdit));
	const std::wstring password = ReadControlText(chatPassEdit);
	if (name.size() < 2 || name.size() > 16) {
		setStatus(L"昵称需为 2-16 位中文、字母、数字、下划线或减号", true);
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (password.size() < 6 || password.size() > 64) {
		setStatus(L"密码长度需为 6-64 位", true);
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	const std::string json = std::string("{\"op\":\"") + (registerAccount ? "register" : "login") +
		"\",\"name\":" + ChatQuote(name) + ",\"password\":" + ChatQuote(password) + "}";
	setStatus(registerAccount ? L"正在注册…" : L"正在登录…", false);
	StartChatRequest(registerAccount ? kChatOpRegister : kChatOpLogin, json);
	PositionChatEdits();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::SendChatMessage()
{
	if (!chatLoggedIn || chatAuthPending || chatSending) return;
	const std::wstring raw = ReadControlText(chatInputEdit);
	// 和服务端同样折叠：控制字符丢弃，连续空白压成一个空格。
	std::wstring clean;
	bool space = false;
	for (wchar_t ch : raw) {
		if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') { space = true; continue; }
		if (ch < 0x20 || ch == 0x7F) continue;
		if (space && !clean.empty()) clean.push_back(L' ');
		space = false;
		clean.push_back(ch);
	}
	if (clean.empty()) {
		ShowFastTip(L"先输入消息内容");
		return;
	}
	if (clean.size() > 500) clean.resize(500);
	std::string json = "{\"op\":\"send\",\"token\":" + ChatQuote(chatToken) +
		",\"text\":" + ChatQuote(clean);
	if (!chatTarget.empty()) json += ",\"to\":" + ChatQuote(chatTarget);
	json += "}";
	StartChatRequest(kChatOpSend, json);
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::PickChatFile(bool image)
{
	if (!chatLoggedIn || chatAuthPending || chatSending || chatFileDownloading) return;
	wchar_t file[MAX_PATH * 2] = {};
	OPENFILENAMEW ofn{};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = _hWnd;
	ofn.lpstrFilter = image
		? L"图片 (*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp)\0*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp\0所有文件 (*.*)\0*.*\0"
		: L"所有文件 (*.*)\0*.*\0";
	ofn.nFilterIndex = 1;
	ofn.lpstrFile = file;
	ofn.nMaxFile = _countof(file);
	ofn.lpstrTitle = image ? L"选择要发送的图片（最大 5 MB）" : L"选择要发送的文件（最大 5 MB）";
	ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
	if (!GetOpenFileNameW(&ofn)) return;
	const std::wstring path = file;
	std::wstring name = path;
	const size_t slash = name.find_last_of(L"\\/");
	if (slash != std::wstring::npos) name = name.substr(slash + 1);
	if (name.empty()) name = L"file";
	if (name.size() > 120) {
		const size_t dot = name.find_last_of(L'.');
		if (dot != std::wstring::npos && dot > 0 && name.size() - dot <= 12 && 120 > (name.size() - dot)) {
			name = name.substr(0, 120 - (name.size() - dot)) + name.substr(dot);
		}
		else {
			name.resize(120);
		}
	}
	std::string bytes;
	std::wstring error;
	if (!ReadFileBytesLimited(path, kChatFileMax, bytes, error)) {
		chatStatus = (error.empty() ? std::wstring(L"读取文件失败") : error) + L"（最大 5 MB）";
		chatStatusError = true;
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	const std::string data = ChatBase64(bytes);
	std::string json = "{\"op\":\"send\",\"token\":" + ChatQuote(chatToken) + ",\"text\":\"\"";
	if (!chatTarget.empty()) json += ",\"to\":" + ChatQuote(chatTarget);
	json += ",\"file\":{\"name\":" + ChatQuote(name) +
		",\"kind\":\"" + (image ? "image" : "file") +
		"\",\"data\":\"" + data + "\"}}";
	chatStatus = image ? L"正在发送图片…" : L"正在发送文件…";
	chatStatusError = false;
	StartChatRequest(kChatOpSend, json);
	PositionChatEdits();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::OpenChatFile(size_t index)
{
	if (!chatLoggedIn || chatAuthPending || chatSending || chatFileDownloading) return;
	if (index >= chatFileLinks.size()) return;
	const ChatFileLink link = chatFileLinks[index];
	if (link.md5.empty()) return;
	if (link.expired) {
		ShowFastTip(L"文件已过期：超过 14 天已自动销毁");
		return;
	}
	const std::wstring path = ChatDownloadPath(link.md5, link.name);
	if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
		ShellExecuteW(_hWnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
		return;
	}
	chatFileDownloadName = link.name;
	chatStatus = L"正在下载文件…";
	chatStatusError = false;
	const std::string json = "{\"op\":\"file\",\"token\":" + ChatQuote(chatToken) +
		",\"md5\":" + ChatQuote(link.md5) + "}";
	StartChatRequest(kChatOpFile, json);
	PositionChatEdits();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::LogoutChat()
{
	++chatEpoch;
	const std::wstring previous = chatName;
	chatLoggedIn = false;
	chatAuthPending = false;
	chatSending = false;
	chatPolling = false;
	chatAuthKind = 0;
	chatName.clear();
	chatToken.clear();
	chatTarget.clear();
	chatUsers.clear();
	chatOnlineCount = 0;
	chatUserScroll = 0;
	chatUserVisibleRows = 0;
	chatMessages.clear();
	chatLastId = 0;
	chatScrollRows = 0;
	chatLastPollAt = 0;
	chatFileDownloading = false;
	chatFileDownloadName.clear();
	chatFileLinks.clear();
	chatPickFileRect = {};
	chatPickImageRect = {};
	chatStatus.clear();
	chatStatusError = false;
	JTAppGetSettingsDirect()->SetSettingStr(L"ChatToken", L"");
	// 应用市场的授权与页面状态都跟着账号走：退出就全部作废。
	marketAuthorized = false;
	marketAuthName.clear();
	marketAuthOpen = false;
	marketAuthStatus.clear();
	marketAuthStatusError = false;
	marketUploadOpen = false;
	marketUploadInFlight = false;
	marketUploadIsUpdate = false;
	marketUploadStatus.clear();
	marketUploadStatusError = false;
	marketUploadZipPath.clear();
	marketReviewOpen = false;
	marketReviewInFlight = false;
	marketReviewStatus.clear();
	marketReviewStatusError = false;
	marketReviewAppId.clear();
	marketReviewAppName.clear();
	marketReviewRating = 0;
	marketReviewTextRect = {};
	marketReviewSubmitRect = {};
	marketReviewCancelRect = {};
	for (RECT& rect : marketReviewStarRects) rect = {};
	marketAuthAllowRect = {};
	marketAuthDenyRect = {};
	marketUpPickRect = {};
	marketUpSubmitRect = {};
	marketUpCancelRect = {};
	marketApps.clear();
	marketStatus.clear();
	marketStatusError = false;
	marketLoadFailed = false;
	marketNotice.clear();
	marketTop = 0;
	marketVisibleCards = 0;
	SetMarketMy(false, L"", L"", L"", L"", L"", L"", L"", L"", L"", L"", L"");
	if (chatNameEdit) SetWindowTextW(chatNameEdit, previous.c_str());
	if (chatPassEdit) SetWindowTextW(chatPassEdit, L"");
	if (chatInputEdit) SetWindowTextW(chatInputEdit, L"");
	if (GetFocus() == chatInputEdit || GetFocus() == chatNameEdit || GetFocus() == chatPassEdit) {
		SetFocus(_hWnd);
	}
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	PositionChatEdits();
	PositionMarketEdits();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::StartChatRequest(int kind, const std::string& request)
{
	auto* context = new (std::nothrow) ChatApiContext;
	if (!context) {
		chatStatus = L"内存不足，无法发起请求";
		chatStatusError = true;
		return;
	}
	context->window = _hWnd;
	context->op = kind;
	context->epoch = chatEpoch;
	context->request = request;
	HANDLE thread = CreateThread(nullptr, 0, ChatApiThread, context, 0, nullptr);
	if (!thread) {
		delete context;
		chatStatus = L"无法创建网络线程";
		chatStatusError = true;
		return;
	}
	CloseHandle(thread);
	if (kind == kChatOpPoll) chatPolling = true;
	else if (kind == kChatOpSend) chatSending = true;
	else if (kind == kChatOpFile) chatFileDownloading = true;
	else {
		chatAuthPending = true;
		chatAuthKind = kind;
		chatAuthRequestSurface = chatAuthSurface;
	}
}

void MainWindow::PollChatIfDue()
{
	if (page != Page::Chat || !chatLoggedIn || chatPolling || chatSending || chatFileDownloading || chatAuthPending) return;
	const ULONGLONG now = GetTickCount64();
	if (chatLastPollAt != 0 && now - chatLastPollAt < 3000) return;
	chatLastPollAt = now;
	const std::string json = "{\"op\":\"poll\",\"token\":" + ChatQuote(chatToken) +
		",\"after\":" + std::to_string(chatLastId) + "}";
	StartChatRequest(kChatOpPoll, json);
}

void MainWindow::FinishChatRequest(int kind, unsigned int epoch, bool ok, const std::string& body,
	const std::wstring& error)
{
	if (epoch != chatEpoch) return;
	switch (kind) {
	case kChatOpPoll: chatPolling = false; break;
	case kChatOpSend: chatSending = false; break;
	case kChatOpFile: chatFileDownloading = false; break;
	default:
		chatAuthPending = false;
		chatAuthKind = 0;
		break;
	}

	JsonValue root;
	const bool parsed = ok && ParseJsonUtf8(body, root);
	const bool success = parsed && root.Bool(L"ok", false);
	const std::wstring apiError = parsed ? root.Str(L"error") : std::wstring();
	const std::wstring transport = error.empty() ? std::wstring(L"网络错误") : error;
	auto isExpired = [](const std::wstring& message) {
		return message.find(L"过期") != std::wstring::npos ||
			message.find(L"重新登录") != std::wstring::npos ||
			message.find(L"令牌") != std::wstring::npos;
	};
	auto finishPaint = [this]() {
		PositionChatEdits();
		InvalidateRect(_hWnd, nullptr, FALSE);
	};
	const int surface = chatAuthRequestSurface;
	auto setAuthStatus = [this, surface](const std::wstring& text, bool isError) {
		if (surface == 1) { marketAuthStatus = text; marketAuthStatusError = isError; }
		else { chatStatus = text; chatStatusError = isError; }
	};

	if (kind == kChatOpPoll) {
		if (!success) {
			const std::wstring message = !apiError.empty() ? apiError
				: (ok ? std::wstring(L"服务器返回了无法解析的内容") : (L"连不上服务器：" + transport));
			if (isExpired(message)) {
				LogoutChat();
				chatStatus = message;
				chatStatusError = true;
			}
			else if (ok) {
				chatStatus = message;
				chatStatusError = true;
			}
			finishPaint();
			return;
		}
		if (chatStatusError) {
			chatStatus.clear();
			chatStatusError = false;
		}
		const JsonValue* messages = root.Find(L"messages");
		if (messages && messages->type == JsonValue::Type::Array) {
			for (const JsonValue& item : messages->array) {
				const long long id = item.Int(L"id", 0);
				if (id <= chatLastId) continue;
				ChatMessage message;
				message.id = id;
				message.name = item.Str(L"name");
				message.text = item.Str(L"text");
				message.to = item.Str(L"to");
				message.when = FormatChatTime(item.Int(L"t", 0));
				message.mine = !chatName.empty() &&
					lstrcmpiW(message.name.c_str(), chatName.c_str()) == 0;
				const JsonValue* file = item.Find(L"file");
				if (file && file->type == JsonValue::Type::Object) {
					message.hasFile = true;
					message.fileMd5 = file->Str(L"md5");
					message.fileName = file->Str(L"name");
					message.fileKind = file->Str(L"kind");
					message.fileSize = static_cast<unsigned long long>(file->Int(L"size", 0));
					message.fileExpired = file->Bool(L"expired", false);
				}
				if (message.name.empty() || (message.text.empty() && !message.hasFile)) continue;
				chatMessages.push_back(std::move(message));
				chatLastId = id;
			}
			if (chatMessages.size() > 300) {
				chatMessages.erase(chatMessages.begin(),
					chatMessages.begin() + static_cast<ptrdiff_t>(chatMessages.size() - 300));
			}
		}
		const JsonValue* users = root.Find(L"users");
		if (users && users->type == JsonValue::Type::Array) {
			chatUsers.clear();
			int onlineCount = 0;
			for (const JsonValue& item : users->array) {
				if (item.type != JsonValue::Type::Object) continue;
				ChatUser user;
				user.name = item.Str(L"name");
				if (user.name.empty()) continue;
				user.online = item.Bool(L"online", false);
				if (user.online) ++onlineCount;
				chatUsers.push_back(std::move(user));
			}
			chatOnlineCount = onlineCount;
		}
		else {
			const JsonValue* online = root.Find(L"online");
			if (online && online->type == JsonValue::Type::Array) {
				chatUsers.clear();
				for (const JsonValue& item : online->array) {
					if (item.type == JsonValue::Type::String && !item.string.empty()) {
						ChatUser user;
						user.name = item.string;
						user.online = true;
						chatUsers.push_back(std::move(user));
					}
				}
				chatOnlineCount = static_cast<int>(chatUsers.size());
			}
		}
		finishPaint();
		return;
	}

	if (kind == kChatOpFile) {
		if (success) {
			const std::wstring md5 = root.Str(L"md5");
			std::wstring name = root.Str(L"name");
			if (name.empty()) {
				name = chatFileDownloadName.empty() ? std::wstring(L"file") : chatFileDownloadName;
			}
			std::string bytes;
			if (!md5.empty() && ChatBase64Decode(ChatUtf8(root.Str(L"data")), bytes) && !bytes.empty()) {
				const std::wstring path = ChatDownloadPath(md5, name);
				EnsureDirectoryTree(ChatDownloadsRoot());
				bool written = false;
				HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
					FILE_ATTRIBUTE_NORMAL, nullptr);
				if (file != INVALID_HANDLE_VALUE) {
					DWORD writtenBytes = 0;
					written = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()),
						&writtenBytes, nullptr) && writtenBytes == bytes.size();
					CloseHandle(file);
				}
				if (written) {
					chatStatus.clear();
					chatStatusError = false;
					ShowFastTip((L"文件已保存：" + path).c_str());
					if (currentLogger) {
						currentLogger->LogInfo(L"聊天室：文件已保存到 %s（%llu 字节）",
							path.c_str(), static_cast<unsigned long long>(bytes.size()));
					}
					ShellExecuteW(_hWnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
				}
				else {
					chatStatus = L"文件保存失败";
					chatStatusError = true;
				}
			}
			else {
				chatStatus = L"文件数据无法解析";
				chatStatusError = true;
			}
		}
		else {
			const std::wstring message = !apiError.empty() ? apiError
				: (ok ? std::wstring(L"文件下载失败") : (L"下载失败：" + transport));
			if (message.find(L"不存在") != std::wstring::npos ||
				message.find(L"14 天") != std::wstring::npos ||
				message.find(L"保留期") != std::wstring::npos) {
				chatStatus = message;
				chatStatusError = true;
			}
			else if (isExpired(message)) {
				LogoutChat();
				chatStatus = message;
				chatStatusError = true;
			}
			else {
				chatStatus = message;
				chatStatusError = true;
			}
		}
		chatFileDownloadName.clear();
		finishPaint();
		return;
	}

	if (kind == kChatOpSend) {
		if (success) {
			if (chatInputEdit) SetWindowTextW(chatInputEdit, L"");
			chatStatus.clear();
			chatStatusError = false;
			chatLastPollAt = 0;
			finishPaint();
			PollChatIfDue();
			return;
		}
		const std::wstring message = !apiError.empty() ? apiError
			: (ok ? std::wstring(L"发送失败") : (L"发送失败：" + transport));
		if (isExpired(message)) {
			LogoutChat();
			chatStatus = message;
			chatStatusError = true;
		}
		else {
			chatStatus = message;
			chatStatusError = true;
		}
		finishPaint();
		return;
	}

	// login / register / me
	if (success) {
		std::wstring token = root.Str(L"token");
		if (kind == kChatOpMe) token = chatToken;
		const std::wstring name = root.Str(L"name");
		if (token.empty() || name.empty()) {
			setAuthStatus(L"服务器返回的登录信息不完整", true);
			finishPaint();
			return;
		}
		chatToken = token;
		chatName = name;
		chatLoggedIn = true;
		chatTarget.clear();
		chatUsers.clear();
		chatOnlineCount = 0;
		chatUserScroll = 0;
		chatUserVisibleRows = 0;
		chatMessages.clear();
		chatLastId = 0;
		chatScrollRows = 0;
		chatFileLinks.clear();
		chatFileDownloading = false;
		chatFileDownloadName.clear();
		chatStatus.clear();
		chatStatusError = false;
		chatLastPollAt = 0;
		auto settings = JTAppGetSettingsDirect();
		settings->SetSettingStr(L"ChatName", chatName);
		settings->SetSettingStr(L"ChatToken", chatToken);
		if (chatPassEdit) SetWindowTextW(chatPassEdit, L"");
		if (chatInputEdit) SetWindowTextW(chatInputEdit, L"");
		if (surface == 1) {
			marketAuthStatus.clear();
			marketAuthStatusError = false;
			if (currentLogger) {
				currentLogger->LogInfo(L"应用市场：%s成功（%s）",
					kind == kChatOpRegister ? L"注册" : (kind == kChatOpMe ? L"恢复登录" : L"登录"),
					chatName.c_str());
			}
			if (page == Page::Market) OpenMarketAuthDialog();
			finishPaint();
			return;
		}
		if (currentLogger) {
			currentLogger->LogInfo(L"聊天室：%s成功（%s）",
				kind == kChatOpRegister ? L"注册" : (kind == kChatOpMe ? L"恢复登录" : L"登录"),
				chatName.c_str());
		}
		finishPaint();
		PollChatIfDue();
		return;
	}
	if (kind == kChatOpMe) {
		if (ok && !apiError.empty()) {
			chatToken.clear();
			JTAppGetSettingsDirect()->SetSettingStr(L"ChatToken", L"");
			setAuthStatus(apiError, true);
		}
		else {
			setAuthStatus(L"连不上服务器：" + transport, true);
		}
		finishPaint();
		return;
	}
	setAuthStatus(!apiError.empty() ? apiError
		: (ok ? std::wstring(L"服务器返回了无法解析的内容") : (L"连不上服务器：" + transport)), true);
	finishPaint();
}

int MainWindow::HitChatPageAt(POINT point) const
{
	if (page != Page::Chat) return -1;
	if (!chatLoggedIn) {
		if (Hit(chatLoginRect, point)) return kChatLogin;
		if (Hit(chatRegisterRect, point)) return kChatRegister;
		return -1;
	}
	if (Hit(chatSendRect, point)) return kChatSend;
	if (Hit(chatLogoutRect, point)) return kChatLogout;
	if (!IsRectEmpty(&chatBackPublicRect) && Hit(chatBackPublicRect, point)) return kChatBackPublic;
	if (!IsRectEmpty(&chatPickFileRect) && Hit(chatPickFileRect, point)) return kChatPickFile;
	if (!IsRectEmpty(&chatPickImageRect) && Hit(chatPickImageRect, point)) return kChatPickImage;
	for (int i = 0; i < kChatFileMaxLinks && i < static_cast<int>(chatFileLinks.size()); ++i) {
		const RECT& rect = chatFileLinks[static_cast<size_t>(i)].rect;
		if (!IsRectEmpty(&rect) && Hit(rect, point)) return kChatFileFirst + i;
	}
	for (int i = 0; i < kChatOnlineMaxRows && i < static_cast<int>(chatOnlineRowNames.size()); ++i) {
		if (!IsRectEmpty(&chatOnlineRowRects[i]) && Hit(chatOnlineRowRects[i], point)) {
			return kChatOnlineRowFirst + i;
		}
	}
	return -1;
}

void MainWindow::PaintChat(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const bool d = darkMode;
	const Color titleColor = C(d, 30, 36, 33, 225, 233, 229);
	const Color bodyColor = C(d, 81, 91, 86, 171, 183, 177);
	const Color mutedColor = C(d, 116, 125, 120, 146, 158, 152);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);
	const Color surface = C(d, 255, 255, 255, 33, 40, 37);
	const Color fieldFill = C(d, 243, 247, 245, 38, 45, 42);
	const Color fieldLine = C(d, 210, 220, 214, 52, 62, 57);

	chatListRect = {};
	chatNameRect = {};
	chatPassRect = {};
	chatInputRect = {};
	chatLoginRect = {};
	chatRegisterRect = {};
	chatSendRect = {};
	chatLogoutRect = {};
	chatBackPublicRect = {};
	chatPickFileRect = {};
	chatPickImageRect = {};
	chatOnlineRect = {};
	chatVisibleRows = 0;
	chatVisibleCount = 0;
	chatUserVisibleRows = 0;
	chatOnlineRowNames.clear();
	chatFileLinks.clear();
	for (RECT& rect : chatOnlineRowRects) rect = {};

	if (!chatLoggedIn) {
		const float cardW = 460.0f;
		const float cardH = 372.0f;
		const float cx = x + (w - cardW) * 0.5f;
		const float availH = static_cast<float>(height) - y;
		const float cy = y + (std::max)(8.0f, (availH - cardH) * 0.5f - 8.0f);
		SoftShadow(g, RectF(cx, cy, cardW, cardH), 14, d);
		FillRound(g, RectF(cx, cy, cardW, cardH), 14, surface);
		DrawIcon(g, 17, cx + 30, cy + 26, primary, 26);
		Text(g, L"聊天室", cx + 68, cy + 22, 240, 30, 20, FontStyleBold, titleColor);
		TextSingleLine(g, L"取个昵称、设个密码即可使用；消息经双向加密通道发送。",
			cx + 30, cy + 58, cardW - 60, 18, 10, FontStyleRegular, mutedColor);

		Text(g, L"昵称", cx + 30, cy + 92, 120, 16, 10, FontStyleBold, bodyColor);
		chatNameRect = ToRect(RectF(cx + 30, cy + 112, cardW - 60, 42));
		FillRound(g, RectF(cx + 30, cy + 112, cardW - 60, 42), 12, fieldFill);
		StrokeRound(g, RectF(cx + 30, cy + 112, cardW - 60, 42), 12,
			GetFocus() == chatNameEdit ? primary : fieldLine, GetFocus() == chatNameEdit ? 1.6f : 1.0f);

		Text(g, L"密码", cx + 30, cy + 168, 120, 16, 10, FontStyleBold, bodyColor);
		chatPassRect = ToRect(RectF(cx + 30, cy + 188, cardW - 60, 42));
		FillRound(g, RectF(cx + 30, cy + 188, cardW - 60, 42), 12, fieldFill);
		StrokeRound(g, RectF(cx + 30, cy + 188, cardW - 60, 42), 12,
			GetFocus() == chatPassEdit ? primary : fieldLine, GetFocus() == chatPassEdit ? 1.6f : 1.0f);

		TextSingleLine(g, L"昵称 2-16 位；密码至少 6 位。同一网络每天最多注册 2 个账号。",
			cx + 30, cy + 240, cardW - 60, 18, 10, FontStyleRegular, mutedColor);

		const bool loginPending = chatAuthPending && chatAuthSurface == 0 && chatAuthKind == kChatOpLogin;
		const bool registerPending = chatAuthPending && chatAuthSurface == 0 && chatAuthKind == kChatOpRegister;
		chatLoginRect = ToRect(RectF(cx + 30, cy + 272, 150, 40));
		chatRegisterRect = ToRect(RectF(cx + 192, cy + 272, 112, 40));
		PaintButton(g, RectF(cx + 30, cy + 272, 150, 40),
			loginPending ? L"登录中…" : L"登录", kChatLogin, ButtonStyle::Primary, 20, -1, !chatAuthPending);
		PaintButton(g, RectF(cx + 192, cy + 272, 112, 40),
			registerPending ? L"注册中…" : L"注册", kChatRegister, ButtonStyle::Tonal, 20, -1, !chatAuthPending);

		if (!chatStatus.empty()) {
			Text(g, chatStatus.c_str(), cx + 30, cy + 322, cardW - 60, 40, 10,
				chatStatusError ? FontStyleBold : FontStyleRegular,
				chatStatusError ? errorColor : primary);
		}
		PositionChatEdits();
		return;
	}

	const float topH = 54.0f;
	const float gap = 12.0f;
	const float bottomH = 84.0f;
	const float onlineW = 184.0f;
	const float colGap = 12.0f;
	const float msgW = w - onlineW - colGap;
	const float listY = y + topH + gap;
	const float listH = (std::max)(120.0f, static_cast<float>(height) - listY - bottomH - 20.0f);

	SoftShadow(g, RectF(x, y, w, topH), 12, d);
	FillRound(g, RectF(x, y, w, topH), 12, surface);
	FillRound(g, RectF(x + 16, y + 11, 32, 32), 16, primary);
	if (!chatName.empty()) {
		const std::wstring initial(1, chatName[0]);
		Text(g, initial.c_str(), x + 16, y + 15, 32, 24, 13, FontStyleBold,
			C(d, 255, 255, 255, 0, 55, 49), StringAlignmentCenter);
	}
	TextSingleLine(g, chatName.c_str(), x + 58, y + 10, 260, 22, 14, FontStyleBold, titleColor);
	const std::wstring subtitle = chatTarget.empty()
		? std::wstring(L"已登录 · 公共聊天室，所有登录用户可见 · 服务器保留最近 500 条")
		: (L"私聊 · 与 " + chatTarget + L" 的对话，仅你们两人可见");
	TextSingleLine(g, subtitle.c_str(), x + 58, y + 32, w - (chatTarget.empty() ? 180.0f : 300.0f), 16, 9,
		FontStyleRegular, mutedColor);
	chatLogoutRect = ToRect(RectF(x + w - 112, y + 11, 96, 32));
	PaintButton(g, RectF(x + w - 112, y + 11, 96, 32), L"退出登录", kChatLogout,
		ButtonStyle::Ghost, 16, -1);
	if (!chatTarget.empty()) {
		const float backW = 84.0f;
		const float backX = x + w - 112 - 8 - backW;
		chatBackPublicRect = ToRect(RectF(backX, y + 11, backW, 32));
		PaintButton(g, RectF(backX, y + 11, backW, 32), L"返回大厅", kChatBackPublic,
			ButtonStyle::Ghost, 16, -1);
	}

	SoftShadow(g, RectF(x, listY, msgW, listH), 12, d);
	FillRound(g, RectF(x, listY, msgW, listH), 12, surface);
	chatListRect = ToRect(RectF(x + 8, listY + 8, msgW - 16, listH - 16));

	std::vector<size_t> visible;
	visible.reserve(chatMessages.size());
	for (size_t i = 0; i < chatMessages.size(); ++i) {
		if (ChatMessageVisibleIn(chatMessages[i], chatTarget)) visible.push_back(i);
	}
	const float baseRowH = 62.0f;
	const float fileRowExtra = 32.0f;
	const float areaTop = listY + 12.0f;
	const float areaH = listH - 24.0f;
	chatVisibleRows = (std::max)(1, static_cast<int>(std::floor(areaH / baseRowH)));
	const int total = static_cast<int>(visible.size());
	chatVisibleCount = total;
	const int maxScroll = (std::max)(0, total - chatVisibleRows);
	chatScrollRows = (std::max)(0, (std::min)(chatScrollRows, maxScroll));
	if (total == 0) {
		const std::wstring line = chatTarget.empty()
			? std::wstring(L"还没有人说话，来说第一句吧。")
			: (L"还没有和 " + chatTarget + L" 的私聊消息，打个招呼吧。");
		Text(g, line.c_str(), x + 20, listY + listH * 0.5f - 12, msgW - 40, 24, 12,
			FontStyleRegular, mutedColor, StringAlignmentCenter);
	}
	else {
		const int end = total - chatScrollRows;
		int start = end;
		float usedH = 0.0f;
		while (start > 0) {
			const ChatMessage& prev = chatMessages[visible[static_cast<size_t>(start - 1)]];
			const float nextH = baseRowH + (prev.hasFile ? fileRowExtra : 0.0f);
			if (usedH + nextH > areaH && start < end) break;
			usedH += nextH;
			--start;
		}
		float ry = areaTop;
		for (int k = start; k < end; ++k) {
			const ChatMessage& message = chatMessages[visible[static_cast<size_t>(k)]];
			const float rowH = baseRowH + (message.hasFile ? fileRowExtra : 0.0f);
			if (message.mine) {
				FillRound(g, RectF(x + 14, ry - 2, msgW - 28, rowH - 6), 8,
					C(d, 226, 241, 234, 43, 76, 69));
			}
			std::wstring sender = message.name;
			if (message.mine && !message.to.empty()) sender += L"（私聊）";
			TextSingleLine(g, sender.c_str(), x + 26, ry + 4, msgW - 140, 18, 11,
				FontStyleBold, message.mine ? primary : titleColor);
			TextSingleLine(g, message.when.c_str(), x + msgW - 92, ry + 6, 72, 16, 9,
				FontStyleRegular, mutedColor);
			if (!message.text.empty()) {
				Text(g, message.text.c_str(), x + 26, ry + 23, msgW - 52, 34, 11,
					FontStyleRegular, bodyColor);
			}
			if (message.hasFile) {
				const float fileY = ry + (message.text.empty() ? 26.0f : 57.0f);
				const float cardW = (std::min)(msgW - 52.0f, 340.0f);
				const RectF cardRect(x + 26, fileY, cardW, 26.0f);
				FillRound(g, cardRect, 8, fieldFill);
				StrokeRound(g, cardRect, 8, message.fileExpired ? errorColor : fieldLine, 1.0f);
				std::wstring label = message.fileKind == L"image" ? L"[图片] " : L"[文件] ";
				label += message.fileName.empty() ? std::wstring(L"未命名") : message.fileName;
				label += L" · " + FormatSizeText(message.fileSize);
				if (message.fileExpired) label += L" · 已过期";
				TextSingleLine(g, label.c_str(), x + 36, fileY + 4, cardW - 20, 18, 10,
					FontStyleRegular, message.fileExpired ? errorColor : primary);
				if (chatFileLinks.size() < static_cast<size_t>(kChatFileMaxLinks)) {
					ChatFileLink link;
					link.md5 = message.fileMd5;
					link.name = message.fileName;
					link.expired = message.fileExpired;
					link.rect = ToRect(cardRect);
					chatFileLinks.push_back(std::move(link));
				}
			}
			ry += rowH;
		}
		if (chatScrollRows > 0) {
			TextSingleLine(g, L"上面还有更早的消息 · 滚轮向下回到最新", x + 20, listY + listH - 20,
				msgW - 40, 14, 9, FontStyleRegular, mutedColor);
		}
	}

	// 用户名单：已注册用户全部列出，在线的置顶并带绿点；点击昵称切到私聊。
	const float ox = x + msgW + colGap;
	SoftShadow(g, RectF(ox, listY, onlineW, listH), 12, d);
	FillRound(g, RectF(ox, listY, onlineW, listH), 12, surface);
	chatOnlineRect = ToRect(RectF(ox, listY, onlineW, listH));
	const int userTotal = static_cast<int>(chatUsers.size());
	const std::wstring onlineTitle = L"用户 " + std::to_wstring(userTotal) +
		L" · 在线 " + std::to_wstring(chatOnlineCount);
	Text(g, onlineTitle.c_str(), ox + 14, listY + 12, onlineW - 28, 22, 12, FontStyleBold, titleColor);
	TextSingleLine(g, L"点击昵称私聊 · 绿点为在线", ox + 14, listY + 36, onlineW - 28, 16, 9,
		FontStyleRegular, mutedColor);
	{
		const float userRowH = 30.0f;
		const float rowsTop = listY + 58.0f;
		int maxRows = static_cast<int>((listH - 58.0f - 18.0f) / userRowH);
		if (maxRows < 1) maxRows = 1;
		if (maxRows > kChatOnlineMaxRows) maxRows = kChatOnlineMaxRows;
		chatUserVisibleRows = maxRows;
		const int userMaxScroll = (std::max)(0, userTotal - maxRows);
		chatUserScroll = (std::max)(0, (std::min)(chatUserScroll, userMaxScroll));
		float ry = rowsTop;
		int slot = 0;
		int drawn = 0;
		for (int i = chatUserScroll; i < userTotal && drawn < maxRows; ++i, ++drawn) {
			const ChatUser& user = chatUsers[static_cast<size_t>(i)];
			const bool self = lstrcmpiW(user.name.c_str(), chatName.c_str()) == 0;
			const bool selected = !chatTarget.empty() && lstrcmpiW(user.name.c_str(), chatTarget.c_str()) == 0;
			if (selected) {
				FillRound(g, RectF(ox + 8, ry, onlineW - 16, userRowH - 4), 8,
					C(d, 226, 241, 234, 43, 76, 69));
			}
			if (user.online) {
				SolidBrush dot(C(d, 22, 163, 96, 74, 217, 152));
				g.FillEllipse(&dot, ox + 13.0f, ry + 10.0f, 8.0f, 8.0f);
			}
			else {
				SolidBrush dot(C(d, 168, 176, 171, 104, 114, 108));
				g.FillEllipse(&dot, ox + 15.0f, ry + 12.0f, 4.0f, 4.0f);
			}
			if (!self && slot < kChatOnlineMaxRows) {
				chatOnlineRowRects[slot] = ToRect(RectF(ox + 8, ry, onlineW - 16, userRowH - 4));
				chatOnlineRowNames.push_back(user.name);
				++slot;
			}
			std::wstring label = user.name;
			if (self) label += L"（我）";
			TextSingleLine(g, label.c_str(), ox + 26, ry + 5, onlineW - 40, 18, 10,
				user.online && !self ? FontStyleBold : FontStyleRegular,
				selected ? primary : (self ? mutedColor : (user.online ? titleColor : bodyColor)));
			ry += userRowH;
		}
		if (userTotal == 0) {
			TextSingleLine(g, L"还没有注册用户", ox + 14, rowsTop + 4, onlineW - 28, 18, 10,
				FontStyleRegular, mutedColor);
		}
		else if (userTotal > chatUserScroll + maxRows) {
			const std::wstring more = L"还有 " + std::to_wstring(userTotal - chatUserScroll - maxRows) +
				L" 人 · 滚轮查看";
			TextSingleLine(g, more.c_str(), ox + 14, ry + 2, onlineW - 28, 16, 9,
				FontStyleRegular, mutedColor);
		}
		else if (chatUserScroll > 0) {
			TextSingleLine(g, L"滚轮向上查看名单", ox + 14, ry + 2, onlineW - 28, 16, 9,
				FontStyleRegular, mutedColor);
		}
	}

	const float inputY = listY + listH + gap;
	SoftShadow(g, RectF(x, inputY, w, bottomH), 12, d);
	FillRound(g, RectF(x, inputY, w, bottomH), 12, surface);
	const float sendW = 92.0f;
	const float pickW = 52.0f;
	const float btnGap = 8.0f;
	const float sendX = x + w - sendW - 14.0f;
	const float imageX = sendX - btnGap - pickW;
	const float fileX = imageX - btnGap - pickW;
	const float fieldW = (std::max)(120.0f, fileX - btnGap - (x + 16.0f));
	const bool chatBusy = chatSending || chatFileDownloading;
	chatInputRect = ToRect(RectF(x + 16, inputY + 10, fieldW, 40));
	chatPickFileRect = ToRect(RectF(fileX, inputY + 10, pickW, 40));
	chatPickImageRect = ToRect(RectF(imageX, inputY + 10, pickW, 40));
	chatSendRect = ToRect(RectF(sendX, inputY + 10, sendW, 40));
	FillRound(g, RectF(x + 16, inputY + 10, fieldW, 40), 12, fieldFill);
	StrokeRound(g, RectF(x + 16, inputY + 10, fieldW, 40), 12,
		GetFocus() == chatInputEdit ? primary : fieldLine, GetFocus() == chatInputEdit ? 1.6f : 1.0f);
	PaintButton(g, RectF(fileX, inputY + 10, pickW, 40), L"文件", kChatPickFile,
		ButtonStyle::Tonal, 16, -1, !chatBusy);
	PaintButton(g, RectF(imageX, inputY + 10, pickW, 40), L"图片", kChatPickImage,
		ButtonStyle::Tonal, 16, -1, !chatBusy);
	PaintButton(g, RectF(sendX, inputY + 10, sendW, 40),
		chatSending ? L"发送中…" : L"发送", kChatSend, ButtonStyle::Primary, 20, -1, !chatBusy);
	const std::wstring defaultHint = chatTarget.empty()
		? std::wstring(L"Enter 发送 · 3 秒一条 · 单条 500 字 · 文件/图片 ≤5MB，保留 14 天")
		: (L"正在私聊 " + chatTarget + L" · 文件/图片 ≤5MB，保留 14 天 · Enter 发送");
	const std::wstring hint = chatStatus.empty() ? defaultHint : chatStatus;
	TextSingleLine(g, hint.c_str(), x + 20, inputY + 56, w - 40, 18, 10,
		chatStatusError ? FontStyleBold : FontStyleRegular,
		chatStatusError ? errorColor : mutedColor);
	PositionChatEdits();
}

// ---------------------------------------------------------------- 应用市场实现

std::wstring MainWindow::MarketAppDir(const std::wstring& id) const
{
	return MarketAppsRoot() + L"\\" + id;
}

void MainWindow::SetMarketMy(bool has, const std::wstring& id, const std::wstring& name,
	const std::wstring& version, const std::wstring& status, const std::wstring& note,
	const std::wstring& summary, const std::wstring& desc, const std::wstring& exe,
	const std::wstring& updateStatus, const std::wstring& updateVersion,
	const std::wstring& updateNote)
{
	marketHasMy = has;
	marketMyId = has ? id : std::wstring();
	marketMyName = has ? name : std::wstring();
	marketMyVersion = has ? version : std::wstring();
	marketMyStatus = has ? status : std::wstring();
	marketMyNote = has ? note : std::wstring();
	marketMySummary = has ? summary : std::wstring();
	marketMyDesc = has ? desc : std::wstring();
	marketMyExe = has ? exe : std::wstring();
	marketMyUpdateStatus = has ? updateStatus : std::wstring();
	marketMyUpdateVersion = has ? updateVersion : std::wstring();
	marketMyUpdateNote = has ? updateNote : std::wstring();
}

void MainWindow::EnterMarketPage()
{
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	chatAuthSurface = 1;
	EnsureChatEdits();
	marketAuthOpen = false;
	marketUploadOpen = false;
	marketUploadInFlight = false;
	marketUploadIsUpdate = false;
	marketUploadStatus.clear();
	marketUploadStatusError = false;
	marketUploadZipPath.clear();
	marketReviewOpen = false;
	marketReviewInFlight = false;
	marketReviewStatus.clear();
	marketReviewStatusError = false;
	marketReviewAppId.clear();
	marketReviewAppName.clear();
	marketReviewRating = 0;
	marketReviewTextRect = {};
	marketReviewSubmitRect = {};
	marketReviewCancelRect = {};
	for (RECT& rect : marketReviewStarRects) rect = {};
	marketAuthAllowRect = {};
	marketAuthDenyRect = {};
	marketUpPickRect = {};
	marketUpSubmitRect = {};
	marketUpCancelRect = {};
	ApplyDialogOcclusion();
	if (!chatLoggedIn) {
		if (!chatToken.empty() && !chatAuthPending && !chatSending && !chatPolling) {
			if (chatNameEdit && ReadControlText(chatNameEdit).empty() && !chatName.empty()) {
				SetWindowTextW(chatNameEdit, chatName.c_str());
			}
			const std::string json = "{\"op\":\"me\",\"token\":" + ChatQuote(chatToken) + "}";
			marketAuthStatus = L"正在恢复上次登录…";
			marketAuthStatusError = false;
			StartChatRequest(kChatOpMe, json);
		}
		else if (chatNameEdit && ReadControlText(chatNameEdit).empty() && !chatName.empty()) {
			SetWindowTextW(chatNameEdit, chatName.c_str());
		}
		PositionChatEdits();
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (!MarketAccessGranted()) {
		OpenMarketAuthDialog();
		return;
	}
	if (marketApps.empty()) StartMarketFetch(false);
	PositionMarketEdits();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::OpenMarketAuthDialog()
{
	if (marketAuthOpen) return;
	marketAuthOpen = true;
	marketDialogAppear = 0.0f;
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	marketAuthAllowRect = {};
	marketAuthDenyRect = {};
	ApplyDialogOcclusion();
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::AllowMarketAuth()
{
	if (!chatLoggedIn) return;
	marketAuthOpen = false;
	marketAuthorized = true;
	marketAuthName = chatName;
	marketAuthStatus.clear();
	marketAuthStatusError = false;
	marketAuthAllowRect = {};
	marketAuthDenyRect = {};
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	if (currentLogger) currentLogger->LogInfo(L"应用市场：账号 %s 已授权", chatName.c_str());
	ApplyDialogOcclusion();
	StartMarketFetch(true);
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::DenyMarketAuth()
{
	marketAuthOpen = false;
	marketAuthorized = false;
	marketAuthName.clear();
	marketAuthAllowRect = {};
	marketAuthDenyRect = {};
	marketApps.clear();
	marketStatus.clear();
	marketStatusError = false;
	marketLoadFailed = false;
	marketNotice.clear();
	SetMarketMy(false, L"", L"", L"", L"", L"", L"", L"", L"", L"", L"", L"");
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::EnsureMarketEdits()
{
	auto ensure = [this](HWND& edit, int id, DWORD style) {
		if (edit) return;
		edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_TABSTOP | style,
			0, 0, 10, 10, _hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
			JTAppGetInstanceDirect(), nullptr);
		if (!edit) return;
		if (controlFont) SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(controlFont), TRUE);
	};
	ensure(upNameEdit, kUpNameEdit, ES_AUTOHSCROLL);
	ensure(upVersionEdit, kUpVersionEdit, ES_AUTOHSCROLL);
	ensure(upSummaryEdit, kUpSummaryEdit, ES_AUTOHSCROLL);
	ensure(upDescEdit, kUpDescEdit, ES_AUTOHSCROLL);
	ensure(upExeEdit, kUpExeEdit, ES_AUTOHSCROLL);
	ensure(marketReviewEdit, kMarketReviewEdit, ES_AUTOHSCROLL);
	if (upNameEdit) SendMessageW(upNameEdit, EM_SETLIMITTEXT, 32, 0);
	if (upVersionEdit) SendMessageW(upVersionEdit, EM_SETLIMITTEXT, 16, 0);
	if (upSummaryEdit) SendMessageW(upSummaryEdit, EM_SETLIMITTEXT, 80, 0);
	if (upDescEdit) SendMessageW(upDescEdit, EM_SETLIMITTEXT, 500, 0);
	if (upExeEdit) SendMessageW(upExeEdit, EM_SETLIMITTEXT, 80, 0);
	if (marketReviewEdit) SendMessageW(marketReviewEdit, EM_SETLIMITTEXT, 200, 0);
	if (marketEditProc) return;
	for (HWND edit : { upNameEdit, upVersionEdit, upSummaryEdit, upDescEdit, upExeEdit,
		marketReviewEdit }) {
		if (!edit) continue;
		marketEditProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(edit, GWLP_WNDPROC,
			reinterpret_cast<LONG_PTR>(MarketEditProc)));
	}
}

void MainWindow::PositionMarketEdits()
{
	const bool uploadShow = page == Page::Market && marketUploadOpen && !marketAuthOpen && !marketReviewOpen;
	const bool reviewShow = page == Page::Market && marketReviewOpen && !marketAuthOpen;
	auto place = [this](HWND edit, const RECT& box, bool show) {
		if (!edit) return;
		if (!show || IsRectEmpty(&box)) {
			if (IsWindowVisible(edit)) ShowWindow(edit, SW_HIDE);
			return;
		}
		RECT target{};
		target.left = ToPhysical(static_cast<int>(box.left) + 10);
		target.top = ToPhysical(static_cast<int>(box.top) + 5);
		target.right = ToPhysical(static_cast<int>(box.right) - 10);
		target.bottom = ToPhysical(static_cast<int>(box.bottom) - 5);
		RECT current{};
		GetWindowRect(edit, &current);
		MapWindowPoints(HWND_DESKTOP, _hWnd, reinterpret_cast<POINT*>(&current), 2);
		if (!EqualRect(&current, &target)) {
			SetWindowPos(edit, HWND_TOP, target.left, target.top,
				target.right - target.left, target.bottom - target.top, SWP_NOACTIVATE);
		}
		if (!IsWindowVisible(edit)) ShowWindow(edit, SW_SHOW);
	};
	place(upNameEdit, upNameRect, uploadShow);
	place(upVersionEdit, upVersionRect, uploadShow);
	place(upSummaryEdit, upSummaryRect, uploadShow);
	place(upDescEdit, upDescRect, uploadShow);
	place(upExeEdit, upExeRect, uploadShow);
	place(marketReviewEdit, marketReviewTextRect, reviewShow);
}

LRESULT CALLBACK MainWindow::MarketEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	MainWindow* self = currentMainWindow;
	if (self && self->marketReviewOpen && message == WM_KEYDOWN) {
		if (wParam == VK_RETURN) {
			self->SubmitMarketReview();
			return 0;
		}
		if (wParam == VK_ESCAPE) {
			self->CloseMarketReviewDialog();
			return 0;
		}
	}
	if (self && self->marketUploadOpen && message == WM_KEYDOWN) {
		if (wParam == VK_RETURN) {
			self->SubmitMarketUpload();
			return 0;
		}
		if (wParam == VK_ESCAPE) {
			self->CloseMarketUploadDialog();
			return 0;
		}
		if (wParam == VK_TAB) {
			HWND order[5] = { self->upNameEdit, self->upVersionEdit, self->upSummaryEdit,
				self->upDescEdit, self->upExeEdit };
			int current = 0;
			for (int i = 0; i < 5; ++i) if (order[i] == hwnd) current = i;
			const int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 4 : 1;
			for (int n = 1; n <= 5; ++n) {
				HWND candidate = order[(current + step * n) % 5];
				if (candidate && IsWindowVisible(candidate)) {
					SetFocus(candidate);
					break;
				}
			}
			return 0;
		}
	}
	if (self && self->marketEditProc) {
		return CallWindowProcW(self->marketEditProc, hwnd, message, wParam, lParam);
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

void MainWindow::OpenMarketUploadDialog()
{
	if (!MarketAccessGranted()) return;
	if (marketHasMy && marketMyStatus == L"pending") {
		ShowFastTip(L"你的应用正在审核中，通过后才能更新或再次上传");
		return;
	}
	const bool isUpdate = marketHasMy && marketMyStatus == L"approved";
	if (isUpdate && marketMyUpdateStatus == L"pending") {
		ShowFastTip(L"你提交的更新正在审核中，请耐心等待");
		return;
	}
	EnsureMarketEdits();
	marketUploadOpen = true;
	marketUploadInFlight = false;
	marketUploadIsUpdate = isUpdate;
	marketUploadStatus.clear();
	marketUploadStatusError = false;
	marketUploadZipPath.clear();
	marketDialogAppear = 0.0f;
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	if (isUpdate) {
		if (upNameEdit) SetWindowTextW(upNameEdit, marketMyName.c_str());
		const std::wstring version = marketMyVersion.empty() ? std::wstring(L"1.0") : marketMyVersion;
		if (upVersionEdit) SetWindowTextW(upVersionEdit, version.c_str());
		if (upSummaryEdit) SetWindowTextW(upSummaryEdit, marketMySummary.c_str());
		if (upDescEdit) SetWindowTextW(upDescEdit, marketMyDesc.c_str());
		if (upExeEdit) SetWindowTextW(upExeEdit, marketMyExe.c_str());
	}
	else if (marketHasMy && marketMyStatus == L"rejected") {
		if (upNameEdit) SetWindowTextW(upNameEdit, marketMyName.c_str());
		const std::wstring version = marketMyVersion.empty() ? std::wstring(L"1.0") : marketMyVersion;
		if (upVersionEdit) SetWindowTextW(upVersionEdit, version.c_str());
		if (upSummaryEdit) SetWindowTextW(upSummaryEdit, marketMySummary.c_str());
		if (upDescEdit) SetWindowTextW(upDescEdit, marketMyDesc.c_str());
		if (upExeEdit) SetWindowTextW(upExeEdit, marketMyExe.c_str());
	}
	else {
		if (upNameEdit) SetWindowTextW(upNameEdit, L"");
		if (upVersionEdit) SetWindowTextW(upVersionEdit, L"1.0");
		if (upSummaryEdit) SetWindowTextW(upSummaryEdit, L"");
		if (upDescEdit) SetWindowTextW(upDescEdit, L"");
		if (upExeEdit) SetWindowTextW(upExeEdit, L"");
	}
	ApplyDialogOcclusion();
	PositionMarketEdits();
	if (upNameEdit) SetFocus(upNameEdit);
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::CloseMarketUploadDialog()
{
	if (marketUploadInFlight) return;
	const bool wasOpen = marketUploadOpen;
	marketUploadOpen = false;
	marketUploadIsUpdate = false;
	marketUpPickRect = {};
	marketUpSubmitRect = {};
	marketUpCancelRect = {};
	upNameRect = {};
	upVersionRect = {};
	upSummaryRect = {};
	upDescRect = {};
	upExeRect = {};
	HWND focus = GetFocus();
	if (focus == upNameEdit || focus == upVersionEdit || focus == upSummaryEdit ||
		focus == upDescEdit || focus == upExeEdit) {
		SetFocus(_hWnd);
	}
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	PositionMarketEdits();
	if (wasOpen) ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::PickMarketUploadFile()
{
	if (marketUploadInFlight) return;
	wchar_t file[MAX_PATH * 2] = {};
	OPENFILENAMEW ofn{};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = _hWnd;
	ofn.lpstrFilter = L"ZIP 压缩包 (*.zip)\0*.zip\0所有文件 (*.*)\0*.*\0";
	ofn.nFilterIndex = 1;
	ofn.lpstrFile = file;
	ofn.nMaxFile = _countof(file);
	ofn.lpstrTitle = L"选择要上传的 ZIP 安装包";
	ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
	if (!GetOpenFileNameW(&ofn)) return;
	const std::wstring path = file;
	std::wstring lower = path;
	for (wchar_t& ch : lower) ch = static_cast<wchar_t>(towlower(ch));
	if (lower.size() < 4 || lower.compare(lower.size() - 4, 4, L".zip") != 0) {
		marketUploadZipPath.clear();
		marketUploadStatus = L"只能上传 .zip 压缩包";
		marketUploadStatusError = true;
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	WIN32_FILE_ATTRIBUTE_DATA attr{};
	if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr)) {
		marketUploadZipPath.clear();
		marketUploadStatus = L"读取文件信息失败";
		marketUploadStatusError = true;
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	const unsigned long long size = (static_cast<unsigned long long>(attr.nFileSizeHigh) << 32) |
		static_cast<unsigned long long>(attr.nFileSizeLow);
	if (size == 0) {
		marketUploadZipPath.clear();
		marketUploadStatus = L"压缩包是空的";
		marketUploadStatusError = true;
	}
	else if (size > kMarketUploadMaxZip) {
		marketUploadZipPath.clear();
		marketUploadStatus = L"压缩包太大了（最大 5 MB）";
		marketUploadStatusError = true;
	}
	else {
		marketUploadZipPath = path;
		marketUploadStatus.clear();
		marketUploadStatusError = false;
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::SubmitMarketUpload()
{
	if (!marketUploadOpen || marketUploadInFlight) return;
	auto fail = [this](const wchar_t* message) {
		marketUploadStatus = message;
		marketUploadStatusError = true;
		InvalidateRect(_hWnd, nullptr, FALSE);
	};
	const bool isUpdate = marketUploadIsUpdate;
	const std::wstring name = TrimText(ReadControlText(upNameEdit));
	if (name.empty() || name.size() > 32) { fail(L"应用名称不能为空，且最多 32 字"); return; }
	std::wstring version = TrimText(ReadControlText(upVersionEdit));
	if (version.empty()) version = L"1.0";
	if (version.size() > 16) { fail(L"版本号最多 16 个字符"); return; }
	const std::wstring summary = TrimText(ReadControlText(upSummaryEdit));
	if (summary.empty() || summary.size() > 80) { fail(L"一句话简介不能为空，且最多 80 字"); return; }
	const std::wstring desc = TrimText(ReadControlText(upDescEdit));
	if (desc.size() > 500) { fail(L"详细说明最多 500 字"); return; }
	const std::wstring exe = TrimText(ReadControlText(upExeEdit));
	if (!exe.empty()) {
		bool valid = exe.size() <= 80 && exe[0] != L'/';
		if (exe.find(L"..") != std::wstring::npos || exe.find(L':') != std::wstring::npos ||
			exe.find(L'\\') != std::wstring::npos) valid = false;
		for (wchar_t ch : exe) {
			const bool ok = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
				(ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'-' || ch == L'.' || ch == L'/';
			if (!ok) { valid = false; break; }
		}
		if (!valid) { fail(L"启动程序请填 zip 内的相对路径，例如 tool.exe"); return; }
	}
	if (marketUploadZipPath.empty() && !isUpdate) {
		fail(L"先点「选择 ZIP 文件」选一个安装包");
		return;
	}
	std::string data;
	std::string sha;
	std::string request = std::string("{\"op\":\"") + (isUpdate ? "update" : "upload") +
		"\",\"token\":" + ChatQuote(chatToken) +
		",\"name\":" + ChatQuote(name) + ",\"version\":" + ChatQuote(version) +
		",\"summary\":" + ChatQuote(summary) + ",\"desc\":" + ChatQuote(desc) +
		",\"exe\":" + ChatQuote(exe);
	unsigned long long uploadSize = 0;
	if (!marketUploadZipPath.empty()) {
		wchar_t hash[80] = {};
		if (!JUpdater_FileSha256(marketUploadZipPath.c_str(), hash, _countof(hash))) {
			fail(L"无法计算安装包的 SHA-256");
			return;
		}
		std::string bytes;
		std::wstring readError;
		if (!ReadFileBytesLimited(marketUploadZipPath, kMarketUploadMaxZip, bytes, readError)) {
			marketUploadStatus = readError.empty() ? std::wstring(L"读取安装包失败") : readError;
			marketUploadStatusError = true;
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		uploadSize = static_cast<unsigned long long>(bytes.size());
		data = ChatBase64(bytes);
		sha = ChatUtf8(std::wstring(hash));
		request += ",\"sha256\":\"" + sha + "\",\"data\":\"" + data + "\"";
	}
	request += "}";
	marketUploadInFlight = true;
	marketUploadStatus = isUpdate ? L"正在提交更新，请稍候…" : L"正在上传并校验，请稍候…";
	marketUploadStatusError = false;
	if (!StartMarketApi(isUpdate ? 3 : 1, std::move(request))) {
		marketUploadInFlight = false;
		fail(L"无法创建网络线程");
		return;
	}
	if (currentLogger) {
		currentLogger->LogInfo(isUpdate ? L"应用市场：开始提交更新 %s（%llu 字节）"
			: L"应用市场：开始上传 %s（%llu 字节）",
			name.c_str(), uploadSize);
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FinishMarketUpload(bool ok, const std::string& body, const std::wstring& error)
{
	marketUploadInFlight = false;
	const bool wasUpdate = marketUploadIsUpdate;
	JsonValue root;
	const bool parsed = ok && ParseJsonUtf8(body, root);
	const bool success = parsed && root.Bool(L"ok", false);
	const std::wstring apiError = parsed ? root.Str(L"error") : std::wstring();
	if (success) {
		const JsonValue* my = root.Find(L"my");
		if (my && my->type == JsonValue::Type::Object) {
			SetMarketMy(true, my->Str(L"id"), my->Str(L"name"), my->Str(L"version"),
				my->Str(L"status"), my->Str(L"note"),
				my->Str(L"summary"), my->Str(L"desc"), my->Str(L"exe"),
				my->Str(L"updateStatus"), my->Str(L"updateVersion"), my->Str(L"updateNote"));
		}
		marketUploadStatus.clear();
		marketUploadStatusError = false;
		CloseMarketUploadDialog();
		ShowFastTip(wasUpdate ? L"更新已提交，等待审核（审核期间旧版本继续可用）" : L"已提交，等待审核");
		if (currentLogger) {
			currentLogger->LogInfo(wasUpdate ? L"应用市场：更新已提交，等待审核（%s）"
				: L"应用市场：上传已提交，等待审核（%s）", marketMyName.c_str());
		}
		StartMarketFetch(true);
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	const std::wstring message = !apiError.empty() ? apiError
		: (ok ? std::wstring(L"服务器返回了无法解析的内容")
			: (L"连不上服务器：" + (error.empty() ? std::wstring(L"网络错误") : error)));
	if (ChatIsExpiredMessage(message)) {
		CloseMarketUploadDialog();
		LogoutChat();
		marketAuthStatus = message;
		marketAuthStatusError = true;
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	marketUploadStatus = message;
	marketUploadStatusError = true;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::OpenMarketReviewDialog(int appIndex)
{
	if (!MarketAccessGranted()) return;
	if (appIndex < 0 || appIndex >= static_cast<int>(marketApps.size())) return;
	if (marketReviewOpen || marketUploadOpen || marketAuthOpen) return;
	const MarketApp& app = marketApps[static_cast<size_t>(appIndex)];
	EnsureMarketEdits();
	marketReviewOpen = true;
	marketReviewInFlight = false;
	marketReviewAppId = app.id;
	marketReviewAppName = app.name;
	marketReviewRating = app.myRating > 0 ? app.myRating : 5;
	marketReviewStatus.clear();
	marketReviewStatusError = false;
	marketReviewTextRect = {};
	marketReviewSubmitRect = {};
	marketReviewCancelRect = {};
	for (RECT& rect : marketReviewStarRects) rect = {};
	marketDialogAppear = 0.0f;
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	if (marketReviewEdit) {
		SetWindowTextW(marketReviewEdit, app.myReview.c_str());
		SendMessageW(marketReviewEdit, EM_SETSEL, 0, -1);
	}
	ApplyDialogOcclusion();
	PositionMarketEdits();
	if (marketReviewEdit) SetFocus(marketReviewEdit);
	EnsureAnimationTimer();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::CloseMarketReviewDialog()
{
	if (marketReviewInFlight) return;
	const bool wasOpen = marketReviewOpen;
	marketReviewOpen = false;
	marketReviewTextRect = {};
	marketReviewSubmitRect = {};
	marketReviewCancelRect = {};
	for (RECT& rect : marketReviewStarRects) rect = {};
	if (marketReviewEdit && GetFocus() == marketReviewEdit) SetFocus(_hWnd);
	focusTarget = -1;
	hoverTarget = -1;
	pressTarget = -1;
	PositionMarketEdits();
	if (wasOpen) ApplyDialogOcclusion();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::SubmitMarketReview()
{
	if (!marketReviewOpen || marketReviewInFlight) return;
	auto fail = [this](const wchar_t* message) {
		marketReviewStatus = message;
		marketReviewStatusError = true;
		InvalidateRect(_hWnd, nullptr, FALSE);
	};
	if (marketReviewRating < 1 || marketReviewRating > 5) {
		fail(L"请先点选 1-5 星评分");
		return;
	}
	const std::wstring text = TrimText(ReadControlText(marketReviewEdit));
	if (text.size() > 200) {
		fail(L"评价最多 200 字");
		return;
	}
	std::string request = "{\"op\":\"review\",\"token\":" + ChatQuote(chatToken) +
		",\"appId\":" + ChatQuote(marketReviewAppId) +
		",\"rating\":" + std::to_string(marketReviewRating) +
		",\"text\":" + ChatQuote(text) + "}";
	marketReviewInFlight = true;
	marketReviewStatus = L"正在提交评价…";
	marketReviewStatusError = false;
	if (!StartMarketApi(2, std::move(request))) {
		marketReviewInFlight = false;
		fail(L"无法创建网络线程");
		return;
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FinishMarketReview(bool ok, const std::string& body, const std::wstring& error)
{
	marketReviewInFlight = false;
	JsonValue root;
	const bool parsed = ok && ParseJsonUtf8(body, root);
	const bool success = parsed && root.Bool(L"ok", false);
	const std::wstring apiError = parsed ? root.Str(L"error") : std::wstring();
	if (success) {
		CloseMarketReviewDialog();
		ShowFastTip(L"评价已提交");
		if (currentLogger) {
			currentLogger->LogInfo(L"应用市场：已提交对 %s 的评价（%d 星）",
				marketReviewAppName.c_str(), marketReviewRating);
		}
		StartMarketFetch(true);
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	const std::wstring message = !apiError.empty() ? apiError
		: (ok ? std::wstring(L"服务器返回了无法解析的内容")
			: (L"连不上服务器：" + (error.empty() ? std::wstring(L"网络错误") : error)));
	if (ChatIsExpiredMessage(message)) {
		CloseMarketReviewDialog();
		LogoutChat();
		marketAuthStatus = message;
		marketAuthStatusError = true;
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	marketReviewStatus = message;
	marketReviewStatusError = true;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

bool MainWindow::StartMarketApi(int op, std::string&& request)
{
	auto* context = new (std::nothrow) MarketApiContext;
	if (!context) return false;
	context->window = _hWnd;
	context->op = op;
	context->request = std::move(request);
	HANDLE thread = CreateThread(nullptr, 0, MarketApiThread, context, 0, nullptr);
	if (!thread) {
		delete context;
		return false;
	}
	CloseHandle(thread);
	return true;
}

void MainWindow::RefreshMarketInstalledState()
{
	for (MarketApp& app : marketApps) {
		if (app.downloading) continue;
		const std::wstring appDir = MarketAppDir(app.id) + L"\\app";
		if (GetFileAttributesW(appDir.c_str()) == INVALID_FILE_ATTRIBUTES) {
			app.installed = false;
			continue;
		}
		if (app.exe.empty()) {
			app.installed = true;
			continue;
		}
		std::wstring relative = app.exe;
		for (wchar_t& ch : relative) if (ch == L'/') ch = L'\\';
		app.installed = GetFileAttributesW((appDir + L"\\" + relative).c_str()) != INVALID_FILE_ATTRIBUTES;
	}
}

void MainWindow::StartMarketFetch(bool userInitiated)
{
	if (marketLoading) return;
	if (!MarketAccessGranted()) return;
	if (!userInitiated && !marketApps.empty()) return;
	marketLoading = true;
	marketLoadFailed = false;
	marketStatus.clear();
	marketStatusError = false;
	std::string request = "{\"op\":\"list\",\"token\":" + ChatQuote(chatToken) + "}";
	if (!StartMarketApi(0, std::move(request))) {
		marketLoading = false;
		marketLoadFailed = true;
		marketStatus = L"无法创建网络线程";
		marketStatusError = true;
	}
	else if (currentLogger) {
		currentLogger->LogInfo(L"应用市场：开始获取清单（%s）", userInitiated ? L"手动" : L"进入页面");
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FinishMarketFetch(bool ok, const std::string& body, const std::wstring& error)
{
	marketLoading = false;
	if (!chatLoggedIn) return;
	JsonValue root;
	const bool parsed = ok && ParseJsonUtf8(body, root);
	if (!parsed || !root.Bool(L"ok", false)) {
		const std::wstring apiError = parsed ? root.Str(L"error") : std::wstring();
		if (parsed && ChatIsExpiredMessage(apiError)) {
			LogoutChat();
			marketAuthStatus = apiError;
			marketAuthStatusError = true;
			if (currentLogger) currentLogger->LogWarn(L"应用市场：登录已失效 —— %s", apiError.c_str());
			InvalidateRect(_hWnd, nullptr, FALSE);
			return;
		}
		marketLoadFailed = true;
		if (!apiError.empty()) marketStatus = apiError;
		else if (!ok) marketStatus = L"连不上服务器：" + (error.empty() ? std::wstring(L"网络错误") : error);
		else marketStatus = L"服务器返回了无法解析的内容";
		marketStatusError = true;
		if (currentLogger) currentLogger->LogWarn(L"应用市场：获取清单失败 —— %s", marketStatus.c_str());
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	marketLoadFailed = false;
	marketStatus.clear();
	marketStatusError = false;
	marketNotice = root.Str(L"notice");
	const JsonValue* my = root.Find(L"my");
	if (my && my->type == JsonValue::Type::Object) {
		SetMarketMy(true, my->Str(L"id"), my->Str(L"name"), my->Str(L"version"),
			my->Str(L"status"), my->Str(L"note"),
			my->Str(L"summary"), my->Str(L"desc"), my->Str(L"exe"),
			my->Str(L"updateStatus"), my->Str(L"updateVersion"), my->Str(L"updateNote"));
	}
	else {
		SetMarketMy(false, L"", L"", L"", L"", L"", L"", L"", L"", L"", L"", L"");
	}
	std::vector<MarketApp> fresh;
	const JsonValue* apps = root.Find(L"apps");
	if (apps && apps->type == JsonValue::Type::Array) {
		for (const JsonValue& item : apps->array) {
			MarketApp app;
			app.id = item.Str(L"id");
			if (app.id.empty()) continue;
			app.name = item.Str(L"name");
			app.version = item.Str(L"version");
			app.author = item.Str(L"author");
			app.summary = item.Str(L"summary");
			app.desc = item.Str(L"desc");
			app.url = item.Str(L"url");
			app.sha256 = item.Str(L"sha256");
			app.exe = item.Str(L"exe");
			app.updated = item.Str(L"updated");
			app.size = static_cast<unsigned long long>(item.Int(L"size", 0));
			const JsonValue* rating = item.Find(L"rating");
			app.rating = rating && rating->type == JsonValue::Type::Number ? rating->number : 0.0;
			app.ratingCount = static_cast<int>(item.Int(L"ratingCount", 0));
			app.myRating = static_cast<int>(item.Int(L"myRating", 0));
			app.myReview = item.Str(L"myReview");
			const JsonValue* reviews = item.Find(L"reviews");
			if (reviews && reviews->type == JsonValue::Type::Array) {
				for (const JsonValue& rv : reviews->array) {
					if (rv.type != JsonValue::Type::Object) continue;
					MarketReview review;
					review.name = rv.Str(L"name");
					review.rating = static_cast<int>(rv.Int(L"rating", 0));
					review.text = rv.Str(L"text");
					const long long stamp = rv.Int(L"t", 0);
					if (stamp > 0) {
						time_t value = static_cast<time_t>(stamp);
						struct tm local{};
						if (localtime_s(&local, &value) == 0) {
							wchar_t buffer[32] = {};
							swprintf_s(buffer, L"%04d-%02d-%02d",
								local.tm_year + 1900, local.tm_mon + 1, local.tm_mday);
							review.when = buffer;
						}
					}
					app.reviews.push_back(std::move(review));
				}
			}
			if (app.name.empty()) app.name = app.id;
			for (const MarketApp& old : marketApps) {
				if (old.id == app.id && old.downloading) {
					app.downloading = true;
					app.percent = old.percent;
					app.status = old.status;
				}
			}
			fresh.push_back(std::move(app));
		}
	}
	marketApps = std::move(fresh);
	RefreshMarketInstalledState();
	if (marketTop < 0) marketTop = 0;
	if (marketTop > static_cast<int>(marketApps.size()) - 1) {
		marketTop = (std::max)(0, static_cast<int>(marketApps.size()) - 1);
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

int MainWindow::HitMarketPageAt(POINT point) const
{
	if (page != Page::Market) return -1;
	if (MarketDialogVisible()) return -1;
	if (!chatLoggedIn) {
		if (Hit(chatLoginRect, point)) return kChatLogin;
		if (Hit(chatRegisterRect, point)) return kChatRegister;
		return -1;
	}
	if (!MarketAccessGranted()) {
		if (Hit(marketAuthAllowRect, point)) return kMarketAuthAllow;
		return -1;
	}
	if (Hit(marketRefreshRect, point)) return kMarketRefresh;
	if (Hit(marketUploadButtonRect, point)) return kMarketUpload;
	for (int slot = 0; slot < kMarketMaxCards; ++slot) {
		if (marketPrimaryApp[slot] >= 0 && Hit(marketPrimaryRects[slot], point)) {
			return kMarketPrimaryFirst + slot;
		}
	}
	for (int slot = 0; slot < kMarketMaxCards; ++slot) {
		if (marketDeleteApp[slot] >= 0 && Hit(marketDeleteRects[slot], point)) {
			return kMarketDeleteFirst + slot;
		}
	}
	for (int slot = 0; slot < kMarketMaxCards; ++slot) {
		if (marketReviewApp[slot] >= 0 && Hit(marketReviewRects[slot], point)) {
			return kMarketReviewFirst + slot;
		}
	}
	return -1;
}

int MainWindow::HitMarketDialogAt(POINT point) const
{
	if (page != Page::Market) return -1;
	if (marketAuthOpen) {
		if (Hit(marketAuthAllowRect, point)) return kMarketAuthAllow;
		if (Hit(marketAuthDenyRect, point)) return kMarketAuthDeny;
		return -1;
	}
	if (marketReviewOpen) {
		if (marketReviewInFlight) return -1;
		for (int i = 0; i < 5; ++i) {
			if (!IsRectEmpty(&marketReviewStarRects[i]) && Hit(marketReviewStarRects[i], point)) {
				return kMarketStarFirst + i;
			}
		}
		if (Hit(marketReviewSubmitRect, point)) return kMarketReviewSubmit;
		if (Hit(marketReviewCancelRect, point)) return kMarketReviewCancel;
		return -1;
	}
	if (marketUploadOpen) {
		if (Hit(marketUpPickRect, point)) return kMarketUpPick;
		if (Hit(marketUpSubmitRect, point)) return kMarketUpSubmit;
		if (Hit(marketUpCancelRect, point)) return kMarketUpCancel;
		return -1;
	}
	return -1;
}

void MainWindow::HandleMarketDialogClick(POINT point)
{
	if (marketAuthOpen) {
		if (Hit(marketAuthAllowRect, point)) { AllowMarketAuth(); return; }
		if (Hit(marketAuthDenyRect, point)) { DenyMarketAuth(); return; }
		return;
	}
	if (marketReviewOpen) {
		if (marketReviewInFlight) return;
		for (int i = 0; i < 5; ++i) {
			if (!IsRectEmpty(&marketReviewStarRects[i]) && Hit(marketReviewStarRects[i], point)) {
				if (marketReviewRating != i + 1) {
					marketReviewRating = i + 1;
					InvalidateRect(_hWnd, nullptr, FALSE);
				}
				return;
			}
		}
		if (Hit(marketReviewSubmitRect, point)) { SubmitMarketReview(); return; }
		if (Hit(marketReviewCancelRect, point)) { CloseMarketReviewDialog(); return; }
		return;
	}
	if (marketUploadOpen) {
		if (marketUploadInFlight) return;
		if (Hit(marketUpPickRect, point)) { PickMarketUploadFile(); return; }
		if (Hit(marketUpSubmitRect, point)) { SubmitMarketUpload(); return; }
		if (Hit(marketUpCancelRect, point)) { CloseMarketUploadDialog(); return; }
	}
}

void MainWindow::ScrollMarket(int notches)
{
	if (notches == 0) return;
	const int visible = (std::max)(1, marketVisibleCards);
	const int maxTop = (std::max)(0, static_cast<int>(marketApps.size()) - visible);
	const int next = (std::max)(0, (std::min)(maxTop, marketTop - notches));
	if (next == marketTop) return;
	marketTop = next;
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::StartMarketDownload(int appIndex)
{
	if (marketBusyDownload) return;
	if (appIndex < 0 || appIndex >= static_cast<int>(marketApps.size())) return;
	MarketApp& app = marketApps[static_cast<size_t>(appIndex)];
	if (app.downloading || app.installed) return;
	if (app.url.empty() || app.sha256.size() != 64) {
		marketStatus = L"这个应用的清单信息不完整，无法下载";
		marketStatusError = true;
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	auto* context = new (std::nothrow) MarketDownloadContext;
	if (!context) {
		marketStatus = L"内存不足，无法开始下载";
		marketStatusError = true;
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	context->window = _hWnd;
	context->id = app.id;
	context->name = app.name;
	context->url = app.url;
	context->sha256 = app.sha256;
	context->exe = app.exe;
	app.downloading = true;
	app.percent = -1;
	app.status = L"准备下载…";
	marketBusyDownload = true;
	marketStatus.clear();
	marketStatusError = false;
	HANDLE thread = CreateThread(nullptr, 0, MarketDownloadThread, context, 0, nullptr);
	if (!thread) {
		delete context;
		app.downloading = false;
		app.percent = -1;
		app.status.clear();
		marketBusyDownload = false;
		marketStatus = L"无法创建下载线程";
		marketStatusError = true;
	}
	else {
		CloseHandle(thread);
		if (currentLogger) currentLogger->LogInfo(L"应用市场：开始下载 %s", app.name.c_str());
	}
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::FinishMarketDownload(const std::wstring& id, bool ok, const std::wstring& error)
{
	marketBusyDownload = false;
	for (MarketApp& app : marketApps) {
		if (app.id != id) continue;
		app.downloading = false;
		app.percent = -1;
		if (ok) {
			app.installed = true;
			app.status.clear();
			marketStatus = L"「" + app.name + L"」已下载完成，可以运行了";
			marketStatusError = false;
			ShowFastTip((L"已下载：" + app.name).c_str());
			if (currentLogger) currentLogger->LogInfo(L"应用市场：%s 下载校验并解压完成", app.name.c_str());
		}
		else {
			app.status = error.empty() ? L"下载失败" : error;
			marketStatus = L"「" + app.name + L"」下载失败：" + (error.empty() ? L"未知错误" : error);
			marketStatusError = true;
			ShowFastTip(marketStatus.c_str());
			if (currentLogger) currentLogger->LogWarn(L"应用市场：%s 下载失败 —— %s",
				app.name.c_str(), app.status.c_str());
		}
		break;
	}
	RefreshMarketInstalledState();
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::RunMarketApp(int appIndex)
{
	if (appIndex < 0 || appIndex >= static_cast<int>(marketApps.size())) return;
	const MarketApp& app = marketApps[static_cast<size_t>(appIndex)];
	const std::wstring appDir = MarketAppDir(app.id) + L"\\app";
	if (GetFileAttributesW(appDir.c_str()) == INVALID_FILE_ATTRIBUTES) {
		ShowFastTip(L"应用目录不存在，请重新下载");
		RefreshMarketInstalledState();
		InvalidateRect(_hWnd, nullptr, FALSE);
		return;
	}
	if (app.exe.empty()) {
		ShellExecuteW(_hWnd, L"open", appDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
		return;
	}
	std::wstring relative = app.exe;
	for (wchar_t& ch : relative) if (ch == L'/') ch = L'\\';
	if (relative.find(L"..") != std::wstring::npos || relative.find(L':') != std::wstring::npos) {
		ShowFastTip(L"清单里的启动文件路径不合法");
		return;
	}
	const std::wstring exePath = appDir + L"\\" + relative;
	if (GetFileAttributesW(exePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
		ShowFastTip((L"没找到启动文件：" + relative).c_str());
		return;
	}
	HINSTANCE result = ShellExecuteW(_hWnd, L"open", exePath.c_str(), nullptr, appDir.c_str(), SW_SHOWNORMAL);
	if (reinterpret_cast<INT_PTR>(result) <= 32) {
		ShowFastTip(L"启动失败：可能被杀毒软件拦截了");
	}
	if (currentLogger) currentLogger->LogInfo(L"应用市场：运行 %s（%s）", app.name.c_str(), exePath.c_str());
}

void MainWindow::DeleteMarketApp(int appIndex)
{
	if (appIndex < 0 || appIndex >= static_cast<int>(marketApps.size())) return;
	MarketApp& app = marketApps[static_cast<size_t>(appIndex)];
	if (app.downloading) return;
	RemoveDirectoryTree(MarketAppDir(app.id));
	app.status.clear();
	RefreshMarketInstalledState();
	ShowFastTip(app.installed ? (L"删除不完整：" + app.name).c_str() : (L"已删除：" + app.name).c_str());
	InvalidateRect(_hWnd, nullptr, FALSE);
}

void MainWindow::PaintMarket(Graphics& g, int width, int height, int offsetY)
{
	const float x = 248.0f;
	const float y = 94.0f + offsetY;
	const float w = static_cast<float>(width - 276);
	const bool d = darkMode;
	const Color titleColor = C(d, 30, 36, 33, 225, 233, 229);
	const Color bodyColor = C(d, 81, 91, 86, 171, 183, 177);
	const Color mutedColor = C(d, 116, 125, 120, 146, 158, 152);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);
	const Color surface = C(d, 255, 255, 255, 33, 40, 37);
	const Color fieldFill = C(d, 243, 247, 245, 38, 45, 42);
	const Color fieldLine = C(d, 210, 220, 214, 52, 62, 57);

	marketVisibleCards = 0;
	marketRefreshRect = {};
	marketUploadButtonRect = {};
	marketAuthAllowRect = {};
	for (RECT& rect : marketPrimaryRects) rect = {};
	for (RECT& rect : marketDeleteRects) rect = {};
	for (RECT& rect : marketReviewRects) rect = {};
	for (int& slot : marketPrimaryApp) slot = -1;
	for (int& slot : marketDeleteApp) slot = -1;
	for (int& slot : marketReviewApp) slot = -1;

	if (!chatLoggedIn) {
		// 市场登录卡片：与聊天室共用昵称/密码 EDIT，登录成功后弹授权窗口。
		const float cardW = 460.0f;
		const float cardH = 372.0f;
		const float cx = x + (w - cardW) * 0.5f;
		const float availH = static_cast<float>(height) - y;
		const float cy = y + (std::max)(8.0f, (availH - cardH) * 0.5f - 8.0f);
		SoftShadow(g, RectF(cx, cy, cardW, cardH), 14, d);
		FillRound(g, RectF(cx, cy, cardW, cardH), 14, surface);
		DrawIcon(g, 18, cx + 30, cy + 26, primary, 26);
		Text(g, L"应用市场", cx + 68, cy + 22, 240, 30, 20, FontStyleBold, titleColor);
		TextSingleLine(g, L"登录 Dzjs 账号（与聊天室通用）后授权，即可浏览、下载和上传应用。",
			cx + 30, cy + 58, cardW - 60, 18, 10, FontStyleRegular, mutedColor);

		Text(g, L"昵称", cx + 30, cy + 92, 120, 16, 10, FontStyleBold, bodyColor);
		chatNameRect = ToRect(RectF(cx + 30, cy + 112, cardW - 60, 42));
		FillRound(g, RectF(cx + 30, cy + 112, cardW - 60, 42), 12, fieldFill);
		StrokeRound(g, RectF(cx + 30, cy + 112, cardW - 60, 42), 12,
			GetFocus() == chatNameEdit ? primary : fieldLine, GetFocus() == chatNameEdit ? 1.6f : 1.0f);

		Text(g, L"密码", cx + 30, cy + 168, 120, 16, 10, FontStyleBold, bodyColor);
		chatPassRect = ToRect(RectF(cx + 30, cy + 188, cardW - 60, 42));
		FillRound(g, RectF(cx + 30, cy + 188, cardW - 60, 42), 12, fieldFill);
		StrokeRound(g, RectF(cx + 30, cy + 188, cardW - 60, 42), 12,
			GetFocus() == chatPassEdit ? primary : fieldLine, GetFocus() == chatPassEdit ? 1.6f : 1.0f);

		TextSingleLine(g, L"昵称 2-16 位；密码至少 6 位。同一网络每天最多注册 2 个账号。",
			cx + 30, cy + 240, cardW - 60, 18, 10, FontStyleRegular, mutedColor);

		const bool loginPending = chatAuthPending && chatAuthSurface == 1 && chatAuthKind == kChatOpLogin;
		const bool registerPending = chatAuthPending && chatAuthSurface == 1 && chatAuthKind == kChatOpRegister;
		chatLoginRect = ToRect(RectF(cx + 30, cy + 272, 150, 40));
		chatRegisterRect = ToRect(RectF(cx + 192, cy + 272, 112, 40));
		PaintButton(g, RectF(cx + 30, cy + 272, 150, 40),
			loginPending ? L"登录中…" : L"登录", kChatLogin, ButtonStyle::Primary, 20, -1, !chatAuthPending);
		PaintButton(g, RectF(cx + 192, cy + 272, 112, 40),
			registerPending ? L"注册中…" : L"注册", kChatRegister, ButtonStyle::Tonal, 20, -1, !chatAuthPending);

		if (!marketAuthStatus.empty()) {
			Text(g, marketAuthStatus.c_str(), cx + 30, cy + 322, cardW - 60, 40, 10,
				marketAuthStatusError ? FontStyleBold : FontStyleRegular,
				marketAuthStatusError ? errorColor : primary);
		}
		PositionChatEdits();
		return;
	}

	if (!MarketAccessGranted()) {
		// 授权被拒绝或尚未授权：阻断页，点按钮重新弹授权窗口。
		if (!marketAuthOpen) {
			const float cardW = 460.0f;
			const float cardH = 236.0f;
			const float cx = x + (w - cardW) * 0.5f;
			const float availH = static_cast<float>(height) - y;
			const float cy = y + (std::max)(8.0f, (availH - cardH) * 0.5f - 8.0f);
			SoftShadow(g, RectF(cx, cy, cardW, cardH), 14, d);
			FillRound(g, RectF(cx, cy, cardW, cardH), 14, surface);
			DrawIcon(g, 18, cx + 30, cy + 26, primary, 26);
			Text(g, L"授权使用应用市场", cx + 68, cy + 22, cardW - 100, 30, 18, FontStyleBold, titleColor);
			Text(g, L"应用市场需要你的授权，才能使用 Dzjs 账号访问服务器上的应用列表、下载和上传应用。",
				cx + 30, cy + 68, cardW - 60, 44, 11, FontStyleRegular, bodyColor);
			TextSingleLine(g, L"授权只在本次登录期间有效，退出登录后需要重新授权。",
				cx + 30, cy + 118, cardW - 60, 18, 10, FontStyleRegular, mutedColor);
			marketAuthAllowRect = ToRect(RectF(cx + (cardW - 170.0f) * 0.5f, cy + 166, 170, 40));
			PaintButton(g, RectF(cx + (cardW - 170.0f) * 0.5f, cy + 166, 170, 40),
				L"授权并进入", kMarketAuthAllow, ButtonStyle::Primary, 20, -1);
		}
		PositionChatEdits();
		return;
	}

	const float headH = 76.0f;
	SoftShadow(g, RectF(x, y, w, headH), 12, d);
	FillRound(g, RectF(x, y, w, headH), 12, surface);
	DrawIcon(g, 18, x + 24, y + 22, primary, 28);
	Text(g, L"应用市场", x + 66, y + 12, 200, 26, 16, FontStyleBold, titleColor);
	const std::wstring headLine = !marketStatus.empty() ? marketStatus
		: (marketNotice.empty()
			? std::wstring(L"登录后可用 · 每个账号最多上传一个应用 · 上传后需审核通过才会出现在列表里")
			: marketNotice);
	TextSingleLine(g, headLine.c_str(), x + 66, y + 42, w - 66 - 248, 18, 10,
		(!marketStatus.empty() && marketStatusError) ? FontStyleBold : FontStyleRegular,
		(!marketStatus.empty() && marketStatusError) ? errorColor : mutedColor);
	marketRefreshRect = ToRect(RectF(x + w - 116, y + 20, 96, 36));
	PaintButton(g, RectF(x + w - 116, y + 20, 96, 36),
		marketLoading ? L"刷新中…" : L"刷新", kMarketRefresh, ButtonStyle::Tonal, 18, -1, !marketLoading);
	std::wstring uploadLabel = L"上传应用";
	bool uploadEnabled = true;
	if (marketHasMy) {
		if (marketMyStatus == L"pending") { uploadLabel = L"审核中…"; uploadEnabled = false; }
		else if (marketMyStatus == L"approved") {
			if (marketMyUpdateStatus == L"pending") { uploadLabel = L"更新审核中…"; uploadEnabled = false; }
			else if (marketMyUpdateStatus == L"rejected") { uploadLabel = L"重新提交更新"; uploadEnabled = true; }
			else { uploadLabel = L"更新应用"; uploadEnabled = true; }
		}
		else { uploadLabel = L"重新上传"; uploadEnabled = true; }
	}
	if (marketUploadInFlight) {
		uploadLabel = marketUploadIsUpdate ? L"更新中…" : L"上传中…";
		uploadEnabled = false;
	}
	marketUploadButtonRect = ToRect(RectF(x + w - 228, y + 20, 104, 36));
	PaintButton(g, RectF(x + w - 228, y + 20, 104, 36), uploadLabel.c_str(), kMarketUpload,
		ButtonStyle::Tonal, 18, -1, uploadEnabled);

	float listY = y + headH + 12.0f;
	if (marketHasMy) {
		const float bannerH = 44.0f;
		SoftShadow(g, RectF(x, listY, w, bannerH), 10, d);
		FillRound(g, RectF(x, listY, w, bannerH), 12, surface);
		int bannerIcon = 10;
		Color bannerColor = primary;
		std::wstring line = L"我的上传：「" + marketMyName + L"」";
		if (marketMyStatus == L"pending") {
			line += L" · 等待审核，通过后所有人可见";
		}
		else if (marketMyStatus == L"approved") {
			line += L" · 已通过审核并上架";
			if (marketMyUpdateStatus == L"pending") {
				line += L" · 更新 v" + marketMyUpdateVersion + L" 等待审核";
			}
			else if (marketMyUpdateStatus == L"rejected") {
				line += L" · 更新 v" + marketMyUpdateVersion + L" 未通过";
				if (!marketMyUpdateNote.empty()) line += L"：" + marketMyUpdateNote;
				line += L"，可点右上角「重新提交更新」";
				bannerIcon = 3;
				bannerColor = errorColor;
			}
			else {
				bannerIcon = 11;
			}
		}
		else {
			line += L" · 未通过";
			if (!marketMyNote.empty()) line += L"：" + marketMyNote;
			line += L"，可点右上角「重新上传」";
			bannerIcon = 3;
			bannerColor = errorColor;
		}
		DrawIcon(g, bannerIcon, x + 20, listY + 12, bannerColor, 20);
		TextSingleLine(g, line.c_str(), x + 52, listY + 12, w - 72, 20, 11, FontStyleBold, bannerColor);
		listY += bannerH + 10.0f;
	}

	const float listBottom = static_cast<float>(height) - 20.0f;
	const float cardH = 132.0f;
	const float gap = 10.0f;
	const float availH = (std::max)(cardH, listBottom - listY);
	marketListRect = ToRect(RectF(x, listY, w, availH));
	const int maxFit = (std::max)(1, static_cast<int>((availH + gap) / (cardH + gap)));
	const int visible = (std::min)(kMarketMaxCards, maxFit);
	const int total = static_cast<int>(marketApps.size());
	const int maxTop = (std::max)(0, total - visible);
	if (marketTop > maxTop) marketTop = maxTop;
	if (marketTop < 0) marketTop = 0;

	if (marketApps.empty()) {
		const std::wstring line = marketLoading ? std::wstring(L"正在获取应用清单…")
			: (marketLoadFailed
				? (marketStatus.empty() ? std::wstring(L"暂时取不到应用清单") : marketStatus)
				: std::wstring(L"服务器还没有上架应用"));
		Text(g, line.c_str(), x + 20, listY + 80, w - 40, 30, 12, FontStyleRegular,
			marketLoadFailed ? errorColor : mutedColor, StringAlignmentCenter);
		return;
	}

	float cy = listY;
	const Color starColor = C(d, 176, 122, 0, 255, 196, 61);
	for (int index = marketTop; index < total && marketVisibleCards < visible; ++index) {
		const MarketApp& app = marketApps[static_cast<size_t>(index)];
		const int slot = marketVisibleCards;
		++marketVisibleCards;
		SoftShadow(g, RectF(x, cy, w, cardH), 10, d);
		FillRound(g, RectF(x, cy, w, cardH), 12, surface);
		FillRound(g, RectF(x + 18, cy + 36, 60, 60), 14, C(d, 226, 241, 234, 43, 76, 69));
		DrawIcon(g, app.installed ? 11 : 10, x + 34, cy + 52,
			app.installed ? primary : C(d, 0, 107, 95, 130, 213, 199), 28);

		const bool installed = app.installed;
		const float primaryW = 104.0f;
		const float deleteW = 68.0f;
		const float reviewW = 60.0f;
		const float reserveRight = 18.0f + primaryW + 10.0f + reviewW + 12.0f +
			(installed ? (10.0f + deleteW) : 0.0f);
		const float tx = x + 96.0f;
		const float textW = (std::max)(160.0f, w - 96.0f - reserveRight);

		TextSingleLine(g, app.name.c_str(), tx, cy + 12, textW, 24, 15, FontStyleBold, titleColor);
		std::wstring meta;
		if (!app.version.empty()) meta += L"v" + app.version;
		if (!app.author.empty()) { if (!meta.empty()) meta += L" · "; meta += app.author; }
		if (app.size > 0) { if (!meta.empty()) meta += L" · "; meta += FormatSizeText(app.size); }
		if (!app.updated.empty()) { if (!meta.empty()) meta += L" · "; meta += app.updated; }
		TextSingleLine(g, meta.c_str(), tx, cy + 38, textW, 16, 10, FontStyleRegular, mutedColor);
		const std::wstring summary = app.summary.empty() ? app.desc : app.summary;
		TextSingleLine(g, summary.c_str(), tx, cy + 58, textW, 18, 11, FontStyleRegular, bodyColor);

		std::wstring ratingLine;
		if (app.ratingCount > 0) {
			wchar_t buffer[96] = {};
			swprintf_s(buffer, L"★ %.1f · %d 人评价", app.rating, app.ratingCount);
			ratingLine = buffer;
		}
		else {
			ratingLine = L"★ 暂无评分";
		}
		if (app.myRating > 0) {
			ratingLine += L" · 我评了 " + std::to_wstring(app.myRating) + L" 星";
		}
		TextSingleLine(g, ratingLine.c_str(), tx, cy + 80, textW, 18, 10,
			app.myRating > 0 ? FontStyleBold : FontStyleRegular,
			app.ratingCount > 0 ? starColor : mutedColor);
		if (!app.status.empty()) {
			TextSingleLine(g, app.status.c_str(), tx, cy + 102, textW, 18, 10,
				app.downloading ? FontStyleBold : FontStyleRegular,
				app.downloading ? primary : errorColor);
		}
		else if (!app.reviews.empty()) {
			const MarketReview& latest = app.reviews.front();
			std::wstring quote = latest.name + L"：" + latest.text;
			if (latest.text.empty()) quote = latest.name + L" 打了 " + std::to_wstring(latest.rating) + L" 星";
			TextSingleLine(g, quote.c_str(), tx, cy + 102, textW, 18, 10, FontStyleRegular, mutedColor);
		}

		const float btnY = cy + (cardH - 34.0f) * 0.5f;
		const float primaryX = x + w - 18.0f - primaryW;
		const float primaryRectX = primaryX;
		const float deleteX = installed ? (primaryRectX - 10.0f - deleteW) : 0.0f;
		const float reviewRight = installed ? (deleteX - 10.0f) : (primaryRectX - 10.0f);
		const float reviewX = reviewRight - reviewW;
		const RectF primaryRect(primaryRectX, btnY, primaryW, 34.0f);
		marketPrimaryRects[slot] = ToRect(primaryRect);
		marketPrimaryApp[slot] = index;
		const RectF reviewRect(reviewX, btnY, reviewW, 34.0f);
		marketReviewRects[slot] = ToRect(reviewRect);
		marketReviewApp[slot] = index;
		const bool otherBusy = marketBusyDownload && !app.downloading;
		if (installed) {
			PaintButton(g, primaryRect, app.exe.empty() ? L"打开目录" : L"运行",
				kMarketPrimaryFirst + slot, ButtonStyle::Primary, 17, -1, !otherBusy);
			const RectF deleteRect(deleteX, btnY, deleteW, 34.0f);
			marketDeleteRects[slot] = ToRect(deleteRect);
			marketDeleteApp[slot] = index;
			PaintButton(g, deleteRect, L"删除", kMarketDeleteFirst + slot,
				ButtonStyle::Ghost, 17, -1, !otherBusy);
		}
		else if (app.downloading) {
			PaintButton(g, primaryRect, L"下载中…", kMarketPrimaryFirst + slot,
				ButtonStyle::Tonal, 17, -1, false);
		}
		else {
			PaintButton(g, primaryRect, L"下载", kMarketPrimaryFirst + slot,
				ButtonStyle::Primary, 17, -1, !otherBusy);
		}
		PaintButton(g, reviewRect, app.myRating > 0 ? L"改评" : L"评价", kMarketReviewFirst + slot,
			ButtonStyle::Tonal, 17, -1, !otherBusy);
		cy += cardH + gap;
	}

	if (maxTop > 0) {
		const float trackX = x + w - 8.0f;
		const float trackY = listY + 4.0f;
		const float trackH = availH - 8.0f;
		const float thumbH = (std::max)(28.0f, trackH * static_cast<float>(visible) / static_cast<float>(total));
		const float fraction = static_cast<float>(marketTop) / static_cast<float>(maxTop);
		const float thumbY = trackY + (trackH - thumbH) * fraction;
		FillRound(g, RectF(trackX, trackY, 4.0f, trackH), 2, C(d, 212, 220, 216, 69, 78, 74));
		FillRound(g, RectF(trackX, thumbY, 4.0f, thumbH), 2, primary);
	}
}

void MainWindow::PaintMarketDialog(Graphics& g, int width, int height)
{
	if (!MarketDialogVisible()) return;
	const bool d = darkMode;
	const float appear = (std::max)(0.0f, (std::min)(1.0f, marketDialogAppear));
	auto fade = [appear](const Color& color) {
		return Color(static_cast<BYTE>(color.GetA() * appear), color.GetR(), color.GetG(), color.GetB());
	};
	const Color onSurface = C(d, 26, 30, 28, 232, 238, 235);
	const Color onSurfaceVariant = C(d, 96, 104, 100, 168, 179, 174);
	const Color outline = C(d, 130, 139, 134, 138, 149, 144);
	const Color primary = C(d, 0, 107, 95, 130, 213, 199);
	const Color container = C(d, 243, 247, 245, 38, 45, 42);
	const Color errorColor = C(d, 155, 45, 36, 244, 178, 165);

	{
		SolidBrush veil(Color(static_cast<BYTE>((d ? 115.0f : 82.0f) * appear), 0, 0, 0));
		g.FillRectangle(&veil, 0, 0, width, height);
	}

	auto ring = [&](const RECT& source) {
		if (IsRectEmpty(&source)) return;
		StrokeRound(g, RectF(static_cast<REAL>(source.left) - 3.0f, static_cast<REAL>(source.top) - 3.0f,
			static_cast<REAL>(source.right - source.left) + 6.0f,
			static_cast<REAL>(source.bottom - source.top) + 6.0f), 23.0f, fade(primary), 2.0f);
	};

	if (marketAuthOpen) {
		const float cardW = 448.0f;
		const float cardH = 292.0f;
		const float cx = (width - cardW) * 0.5f;
		const float cy = (height - cardH) * 0.5f + 4.0f;
		SoftShadow(g, RectF(cx, cy, cardW, cardH), 28.0f, d, 1.6f * appear);
		FillRound(g, RectF(cx, cy, cardW, cardH), 24.0f, fade(container));
		DrawIcon(g, 18, cx + 24, cy + 24, fade(primary), 24);
		Text(g, L"授权使用应用市场", cx + 60, cy + 22, cardW - 84, 28, 19, FontStyleBold, fade(onSurface));
		const std::wstring lead = L"应用市场将使用你的 Dzjs 账号「" + chatName + L"」：";
		TextSingleLine(g, lead.c_str(), cx + 26, cy + 66, cardW - 52, 20, 11, FontStyleBold, fade(onSurface));
		TextSingleLine(g, L"· 查看应用列表并下载应用", cx + 26, cy + 96, cardW - 52, 18, 10,
			FontStyleRegular, fade(onSurfaceVariant));
		TextSingleLine(g, L"· 上传一个应用到市场（提交后需人工审核）", cx + 26, cy + 118, cardW - 52, 18, 10,
			FontStyleRegular, fade(onSurfaceVariant));
		TextSingleLine(g, L"· 查看自己上传的应用及其审核状态", cx + 26, cy + 140, cardW - 52, 18, 10,
			FontStyleRegular, fade(onSurfaceVariant));
		Text(g, L"授权只在本次登录期间有效；退出登录或切换账号后需要重新授权。",
			cx + 26, cy + 170, cardW - 52, 34, 10, FontStyleRegular, fade(onSurfaceVariant));
		const float buttonY = cy + cardH - 24.0f - 40.0f;
		const float allowW = 120.0f;
		const float denyW = 96.0f;
		const float allowX = cx + cardW - 24.0f - allowW;
		const float denyX = allowX - 10.0f - denyW;
		marketAuthDenyRect = ToRect(RectF(denyX, buttonY, denyW, 40.0f));
		marketAuthAllowRect = ToRect(RectF(allowX, buttonY, allowW, 40.0f));
		PaintButton(g, RectF(denyX, buttonY, denyW, 40.0f), L"拒绝", kMarketAuthDeny,
			ButtonStyle::Ghost, 20.0f, -1);
		PaintButton(g, RectF(allowX, buttonY, allowW, 40.0f), L"允许", kMarketAuthAllow,
			ButtonStyle::Primary, 20.0f, -1);
		if (focusTarget == kMarketAuthAllow) ring(marketAuthAllowRect);
		else if (focusTarget == kMarketAuthDeny) ring(marketAuthDenyRect);
		return;
	}

	if (marketReviewOpen) {
		const float cardW = 440.0f;
		const float cardH = 366.0f;
		const float cx = (width - cardW) * 0.5f;
		const float cy = (height - cardH) * 0.5f + 6.0f;
		SoftShadow(g, RectF(cx, cy, cardW, cardH), 28.0f, d, 1.6f * appear);
		FillRound(g, RectF(cx, cy, cardW, cardH), 24.0f, fade(container));
		DrawIcon(g, 18, cx + 24, cy + 24, fade(primary), 24);
		Text(g, L"评价应用", cx + 60, cy + 22, cardW - 84, 28, 19, FontStyleBold, fade(onSurface));
		const std::wstring lead = L"「" + marketReviewAppName + L"」 · 评分和反馈会公开展示，可随时修改";
		TextSingleLine(g, lead.c_str(), cx + 24, cy + 60, cardW - 48, 18, 10,
			FontStyleRegular, fade(onSurfaceVariant));
		{
			Pen pen(fade(outline), 1.0f);
			g.DrawLine(&pen, cx + 24, cy + 86, cx + cardW - 24, cy + 86);
		}
		const float starSize = 40.0f;
		const float starGap = 10.0f;
		const float totalStarW = starSize * 5.0f + starGap * 4.0f;
		const float starX = cx + (cardW - totalStarW) * 0.5f;
		const float starY = cy + 98.0f;
		const Color starOn = C(d, 196, 136, 0, 255, 198, 66);
		const Color starOff = C(d, 196, 202, 198, 96, 106, 100);
		for (int i = 0; i < 5; ++i) {
			const float sx = starX + static_cast<float>(i) * (starSize + starGap);
			marketReviewStarRects[static_cast<size_t>(i)] = ToRect(RectF(sx, starY, starSize, starSize));
			const bool on = i < marketReviewRating;
			Text(g, on ? L"★" : L"☆", sx, starY + 2.0f, starSize, 34.0f, 20, FontStyleRegular,
				fade(on ? starOn : starOff), StringAlignmentCenter);
		}
		std::wstring ratingHint = marketReviewRating > 0
			? (L"已选 " + std::to_wstring(marketReviewRating) + L" 星 · 点击星星可修改")
			: std::wstring(L"请点击星星选择 1-5 星");
		TextSingleLine(g, ratingHint.c_str(), cx + 24, cy + 146, cardW - 48, 18, 10,
			FontStyleBold, fade(primary));
		TextSingleLine(g, L"文字反馈（可选，最多 200 字）", cx + 24, cy + 174, cardW - 48, 16, 10,
			FontStyleBold, fade(onSurfaceVariant));
		marketReviewTextRect = ToRect(RectF(cx + 24, cy + 196, cardW - 48, 76));
		FillRound(g, RectF(cx + 24, cy + 196, cardW - 48, 76), 11,
			fade(C(d, 243, 247, 245, 38, 45, 42)));
		StrokeRound(g, RectF(cx + 24, cy + 196, cardW - 48, 76), 11,
			GetFocus() == marketReviewEdit ? fade(primary) : fade(outline),
			GetFocus() == marketReviewEdit ? 1.6f : 1.0f);
		if (!marketReviewStatus.empty()) {
			TextSingleLine(g, marketReviewStatus.c_str(), cx + 24, cy + 282, cardW - 48, 20, 11,
				marketReviewStatusError ? FontStyleBold : FontStyleRegular,
				marketReviewStatusError ? fade(errorColor) : fade(primary));
		}
		const float buttonY = cy + cardH - 24.0f - 40.0f;
		const float submitW = 120.0f;
		const float cancelW = 88.0f;
		const float submitX = cx + cardW - 24.0f - submitW;
		const float cancelX = submitX - 10.0f - cancelW;
		marketReviewSubmitRect = ToRect(RectF(submitX, buttonY, submitW, 40.0f));
		marketReviewCancelRect = ToRect(RectF(cancelX, buttonY, cancelW, 40.0f));
		PaintButton(g, RectF(submitX, buttonY, submitW, 40.0f),
			marketReviewInFlight ? L"提交中…" : L"提交评价", kMarketReviewSubmit,
			ButtonStyle::Primary, 20.0f, -1, !marketReviewInFlight);
		PaintButton(g, RectF(cancelX, buttonY, cancelW, 40.0f), L"取消", kMarketReviewCancel,
			ButtonStyle::Ghost, 20.0f, -1, !marketReviewInFlight);
		if (focusTarget == kMarketReviewSubmit) ring(marketReviewSubmitRect);
		else if (focusTarget == kMarketReviewCancel) ring(marketReviewCancelRect);
		else if (focusTarget >= kMarketStarFirst && focusTarget < kMarketStarFirst + 5) {
			ring(marketReviewStarRects[static_cast<size_t>(focusTarget - kMarketStarFirst)]);
		}
		PositionMarketEdits();
		return;
	}

	if (marketUploadOpen) {
		const float cardW = 540.0f;
		const float cardH = 566.0f;
		const float cx = (width - cardW) * 0.5f;
		const float cy = (height - cardH) * 0.5f + 6.0f;
		SoftShadow(g, RectF(cx, cy, cardW, cardH), 28.0f, d, 1.6f * appear);
		FillRound(g, RectF(cx, cy, cardW, cardH), 24.0f, fade(container));
		DrawIcon(g, 18, cx + 24, cy + 24, fade(primary), 24);
		Text(g, marketUploadIsUpdate ? L"更新应用" : L"上传应用",
			cx + 60, cy + 22, cardW - 84, 28, 19, FontStyleBold, fade(onSurface));
		TextSingleLine(g, marketUploadIsUpdate
			? L"修改资料或替换安装包，提交后需重新人工审核；审核通过前列表继续提供旧版本。"
			: L"每个账号只能上传一个应用；提交后需人工审核，通过后才会出现在应用市场。",
			cx + 24, cy + 60, cardW - 48, 18, 10, FontStyleRegular, fade(onSurfaceVariant));
		{
			Pen pen(fade(outline), 1.0f);
			g.DrawLine(&pen, cx + 24, cy + 88, cx + cardW - 24, cy + 88);
		}
		auto label = [&](const wchar_t* text, float lx, float ly, float lw) {
			TextSingleLine(g, text, lx, ly, lw, 16, 10, FontStyleBold, fade(onSurfaceVariant));
		};
		auto field = [&](const RECT& box, bool focused) {
			FillRound(g, RectF(static_cast<REAL>(box.left), static_cast<REAL>(box.top),
				static_cast<REAL>(box.right - box.left), static_cast<REAL>(box.bottom - box.top)),
				11.0f, fade(C(d, 243, 247, 245, 38, 45, 42)));
			StrokeRound(g, RectF(static_cast<REAL>(box.left), static_cast<REAL>(box.top),
				static_cast<REAL>(box.right - box.left), static_cast<REAL>(box.bottom - box.top)),
				11.0f, focused ? fade(primary) : fade(outline), focused ? 1.6f : 1.0f);
		};
		label(L"应用名称（必填，最多 32 字）", cx + 24, cy + 98, cardW - 48);
		upNameRect = ToRect(RectF(cx + 24, cy + 118, cardW - 48, 38));
		field(upNameRect, GetFocus() == upNameEdit);
		label(L"版本", cx + 24, cy + 166, 150);
		upVersionRect = ToRect(RectF(cx + 24, cy + 186, 150, 38));
		field(upVersionRect, GetFocus() == upVersionEdit);
		label(L"启动程序（zip 内，可留空）", cx + 190, cy + 166, cardW - 214);
		upExeRect = ToRect(RectF(cx + 190, cy + 186, cardW - 214, 38));
		field(upExeRect, GetFocus() == upExeEdit);
		label(L"一句话简介（必填，最多 80 字）", cx + 24, cy + 234, cardW - 48);
		upSummaryRect = ToRect(RectF(cx + 24, cy + 254, cardW - 48, 38));
		field(upSummaryRect, GetFocus() == upSummaryEdit);
		label(L"详细说明（可选，最多 500 字）", cx + 24, cy + 302, cardW - 48);
		upDescRect = ToRect(RectF(cx + 24, cy + 322, cardW - 48, 38));
		field(upDescRect, GetFocus() == upDescEdit);
		label(L"安装包（ZIP，最大 5 MB）", cx + 24, cy + 370, cardW - 48);
		{
			const RECT pickRect = ToRect(RectF(cx + 24, cy + 390, 120, 38));
			marketUpPickRect = pickRect;
			PaintButton(g, RectF(cx + 24, cy + 390, 120, 38),
				marketUploadZipPath.empty()
					? (marketUploadIsUpdate ? L"选择新 ZIP…" : L"选择 ZIP…")
					: L"更换 ZIP…", kMarketUpPick,
				ButtonStyle::Tonal, 18, -1, !marketUploadInFlight);
			std::wstring fileText = marketUploadIsUpdate ? L"不选则只更新资料" : L"还没有选择文件";
			Color fileColor = fade(onSurfaceVariant);
			if (!marketUploadZipPath.empty()) {
				const size_t slash = marketUploadZipPath.find_last_of(L"\\/");
				fileText = slash == std::wstring::npos ? marketUploadZipPath : marketUploadZipPath.substr(slash + 1);
				fileColor = fade(onSurface);
			}
			TextSingleLine(g, fileText.c_str(), cx + 156, cy + 400, cardW - 180, 20, 11,
				FontStyleRegular, fileColor);
		}
		if (!marketUploadStatus.empty()) {
			TextSingleLine(g, marketUploadStatus.c_str(), cx + 24, cy + 438, cardW - 48, 20, 11,
				marketUploadStatusError ? FontStyleBold : FontStyleRegular,
				marketUploadStatusError ? fade(errorColor) : fade(primary));
		}
		TextSingleLine(g, marketUploadIsUpdate
			? L"提交后等待审核；审核期间列表继续提供旧版本，被驳回可修改后重新提交。"
			: L"审核通过后才会出现在市场列表；被驳回可在「我的上传」看到原因并重新上传。",
			cx + 24, cy + 464, cardW - 48, 16, 9, FontStyleRegular, fade(onSurfaceVariant));
		const float buttonY = cy + cardH - 24.0f - 40.0f;
		const float submitW = 120.0f;
		const float cancelW = 88.0f;
		const float submitX = cx + cardW - 24.0f - submitW;
		const float cancelX = submitX - 10.0f - cancelW;
		marketUpSubmitRect = ToRect(RectF(submitX, buttonY, submitW, 40.0f));
		marketUpCancelRect = ToRect(RectF(cancelX, buttonY, cancelW, 40.0f));
		PaintButton(g, RectF(submitX, buttonY, submitW, 40.0f),
			marketUploadInFlight ? (marketUploadIsUpdate ? L"更新中…" : L"上传中…")
				: (marketUploadIsUpdate ? L"提交更新" : L"提交上传"), kMarketUpSubmit,
			ButtonStyle::Primary, 20.0f, -1, !marketUploadInFlight);
		PaintButton(g, RectF(cancelX, buttonY, cancelW, 40.0f), L"取消", kMarketUpCancel,
			ButtonStyle::Ghost, 20.0f, -1, !marketUploadInFlight);
		if (focusTarget == kMarketUpSubmit) ring(marketUpSubmitRect);
		else if (focusTarget == kMarketUpCancel) ring(marketUpCancelRect);
		else if (focusTarget == kMarketUpPick) ring(marketUpPickRect);
		PositionMarketEdits();
	}
}
