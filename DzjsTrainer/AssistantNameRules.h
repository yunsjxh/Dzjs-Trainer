#pragma once
// 「机房管理助手」的名字规则。退出清理拿它决定「谁算收网目标」。
//
// 2026-12-13：随机名规则（5 位小写字母 + .exe）把 csrss.exe 和 lsass.exe 也算成了
// 目标 —— 这两个名字恰好就是 5 个字母。退出时把它们收掉，Windows 不蓝屏，但会
// 认定关键进程失败，弹「你的电脑将在一分钟后自动重启」。所以这里先钉一张保留
// 名单，随机名规则永远不碰系统进程；清理那边也只认「路径落在目标目录里」和
// 几个固定名，不再凭名字形状收人。

#include <cwchar>
#include <string>
#include <string.h>

namespace AssistantNameRules {

// 机房管理助手的固定名。zmserv 既是服务名也是进程名。
// 这里不用 inline constexpr：主程序还是 C++14，命名空间级 constexpr 自带内部
// 链接，放头文件里每个翻译单元各一份，正好不用 ODR 那套。
constexpr const wchar_t* kKnownNames[] = { L"_FacadeWrapper", L"jfglzsn", L"zmserv" };

// Windows 的关键系统进程。名字落在这里，任何按名字的规则都不许碰：结束它们
// 不是蓝屏就是重启倒计时，没有第三种结果。
constexpr const wchar_t* kReservedSystemNames[] = {
	L"smss", L"csrss", L"wininit", L"services", L"lsass", L"winlogon",
	L"svchost", L"lsaiso", L"fontdrvhost",
};

inline bool NameEquals(const std::wstring& actual, const wchar_t* requested)
{
	std::wstring a(actual);
	std::wstring b(requested ? requested : L"");
	auto strip = [](std::wstring& value) {
		const size_t dot = value.find_last_of(L'.');
		if (dot != std::wstring::npos && _wcsicmp(value.c_str() + dot, L".exe") == 0)
			value.resize(dot);
	};
	strip(a);
	strip(b);
	return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

inline bool IsReservedSystemName(const std::wstring& name)
{
	for (const wchar_t* reserved : kReservedSystemNames)
		if (NameEquals(name, reserved)) return true;
	return false;
}

// 5 位小写字母 + .exe：它拉起子进程时用的随机名。保留名单先挡一道 ——
// csrss / lsass 的形状和随机名一模一样，只看形状一定会把它们捞进来。
inline bool IsRandomGuardName(const std::wstring& name)
{
	if (name.size() != 9) return false;
	if (_wcsicmp(name.c_str() + 5, L".exe") != 0) return false;
	for (int i = 0; i < 5; ++i)
		if (name[i] < L'a' || name[i] > L'z') return false;
	return !IsReservedSystemName(name);
}

// 固定名。只有这几个可以「按名字收」，其余一律要靠目录判定。
inline bool IsKnownGuardName(const std::wstring& name)
{
	for (const wchar_t* known : kKnownNames)
		if (NameEquals(name, known)) return true;
	return false;
}

// 只用于「它是不是又回来了」的探测，不用来决定杀谁。
inline bool IsAssistantName(const std::wstring& name)
{
	return IsKnownGuardName(name) || IsRandomGuardName(name);
}

}  // namespace AssistantNameRules
