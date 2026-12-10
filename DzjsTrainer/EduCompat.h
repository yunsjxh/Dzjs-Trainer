#pragma once
// 其他电子教室产品的处理层：识别 → 停服务 → 结束进程 → 解除限制。
//
// 极域那条线有自己的 PID/握手/自保护逻辑，不走这里；这里只处理
// EduProducts.h 里登记的产品，动作全部显式、可单独调用、可只读探测。

#include <windows.h>
#include <string>
#include <vector>

#include "EduProducts.h"

namespace edu {

struct Detected {
	const EduProduct* product = nullptr;
	DWORD pid = 0;
	std::wstring path;
};

// 枚举当前正在运行的产品学生端（按 EduProducts.h 的规则匹配）。
std::vector<Detected> DetectRunning();

// 停止产品自带的服务（只停 EduProduct::services 里登记过的）。
// report 返回每个服务的处理结果，便于写日志。
bool StopServices(const EduProduct& product, std::wstring* report);

// 结束该产品当前运行的学生端进程。识别规则与 DetectRunning 一致，
// 不会碰规则之外的进程。
bool EndProcesses(const EduProduct& product, std::wstring* report);

// 解除常见的学生端限制：任务管理器、CMD、运行、注册表编辑器、右键菜单。
// 只删策略值，不写新策略；返回被修改的项数。
int LiftRestrictions(std::wstring* report);

// 按名字找产品（大小写不敏感，支持中文名与英文名）。
const EduProduct* FindProduct(const std::wstring& name);

// 机房管理助手临时密码。算法来源：MythwareToolkit（BengbuGuards/MythwareToolkit）。
// family: 0=<10.0, 1=10.0~11.0, 2=11.0 首个发布, 3=11.06 第三版~12.0（默认）。
std::wstring JiFangTempPassword(int family, const SYSTEMTIME& date, const std::wstring& computerName);

// 机房管理助手 7.5+ 的随机名进程：名字长度 >= 8、点号前只含 f..v、
// 位于 Program Files 下，且不是 smss/sihost/spoolsv。
// 判定逻辑与 MythwareToolkit 的 assistant.cpp 一致。
DWORD FindJiFangRandomProcess(std::wstring* nameOut);

// 极域 U 盘限制：服务 TDFileFilter。deleteService=true 时会删除服务（不可逆）。
bool RemoveUsbRestriction(bool deleteService, std::wstring* report);

} // namespace edu
