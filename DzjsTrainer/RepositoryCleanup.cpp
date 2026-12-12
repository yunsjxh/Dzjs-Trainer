#include "stdafx.h"
#include "RepositoryCleanup.h"

#include <TlHelp32.h>

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <cwctype>
#include <set>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "Advapi32.lib")

namespace RepositoryCleanup {
namespace {

constexpr UINT kKillExitCode = 0xD2A5;
constexpr ULONG kProcessBreakOnTermination = 29;
constexpr DWORD kKillWaitMs = 3000;
constexpr DWORD kRespawnWindowMs = 6000;
constexpr DWORD kRespawnPollMs = 400;
constexpr int kMaxSweeps = 3;

// 机房管理助手会把可执行文件名随机化，按名字挑永远漏。它换不掉的是自己的
// 安装目录，所以收网判据改成「映像路径落在这个目录（含子目录）里」。
constexpr const wchar_t* kAssistantService = L"zmserv";
constexpr const wchar_t* kKnownNames[] = { L"_FacadeWrapper", L"jfglzsn" };

struct ProcessInfo {
    DWORD pid = 0;
    std::wstring name;
    std::wstring path;
};

// ---- 字符串与路径 ----

std::wstring Lower(std::wstring value) {
    for (wchar_t& ch : value) ch = static_cast<wchar_t>(towlower(ch));
    return value;
}

std::wstring Trim(std::wstring value) {
    const size_t first = value.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return std::wstring();
    const size_t last = value.find_last_not_of(L" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool StartsWithNoCase(const std::wstring& value, const wchar_t* prefix) {
    const size_t len = wcslen(prefix);
    return value.size() >= len && _wcsnicmp(value.c_str(), prefix, len) == 0;
}

// 服务配置里的 ImagePath 可能是带引号带参数的，也可能用 \SystemRoot\、
// \??\、\DosDevices\ 开头。统一还原成 C:\... 的完整路径。
std::wstring ExpandImagePath(const std::wstring& raw) {
    std::wstring value = Trim(raw);
    if (value.empty()) return value;
    if (value.front() == L'"') {
        const size_t end = value.find(L'"', 1);
        if (end != std::wstring::npos) value = value.substr(1, end - 1);
    } else {
        const size_t cut = Lower(value).find(L".exe");
        if (cut != std::wstring::npos) value.resize(cut + 4);
        else {
            const size_t space = value.find(L' ');
            if (space != std::wstring::npos) value.resize(space);
        }
    }
    if (StartsWithNoCase(value, L"\\??\\")) return value.substr(4);
    if (StartsWithNoCase(value, L"\\DosDevices\\")) return value.substr(12);
    if (StartsWithNoCase(value, L"\\SystemRoot\\")) {
        wchar_t windows[MAX_PATH] = {};
        if (GetWindowsDirectoryW(windows, MAX_PATH))
            return std::wstring(windows) + L"\\" + value.substr(12);
    }
    return value;
}

std::wstring DirOf(const std::wstring& imagePath) {
    const std::wstring path = ExpandImagePath(imagePath);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return std::wstring();
    return path.substr(0, slash);
}

bool PathInside(const std::wstring& path, const std::wstring& dir) {
    if (path.empty() || dir.empty()) return false;
    const std::wstring target = Lower(path);
    std::wstring base = Lower(dir);
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
    if (base.empty() || target.size() <= base.size()) return false;
    if (target.compare(0, base.size(), base) != 0) return false;
    return target[base.size()] == L'\\' || target[base.size()] == L'/';
}

bool InsideAnyDir(const std::wstring& path, const std::set<std::wstring>& dirs) {
    for (const std::wstring& dir : dirs)
        if (PathInside(path, dir)) return true;
    return false;
}

// 只接受像安装目录的路径。盘符根、Program Files 根、Windows、Users 一旦被
// 当成目标目录，整台机器就要被误杀。
bool PlausibleInstallDir(const std::wstring& rawDir) {
    std::wstring dir = Lower(rawDir);
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    if (dir.size() < 8 || dir.back() == L':') return false;
    int depth = 0;
    for (wchar_t ch : dir)
        if (ch == L'\\') ++depth;
    if (depth < 2) return false;
    wchar_t windows[MAX_PATH] = {};
    if (GetWindowsDirectoryW(windows, MAX_PATH)) {
        const std::wstring sys = Lower(windows);
        if (dir.compare(0, sys.size(), sys) == 0) return false;
    }
    static const wchar_t* kRejectedTails[] = {
        L"\\program files",
        L"\\program files (x86)",
        L"\\programdata",
        L"\\users",
        L"\\windows",
    };
    for (const wchar_t* tail : kRejectedTails) {
        const size_t len = wcslen(tail);
        if (dir.size() >= len && dir.compare(dir.size() - len, len, tail) == 0) return false;
    }
    return true;
}

// ---- 名字规则（路径读不出来时兜底）----

bool NameEquals(const std::wstring& actual, const wchar_t* requested) {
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

bool IsFToOName(const std::wstring& name) {
    if (name.size() < 4) return false;
    return std::all_of(name.begin(), name.end(), [](wchar_t ch) {
        return ch >= 102 && ch <= 111;
    });
}

// 5 位小写字母 + .exe：它拉起子进程时用的随机名。
bool IsRandomGuardName(const std::wstring& name) {
    if (name.size() != 9) return false;
    if (_wcsicmp(name.c_str() + 5, L".exe") != 0) return false;
    for (int i = 0; i < 5; ++i)
        if (name[i] < L'a' || name[i] > L'z') return false;
    return true;
}

bool IsAssistantName(const std::wstring& name) {
    for (const wchar_t* known : kKnownNames)
        if (NameEquals(name, known)) return true;
    return IsFToOName(name) || IsRandomGuardName(name);
}

// 只认两个固定名。目录是从这里的进程推出来的，随机名规则太宽，用它反推
// 目录会把不相干软件的整个安装目录算成目标。
bool IsFixedAssistantName(const std::wstring& name) {
    for (const wchar_t* known : kKnownNames)
        if (NameEquals(name, known)) return true;
    return NameEquals(name, L"zmserv");
}

std::wstring Label(const ProcessInfo& process) {
    return process.name + L"(PID=" + std::to_wstring(process.pid) + L")";
}

std::wstring Label(DWORD pid, const std::wstring& name) {
    return name + L"(PID=" + std::to_wstring(pid) + L")";
}

// ---- 枚举 ----

std::wstring QueryImagePath(DWORD pid) {
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!handle) handle = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!handle) return std::wstring();
    wchar_t buffer[MAX_PATH * 2] = {};
    DWORD size = static_cast<DWORD>(MAX_PATH * 2);
    std::wstring result;
    if (QueryFullProcessImageNameW(handle, 0, buffer, &size)) result.assign(buffer, size);
    CloseHandle(handle);
    return result;
}

// 只要 pid + 名字的轻量快照：等重新拉起时每 400ms 扫一次，不能每次都开句柄查路径。
bool SnapshotNames(std::vector<ProcessInfo>& result, Logger* logger) {
    result.clear();
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        if (logger) logger->LogError(L"RepositoryCleanup: 创建进程快照失败 err=%lu", GetLastError());
        return false;
    }
    PROCESSENTRY32W entry{ sizeof(entry) };
    if (Process32FirstW(snapshot, &entry)) {
        const DWORD self = GetCurrentProcessId();
        do {
            if (entry.th32ProcessID != 0 && entry.th32ProcessID != self)
                result.push_back({ entry.th32ProcessID, entry.szExeFile, std::wstring() });
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return true;
}

bool Snapshot(std::vector<ProcessInfo>& result, Logger* logger) {
    if (!SnapshotNames(result, logger)) return false;
    for (ProcessInfo& process : result) process.path = QueryImagePath(process.pid);
    return true;
}

std::wstring ServiceImagePath(SC_HANDLE scm, const wchar_t* serviceName) {
    SC_HANDLE service = OpenServiceW(scm, serviceName, SERVICE_QUERY_CONFIG);
    if (!service) return std::wstring();
    DWORD needed = 0;
    std::wstring result;
    QueryServiceConfigW(service, nullptr, 0, &needed);
    if (needed) {
        std::vector<BYTE> buffer(needed);
        auto config = reinterpret_cast<LPQUERY_SERVICE_CONFIGW>(buffer.data());
        if (QueryServiceConfigW(service, config, needed, &needed) && config->lpBinaryPathName)
            result = ExpandImagePath(config->lpBinaryPathName);
    }
    CloseServiceHandle(service);
    return result;
}

// ---- 强制结束 ----

using NtQueryInfoProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtSetInfoProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);

struct NtApi {
    NtQueryInfoProcessFn query = nullptr;
    NtSetInfoProcessFn set = nullptr;
};

const NtApi& Nt() {
    static const NtApi api = [] {
        NtApi result;
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) ntdll = LoadLibraryW(L"ntdll.dll");
        if (ntdll) {
            result.query = reinterpret_cast<NtQueryInfoProcessFn>(GetProcAddress(ntdll, "NtQueryInformationProcess"));
            result.set = reinterpret_cast<NtSetInfoProcessFn>(GetProcAddress(ntdll, "NtSetInformationProcess"));
        }
        return result;
    }();
    return api;
}

// 直接 TerminateProcess，不再走 net stop / ControlService 那套优雅路径。
// zmserv 可以被标成关键进程，带着标识打死直接蓝屏；先探一次
// ProcessBreakOnTermination，清不掉就宁可不杀。mayBeCritical 是为了这种情况：
// 句柄权限不够、探不到标识时，凡是可能被标过的目标一律跳过。
bool ForceKill(DWORD pid, const std::wstring& label, bool mayBeCritical, Logger* logger) {
    HANDLE handle = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_INFORMATION | PROCESS_SET_INFORMATION,
                                FALSE, pid);
    if (!handle) handle = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (!handle) {
        const DWORD error = GetLastError();
        if (error == ERROR_INVALID_PARAMETER) return true;  // 已经退了
        if (logger) logger->LogError(L"RepositoryCleanup: 打开 %s 失败 err=%lu", label.c_str(), error);
        return false;
    }

    bool flagKnown = false;
    bool critical = false;
    if (Nt().query && Nt().set) {
        ULONG flag = 0;
        ULONG returned = 0;
        if (Nt().query(handle, kProcessBreakOnTermination, &flag, sizeof(flag), &returned) >= 0) {
            flagKnown = true;
            if (flag != 0) {
                critical = true;
                ULONG off = 0;
                if (Nt().set(handle, kProcessBreakOnTermination, &off, sizeof(off)) >= 0) critical = false;
            }
        }
    }
    if (critical) {
        if (logger) logger->LogError(L"RepositoryCleanup: %s 是关键进程且清不掉标识，跳过", label.c_str());
        CloseHandle(handle);
        return false;
    }
    if (!flagKnown && mayBeCritical) {
        if (logger) logger->LogError(L"RepositoryCleanup: %s 探不到关键进程标识，跳过", label.c_str());
        CloseHandle(handle);
        return false;
    }

    const BOOL terminated = TerminateProcess(handle, kKillExitCode);
    const DWORD error = terminated ? ERROR_SUCCESS : GetLastError();
    if (terminated) WaitForSingleObject(handle, kKillWaitMs);
    CloseHandle(handle);
    if (!terminated) {
        HANDLE probe = OpenProcess(SYNCHRONIZE, FALSE, pid);
        const bool gone = !probe || WaitForSingleObject(probe, 0) == WAIT_OBJECT_0;
        if (probe) CloseHandle(probe);
        if (gone) return true;
        if (logger) logger->LogError(L"RepositoryCleanup: 强制结束 %s 失败 err=%lu", label.c_str(), error);
        return false;
    }
    return true;
}

void AddDir(const std::wstring& imagePath, std::set<std::wstring>& dirs, Logger* logger) {
    const std::wstring dir = DirOf(imagePath);
    if (!PlausibleInstallDir(dir)) return;
    if (dirs.insert(dir).second && logger)
        logger->LogInfo(L"RepositoryCleanup: 目标目录 %s", dir.c_str());
}

// 目标目录来源：服务配置里的 zmserv 路径最可靠；剩下的从正在跑的进程里补，
// 只认固定名那几个，免得把不相干的软件目录算进来。
void CollectDirs(const std::vector<ProcessInfo>& processes, std::set<std::wstring>& dirs, Logger* logger) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm) {
        AddDir(ServiceImagePath(scm, kAssistantService), dirs, logger);
        CloseServiceHandle(scm);
    }
    for (const ProcessInfo& process : processes) {
        if (process.path.empty()) continue;
        if (!IsFixedAssistantName(process.name)) continue;
        AddDir(process.path, dirs, logger);
    }
}

bool HasCandidate(const std::vector<ProcessInfo>& processes, const std::set<std::wstring>& dirs) {
    for (const ProcessInfo& process : processes) {
        if (InsideAnyDir(process.path, dirs) || IsAssistantName(process.name)) return true;
    }
    return false;
}

// 一轮进程收网：目录内的全部结束；路径读不出来的按名字规则兜底。
int SweepProcesses(const std::set<std::wstring>& dirs, Logger* logger, HANDLE stopEvent, int& failed) {
    std::vector<ProcessInfo> processes;
    if (!Snapshot(processes, logger)) return 0;
    int killed = 0;
    for (const ProcessInfo& process : processes) {
        if (stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) break;
        const bool inDir = !process.path.empty() && InsideAnyDir(process.path, dirs);
        const bool byName = !inDir && IsAssistantName(process.name);
        if (!inDir && !byName) continue;
        if (!inDir && logger)
            logger->LogInfo(L"RepositoryCleanup: 按名字结束 %s", Label(process).c_str());
        const bool mayBeCritical = NameEquals(process.name, L"zmserv");
        if (ForceKill(process.pid, Label(process), mayBeCritical, logger)) ++killed;
        else ++failed;
    }
    return killed;
}

// 服务收网：zmserv 必定算，其余按服务 ImagePath 是否落在这个目录里判定。
// 直接打死服务进程，不再发 SERVICE_CONTROL_STOP 等它自己体面退出。
int SweepServices(const std::set<std::wstring>& dirs, Logger* logger, int& failed) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        if (logger) logger->LogError(L"RepositoryCleanup: 打开 SCM 失败 err=%lu", GetLastError());
        return 0;
    }
    std::vector<BYTE> buffer(sizeof(ENUM_SERVICE_STATUS_PROCESSW) * 32);
    DWORD needed = 0;
    DWORD count = 0;
    DWORD resume = 0;
    bool ok = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        count = 0;
        resume = 0;
        if (EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, buffer.data(),
                                  static_cast<DWORD>(buffer.size()), &needed, &count, &resume, nullptr)) {
            ok = true;
            break;
        }
        if (GetLastError() != ERROR_MORE_DATA) break;
        const size_t grow = (std::max)(static_cast<size_t>(needed), buffer.size() * 2);
        buffer.resize(grow + sizeof(ENUM_SERVICE_STATUS_PROCESSW) * 8);
    }
    int killed = 0;
    if (ok) {
        const auto* items = reinterpret_cast<const ENUM_SERVICE_STATUS_PROCESSW*>(buffer.data());
        for (DWORD i = 0; i < count; ++i) {
            const wchar_t* name = items[i].lpServiceName;
            if (!name) continue;
            bool target = _wcsicmp(name, kAssistantService) == 0;
            if (!target && !dirs.empty()) {
                const std::wstring exe = ServiceImagePath(scm, name);
                target = !exe.empty() && InsideAnyDir(exe, dirs);
            }
            if (!target) continue;
            const DWORD pid = items[i].ServiceStatusProcess.dwProcessId;
            if (pid == 0) continue;  // 服务没在跑
            if (logger) logger->LogInfo(L"RepositoryCleanup: 强制结束服务 %s", Label(pid, name).c_str());
            if (ForceKill(pid, Label(pid, name), true, logger)) ++killed;
            else ++failed;
        }
    } else if (logger) {
        logger->LogError(L"RepositoryCleanup: 枚举服务失败 err=%lu", GetLastError());
    }
    CloseServiceHandle(scm);
    return killed;
}

// 杀掉之后盯着看它会不会被重新拉起来。只对新出现的 pid 查一次路径，成本可控。
bool WaitForRespawn(const std::set<std::wstring>& dirs, std::set<DWORD>& seen, Logger* logger, HANDLE stopEvent) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(kRespawnWindowMs)) {
        if (stopEvent && WaitForSingleObject(stopEvent, kRespawnPollMs) == WAIT_OBJECT_0) return false;
        if (!stopEvent) std::this_thread::sleep_for(std::chrono::milliseconds(kRespawnPollMs));
        std::vector<ProcessInfo> processes;
        if (!SnapshotNames(processes, nullptr)) return false;
        for (const ProcessInfo& process : processes) {
            if (!seen.insert(process.pid).second) continue;
            if (IsAssistantName(process.name)) return true;
            const std::wstring path = QueryImagePath(process.pid);
            if (InsideAnyDir(path, dirs)) return true;
        }
    }
    if (logger) logger->LogInfo(L"RepositoryCleanup: %lu 秒内没有重新拉起", kRespawnWindowMs / 1000);
    return false;
}

bool VerifyCleared(const std::set<std::wstring>& dirs, Logger* logger) {
    std::vector<ProcessInfo> processes;
    if (!Snapshot(processes, logger)) return false;
    bool cleared = true;
    for (const ProcessInfo& process : processes) {
        if (!InsideAnyDir(process.path, dirs) && !IsFixedAssistantName(process.name)) continue;
        if (logger) logger->LogError(L"RepositoryCleanup: %s 仍在运行", Label(process).c_str());
        cleared = false;
    }
    return cleared;
}

// 强杀 + 等重新拉起。每轮杀掉之后留一个静默窗口，如果它又被拉起，
// 说明还有看门狗在，接着下一轮；连续几轮都干净了就收手。
bool TerminateAssistant(Logger* logger, HANDLE stopEvent) {
    std::vector<ProcessInfo> processes;
    std::set<std::wstring> dirs;
    std::set<DWORD> seen;
    if (Snapshot(processes, logger)) {
        for (const ProcessInfo& process : processes) seen.insert(process.pid);
        CollectDirs(processes, dirs, logger);
    }
    if (!HasCandidate(processes, dirs)) {
        if (logger) logger->LogInfo(L"RepositoryCleanup: 没有发现机房管理助手的进程");
        return true;
    }

    int failed = 0;
    int killedTotal = 0;
    for (int sweep = 0; sweep < kMaxSweeps; ++sweep) {
        if (stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) break;
        const int killed = SweepProcesses(dirs, logger, stopEvent, failed) + SweepServices(dirs, logger, failed);
        killedTotal += killed;
        if (killed == 0) break;  // 这一轮没有可杀的了
        if (!WaitForRespawn(dirs, seen, logger, stopEvent)) break;
        if (logger) logger->LogInfo(L"RepositoryCleanup: 检测到重新拉起，再来一轮");
        std::vector<ProcessInfo> again;
        if (Snapshot(again, logger)) CollectDirs(again, dirs, logger);
    }
    if (logger) logger->LogInfo(L"RepositoryCleanup: 强杀结束，共结束 %d 个目标", killedTotal);
    if (failed && logger) logger->LogError(L"RepositoryCleanup: 有 %d 个目标没能结束", failed);
    return VerifyCleared(dirs, logger);
}

// ---- 浏览器/策略恢复 ----

bool TestRepository(const wchar_t* name, Logger* logger) {
    std::vector<ProcessInfo> processes;
    if (!SnapshotNames(processes, logger)) return false;
    return std::any_of(processes.begin(), processes.end(), [name](const ProcessInfo& p) {
        return NameEquals(p.name, name);
    });
}

bool KillByName(const wchar_t* name, Logger* logger) {
    std::vector<ProcessInfo> processes;
    if (!SnapshotNames(processes, logger)) return false;
    int failed = 0;
    for (const ProcessInfo& process : processes) {
        if (!NameEquals(process.name, name)) continue;
        if (!ForceKill(process.pid, Label(process), false, logger)) ++failed;
    }
    return failed == 0;
}

bool SetDword(HKEY root, const wchar_t* path, const wchar_t* valueName, DWORD value) {
    HKEY key = nullptr;
    const LSTATUS opened = RegCreateKeyExW(root, path, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr);
    if (opened != ERROR_SUCCESS) return false;
    const LSTATUS written = RegSetValueExW(key, valueName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    return written == ERROR_SUCCESS;
}

void RestorePolicies(Logger* logger) {
    struct Policy { const wchar_t* path; const wchar_t* value; };
    const Policy policies[] = {
        { L"SOFTWARE\\Policies\\Microsoft\\Edge", L"DownloadRestrictions" },
        { L"SOFTWARE\\Policies\\Microsoft\\Edge", L"SaveAs" },
        { L"SOFTWARE\\Policies\\Microsoft\\Edge", L"DeveloperToolsAvailability" },
        { L"SOFTWARE\\Policies\\Google\\Chrome", L"DownloadRestrictions" },
        { L"SOFTWARE\\Policies\\Google\\Chrome", L"SaveAs" },
        { L"SOFTWARE\\Policies\\Google\\Chrome", L"DeveloperToolsAvailability" },
        { L"SOFTWARE\\Policies\\Mozilla\\Firefox", L"DisableDownloads" },
        { L"SOFTWARE\\Policies\\Mozilla\\Firefox", L"BlockAboutDownloads" },
        { L"SOFTWARE\\Policies\\Mozilla\\Firefox", L"DeveloperToolsAvailability" },
        { L"Software\\Policies\\Microsoft\\Internet Explorer\\Restrictions", L"NoBrowserSaveAs" },
        { L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Internet Settings\\Zones\\3", L"1803" },
        { L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Internet Settings\\Zones\\3", L"2200" },
    };
    for (const auto& policy : policies) {
        if (!SetDword(HKEY_LOCAL_MACHINE, policy.path, policy.value, 0) && logger)
            logger->LogError(L"RepositoryCleanup: 恢复浏览器策略失败 %s\\%s", policy.path, policy.value);
    }
}

void RestoreUsbStorage(Logger* logger) {
    const wchar_t* paths[] = {
        L"SYSTEM\\CurrentControlSet\\Services\\usbstor",
        L"SYSTEM\\ControlSet001\\Services\\usbstor",
        L"SYSTEM\\ControlSet002\\Services\\usbstor",
        L"SYSTEM\\ControlSet003\\Services\\usbstor",
    };
    for (const wchar_t* path : paths) {
        if (!SetDword(HKEY_LOCAL_MACHINE, path, L"Start", 3) && logger)
            logger->LogError(L"RepositoryCleanup: 恢复 USB 存储驱动失败 %s", path);
    }
}

void RestoreCmdPolicy(Logger* logger) {
    if (!SetDword(HKEY_CURRENT_USER, L"Software\\Policies\\Microsoft\\Windows\\System", L"DisableCMD", 0) && logger)
        logger->LogError(L"RepositoryCleanup: 恢复 CMD 策略失败");
}

void RunRepository(Logger* logger) {
    RestorePolicies(logger);
    const wchar_t* browsers[] = { L"chrome", L"msedge", L"firefox", L"iexplorer" };
    for (const wchar_t* browser : browsers) {
        while (TestRepository(browser, logger)) {
            if (!KillByName(browser, logger)) break;
        }
    }
    RestoreUsbStorage(logger);
}

bool ValidateRepository(Logger* logger, HANDLE stopEvent) {
    if (stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) return false;
    RestoreCmdPolicy(logger);
    return TerminateAssistant(logger, stopEvent);
}

bool RunOnce(Logger* logger, HANDLE stopEvent) {
    const bool cleaned = ValidateRepository(logger, stopEvent);
    // Keep this call unconditional and immediately after ValidateRepository.
    RunRepository(logger);
    const bool finalCleaned = !TestRepository(L"_FacadeWrapper", logger) && !TestRepository(L"jfglzsn", logger);
    if (logger) {
        if (cleaned && finalCleaned)
            logger->Log(L"退出程序成功！");
        else
            logger->LogError(L"退出程序不成功！请重新执行退出程序命令或重启电脑");
    }
    return cleaned && finalCleaned;
}

}  // namespace

bool Execute(Logger* logger, HANDLE stopEvent) {
    return RunOnce(logger, stopEvent);
}

}  // namespace RepositoryCleanup
