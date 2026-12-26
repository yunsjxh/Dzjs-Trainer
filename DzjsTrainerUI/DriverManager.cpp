// 驱动管理页的数据层：枚举内核驱动服务、挂载点和签名归属，以及卸载非微软驱动。
//
// 纯用户态：
//   * 驱动服务：HKLM\SYSTEM\CurrentControlSet\Services（显式 KEY_WOW64_64KEY ——
//     主程序是 32 位，不指定视图会被重定向到 WOW6432Node，那里几乎没有驱动）；
//   * 运行状态：SCM 的 EnumServicesStatusExW(SERVICE_DRIVER)；
//   * 挂载点：FltMgr 的 FilterFindFirst(FilterAggregateBasicInformation) 全量枚举
//     （minifilter + 旧式过滤），Control\Class 全部类的 Upper/LowerFilters，
//     以及 Control\Network 下的 NDIS 轻量过滤；
//   * 归属：交给 DriverSignaturePolicy 验 Authenticode（内嵌 + catalog）拿到签名主体，
//     再配合服务名 / 文件名 / 厂商关键词判断「大概率在干什么」。
//
// 全部都是只读枚举，只有点卸载时才动：停服务、禁启动、必要时按名卸载 minifilter。
#include "stdafx.h"
#include "DriverManager.h"
#include "../DzjsTrainer/AppPublic.h"
#include "../DzjsTrainer/DriverSignaturePolicy.h"

extern JTApp* currentApp;

#include <fltUser.h>
#include <fwpmu.h>
#include <objbase.h>
#include <netcfgx.h>
#include <algorithm>
#include <cwctype>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>

namespace {

typedef BOOL(WINAPI* Wow64FsRedirectFn)(PVOID);

// 32 位进程访问真实的 System32 必须临时关掉 WOW64 文件重定向。只包住路径探测
// 和验签这一段，其它代码照常走重定向。
struct FsRedirectionOff {
	Wow64FsRedirectFn revert = nullptr;
	PVOID state = nullptr;
	bool active = false;
	FsRedirectionOff()
	{
		HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
		auto disable = kernel ? reinterpret_cast<Wow64FsRedirectFn>(
			GetProcAddress(kernel, "Wow64DisableWow64FsRedirection")) : nullptr;
		revert = kernel ? reinterpret_cast<Wow64FsRedirectFn>(
			GetProcAddress(kernel, "Wow64RevertWow64FsRedirection")) : nullptr;
		if (disable && revert && disable(&state)) active = true;
	}
	~FsRedirectionOff()
	{
		if (active && revert) revert(state);
	}
};

std::wstring Lower(std::wstring value)
{
	for (wchar_t& c : value) c = static_cast<wchar_t>(towlower(c));
	return value;
}

std::wstring TrimCopy(std::wstring value)
{
	size_t begin = 0;
	while (begin < value.size() && (value[begin] == L' ' || value[begin] == L'\t' || value[begin] == L'"')) ++begin;
	size_t end = value.size();
	while (end > begin && (value[end - 1] == L' ' || value[end - 1] == L'\t' || value[end - 1] == L'"')) --end;
	return value.substr(begin, end - begin);
}

bool Contains(const std::wstring& haystack, const wchar_t* needle)
{
	return haystack.find(needle) != std::wstring::npos;
}

bool ContainsAny(const std::wstring& haystack, std::initializer_list<const wchar_t*> needles)
{
	for (const wchar_t* needle : needles) {
		if (haystack.find(needle) != std::wstring::npos) return true;
	}
	return false;
}

std::wstring BaseName(const std::wstring& path)
{
	const size_t slash = path.find_last_of(L"\\/");
	return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring WindowsDirectory()
{
	wchar_t buffer[MAX_PATH] = {};
	const UINT length = GetWindowsDirectoryW(buffer, _countof(buffer));
	return std::wstring(buffer, length);
}

bool RegReadDword(HKEY key, LPCWSTR name, DWORD* out)
{
	DWORD type = 0;
	DWORD data = 0;
	DWORD size = sizeof(data);
	if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(&data), &size) != ERROR_SUCCESS) return false;
	if (type != REG_DWORD || size != sizeof(data)) return false;
	if (out) *out = data;
	return true;
}

bool RegReadString(HKEY key, LPCWSTR name, std::wstring* out)
{
	DWORD type = 0;
	DWORD size = 0;
	if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &size) != ERROR_SUCCESS) return false;
	if ((type != REG_SZ && type != REG_EXPAND_SZ) || size < sizeof(wchar_t)) return false;
	std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 2, L'\0');
	DWORD copied = size;
	if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(buffer.data()), &copied) != ERROR_SUCCESS) return false;
	if (out) *out = buffer.data();
	return true;
}

// UpperFilters / LowerFilters 正常是 REG_MULTI_SZ；个别安装包会写成逗号/空格分隔
// 的 REG_SZ，这里一并切开，免得漏掉一个驱动。
bool RegReadFilterList(HKEY key, LPCWSTR name, std::vector<std::wstring>* out)
{
	DWORD type = 0;
	DWORD size = 0;
	if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &size) != ERROR_SUCCESS) return false;
	if (size < sizeof(wchar_t)) return false;
	std::vector<BYTE> raw(size + sizeof(wchar_t), 0);
	DWORD copied = size;
	if (RegQueryValueExW(key, name, nullptr, &type, raw.data(), &copied) != ERROR_SUCCESS) return false;

	if (type == REG_SZ || type == REG_EXPAND_SZ) {
		std::wstring single(reinterpret_cast<const wchar_t*>(raw.data()));
		std::wstring token;
		for (wchar_t c : single) {
			if (c == L',' || c == L';' || c == L' ' || c == L'\t') {
				if (!token.empty()) { out->push_back(token); token.clear(); }
			}
			else {
				token.push_back(c);
			}
		}
		if (!token.empty()) out->push_back(token);
		return !out->empty();
	}
	if (type != REG_MULTI_SZ) return false;
	const wchar_t* cursor = reinterpret_cast<const wchar_t*>(raw.data());
	const wchar_t* end = cursor + copied / sizeof(wchar_t);
	while (cursor < end && *cursor != L'\0') {
		std::wstring item(cursor);
		cursor += item.size() + 1;
		if (!item.empty()) out->push_back(item);
	}
	return !out->empty();
}

void AddAttachment(std::unordered_map<std::wstring, std::vector<DmAttachment>>* map,
	std::wstring key, DmAttachKind kind, const std::wstring& description, int* count)
{
	if (key.empty()) return;
	std::vector<DmAttachment>& list = (*map)[Lower(std::move(key))];
	for (const DmAttachment& existing : list) {
		if (existing.kind == kind && existing.text == description) return;
	}
	DmAttachment attachment;
	attachment.kind = kind;
	attachment.text = description;
	list.push_back(std::move(attachment));
	if (count) ++(*count);
}

// SCM 当前状态表：小写服务名 -> dwCurrentState。打不开 SCM（极少见）就返回空表，
// 后面所有驱动都按「未运行」处理，只会让挂载判定偏保守。
void QueryRunningServices(std::unordered_map<std::wstring, DWORD>* states)
{
	SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE);
	if (!scm) return;
	DWORD size = 256 * 1024;
	std::vector<BYTE> buffer(size);
	for (int attempt = 0; attempt < 4; ++attempt) {
		DWORD needed = 0;
		DWORD count = 0;
		DWORD resume = 0;
		const BOOL ok = EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_DRIVER,
			SERVICE_STATE_ALL, buffer.data(), size, &needed, &count, &resume, nullptr);
		if (ok) {
			auto* items = reinterpret_cast<ENUM_SERVICE_STATUS_PROCESSW*>(buffer.data());
			for (DWORD i = 0; i < count; ++i) {
				if (items[i].lpServiceName) {
					(*states)[Lower(items[i].lpServiceName)] =
						items[i].ServiceStatusProcess.dwCurrentState;
				}
			}
			// resume 只在一页装不下时才非零；把剩余页也收完。
			if (resume == 0) break;
			continue;
		}
		if (GetLastError() == ERROR_MORE_DATA && needed > size && needed < 16u * 1024u * 1024u) {
			size = needed + 4096;
			buffer.resize(size);
			continue;
		}
		break;
	}
	CloseServiceHandle(scm);
}

std::wstring HexValue(unsigned long value, int digits)
{
	static const wchar_t kHex[] = L"0123456789ABCDEF";
	std::wstring out;
	out.reserve(static_cast<size_t>(digits));
	for (int i = digits - 1; i >= 0; --i) out.push_back(kHex[(value >> (i * 4)) & 0xF]);
	return out;
}

// FltMgr 全量枚举：把 minifilter 和旧式文件过滤都算进来。
// FilterAggregateBasicInformation 一次给名字、实例数和 altitude。
void QueryFltMgrFilters(std::unordered_map<std::wstring, std::vector<DmAttachment>>* map,
	std::unordered_set<std::wstring>* live, std::wstring* note)
{
	std::vector<BYTE> buffer(64 * 1024);
	HANDLE find = nullptr;
	DWORD returned = 0;
	HRESULT hr = FilterFindFirst(FilterAggregateBasicInformation, buffer.data(),
		static_cast<DWORD>(buffer.size()), &returned, &find);
	if (FAILED(hr)) {
		if (!note->empty()) *note += L"；";
		*note += L"FltMgr 枚举失败 0x" + HexValue(static_cast<unsigned long>(hr), 8);
		return;
	}
	for (;;) {
		if (SUCCEEDED(hr) && returned >= sizeof(FILTER_AGGREGATE_BASIC_INFORMATION)) {
			const BYTE* cursor = buffer.data();
			const BYTE* limit = cursor + returned;
			for (;;) {
				if (cursor + sizeof(FILTER_AGGREGATE_BASIC_INFORMATION) > limit) break;
				const auto* info = reinterpret_cast<const FILTER_AGGREGATE_BASIC_INFORMATION*>(cursor);
				std::wstring name;
				std::wstring description;
				DmAttachKind kind = DmAttachKind::MiniFilter;
				try {
					if ((info->Flags & FLTFL_AGGREGATE_INFO_IS_MINIFILTER) != 0) {
						const auto& mini = info->Type.MiniFilter;
						if (mini.FilterNameLength != 0 && cursor + mini.FilterNameBufferOffset + mini.FilterNameLength <= limit) {
							name.assign(reinterpret_cast<const wchar_t*>(cursor + mini.FilterNameBufferOffset),
								mini.FilterNameLength / sizeof(wchar_t));
						}
						std::wstring altitude;
						if (mini.FilterAltitudeLength != 0 && cursor + mini.FilterAltitudeBufferOffset + mini.FilterAltitudeLength <= limit) {
							altitude.assign(reinterpret_cast<const wchar_t*>(cursor + mini.FilterAltitudeBufferOffset),
								mini.FilterAltitudeLength / sizeof(wchar_t));
						}
						description = L"minifilter";
						if (!altitude.empty()) description += L" · altitude " + altitude;
						description += L" · " + std::to_wstring(mini.NumberOfInstances) + L" 个实例";
					}
					else if ((info->Flags & FLTFL_AGGREGATE_INFO_IS_LEGACYFILTER) != 0) {
						kind = DmAttachKind::LegacyFilter;
						const auto& legacy = info->Type.LegacyFilter;
						if (legacy.FilterNameLength != 0 && cursor + legacy.FilterNameBufferOffset + legacy.FilterNameLength <= limit) {
							name.assign(reinterpret_cast<const wchar_t*>(cursor + legacy.FilterNameBufferOffset),
								legacy.FilterNameLength / sizeof(wchar_t));
						}
						description = L"旧式文件过滤（legacy）";
					}
				}
				catch (...) {
					name.clear();
				}
				if (!name.empty()) {
					AddAttachment(map, name, kind, description, nullptr);
					live->insert(Lower(name));
				}
				if (info->NextEntryOffset == 0) break;
				cursor += info->NextEntryOffset;
			}
		}
		returned = 0;
		hr = FilterFindNext(find, FilterAggregateBasicInformation, buffer.data(),
			static_cast<DWORD>(buffer.size()), &returned);
		if (FAILED(hr)) break;
	}
	FilterFindClose(find);
}

void QueryClassFilters(std::unordered_map<std::wstring, std::vector<DmAttachment>>* map)
{
	HKEY classes = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Class", 0,
		KEY_ENUMERATE_SUB_KEYS | KEY_READ | KEY_WOW64_64KEY, &classes) != ERROR_SUCCESS) {
		return;
	}
	for (DWORD index = 0;; ++index) {
		wchar_t guid[128] = {};
		DWORD length = _countof(guid);
		if (RegEnumKeyExW(classes, index, guid, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
		HKEY key = nullptr;
		if (RegOpenKeyExW(classes, guid, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) continue;
		std::wstring className;
		RegReadString(key, L"Class", &className);
		if (className.empty()) className = guid;
		std::vector<std::wstring> names;
		for (int side = 0; side < 2; ++side) {
			names.clear();
			LPCWSTR valueName = side == 0 ? L"UpperFilters" : L"LowerFilters";
			if (!RegReadFilterList(key, valueName, &names)) continue;
			for (const std::wstring& name : names) {
				AddAttachment(map, name, DmAttachKind::ClassFilter,
					className + (side == 0 ? L" 类 UpperFilter" : L" 类 LowerFilter"), nullptr);
			}
		}
		RegCloseKey(key);
	}
	RegCloseKey(classes);
}

void QueryNdisFilters(std::unordered_map<std::wstring, std::vector<DmAttachment>>* map,
	std::unordered_map<std::wstring, std::wstring>* componentByService)
{
	HKEY root = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
		L"SYSTEM\\CurrentControlSet\\Control\\Network\\{4D36E974-E325-11CE-BFC1-08002BE10318}",
		0, KEY_ENUMERATE_SUB_KEYS | KEY_READ | KEY_WOW64_64KEY, &root) != ERROR_SUCCESS) {
		return;
	}
	for (DWORD index = 0;; ++index) {
		wchar_t subkey[128] = {};
		DWORD length = _countof(subkey);
		if (RegEnumKeyExW(root, index, subkey, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
		HKEY key = nullptr;
		if (RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) continue;
		DWORD characteristics = 0;
		DWORD filterType = 0;
		RegReadDword(key, L"Characteristics", &characteristics);
		RegReadDword(key, L"FilterType", &filterType);
		const bool isFilter = (characteristics & 0x40000UL) != 0 || (characteristics & 0x400UL) != 0;
		if (isFilter) {
			std::wstring component;
			RegReadString(key, L"ComponentId", &component);
			std::wstring service;
			HKEY ndi = nullptr;
			if (RegOpenKeyExW(key, L"Ndi", 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &ndi) == ERROR_SUCCESS) {
				RegReadString(ndi, L"Service", &service);
				RegCloseKey(ndi);
			}
			std::wstring description = L"NDIS 轻量过滤";
			if (!component.empty()) description += L" · " + component;
			AddAttachment(map, service, DmAttachKind::NdisFilter, description, nullptr);
			if (componentByService && !service.empty() && !component.empty()) {
				(*componentByService)[Lower(service)] = component;
			}
		}
		RegCloseKey(key);
	}
	RegCloseKey(root);
}

// 有些 WFP callout 驱动（例如极域 TDNetFilter）注册 callout/filter 时不带
// provider serviceName，也不出现在 FltMgr / 类过滤 / NDIS 列表里。这里在用户态
// 轻量解析 PE 导入表：导入 fwpkclnt.sys 且正在运行，即按 WFP 网络过滤挂载处理。
bool DriverImportsModule(const std::wstring& path, const wchar_t* moduleName)
{
	if (path.empty()) return false;
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return false;
	LARGE_INTEGER size = {};
	if (!GetFileSizeEx(file, &size) || size.QuadPart < 0x100 || size.QuadPart > 64LL * 1024 * 1024) {
		CloseHandle(file);
		return false;
	}
	std::vector<BYTE> data(static_cast<size_t>(size.QuadPart));
	DWORD read = 0;
	const bool readOk = ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) != FALSE &&
		read == data.size();
	CloseHandle(file);
	if (!readOk) return false;

	const BYTE* base = data.data();
	const size_t length = data.size();
	const auto inRange = [&](size_t offset, size_t count) {
		return offset <= length && count <= length - offset;
	};
	if (!inRange(0, sizeof(IMAGE_DOS_HEADER))) return false;
	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
	const size_t peOffset = static_cast<size_t>(dos->e_lfanew);
	if (!inRange(peOffset, sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER))) return false;
	if (*reinterpret_cast<const DWORD*>(base + peOffset) != IMAGE_NT_SIGNATURE) return false;
	const auto* fileHeader = reinterpret_cast<const IMAGE_FILE_HEADER*>(base + peOffset + sizeof(DWORD));
	const size_t optionalOffset = peOffset + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
	if (!inRange(optionalOffset, sizeof(WORD)) || fileHeader->SizeOfOptionalHeader < sizeof(WORD)) return false;
	const WORD magic = *reinterpret_cast<const WORD*>(base + optionalOffset);
	bool pe32Plus = false;
	size_t dataDirectoryOffset = 0;
	if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
		pe32Plus = true;
		dataDirectoryOffset = optionalOffset + offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory);
	}
	else if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
		dataDirectoryOffset = optionalOffset + offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory);
	}
	else {
		return false;
	}
	(void)pe32Plus;
	if (!inRange(dataDirectoryOffset, (IMAGE_DIRECTORY_ENTRY_IMPORT + 1) * sizeof(IMAGE_DATA_DIRECTORY))) return false;
	const auto* directories = reinterpret_cast<const IMAGE_DATA_DIRECTORY*>(base + dataDirectoryOffset);
	const IMAGE_DATA_DIRECTORY importDirectory = directories[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (importDirectory.VirtualAddress == 0 || importDirectory.Size == 0) return false;
	const size_t sectionsOffset = optionalOffset + fileHeader->SizeOfOptionalHeader;
	const size_t sectionCount = fileHeader->NumberOfSections;
	if (sectionCount == 0 || !inRange(sectionsOffset, sectionCount * sizeof(IMAGE_SECTION_HEADER))) return false;
	const auto* sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(base + sectionsOffset);
	const auto rvaToOffset = [&](DWORD rva, size_t* output) {
		for (size_t i = 0; i < sectionCount; ++i) {
			const IMAGE_SECTION_HEADER& section = sections[i];
			const DWORD span = (std::max)(section.Misc.VirtualSize, section.SizeOfRawData);
			if (rva < section.VirtualAddress || rva - section.VirtualAddress >= span) continue;
			const size_t offset = static_cast<size_t>(section.PointerToRawData) + (rva - section.VirtualAddress);
			if (!inRange(offset, 1)) return false;
			*output = offset;
			return true;
		}
		return false;
	};
	size_t descriptorOffset = 0;
	if (!rvaToOffset(importDirectory.VirtualAddress, &descriptorOffset)) return false;
	for (size_t i = 0; i < 4096; ++i) {
		const size_t current = descriptorOffset + i * sizeof(IMAGE_IMPORT_DESCRIPTOR);
		if (!inRange(current, sizeof(IMAGE_IMPORT_DESCRIPTOR))) break;
		IMAGE_IMPORT_DESCRIPTOR descriptor = {};
		memcpy(&descriptor, base + current, sizeof(descriptor));
		if (descriptor.Name == 0 && descriptor.FirstThunk == 0 && descriptor.OriginalFirstThunk == 0) break;
		size_t nameOffset = 0;
		if (descriptor.Name == 0 || !rvaToOffset(descriptor.Name, &nameOffset)) continue;
		const char* name = reinterpret_cast<const char*>(base + nameOffset);
		const size_t available = (std::min)(length - nameOffset, static_cast<size_t>(260));
		std::wstring module;
		for (size_t k = 0; k < available && name[k] != '\0'; ++k) {
			module.push_back(static_cast<wchar_t>(static_cast<unsigned char>(name[k])));
		}
		if (_wcsicmp(module.c_str(), moduleName) == 0) return true;
	}
	return false;
}

// WFP 过滤驱动没有设备/类注册表引用，只能从 BFE 引擎的提供程序反查：
// FWPM_PROVIDER0.serviceName 是注册该提供程序的驱动服务名（如极域 TDNetFilter）。
// 枚举不到（非管理员没有 BFE 权限）不影响其它结果，只在 scanNote 里说明。
void QueryWfpFilters(std::unordered_map<std::wstring, std::vector<DmAttachment>>* map,
	std::wstring* note)
{
	FWPM_SESSION0 session = {};
	session.flags = FWPM_SESSION_FLAG_DYNAMIC;
	HANDLE engine = nullptr;
	const DWORD openError = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_WINNT, nullptr, &session, &engine);
	if (openError != ERROR_SUCCESS || !engine) {
		if (!note->empty()) *note += L"；";
		*note += L"WFP 枚举失败 " + HexValue(openError, 8);
		return;
	}
	HANDLE enumHandle = nullptr;
	const DWORD createError = FwpmProviderCreateEnumHandle0(engine, nullptr, &enumHandle);
	if (createError == ERROR_SUCCESS && enumHandle) {
		for (;;) {
			FWPM_PROVIDER0** entries = nullptr;
			UINT32 count = 0;
			const DWORD err = FwpmProviderEnum0(engine, enumHandle, 64, &entries, &count);
			if (err != ERROR_SUCCESS) {
				if (err != FWP_E_NULL_POINTER && err != ERROR_NO_MORE_ITEMS && !note->empty()) {
					*note += L"；WFP 枚举中断 " + HexValue(err, 8);
				}
				break;
			}
			if (!entries || count == 0) break;
			for (UINT32 i = 0; i < count; ++i) {
				const FWPM_PROVIDER0* provider = entries[i];
				if (!provider || !provider->serviceName || provider->serviceName[0] == L'\0') continue;
				std::wstring label = L"WFP 网络过滤";
				if (provider->displayData.name && provider->displayData.name[0] != L'\0') {
					label += L" · ";
					label += provider->displayData.name;
				}
				AddAttachment(map, provider->serviceName, DmAttachKind::WfpFilter, label, nullptr);
			}
			FwpmFreeMemory0(reinterpret_cast<void**>(&entries));
			if (count < 64) break;
		}
		FwpmProviderDestroyEnumHandle0(engine, enumHandle);
	}
	if (createError != ERROR_SUCCESS) {
		if (!note->empty()) *note += L"；";
		*note += L"WFP 枚举失败 " + HexValue(createError, 8);
	}
	FwpmEngineClose0(engine);
}

// ImagePath 写法五花八门（\SystemRoot\…、\??\C:\…、system32\…、裸文件名），
// 这里统一还原成磁盘路径；返回第一个真实存在的候选，不存在时返回首选候选。
std::wstring ResolveImagePath(const std::wstring& raw, bool* exists)
{
	*exists = false;
	std::wstring text = TrimCopy(raw);
	if (text.empty()) return L"";
	wchar_t expanded[1024] = {};
	if (text.find(L'%') != std::wstring::npos) {
		const DWORD length = ExpandEnvironmentStringsW(text.c_str(), expanded, _countof(expanded));
		if (length > 0 && length < _countof(expanded)) text = expanded;
	}
	const std::wstring win = WindowsDirectory();
	const std::wstring lower = Lower(text);
	std::wstring primary;
	std::vector<std::wstring> candidates;
	if (lower.rfind(L"\\systemroot\\", 0) == 0) {
		primary = win + L"\\" + text.substr(12);
	}
	else if (lower.rfind(L"systemroot\\", 0) == 0) {
		primary = win + L"\\" + text.substr(11);
	}
	else if (text.rfind(L"\\??\\", 0) == 0 || text.rfind(L"\\\\?\\", 0) == 0) {
		primary = text.substr(4);
	}
	else if (lower.rfind(L"system32\\", 0) == 0 || lower.rfind(L"syswow64\\", 0) == 0) {
		primary = win + L"\\" + text;
	}
	else if (lower.rfind(L"drivers\\", 0) == 0) {
		primary = win + L"\\System32\\" + text;
	}
	else if (text.find(L':') != std::wstring::npos) {
		primary = text;
	}
	else {
		// 裸文件名：Windows 对驱动的相对路径优先在 System32\drivers 里找，
		// 个别安装包写成 System32 下，两处都试一遍。
		primary = win + L"\\System32\\drivers\\" + text;
		candidates.push_back(primary);
		candidates.push_back(win + L"\\System32\\" + text);
	}
	if (candidates.empty()) {
		candidates.push_back(primary);
		if (text.find(L':') == std::wstring::npos && lower.rfind(L"\\", 0) != 0) {
			candidates.push_back(win + L"\\System32\\" + text);
			candidates.push_back(win + L"\\System32\\drivers\\" + text);
		}
	}
	for (const std::wstring& candidate : candidates) {
		if (!candidate.empty() && GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
			*exists = true;
			return candidate;
		}
	}
	return primary;
}

bool IsWindowsDefenderPath(const std::wstring& path)
{
	const std::wstring low = Lower(path);
	return Contains(low, L"\\drivers\\wd\\") || Contains(low, L"\\windows defender\\");
}

bool IsMicrosoftSigner(const std::wstring& signer, const std::wstring& path)
{
	const std::wstring low = Lower(signer);
	// "Microsoft Windows Hardware Compatibility Publisher"（WHCP / WHQL）是第三方
	// 提交的认证签名，不能算微软官方。HAL Publisher 只签微软自己的 HAL 扩展。
	if (low == L"microsoft windows" || low == L"microsoft corporation" ||
		low == L"microsoft windows publisher" ||
		low == L"microsoft windows hardware abstraction layer publisher") {
		return true;
	}
	// ELAM 证书除 Defender 外也给第三方安全软件的引导期驱动代签，
	// 只认 Defender 自己的文件（drivers\wd\）。
	if (low == L"microsoft windows early launch anti-malware publisher") {
		return IsWindowsDefenderPath(path);
	}
	return false;
}

void ClassifySignature(DmDriver* driver)
{
	if (driver->imagePath.empty()) {
		driver->trust = DmTrust::Microsoft;
		driver->signer = L"系统内置（无 ImagePath）";
		return;
	}
	if (driver->resolvedPath.empty() ||
		GetFileAttributesW(driver->resolvedPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
		driver->trust = DmTrust::Missing;
		driver->signer = L"未找到映像文件";
		return;
	}
	std::wstring publisher;
	std::wstring thumbprint;
	LONG status = 0;
	QueryDriverSignatureDetails(driver->resolvedPath.c_str(), &publisher, &thumbprint, &status);
	driver->trustStatus = status;
	if (!publisher.empty()) {
		if (IsMicrosoftSigner(publisher, driver->resolvedPath) && status == ERROR_SUCCESS) {
			driver->trust = DmTrust::Microsoft;
			driver->signer = publisher;
		}
		else {
			driver->trust = DmTrust::ThirdParty;
			driver->signer = status == ERROR_SUCCESS ? publisher : publisher + L"（信任链未通过）";
		}
		return;
	}
	driver->trust = DmTrust::Unsigned;
	driver->signer = L"无签名";
}

struct KnownDriver {
	const wchar_t* service;   // 小写服务名
	const wchar_t* purpose;
	const wchar_t* vendor;
};

// 已确认过的电子教室 / 机房管理驱动。签名主体 + 行为在实机核对过，直接给结论。
const KnownDriver kKnownDrivers[] = {
	{ L"tdfilefilter",   L"文件过滤（minifilter）· 大概率限制 U 盘 / 文件拷贝", L"极域 Mythware" },
	{ L"tdkeybd",        L"键盘过滤 · 大概率锁键盘 / 截获按键", L"极域 Mythware" },
	{ L"tdnetfilter",    L"网络过滤（WFP）· 大概率限制联网 / 访问控制", L"极域 Mythware" },
	{ L"tdprochook",     L"进程 / 窗口过滤 · 大概率配合极域管控", L"极域 Mythware" },
	{ L"brdevfer",       L"USB 存储过滤（minifilter）· 大概率禁 U 盘", L"昊亚 Howyar（Yima）" },
	{ L"brusbfilter",    L"USB 存储过滤（minifilter）· 大概率禁 U 盘", L"昊亚 Howyar（Yima）" },
	{ L"processprotect", L"进程保护 · 大概率防结束 / 防卸载", L"昊亚 Howyar（Yima）" },
	{ L"ndisnetfilter",  L"网络过滤（NDIS 轻量过滤）· 大概率限制联网 / 局域网", L"昊亚 Howyar（Yima）" },
};

const KnownDriver* FindKnownDriver(const std::wstring& serviceLower)
{
	for (const KnownDriver& known : kKnownDrivers) {
		if (serviceLower == known.service) return &known;
	}
	return nullptr;
}

std::wstring InferPurpose(const std::wstring& serviceLower, const std::wstring& displayName,
	const std::wstring& fileName, bool attached)
{
	if (const KnownDriver* known = FindKnownDriver(serviceLower)) return known->purpose;
	// 只看服务名和映像文件名：DisplayName 里常出现 "Internet"、"Network" 这类
	// 泛词，卷进来会把截图 / 设备监控驱动误判成网络过滤。
	(void)displayName;
	const std::wstring hay = serviceLower + L" " + Lower(fileName);
	if (ContainsAny(hay, { L"usb", L"udisk", L"removable", L"wpd", L"sdcard", L"cardread", L"flash" })) {
		return L"USB / 存储过滤 · 大概率限制 U 盘";
	}
	if (ContainsAny(hay, { L"disk", L"stor", L"vol", L"partmgr", L"cdrom", L"optical", L"scsi", L"nvme", L"sdhost", L"sdbus", L"floppy", L"ehstor" })) {
		return L"磁盘 / 卷过滤 · 大概率限制存储设备";
	}
	if (ContainsAny(hay, { L"ndis", L"netfilter", L"wfp", L"firewall", L"tcp", L"ipsec", L"packet", L"pacer", L"bridge", L"lwf", L"wlan", L"wifi", L"vpn", L"rndis", L"netio", L"netbt" })) {
		return L"网络过滤 · 大概率限制联网 / 局域网访问";
	}
	if (ContainsAny(hay, { L"keybd", L"keyboard", L"kbd", L"mouse", L"mou", L"hid", L"input", L"touch", L"precis" })) {
		return L"键盘 / 鼠标过滤 · 大概率锁定键鼠";
	}
	if (ContainsAny(hay, { L"protect", L"guard", L"antikill", L"selfdef", L"process", L"terminat", L"kill" })) {
		return L"进程保护 · 大概率防结束 / 防卸载";
	}
	if (ContainsAny(hay, { L"screen", L"video", L"mirror", L"capture", L"desktop", L"display", L"dwm", L"vga" })) {
		return L"屏幕 / 显示过滤 · 大概率锁屏或接管画面";
	}
	if (ContainsAny(hay, { L"file", L"flt", L"filter", L"crypt", L"wof", L"cld", L"bind", L"npsvc", L"redirect", L"cifs" })) {
		return L"文件系统过滤 · 大概率限制文件访问";
	}
	return attached ? L"挂在设备栈上的过滤驱动（用途未识别）" : L"普通内核驱动（未挂载过滤层）";
}

std::wstring InferVendor(const std::wstring& signer, const std::wstring& path)
{
	const std::wstring lowSigner = Lower(signer);
	const std::wstring lowPath = Lower(path);
	if (Contains(lowSigner, L"nanjing universal networks") || Contains(lowSigner, L"mythware") ||
		Contains(lowPath, L"mythware")) {
		return L"极域 Mythware";
	}
	if (Contains(lowSigner, L"howyar") || Contains(lowPath, L"howyar")) return L"昊亚 Howyar（Yima）";
	if (Contains(lowSigner, L"microsoft windows hardware compatibility")) return L"WHCP 认证签名（第三方提交）";
	if (Contains(lowPath, L"gakataka")) return L"伽卡他卡";
	if (Contains(lowPath, L"red spider") || Contains(lowPath, L"3000soft")) return L"红蜘蛛";
	if (Contains(lowPath, L"veyon")) return L"Veyon";
	if (Contains(lowSigner, L"microsoft windows early launch anti-malware publisher")) {
		return IsWindowsDefenderPath(path) ? L"Microsoft" : L"ELAM 早期启动驱动（微软代签）";
	}
	if (Contains(lowSigner, L"microsoft windows") || Contains(lowSigner, L"microsoft corporation")) return L"Microsoft";
	return L"";
}

struct ClassFilterRef {
	std::wstring keyPath;
	std::wstring valueName;
	std::vector<std::wstring> names;
};

// 找出所有写了这个服务名的类过滤清单（Control\Class\*\UpperFilters / LowerFilters）。
void FindClassFilterRefs(const std::wstring& service, std::vector<ClassFilterRef>* refs)
{
	const std::wstring target = Lower(service);
	HKEY classes = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Class", 0,
		KEY_ENUMERATE_SUB_KEYS | KEY_READ | KEY_WOW64_64KEY, &classes) != ERROR_SUCCESS) {
		return;
	}
	for (DWORD index = 0;; ++index) {
		wchar_t guid[128] = {};
		DWORD length = _countof(guid);
		if (RegEnumKeyExW(classes, index, guid, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
		const std::wstring keyPath = std::wstring(L"SYSTEM\\CurrentControlSet\\Control\\Class\\") + guid;
		HKEY key = nullptr;
		if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, keyPath.c_str(), 0,
			KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) continue;
		for (int side = 0; side < 2; ++side) {
			LPCWSTR valueName = side == 0 ? L"UpperFilters" : L"LowerFilters";
			std::vector<std::wstring> names;
			if (!RegReadFilterList(key, valueName, &names)) continue;
			bool hit = false;
			for (const std::wstring& name : names) {
				if (Lower(name) == target) { hit = true; break; }
			}
			if (hit) {
				ClassFilterRef ref;
				ref.keyPath = keyPath;
				ref.valueName = valueName;
				ref.names = std::move(names);
				refs->push_back(std::move(ref));
			}
		}
		RegCloseKey(key);
	}
	RegCloseKey(classes);
}

// 把类过滤清单里的服务名摘掉，保留其它过滤项；空了就删值。
bool RemoveClassFilterRef(const ClassFilterRef& ref, const std::wstring& service, std::wstring* error)
{
	const std::wstring target = Lower(service);
	std::vector<std::wstring> kept;
	for (const std::wstring& name : ref.names) {
		if (Lower(name) != target) kept.push_back(name);
	}
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, ref.keyPath.c_str(), 0,
		KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
		if (error) *error = ref.valueName + L" 打不开类键（错误 " + std::to_wstring(GetLastError()) + L"）";
		return false;
	}
	LONG result = ERROR_SUCCESS;
	if (kept.empty()) {
		result = RegDeleteValueW(key, ref.valueName.c_str());
		if (result == ERROR_FILE_NOT_FOUND) result = ERROR_SUCCESS;
	}
	else {
		std::vector<wchar_t> data;
		for (const std::wstring& name : kept) {
			data.insert(data.end(), name.begin(), name.end());
			data.push_back(L'\0');
		}
		data.push_back(L'\0');
		result = RegSetValueExW(key, ref.valueName.c_str(), 0, REG_MULTI_SZ,
			reinterpret_cast<const BYTE*>(data.data()),
			static_cast<DWORD>(data.size() * sizeof(wchar_t)));
	}
	RegCloseKey(key);
	if (result != ERROR_SUCCESS) {
		if (error) *error = ref.valueName + L" 写入失败（错误 " + std::to_wstring(result) + L"）";
		return false;
	}
	return true;
}

// 查 Control\Network 下的 NDIS 轻量过滤登记：返回 ComponentId（如 MS_NdisNetFilter），
// 没有对应登记返回空。卸载前要用它从网卡上解绑。
std::wstring LookupNdisComponentId(const std::wstring& service)
{
	const std::wstring target = Lower(service);
	HKEY root = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
		L"SYSTEM\\CurrentControlSet\\Control\\Network\\{4D36E974-E325-11CE-BFC1-08002BE10318}",
		0, KEY_ENUMERATE_SUB_KEYS | KEY_READ | KEY_WOW64_64KEY, &root) != ERROR_SUCCESS) {
		return L"";
	}
	std::wstring found;
	for (DWORD index = 0; found.empty(); ++index) {
		wchar_t subkey[128] = {};
		DWORD length = _countof(subkey);
		if (RegEnumKeyExW(root, index, subkey, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
		HKEY key = nullptr;
		if (RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) continue;
		DWORD characteristics = 0;
		RegReadDword(key, L"Characteristics", &characteristics);
		const bool isFilter = (characteristics & 0x40000UL) != 0 || (characteristics & 0x400UL) != 0;
		if (isFilter) {
			HKEY ndi = nullptr;
			if (RegOpenKeyExW(key, L"Ndi", 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &ndi) == ERROR_SUCCESS) {
				std::wstring name;
				if (RegReadString(ndi, L"Service", &name) && Lower(name) == target) {
					RegReadString(key, L"ComponentId", &found);
				}
				RegCloseKey(ndi);
			}
		}
		RegCloseKey(key);
	}
	RegCloseKey(root);
	return found;
}

// 把 NDIS 轻量过滤组件从所有网卡的绑定路径上解绑（netcfgx，等价于网卡属性里取消勾选）。
// 不解绑直接停服务，驱动会卡在 STOP_PENDING 停不下来。
bool UnbindNdisFilter(const std::wstring& componentId, int* disabledPaths, std::wstring* error)
{
	if (disabledPaths) *disabledPaths = 0;
	const auto fail = [error](const std::wstring& text) {
		if (error) *error = text;
		return false;
	};
	const HRESULT initHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	const bool uninit = SUCCEEDED(initHr);
	if (FAILED(initHr) && initHr != RPC_E_CHANGED_MODE) {
		return fail(L"COM 初始化失败 0x" + HexValue(static_cast<unsigned long>(initHr), 8));
	}
	// CLSID_CNetCfg：netcfgx.dll 的 CNetCfg（SDK 只有声明、没带常量值，按公开 GUID 写死）。
	static const CLSID kNetCfgClsid = { 0x5B035261, 0x40F9, 0x11d1, { 0xAA, 0xEC, 0x00, 0x80, 0x5F, 0xC1, 0x27, 0x0E } };
	INetCfg* cfg = nullptr;
	INetCfgLock* lock = nullptr;
	HRESULT hr = CoCreateInstance(kNetCfgClsid, nullptr, CLSCTX_INPROC_SERVER, __uuidof(INetCfg),
		reinterpret_cast<void**>(&cfg));
	if (FAILED(hr) || !cfg) {
		if (uninit) CoUninitialize();
		return fail(L"netcfgx 组件创建失败 0x" + HexValue(static_cast<unsigned long>(hr), 8));
	}
	bool ok = false;
	bool initialized = false;
	bool locked = false;
	do {
		if (SUCCEEDED(cfg->QueryInterface(__uuidof(INetCfgLock), reinterpret_cast<void**>(&lock))) && lock) {
			LPWSTR client = nullptr;
			const HRESULT lhr = lock->AcquireWriteLock(5000, L"DzjsTrainer", &client);
			if (client) CoTaskMemFree(client);
			if (lhr != S_OK) {
				if (error) *error = L"取得网卡配置写锁失败 0x" + HexValue(static_cast<unsigned long>(lhr), 8);
				break;
			}
			locked = true;
		}
		hr = cfg->Initialize(nullptr);
		if (FAILED(hr)) {
			if (error) *error = L"netcfgx 初始化失败 0x" + HexValue(static_cast<unsigned long>(hr), 8);
			break;
		}
		initialized = true;
		INetCfgComponent* comp = nullptr;
		hr = cfg->FindComponent(componentId.c_str(), &comp);
		if (FAILED(hr) || !comp) {
			// 组件本身已经不在 netcfg 里（例如网络组件已被移除），没有要解绑的。
			ok = true;
			break;
		}
		INetCfgComponentBindings* bindings = nullptr;
		const HRESULT bhr = comp->QueryInterface(__uuidof(INetCfgComponentBindings),
			reinterpret_cast<void**>(&bindings));
		if (SUCCEEDED(bhr) && bindings) {
			IEnumNetCfgBindingPath* paths = nullptr;
			HRESULT phr = bindings->EnumBindingPaths(EBP_ABOVE, &paths);
			if (SUCCEEDED(phr) && paths) {
				int changed = 0;
				for (;;) {
					INetCfgBindingPath* path = nullptr;
					ULONG fetched = 0;
					if (paths->Next(1, &path, &fetched) != S_OK || !path) break;
					if (path->IsEnabled() == S_OK && SUCCEEDED(path->Enable(FALSE))) ++changed;
					path->Release();
				}
				paths->Release();
				if (disabledPaths) *disabledPaths = changed;
				if (changed == 0) {
					ok = true;
				}
				else {
					hr = cfg->Apply();
					if (SUCCEEDED(hr)) ok = true;
					else if (error) *error = L"netcfgx 应用更改失败 0x" + HexValue(static_cast<unsigned long>(hr), 8);
				}
			}
			else if (error) {
				*error = L"枚举网卡绑定失败 0x" + HexValue(static_cast<unsigned long>(phr), 8);
			}
			bindings->Release();
		}
		else if (error) {
			*error = L"取绑定接口失败 0x" + HexValue(static_cast<unsigned long>(bhr), 8);
		}
		comp->Release();
	} while (false);
	if (initialized) cfg->Uninitialize();
	if (locked) lock->ReleaseWriteLock();
	if (lock) lock->Release();
	cfg->Release();
	if (uninit) CoUninitialize();
	return ok;
}

} // namespace

namespace DriverManager {

void Scan(DmScanResult* result)
{
	if (result == nullptr) return;
	const ULONGLONG started = GetTickCount64();
	*result = DmScanResult();

	// 下面所有文件探测 / 验签都按真实 System32 解析。
	FsRedirectionOff redirectOff;

	std::unordered_map<std::wstring, DWORD> states;
	QueryRunningServices(&states);

	// 本程序自己的主驱动：按服务名和映像路径认领（服务名是日期生成的随机串，
	// 路径是程序目录下同一天随机名的 .sys）。两个都只作保护，不参与卸载判断。
	const std::wstring ownServiceLower = Lower(
		JTAppGetDriverServiceNameDirect() ? JTAppGetDriverServiceNameDirect() : L"");
	std::wstring ownPathLower;
	if (currentApp != nullptr) {
		LPCWSTR ownPath = currentApp->GetPartFullPath(PART_DRIVER);
		if (ownPath != nullptr && ownPath[0] != L'\0') ownPathLower = Lower(ownPath);
	}
	const auto isOwnDriver = [&](const std::wstring& serviceLower, const std::wstring& resolvedPath) {
		if (!ownServiceLower.empty() && serviceLower == ownServiceLower) return true;
		return !ownPathLower.empty() && !resolvedPath.empty() &&
			Lower(resolvedPath) == ownPathLower;
	};

	std::unordered_map<std::wstring, std::vector<DmAttachment>> attachMap;
	std::unordered_map<std::wstring, std::wstring> ndisComponents;
	std::unordered_set<std::wstring> liveFilters;
	std::wstring note;
	QueryFltMgrFilters(&attachMap, &liveFilters, &note);
	QueryClassFilters(&attachMap);
	QueryNdisFilters(&attachMap, &ndisComponents);
	QueryWfpFilters(&attachMap, &note);

	HKEY services = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services", 0,
		KEY_ENUMERATE_SUB_KEYS | KEY_READ | KEY_WOW64_64KEY, &services) != ERROR_SUCCESS) {
		result->scanNote = L"打不开 Services 注册表键";
		result->elapsedMs = GetTickCount64() - started;
		return;
	}

	std::unordered_set<std::wstring> seen;
	std::unordered_set<std::wstring> matchedFilters;
	for (DWORD index = 0;; ++index) {
		wchar_t name[256] = {};
		DWORD nameLength = _countof(name);
		if (RegEnumKeyExW(services, index, name, &nameLength, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
		HKEY key = nullptr;
		if (RegOpenKeyExW(services, name, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) continue;
		DWORD type = 0;
		DWORD start = 4;
		RegReadDword(key, L"Type", &type);
		RegReadDword(key, L"Start", &start);
		const DWORD baseType = type & 0xFF;
		const bool isDriverService = baseType == 1 || baseType == 2 || baseType == 4 || baseType == 8;
		if (!isDriverService) {
			RegCloseKey(key);
			continue;
		}
		DmDriver driver;
		driver.service = name;
		driver.start = start;
		driver.serviceType = type;
		RegReadString(key, L"DisplayName", &driver.displayName);
		RegReadString(key, L"ImagePath", &driver.imagePath);
		RegCloseKey(key);

		const std::wstring lowerName = Lower(driver.service);
		seen.insert(lowerName);

		const auto state = states.find(lowerName);
		driver.running = state != states.end() && state->second == SERVICE_RUNNING;

		bool exists = false;
		if (!driver.imagePath.empty()) {
			driver.resolvedPath = ResolveImagePath(driver.imagePath, &exists);
		}
		const std::wstring fileName = BaseName(driver.resolvedPath.empty() ? driver.imagePath : driver.resolvedPath);

		// FltMgr / 类过滤 / NDIS 清单按服务名对照；过滤名跟服务名不一致的（服务加载的
		// .sys 文件名就是过滤名，如 ahflt），再用映像文件名主干兜一次。
		const std::wstring lowerFile = Lower(fileName);
		std::wstring stem = lowerFile;
		if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, L".sys") == 0) stem.resize(stem.size() - 4);
		std::wstring attachKey = lowerName;
		auto attach = attachMap.find(lowerName);
		if (attach == attachMap.end() && !stem.empty()) {
			const auto byStem = attachMap.find(stem);
			if (byStem != attachMap.end()) {
				attach = byStem;
				attachKey = stem;
			}
		}
		if (attach != attachMap.end()) {
			// FltMgr 枚举出来的说明确实加载了；类 / NDIS 列表里的条目只有服务在跑才算挂着，
			// 否则只是「配置过、没加载」（例如 WpdUpFltr 这种 Start=3 的）。
			if (driver.running || liveFilters.count(attachKey) != 0) {
				driver.attachments = attach->second;
				if (liveFilters.count(attachKey) != 0) matchedFilters.insert(attachKey);
			}
		}
		const auto ndis = ndisComponents.find(lowerName);
		if (ndis != ndisComponents.end()) driver.ndisComponentId = ndis->second;

		ClassifySignature(&driver);
		driver.isOwn = isOwnDriver(lowerName, driver.resolvedPath);
		driver.purpose = InferPurpose(lowerName, driver.displayName, fileName, !driver.attachments.empty());
		if (driver.isOwn) {
			driver.purpose = L"本程序驱动 · 训练器自身内核驱动";
		}
		// 微软核心网络组件（tcpip / mpsdrv / HTTP / mrxsmb / WdNisDrv 等）也会导入
		// fwpkclnt，但它们不是挂在栈上的过滤驱动，只对非微软签名驱动做这条推断。
		if (!driver.isOwn && driver.trust != DmTrust::Microsoft && driver.running && driver.attachments.empty() &&
			DriverImportsModule(driver.resolvedPath, L"fwpkclnt.sys")) {
			// 已登记 provider 的由 QueryWfpFilters 处理；这里兜底自注册、无 serviceName 的 callout 驱动。
			DmAttachment wfp;
			wfp.kind = DmAttachKind::WfpFilter;
			wfp.text = L"WFP 网络过滤 · 驱动导入 fwpkclnt.sys";
			driver.attachments.push_back(std::move(wfp));
			driver.purpose = InferPurpose(lowerName, driver.displayName, fileName, true);
		}
		if (driver.isOwn) {
			driver.vendor = L"Dzjs Trainer";
		}
		else if (const KnownDriver* known = FindKnownDriver(lowerName)) {
			driver.vendor = known->vendor;
		}
		else {
			driver.vendor = InferVendor(driver.signer, driver.resolvedPath);
		}
		if (driver.isOwn) {
			// 禁止拆本程序驱动：界面不摆卸载/强拆按钮，这里也堵住卸载入口；
			// 内核强拆接口另有自身 DriverObject 拒绝和令牌授权两层。
			driver.canUnload = false;
			driver.unloadBlock = L"本程序驱动受保护，禁止卸载/强拆";
		}
		else {
			// 有服务键的非微软驱动都给卸载入口；启动类型 / NDIS 绑定 / 类过滤引用
			// 由 Unload 按类型先做解除再停，不再在列表里预判成「不可卸载」。
			driver.canUnload = driver.trust != DmTrust::Microsoft;
		}
		result->drivers.push_back(std::move(driver));
	}
	RegCloseKey(services);

	// FltMgr 里存在、但 Services 下没找到对应服务的（例如由一个主驱动注册的辅助过滤器），
	// 也补一条出来，别让正在生效的过滤器从清单里消失。它们没有独立服务可停。
	for (const std::wstring& filterName : liveFilters) {
		if (seen.count(filterName) != 0 || matchedFilters.count(filterName) != 0) continue;
		const auto attach = attachMap.find(filterName);
		if (attach == attachMap.end()) continue;
		DmDriver driver;
		driver.service = filterName;
		driver.displayName = filterName;
		driver.running = true;
		driver.start = 0;
		driver.canUnload = false;
		driver.unloadBlock = L"没有独立服务键（随宿主驱动加载）";
		driver.attachments = attach->second;
		bool fileExists = false;
		driver.imagePath = L"System32\\drivers\\" + filterName + L".sys";
		driver.resolvedPath = ResolveImagePath(driver.imagePath, &fileExists);
		ClassifySignature(&driver);
		const std::wstring fileName = BaseName(driver.resolvedPath);
		driver.purpose = InferPurpose(filterName, filterName, fileName, true);
		driver.vendor = InferVendor(driver.signer, driver.resolvedPath);
		result->drivers.push_back(std::move(driver));
	}

	auto groupOf = [](const DmDriver& driver) {
		if (!driver.attachments.empty()) return 0;
		return driver.trust == DmTrust::Microsoft ? 2 : 1;
	};
	const auto isKnownEdu = [](const DmDriver& driver) {
		return FindKnownDriver(Lower(driver.service)) != nullptr;
	};
	std::sort(result->drivers.begin(), result->drivers.end(), [&](const DmDriver& a, const DmDriver& b) {
		const int ga = groupOf(a);
		const int gb = groupOf(b);
		if (ga != gb) return ga < gb;
		// 本程序驱动在同组里排最前，一眼能看到它被锁定保护。
		if (a.isOwn != b.isOwn) return a.isOwn;
		if (ga == 0) {
			const bool am = a.trust == DmTrust::Microsoft;
			const bool bm = b.trust == DmTrust::Microsoft;
			if (am != bm) return !am; // 非微软签名的挂载项排前面
		}
		if (ga == 0 || ga == 1) {
			// 已确认的电子教室 / 机房管控驱动排在同组最前，方便直接对照（不改变分组口径）。
			const bool ak = isKnownEdu(a);
			const bool bk = isKnownEdu(b);
			if (ak != bk) return ak;
		}
		return _wcsicmp(a.service.c_str(), b.service.c_str()) < 0;
	});

	for (const DmDriver& driver : result->drivers) {
		if (!driver.attachments.empty()) ++result->riskCount;
		else if (driver.trust == DmTrust::Microsoft) ++result->microsoftCount;
		else ++result->thirdPartyCount;
		if (driver.canUnload) ++result->unloadableCount;
	}
	result->scanNote = note;
	result->elapsedMs = GetTickCount64() - started;
}

bool Unload(const DmDriver& driver, std::wstring* message)
{
	const auto setMessage = [message](const std::wstring& text) {
		if (message) *message = text;
	};
	if (driver.service.empty()) {
		setMessage(L"服务名为空");
		return false;
	}
	if (driver.isOwn) {
		setMessage(L"本程序驱动受保护，禁止卸载");
		return false;
	}
	if (driver.trust == DmTrust::Microsoft) {
		setMessage(L"微软官方签名 / 系统内置驱动不提供卸载");
		return false;
	}
	if (!driver.canUnload) {
		setMessage(driver.unloadBlock.empty() ? L"没有对应的驱动服务" : driver.unloadBlock);
		return false;
	}

	SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
	if (!scm) {
		wchar_t text[96] = {};
		swprintf_s(text, L"打开服务管理器失败（错误 %lu）", GetLastError());
		setMessage(text);
		return false;
	}
	SC_HANDLE service = OpenServiceW(scm, driver.service.c_str(),
		DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG);
	if (!service) {
		const DWORD error = GetLastError();
		CloseServiceHandle(scm);
		if (error == ERROR_SERVICE_DOES_NOT_EXIST) {
			setMessage(L"服务已不存在（可能已被卸载），重新扫描即可");
		}
		else {
			wchar_t text[96] = {};
			swprintf_s(text, L"打开服务失败（错误 %lu）", error);
			setMessage(text);
		}
		return false;
	}
	const auto finish = [&](bool ok, const std::wstring& text) {
		CloseServiceHandle(service);
		CloseServiceHandle(scm);
		setMessage(text);
		return ok;
	};

	std::vector<std::wstring> steps;
	bool isMini = false;
	bool isNdis = false;
	for (const DmAttachment& attachment : driver.attachments) {
		if (attachment.kind == DmAttachKind::MiniFilter || attachment.kind == DmAttachKind::LegacyFilter) isMini = true;
		else if (attachment.kind == DmAttachKind::NdisFilter) isNdis = true;
	}

	// 1. NDIS 轻量过滤：先用 netcfgx 从所有网卡解绑。直接停服务会卡在 STOP_PENDING。
	std::wstring ndisComponent = driver.ndisComponentId;
	if (!isNdis) {
		const std::wstring liveComponent = LookupNdisComponentId(driver.service);
		if (!liveComponent.empty()) {
			isNdis = true;
			if (ndisComponent.empty()) ndisComponent = liveComponent;
		}
	}
	if (isNdis && !ndisComponent.empty()) {
		int unbound = 0;
		std::wstring unbindError;
		if (UnbindNdisFilter(ndisComponent, &unbound, &unbindError)) {
			if (unbound > 0) steps.push_back(L"已解绑 " + std::to_wstring(unbound) + L" 条网卡 NDIS 绑定");
		}
		else {
			steps.push_back(L"NDIS 解绑失败（" + unbindError + L"）");
		}
	}

	// 2. 类过滤：先把服务名从所有类的 UpperFilters / LowerFilters 摘掉，否则服务删了
	// 设备栈仍引用一个不会加载的过滤驱动，重启后键盘、磁盘等设备可能起不来。
	std::vector<ClassFilterRef> classRefs;
	FindClassFilterRefs(driver.service, &classRefs);
	int classRemoved = 0;
	for (const ClassFilterRef& ref : classRefs) {
		std::wstring error;
		if (RemoveClassFilterRef(ref, driver.service, &error)) {
			++classRemoved;
		}
		else {
			std::wstring text = L"移出类过滤清单失败（" + error + L"），已中止，未做其它修改";
			for (const std::wstring& step : steps) text += L"；" + step;
			return finish(false, text);
		}
	}
	if (classRemoved > 0) steps.push_back(L"已移出 " + std::to_wstring(classRemoved) + L" 处类过滤清单");

	// 3. 先写 Start=4：就算后面停止 / 删除失败，下次开机也不会自己回来。
	const BOOL disabled = ChangeServiceConfigW(service, SERVICE_NO_CHANGE, SERVICE_DISABLED,
		SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) != FALSE;
	const DWORD configError = disabled ? ERROR_SUCCESS : GetLastError();

	// 4. 停驱动：minifilter 先按名让 FltMgr 卸载；其余（或失败时）走 SCM 停服务，最多等 6 秒。
	bool running = true;
	{
		SERVICE_STATUS_PROCESS current = {};
		DWORD needed = 0;
		if (QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
				reinterpret_cast<LPBYTE>(&current), sizeof(current), &needed)) {
			running = current.dwCurrentState != SERVICE_STOPPED;
		}
	}
	bool stopped = !running;
	DWORD stopError = ERROR_SUCCESS;
	if (!stopped && isMini) {
		// 等价于 fltmc unload；失败（比如找不到过滤器）再走 SCM 停服务。
		const HRESULT hr = FilterUnload(driver.service.c_str());
		if (SUCCEEDED(hr)) stopped = true;
		else stopError = static_cast<DWORD>(hr);
	}
	if (!stopped) {
		SERVICE_STATUS status = {};
		if (ControlService(service, SERVICE_CONTROL_STOP, &status)) {
			stopError = ERROR_SUCCESS;
			const ULONGLONG deadline = GetTickCount64() + 6000;
			for (;;) {
				SERVICE_STATUS_PROCESS current = {};
				DWORD needed = 0;
				if (QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
						reinterpret_cast<LPBYTE>(&current), sizeof(current), &needed) &&
					current.dwCurrentState == SERVICE_STOPPED) {
					stopped = true;
					break;
				}
				if (GetTickCount64() >= deadline) break;
				Sleep(100);
			}
			if (!stopped) stopError = ERROR_TIMEOUT;
		}
		else {
			stopError = GetLastError();
			if (stopError == ERROR_SERVICE_NOT_ACTIVE) {
				// 刚好已经停了，不算失败。
				stopped = true;
				stopError = ERROR_SUCCESS;
			}
		}
	}

	// 5. 删除服务注册（KSword 的卸载方案）：停下来的服务删掉注册就彻底移除；
	// 停不下来的由 SCM 标记为待删除，重启后消失。不删除 .sys 文件。
	const BOOL deleted = DeleteService(service);
	const DWORD deleteError = deleted ? ERROR_SUCCESS : GetLastError();
	const bool deleteOk = deleted || deleteError == ERROR_SERVICE_MARKED_FOR_DELETE;

	std::wstring prefix;
	for (const std::wstring& step : steps) {
		if (!prefix.empty()) prefix += L"；";
		prefix += step;
	}
	if (!prefix.empty()) prefix += L"；";
	const auto withPrefix = [&](const std::wstring& text) { return prefix + text; };

	if (deleteOk) {
		if (stopped) {
			return finish(true, withPrefix(L"已停止并删除服务注册（重启后不再加载）"));
		}
		wchar_t reason[128] = {};
		if (stopError == ERROR_TIMEOUT) wcscpy_s(reason, L"停止等待超时");
		else swprintf_s(reason, L"停止失败：错误 %lu", stopError);
		return finish(true, withPrefix(std::wstring(L"已禁用并标记删除服务注册（重启后不再加载），当前仍在运行（") + reason + L"）"));
	}
	if (disabled) {
		wchar_t text[160] = {};
		swprintf_s(text, L"已禁用（Start=4），但删除服务注册失败（错误 %lu）；重启后不再加载，服务键仍残留", deleteError);
		return finish(false, withPrefix(text));
	}
	wchar_t text[160] = {};
	swprintf_s(text, L"操作失败：写禁用错误 %lu，删除服务注册错误 %lu", configError, deleteError);
	return finish(false, withPrefix(text));
}

} // namespace DriverManager
