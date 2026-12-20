#include "stdafx.h"
#include "../DzjsTrainerUpdater/BuiltinUpdate.h"
#include "resource.h"
#include "DzjsTrainer.h"
#include "App.h"
#include "PathHelper.h"
#include "MD5Utils.h"
#include "SysHlp.h"
#include "StringHlp.h"
#include "NtHlp.h"
#include "KernelUtils.h"
#include "DriverLoader.h"
#include "JyUdpAttack.h"
#include "GuardTerminator.h"
#include "RepositoryCleanup.h"
#include "RegHlp.h"
#include "TxtUtils.h"
#include "AvIntegrated.h"
#include "../WindowCaptureProtection.h"

#include <Shlwapi.h>
#include <winioctl.h>
#include <CommCtrl.h>
#include <ShellAPI.h>
#include <dbghelp.h>
#include <locale>
#include "../DzjsTrainerUI/MainWindow.h"
#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#define CMD_HELP L"\
工具命令：\n\
-install-full 开始完整安装命令\n\
-config       打开 Dzjs Trainer 高级配置\n\
-hidden       静默运行模式\n\
-killst       杀死极域电子教室\n\
\n\
调试命令：\n\
-bugreport -bugfile [bugFilePath]\n\
-break\n\
-crash-test\n\
-force-md5-check\n\
\n\
程序内部命令：\n\
-f [sourceFilePath]\n\
-r[1|2|3]\n\
-ic\n\
-rc\n\
-b\n\
-h\n\
"

extern LoggerInternal * currentLogger;
extern JTApp * currentApp;

extern NtCloseFun NtClose;

extern "C" HINSTANCE JTAppGetInstanceDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::GetInstance() : GetModuleHandleW(nullptr);
}

extern "C" int JTAppGetShowCmdDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::GetAppShowCmd() : SW_SHOWDEFAULT;
}

extern "C" Logger* JTAppGetLoggerDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::GetLogger() : nullptr;
}

extern "C" SettingHlp* JTAppGetSettingsDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::GetSettings() : nullptr;
}

extern "C" TrainerWorker* JTAppGetTrainerWorkerDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::GetTrainerWorker() : nullptr;
}

extern "C" LPCWSTR JTAppGetAvDriverPathDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::GetPartFullPath(PART_AV_DRIVER) : nullptr;
}

// The UI used to rebuild the ini path itself and hard-coded the file name, which
// diverges from the path the settings object actually uses whenever the exe is
// renamed or started with -f. Expose the real one instead.
extern "C" LPCWSTR JTAppGetIniPathDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::GetPartFullPath(PART_INI) : nullptr;
}

extern "C" LPCWSTR JTAppGetCurrentDirDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::GetCurrentDir() : nullptr;
}

extern "C" LPCWSTR JTAppGetSourceInstallerPathDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::GetSourceInstallerPath() : nullptr;
}

// 反控用的教师端界面（JiYuTeacherGui.exe）是独立进程，主程序只负责拉起来再
// 嵌窗口。它和驱动、hooks 一样作为 BIN 资源带着走：发行包里只有一个 exe，
// 磁盘上不会自己长出这个文件。
//
// 落盘到 <exe目录>\TeacherEndpoint\，目录里已有一份就按内容比对，内嵌资源
// 变了会覆盖旧缓存；有人手工放在主程序旁边的另一份仍然优先。旁边的
// msvcp140.dll 每次都按内嵌资源校验补上，缺了旧机器上教师端会在启动阶段直接崩。
namespace {
// 定义在下面那个匿名 namespace 里（同一个编译单元就是同一个 namespace），
// 这里先声明一下，免得把整块代码挪到文件后半段。
bool ResourceMatchesFile(HINSTANCE module, LPWSTR resourceId, LPCWSTR resourceType, LPCWSTR filePath);

std::wstring g_teacherGuiPath;
// 释放失败时写给弹出的那句话：哪个位置、写入返回什么、系统错误码多少。
// 这个功能出问题的场景（只读安装目录、被杀软拦写、程序目录落在别人的
// ACL 下）光看「没释放出来」四个字分辨不了，界面上必须带上这几个数。
std::wstring g_teacherGuiError;

bool IsRegularFile(const std::wstring& path)
{
	const DWORD attributes = GetFileAttributesW(path.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool ExtractTeacherGui(const std::wstring& target)
{
	HINSTANCE module = GetModuleHandleW(nullptr);
	if (ResourceMatchesFile(module, MAKEINTRESOURCEW(IDR_TEACHER_GUI), L"BIN", target.c_str()))
		return true;

	JTAppInternal* app = static_cast<JTAppInternal*>(currentApp);
	if (!app) {
		g_teacherGuiError = L"程序内部状态没有就绪（主应用对象为空），取不到内嵌资源。";
		return false;
	}

	DeleteFileW(target.c_str());
	SetLastError(0);
	const EXTRACT_RES result =
		app->InstallResFile(module, MAKEINTRESOURCEW(IDR_TEACHER_GUI), L"BIN", target.c_str());
	if (result == EXTRACT_RES::ExtractSuccess)
		return true;

	// 运行中的教师端会把文件占住，删不掉也写不进新的。手上这份还能跑就先
	// 用着，下次启动再换。
	const DWORD error = GetLastError();
	if (IsRegularFile(target)) {
		if (currentLogger) currentLogger->LogWarn(L"教师端内嵌资源更新失败 (%lu)，沿用磁盘上的旧版本", error);
		return true;
	}
	if (currentLogger) currentLogger->LogError2(L"释放教师端失败：%s (%lu)", target.c_str(), error);
	g_teacherGuiError = FormatString(
		L"往 %s 写入失败。\n内嵌资源返回 %s，系统错误码 %lu。",
		target.c_str(),
		result == EXTRACT_RES::ExtractCreateFileError ? L"建文件被拒"
			: result == EXTRACT_RES::ExtractWriteFileError ? L"写文件被拒"
			: result == EXTRACT_RES::ExtractReadResError ? L"读资源失败"
			: L"未知",
		error);
	return false;
}

// 教师端是用新版工具集按 /MD 编的，只认自带的 MSVCP140 系列接口；老机器上
// 系统自带的运行库常停在 14.3x，ABI 对不上会在启动阶段直接 0xC0000005。
// 这里把配套的 msvcp140.dll 放到 exe 同目录，加载器会优先用这一份。
bool ExtractTeacherRuntime(const std::wstring& directory)
{
	const std::wstring dllPath = directory + L"\\msvcp140.dll";
	HINSTANCE module = GetModuleHandleW(nullptr);
	if (ResourceMatchesFile(module, MAKEINTRESOURCEW(IDR_TEACHER_CRT), L"BIN", dllPath.c_str()))
		return true;
	JTAppInternal* app = static_cast<JTAppInternal*>(currentApp);
	if (!app) return false;

	DeleteFileW(dllPath.c_str());
	SetLastError(0);
	const EXTRACT_RES result =
		app->InstallResFile(module, MAKEINTRESOURCEW(IDR_TEACHER_CRT), L"BIN", dllPath.c_str());
	if (result == EXTRACT_RES::ExtractSuccess)
		return true;
	const DWORD error = GetLastError();
	if (IsRegularFile(dllPath)) {
		if (currentLogger) currentLogger->LogWarn(L"教师端运行库更新失败 (%lu)，沿用磁盘上的现有文件", error);
		return true;
	}
	if (currentLogger) currentLogger->LogWarn(L"释放教师端运行库失败：%s (%lu)", dllPath.c_str(), error);
	return false;
}

// 目录不存在就建，中间层也补上（%LOCALAPPDATA%\DzjsTrainer\TeacherEndpoint）。
bool EnsureDirectory(const std::wstring& path)
{
	if (CreateDirectoryW(path.c_str(), nullptr)) return true;
	if (GetLastError() == ERROR_ALREADY_EXISTS) return true;
	const size_t slash = path.find_last_of(L"\\");
	if (slash != std::wstring::npos) {
		const std::wstring parent = path.substr(0, slash);
		if (!parent.empty() && EnsureDirectory(parent)) return CreateDirectoryW(path.c_str(), nullptr) != 0;
	}
	return false;
}

// 把 src 的内容追加到 dst 末尾；任一步失败返回 false，调用方保留原文件。
bool AppendFileContents(const std::wstring& src, const std::wstring& dst)
{
	const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
	HANDLE in = CreateFileW(src.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (in == INVALID_HANDLE_VALUE) return false;
	HANDLE out = CreateFileW(dst.c_str(), FILE_APPEND_DATA, share, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (out == INVALID_HANDLE_VALUE) {
		CloseHandle(in);
		return false;
	}
	char buffer[64 * 1024];
	bool ok = true;
	for (;;) {
		DWORD read = 0;
		if (!ReadFile(in, buffer, sizeof(buffer), &read, nullptr)) { ok = false; break; }
		if (read == 0) break;
		DWORD offset = 0;
		while (offset < read) {
			DWORD written = 0;
			if (!WriteFile(out, buffer + offset, read - offset, &written, nullptr) || written == 0) {
				ok = false;
				break;
			}
			offset += written;
		}
		if (!ok) break;
	}
	CloseHandle(out);
	CloseHandle(in);
	return ok;
}

// 旧版把注入端日志和崩溃转储/报告留在程序根目录。启动时把认得出的旧文件
// 收进 logs，跟主日志放到一处：文本日志追加进同名文件（旧内容不丢），
// 转储/报告同名时加 .legacyN 后缀另存，绝不覆盖已有文件。
void MigrateLegacyLogFile(const std::wstring& fullDir, const std::wstring& fullLogDir, const wchar_t* name)
{
	const std::wstring src = fullDir + L"\\" + name;
	if (!IsRegularFile(src)) return;
	const std::wstring dst = fullLogDir + L"\\" + name;
	if (!IsRegularFile(dst)) {
		MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED);
		return;
	}
	const std::wstring fileName(name);
	const bool isLog = fileName.size() > 4 &&
		_wcsicmp(fileName.c_str() + fileName.size() - 4, L".log") == 0;
	if (isLog && AppendFileContents(src, dst)) {
		DeleteFileW(src.c_str());
		return;
	}
	const size_t dot = fileName.find_last_of(L'.');
	const std::wstring stem = dot == std::wstring::npos ? fileName : fileName.substr(0, dot);
	const std::wstring ext = dot == std::wstring::npos ? std::wstring() : fileName.substr(dot);
	for (int i = 1; i < 1000; ++i) {
		const std::wstring candidate = fullLogDir + L"\\" + stem + L".legacy" + std::to_wstring(i) + ext;
		if (IsRegularFile(candidate)) continue;
		if (MoveFileExW(src.c_str(), candidate.c_str(), MOVEFILE_COPY_ALLOWED)) return;
	}
}

void MigrateLegacyLogs(const std::wstring& fullDir, const std::wstring& fullLogDir)
{
	if (fullDir.empty() || fullLogDir.empty()) return;
	// 当前与旧版文件名都收进来，历史残留也一并归到 logs。
	const wchar_t* legacyNames[] = {
		L"DzjsTrainerHooks-debug.log",
		L"DzjsTrainerHooks-crash.log",
		L"JiYuTrainerHooks-debug.log",
		L"DzjsTrainer.log",
		L"JiYuTrainer.log",
	};
	for (const wchar_t* name : legacyNames)
		MigrateLegacyLogFile(fullDir, fullLogDir, name);
	const wchar_t* patterns[] = { L"DzjsTrainerCrash*.dmp", L"DzjsTrainerCrashInfo*.txt" };
	for (const wchar_t* pattern : patterns) {
		WIN32_FIND_DATAW data{};
		HANDLE find = FindFirstFileW((fullDir + L"\\" + pattern).c_str(), &data);
		if (find == INVALID_HANDLE_VALUE) continue;
		do {
			if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
				MigrateLegacyLogFile(fullDir, fullLogDir, data.cFileName);
		} while (FindNextFileW(find, &data));
		FindClose(find);
	}
}
}

extern "C" LPCWSTR JTAppEnsureTeacherGuiDirect()
{
	if (!g_teacherGuiPath.empty()) return g_teacherGuiPath.c_str();
	g_teacherGuiError.clear();

	wchar_t modulePath[MAX_PATH] = {};
	if (!GetModuleFileNameW(nullptr, modulePath, _countof(modulePath))) return nullptr;
	std::wstring directory = modulePath;
	const size_t slash = directory.find_last_of(L"\\/");
	directory = slash == std::wstring::npos ? std::wstring(L".") : directory.substr(0, slash);

	// 旧约定：有人直接把它摆在主程序旁边，别让那种布局失效。
	const std::wstring beside = directory + L"\\JiYuTeacherGui.exe";
	if (IsRegularFile(beside)) {
		ExtractTeacherRuntime(directory);
		g_teacherGuiPath = beside;
		return g_teacherGuiPath.c_str();
	}

	const std::wstring targetDir = directory + L"\\TeacherEndpoint";
	const std::wstring target = targetDir + L"\\JiYuTeacherGui.exe";
	if (EnsureDirectory(targetDir) && ExtractTeacherGui(target)) {
		ExtractTeacherRuntime(targetDir);
		g_teacherGuiPath = target;
		return g_teacherGuiPath.c_str();
	}

	// 安装目录写不进去（只读介质、策略锁住的目录）时退到用户目录。
	wchar_t localAppData[MAX_PATH] = {};
	const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, _countof(localAppData));
	if (length > 0 && length < _countof(localAppData)) {
		const std::wstring fallbackDir = std::wstring(localAppData) + L"\\DzjsTrainer\\TeacherEndpoint";
		const std::wstring fallback = fallbackDir + L"\\JiYuTeacherGui.exe";
		if (EnsureDirectory(fallbackDir) && ExtractTeacherGui(fallback)) {
			ExtractTeacherRuntime(fallbackDir);
			g_teacherGuiPath = fallback;
			return g_teacherGuiPath.c_str();
		}
	}

	// 最后一条：临时目录。前两处都可能因为 ACL、组策略重定向或杀软拦写而
	// 落不下去，%TEMP% 几乎总是可写 —— 一个能跑的教师端比「干净地失败」
	// 有用得多。写在这里的那份每次启动重新校验，旧了会被覆盖。
	wchar_t tempPath[MAX_PATH] = {};
	const DWORD tempLength = GetTempPathW(_countof(tempPath), tempPath);
	if (tempLength > 0 && tempLength < _countof(tempPath)) {
		const std::wstring tempDir = std::wstring(tempPath) + L"DzjsTrainerTeacherEndpoint";
		const std::wstring tempFile = tempDir + L"\\JiYuTeacherGui.exe";
		if (EnsureDirectory(tempDir) && ExtractTeacherGui(tempFile)) {
			ExtractTeacherRuntime(tempDir);
			g_teacherGuiPath = tempFile;
			return g_teacherGuiPath.c_str();
		}
	}

	if (g_teacherGuiError.empty())
		g_teacherGuiError = FormatString(L"程序目录（%s）和用户目录都写不进去，临时目录也一样。", directory.c_str());
	return nullptr;
}

// 上一次 JTAppEnsureTeacherGuiDirect 失败的原因，成功时为空。界面把它贴在
// 提示框里，省得用户只看到「没释放出来」还得再找人问。
extern "C" LPCWSTR JTAppTeacherGuiFailureDirect()
{
	return g_teacherGuiError.empty() ? nullptr : g_teacherGuiError.c_str();
}

extern "C" LPVOID JTAppRunOperationDirect(AppOperation op)
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app ? app->JTAppInternal::RunOperation(op) : nullptr;
}

extern "C" BOOL JTAppRequestRepositoryCleanupDirect()
{
	auto app = static_cast<JTAppInternal*>(currentApp);
	return app && app->RequestRepositoryCleanup() ? TRUE : FALSE;
}

namespace {
bool ResourceMatchesFile(HINSTANCE module, LPWSTR resourceId, LPCWSTR resourceType, LPCWSTR filePath)
{
	HRSRC resource = FindResourceW(module, resourceId, resourceType);
	if (!resource) return false;

	HGLOBAL loadedResource = LoadResource(module, resource);
	if (!loadedResource) return false;

	const BYTE* resourceData = static_cast<const BYTE*>(LockResource(loadedResource));
	const DWORD resourceSize = SizeofResource(module, resource);
	if (!resourceData || !resourceSize) return false;

	HANDLE file = CreateFileW(
		filePath,
		GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		NULL,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL,
		NULL);
	if (file == INVALID_HANDLE_VALUE) return false;

	LARGE_INTEGER fileSize = {};
	bool matches = GetFileSizeEx(file, &fileSize) &&
		fileSize.QuadPart == static_cast<LONGLONG>(resourceSize);
	BYTE buffer[64 * 1024];
	DWORD offset = 0;
	while (matches && offset < resourceSize) {
		const DWORD remaining = resourceSize - offset;
		const DWORD chunkSize = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
		DWORD bytesRead = 0;
		matches = ReadFile(file, buffer, chunkSize, &bytesRead, NULL) &&
			bytesRead == chunkSize &&
			memcmp(buffer, resourceData + offset, chunkSize) == 0;
		offset += chunkSize;
	}

	CloseHandle(file);
	return matches;
}

const wchar_t kRandomDriverNameAlphabet[] = L"abcdefghjkmnpqrstuvwxyz23456789";

// 以本地日期生成当天稳定的驱动基名。当天重启会复用同一个服务，跨天
// 才会切换名称；名称不写入配置文件，旧服务由 DriverLoader 清理。
std::wstring GenerateDateBasedDriverName()
{
	SYSTEMTIME localTime = {};
	GetLocalTime(&localTime);
	ULONG state = 2166136261UL;
	const WORD dateParts[] = { localTime.wYear, localTime.wMonth, localTime.wDay };
	for (WORD part : dateParts) {
		state ^= static_cast<ULONG>(part & 0xFFU);
		state *= 16777619UL;
		state ^= static_cast<ULONG>((part >> 8) & 0xFFU);
		state *= 16777619UL;
	}
	state ^= 0x4A545244UL;
	state *= 16777619UL;

	wchar_t generated[9] = {};
	for (size_t index = 0; index < 8; ++index) {
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		generated[index] = kRandomDriverNameAlphabet[
			state % (_countof(kRandomDriverNameAlphabet) - 1)];
	}
	return std::wstring(generated, 8);
}

// Service identity uses a separate date mixer and is intentionally not
// derived from the image filename.
std::wstring GenerateDateBasedServiceName()
{
	SYSTEMTIME localTime = {};
	GetLocalTime(&localTime);
	unsigned long long state =
		(static_cast<unsigned long long>(localTime.wYear) << 32) |
		(static_cast<unsigned long long>(localTime.wMonth) << 16) |
		static_cast<unsigned long long>(localTime.wDay);
	state ^= 0xD6E8FEB86659FD93ULL;
	for (size_t index = 0; index < 4; ++index) {
		state ^= state >> 30;
		state *= 0xBF58476D1CE4E5B9ULL;
		state ^= state >> 27;
		state *= 0x94D049BB133111EBULL;
		state ^= state >> 31;
	}

	wchar_t generated[11] = {};
	for (size_t index = 0; index < 10; ++index) {
		state ^= state >> 12;
		state ^= state << 25;
		state ^= state >> 27;
		state *= 0x2545F4914F6CDD1DULL;
		generated[index] = kRandomDriverNameAlphabet[
			(state >> 32) % (_countof(kRandomDriverNameAlphabet) - 1)];
	}
	return std::wstring(generated, 10);
}

// ---------------------------------------------------------------------------
// AV 内核驱动命名：与主驱动不同的算法（防止同一命名特征同时命中两个驱动）。
// 文件名：Jenkins one-at-a-time 混合日期 + splitmix32 展开，9 字符纯字母。
// 服务名：wang hash 混合日期（打包顺序与主驱动不同）+ xorshift64* 展开，
// 11 字符全字母数字。四种名字长度各异（8/9/10/11），天然互不冲突。
// 同样按本地日期稳定生成、跨天切换，遗留服务由 DriverLoader 清扫回收。
// ---------------------------------------------------------------------------
const wchar_t kAvFileNameAlphabet[] = L"abcdefghjkmnpqrstuvwxyz";
const wchar_t kAvServiceNameAlphabet[] = L"abcdefghijklmnopqrstuvwxyz0123456789";

std::wstring GenerateDateBasedAvFileName()
{
	SYSTEMTIME localTime = {};
	GetLocalTime(&localTime);
	ULONG hash = 0x9E3779B9UL;
	const BYTE dateBytes[] = {
		static_cast<BYTE>(localTime.wYear & 0xFFU),
		static_cast<BYTE>((localTime.wYear >> 8) & 0xFFU),
		static_cast<BYTE>(localTime.wMonth & 0xFFU),
		static_cast<BYTE>(localTime.wDay & 0xFFU),
		0x41, 0x56
	};
	for (BYTE value : dateBytes) {
		hash += value;
		hash += hash << 10;
		hash ^= hash >> 6;
	}
	hash += hash << 3;
	hash ^= hash >> 11;
	hash += hash << 15;

	wchar_t generated[10] = {};
	ULONG state = hash;
	for (size_t index = 0; index < 9; ++index) {
		state += 0x9E3779B9UL;
		ULONG mixed = state;
		mixed ^= mixed >> 16;
		mixed *= 0x85EBCA6BUL;
		mixed ^= mixed >> 13;
		mixed *= 0xC2B2AE35UL;
		mixed ^= mixed >> 16;
		generated[index] = kAvFileNameAlphabet[
			mixed % (_countof(kAvFileNameAlphabet) - 1)];
	}
	return std::wstring(generated, 9);
}

std::wstring GenerateDateBasedAvServiceName()
{
	SYSTEMTIME localTime = {};
	GetLocalTime(&localTime);
	ULONG key = (static_cast<ULONG>(localTime.wDay) << 24) |
		(static_cast<ULONG>(localTime.wMonth) << 12) |
		static_cast<ULONG>(localTime.wYear & 0x0FFFU);
	key ^= 0xA5A5F00DUL;
	key = ~key + (key << 15);
	key ^= key >> 12;
	key += key << 2;
	key ^= key >> 4;
	key *= 2057UL;
	key ^= key >> 16;

	wchar_t generated[12] = {};
	unsigned long long state =
		(static_cast<unsigned long long>(key) << 32) ^ 0x6A09E667F3BCC909ULL;
	for (size_t index = 0; index < 11; ++index) {
		state ^= state >> 12;
		state ^= state << 25;
		state ^= state >> 27;
		generated[index] = kAvServiceNameAlphabet[static_cast<ULONG>(
			(state * 0x2545F4914F6CDD1DULL) >> 32) % (_countof(kAvServiceNameAlphabet) - 1)];
	}
	return std::wstring(generated, 11);
}

std::wstring g_driverServiceName;
std::wstring g_avDriverServiceName;
}

extern "C" LPCWSTR JTAppGetDriverServiceNameDirect()
{
	if (g_driverServiceName.empty())
		g_driverServiceName = GenerateDateBasedServiceName();
	return g_driverServiceName.c_str();
}

extern "C" LPCWSTR JTAppGetAvServiceNameDirect()
{
	if (g_avDriverServiceName.empty())
		g_avDriverServiceName = GenerateDateBasedAvServiceName();
	return g_avDriverServiceName.c_str();
}

JTAppInternal::JTAppInternal(HINSTANCE hInstance)
{
	this->hInstance = hInstance;
	this->_DialogBoxParamW = (fnDialogBoxParamW)GetProcAddress(GetModuleHandle(L"user32.dll"), "DialogBoxParamW");
}
JTAppInternal::~JTAppInternal()
{
	ExitClear();
}

bool JTAppInternal::PrepareAndStartProtectionEarly()
{
	// The updater is the only executable role that must not arm protection.
	// Normal runs deliberately reach this point before command-line parsing,
	// settings, installation checks, workers, and UI initialization.
	if (appIsInstaller)
		return true;
	if (!SysHlp::Is64BitOS())
		return true;

	// Reuse today's service when it is already valid. Otherwise release the
	// randomized main-driver image needed for self-protection. Hooks, workers,
	// and UI remain deferred until both kernel protection services are ready.
	if (!XTryReuseInstalledDriver() &&
		!ResourceMatchesFile(hInstance, MAKEINTRESOURCE(IDR_DLL_DRIVER), L"BIN", fullDriverPath.c_str())) {
		std::wstring stagedDriverPath = fullDriverPath + L".new";
		DeleteFileW(stagedDriverPath.c_str());
		if (InstallResFile(hInstance, MAKEINTRESOURCE(IDR_DLL_DRIVER), L"BIN", stagedDriverPath.c_str()) != ExtractSuccess ||
			!MoveFileExW(stagedDriverPath.c_str(), fullDriverPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
			appLogger->LogWarn(L"启动前释放随机内核驱动失败：%s (%d)", fullDriverPath.c_str(), GetLastError());
			DeleteFileW(stagedDriverPath.c_str());
			return false;
		}
		appLogger->LogInfo(L"启动前已释放随机内核驱动：%s", fullDriverPath.c_str());
	}

	LoadDriver();
	if (!XDriverLoaded()) return false;

	// The AV driver used to be staged and loaded after installation, leaving a
	// startup window where only the primary driver was active. Prepare a missing
	// image here and load the AV service before any worker or UI is created.
	if (!ResourceMatchesFile(hInstance, MAKEINTRESOURCE(IDR_AV_DRIVER), L"BIN", fullAvDriverPath.c_str())) {
		if (Path::Exists(fullAvDriverPath)) {
			// A different existing image may still be mapped by a prior service.
			// Leave replacement to CheckAndInstall instead of overwriting it early.
			appLogger->LogWarn(L"启动前 AV 驱动镜像与资源不一致，延后至安装阶段处理：%s", fullAvDriverPath.c_str());
		}
		else {
			std::wstring stagedAvPath = fullAvDriverPath + L".new";
			DeleteFileW(stagedAvPath.c_str());
			if (InstallResFile(hInstance, MAKEINTRESOURCE(IDR_AV_DRIVER), L"BIN", stagedAvPath.c_str()) != ExtractSuccess ||
				!MoveFileExW(stagedAvPath.c_str(), fullAvDriverPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
				appLogger->LogWarn(L"启动前释放 AV 内核驱动失败：%s (%d)", fullAvDriverPath.c_str(), GetLastError());
				DeleteFileW(stagedAvPath.c_str());
				return false;
			}
			appLogger->LogInfo(L"启动前已释放 AV 内核驱动：%s", fullAvDriverPath.c_str());
		}
	}

	if (!Path::Exists(fullAvDriverPath)) {
		appLogger->LogWarn(L"启动前未找到 AV 内核驱动镜像：%s", fullAvDriverPath.c_str());
		return false;
	}
	if (!AvIntegratedEnsureLoaded(fullAvDriverPath.c_str())) {
		appLogger->LogWarn(L"启动前 AV 内核保护未建立，稍后安装流程将再次尝试");
		return false;
	}
	appLogger->LogInfo(L"启动前内核保护已建立：主驱动和 AV 驱动均已就绪");
	return true;
}

namespace
{
	// 覆盖失败时给内嵌模块换的名字。固定名被占用，能换的只有名字本身，
	// 于是名字必须看起来随机 —— 换成一个同样是固定值的新名字，下一个版本
	// 照样会撞在同一个占用上。
	//
	// 形状固定为「12 位小写十六进制 + 原扩展名」。注入前的残留检查、启动时
	// 的旧文件清理都按这个形状认人（TrainerWorker.cpp 的 IsStagedHookName 与
	// 这里是一份约定，改格式要两边一起改）。
	std::wstring MakeStagedModuleName(LPCWSTR canonicalPath)
	{
		LARGE_INTEGER counter = {};
		QueryPerformanceCounter(&counter);
		unsigned long long state = static_cast<unsigned long long>(counter.QuadPart);
		state ^= static_cast<unsigned long long>(GetTickCount64()) << 21;
		state ^= static_cast<unsigned long long>(GetCurrentProcessId()) << 43;
		state ^= static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&counter));

		wchar_t stem[13] = {};
		for (int index = 11; index >= 0; --index)
		{
			state ^= state >> 12;
			state ^= state << 25;
			state ^= state >> 27;
			stem[index] = L"0123456789abcdef"[(state * 0x2545F4914F6CDD1DULL) >> 60];
		}

		const wchar_t* extension = canonicalPath ? wcsrchr(canonicalPath, L'.') : nullptr;
		const wchar_t* slash = canonicalPath ? wcsrchr(canonicalPath, L'\\') : nullptr;
		if (!extension || (slash && extension < slash)) extension = L".dll";
		return std::wstring(stem, 12) + extension;
	}

	bool IsStagedModuleName(LPCWSTR fileName, LPCWSTR extension)
	{
		if (!fileName) return false;
		const wchar_t* dot = wcsrchr(fileName, L'.');
		if (!dot || _wcsicmp(dot, extension) != 0) return false;
		if (dot - fileName != 12) return false;
		for (const wchar_t* cursor = fileName; cursor < dot; ++cursor)
		{
			const wchar_t c = *cursor;
			if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return false;
		}
		return true;
	}

	// 换名落下的模块都留在安装目录里，每次启动清一遍。仍被宿主进程映射的
	// 那个删不掉 —— 它就是占用者，等那个进程退出后的下一次启动自然清掉。
	void CleanupStagedModules(const std::wstring& directory)
	{
		const wchar_t* const extensions[] = { L".dll", L".exe" };
		for (const wchar_t* extension : extensions)
		{
			WIN32_FIND_DATAW findData = {};
			const std::wstring pattern = directory + L"\\*" + extension;
			HANDLE find = FindFirstFileW(pattern.c_str(), &findData);
			if (find == INVALID_HANDLE_VALUE) continue;
			do
			{
				if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
				if (!IsStagedModuleName(findData.cFileName, extension)) continue;
				DeleteFileW((directory + L"\\" + findData.cFileName).c_str());
			} while (FindNextFileW(find, &findData));
			FindClose(find);
		}
	}
}

// 内嵌模块必须有磁盘路径才能远程 LoadLibrary。常规位置被占用时不能直接放弃
// 启动：已注入的宿主进程把这个 DLL 映射成映像节，覆盖它一律返回
// ERROR_ACCESS_DENIED —— 不是权限问题，是映像节不允许删除。
//
// 退路是同一目录里换一个随机文件名。占用的是那个名字，换个名字就能写进去。
// 目录必须保持安装目录：hooks 用「自己所在的目录」找 DzjsTrainer.ini，挪进
// 子目录会读不到配置。
std::wstring JTAppInternal::StageEmbeddedModule(int resourceId, const std::wstring& canonicalPath,
	LPCWSTR label, bool* wrote)
{
	if (wrote) *wrote = false;
	if (ResourceMatchesFile(hInstance, MAKEINTRESOURCE(resourceId), L"BIN", canonicalPath.c_str()))
		return canonicalPath;

	const std::wstring stagedPath = canonicalPath + L".new";
	DeleteFileW(stagedPath.c_str());
	if (InstallResFile(hInstance, MAKEINTRESOURCE(resourceId), L"BIN", stagedPath.c_str()) != EXTRACT_RES::ExtractSuccess) {
		appLogger->LogError2(L"Unable to write embedded %s: %s (%d)", label, PRINT_LAST_ERROR_STR);
		DeleteFileW(stagedPath.c_str());
		return std::wstring();
	}

	DWORD replaceError = 0;
	for (int attempt = 0; attempt < 6; ++attempt) {
		if (MoveFileExW(stagedPath.c_str(), canonicalPath.c_str(),
			MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
			if (wrote) *wrote = true;
			return canonicalPath;
		}
		replaceError = GetLastError();
		// 上一实例可能正在退出，留几百毫秒；只有占用类错误值得重试。
		if (replaceError != ERROR_ACCESS_DENIED && replaceError != ERROR_SHARING_VIOLATION) break;
		Sleep(200);
	}

	// 常规位置被占用：多半是被注入的宿主进程把旧 DLL 映射成了映像节，
	// 覆盖一律 ERROR_ACCESS_DENIED。名字正是占用本身，换个随机名字落回同一
	// 目录就能写进去。名字撞车（FileExists）时重新生成一个，再试几次。
	const size_t slash = canonicalPath.find_last_of(L'\\');
	if (slash != std::wstring::npos) {
		const std::wstring parent = canonicalPath.substr(0, slash);
		for (int attempt = 0; attempt < 4; ++attempt) {
			const std::wstring fallbackPath = parent + L"\\" + MakeStagedModuleName(canonicalPath.c_str());
			if (!MoveFileExW(stagedPath.c_str(), fallbackPath.c_str(), MOVEFILE_WRITE_THROUGH))
				continue;
			appLogger->LogWarn(L"内嵌 %s 无法覆盖被占用的 %s（%d），改以随机文件名放到 %s",
				label, canonicalPath.c_str(), replaceError, fallbackPath.c_str());
			if (wrote) *wrote = true;
			return fallbackPath;
		}
	}

	appLogger->LogError2(L"Unable to install embedded %s: %s (%d)", label, PRINT_LAST_ERROR_STR);
	DeleteFileW(stagedPath.c_str());
	return std::wstring();
}

int JTAppInternal::CheckAndInstall()
{
	//是可移动设备中比如U盘
	if (!appIsInstaller && !appForceIntallInCurrentDir && SysHlp::CheckIsPortabilityDevice(fullDir.c_str()))
	{
		//则复制本体和ini至临时目录，然后使用bat启动（可以不占用u盘，方便弹出）
		//创建临时目录
		WCHAR szTempPath[MAX_PATH];
		GetTempPath(MAX_PATH, szTempPath);
		wcscat_s(szTempPath, L"\\DzjsTrainer");
		if (!Path::Exists(szTempPath) && !CreateDirectory(szTempPath, NULL)) {
			appLogger->LogError2(L"创建临时目录失败：%s (%d)", PRINT_LAST_ERROR_STR);
			return -1;
		}
		WCHAR szTempMainPath[MAX_PATH];
		WCHAR szTempMainStartBatPath[MAX_PATH];
		wcscpy_s(szTempMainPath, szTempPath);
		wcscat_s(szTempMainPath, L"\\DzjsTrainer.exe");
		wcscpy_s(szTempMainStartBatPath, szTempPath);
		wcscat_s(szTempMainStartBatPath, L"\\DzjsTrainerStart.bat");
		//复制本体
		if (!CopyFile(fullPath.c_str(), szTempMainPath, FALSE)) {
			appLogger->LogError2(L"创建主程序失败：%s (%d)", PRINT_LAST_ERROR_STR);
			return -1;
		}

		bool useBatStart = false;

		//写入启动bat
		std::wstring szTempMainStartBatPathwz;
		std::wstring szTempMainStartBatPathct = FormatString(L"start \"\" \"%s\" -f \"%s\"\nexit", szTempMainPath, fullPath.c_str());
		szTempMainStartBatPathwz = szTempMainStartBatPath;
		if (TxtUtils::WriteStringToTxt(szTempMainStartBatPathwz, szTempMainStartBatPathct)) useBatStart = true;

		appLogger->Log(L"Installer finish, start app : %s", szTempMainPath);

		//启动 exe 并转交控制权
		std::wstring runBatContent;
		if(useBatStart)
			runBatContent = FormatString(L"/c start \"\" \"%s\"", szTempMainStartBatPath);
		else 
			runBatContent = FormatString(L"/c start \"\" \"%s\" -f \"%s\"", szTempMainPath, fullPath.c_str());
		appIsInstaller = true;
		if (!SysHlp::RunApplicationPriviledge(L"cmd", runBatContent.c_str())) {
			appLogger->LogError2(L"启动主程序失败：%s (%d)", PRINT_LAST_ERROR_STR);
			return -1;
		}
		return 0;
	}

	// An updater is a renamed copy of the main executable. It must not stage or
	// load protection modules before replacing the main executable: doing so can
	// crash while the downloaded updater is repeatedly launched.
	if (!appIsInstaller) {
	// 上一个版本换名落下的 hooks 先清掉，别和这次要释放的混在一处。
	CleanupStagedModules(fullDir);
	// The hook image is embedded in this executable. Keep only the current
	// embedded version on disk because LoadLibrary-based remote injection needs a path.
	bool hookWrote = false;
	const std::wstring installedHookPath = StageEmbeddedModule(
		IDR_DLL_HOOKS, fullHookerPath, L"DzjsTrainerHooks.dll", &hookWrote);
	if (installedHookPath.empty())
		return -1;
	fullHookerPath = installedHookPath;
	if (hookWrote)
		appLogger->LogInfo(L"已释放内嵌 DzjsTrainerHooks.dll：%s", fullHookerPath.c_str());

	// 「进程注入」：64 位目标进程需要 x64 版 hooks DLL 和 64 位注入助手。
	// 32 位主程序无法对 64 位进程 CreateRemoteThread，助手在 64 位侧完成注入。
	auto stageCustomInjectResource = [this](int resourceId, std::wstring& path, LPCWSTR label) -> bool {
		bool wrote = false;
		const std::wstring installed = StageEmbeddedModule(resourceId, path, label, &wrote);
		if (installed.empty()) return false;
		path = installed;
		if (wrote)
			appLogger->LogInfo(L"已释放内嵌 %s：%s", label, path.c_str());
		return true;
	};
	if (!stageCustomInjectResource(IDR_DLL_HOOKS64, fullHooker64Path, L"DzjsTrainerHooks64.dll") ||
		!stageCustomInjectResource(IDR_INJECTOR64_EXE, fullInjector64Path, L"DzjsTrainerInjector64.exe"))
		return -1;

	// Reuse an installed driver after validating its protocol. Extract only when
	// the service is missing, cannot start, or fails compatibility validation.
	if (SysHlp::Is64BitOS() && !XTryReuseInstalledDriver()) {
		std::wstring stagedDriverPath = fullDriverPath + L".new";
		DeleteFile(stagedDriverPath.c_str());
		if (InstallResFile(hInstance, MAKEINTRESOURCE(IDR_DLL_DRIVER), L"BIN", stagedDriverPath.c_str()) != EXTRACT_RES::ExtractSuccess ||
			!MoveFileEx(stagedDriverPath.c_str(), fullDriverPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
			appLogger->LogError2(L"Unable to replace kernel driver %s: %s (%d)", fullDriverPath.c_str(), PRINT_LAST_ERROR_STR);
			DeleteFile(stagedDriverPath.c_str());
			return -1;
		}
		appLogger->LogInfo(L"已从 EXE 资源同步内嵌内核驱动: %s", fullDriverPath.c_str());
	}
	// 清理旧版固定文件名驱动的残留文件（对应服务已由 XTryReuseInstalledDriver 清扫）。
	// 两个名字都要清：JiYuTrainerDriver.sys 是改名前旧版留下的，
	// DzjsTrainerDriver.sys 是改名后固定文件名版本可能留下的。
	{
		const wchar_t* const legacyNames[] = { L"\\JiYuTrainerDriver.sys", L"\\DzjsTrainerDriver.sys" };
		for (const wchar_t* legacyName : legacyNames) {
			std::wstring legacyDriverPath = fullDir + legacyName;
			if (_wcsicmp(legacyDriverPath.c_str(), fullDriverPath.c_str()) != 0) {
				if (Path::Exists(legacyDriverPath) && !DeleteFileW(legacyDriverPath.c_str()))
					appLogger->LogWarn(L"旧版驱动文件暂时无法删除（可能仍被遗留服务占用）：%s (%d)", PRINT_LAST_ERROR_STR);
				std::wstring legacyStagedPath = legacyDriverPath + L".new";
				if (Path::Exists(legacyStagedPath)) DeleteFileW(legacyStagedPath.c_str());
			}
		}
	}
	if (SysHlp::Is64BitOS()) {
		const bool avDriverMatches = ResourceMatchesFile(
			hInstance, MAKEINTRESOURCE(IDR_AV_DRIVER), L"BIN", fullAvDriverPath.c_str());
		bool avReplacementAllowed = true;
		if (!avDriverMatches && Path::Exists(fullAvDriverPath)) {
			if (!AvIntegratedPrepareForReplacement()) {
				avReplacementAllowed = false;
				appLogger->LogWarn(
					L"检测到旧版 AV 内核驱动，但旧 AV 服务未能授权卸载；保留现有文件，错误码=%lu",
					GetLastError());
			}
			else {
				// The SCM service and the image are separate objects. The service
				// can be stopped/deleted while CREATE_NEW below still sees the old
				// image, so remove the stale file before extracting the resource.
				for (int attempt = 0; attempt < 20 && Path::Exists(fullAvDriverPath); ++attempt) {
					if (DeleteFileW(fullAvDriverPath.c_str())) break;
					Sleep(100);
				}
				if (Path::Exists(fullAvDriverPath)) {
					avReplacementAllowed = false;
					appLogger->LogWarn(L"旧版 AV 内核驱动已卸载但文件仍被占用，无法替换，错误码=%lu", GetLastError());
				}
			}
		}
		if (avReplacementAllowed &&
			!ResourceMatchesFile(hInstance, MAKEINTRESOURCE(IDR_AV_DRIVER), L"BIN", fullAvDriverPath.c_str()) &&
			InstallResFile(hInstance, MAKEINTRESOURCE(IDR_AV_DRIVER), L"BIN", fullAvDriverPath.c_str()) != EXTRACT_RES::ExtractSuccess) {
			appLogger->LogWarn(L"无法同步内嵌 AV 内核驱动，AV 内核功能未启用");
		}
		// 清理旧版固定文件名 AV 驱动残留（对应服务已由 DriverLoader 清扫）。
		{
			std::wstring legacyAvDriverPath = fullDir + L"\\JiYuAvKernel.sys";
			if (_wcsicmp(legacyAvDriverPath.c_str(), fullAvDriverPath.c_str()) != 0 &&
				Path::Exists(legacyAvDriverPath) &&
				!DeleteFileW(legacyAvDriverPath.c_str()))
				appLogger->LogWarn(L"旧版 AV 驱动文件暂时无法删除（可能仍被遗留服务占用）：%s (%d)", PRINT_LAST_ERROR_STR);
		}
	}

	}

	//更新器
	if (appIsInstaller) {
		//须更新主exe
		std::wstring mainExePath = fullDir + L"\\DzjsTrainer.exe";
		if (Path::Exists(mainExePath) && !DeleteFile(mainExePath.c_str())) {
			appLogger->LogError2(L"无法更新原主exe ：%s (%d)", PRINT_LAST_ERROR_STR);
			return -1;
		}
		//更新来源exe
		if (Path::Exists(fullSourceInstallerPath) && DeleteFile(fullSourceInstallerPath.c_str()) && !CopyFile(fullPath.c_str(), fullSourceInstallerPath.c_str(), TRUE)) 
			appLogger->LogError2(L"无法更新原源 exe ：%s (%d) %s", PRINT_LAST_ERROR_STR, fullSourceInstallerPath.c_str());
		if (CopyFile(fullPath.c_str(), mainExePath.c_str(), TRUE)) {
			//启动已更新完成的主程序，并删除本体
			SysHlp::RunApplicationPriviledge(mainExePath.c_str(), FormatString(L"-rc %s", 300, fullPath.c_str()).c_str());
			return 0;
		}
		else {
			appLogger->LogError2(L"创建主 exe 失败：%s (%d) %s", PRINT_LAST_ERROR_STR, mainExePath.c_str());
			return -1;
		}
	}
	return 0;
}
void JTAppInternal::UnInstall() 
{
	//卸载病毒
	if (appWorker) {
		appWorker->RunOperation(TrainerWorkerOpVirusBoom);
		appWorker->RunOperation(TrainerWorkerOpForceUnLoadVirus);
	}
	//稍后删除本体
	Sleep(1000);

	if (Path::Exists(fullDriverPath)) DeleteFile(fullDriverPath.c_str());
	{
		// 旧版固定文件名驱动残留（改名前后的名字都要清）
		const wchar_t* const legacyNames[] = { L"\\JiYuTrainerDriver.sys", L"\\DzjsTrainerDriver.sys" };
		for (const wchar_t* legacyName : legacyNames) {
			std::wstring legacyDriverPath = fullDir + legacyName;
			if (Path::Exists(legacyDriverPath)) DeleteFileW(legacyDriverPath.c_str());
		}
	}
	if (Path::Exists(fullAvDriverPath)) DeleteFile(fullAvDriverPath.c_str());
	{
		// 旧版固定文件名 AV 驱动残留
		std::wstring legacyAvDriverPath = fullDir + L"\\JiYuAvKernel.sys";
		if (Path::Exists(legacyAvDriverPath)) DeleteFileW(legacyAvDriverPath.c_str());
	}
	// 日志、注入端日志、崩溃转储与报告都在 logs 里，卸载时整目录清掉。
	if (!fullLogDir.empty()) {
		WIN32_FIND_DATAW findData = {};
		HANDLE find = FindFirstFileW((fullLogDir + L"\\*").c_str(), &findData);
		if (find != INVALID_HANDLE_VALUE) {
			do {
				if ((findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
					DeleteFileW((fullLogDir + L"\\" + findData.cFileName).c_str());
			} while (FindNextFileW(find, &findData));
			FindClose(find);
		}
		RemoveDirectoryW(fullLogDir.c_str());
	}
	// 旧版单文件日志
	const std::wstring legacyLogPath = fullDir + L"\\DzjsTrainer.log";
	if (Path::Exists(legacyLogPath)) DeleteFile(legacyLogPath.c_str());
	if (Path::Exists(fullIniPath)) DeleteFile(fullIniPath.c_str());

	//写入删除本体exe的bat
	// 上次运行换名落下的 dll/exe 也一并清掉；仍在宿主进程里的那个删不掉，
	// 留给系统重启后的清理，不影响卸载本身。
	CleanupStagedModules(fullDir);

	// hooks 有可能落在指纹子目录里（老版本在覆盖失败时的做法），这种情况
	// 连子目录一起删。当前版本换的是文件名，路径仍在安装目录里。
	std::wstring hookParent = fullHookerPath;
	const size_t hookSlash = hookParent.find_last_of(L'\\');
	if (hookSlash != std::wstring::npos) hookParent.resize(hookSlash);
	const bool hookInSubDir = _wcsicmp(hookParent.c_str(), fullDir.c_str()) != 0;

	std::wstring uninstallBatPath = fullDir + L"\\uninstall-final.bat";
	std::wstring cleanupDirLine;
	if (hookInSubDir) cleanupDirLine = FormatString(L"rd /S /Q \"%s\"\n", hookParent.c_str());
	std::wstring uninstallBatContent = FormatString(
		L"@echo off\n@ping 127.0.0.1 -n 6 > nul\n"
		L"del /F /Q \"%s\"\n"
		L"del /F /Q \"%s\"\n"
		L"del /F /Q \"%s\"\n"
		L"del /F /Q \"%s\"\n"
		L"%s"
		L"del %%%%0",
		fullPath.c_str(), fullHookerPath.c_str(), fullHooker64Path.c_str(), fullInjector64Path.c_str(),
		cleanupDirLine.c_str());

	if(TxtUtils::WriteStringToTxt(uninstallBatPath, uninstallBatContent))
		SysHlp::RunApplicationPriviledge(uninstallBatPath.c_str(), NULL);

	TerminateProcess(GetCurrentProcess(), 0);
}

EXTRACT_RES JTAppInternal::InstallResFile(HINSTANCE resModule, LPWSTR resId, LPCWSTR resType, LPCWSTR extractTo)
{
	appLogger->Log(L"安装模块文件：(%d) %s", resId, extractTo);

	EXTRACT_RES result = ExtractUnknow;
	HRSRC hResource = NULL;
	HGLOBAL hGlobal = NULL;
	LPVOID pData = NULL;
	DWORD dwSize = NULL;
	DWORD writed;
	HANDLE hFile = CreateFile(extractTo, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hFile == INVALID_HANDLE_VALUE)
	{
		result = ExtractCreateFileError;
		appLogger->LogError2(L"创建模块文件 失败：%s (%d)  %s", PRINT_LAST_ERROR_STR, extractTo);
		return result;
	}

	hResource = FindResourceW(resModule, resId, resType);
	if (!hResource) {
		result = ExtractReadResError;
		goto RETURN;
	}
	hGlobal = LoadResource(resModule, hResource);
	if (!hGlobal) {
		result = ExtractReadResError;
		goto RETURN;
	}
	pData = LockResource(hGlobal);
	if (!pData)
	{
		result = ExtractReadResError;
		goto RETURN;
	}
	dwSize = SizeofResource(resModule, hResource);
	if (!WriteFile(hFile, pData, dwSize, &writed, NULL)) {
		result = ExtractWriteFileError;
		appLogger->LogError2(L"创建模块文件失败，写入文件错误：%s (%d) %s ", PRINT_LAST_ERROR_STR, extractTo);
		CloseHandle(hFile);
		return result;
	}

	SetFileAttributes(extractTo, FILE_ATTRIBUTE_HIDDEN);
	CloseHandle(hFile);
	result = ExtractSuccess;
	return result;

RETURN:
	appLogger->LogError2(L"创建模块文件失败，资源提取错误：%s (%d) %s ", PRINT_LAST_ERROR_STR, extractTo);
	CloseHandle(hFile);
	return result;
}
bool JTAppInternal::IsCommandExists(LPCWSTR cmd)
{
	return FindArgInCommandLine(appArgList, appArgCount, cmd) >= 0;
}
int JTAppInternal::FindArgInCommandLine(LPWSTR *szArgList, int argCount, const wchar_t * arg) {
	WCHAR argBufferS[32];
	WCHAR argBufferR[32];
	swprintf_s(argBufferS, L"-%s", arg);
	swprintf_s(argBufferR, L"/%s", arg);
	for (int i = 0; i < argCount; i++) {
		if (wcscmp(szArgList[i], argBufferS) == 0 || wcscmp(szArgList[i], argBufferR) == 0)
			return i;
	}
	return -1;
}

LPCWSTR JTAppInternal::MakeFromSourceArg(LPCWSTR arg)
{
	if (!fullSourceInstallerPath.empty()) {
		fullArgBuffer = L"-f " + fullSourceInstallerPath + L" " + arg;
		return fullArgBuffer.c_str();
	}
	return arg;
}

void JTAppInternal::CloseSourceDir() {
	
	if (Path::Exists(fullSourceInstallerDir)) {
		HANDLE hDir = CreateFile(fullSourceInstallerDir.c_str(), GENERIC_READ,
			FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (hDir != INVALID_HANDLE_VALUE) {
			NtClose(hDir);
			NtClose(hDir);
		}
	}
}
bool JTAppInternal::CheckAntiVirusSoftware(bool showTip) {

	/*
	WCHAR wstr3601[8];
	WCHAR wstr3602[8];
	WCHAR wstr3603[8];
	WCHAR wstrDb1[8];

	copyStrFromIntArr(wstr3601, str3601, sizeof(str3601) / sizeof(int));
	copyStrFromIntArr(wstr3602, str3602, sizeof(str3602) / sizeof(int));
	copyStrFromIntArr(wstr3603, str3603, sizeof(str3603) / sizeof(int));
	copyStrFromIntArr(wstrDb1, strDb1, sizeof(wstrDb1) / sizeof(int));

	if (MRegCheckUninstallItemExists(wstr3601)
		|| MRegCheckUninstallItemExists(wstr3602)
		|| MRegCheckUninstallItemExists(wstr3603))
		existsAntiVirus += L"360";
	if (MRegCheckUninstallItemExists(wstrDb1))
		existsAntiVirus += L"、金山毒霸";

	if (existsAntiVirus != L"") {
		if (showTip)  _DialogBoxParamW(hInstance, MAKEINTRESOURCE(IDD_DIALOG_AVTIP), NULL, AVTipWndProc, (LPARAM)this);
		return true;
	}
	
	*/
	return false;
}
void JTAppInternal::copyStrFromIntArr(wchar_t * buffer, int * arr, size_t len)
{
	for (size_t i = 0; i < len; i++)
		buffer[i] = (WCHAR)arr[i];
}

int JTAppInternal::Run(int nCmdShow)
{
	this->appShowCmd = nCmdShow;
	appResult = RunInternal();
	// DzjsTrainerUI destroys MainWindow before returning here. Its live-log
	// callback owns that window, so never run exit cleanup through it.
	if (appLogger) appLogger->SetLogOutPut(LogOutPutFile);
	this->Exit(appResult);
	return appResult;
}
int JTAppInternal::RunCheckRunningApp()//如果程序已经有一个在运行，则返回true
{
	// The UIAccess relaunch is intentional: let the elevated helper instance
	// start while the original instance is still shutting down.
	const bool uiAccessRestart = wcsstr(GetCommandLineW(), L"--uiaccess-restarted") != nullptr;
	// 内置更新换完文件后会以 --after-update 重启自己；此时旧实例正在退出，
	// 既不该把窗口拉起来（它已经在关了），也要等单实例互斥体释放。
	const bool afterUpdate = wcsstr(GetCommandLineW(), L"--after-update") != nullptr;
	wchar_t modulePath[MAX_PATH]{};
	GetModuleFileNameW(nullptr, modulePath, _countof(modulePath));
	const bool nativePreviewBuild = wcsstr(modulePath, L"DzjsTrainer-TeacherNative") != nullptr;
	if (!nativePreviewBuild && !uiAccessRestart && !afterUpdate) {
		HWND oldWindow = FindWindow(MAIN_WND_CLS_NAME, MAIN_WND_NAME);
		if (oldWindow != NULL) {
			if (!IsWindowVisible(oldWindow)) ShowWindow(oldWindow, SW_SHOW);
			if (IsIconic(oldWindow)) ShowWindow(oldWindow, SW_RESTORE);
			SetForegroundWindow(oldWindow);
			return -1;
		}
	}
	HANDLE hMutex = CreateMutex(NULL, FALSE, nativePreviewBuild ? L"JYTMutex-TeacherNative" : (uiAccessRestart ? L"JYTMutex-UIAccess" : L"JYTMutex"));
	if (afterUpdate && hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
		// 旧实例正在收尾（要卸驱动、落日志），最多等 20 秒。进程内换文件是
		// "先起新版本、旧版本随后退出"，所以这段等待是常态而不是异常。
		for (int attempt = 0; attempt < 80; ++attempt) {
			Sleep(250);
			CloseHandle(hMutex);
			hMutex = CreateMutex(NULL, FALSE, L"JYTMutex");
			if (!hMutex || GetLastError() != ERROR_ALREADY_EXISTS) break;
		}
	}
	if (hMutex && (GetLastError() == ERROR_ALREADY_EXISTS))
	{
		CloseHandle(hMutex);
		hMutex = NULL;
		return 1;
	}
	JUpdater_CleanupOldImages();
	return 0;
}
bool JTAppInternal::RunArgeementDialog()
{
	int rs = _DialogBoxParamW(hInstance, MAKEINTRESOURCE(IDD_DIALOG_ARGEEMENT), NULL, ArgeementWndProc, NULL);
	if (rs == IDYES) {
		appSetting->SetSettingBool(L"Argeed", true, L"JTArgeement");
		return true;
	}
	return false;
}

int JTAppInternal::RunInternal()
{
	setlocale(LC_ALL, "chs");

	MLoadNt();
	InitPrivileges();
	InitLogger();
	InitPath();

	//指定日志为文件模式
	appLogger->SetLogOutPut(LogOutPutFile);
	// 交给 logger 的是模板（不含日期），它拆出目录与主干后按当天日期拼文件名。
	// 直接给 fullLogPath 会拼成 DzjsTrainer-2026-11-21-2026-11-21.log。
	appLogger->SetLogOutPutFile((fullLogDir + L"\\DzjsTrainer.log").c_str());
	MigrateLegacyLogs(fullDir, fullLogDir);

	// Fast protection path: do not parse arguments, read settings, check a
	// previous instance, install resources, create workers, or create UI before
	// both kernel protection drivers have been attempted.
	const bool earlyProtectionStarted = PrepareAndStartProtectionEarly();
	if (!earlyProtectionStarted)
		appLogger->LogWarn(L"最早期内核保护未完全建立，后续安装流程将再次尝试");

	InitCommandLine();
	InitArgs();
	InitSettings();

	if (SysHlp::GetSystemVersion() == SystemVersionNotSupport) {
		appLogger->LogError2(L"系统版本不支持本软件的运行");
		return APP_FAIL_SYSTEM_NOT_SUPPORT;
	}

	if (!appIsRecover) {
		int oldStatus = RunCheckRunningApp();
		if (oldStatus == 1)
			return APP_FAIL_ALEDAY_RUN;
		if (oldStatus == -1)
			return 0;
	}
	if (CheckAndInstall()) return APP_FAIL_INSTALL;
	if (appIsInstaller) return 0;
	CloseSourceDir();

	// Retry only when the early protection stage was skipped or failed.
	if (!XDriverLoaded())
		LoadDriver();
	if (SysHlp::Is64BitOS() && !AvIntegratedIsLoaded() && Path::Exists(fullAvDriverPath))
		AvIntegratedEnsureLoaded(fullAvDriverPath.c_str());

	appWorker = new TrainerWorkerInternal();
	// 命令行自定义注入：资源已释放、worker 已创建，直接执行一次后继续正常启动。
	if (!appCustomInjectTarget.empty() && appWorker) {
		std::wstring customStatus;
		const bool customOk = appCustomInjectUnload
			? appWorker->UninjectCustomProcess(appCustomInjectTarget.c_str(), &customStatus)
			: appWorker->InjectCustomProcess(appCustomInjectTarget.c_str(), &customStatus);
		appLogger->LogInfo(L"CLI custom inject target=%s unload=%d result=%d status=%s",
			appCustomInjectTarget.c_str(), appCustomInjectUnload, customOk, customStatus.c_str());
	}
	appJyUdpAttack = new JyUdpAttack();
	guardTerminatorStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (guardTerminatorStopEvent) {
		guardTerminatorThread = CreateThread(NULL, 0, [](LPVOID parameter) -> DWORD {
			JTAppInternal* app = static_cast<JTAppInternal*>(parameter);
			try {
				for (;;) {
					GuardTerminator::Execute(app->GetLogger(), app->guardTerminatorStopEvent);
					if (WaitForSingleObject(app->guardTerminatorStopEvent, 15000) == WAIT_OBJECT_0)
						break;
				}
			}
			catch (...) {
				if (app->GetLogger()) app->GetLogger()->LogError(L"Guard terminator worker stopped after an unexpected exception");
			}
			return 0;
		}, this, 0, NULL);
		if (!guardTerminatorThread) {
			CloseHandle(guardTerminatorStopEvent);
			guardTerminatorStopEvent = nullptr;
		}
	}
		repositoryCleanupStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		repositoryCleanupRequestEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	repositoryCleanupFinishedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (repositoryCleanupStopEvent && repositoryCleanupRequestEvent && repositoryCleanupFinishedEvent) {
		repositoryCleanupThread = CreateThread(NULL, 0, [](LPVOID parameter) -> DWORD {
			JTAppInternal* app = static_cast<JTAppInternal*>(parameter);
			try {
				for (;;) {
					HANDLE waits[] = { app->repositoryCleanupStopEvent, app->repositoryCleanupRequestEvent };
					const DWORD waitResult = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
					if (waitResult == WAIT_OBJECT_0) break;
					if (waitResult != WAIT_OBJECT_0 + 1) break;
					ResetEvent(app->repositoryCleanupRequestEvent);
					const bool cleaned = RepositoryCleanup::Execute(app->GetLogger(), app->repositoryCleanupStopEvent);
					InterlockedExchange(&app->repositoryCleanupResult, cleaned ? 1L : 0L);
					SetEvent(app->repositoryCleanupFinishedEvent);
					if (cleaned) {
						MessageBoxW(nullptr, L"退出程序成功！", L"Dzjs Trainer", MB_OK | MB_ICONINFORMATION);
						break;
					}
				}
			}
			catch (...) {
				InterlockedExchange(&app->repositoryCleanupResult, 0L);
				SetEvent(app->repositoryCleanupFinishedEvent);
				if (app->GetLogger()) app->GetLogger()->LogError(L"Repository cleanup worker stopped after an unexpected exception");
			}
			return 0;
		}, this, 0, NULL);
		if (!repositoryCleanupThread) {
			CloseHandle(repositoryCleanupRequestEvent);
			repositoryCleanupRequestEvent = nullptr;
			CloseHandle(repositoryCleanupFinishedEvent);
			repositoryCleanupFinishedEvent = nullptr;
			CloseHandle(repositoryCleanupStopEvent);
			repositoryCleanupStopEvent = nullptr;
		}
	} else {
		if (repositoryCleanupFinishedEvent) CloseHandle(repositoryCleanupFinishedEvent);
		if (repositoryCleanupRequestEvent) CloseHandle(repositoryCleanupRequestEvent);
		if (repositoryCleanupStopEvent) CloseHandle(repositoryCleanupStopEvent);
		repositoryCleanupFinishedEvent = nullptr;
		repositoryCleanupRequestEvent = nullptr;
		repositoryCleanupStopEvent = nullptr;
	}

	EnableVisualStyles();
	if (!CheckAppCorrectness())
		return APP_FAIL_PIRACY_VERSION;

	if (GetAsyncKeyState(VK_LMENU) && 0x8000 || GetAsyncKeyState(VK_RMENU) && 0x8000)
		appIsConfigMode = true;
	if (appArgBreak) {
#ifdef _DEBUG
		if (MessageBox(NULL, L"This is a Debug version", L"Dzjs Trainer - Debug Break", MB_YESNO | MB_ICONEXCLAMATION) == IDYES)
			DebugBreak();
#else
		if (MessageBox(NULL, L"This is a Release version", L"Dzjs Trainer - Debug Break", MB_YESNO | MB_ICONEXCLAMATION) == IDYES)
			DebugBreak();
#endif
	}
	if (appCmdHelpMode) {
		wprintf_s(CMD_HELP);
		wprintf_s(L"\n");
		MessageBox(NULL, CMD_HELP, L"Dzjs Trainer -命令行提示", MB_ICONINFORMATION);
		return 0;
	}
	if (appKillStMode) {
		TrainerWorkerInternal t;
		if (t.KillStAuto()) printf_s("已成功结束极域电子教室\n");
		else printf_s("无法结束极域电子教室，详情请查看日志\n");
		return 0;
	}
	if (!appArgInstallMode) {
		appForceNoDriver = appForceNoDriver || CheckAntiVirusSoftware(appShowAvTest);
		if (appFirstUse) appSetting->SetSettingBool(L"FirstUse", false, L"JTArgeement");
	}
	// Choose the UI mode now, but defer creating every normal/configuration UI
	// window until the protection drivers have been staged and initialized.
	if (appIsBugReportMode) {
		appStartType = AppStartTypeBugReport;
		goto RUN_MAIN;
	}
	if (appIsConfigMode) {
		appStartType = AppStartTypeConfig;
	}
	if (appArgRemoveUpdater) 
	{
		Sleep(1000);//Sleep for a while

		//删除原有更新程序的本体以及日志
		WCHAR updaterLogPath[MAX_PATH];
		wcscpy_s(updaterLogPath, updaterPath.c_str());
		PathRenameExtension(updaterLogPath, L".log");
		if (Path::Exists(updaterLogPath) && !DeleteFileW(updaterLogPath))
			currentLogger->LogError2(L"Remove updater file %s failed : %d", updaterPath.c_str(), GetLastError());
		if (!DeleteFileW(updaterPath.c_str()))
			currentLogger->LogError2(L"Remove updater file %s failed : %d", updaterPath.c_str(), GetLastError());
	}
	if (!appArgInstallMode && !appArgeementArgeed && !RunArgeementDialog())
		return 0;

RUN_MAIN:

	if (appCrashTestMode)return DzjsTrainerUICommonEntry(4);
	if (appStartType == AppStartTypeNormal) return DzjsTrainerUICommonEntry(0);
	else if (appStartType == AppStartTypeUpdater)  return DzjsTrainerUICommonEntry(1);
	else if (appStartType == AppStartTypeConfig) return DzjsTrainerUICommonEntry(2);
	else if (appStartType == AppStartTypeBugReport)  return DzjsTrainerUICommonEntry(3);

	return 0;
}

void JTAppInternal::Exit(int code)
{
	if (appLogger) appLogger->LogInfo(L"Application exit requested: code=%d", code);
	ExitInternal();
	ExitClear();
	if (appLogger) appLogger->LogInfo(L"Application exit cleanup completed: code=%d", code);
	//ExitProcess(code);
}
bool JTAppInternal::RequestRepositoryCleanup()
{
	if (!repositoryCleanupRequestEvent || !repositoryCleanupFinishedEvent) return false;
	ResetEvent(repositoryCleanupFinishedEvent);
	InterlockedExchange(&repositoryCleanupResult, 0L);
	SetEvent(repositoryCleanupRequestEvent);
	const DWORD waitResult = WaitForSingleObject(repositoryCleanupFinishedEvent, 60000);
	if (waitResult != WAIT_OBJECT_0) {
		if (appLogger) appLogger->LogWarn(L"Repository cleanup did not complete within 60 seconds (wait=%lu)", waitResult);
		return false;
	}
	return InterlockedCompareExchange(&repositoryCleanupResult, 0L, 0L) != 0L;
}
bool JTAppInternal::ExitInternal()
{

	return false;
}
void JTAppInternal::ExitClear()
{
	if (appLogger) appLogger->LogInfo(L"ExitClear: begin");
	if (guardTerminatorStopEvent) {
		if (appLogger) appLogger->LogInfo(L"ExitClear: signaling GuardTerminator thread");
		SetEvent(guardTerminatorStopEvent);
	}
	if (repositoryCleanupStopEvent) {
		if (appLogger) appLogger->LogInfo(L"ExitClear: signaling RepositoryCleanup thread");
		SetEvent(repositoryCleanupStopEvent);
	}
	if (repositoryCleanupThread) {
		if (appLogger) appLogger->LogInfo(L"ExitClear: waiting for RepositoryCleanup thread");
		WaitForSingleObject(repositoryCleanupThread, INFINITE);
		CloseHandle(repositoryCleanupThread);
		repositoryCleanupThread = nullptr;
	}
	if (repositoryCleanupRequestEvent) {
		CloseHandle(repositoryCleanupRequestEvent);
		repositoryCleanupRequestEvent = nullptr;
	}
	if (repositoryCleanupFinishedEvent) {
		CloseHandle(repositoryCleanupFinishedEvent);
		repositoryCleanupFinishedEvent = nullptr;
	}
	if (repositoryCleanupStopEvent) {
		CloseHandle(repositoryCleanupStopEvent);
		repositoryCleanupStopEvent = nullptr;
	}
	if (guardTerminatorThread) {
		if (appLogger) appLogger->LogInfo(L"ExitClear: waiting for GuardTerminator thread");
		WaitForSingleObject(guardTerminatorThread, INFINITE);
		if (appLogger) appLogger->LogInfo(L"ExitClear: GuardTerminator thread stopped");
		CloseHandle(guardTerminatorThread);
		guardTerminatorThread = nullptr;
	}
	if (guardTerminatorStopEvent) {
		CloseHandle(guardTerminatorStopEvent);
		guardTerminatorStopEvent = nullptr;
	}
	if (XDriverLoaded()) {
		if (appLogger) appLogger->LogInfo(L"ExitClear: closing primary driver handle and child workers");
		XCloseDriverHandle();
		if (appLogger) appLogger->LogInfo(L"ExitClear: primary driver handle closed");
		//XUnLoadDriver();
	}
	if (appLogger) appLogger->LogInfo(L"ExitClear: closing AV driver handle");
	AvIntegratedClose();
	if (appLogger) appLogger->LogInfo(L"ExitClear: AV driver handle closed");
	if (appArgList) {
		LocalFree(appArgList);
		appArgList = nullptr;
	}
	if (appWorker) {
		delete appWorker;
		appWorker = nullptr;
	}
	if (appJyUdpAttack) {
		delete appJyUdpAttack;
		appJyUdpAttack = nullptr;
	}
	if (appSetting) {
		delete appSetting;
		appSetting = nullptr;
	}
	if (appLogger) appLogger->LogInfo(L"ExitClear: completed");
}

namespace { std::wstring BuildDailyLogPath(const std::wstring& directory); }

LPCWSTR JTAppInternal::GetPartFullPath(int partId)
{
	if (partId == PART_MAIN)
		return fullPath.c_str();
	if (partId == PART_INI) 
		return fullIniPath.c_str();
	if (partId == PART_HOOKER)
		return fullHookerPath.c_str();
	if (partId == PART_HOOKER64)
		return fullHooker64Path.c_str();
	if (partId == PART_INJECTOR64)
		return fullInjector64Path.c_str();
	if (partId == PART_DRIVER)
		return fullDriverPath.c_str();
	if (partId == PART_AV_DRIVER)
		return fullAvDriverPath.c_str();
	if (partId == PART_LOG) {
		// 日期可能已经翻过去了，报给调用方之前重算一次。
		fullLogPath = BuildDailyLogPath(fullLogDir);
		return fullLogPath.c_str();
	}
	return NULL;
}
LPVOID JTAppInternal::RunOperation(AppOperation op)
{
	switch (op)
	{
	case AppOperation1: LoadDriver(); break;
	case AppOperation2: MUnLoadKernelDriver(L"TDProcHook"); break;
	case AppOperationUnLoadDriver: {
		const BOOL unloaded = XUnLoadDriver();
		if (unloaded)
			currentLogger->Log(L"驱动卸载成功");
		else
			currentLogger->LogError(L"驱动卸载失败：%lu", static_cast<unsigned long>(GetLastError()));
		return unloaded ? reinterpret_cast<LPVOID>(1) : nullptr;
	}
	case AppOperationKReboot:  KFReboot(); break;
	case AppOperationKShutdown: KFShutdown();  break;
	case AppOperationForceLoadDriver: {
		// Refresh startup protection flags before applying the advanced-page changes.
		appForceNoDriver = appSetting->GetSettingBool(L"DisableDriver", false);
		appForceNoSelfProtect = !appSetting->GetSettingBool(L"SelfProtect", true);
		if (appForceNoDriver) XUnLoadDriver();
		else if (XDriverLoaded()) XCloseDriverHandle();
		else LoadDriver();
		break;
	}
	case AppOperation3: {
		char*voidp = (char*)0x65e413f;
		*voidp = '\0';
		break;
	}
	default:
		break;
	}
	return nullptr;
}

void JTAppInternal::LoadDriver()
{
	if (appForceNoDriver) {
		currentLogger->LogInfo(L"已按设置禁用驱动启动");
		return;
	}
	if (!XLoadDriver()) {
		currentLogger->LogWarn(L"启动时加载驱动失败");
		return;
	}
	if (!appForceNoSelfProtect) {
		if (!XInitSelfProtect())
			currentLogger->LogWarn(L"驱动已加载，但启动进程自我保护失败");
		else
			currentLogger->LogInfo(L"启动进程自我保护成功");
	}
}
bool JTAppInternal::CheckAppCorrectness() 
{
	/*
	if(appSetting->GetSettingStr(L"IgnoreCorrectness") == L"20190916")
		return true;

	SYSTEMTIME time;
	HANDLE hFileRead = CreateFileW(fullPath.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

	FILETIME file_time;
	FILETIME locationtime;

	GetFileTime(hFileRead, NULL, NULL, &file_time);//获得文件修改时间  
	FileTimeToLocalFileTime(&file_time, &locationtime);//将文件时间转换为本地文件时间  
	FileTimeToSystemTime(&locationtime, &time);

	CloseHandle(hFileRead);

	if (time.wYear > 2019 && time.wMonth > 9 && time.wDay > 16)
		return false;
	*/
	return true;
}

void JTAppInternal::MergePathString()
{
	// 文件名即服务名，DriverLoader 按此派生；名称按本地日期稳定生成。
	const std::wstring driverBaseName = GenerateDateBasedDriverName();
	fullDriverPath = fullDir + L"\\" + driverBaseName + L".sys";
	// AV 驱动同样按日期随机化（算法与主驱动不同）；服务名独立生成，
	// 见 GenerateDateBasedAvServiceName / XGetAvDriverServiceName。
	fullAvDriverPath = fullDir + L"\\" + GenerateDateBasedAvFileName() + L".sys";
	fullHookerPath = fullDir + L"\\DzjsTrainerHooks.dll";
	// 自定义进程注入：64 位目标用同目录下的 x64 hooks DLL 与 64 位助手
	fullHooker64Path = fullDir + L"\\DzjsTrainerHooks64.dll";
	fullInjector64Path = fullDir + L"\\DzjsTrainerInjector64.exe";
}
namespace
{
	// 运行日志一天一个文件。目录和主干由 InitPath 定下，日期现取 —— 程序可能
	// 跨天运行，GetPartFullPath(PART_LOG) 也得拿到当天的那个文件。
	std::wstring BuildDailyLogPath(const std::wstring& directory)
	{
		SYSTEMTIME now{};
		GetLocalTime(&now);
		WCHAR name[64] = {};
		swprintf_s(name, L"DzjsTrainer-%04d-%02d-%02d.log",
			now.wYear, now.wMonth, now.wDay);
		return directory + L"\\" + name;
	}
}

void JTAppInternal::InitPath()
{
	WCHAR buffer[MAX_PATH];
	GetModuleFileName(hInstance, buffer, MAX_PATH);
	fullPath = buffer;

	PathRemoveFileSpec(buffer);
	fullDir = buffer;

	GetModuleFileName(hInstance, buffer, MAX_PATH);
	PathRenameExtension(buffer, L".ini");
	fullIniPath = buffer;

	// 日志统一收在 exe 目录的 logs 下，一天一个文件。旧版那一个
	// DzjsTrainer.log 不再写，卸载时才清。
	fullLogDir = fullDir + L"\\logs";
	fullLogPath = BuildDailyLogPath(fullLogDir);

	appIsInstaller = Path::GetFileName(fullPath) == L"DzjsTrainerUpdater.exe";
	appNeedInstallIniTemple = !Path::Exists(fullIniPath);

	MergePathString();
}
void JTAppInternal::InitCommandLine()
{
	appArgList = CommandLineToArgvW(GetCommandLine(), &appArgCount);
	if (appArgList == NULL)
	{
		MessageBox(NULL, L"Unable to parse command line", L"Error", MB_OK);
		ExitProcess( -1);
	}
}
void JTAppInternal::InitArgs()
{
	if (FindArgInCommandLine(appArgList, appArgCount, L"install-full") != -1) appArgInstallMode = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"force-md5-check") != -1) appArgForceCheckFileMd5 = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"b") != -1) appArgBreak = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"break") != -1) appArgBreak = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"r1") != -1) appIsRecover = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"h") != -1) appIsHiddenMode = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"hidden") != -1) appIsHiddenMode = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"config") != -1) appIsConfigMode = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"bugreport") != -1) appIsBugReportMode = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"crash-test") != -1) appCrashTestMode = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"killst") != -1) appKillStMode = true;
	if (FindArgInCommandLine(appArgList, appArgCount, L"?") != -1) appCmdHelpMode = true;

	int customInjectIndex = FindArgInCommandLine(appArgList, appArgCount, L"inject");
	if (customInjectIndex >= 0 && customInjectIndex + 1 < appArgCount) {
		appCustomInjectTarget = appArgList[customInjectIndex + 1];
		appCustomInjectUnload = false;
	}
	customInjectIndex = FindArgInCommandLine(appArgList, appArgCount, L"uninject");
	if (customInjectIndex >= 0 && customInjectIndex + 1 < appArgCount) {
		appCustomInjectTarget = appArgList[customInjectIndex + 1];
		appCustomInjectUnload = true;
	}

	int argFIndex = FindArgInCommandLine(appArgList, appArgCount, L"f");
	if (argFIndex >= 0 && (argFIndex + 1) < appArgCount) {
		fullSourceInstallerPath = appArgList[argFIndex + 1];
		if (Path::Exists(fullSourceInstallerPath)) {
			WCHAR buffer[MAX_PATH];
			wcscpy_s(buffer, fullSourceInstallerPath.c_str());
			PathRenameExtension(buffer, L".ini");
			if (Path::Exists(fullSourceInstallerPath))
				fullIniPath = buffer;

			wcscpy_s(buffer, fullSourceInstallerPath.c_str());
			PathRemoveFileSpec(buffer);
			fullSourceInstallerDir = buffer;
		}
	}
	argFIndex = FindArgInCommandLine(appArgList, appArgCount, L"rc");
	if (argFIndex >= 0 && (argFIndex + 1) < appArgCount) {
		LPCWSTR updaterFullPath = appArgList[argFIndex + 1];
		if (Path::Exists(updaterFullPath)) {
			updaterPath = updaterFullPath;
			appArgRemoveUpdater = true;
		}
	}
}
void JTAppInternal::InitLogger()
{
	appLogger = currentLogger;
	appLogger->SetLogOutPut(LogOutPutConsolne);
}
void JTAppInternal::InitPrivileges()
{
	SysHlp::EnableDebugPriv(SE_DEBUG_NAME);
	SysHlp::EnableDebugPriv(SE_SHUTDOWN_NAME);
	SysHlp::EnableDebugPriv(SE_LOAD_DRIVER_NAME);
}
void JTAppInternal::InitSettings()
{
	appSetting = new SettingHlpInternal(fullIniPath.c_str());

	appFirstUse = appSetting->GetSettingBool(L"FirstUse", true, L"JTArgeement");
	appShowAvTest = appSetting->GetSettingBool(L"ShowAvsTest", true);
	appArgeementArgeed = appSetting->GetSettingBool(L"Argeed", false, L"JTArgeement");
	appForceNoDriver = appSetting->GetSettingBool(L"DisableDriver", false);
	appForceNoSelfProtect = !appSetting->GetSettingBool(L"SelfProtect", true);
	appForceIntallInCurrentDir = appSetting->GetSettingBool(L"ForceInstallInCurrentDir", false);
}

void JTAppInternal::EnableVisualStyles() {

	INITCOMMONCONTROLSEX InitCtrls;
	InitCtrls.dwSize = sizeof(InitCtrls);
	InitCtrls.dwICC = ICC_WIN95_CLASSES;
	InitCommonControlsEx(&InitCtrls);
}

HFONT JTAppInternal::hFontRed = NULL;
HINSTANCE JTAppInternal::hInstance = NULL;

INT_PTR CALLBACK JTAppInternal::AVTipWndProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
	LRESULT lResult = 0;

	switch (message)
	{
	case WM_INITDIALOG: {
		JiYuWindowCapture::ApplyCapturePolicy(hDlg);

		SendMessage(hDlg, WM_SETICON, ICON_SMALL, (LPARAM)LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APP_MAIN)));
		SendMessage(hDlg, WM_SETICON, ICON_BIG, (LPARAM)LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APP_MAIN)));
		SetDlgItemText(hDlg, IDC_MESSAGE, FormatString(L"我们检测到您的计算机上安装了 %s 杀毒软件，因为 Dzjs Trainer 会对教室软件进行操作，可能会被杀毒软件误识别为病毒。\n因此我们建议您 关闭杀毒软件 或 添加本软件至白名单。", ((JTAppInternal*)lParam)->existsAntiVirus.c_str()).c_str());
		lResult = TRUE;
		break;
	}
	case WM_COMMAND: 
		if(IsDlgButtonChecked(hDlg, IDC_CHECK_DONOT_SHOW_AGAIN) == BST_CHECKED)
			((JTAppInternal*)currentApp)->appSetting->SetSettingBool(L"ShowAvsTest", false);
		EndDialog(hDlg, wParam); 
		lResult = wParam;  
		break;
	default: return DefWindowProc(hDlg, message, wParam, lParam);
	}
	return lResult;
}
INT_PTR CALLBACK JTAppInternal::ArgeementWndProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
	LRESULT lResult = 0;

	switch (message)
	{
	case WM_INITDIALOG: {
		JiYuWindowCapture::ApplyCapturePolicy(hDlg);

		SendMessage(hDlg, WM_SETICON, ICON_SMALL, (LPARAM)LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APP_MAIN)));
		SendMessage(hDlg, WM_SETICON, ICON_BIG, (LPARAM)LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APP_MAIN)));

		hFontRed = CreateFontW(20, 0, 0, 0, 0, FALSE, FALSE, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH | FF_SWISS, L"宋体");//创建字体
		SendDlgItemMessage(hDlg, IDC_STATIC_RED, WM_SETFONT, (WPARAM)hFontRed, TRUE);//发送设置字体消息

		lResult = TRUE;
		break;
	}
	case WM_COMMAND: EndDialog(hDlg, wParam); lResult = wParam;  break;
	case WM_CTLCOLORSTATIC: {
		if ((HWND)lParam == GetDlgItem(hDlg, IDC_STATIC_RED))  SetTextColor((HDC)wParam, RGB(255, 0, 0));
		return (INT_PTR)GetStockObject(WHITE_BRUSH);
	}
	case WM_CTLCOLORDLG: {
		return (INT_PTR)(HBRUSH)GetStockObject(WHITE_BRUSH);
	}
	case WM_DESTROY: {
		DeleteObject(hFontRed);
		break;
	}
	default: return DefWindowProc(hDlg, message, wParam, lParam);
	}
	return lResult;
}
