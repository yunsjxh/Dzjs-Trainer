// 驱动管理页的数据层：纯用户态枚举内核驱动服务、挂载点和签名归属，
// 以及停用/卸载非微软签名的驱动。不加载自己的驱动，也不碰内核。
#pragma once

#include <windows.h>
#include <string>
#include <vector>

enum class DmTrust {
	Microsoft = 0,   // 微软官方签名，或系统内置（没有 ImagePath）
	ThirdParty = 1,  // 非微软签名（含证书链没通过的第三方签名）
	Unsigned = 2,    // 有映像文件，但没有任何可用签名
	Missing = 3      // 有 ImagePath，但文件找不到
};

enum class DmAttachKind {
	MiniFilter = 0,   // FltMgr minifilter
	LegacyFilter = 1, // FltMgr 旧式文件过滤
	ClassFilter = 2,  // Control\Class 的 UpperFilters / LowerFilters
	NdisFilter = 3,   // NDIS 轻量过滤（LWF）
	WfpFilter = 4     // WFP 网络过滤提供程序（callout / filter driver）
};

struct DmAttachment {
	DmAttachKind kind = DmAttachKind::MiniFilter;
	std::wstring text;   // 展示文本，例如「minifilter · altitude 370033 · 4 个实例」
};

struct DmDriver {
	std::wstring service;                 // 服务名（Services 子键 / SCM 服务名）
	std::wstring displayName;
	std::wstring imagePath;               // ImagePath 原值
	std::wstring resolvedPath;            // 解析出的绝对路径（可能不存在）
	std::wstring signer;                  // Authenticode 签名主体（带状态说明）
	DmTrust trust = DmTrust::Missing;
	LONG trustStatus = 0;                 // WinVerifyTrust 原始返回值
	DWORD start = 4;
	DWORD serviceType = 0;
	bool running = false;                 // SCM 回报当前状态是否 RUNNING
	bool canUnload = false;               // 非微软签名、有对应服务且无安全阻塞时才提供卸载
	std::vector<DmAttachment> attachments; // 挂载点；非空 = 挂在设备栈/过滤栈上
	std::wstring unloadBlock;             // 非空 = 不提供卸载的原因
	std::wstring purpose;                 // 推测用途，例如「USB 存储过滤 · 大概率限制 U 盘」
	std::wstring vendor;                  // 归属产品 / 厂商，识别不出时为空
};

struct DmScanResult {
	// 已排序：风险挂载（非微软在前）→ 其他第三方签名（含未签名）→ 微软官方签名
	std::vector<DmDriver> drivers;
	int riskCount = 0;          // 挂在设备栈上的数量
	int thirdPartyCount = 0;    // 未挂载的非微软签名驱动数量
	int microsoftCount = 0;     // 未挂载的微软官方签名驱动数量
	int unloadableCount = 0;    // canUnload 的数量（Start=0/1、NDIS 绑定等不计）
	std::wstring scanNote;      // 扫描过程中的异常说明，正常时为空
	unsigned long long elapsedMs = 0;
};

namespace DriverManager {
	// 全量扫描。可在后台线程调用，不碰窗口和 GDI。
	void Scan(DmScanResult* result);
	// 停止并禁用非微软签名的驱动。成功返回 true，message 为结果或失败原因。
	// 安全约束：Start=0/1 与 NDIS 绑定直接拒绝；类过滤先移出类 Upper/LowerFilters
	// 引用再禁用；停止失败时只禁用不破坏引用，重启后生效。
	bool Unload(const DmDriver& driver, std::wstring* message);
}
