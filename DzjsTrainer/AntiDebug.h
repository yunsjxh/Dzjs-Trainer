#pragma once
#include "stdafx.h"

// ===== 反调试：主程序这一侧 =================================================
//
// 钩子那边（DzjsTrainerHooks/GuardAntiDebug.cpp）跑在宿主的地址空间里，护的是
// 那堆 detour；这边护的是主程序自己：它身上有驱动加载、自保护、更新通道，
// 拿调试器挂上去以后这些都能被单步看清。
//
// 处理方式和钩子那边一致 —— 不做对抗，直接退出。检测点每 5 秒一次，判据都是
// 进程自己的状态：BeingDebugged、远程调试、PEB 堆检查位、调试端口/调试对象、
// 当前线程的硬件断点。
//
// [JTSettings] AntiDebug=0 可以关掉（自己排障时用）。默认开。

// wWinMain 里尽早调一次；内部按 ini 决定要不要起线程。
void StartAntiDebugMonitor();
