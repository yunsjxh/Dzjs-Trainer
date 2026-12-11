#include "stdafx.h"
#include "EduCompat.h"

#include <tlhelp32.h>
#include <string>
#include <vector>

namespace edu {
namespace {

std::wstring QueryImagePath(DWORD pid)
{
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!process) return {};
	wchar_t buffer[MAX_PATH * 4] = {};
	DWORD size = _countof(buffer);
	std::wstring result;
	if (QueryFullProcessImageNameW(process, 0, buffer, &size)) {
		result.assign(buffer, size);
	}
	CloseHandle(process);
	return result;
}

void AppendReport(std::wstring* report, const std::wstring& line)
{
	if (!report) return;
	if (!report->empty()) report->append(L"\r\n");
	report->append(line);
}

bool EqualNoCase(const std::wstring& a, const wchar_t* b)
{
	return b && _wcsicmp(a.c_str(), b) == 0;
}

} // namespace

std::vector<Detected> DetectRunning()
{
	std::vector<Detected> found;
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) return found;

	PROCESSENTRY32W entry{ sizeof(entry) };
	if (Process32FirstW(snapshot, &entry)) {
		do {
			if (!EduExeNameCandidate(entry.szExeFile)) continue;
			const std::wstring path = QueryImagePath(entry.th32ProcessID);
			if (path.empty()) continue;
			const wchar_t* product = EduCompatMatch(entry.szExeFile, path.c_str());
			if (!product) continue;
			for (const EduProduct& candidate : kEduProducts) {
				if (wcscmp(candidate.name, product) != 0) continue;
				found.push_back({ &candidate, entry.th32ProcessID, path });
				break;
			}
		} while (Process32NextW(snapshot, &entry));
	}
	CloseHandle(snapshot);
	return found;
}

const EduProduct* FindProduct(const std::wstring& name)
{
	for (const EduProduct& product : kEduProducts) {
		if (EqualNoCase(name, product.name)) return &product;
	}
	return nullptr;
}

bool StopServices(const EduProduct& product, std::wstring* report)
{
	if (!product.services || product.serviceCount <= 0) {
		AppendReport(report, std::wstring(L"[") + product.name + L"] 没有登记服务，跳过");
		return false;
	}
	SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
	if (!manager) {
		AppendReport(report, L"OpenSCManager 失败，需要管理员权限");
		return false;
	}
	bool anyStopped = false;
	for (int i = 0; i < product.serviceCount; ++i) {
		const wchar_t* name = product.services[i];
		SC_HANDLE service = OpenServiceW(manager, name, SERVICE_STOP | SERVICE_QUERY_STATUS);
		if (!service) {
			AppendReport(report, std::wstring(L"服务 ") + name + L" 不存在或无权访问");
			continue;
		}
		SERVICE_STATUS status{};
		if (!ControlService(service, SERVICE_CONTROL_STOP, &status)) {
			const DWORD error = GetLastError();
			AppendReport(report, std::wstring(L"停止服务 ") + name + L" 失败，错误 " + std::to_wstring(error));
		}
		else {
			// 等它真正停下来，否则紧接着结束进程会被 SCM 重新拉起。
			for (int wait = 0; wait < 50; ++wait) {
				SERVICE_STATUS_PROCESS current{};
				DWORD needed = 0;
				if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
					reinterpret_cast<LPBYTE>(&current), sizeof(current), &needed)) break;
				if (current.dwCurrentState == SERVICE_STOPPED) break;
				Sleep(100);
			}
			AppendReport(report, std::wstring(L"已停止服务 ") + name);
			anyStopped = true;
		}
		CloseServiceHandle(service);
	}
	CloseServiceHandle(manager);
	return anyStopped;
}

bool EndProcesses(const EduProduct& product, std::wstring* report)
{
	// 有些产品（联想传奇、机房管理助手）被杀后会被服务/守护进程重新拉起，
	// 公开资料里的做法都是"循环关闭"。这里最多扫三轮，每轮间隔 700ms，
	// 某一轮没有再杀到任何进程就停。
	bool any = false;
	for (int pass = 0; pass < 3; ++pass) {
		bool killedThisPass = false;
		for (const Detected& item : DetectRunning()) {
			if (item.product != &product && wcscmp(item.product->name, product.name) != 0) continue;
			HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, item.pid);
			if (!process) {
				AppendReport(report, L"打开进程失败（可能需要管理员）：" + item.path);
				continue;
			}
			const BOOL ok = TerminateProcess(process, 0);
			CloseHandle(process);
			AppendReport(report, (ok ? L"已结束：" : L"结束失败：") + item.path);
			any = any || ok != FALSE;
			killedThisPass = killedThisPass || ok != FALSE;
		}
		// 机房管理助手 7.5+ 的随机名宿主，规则表命中不了，按启发式补一刀。
		if (wcscmp(product.name, L"机房管理助手") == 0) {
			std::wstring randomPath;
			const DWORD randomPid = FindJiFangRandomProcess(&randomPath);
			if (randomPid != 0) {
				HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, randomPid);
				if (process) {
					const BOOL ok = TerminateProcess(process, 0);
					CloseHandle(process);
					AppendReport(report, (ok ? L"已结束随机名实例：" : L"结束随机名实例失败：") + randomPath);
					any = any || ok != FALSE;
					killedThisPass = killedThisPass || ok != FALSE;
				}
			}
		}
		if (!killedThisPass) break;
		Sleep(700);
	}
	if (!any) AppendReport(report, std::wstring(L"[") + product.name + L"] 没有正在运行的实例");
	return any;
}

int LiftRestrictions(std::wstring* report)
{
	struct Policy {
		HKEY root;
		const wchar_t* path;
		const wchar_t* value;
	};
	const Policy policies[] = {
		{ HKEY_CURRENT_USER, L"Software\\Policies\\Microsoft\\Windows\\System", L"DisableTaskMgr" },
		{ HKEY_CURRENT_USER, L"Software\\Policies\\Microsoft\\Windows\\System", L"DisableCMD" },
		{ HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\System", L"DisableTaskMgr" },
		{ HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\System", L"DisableRegistryTools" },
		{ HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer", L"NoRun" },
		{ HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer", L"NoViewContextMenu" },
		{ HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\System", L"DisableTaskMgr" },
		{ HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\System", L"DisableRegistryTools" },
		{ HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer", L"NoRun" },
		{ HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer", L"NoViewContextMenu" },
	};
	int changed = 0;
	for (const Policy& policy : policies) {
		HKEY key = nullptr;
		if (RegOpenKeyExW(policy.root, policy.path, 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
			continue;
		}
		DWORD type = 0;
		DWORD data = 0;
		DWORD size = sizeof(data);
		const bool existed = RegQueryValueExW(key, policy.value, nullptr, &type,
			reinterpret_cast<LPBYTE>(&data), &size) == ERROR_SUCCESS;
		// 原本不存在的值不创建：解除限制只清已有策略，不往系统里加新东西。
		if (!existed) {
			RegCloseKey(key);
			continue;
		}
		if (type == REG_DWORD && data == 0) {
			RegCloseKey(key);
			continue;
		}
		// 写 0 而不是删除：组策略刷新时 0 是明确的"未限制"，删掉反而会被重新下发。
		const DWORD zero = 0;
		if (RegSetValueExW(key, policy.value, 0, REG_DWORD,
			reinterpret_cast<const BYTE*>(&zero), sizeof(zero)) == ERROR_SUCCESS) {
			++changed;
			AppendReport(report, std::wstring(L"解除：") + policy.path + L"\\" + policy.value);
		}
		RegCloseKey(key);
	}
	// 让资源管理器即时生效，不必等下次登录。
	SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
		reinterpret_cast<LPARAM>(L"Policy"), SMTO_ABORTIFHUNG, 1000, nullptr);
	return changed;
}


std::wstring JiFangTempPassword(int family, const SYSTEMTIME& date, const std::wstring& computerName)
{
	// 算法来源：MythwareToolkit 文档里的"助手临时密码算法（v9.x ~ v12.0）"。
	// 四个分支对应四个版本区间，调用方自己选 family。
	const int year = date.wYear;
	const int month = date.wMonth;
	const int day = date.wDay;
	auto toBase7 = [](long long value) {
		if (value <= 0) return std::wstring(L"0");
		std::wstring digits;
		while (value > 0) {
			digits.insert(digits.begin(), static_cast<wchar_t>(L'0' + (value % 7)));
			value /= 7;
		}
		return digits;
	};

	switch (family) {
	case 0: {
		// 10.0 前：首位 8，其后为 16 × (年×91 + 月×13 + 日×57)
		const long long body = 16LL * (year * 91LL + month * 13LL + day * 57LL);
		return std::wstring(L"8") + std::to_wstring(body);
	}
	case 1: {
		// 10.0 ~ 11.0：上一版结果 + 11
		const long long body = 16LL * (year * 91LL + month * 13LL + day * 57LL) + 11;
		return std::wstring(L"8") + std::to_wstring(body);
	}
	case 2: {
		// 11.0 ~ 11.06 首个发布版
		return std::to_wstring(year * 789LL + month * 123LL + day * 456LL + 111LL);
	}
	default: {
		// 11.06 第三版 ~ 12.0：月×159 + 日×357 + 计算机名末位 ASCII×258，转 7 进制
		const int last = computerName.empty() ? 0 : static_cast<int>(computerName.back());
		return toBase7(month * 159LL + day * 357LL + last * 258LL);
	}
	}
}

bool RemoveUsbRestriction(bool deleteService, std::wstring* report)
{
	// 极域用 TDFileFilter 过滤 U 盘；停掉后 U 盘恢复可写。
	// 删除是显式选项：部分机房在驱动卸载后仍需要重启才能恢复设备栈。
	SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
	if (!manager) {
		AppendReport(report, L"OpenSCManager 失败，需要管理员权限");
		return false;
	}
	bool ok = false;
	SC_HANDLE service = OpenServiceW(manager, L"TDFileFilter",
		SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
	if (!service) {
		AppendReport(report, L"服务 TDFileFilter 不存在（可能未装极域或已解除）");
		CloseServiceHandle(manager);
		return false;
	}
	SERVICE_STATUS status{};
	if (ControlService(service, SERVICE_CONTROL_STOP, &status)) {
		for (int wait = 0; wait < 50; ++wait) {
			SERVICE_STATUS_PROCESS current{};
			DWORD needed = 0;
			if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
				reinterpret_cast<LPBYTE>(&current), sizeof(current), &needed)) break;
			if (current.dwCurrentState == SERVICE_STOPPED) break;
			Sleep(100);
		}
		AppendReport(report, L"已停止 TDFileFilter");
		ok = true;
	}
	if (deleteService) {
		if (DeleteService(service)) {
			AppendReport(report, L"已删除 TDFileFilter 服务（重启后彻底生效）");
			ok = true;
		}
		else {
			AppendReport(report, L"删除 TDFileFilter 失败，错误 " + std::to_wstring(GetLastError()));
		}
	}
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	return ok;
}


DWORD FindJiFangRandomProcess(std::wstring* nameOut)
{
	// 依据 MythwareToolkit assistant.cpp 的启发式：
	//   - 进程名长度 >= 8，点号前每个字符都在 'f'..'v'
	//   - 排除 smss.exe / sihost.exe / spoolsv.exe
	//   - 可执行文件位于 Program Files 下
	// 命中的第一个即为机房管理助手 7.5+ 的随机名宿主。
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) return 0;

	DWORD result = 0;
	PROCESSENTRY32W entry{ sizeof(entry) };
	if (Process32FirstW(snapshot, &entry)) {
		do {
			const std::wstring name = entry.szExeFile;
			if (name.size() < 8) continue;
			const size_t dot = name.find(L'.');
			if (dot == std::wstring::npos || dot < 4) continue;

			bool lettersOk = true;
			for (size_t i = 0; i < dot; ++i) {
				const wchar_t ch = name[i];
				if (ch < L'f' || ch > L'v') { lettersOk = false; break; }
			}
			if (!lettersOk) continue;
			if (_wcsicmp(name.c_str(), L"smss.exe") == 0) continue;
			if (_wcsicmp(name.c_str(), L"sihost.exe") == 0) continue;
			if (_wcsicmp(name.c_str(), L"spoolsv.exe") == 0) continue;

			const std::wstring path = QueryImagePath(entry.th32ProcessID);
			if (path.empty()) continue;
			// 只认 Program Files 下的实例，避免误伤用户目录里的同名程序。
			if (_wcsnicmp(path.c_str(), L"C:\\Program Files", 16) != 0) continue;

			result = entry.th32ProcessID;
			if (nameOut) *nameOut = path;
			break;
		} while (Process32NextW(snapshot, &entry));
	}
	CloseHandle(snapshot);
	return result;
}

} // namespace edu
