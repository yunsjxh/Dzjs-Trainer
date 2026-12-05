# PhoneDialogProbe

`PhoneDialogProbe.dll` is an x86 process-local diagnostic DLL for the `about.exe`
WinForms phone dialog. It records newly created or changed top-level windows and
their child controls to `%TEMP%\\PhoneDialogProbe-<pid>.log`.

The probe leaves validation unchanged and does not authorize terminating
processes. Its log identifies the WinForms window, the input control, and the
order of UI state changes for isolated observation of managed validation.
Run the sample without administrator rights in a disposable VM while collecting
traces with Process Monitor/API Monitor.

Build for the target architecture:

```powershell
cmake -S . -B build-win32 -G "Visual Studio 17 2022" -A Win32
cmake --build build-win32 --config Release
```

Inject the resulting DLL through the existing x86 `DllInjector` module, then open
the dialog and enter a test value. The resulting log is per-process and is written
inside the target process.
