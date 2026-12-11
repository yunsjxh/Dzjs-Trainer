#pragma once
// ============================================================================
// DxgiCapture.h —— 通用 DXGI 桌面复制（Desktop Duplication）接管
//
// 为什么要有这一条：
//   帧替换原来只有两个落点 —— 极域 DispFilter.dll 的序号导出，和 GDI32 的
//   BitBlt/StretchBlt。前一个是极域私有实现，后一个覆盖「用 GDI 抓屏」的产品。
//   剩下的产品（红蜘蛛新版、伽卡他卡新版、以及任何把 DXGI 桌面复制自己封一层
//   的东西）两条都不走：它们调的是 IDXGIOutputDuplication 接口本身。
//
// 钩哪一层：
//   · IDXGIOutput1..6 的 vtable —— DuplicateOutput / DuplicateOutput1。这几个是
//     导出函数拿不到的 COM 方法，但 vtable 位置由接口定义固定（继承只在末尾
//     追加），所以按接口表打槽。表是进程内共享的，改一次对已经创建好的实例
//     同样生效 —— 注入晚于宿主建 factory 也不会漏。
//   · 拿到 IDXGIOutputDuplication 之后再改它那张表：AcquireNextFrame 写替换帧、
//     GetFrameDirtyRects 报整屏。
//
// 不做的事：
//   · 不主动 LoadLibrary("dxgi.dll")。宿主没加载就说明它不走 DXGI，硬拉进来
//     会改模块列表，反而给反外挂留下特征。用后台线程等它自己出现。
//   · 不动 ReleaseFrame，不改帧语义，超时该怎么返回还怎么返回（提帧率是另一
//     件事，见 DzjsTrainerHooks.cpp 的 DispDXGI 节拍接管）。
// ============================================================================

#ifndef DZJS_DXGI_CAPTURE_H
#define DZJS_DXGI_CAPTURE_H

// 幂等启动。宿主已加载 dxgi.dll 时同步装一次，否则起一个等待线程。
// 返回 false 只表示「这次没开始」，不代表以后不会装。
bool VDxgiCaptureStart();

// 还原所有被改写的 vtable 槽。内部会先置卸载标记、等在飞调用归零，
// 再逐个写回原始函数指针 —— 与 inline 钩的 DisableAll + WaitForDrain 同一语义。
bool VDxgiCaptureUninstall();

bool VDxgiCaptureInstalled();

// 由 DzjsTrainerHooks.cpp 实现：把当前替换帧铺满一块 w×h 的 BGRA8 缓冲
// （stride 是目标缓冲的行跨，DXGI 的 staging 纹理通常带对齐填充）。
// 没有替换帧时返回 false，调用方应保持原样。
bool VFillReplacementBgraOutput(BYTE* dst, LONG stride, LONG w, LONG h);

#endif // DZJS_DXGI_CAPTURE_H
