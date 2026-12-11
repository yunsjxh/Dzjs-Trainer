#pragma once
// 纯函数层：不依赖 Windows API，供实现与测试共用。
//
// 这些函数对应几个曾经出过错的地方（卸载密码前缀、机房管理助手随机进程名、
// 临时密码算法）。抽出来是为了让 tests/edu_pure_tests.cpp 能直接覆盖边界值，
// 不用起进程、不用装任何产品。

#include <string>

// 「Passwd[...]」这类值去掉前 6 个字符。
// 关键边界：长度恰好 6 时原逻辑 substr(6, 0) 返回空串，必须保留；
// 长度小于 6 时不能计算 size()-6（无符号下溢）。
inline std::wstring EduStripUninstallPrefix(const std::wstring& value)
{
	if (value.size() < 6) return value;
	return value.substr(6);
}

// 机房管理助手 7.5+ 的随机进程名形状：
//   长度 >= 8（含扩展名）、点号至少在第 5 个字符之后、点号前每个字符都在 'f'..'v'、
//   且不是 smss / sihost / spoolsv 这类系统进程。
// 注意：形状命中不等于身份确认，调用方必须再叠加注册表与安装目录证据。
inline bool EduLooksLikeJiFangRandomName(const wchar_t* name)
{
	if (!name) return false;
	const std::wstring text(name);
	if (text.size() < 8) return false;
	const size_t dot = text.find(L'.');
	if (dot == std::wstring::npos || dot < 4) return false;
	for (size_t i = 0; i < dot; ++i) {
		const wchar_t ch = text[i];
		if (ch < L'f' || ch > L'v') return false;
	}
	if (_wcsicmp(text.c_str(), L"smss.exe") == 0) return false;
	if (_wcsicmp(text.c_str(), L"sihost.exe") == 0) return false;
	if (_wcsicmp(text.c_str(), L"spoolsv.exe") == 0) return false;
	return true;
}

inline std::wstring EduToBase7(long long value)
{
	if (value <= 0) return L"0";
	std::wstring digits;
	while (value > 0) {
		digits.insert(digits.begin(), static_cast<wchar_t>(L'0' + (value % 7)));
		value /= 7;
	}
	return digits;
}

// 机房管理助手临时密码。算法来源：MythwareToolkit 文档（v9.x ~ v12.0）。
// family: 0=<10.0, 1=10.0~11.0, 2=11.0 首个发布, 3=11.06 第三版~12.0
inline std::wstring EduJiFangTempPassword(int family, int year, int month, int day, wchar_t lastComputerChar)
{
	const long long body = 16LL * (year * 91LL + month * 13LL + day * 57LL);
	switch (family) {
	case 0:
		return std::wstring(L"8") + std::to_wstring(body);
	case 1:
		return std::wstring(L"8") + std::to_wstring(body + 11);
	case 2:
		return std::to_wstring(year * 789LL + month * 123LL + day * 456LL + 111LL);
	default: {
		const int last = static_cast<int>(lastComputerChar);
		return EduToBase7(month * 159LL + day * 357LL + last * 258LL);
	}
	}
}
