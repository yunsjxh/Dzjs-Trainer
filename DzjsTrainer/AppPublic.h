#pragma once

#include "Logger.h"
#include "SettingHlp.h"
#include "TrainerWorker.h" 
#include "JyUdpAttack.h" 

#define CURRENT_VERSION "1.0.9.2"

// 进程启动最早期（wWinMain 里、任何驱动加载与权限提升之前）那一次 SSPI 预热的
// 返回值，0xFFFFFFFF 表示没跑过。那行日志写在日志文件打开之前，落不了盘，
// 所以结果留在这里，等更新探测线程连同它自己的复测一起记下来。
extern unsigned g_sspiEarlySchannel;
extern unsigned g_sspiEarlyNegotiate;

#define FAST_STR_BINDER(str, fstr, size, ...) WCHAR str[size]; swprintf_s(str, fstr, __VA_ARGS__)

#define PART_INI -1
#define PART_MAIN 0
#define PART_LOG 1
#define PART_HOOKER 3
#define PART_DRIVER 4
// 「进程注入」：64 位目标进程要用 x64 版 hooks DLL + 64 位注入助手，
// 两者都作为 BIN 资源内嵌，运行时释放到主程序同目录。
#define PART_HOOKER64 6
#define PART_INJECTOR64 7



enum EXTRACT_RES {
	ExtractUnknow,
	ExtractCreateFileError,
	ExtractWriteFileError,
	ExtractReadResError,
	ExtractSuccess
};
enum AppOperation {
	AppOperation1,
	AppOperation2,
	AppOperation3,
	AppOperationKShutdown,
	AppOperationKReboot,
	AppOperationUnLoadDriver,
	AppOperationForceLoadDriver,
};

class JTApp
{
public:

	/*
		ж��
	*/
	virtual void UnInstall() {}

	/*
		�ͷ�ģ����Դ���ļ�
		[resModule] ��Դ����ģ��
		[resId] ��Դid
		[resType] ��Դ����
		[extractTo] �ļ�·��
	*/
	virtual EXTRACT_RES InstallResFile(HINSTANCE resModule, LPWSTR resId, LPCWSTR resType, LPCWSTR extractTo) { return EXTRACT_RES::ExtractUnknow; }

	//��������в����Ƿ����ĳ������
	virtual bool IsCommandExists(LPCWSTR cmd) { return false; }

	//��ȡ�����в�������
	virtual LPWSTR *GetCommandLineArray() { return nullptr; }
	//��ȡ�����в��������С
	virtual int GetCommandLineArraySize() { return 0; }

	virtual LPCWSTR MakeFromSourceArg(LPCWSTR arg) { return nullptr; }



	virtual void LoadDriver() {}

	/*
		���������в����������е�λ��
		[szArgList] �����в�������
		[argCount] �����в��������С
		[arg] Ҫ���������в���
		[����] ����ҵ����������������򷵻�-1
	*/
	virtual int FindArgInCommandLine(LPWSTR *szArgList, int argCount, const wchar_t * arg) { return 0; }

	/*
		���г���
	*/
	virtual int Run(int nCmdShow) { return 0; }
	virtual int GetResult() { return 0; }
	virtual void Exit(int code) {  }

	virtual LPVOID RunOperation(AppOperation op) { return nullptr; }

	/*
		��ȡ��ǰ���� HINSTANCE
	*/
	virtual HINSTANCE GetInstance() { return nullptr; }

	/*
		��ȡ��������λ��
		[partId] ��������
	*/
	virtual LPCWSTR GetPartFullPath(int partId) { return nullptr; }

	//��ȡ��ǰ��������·��
	virtual LPCWSTR GetFullPath() { return nullptr; }
	//��ȡ��ǰ����Ŀ¼
	virtual LPCWSTR GetCurrentDir() { return nullptr; }
	virtual LPCWSTR GetSourceInstallerPath() { return nullptr; }
	
	virtual int GetAppShowCmd() { return 0; };
	virtual bool GetAppIsHiddenMode() { return false; };

	virtual LPCWSTR GetStartupErr() { return nullptr; }

	virtual JyUdpAttack* GetJyUdpAttack() { return nullptr; };
	virtual Logger* GetLogger() { return nullptr; };
	virtual SettingHlp* GetSettings() { return nullptr; };
	virtual bool GetSelfProtect() { return false; }
	virtual TrainerWorker* GetTrainerWorker() { return nullptr; };
};

// Stable accessors for code linked from a separate static library. Keeping
// these calls non-virtual avoids coupling the UI library to JTApp's vtable ABI.
extern "C" HINSTANCE JTAppGetInstanceDirect();
extern "C" int JTAppGetShowCmdDirect();
extern "C" Logger* JTAppGetLoggerDirect();
extern "C" SettingHlp* JTAppGetSettingsDirect();
extern "C" TrainerWorker* JTAppGetTrainerWorkerDirect();
extern "C" LPVOID JTAppRunOperationDirect(AppOperation op);
extern "C" BOOL JTAppRequestRepositoryCleanupDirect();

// 驱动管理页的 DriverObject 强拆（绕过 SCM / FltMgr 的停止握手，直接对内核对象下手）。
// 返回 FALSE 表示请求没送到驱动（驱动未加载、句柄无效等）；返回 TRUE 时看各输出字段：
// status / detailStatus 为 NTSTATUS，stage 1=已解析 2=已封入口 3=已调 DriverUnload
// 4=已删设备 5=完成，resultFlags bit0=调用过 DriverUnload bit1=已设临时对象。
struct JTAppForceUnloadResult {
	LONG status;
	LONG detailStatus;
	ULONG stage;
	ULONG resultFlags;
	ULONG devicesDeleted;
};
extern "C" BOOL JTAppForceUnloadDriverDirect(LPCWSTR driverName, JTAppForceUnloadResult* result);
// Direct accessors used by the separately-built UI library. These avoid
// depending on JTApp's virtual-table layout across library rebuilds.
extern "C" LPCWSTR JTAppGetIniPathDirect();
extern "C" LPCWSTR JTAppGetCurrentDirDirect();
extern "C" LPCWSTR JTAppGetSourceInstallerPathDirect();
extern "C" LPCWSTR JTAppGetDriverServiceNameDirect();

// 用户许可协议：不再在 UI 创建之前弹原生对话框；驱动仍先由
// PrepareAndStartProtectionEarly 加载，主界面在启动画面播完后用自绘伪窗口询问。
// Pending=本次启动还需要询问（安装模式/已同意时返回 FALSE）；
// Accept=用户同意并写入 ini；Decline=卸载本次启动已加载的主驱动（供拒绝后退出）。
extern "C" BOOL JTAppAgreementPendingDirect();
extern "C" BOOL JTAppAgreementAcceptDirect();
extern "C" BOOL JTAppAgreementDeclineDirect();

// 教师端反控界面（JiYuTeacherGui.exe）内嵌在 exe 的 BIN 资源里，第一次用到时
// 释放到 <exe目录>\TeacherEndpoint\。磁盘上已经有一份就原样返回，不覆盖。
// 返回值在进程生命周期内有效，失败返回 nullptr。
extern "C" LPCWSTR JTAppEnsureTeacherGuiDirect();
// 上面那个函数失败时写下的原因（路径 + 错误码），成功时返回 nullptr。
extern "C" LPCWSTR JTAppTeacherGuiFailureDirect();
