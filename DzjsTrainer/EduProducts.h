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

struct EduProcessRule {
	const wchar_t* exe;       // 学生端进程名
	const wchar_t* pathHint;  // 完整路径里必须出现的一段，不区分大小写
};

struct EduProduct {
	const wchar_t* name;
	const EduProcessRule* rules;
	int ruleCount;
	// 产品自带的服务名；结束进程前先停服务，否则会被 SCM 重新拉起。
	// 没有可靠资料的产品留空，不做猜测。
	const wchar_t* const* services;
	int serviceCount;
};

// 伽卡他卡：学生端 Smonitor.exe（服务 Smsvc），装在 ...\gakataka\Student\ 下。
static const EduProcessRule kGakatakaRules[] = {
	{ L"Smonitor.exe", L"gakataka" },
	{ L"Student.exe",  L"gakataka" },
};
// 服务名来自安装目录里的服务注册（Smsvc）。
static const wchar_t* const kGakatakaServices[] = { L"Smsvc" };

// 红蜘蛛：学生端 REDAgent.exe，安装目录 ...\3000soft\Red Spider\。
static const EduProcessRule kRedSpiderRules[] = {
	{ L"REDAgent.exe", L"3000soft" },
	{ L"REDAgent.exe", L"red spider" },
};

// 联想传奇：PsGhost 是守护进程，Student 才是学生端，两个都得进。
// 目录 ...\Parasaga\cyberclass\student\，cyberclass 和 parasaga 都认。
static const EduProcessRule kParasagaRules[] = {
	{ L"PsGhost.exe", L"cyberclass" },
	{ L"Student.exe", L"cyberclass" },
	{ L"PsGhost.exe", L"parasaga" },
	{ L"Student.exe", L"parasaga" },
};

// Veyon（开源课堂管理）：服务进程 veyon-server.exe，会话侧 veyon-worker.exe，
// 安装目录默认 C:\Program Files\Veyon。规则来自其公开文档与安装布局，尚未实机验证。
static const EduProcessRule kVeyonRules[] = {
	{ L"veyon-server.exe", L"veyon" },
	{ L"veyon-worker.exe", L"veyon" },
};

// 机房管理助手（学生机房管理助手）：主进程 jfglzs.exe，辅助/随机名变体
// prozs.exe、zmserv.exe。名字本身足够独特，不再要求路径特征。
// 进程名来源：MythwareToolkit 文档（BengbuGuards/MythwareToolkit）。
static const EduProcessRule kJiFangRules[] = {
	{ L"jfglzs.exe",  L"" },
	{ L"jfglzsp.exe", L"" },
	{ L"jfglzsn.exe", L"" },
	{ L"prozs.exe",   L"" },
	{ L"przs.exe",    L"" },
	{ L"zmserv.exe",  L"" },
};

// zmserv 是该产品的服务宿主；不停服务，结束进程后 SCM 会拉起。
static const wchar_t* const kJiFangServices[] = { L"zmserv" };

static const EduProduct kEduProducts[] = {
	{ L"伽卡他卡", kGakatakaRules,  _countof(kGakatakaRules),  kGakatakaServices, _countof(kGakatakaServices) },
	// 红蜘蛛、联想传奇、Veyon：服务名没有可靠来源，留空（只结束进程，不停服务）。
	{ L"红蜘蛛",   kRedSpiderRules, _countof(kRedSpiderRules), nullptr, 0 },
	{ L"联想传奇", kParasagaRules,  _countof(kParasagaRules),  nullptr, 0 },
	{ L"Veyon",    kVeyonRules,    _countof(kVeyonRules),    nullptr, 0 },
	{ L"机房管理助手", kJiFangRules, _countof(kJiFangRules), kJiFangServices, _countof(kJiFangServices) },
};

static const int kEduProductCount = _countof(kEduProducts);

inline bool EduPathContainsNoCase(const wchar_t* haystack, const wchar_t* needle)
{
	// 空路径特征表示"只按进程名匹配"，用于 jfglzs.exe 这类独特名字。
	if (!needle || !*needle) return true;
	if (!haystack) return false;
	const size_t needleLen = wcslen(needle);
	for (const wchar_t* cursor = haystack; *cursor; ++cursor)
	{
		if (_wcsnicmp(cursor, needle, needleLen) == 0) return true;
	}
	return false;
}

// 只按进程名判断"是否有可能是登记过的产品"，用于在 QueryFullProcessImageName
// 之前做预筛。3 秒一轮的看门狗如果对上百个进程逐个 OpenProcess，开销没必要。
inline bool EduExeNameCandidate(const wchar_t* exeName)
{
	if (!exeName) return false;
	for (int i = 0; i < kEduProductCount; ++i) {
		const EduProduct& product = kEduProducts[i];
		for (int r = 0; r < product.ruleCount; ++r) {
			if (_wcsicmp(exeName, product.rules[r].exe) == 0) return true;
		}
	}
	return false;
}

// 命中返回产品名，否则 nullptr。
inline const wchar_t* EduCompatMatch(const wchar_t* exeName, const wchar_t* fullPath)
{
	if (!exeName || !fullPath) return nullptr;
	for (int i = 0; i < kEduProductCount; ++i)
	{
		const EduProduct& product = kEduProducts[i];
		for (int r = 0; r < product.ruleCount; ++r)
		{
			const EduProcessRule& rule = product.rules[r];
			if (_wcsicmp(exeName, rule.exe) != 0) continue;
			if (!EduPathContainsNoCase(fullPath, rule.pathHint)) continue;
			return product.name;
		}
	}
	return nullptr;
}

#endif // EDU_PRODUCTS_H
