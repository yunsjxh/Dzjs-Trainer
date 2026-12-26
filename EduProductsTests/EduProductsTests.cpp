// 产品表的回归测试：不装任何电子教室、不碰进程、不需要驱动。
//
// 这张表是「注入谁」的唯一判据，改错一条就会给无关进程装钩子。这里把三类
// 容易手滑的地方钉住：路径特征的大小写、同名 exe 的误伤、以及「只认名字」
// 那条规则有没有被第二个产品抢走。
//
// 编译运行：MSBuild EduProductsTests\EduProductsTests.vcxproj /p:Configuration=Release /p:Platform=x86

#include <cstdio>
#include <cwchar>

#include "..\DzjsTrainer\EduProducts.h"
#include "..\DzjsTrainer\AssistantNameRules.h"

namespace {

int failures = 0;

void Fail(const wchar_t* what, const wchar_t* exe, const wchar_t* path,
	const wchar_t* expected, const wchar_t* actual)
{
	++failures;
	std::wprintf(L"FAIL %ls\n  exe=%ls\n  path=%ls\n  want=%ls got=%ls\n",
		what, exe ? exe : L"<null>", path ? path : L"<null>",
		expected ? expected : L"<none>", actual ? actual : L"<none>");
}

void ExpectMatch(const wchar_t* exe, const wchar_t* path, const wchar_t* expected)
{
	const wchar_t* actual = EduCompatMatch(exe, path);
	const bool same = (expected == nullptr) ? (actual == nullptr) : (actual && wcscmp(actual, expected) == 0);
	if (!same) Fail(L"match", exe, path, expected, actual);
}

void Expect(bool condition, const wchar_t* what)
{
	if (condition) return;
	++failures;
	std::wprintf(L"FAIL %ls\n", what);
}

// 单条规则级别的判定，不依赖真实文件：companion 规则要看磁盘，这里跳过。
void TestMatchCases()
{
	struct Case {
		const wchar_t* exe;
		const wchar_t* path;
		const wchar_t* expected;
	};
	const Case cases[] = {
		// Veyon：worker / server / service / master 等都登记为宿主（宁可选错
		// 也不漏）。名字本身带 veyon- 前缀，放到别处也认名字。
		{ L"veyon-worker.exe", L"C:\\Program Files\\Veyon\\bin\\veyon-worker.exe", L"Veyon" },
		{ L"VEYON-WORKER.EXE", L"c:\\program files\\veyon\\bin\\veyon-worker.exe", L"Veyon" },
		{ L"veyon-server.exe", L"C:\\Program Files\\Veyon\\bin\\veyon-server.exe", L"Veyon" },
		{ L"VEYON-SERVER.EXE", L"c:\\program files\\veyon\\bin\\veyon-server.exe", L"Veyon" },
		{ L"veyon-master.exe", L"C:\\Program Files\\Veyon\\bin\\veyon-master.exe", L"Veyon" },
		{ L"veyon-service.exe", L"C:\\Program Files\\Veyon\\bin\\veyon-service.exe", L"Veyon" },
		{ L"veyon-worker.exe", L"C:\\Users\\Public\\tools\\veyon-worker.exe",    L"Veyon" },
		{ L"veyon-server.exe", L"C:\\Users\\Public\\tools\\veyon-server.exe",    L"Veyon" },
		// 伽卡他卡装在中文目录下，路径里没有 gakataka 这串字母。
		{ L"Student.exe",  L"D:\\咖卡他卡安装\\Student\\Student.exe",            L"伽卡他卡" },
		{ L"Student.exe",  L"D:\\伽卡他卡安装\\Student\\Student.exe",            L"伽卡他卡" },
		// 兜底规则：不带任何特征的同名 Student.exe 也按伽卡他卡接管（宁可错杀）。
		{ L"Student.exe",  L"C:\\Program Files\\SomethingElse\\Student.exe",     L"伽卡他卡" },
		{ L"Student.exe",  L"C:\\Program Files\\Veyon\\bin\\Student.exe",        L"伽卡他卡" },
		// 但具体规则优先级更高：联想传奇目录下的 Student.exe 还是联想传奇。
		{ L"Student.exe",  L"C:\\Program Files\\Parasaga\\cyberclass\\student\\Student.exe", L"联想传奇" },
		// 诊断脚本采到的进程名（红蜘蛛 / 联想传奇 / 伽卡他卡）。
		{ L"REDAgent.exe", L"C:\\Program Files (x86)\\3000soft\\Red Spider\\REDAgent.exe", L"红蜘蛛" },
		{ L"REDAgent.exe", L"C:\\3000SOFT\\RED SPIDER\\REDAgent.exe",            L"红蜘蛛" },
		{ L"RSagent.exe",  L"C:\\3000soft\\Red Spider\\RSagent.exe",              L"红蜘蛛" },
		{ L"RSagent.exe",  L"C:\\Users\\Public\\tools\\RSagent.exe",             L"红蜘蛛" },
		{ L"SpiderServer.exe", L"C:\\Users\\Public\\tools\\SpiderServer.exe",    L"红蜘蛛" },
		{ L"PsGhost.exe",  L"C:\\Program Files\\Parasaga\\cyberclass\\student\\PsGhost.exe",  L"联想传奇" },
		{ L"SECService.exe", L"C:\\Program Files\\Parasaga\\cyberclass\\student\\SECService.exe", L"联想传奇" },
		{ L"Teacher.exe",  L"C:\\Program Files\\Parasaga\\cyberclass\\student\\Teacher.exe",  L"联想传奇" },
		{ L"Smonitor.exe", L"D:\\任意目录\\Smonitor.exe",                        L"伽卡他卡" },
		{ L"GakaTakaService.exe", L"C:\\Users\\Public\\tools\\GakaTakaService.exe", L"伽卡他卡" },
		{ L"gktksvc.exe",  L"C:\\Users\\Public\\tools\\gktksvc.exe",             L"伽卡他卡" },
		// WeeBack：装在 ...\ading\eClass Client，多进程都要认。
		{ L"mppgclient-ec.exe", L"C:\\Program Files (x86)\\ading\\eClass Client\\mppgclient-ec.exe", L"WeeBack" },
		{ L"MPPGSVRC-EC.EXE", L"C:\\Program Files (x86)\\ading\\eClass Client\\mppgsvrc-ec.exe", L"WeeBack" },
		{ L"mppgclient-ec.exe", L"C:\\Users\\Public\\tools\\mppgclient-ec.exe", L"WeeBack" },
		{ L"mppgsvrc-ec.exe",  L"C:\\Users\\Public\\tools\\mppgsvrc-ec.exe",  L"WeeBack" },
		{ L"scrsender.exe", L"C:\\Program Files (x86)\\ading\\eClass Client\\scrsender.exe", L"WeeBack" },
		{ L"lock_screen.exe", L"C:\\Program Files (x86)\\ading\\eClass Client\\lock_screen.exe", L"WeeBack" },
		{ L"TimerExitWindows.exe", L"C:\\Program Files (x86)\\ading\\eClass Client\\TimerExitWindows.exe", L"WeeBack" },
		{ L"dyws_agent.exe", L"C:\\Program Files (x86)\\ading\\eClass Client\\dyws_agent.exe", L"WeeBack" },
		// 通用名不靠名字兜底，装到无关目录不接管。
		{ L"scrsender.exe", L"C:\\Program Files\\Other\\scrsender.exe", nullptr },
		{ L"lock_screen.exe", L"C:\\Program Files\\Other\\lock_screen.exe", nullptr },
		{ L"TimerExitWindows.exe", L"C:\\Program Files\\Other\\TimerExitWindows.exe", nullptr },
		// 矩联电子教室（MatrixClass）：服务进程与用户会话客户端同名，路径和名字都认。
		{ L"matrixclass-student.exe", L"C:\\Program Files\\MatrixClass\\Student\\matrixclass-student.exe", L"矩联电子教室" },
		{ L"MATRIXCLASS-STUDENT.EXE", L"c:\\program files\\matrixclass\\student\\matrixclass-student.exe", L"矩联电子教室" },
		{ L"matrixclass-student.exe", L"C:\\Users\\Public\\tools\\matrixclass-student.exe", L"矩联电子教室" },
		// 教师端不是学生机宿主，不认。
		{ L"matrixclass-teacher.exe", L"C:\\Program Files\\MatrixClass\\Teacher\\matrixclass-teacher.exe", nullptr },
		// 极域不在产品表里，走自己那条线。
		{ L"StudentMain.exe", L"C:\\Program Files\\JiYu\\StudentMain.exe",      nullptr },
		{ L"notepad.exe",  L"C:\\Windows\\notepad.exe",                         nullptr },
		// 空参数不能当成「命中所有」。
		{ nullptr,         L"C:\\Windows\\notepad.exe",                         nullptr },
		{ L"notepad.exe",  nullptr,                                            nullptr },
	};
	for (const Case& test : cases) ExpectMatch(test.exe, test.path, test.expected);
	std::wprintf(L"case: %d\n", _countof(cases));
}

// 产品表本身的结构：名字唯一、规则非空、预筛函数不能漏掉表里的规则。
void TestTableShape()
{
	for (int i = 0; i < kEduProductCount; ++i)
	{
		const EduProduct& product = kEduProducts[i];
		Expect(product.name && product.name[0], L"product name is empty");
		Expect(product.ruleCount > 0, L"product has no rules");
		Expect(product.guardCount >= 0, L"guardCount is negative");

		for (int j = 0; j < i; ++j) {
			if (_wcsicmp(kEduProducts[j].name, product.name) == 0)
				Expect(false, L"duplicate product name");
		}

		for (int r = 0; r < product.ruleCount; ++r) {
			const EduProcessRule& rule = product.rules[r];
			Expect(rule.exe && rule.exe[0], L"rule exe is empty");
			// 扫描先用名字预筛再查路径；预筛不认的规则等于永远不生效。
			if (rule.exe) Expect(EduCompatNameCandidate(rule.exe), L"rule exe is not a name candidate");
			// 路径特征若是 exe 名的子串，路径检查恒真 —— 判据的整条路径一定含
			// 它自己的文件名，写 "veyon" 配 veyon-worker.exe 就是这种情况。
			if (rule.exe && rule.pathHint && *rule.pathHint)
				Expect(!EduPathContainsNoCase(rule.exe, rule.pathHint),
					L"path hint is a substring of the exe name (path check is vacuous)");
		}

		for (int g = 0; g < product.guardCount; ++g)
			Expect(product.guards[g].exe && product.guards[g].exe[0], L"guard exe is empty");

		// 冷识别（安装态）特征：每款都必须有关键词和启动 exe，启动 exe 得在规则表里。
		Expect(product.cold != nullptr, L"product has no cold hint");
		if (product.cold) {
			Expect(product.cold->keywordCount > 0, L"cold hint has no keywords");
			Expect(product.cold->launchExe && product.cold->launchExe[0], L"cold launchExe is empty");
			bool launchKnown = false;
			for (int r = 0; r < product.ruleCount && product.cold->launchExe; ++r)
				if (product.rules[r].exe && _wcsicmp(product.rules[r].exe, product.cold->launchExe) == 0)
					launchKnown = true;
			Expect(launchKnown, L"cold launchExe is not in product rules");
		}
	}
}

// 「只认名字」的规则在表里只能出现一次（同一个 exe 不能又是 A 家的兜底、又是
// B 家的兜底）。同一个 exe 在别家有带路径/伴生条件的规则是允许的：EduCompatMatch
// 先走具体规则，具体规则分不走才落到兜底。
void TestNameOnlyRulesAreUnique()
{
	for (int i = 0; i < kEduProductCount; ++i)
	{
		const EduProduct& product = kEduProducts[i];
		for (int r = 0; r < product.ruleCount; ++r) {
			const EduProcessRule& rule = product.rules[r];
			const bool nameOnly = (!rule.pathHint || !*rule.pathHint) && (!rule.companion || !*rule.companion);
			if (!nameOnly || !rule.exe) continue;

			for (int k = 0; k < kEduProductCount; ++k) {
				if (k == i) continue;
				for (int r2 = 0; r2 < kEduProducts[k].ruleCount; ++r2) {
					const EduProcessRule& other = kEduProducts[k].rules[r2];
					const bool otherNameOnly = (!other.pathHint || !*other.pathHint) &&
						(!other.companion || !*other.companion);
					if (otherNameOnly && other.exe && _wcsicmp(other.exe, rule.exe) == 0)
						Expect(false, L"name-only rule also exists in another product");
				}
			}
		}
	}
}

// 退出清理的名字规则：随机名（5 位小写字母 + .exe）不能把系统关键进程捞进去。
// 2026-12-13 那次「点退出 → 一分钟后自动重启」就是 csrss.exe 和 lsass.exe
// 这个名字形状撞上了随机名规则，被退出清理当成机房管理助手的守护收掉了。
void TestAssistantKillRules()
{
	const wchar_t* reserved[] = {
		L"smss.exe", L"csrss.exe", L"wininit.exe", L"services.exe", L"lsass.exe",
		L"winlogon.exe", L"svchost.exe", L"lsaiso.exe", L"fontdrvhost.exe",
	};
	for (const wchar_t* name : reserved) {
		Expect(!AssistantNameRules::IsRandomGuardName(name), L"system process looks like a random guard name");
		Expect(!AssistantNameRules::IsAssistantName(name), L"system process is treated as the assistant");
		Expect(!AssistantNameRules::IsKnownGuardName(name), L"system process is a fixed guard name");
	}

	// 挡系统进程不能顺手把随机名这条规则关掉。
	Expect(AssistantNameRules::IsRandomGuardName(L"abcde.exe"), L"random guard name is not recognized");
	Expect(!AssistantNameRules::IsRandomGuardName(L"ABCDE.EXE"), L"uppercase name must not match");
	Expect(!AssistantNameRules::IsRandomGuardName(L"abcdef.exe"), L"six letters is not the random pattern");

	// 固定名：三个都要认出来，大小写和扩展名都不影响判定。
	Expect(AssistantNameRules::IsKnownGuardName(L"zmserv.exe"), L"zmserv is not a fixed guard name");
	Expect(AssistantNameRules::IsKnownGuardName(L"jfglzsn.exe"), L"jfglzsn is not a fixed guard name");
	Expect(AssistantNameRules::IsKnownGuardName(L"_FacadeWrapper"), L"_FacadeWrapper is not a fixed guard name");
	Expect(AssistantNameRules::IsKnownGuardName(L"ZMSERV.EXE"), L"fixed guard name must be case-insensitive");
}

// WeeBack 的冷识别特征：卸载登记（DisplayName / Publisher / 安装目录）与服务名。
void TestWeebackCold()
{
	const EduProduct* product = nullptr;
	for (int i = 0; i < kEduProductCount; ++i)
		if (wcscmp(kEduProducts[i].name, L"WeeBack") == 0) product = &kEduProducts[i];
	Expect(product != nullptr, L"WeeBack product missing");
	if (!product || !product->cold) return;
	const EduColdHint* cold = product->cold;

	Expect(EduColdKeywordMatch(L"WeeBack电子教室管理系统软件V10.0", cold), L"WeeBack display name not matched");
	Expect(EduColdKeywordMatch(L"北京阿钉网络科技有限公司", cold), L"WeeBack publisher not matched");
	Expect(EduColdKeywordMatch(L"C:\\Program Files (x86)\\ading\\eClass Client\\mppgclient-ec.exe", cold), L"WeeBack install path not matched");
	Expect(EduColdServiceMatch(L" eClass Client Service", cold), L"WeeBack service name with leading space not matched");
	Expect(EduColdServiceMatch(L"eClass Client Service", cold), L"WeeBack service name without leading space not matched");
	Expect(!EduColdServiceMatch(L"VeyonService", cold), L"WeeBack cold match hit VeyonService");
}

// 矩联电子教室的冷识别特征：卸载登记与服务名。
void TestMatrixClassCold()
{
	const EduProduct* product = nullptr;
	for (int i = 0; i < kEduProductCount; ++i)
		if (wcscmp(kEduProducts[i].name, L"矩联电子教室") == 0) product = &kEduProducts[i];
	Expect(product != nullptr, L"MatrixClass product missing");
	if (!product || !product->cold) return;
	const EduColdHint* cold = product->cold;

	Expect(EduColdKeywordMatch(L"矩联电子教室 MatrixClass 学生端", cold), L"MatrixClass display name not matched");
	Expect(EduColdKeywordMatch(L"C:\\Program Files\\MatrixClass\\Student\\matrixclass-student.exe", cold), L"MatrixClass install path not matched");
	Expect(EduColdServiceMatch(L"MatrixClassStudent", cold), L"MatrixClass service name not matched");
	Expect(!EduColdServiceMatch(L"VeyonService", cold), L"MatrixClass cold match hit VeyonService");
}

} // namespace

int main()
{
	TestMatchCases();
	TestTableShape();
	TestNameOnlyRulesAreUnique();
	TestAssistantKillRules();
	TestWeebackCold();
	TestMatrixClassCold();
	if (failures == 0) {
		std::wprintf(L"\nall pairs passed\n");
		return 0;
	}
	std::wprintf(L"\n%d check(s) failed\n", failures);
	return 1;
}
