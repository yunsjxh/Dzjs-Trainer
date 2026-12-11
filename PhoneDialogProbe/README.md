# PhoneDialogProbe

用于观察 `about.exe` 中 WinForms 电话输入对话框的独立诊断 DLL。它记录新建或发生变化的顶层窗口、子控件及界面状态变化顺序，日志写入 `%TEMP%\PhoneDialogProbe-<pid>.log`。

探针在目标进程内运行，保留原有校验行为，不会提供结束进程的授权。它不参与 Dzjs Trainer 主程序的常规构建。

## 构建与使用

需要 Windows、CMake 3.20 或更新版本，以及 Visual Studio C++ 工具链。原诊断目标为 x86，在本目录运行：

```powershell
cmake -S . -B build-win32 -A Win32
cmake --build build-win32 --config Release
```

使用同为 x86 的 `DllInjector` 加载生成的 `PhoneDialogProbe.dll`，再打开对话框并输入测试值。日志按目标 PID 分开，写入操作发生在目标进程内。

建议在可还原的虚拟机中以普通用户运行样本，必要时配合 Process Monitor 或 API Monitor 收集记录。构建和注入端的位数必须与目标一致。
