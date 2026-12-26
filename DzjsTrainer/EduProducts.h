// ============================================================================
// EduProducts.h —— 其他电子教室产品的自动适配表
//
// 极域那条线是写死的：StudentMain.exe 单进程、单 PID，注入状态和握手全绑在
// 一起。伽卡他卡 / 红蜘蛛 / 联想传奇 没有这套语义，走的是「自定义注入」那条
// 通用宿主路径（Hooks 里 g_customHost 分支，装的是同一张 34 项钩子表）。
//
// 所以这里只做一件事：认出学生端进程，把 PID 交给 InjectCustomProcess。
//
// 每条规则都要求「进程名 + 路径特征」同时命中。理由很实际：Student.exe 这种
// 名字满地都是，只看名字等于给无关进程装钩子。路径特征取安装目录里的一段，
// 不区分大小写。
// ============================================================================
#ifndef EDU_PRODUCTS_H
#define EDU_PRODUCTS_H

#include <windows.h>
#include <wchar.h>
#include <string.h>
#include <string>
#include <stdlib.h>   // _countof

// 注入到第三方进程的 hooks 实例，消息中心窗口用这个标题。
// 不能复用极域学生端的 "JiYu Trainer Virus Window"：主程序是靠
// FindWindow(标题) 找极域消息中心的，同名会让 hk: 命令投到错误的进程 ——
// 极域那边收不到 reset/setmonitor，注入的进程反而当成正常输入处理。
#define EDZU_CUSTOM_HOST_WINDOW_TITLE L"Dzjs Trainer Custom Host Window"

struct EduProcessRule {
	const wchar_t* exe;        // 学生端进程名
	const wchar_t* pathHint;   // 完整路径里必须出现的一段，不区分大小写
	// pathHint 为空时的第二判据：同目录（或上一级）里应该有的文件。
	// 伽卡他卡这类国内软件装在中文目录下，路径特征靠不住，但同目录的两个
	// 进程是稳定的。两个都为空就只认进程名，留给名字足够独特的那些。
	const wchar_t* companion;
};

// 结束一款教室之前要先停掉的上游。
//
// 红蜘蛛的父链是 REDAgent.exe ← checkrs.exe ← services.exe：checkrs 是个服务，
// 学生端挂了它会把学生端重新拉起来。只结束 REDAgent，看起来就像「点了没反应」。
// service 写 nullptr 表示服务名不确定，按「服务的二进制路径里含这个 exe 名」反查：
// 服务名随版本和语言变，进程名反而稳定。
struct EduGuardRule {
	const wchar_t* exe;
	const wchar_t* service;
	// 它本身是不是学生端。是的话「结束」就是杀掉它；不是的话它只是守护，
	// 杀掉会触发 SCM 的恢复策略把它拉回来，挂起才管用。
	bool isHost;
};

// 冷识别（安装态）特征：进程没启动时也能认出产品装没装、装在哪。
//
// 判据和诊断脚本（Identify-EduClassroom.ps1）一致，全部是跨版本的厂商特征，
// 不写版本号：目录名 / 卸载登记 / 发布者 / 服务名里出现厂商关键词即算命中。
// 真正的产品「确认」还要在命中的目录里找到该产品的宿主 exe（见 TrainerWorker
// 的 ProbeEduHostExeUnder）；只认目录名、认不出 exe 的不算，免得误报。
struct EduColdHint {
	// 厂商关键词：一级目录名、卸载登记（子键 / DisplayName / Publisher）、
	// 服务 ImagePath 里出现即认为可能属于这款产品（子串，不区分大小写）。
	const wchar_t* const* keywords;
	int keywordCount;
	// 已知服务名（精确比较，不区分大小写）：服务还在时从 ImagePath 反推安装目录。
	const wchar_t* const* services;
	int serviceCount;
	// 冷启动时优先拉起的宿主 exe（必须在 rules 里）。
	const wchar_t* launchExe;
};

struct EduProduct {
	const wchar_t* name;
	const EduProcessRule* rules;
	int ruleCount;
	const EduGuardRule* guards;
	int guardCount;
	const EduColdHint* cold;
};

// 规则取向：宁可错杀，不能放过。2026-12-19 把诊断脚本（Identify-EduClassroom.ps1）
// 在实机采到的进程名 / 目录特征 / 伴生文件全部并入这里，不绑版本号：
//   * 带 pathHint 的规则用带目录边界的写法（\Veyon\ 这种）；
//   * 只有路径/伴生都不中时，才落到「只认名字」的规则（EduCompatMatch 两轮）；
//   * 唯一或近乎唯一的进程名直接认名字，不要求目录。
//
// 伽卡他卡：Student.exe 是主程序（窗口、锁屏都是它），Smonitor.exe 是守着它的
// 那个（服务 Smsvc）。两个装在同一个目录。
//
// 这软件在国内基本装在中文目录下（D:\咖卡他卡安装\Student\），"gakataka" 这类
// 英文特征一个都不命中，之前只登记了 Smonitor.exe + gakataka，等于整款漏掉。
// 现在两个进程互为伴生：同目录里看见另一个，就认这个。
// 诊断脚本另采到 GakaTakaService / GakaTakaAgent / gktksvc / gtksvr（服务名来源），
// 名字够特别，按名字直接认。
static const EduProcessRule kGakatakaRules[] = {
	{ L"Student.exe",  L"\\gakataka\\" },
	{ L"Student.exe",  L"\\伽卡他卡" },
	{ L"Student.exe",  L"\\咖卡他卡" },
	{ L"Student.exe",  nullptr, L"Smonitor.exe" },
	{ L"Student.exe",  nullptr, L"GakaTakaService.exe" },
	{ L"Student.exe",  nullptr, L"GakaTakaAgent.exe" },
	{ L"Student.exe",  nullptr, L"gktksvc.exe" },
	{ L"Student.exe",  nullptr, L"gtksvr.exe" },
	{ L"Smonitor.exe", L"\\gakataka\\" },
	{ L"Smonitor.exe", L"\\伽卡他卡" },
	{ L"Smonitor.exe", nullptr, L"Student.exe" },
	{ L"Smonitor.exe", nullptr, nullptr },   // 这个名字本身够独特
	{ L"GakaTakaService.exe", nullptr, nullptr },
	{ L"GakaTakaAgent.exe",   nullptr, nullptr },
	{ L"gktksvc.exe",         nullptr, nullptr },
	{ L"gtksvr.exe",          nullptr, nullptr },
	// 兜底：不带任何特征的 Student.exe 也按伽卡他卡接管。同名程序被误杀一条
	// 远好过整款漏掉；路径/伴生能分清的会在第一轮先分走。
	{ L"Student.exe",  nullptr, nullptr },
};
static const EduGuardRule kGakatakaGuards[] = {
	{ L"Smonitor.exe", L"Smsvc", false },
};

// 红蜘蛛：学生端 REDAgent.exe，安装目录 ...\3000soft\Red Spider\。
// RSagent.exe 是同一学生端的另一种写法；SpiderServer / SpiderClient / RedSpider
// 来自诊断脚本的待验证项，名字足够独特，按名字直接认。
static const EduProcessRule kRedSpiderRules[] = {
	{ L"REDAgent.exe", L"\\3000soft\\" },
	{ L"REDAgent.exe", L"\\red spider\\" },
	{ L"REDAgent.exe", L"\\红蜘蛛" },
	{ L"RSagent.exe",  L"\\3000soft\\" },
	{ L"RSagent.exe",  L"\\red spider\\" },
	{ L"RSagent.exe",  L"\\红蜘蛛" },
	{ L"REDAgent.exe", nullptr, nullptr },
	{ L"RSagent.exe",  nullptr, nullptr },
	{ L"SpiderServer.exe", nullptr, nullptr },
	{ L"SpiderClient.exe", nullptr, nullptr },
	{ L"RedSpider.exe",    nullptr, nullptr },
};
// checkrs.exe 负责拉起学生端，服务名未知，按 exe 反查。
static const EduGuardRule kRedSpiderGuards[] = {
	{ L"checkrs.exe", nullptr, false },
};

// 联想传奇：PsGhost 是守护进程，Student 才是学生端，两个都得进。
// 目录 ...\Parasaga\cyberclass\student\，cyberclass 和 parasaga 都认。
// 诊断脚本另采到 Teacher.exe、SECService.exe（服务 SECService）。
static const EduProcessRule kParasagaRules[] = {
	{ L"PsGhost.exe",  L"\\parasaga\\cyberclass\\" },
	{ L"PsGhost.exe",  L"\\cyberclass\\" },
	{ L"PsGhost.exe",  L"\\parasaga\\" },
	{ L"Student.exe",  L"\\parasaga\\cyberclass\\" },
	{ L"Student.exe",  L"\\cyberclass\\" },
	{ L"Student.exe",  L"\\parasaga\\" },
	{ L"Student.exe",  nullptr, L"PsGhost.exe" },
	{ L"Student.exe",  nullptr, L"SECService.exe" },
	{ L"Student.exe",  nullptr, L"Teacher.exe" },
	{ L"Teacher.exe",  L"\\parasaga\\cyberclass\\" },
	{ L"Teacher.exe",  L"\\cyberclass\\" },
	{ L"Teacher.exe",  L"\\parasaga\\" },
	{ L"Teacher.exe",  nullptr, L"PsGhost.exe" },
	{ L"SECService.exe", L"\\parasaga\\cyberclass\\" },
	{ L"SECService.exe", L"\\cyberclass\\" },
	{ L"SECService.exe", L"\\parasaga\\" },
	{ L"SECService.exe", nullptr, L"PsGhost.exe" },
	// 名字独特 / 兜底：不要求目录
	{ L"PsGhost.exe",    nullptr, nullptr },
	{ L"SECService.exe", nullptr, nullptr },
	{ L"Teacher.exe",    nullptr, nullptr },
};
static const EduGuardRule kParasagaGuards[] = {
	{ L"PsGhost.exe", nullptr, true },
};

// Veyon（开源课堂管理，GPL-2.0）：默认装在 C:\Program Files\Veyon\bin。
//
// 学生机要注入：
//   * veyon-worker.exe —— 学生端功能进程，锁屏、键鼠拦截都在这里；
//   * veyon-server.exe —— 控制连接进程，内置 UltraVNC 服务端（builtin-ultravnc-server.dll）
//     持续采集桌面并通过帧缓冲推给教师端，教师端「截屏」直接拿这份帧缓冲。
//     它的采集走 DXGI 桌面复制（ddengine64.dll），不经过 worker 里的 GDI 截屏钩子；
//     不注入它，教师端拿到的就是完整桌面。早先以为它跑在 session 0 无窗口，
//     实测在 Console 会话，注册为宿主是安全的。
// 诊断脚本另采到 veyon-service（服务 VeyonService）、veyon-master、veyon-configurator、
// veyon-cli、veyon-wcli、veyon-authhelper。按「宁可选错也不漏」全部登记为宿主，
// 名字本身带 veyon- 前缀，直接按名字认也可以。
//
// 路径特征必须是 **\Veyon\** 这种带目录边界的写法，不能直接写 "veyon"：
// 判据是「整条路径含这一串」，而路径一定含 exe 自己的名字，写 "veyon" 就等于
// 任何位置的一个 veyon-worker.exe 都会命中，路径检查退化成摆设。
#define EDU_VEYON_RULES(X) \
	X(L"veyon-worker.exe") X(L"veyon-server.exe") X(L"veyon-service.exe") \
	X(L"veyon-master.exe") X(L"veyon-configurator.exe") X(L"veyon-cli.exe") \
	X(L"veyon-wcli.exe") X(L"veyon-authhelper.exe")

static const EduProcessRule kVeyonRules[] = {
#define EDU_VEYON_PATH_RULE(name) { name, L"\\Veyon\\" },
	EDU_VEYON_RULES(EDU_VEYON_PATH_RULE)
#undef EDU_VEYON_PATH_RULE
#define EDU_VEYON_NAME_RULE(name) { name, nullptr, nullptr },
	EDU_VEYON_RULES(EDU_VEYON_NAME_RULE)
#undef EDU_VEYON_NAME_RULE
};
#undef EDU_VEYON_RULES
// 服务 VeyonService -> veyon-service.exe；结束 Veyon 时先停它，再收宿主。
static const EduGuardRule kVeyonGuards[] = {
	{ L"veyon-service.exe", L"VeyonService", false },
};

// WeeBack（阿钉 eClass 平台）：默认装在 C:\Program Files (x86)\ading\eClass Client。
//
// 它是多进程结构，单靠一个 Student.exe 那种模型套不上：
//   * mppgclient-ec.exe —— 学生端界面 / 广播窗口宿主；
//   * mppgsvrc-ec.exe —— 核心控制进程（x64，常驻）；
//   * scrsender.exe —— 截屏广播进程，GDI BitBlt 与 DXGI 桌面复制双路；
//   * lock_screen.exe —— 锁屏与键鼠封锁；
//   * TimerExitWindows.exe —— 关机/重启倒计时。
// 这些后起的子进程只在教师端下发命令时才会出现，全部登记为宿主，
// 由主程序扫描接管（见 DxgiCapture 对 scrsender 的默认改写）。
// 进程名带 -ec 后缀的按名字兜底；scrsender / lock_screen / TimerExitWindows
// 这类通用名只认安装目录或同目录伴生，避免给无关程序装钩子。
static const EduProcessRule kWeeBackRules[] = {
	{ L"mppgclient-ec.exe", L"\\ading\\" },
	{ L"mppgclient-ec.exe", L"\\eClass Client\\" },
	{ L"mppgclient-ec.exe", nullptr, nullptr },
	{ L"mppgsvrc-ec.exe",  L"\\ading\\" },
	{ L"mppgsvrc-ec.exe",  L"\\eClass Client\\" },
	{ L"mppgsvrc-ec.exe",  nullptr, nullptr },
	{ L"scrsender.exe", L"\\ading\\" },
	{ L"scrsender.exe", L"\\eClass Client\\" },
	{ L"scrsender.exe", nullptr, L"mppgclient-ec.exe" },
	{ L"scrsender.exe", nullptr, L"mppgsvrc-ec.exe" },
	{ L"lock_screen.exe", L"\\ading\\" },
	{ L"lock_screen.exe", L"\\eClass Client\\" },
	{ L"lock_screen.exe", nullptr, L"mppgclient-ec.exe" },
	{ L"lock_screen.exe", nullptr, L"mppgsvrc-ec.exe" },
	{ L"TimerExitWindows.exe", L"\\ading\\" },
	{ L"TimerExitWindows.exe", L"\\eClass Client\\" },
	{ L"TimerExitWindows.exe", nullptr, L"mppgclient-ec.exe" },
	{ L"TimerExitWindows.exe", nullptr, L"mppgsvrc-ec.exe" },
	{ L"dyws_agent.exe", L"\\ading\\" },
	{ L"dyws_agent.exe", L"\\eClass Client\\" },
	{ L"dyws_agent.exe", nullptr, L"mppgclient-ec.exe" },
	{ L"dyws_agent.exe", nullptr, L"mppgsvrc-ec.exe" },
};
// 守护进程由服务 " eClass Client Service" 拉起（服务名第一个字符确实是空格，
// 与卸载登记里的写法一致）。名字没命中时 FindServicesByImage 还会按
// ImagePath 含 mppgsvrc-ec-guard.exe 反查，版本改服务名也不受影响。
static const EduGuardRule kWeeBackGuards[] = {
	{ L"mppgsvrc-ec-guard.exe", L" eClass Client Service", false },
};

// 冷识别（安装态）。关键词：安装目录一级名 ading、子目录 eClass Client、
// 卸载登记 DisplayName/Publisher 里的 WeeBack / 阿钉。服务名同时给带空格
// 和不带空格两种写法，扫描注册表键名时只做精确比较。
static const wchar_t* const kWeeBackColdKeys[] = {
	L"ading", L"eclass", L"weeback", L"阿钉", L"mppgclient", L"mppgsvrc"
};
static const wchar_t* const kWeeBackColdServices[] = {
	L" eClass Client Service", L"eClass Client Service"
};

// 矩联电子教室（MatrixClass，开源）：默认装在 C:\Program Files\MatrixClass\Student，
// 进程名 matrixclass-student.exe，名字本身够独特，按名字兜底也安全。
//
// 同一 exe 有两个进程：
//   * MatrixClassStudent 服务（"matrixclass-student.exe" -service run，SYSTEM）
//     负责在用户会话拉起客户端，客户端退出后按 2/4/8/16 秒退避重启 —— 是守护，
//     服务名已知；
//   * 用户会话里的客户端（同 exe）负责课堂交互与抓屏，抓屏先走 DXGI 桌面复制，
//     失败才退回 GDI BitBlt，所以 DxgiCapture 默认对它打开改写（见 DxgiCapture.cpp）。
// 卸载登记：DisplayName「矩联电子教室 MatrixClass 学生端」、Publisher「矩联电子教室 MatrixClass」。
static const EduProcessRule kMatrixClassRules[] = {
	{ L"matrixclass-student.exe", L"\\MatrixClass\\" },
	{ L"matrixclass-student.exe", nullptr, nullptr },   // 这个名字本身够独特
};
static const EduGuardRule kMatrixClassGuards[] = {
	{ L"matrixclass-student.exe", L"MatrixClassStudent", true },
};
static const wchar_t* const kMatrixClassColdKeys[] = { L"matrixclass", L"矩联电子教室" };
static const wchar_t* const kMatrixClassColdServices[] = { L"MatrixClassStudent" };
static const EduColdHint kMatrixClassCold = {
	kMatrixClassColdKeys, _countof(kMatrixClassColdKeys),
	kMatrixClassColdServices, _countof(kMatrixClassColdServices), L"matrixclass-student.exe" };

// 冷识别特征（安装态）。关键词取自诊断脚本的稳定厂商特征：
//   伽卡他卡 gakataka / 中文目录 / GateFace；服务 Smsvc、GakaTakaService
//   红蜘蛛 3000soft / Red Spider / 红蜘蛛；服务名是待验证项，命中算加分不算确认
//   联想传奇 Parasaga / cyberclass / 联想传奇；服务 SECService
//   Veyon veyon；服务 VeyonService；发布者 Veyon Solutions
//   矩联电子教室 MatrixClass / 矩联电子教室；服务 MatrixClassStudent
static const wchar_t* const kGakatakaColdKeys[] = { L"gakataka", L"伽卡他卡", L"咖卡他卡", L"gateface" };
static const wchar_t* const kGakatakaColdServices[] = { L"Smsvc", L"GakaTakaService" };
static const EduColdHint kGakatakaCold = {
	kGakatakaColdKeys, _countof(kGakatakaColdKeys),
	kGakatakaColdServices, _countof(kGakatakaColdServices), L"Student.exe" };

static const wchar_t* const kRedSpiderColdKeys[] = { L"3000soft", L"red spider", L"红蜘蛛" };
static const wchar_t* const kRedSpiderColdServices[] = { L"RedSpiderService", L"RedSpiderGuard", L"RedSpiderUpdate" };
static const EduColdHint kRedSpiderCold = {
	kRedSpiderColdKeys, _countof(kRedSpiderColdKeys),
	kRedSpiderColdServices, _countof(kRedSpiderColdServices), L"REDAgent.exe" };

static const wchar_t* const kParasagaColdKeys[] = { L"parasaga", L"cyberclass", L"联想传奇", L"传奇电子教室" };
static const wchar_t* const kParasagaColdServices[] = { L"SECService" };
static const EduColdHint kParasagaCold = {
	kParasagaColdKeys, _countof(kParasagaColdKeys),
	kParasagaColdServices, _countof(kParasagaColdServices), L"Student.exe" };

static const wchar_t* const kVeyonColdKeys[] = { L"veyon" };
static const wchar_t* const kVeyonColdServices[] = { L"VeyonService" };
static const EduColdHint kVeyonCold = {
	kVeyonColdKeys, _countof(kVeyonColdKeys),
	kVeyonColdServices, _countof(kVeyonColdServices), L"veyon-worker.exe" };

static const EduColdHint kWeeBackCold = {
	kWeeBackColdKeys, _countof(kWeeBackColdKeys),
	kWeeBackColdServices, _countof(kWeeBackColdServices), L"mppgclient-ec.exe" };

static const EduProduct kEduProducts[] = {
	{ L"伽卡他卡", kGakatakaRules,  _countof(kGakatakaRules),  kGakatakaGuards,  _countof(kGakatakaGuards),  &kGakatakaCold },
	{ L"红蜘蛛",   kRedSpiderRules, _countof(kRedSpiderRules), kRedSpiderGuards, _countof(kRedSpiderGuards), &kRedSpiderCold },
	{ L"联想传奇", kParasagaRules,  _countof(kParasagaRules),  kParasagaGuards,  _countof(kParasagaGuards),  &kParasagaCold },
	{ L"Veyon",    kVeyonRules,     _countof(kVeyonRules),     kVeyonGuards,     _countof(kVeyonGuards),     &kVeyonCold },
	{ L"WeeBack",  kWeeBackRules,   _countof(kWeeBackRules),   kWeeBackGuards,   _countof(kWeeBackGuards),   &kWeeBackCold },
	{ L"矩联电子教室", kMatrixClassRules, _countof(kMatrixClassRules), kMatrixClassGuards, _countof(kMatrixClassGuards), &kMatrixClassCold },
};

static const int kEduProductCount = _countof(kEduProducts);

// 极域不在上面这张表里：它的注入、握手、PID 全绑在一条写死的线上。但「结束
// 之后不要再接管」这件事两边是同一个语义，界面上也用同一个名字找它，所以给
// 它一个和产品名同级的键。
static const wchar_t* const kJiYuProductName = L"极域电子教室";

inline bool EduPathContainsNoCase(const wchar_t* haystack, const wchar_t* needle)
{
	if (!haystack || !needle || !*needle) return false;
	const size_t needleLen = wcslen(needle);
	for (const wchar_t* cursor = haystack; *cursor; ++cursor)
	{
		if (_wcsnicmp(cursor, needle, needleLen) == 0) return true;
	}
	return false;
}

// 只比进程名：扫描时先用它过一遍，非候选就不必去查进程路径。
// 一次全量扫描要过一百多个进程，逐个 OpenProcess 查路径比这里贵得多。
inline bool EduCompatNameCandidate(const wchar_t* exeName)
{
	if (!exeName) return false;
	for (int i = 0; i < kEduProductCount; ++i)
	{
		const EduProduct& product = kEduProducts[i];
		for (int r = 0; r < product.ruleCount; ++r)
			if (_wcsicmp(exeName, product.rules[r].exe) == 0) return true;
	}
	return false;
}

// imagePath 所在目录里有没有这个文件（找不到再看一级父目录）。
// 只看文件属性，不打开文件，扫描时每个候选进程多两次系统调用，可以忽略。
inline bool EduCompanionPresent(const wchar_t* imagePath, const wchar_t* fileName)
{
	if (!imagePath || !fileName || !*fileName) return false;
	std::wstring folder(imagePath);
	size_t slash = folder.find_last_of(L"\\/");
	if (slash == std::wstring::npos || slash < 2) return false;
	folder.resize(slash);
	for (int level = 0; level < 2 && folder.size() > 2; ++level)
	{
		const std::wstring probe = folder + L"\\" + fileName;
		const DWORD attributes = GetFileAttributesW(probe.c_str());
		if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
			return true;
		slash = folder.find_last_of(L"\\/");
		if (slash == std::wstring::npos || slash < 2) break;
		folder.resize(slash);
	}
	return false;
}

// 文本里有没有该产品的厂商关键词（冷识别用，不区分大小写，子串）。
inline bool EduColdKeywordMatch(const wchar_t* text, const EduColdHint* cold)
{
	if (text == nullptr || *text == L'\0' || cold == nullptr) return false;
	for (int i = 0; i < cold->keywordCount; ++i)
	{
		const wchar_t* key = cold->keywords[i];
		if (key && *key && EduPathContainsNoCase(text, key)) return true;
	}
	return false;
}

// 服务名是不是该产品登记过的已知服务（完整服务名，不区分大小写）。
inline bool EduColdServiceMatch(const wchar_t* serviceName, const EduColdHint* cold)
{
	if (serviceName == nullptr || *serviceName == L'\0' || cold == nullptr) return false;
	for (int i = 0; i < cold->serviceCount; ++i)
	{
		if (cold->services[i] && _wcsicmp(serviceName, cold->services[i]) == 0) return true;
	}
	return false;
}

// 命中返回产品名，否则 nullptr。
//
// 两轮匹配：第一轮只比带 pathHint / companion 的具体规则（跨所有产品），这样
// 同名 exe（Student.exe 属于伽卡他卡也属于联想传奇）由路径/伴生分到正确的那家；
// 第二轮才比「只认名字」的规则，作为兜底。规则取向是宁可错杀，所以兜底规则
// 写得很宽（随便哪里的 Student.exe / Teacher.exe 都会归属到某个电子教室）。
inline const wchar_t* EduCompatMatch(const wchar_t* exeName, const wchar_t* fullPath)
{
	if (!exeName || !fullPath) return nullptr;
	for (int pass = 0; pass < 2; ++pass)
	{
		for (int i = 0; i < kEduProductCount; ++i)
		{
			const EduProduct& product = kEduProducts[i];
			for (int r = 0; r < product.ruleCount; ++r)
			{
				const EduProcessRule& rule = product.rules[r];
				if (_wcsicmp(exeName, rule.exe) != 0) continue;
				const bool hasPath = rule.pathHint && *rule.pathHint;
				const bool hasCompanion = rule.companion && *rule.companion;
				const bool specific = hasPath || hasCompanion;
				if (pass == 0 && !specific) continue;
				if (pass == 1 && specific) continue;
				if (hasPath && !EduPathContainsNoCase(fullPath, rule.pathHint)) continue;
				if (!hasPath && hasCompanion && !EduCompanionPresent(fullPath, rule.companion)) continue;
				return product.name;
			}
		}
	}
	return nullptr;
}

#endif // EDU_PRODUCTS_H
