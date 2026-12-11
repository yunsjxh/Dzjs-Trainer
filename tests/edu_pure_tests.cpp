// 纯函数回归测试：不依赖应用、驱动或任何电子教室产品。
// 编译：cl /nologo /EHsc /MT /DUNICODE /D_UNICODE /I ..\DzjsTrainer edu_pure_tests.cpp
// 退出码 0 = 全过，非 0 = 有用例失败。

#include <cstdio>
#include <string>
#include <vector>

#include "../DzjsTrainer/EduPure.h"

namespace {

int failures = 0;

void Expect(bool condition, const char* name, const char* detail = "")
{
	if (condition) {
		std::printf("ok   %s\n", name);
		return;
	}
	++failures;
	std::printf("FAIL %s %s\n", name, detail);
}

void ExpectWide(const std::wstring& actual, const std::wstring& expected, const char* name)
{
	if (actual == expected) {
		std::printf("ok   %s\n", name);
		return;
	}
	++failures;
	std::printf("FAIL %s (got %ls, want %ls)\n", name, actual.c_str(), expected.c_str());
}

void TestUninstallPrefix()
{
	// 恰好 6 个字符：原逻辑 substr(6,0) 返回空串，不能变成整串。
	ExpectWide(EduStripUninstallPrefix(L"Passwd"), L"", "prefix: exactly six characters yields empty");
	// 少于 6：原样返回，且不能触发 size()-6 下溢。
	ExpectWide(EduStripUninstallPrefix(L"abc"), L"abc", "prefix: shorter than six is untouched");
	ExpectWide(EduStripUninstallPrefix(L""), L"", "prefix: empty stays empty");
	// 正常值：去掉前缀。
	ExpectWide(EduStripUninstallPrefix(L"Passwd[123456]"), L"[123456]", "prefix: normal value is stripped");
	// 7 个字符：只去掉 6 个。
	ExpectWide(EduStripUninstallPrefix(L"PasswdX"), L"X", "prefix: seven characters leaves one");
}

void TestJiFangRandomName()
{
	// 形状匹配：长度 8、点号前全是 f..v。
	Expect(EduLooksLikeJiFangRandomName(L"fghijklm.exe"), "random-name: shape matches");
	// 太短。
	Expect(!EduLooksLikeJiFangRandomName(L"abc.exe"), "random-name: too short rejected");
	// 含 f..v 之外的字符。
	Expect(!EduLooksLikeJiFangRandomName(L"student.exe"), "random-name: 'student' rejected (s,t,u,d...)");
	Expect(!EduLooksLikeJiFangRandomName(L"notepad.exe"), "random-name: 'notepad' rejected (n>v)");
	// 系统进程排除。
	Expect(!EduLooksLikeJiFangRandomName(L"smss.exe"), "random-name: smss excluded");
	Expect(!EduLooksLikeJiFangRandomName(L"sihost.exe"), "random-name: sihost excluded");
	Expect(!EduLooksLikeJiFangRandomName(L"spoolsv.exe"), "random-name: spoolsv excluded");
	// 形状相同但身份不同：名字命中不代表是学生端，调用方必须再加注册表/目录证据。
	Expect(EduLooksLikeJiFangRandomName(L"gvim.exe"), "random-name: gvim matches shape (identity check is caller's job)");
}

void TestJiFangPasswords()
{
	// 固定日期算四段，只验证"稳定且非空、互不相同"，具体数值以文档公式为准。
	const int year = 2026, month = 12, day = 11;
	const wchar_t last = L'A';
	std::vector<std::wstring> results;
	for (int family = 0; family < 4; ++family) {
		results.push_back(EduJiFangTempPassword(family, year, month, day, last));
		Expect(!results.back().empty(), "password: non-empty");
	}
	Expect(results[0] != results[1], "password: family 0 and 1 differ by 11");
	Expect(results[2] != results[3], "password: family 2 and 3 differ");
	// family 0 首位固定是 8。
	Expect(results[0][0] == L'8', "password: family 0 starts with 8");
	// base7 只含 0..6。
	for (wchar_t ch : results[3]) {
		Expect(ch >= L'0' && ch <= L'6', "password: family 3 is base-7 digits");
	}
	// 计算机名末位不同 → family 3 结果不同。
	Expect(EduJiFangTempPassword(3, year, month, day, L'A') !=
		EduJiFangTempPassword(3, year, month, day, L'B'),
		"password: family 3 depends on computer name");
}

} // namespace

int main()
{
	TestUninstallPrefix();
	TestJiFangRandomName();
	TestJiFangPasswords();
	if (failures == 0) {
		std::printf("\nall tests passed\n");
		return 0;
	}
	std::printf("\n%d test(s) failed\n", failures);
	return 1;
}
