# DllInjector

Windows DLL 注入与卸载模块，最初从上游的 `TrainerWorker.cpp` 提取。它只依赖 Windows SDK，使用 `LoadLibraryW` / `CreateRemoteThread` 加载 DLL。当前主程序直接编译本目录的源码，调用逻辑见 [`../TrainerWorker.cpp`](../TrainerWorker.cpp)。

## API

- `InjectDll(DWORD process_id, const wchar_t* dll_path)`：打开目标进程并加载 DLL；相对路径会先转换为绝对路径。
- `UnloadDll(DWORD process_id, const wchar_t* module_name)`：查找目标模块并调用 `FreeLibrary`。
- 两个操作均提供接收已有进程句柄的重载；调用方仍拥有该句柄。
- `Result.error` 是 Win32 错误码，`Result.remote_exit_code` 是远程线程退出码。

注入器与目标进程必须采用相同架构，例如 x86 对 x86、x64 对 x64。调用方也必须拥有打开目标进程及创建远程线程的权限。

## 构建

主项目不需要先独立构建此静态库。要单独使用时，安装 CMake 3.20 或更新版本，在本目录的 VS 开发者终端执行：

```powershell
cmake -S . -B build -A Win32
cmake --build build --config Release
```

上例生成 x86 库；目标为 64 位时，用独立构建目录并将 `-A Win32` 改为 `-A x64`。本模块的 `UnloadDll` 只负责调用 `FreeLibrary`；Dzjs Trainer 的 Hooks 还需要先完成 `VUnloadAll()` 清理，不能直接跳过该步骤。

本模块采用同目录 `LICENSE` 中的 MIT 许可。
