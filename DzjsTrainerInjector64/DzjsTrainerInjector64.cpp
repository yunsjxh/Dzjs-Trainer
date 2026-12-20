// DzjsTrainerInjector64.exe - 64 位注入助手
//
// 主程序 DzjsTrainer.exe 是 32 位，无法对 64 位进程 CreateRemoteThread。
// 这个 x64 控制台程序只做一件事：在 64 位侧完成 LoadLibraryW / VUnloadAll /
// FreeLibrary 三个远程调用，退出码即结果（0 = 成功，其余为 Win32 错误码）。
//
// 用法:
//   DzjsTrainerInjector64.exe --pid 1234 --dll "C:\...\DzjsTrainerHooks64.dll"
//   DzjsTrainerInjector64.exe --pid 1234 --dll "C:\...\DzjsTrainerHooks64.dll" --unload
//
// 卸载顺序不能颠倒：hooks DLL 的 DllMain(DLL_PROCESS_DETACH) 不做清理，
// 直接 FreeLibrary 会把仍被 detour 引用的代码卸载掉，目标进程下次调用被钩
// API 就会跳到无效地址。必须先远程调用导出的 VUnloadAll() 禁用并排空钩子，
// 而且 VUnloadAll 返回"已排空"之后才允许 FreeLibrary。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <cwchar>
#include <cstdlib>

namespace {

constexpr DWORD kExitBadArguments = 20001;
constexpr DWORD kExitModuleNotFound = 20002;
constexpr DWORD kExitExportNotFound = 20003;
constexpr DWORD kExitTimeout = 20004;
constexpr DWORD kExitUnloadIncomplete = 20005;
constexpr DWORD kExitStaleModule = 20006;

// hooks DLL 的 VUnloadAll 返回值即远程线程退出码。只有看到这个标记才能
// 认为钩子真的停了、trampoline 可以释放。旧版本 DLL 是 void，读到的
// 是 0 或残留寄存器值，一律按「不确定」处理。
constexpr DWORD kHooksUnloadOk = 0x564F4B31;   // 'VOK1'

const wchar_t* FileNamePart(const wchar_t* path)
{
	const wchar_t* slash = wcsrchr(path, L'\\');
	const wchar_t* name = slash ? slash + 1 : path;
	const wchar_t* slash2 = wcsrchr(name, L'/');
	return slash2 ? slash2 + 1 : name;
}

HMODULE FindRemoteModule(DWORD pid, const wchar_t* moduleName)
{
	// 刚由远程 LoadLibrary 挂上的模块，PEB 模块链偶尔还没稳定下来（Toolhelp
	// 会返回 ERROR_BAD_LENGTH 或第一项就失败）。一次拿不到就当成「没加载」，
	// 会把成功的注入报成 ERROR_DLL_INIT_FAILED；这里重试几次再下结论。
	for (int attempt = 0; attempt < 10; ++attempt) {
		if (attempt > 0) Sleep(30);
		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
		if (snapshot == INVALID_HANDLE_VALUE) continue;
		MODULEENTRY32W entry = {};
		entry.dwSize = sizeof(entry);
		HMODULE result = nullptr;
		if (Module32FirstW(snapshot, &entry)) {
			do {
				if (_wcsicmp(entry.szModule, moduleName) == 0) { result = entry.hModule; break; }
			} while (Module32NextW(snapshot, &entry));
		}
		CloseHandle(snapshot);
		if (result) return result;
	}
	return nullptr;
}

// 用 DONT_RESOLVE_DLL_REFERENCES 把 DLL 当数据映射进来：不执行 DllMain、
// 不解析导入，但导出表可用。函数地址 - 模块基址 = RVA，可用于目标进程。
DWORD GetUnloadExportRva(const wchar_t* dllPath)
{
	HMODULE local = LoadLibraryExW(dllPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
	if (!local) return 0;
	const FARPROC proc = GetProcAddress(local, "VUnloadAll");
	const DWORD rva = proc ? static_cast<DWORD>(
		reinterpret_cast<const unsigned char*>(proc) - reinterpret_cast<const unsigned char*>(local)) : 0;
	FreeLibrary(local);
	return rva;
}

// 远程模块的 PE 时间戳。用途只有一个：确认内存里那份就是磁盘上这份。
// 不同构建的同名 DLL，同一个 RVA 上是完全不同的代码，远程调下去必崩。
DWORD RemotePeStamp(HANDLE process, HMODULE base)
{
	DWORD e_lfanew = 0;
	SIZE_T read = 0;
	if (!ReadProcessMemory(process, reinterpret_cast<BYTE*>(base) + 0x3C,
		&e_lfanew, sizeof(e_lfanew), &read) || read != sizeof(e_lfanew)) return 0;
	if (e_lfanew == 0 || e_lfanew > 0x1000) return 0;
	DWORD stamp = 0;
	if (!ReadProcessMemory(process, reinterpret_cast<BYTE*>(base) + e_lfanew + 8,
		&stamp, sizeof(stamp), &read) || read != sizeof(stamp)) return 0;
	return stamp;
}

DWORD LocalPeStamp(const wchar_t* path)
{
	if (!path || !*path) return 0;
	const HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return 0;
	DWORD stamp = 0;
	IMAGE_DOS_HEADER dos = {};
	DWORD read = 0;
	if (ReadFile(file, &dos, sizeof(dos), &read, nullptr) && read == sizeof(dos) &&
		dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew > 0 && dos.e_lfanew < 0x1000) {
		if (SetFilePointer(file, dos.e_lfanew + 8, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER)
			ReadFile(file, &stamp, sizeof(stamp), &read, nullptr);
	}
	CloseHandle(file);
	return stamp;
}

HANDLE OpenTarget(DWORD pid)
{
	return OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
		PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE, FALSE, pid);
}

DWORD DoInject(DWORD pid, const wchar_t* dllPath)
{
	if (GetFileAttributesW(dllPath) == INVALID_FILE_ATTRIBUTES) return ERROR_FILE_NOT_FOUND;
	HANDLE process = OpenTarget(pid);
	if (!process) return GetLastError();

	const SIZE_T bytes = (wcslen(dllPath) + 1) * sizeof(wchar_t);
	LPVOID remotePath = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!remotePath) { const DWORD error = GetLastError(); CloseHandle(process); return error; }
	SIZE_T written = 0;
	if (!WriteProcessMemory(process, remotePath, dllPath, bytes, &written) || written != bytes) {
		const DWORD error = GetLastError();
		VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
		CloseHandle(process);
		return error;
	}
	const auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
		GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
	if (!loadLibrary) { VirtualFreeEx(process, remotePath, 0, MEM_RELEASE); CloseHandle(process); return GetLastError(); }
	HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remotePath, 0, nullptr);
	if (!thread) {
		const DWORD error = GetLastError();
		VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
		CloseHandle(process);
		return error;
	}

	// 这里的等待结果必须看。WaitForSingleObject 超时之后线程还在跑，
	// GetExitCodeThread 拿到的是 STILL_ACTIVE(259) —— 非零，于是被当成
	// 「注入成功」，接着把 remotePath 释放掉。可 LoadLibraryW 正在读那块
	// 字符串，读到已释放的页要么 DllMain 拿到半个路径，要么直接崩宿主。
	const DWORD wait = WaitForSingleObject(thread, 30000);
	if (wait != WAIT_OBJECT_0) {
		// 那块路径内存故意不回收：线程随时可能还在读它。几十个字节换来
		// 一次不踩雷，进程退出时一起还给系统。
		CloseHandle(thread);
		CloseHandle(process);
		return kExitTimeout;
	}

	// 退出码是 LoadLibraryW 的返回值，但 GetExitCodeThread 只有 32 位：
	// x64 的 HMODULE 在高位，截断后可能正好是 0。以「目标进程的模块列表里
	// 有没有它」为准，这才是真正要问的问题。
	DWORD moduleResult = 0;
	GetExitCodeThread(thread, &moduleResult);
	CloseHandle(thread);
	VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
	CloseHandle(process);
	const bool loaded = FindRemoteModule(pid, FileNamePart(dllPath)) != nullptr;
	if (!loaded) return ERROR_DLL_INIT_FAILED;
	return ERROR_SUCCESS;
}

DWORD DoUnload(DWORD pid, const wchar_t* dllPath)
{
	const wchar_t* moduleName = FileNamePart(dllPath);
	const HMODULE remoteBase = FindRemoteModule(pid, moduleName);
	if (!remoteBase) return kExitModuleNotFound;
	const DWORD unloadRva = GetUnloadExportRva(dllPath);
	if (!unloadRva) return kExitExportNotFound;

	HANDLE process = OpenTarget(pid);
	if (!process) return GetLastError();

	// 内存里的那份和磁盘上的这份必须是同一个构建。RVA 是按磁盘文件的导出表
	// 算的，换过版本以后同一个偏移上是别人的代码，调下去就是给宿主换死法。
	const DWORD remoteStamp = RemotePeStamp(process, remoteBase);
	const DWORD diskStamp = LocalPeStamp(dllPath);
	if (remoteStamp && diskStamp && remoteStamp != diskStamp) {
		CloseHandle(process);
		return kExitStaleModule;
	}

	const auto unloadFn = reinterpret_cast<LPTHREAD_START_ROUTINE>(
		reinterpret_cast<unsigned char*>(remoteBase) + unloadRva);
	HANDLE thread = CreateRemoteThread(process, nullptr, 0, unloadFn, nullptr, 0, nullptr);
	if (!thread) { const DWORD error = GetLastError(); CloseHandle(process); return error; }

	// VUnloadAll 内部要等初始化线程、关消息线程、停后台线程，还要等 detour
	// 排空，各项超时加起来最坏 40 秒出头，给 45 秒。等不到就不往下走 ——
	// 后面那步是 FreeLibrary。
	const DWORD unloadWait = WaitForSingleObject(thread, 45000);
	if (unloadWait != WAIT_OBJECT_0) {
		CloseHandle(thread);
		CloseHandle(process);
		return kExitTimeout;
	}
	DWORD unloadCode = 0;
	const BOOL gotCode = GetExitCodeThread(thread, &unloadCode);
	CloseHandle(thread);
	if (!gotCode) { const DWORD error = GetLastError(); CloseHandle(process); return error; }
	if (unloadCode != kHooksUnloadOk) {
		// 0 通常意味着宿主里那份 DLL 是旧版本（VUnloadAll 还是 void），
		// 其他值说明它明确报告「钩子没排干净」。两种都不能 FreeLibrary。
		CloseHandle(process);
		return unloadCode == 0 ? kExitStaleModule : kExitUnloadIncomplete;
	}

	const auto freeLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
		GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "FreeLibrary"));
	thread = CreateRemoteThread(process, nullptr, 0, freeLibrary, remoteBase, 0, nullptr);
	if (!thread) { const DWORD error = GetLastError(); CloseHandle(process); return error; }
	const DWORD freeWait = WaitForSingleObject(thread, 15000);
	DWORD freeCode = 0;
	GetExitCodeThread(thread, &freeCode);
	CloseHandle(thread);
	CloseHandle(process);
	if (freeWait != WAIT_OBJECT_0) return kExitTimeout;
	return freeCode != 0 ? ERROR_SUCCESS : ERROR_MOD_NOT_FOUND;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
	DWORD pid = 0;
	const wchar_t* dllPath = nullptr;
	bool unload = false;
	for (int i = 1; i < argc; ++i) {
		if (_wcsicmp(argv[i], L"--pid") == 0 && i + 1 < argc) pid = static_cast<DWORD>(_wtol(argv[++i]));
		else if (_wcsicmp(argv[i], L"--dll") == 0 && i + 1 < argc) dllPath = argv[++i];
		else if (_wcsicmp(argv[i], L"--unload") == 0) unload = true;
	}
	if (pid == 0 || !dllPath || !*dllPath) return kExitBadArguments;
	return unload ? DoUnload(pid, dllPath) : DoInject(pid, dllPath);
}
