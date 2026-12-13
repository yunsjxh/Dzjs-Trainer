#pragma once
#include "HooksCommon.h"

// ===== GuardAntiDebug：宿主进程里被挂调试器就撤 ==============================
//
// 我们这堆 detour 全在宿主的地址空间里。谁想看清（或者拆掉）它们，最省事的
// 办法就是把调试器附加到宿主进程上：钩子表、detour 的跳转、缓冲里的原始字节
// 一览无余。
//
// 所以每趟巡查顺手问一句「我是不是正被调试」，命中的处理不是对抗，是**退出**：
// 把 detour 全部解除（VUnloadAll），我们自己不再干预宿主，剩下的交给宿主自己。
// 这也是唯一不会把宿主带崩的做法 —— 反过来去糊弄调试器，最后炸的是宿主。
//
// 判据都是进程自己的状态，不碰别人的进程，也不会误伤：
//   BeingDebugged / CheckRemoteDebuggerPresent
//   PEB->NtGlobalFlag 的堆检查位（gflags 打开时）
//   ProcessDebugPort / ProcessDebugObjectHandle（有调试对象就是被附着了）
//   当前线程的硬件断点寄存器
//
// 只在窗口化这条线上跑，自带节流。

// 巡查里每趟调一次，内部 5 秒一跳。
void VAntiDebugTick();
