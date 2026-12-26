#pragma once
#include "stdafx.h"
#include <string>
#include <list>
#include <map>
#include <set>
#include <vector>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include "SysHlp.h"

// EduProducts.h 那张产品表里的元素类型，只有 .cpp 需要完整定义。
struct EduProduct;

enum TrainerWorkerOp {
	TrainerWorkerOpVirusBoom,
	TrainerWorkerOpVirusQuit,
	TrainerWorkerOp1,
	TrainerWorkerOpForceUnLoadVirus,
	TrainerWorkerOp2,
	TrainerWorkerOp3,
	TrainerWorkerOp4,
	TrainerWorkerOp5,
};

class TrainerWorkerCallback
{
public:
	
	enum TrainerStatus {
		TrainerStatusNotFound,
		TrainerStatusNotRunning,
		TrainerStatusUnknowProblem,
		TrainerStatusControllFailed,
		TrainerStatusControlled,
		TrainerStatusControlledAndUnLocked,
		TrainerStatusStopped
	};

	virtual void OnUpdateStudentMainInfo(bool running, LPCWSTR fullPath, DWORD pid, bool byuser) {}
	virtual void OnUpdateState(TrainerStatus status, LPCWSTR textMain, LPCWSTR textMore) {}
	// 其他电子教室宿主（自动适配注入的那些进程）有增减时回调。
	// count 是当前受控的宿主进程数，summary 形如「红蜘蛛 ×1、联想传奇 ×2」。
	// installed 是冷识别到的「已安装但没在运行」产品（如「红蜘蛛、Veyon」）。
	virtual void OnUpdateEduHosts(int count, LPCWSTR summary, LPCWSTR installed) {}
	virtual void OnResolveBlackScreenWindow() {}
	virtual void OnSimpleMessageCallback(LPCWSTR text) {}
	virtual void OnBeforeSendStartConf() {}
	virtual void OnAllowGbTop() {}
	virtual void OnShowHelp() {}
	// 被注入的教室进程里挡下了一次关机/重启/注销。api 是拦在哪个函数上
	// （ExitWindowsEx / shutdown.exe / InitiateSystemShutdownExW …），只用于日志。
	virtual void OnShutdownBlocked(LPCWSTR api) {}
	virtual void OnSwitchLockStatus(bool locked) {}
	// 进程选择器逐个注入/卸载的完成通知。可能来自后台线程，界面侧自行切回 UI 线程。
	virtual void OnCustomInjectResult(DWORD pid, bool unload, bool ok, LPCWSTR status) {}
	virtual HWND GetMainHWND() { return NULL; }
};
class TrainerWorker
{
public:
	TrainerWorker() {}
	virtual ~TrainerWorker() {}

	virtual void Init() {}
	virtual void UpdateScreenSize() {}
	virtual void InitSettings() {}

	virtual void Start() {}
	virtual void Stop() {}
	virtual bool Running() { return false; }
	virtual DWORD GetStudentMainPid() { return 0; }
	virtual void* RunOperation(TrainerWorkerOp op) { return nullptr; }
	virtual bool SwitchFakeFull() { return false; }
	virtual bool FindProcess(LPCWSTR processName, DWORD*outPid) { return false; }
	virtual bool KillProcess(DWORD pid, bool force){ return false; }

	virtual bool Kill(bool autoWork = false) { return false;  }
	virtual bool Rerun(bool autoWork = false) { return false; }

	virtual void SetUpdateInfoCallback(TrainerWorkerCallback *callback) {}
	virtual void HandleMessageFromVirus(LPCWSTR buf) {}
	virtual void SendMessageToVirus(LPCWSTR buf) {}
	virtual bool AppointStudentMainLocation(LPCWSTR fullPath) { return false; }

	// 「进程注入」：target 可以是十进制 PID，也可以是进程名（如 notepad.exe）。
	// status 返回可直接显示给用户的中文结果；实现负责位数判断、黑名单与卸载清理。
	virtual bool InjectCustomProcess(LPCWSTR target, std::wstring* status) { return false; }
	virtual bool UninjectCustomProcess(LPCWSTR target, std::wstring* status) { return false; }
	virtual std::wstring GetCustomInjectedList() { return L""; }
	// 进程选择器用 PID 查「已注入」标记。返回 bool 而不是容器，避免跨 DLL 传 STL。
	virtual bool IsCustomInjected(DWORD pid) { return false; }

	// 「自动接管其他电子教室」（EduProducts.h 里登记的产品）。关掉只是不再
	// 自动注入新进程，已经注进去的宿主保持不动，等它们退出或被手动卸载。
	virtual void SetEduCompatAutoInject(bool enabled) {}
	virtual bool GetEduCompatAutoInject() { return true; }
	virtual int GetEduHostCount() { return 0; }
	// 某一款教室挂了多少个进程；product 传空按全部算。
	virtual int GetEduHostCountOf(LPCWSTR product) { return 0; }
	virtual std::wstring GetEduHostSummary() { return L""; }
	// 结束已接管的电子教室宿主进程，返回实际结束的个数。product 为空表示全部；
	// 给具体产品名时只结束那一款。界面上的「结束电子教室」按名字逐个调。
	virtual int KillEduHosts(LPCWSTR product) { return 0; }
	// 极域学生端的 exe 找不找得到。菜单据此决定要不要给「启动电子教室」这一条。
	virtual bool IsStudentMainLocated() { return false; }
	// 极域的 StudentMain.exe 现在有没有进程在跑。菜单用它判「该给结束还是给启动」：
	// GetStudentMainPid 是 worker 两秒前的扫描结果，进程刚起来或者刚被杀掉的那一
	// 瞬间还是旧值，菜单就会给出反的那一项。
	virtual bool IsStudentMainRunningNow() { return false; }
	// 这款教室现在有没有进程在跑。和 GetEduHostCountOf 不是一回事：那个数的是
	// 「已经注入的宿主」，刚被守护拉起来、还没轮到扫描的进程不算；菜单要的是
	// 「能不能结束」，所以按进程本身判断。
	virtual bool IsEduProductRunning(LPCWSTR product) { return false; }
	// 某款教室现在能不能拉起来：记得它的学生端路径，或者它的服务/守护进程还在。
	virtual bool CanStartEduHost(LPCWSTR product) { return false; }
	// 冷识别（安装态）：进程没启动时按目录/卸载登记/服务认出产品装在哪。
	// 返回定位到的宿主 exe 全路径；没找到（或产品不在表里）返回空串。
	virtual std::wstring GetEduInstalledPath(LPCWSTR product) { return L""; }
	// 已安装但没有在运行的教室汇总（如「红蜘蛛、Veyon」）；都没装时为空。
	virtual std::wstring GetEduInstalledSummary() { return L""; }
	// 「启动」某款教室（product 为空表示全部），返回是否真的发起了启动动作。
	virtual bool StartEduHost(LPCWSTR product) { return false; }
	// 用户在「电子教室操作」里点了结束/启动。stopped 为 true 时，worker 停止
	// 对这款教室的自动接管，并且它被服务或守护重新拉起来就再收一次；直到用户
	// 点「启动」才恢复。product 为空表示全部（含极域）。
	//
	// 没有这个状态时，「结束」只杀一次进程：极域两秒后被 RunResetPid 重新找到
	// 注进去，其他教室被守护拉起来下一轮扫描又接管，界面上瞬间回到「已连接」，
	// 用户点的那一下等于没点。
	virtual void SetEduStopped(LPCWSTR product, bool stopped) {}
	// 这款教室是不是处于「用户要求结束、不自动接管」的状态。菜单据此把它的
	// 「结束」藏起来、把「启动」放出来 —— 抑制期间进程还会间歇存在，只看
	// 进程在不在就会卡在「只能结束、启动不了」。
	virtual bool IsEduStopped(LPCWSTR product) { return false; }
	// 让已注入的电子教室宿主重读 ini。界面上改了显示相关开关（信息流保护、
	// 允许监看）之后调用，否则要等宿主重启或者下一次保存设置才生效。
	virtual void SyncCustomHosts() {}
	// 异步命令：立即返回，实际动作排到后台工作线程执行。product 为空表示全部
	// 电子教室（含极域），kJiYuProductName 表示只动极域，其余按产品名。
	// 结果通过状态刷新和 OnSimpleMessageCallback 提示呈现，界面线程不再跑阻塞操作。
	virtual void RequestEndEdu(LPCWSTR product) {}
	virtual void RequestStartEdu(LPCWSTR product) {}
	// 进程选择器：把指定 PID 的注入/卸载排到后台，完成后回调 OnCustomInjectResult。
	virtual void RequestCustomInject(DWORD pid, bool unload) {}
};

#ifdef JTEXPORT

struct IncorrectStudentMainFilterData {
	DWORD pid;
	bool checked;
};

class TrainerWorkerInternal : public TrainerWorker
{
public:
	TrainerWorkerInternal();
	~TrainerWorkerInternal();

	void Init();
	void InitSettings();

	void UpdateScreenSize();

	void Start();
	void Stop();
	void StopInternal();
	bool Running() { return _Running.load(); }
	void* RunOperation(TrainerWorkerOp op);

	void SetUpdateInfoCallback(TrainerWorkerCallback *callback);
	void HandleMessageFromVirus(LPCWSTR buf);
	void SendMessageToVirus(LPCWSTR buf);
	bool AppointStudentMainLocation(LPCWSTR fullPath);
	DWORD GetStudentMainPid() override { return _StudentMainPid.load(); }

	bool InjectCustomProcess(LPCWSTR target, std::wstring* status) override;
	bool UninjectCustomProcess(LPCWSTR target, std::wstring* status) override;
	std::wstring GetCustomInjectedList() override;
	bool IsCustomInjected(DWORD pid) override;
	void SetEduCompatAutoInject(bool enabled) override;
	bool GetEduCompatAutoInject() override { return _EduCompatEnabled.load(); }
	int GetEduHostCount() override;
	int GetEduHostCountOf(LPCWSTR product) override;
	std::wstring GetEduHostSummary() override;
	// 「在跑但还没接管」的产品名，用「、」连起来。标题用：进程明明在那儿，
	// 界面不能一派「未运行」。
	std::wstring GetEduPendingSummary();
	int KillEduHosts(LPCWSTR product) override;
	bool IsStudentMainLocated() override { return _StudentMainFileLocated.load(); }
	bool IsStudentMainRunningNow() override;
	bool IsEduProductRunning(LPCWSTR product) override;
	bool CanStartEduHost(LPCWSTR product) override;
	bool StartEduHost(LPCWSTR product) override;
	std::wstring GetEduInstalledPath(LPCWSTR product) override;
	std::wstring GetEduInstalledSummary() override;
	// 冷识别（安装态）扫描：卸载登记 / 服务 / 常见安装根目录，结果缓存到
	// _EduInstalledPaths。周期 60 秒，启动时立刻扫一次。
	void RunEduInstalledScan();
	void SetEduStopped(LPCWSTR product, bool stopped) override;
	bool IsEduStopped(LPCWSTR product) override;
	void SyncCustomHosts() override;

	// 异步命令（见基类说明）。
	void RequestEndEdu(LPCWSTR product) override;
	void RequestStartEdu(LPCWSTR product) override;
	void RequestCustomInject(DWORD pid, bool unload) override;

	// 后台线程：持有 worker 的全部可变状态。界面上能读到的只有它发布的快照，
	// 这样 UI 线程永远不用等后台的慢调用（注入、扫进程、等远程线程），也就不会
	// 被标成「未响应」。
	void Dispatch(std::function<void()> task);
	void EnsureBgThread();
	void WorkerLoop();
	void PublishSnapshot();
	bool OnBgThread() const;

	// 只跑在后台线程（或启动前的调用方）上的实时版本：内部读写活的成员。
	bool InjectCustomProcessLive(LPCWSTR target, std::wstring* status);
	bool UninjectCustomProcessLive(LPCWSTR target, std::wstring* status);
	std::wstring GetCustomInjectedListLive() const;
	int GetEduHostCountLive();
	int GetEduHostCountOfLive(LPCWSTR product);
	std::wstring GetEduHostSummaryLive();
	std::wstring GetEduInstalledPathLive(LPCWSTR product);
	std::wstring GetEduInstalledSummaryLive();
	bool IsEduProductRunningLive(LPCWSTR product);
	bool CanStartEduHostLive(LPCWSTR product);
	bool IsEduStoppedLive(LPCWSTR product);
	int KillEduHostsLive(LPCWSTR product);
	bool StartEduHostLive(LPCWSTR product);
	void SetEduStoppedLive(LPCWSTR product, bool stopped);
	void SetEduCompatAutoInjectLive(bool enabled);
	void InitSettingsLive();
	void SyncCustomHostsLive();
	bool KillLive(bool autoWork);
	bool RerunLive(bool autoWork);
	void SendMessageToVirusLive(LPCWSTR buf);
	void ReportUiMessage(LPCWSTR text);

	// 扫描 EduProducts.h 里登记的学生端进程，命中就按通用宿主注入。
	// 一台机器可以同时装几套电子教室，一轮扫描会把命中的目标全部注进去。
	// 只在 _EduCompatEnabled 打开时做事，失败的目标会被压住一段时间不重试。
	void RunEduCompatInject();
	// 结束某一款教室之前先停掉拉起它的服务（红蜘蛛的 checkrs.exe 这类），
	// 否则学生端刚被杀就被重新拉起来。返回停掉的服务/进程个数。
	int StopEduGuards(const EduProduct& product);
	int StopServicesByImage(const wchar_t* exeName, const wchar_t* serviceName);
	// 「启动」那一半：先把服务拉起来（它拉起学生端时用的参数和版本都对），
	// 再恢复被挂起的守护进程，最后才按记住的路径直接拉学生端。
	int StartServicesByImage(const wchar_t* exeName, const wchar_t* serviceName);
	// 顺着宿主往上清：同目录（含子目录）的进程 + 非系统父进程。
	int SweepEduCompanions(DWORD rootPid, const std::wstring& imagePath);
	// 结束之后盯梢：产品会在几秒内把学生端重新拉起来（服务恢复、守护进程），
	// 杀完就走等于没杀。每 2 秒看一眼，重新出现就再收一次并记下父进程。
	void StepEduKillWatch();
	void EduKillWatchExtend();
	// 受控宿主有增减时通知界面。调用点只有注入成功、卸载、清理死进程三处。
	void NotifyEduHosts();

	bool Kill(bool autoWork = false);
	bool KillStAuto();
	bool Rerun(bool autoWork = false);
private:

	TrainerWorkerCallback *_Callback = nullptr;
	std::atomic<bool> _Running{ false };
	HDESK hDesktop = NULL;

	bool _VirusInstalled = false;
	std::atomic<DWORD> _StudentMainPid{ 0 };
	DWORD _MasterHelperPid = 0;
	std::wstring _StudentMainPath;
	std::atomic<bool> _StudentMainFileLocated{ false };
	bool _StudentMainFileLocatedByProcess = false;
	bool _StudentMainControlled = false;
	bool _StudentMainRunningLock = false;
	std::wstring _StatusTextMain;
	std::wstring _StatusTextMore;
	std::wstring _TopDomainPassword;

	std::list<IncorrectStudentMainFilterData> incorrectStudentMainPids;

	// 用户通过「进程注入」显式指定的目标；退出时统一卸载，不自动扩散到子进程。
	struct CustomInjectedProcess {
		DWORD pid = 0;
		std::wstring name;
		bool is64 = false;
		// 命中 EduProducts.h 的产品名（如「红蜘蛛」）。手动注入的普通进程为空，
		// 界面据此把自动接管的目标和用户自己选的分开显示。
		std::wstring product;
		// 映像完整路径。结束之后「启动」要用它把学生端拉回来，所以注入时记下。
		std::wstring path;
	};
	std::list<CustomInjectedProcess> _CustomInjected;
	// 产品名 → 学生端 exe 路径。进程被结束（记录随之删掉）之后还要靠它恢复，
	// 所以单独存一份，生命周期跟着进程走。
	std::map<std::wstring, std::wstring> _EduLaunchPaths;
	// 冷识别结果：产品名 → 已安装的宿主 exe 全路径（进程没起来也认得出来）。
	// 每 60 秒重扫一次；重扫前先校验旧路径还在，删掉的安装会被移出。
	std::map<std::wstring, std::wstring> _EduInstalledPaths;
	ULONGLONG _LastEduInstalledScan = 0;
	std::wstring _EduInstalledSummary;
	// 被我们挂起过的守护进程。NtSuspendProcess 是计数式的：同一个进程挂两次，
	// 之后一次 NtResumeProcess 救不回来。「结束」在一次操作里会走两遍守护
	// （停服务、清扫上游），靠这张表保证一个 PID 只挂一次。
	std::vector<DWORD> _EduSuspendedGuards;

	// 电子教室自动适配（见 EduProducts.h）。扫描本身有 10 秒间隔，失败目标
	// 再压 10 分钟，避免「2 秒一次的重扫」把注入失败刷满日志。
	std::atomic<bool> _EduCompatEnabled{ true };
	ULONGLONG _LastEduCompatScan = 0;
	// 「启动」之后的一小段窗口：守护进程拉起学生端要十几秒，这期间把扫描从
	// 10 秒收紧到 2 秒，进程一出现就接管，界面不用等下一轮才改口。
	ULONGLONG _EduStartWatchUntil = 0;
	// 上一轮「在跑但还没接管」的产品清单。变了才刷标题，不然每十秒重绘一次。
	std::wstring _EduPendingSummary;
	std::map<DWORD, ULONGLONG> _EduInjectBlocked;
	// 用户在「进程注入」里手动卸载过的目标：同一个进程不再自动注入回去，
	// 进程退出后自动解禁（PID 会被复用，不能用它做长期标记）。
	std::set<DWORD> _EduManualSkip;
	// 「结束电子教室」之后的盯梢状态。product 为空表示全线结束。
	bool _EduKillWatchActive = false;
	std::wstring _EduKillWatchProduct;
	std::vector<std::wstring> _EduKillWatchHosts;    // 学生端进程名（小写）
	std::vector<std::wstring> _EduKillWatchGuards;   // 上游进程名（小写）
	std::vector<std::wstring> _EduKillWatchDirectories; // 安装目录，目录内新增的一并清
	ULONGLONG _EduKillWatchDeadline = 0;             // 安静这么久就收工
	ULONGLONG _EduKillWatchHardDeadline = 0;         // 再能拉也不超过这个点
	int _EduKillWatchRounds = 0;
	// 盯梢里按进程名记「连续收不掉几次」。SYSTEM/PPL 的守护（mppgsvrc-ec-guard
	// 之类）每轮都是访问拒绝，不设上限就会每 2 秒在界面线程上重试一遍、刷满日志。
	std::map<std::wstring, int> _EduKillWatchFailStreak;
	// pid→服务名整表枚举不便宜，盯梢里缓存 15 秒，别每轮都拉一次。
	std::map<DWORD, std::wstring> _EduKillWatchServiceMap;
	ULONGLONG _EduKillWatchServiceMapAt = 0;
	// 用户点了「结束」之后不再自动接管的目标。极域单独一个开关（它不在产品
	// 表里），其他教室按产品名记。启动对应产品、或者重启程序时清掉。
	//
	// 这些状态下 worker 会继续收被拉起来的进程，日志按 30 秒限流：守护进程
	// 每几秒拉一次的话，不限流会把日志刷成一片。
	bool _UserStopJiYu = false;
	ULONGLONG _LastJiYuStopLog = 0;
	std::set<std::wstring> _UserStopProducts;
	std::map<std::wstring, ULONGLONG> _LastEduStopLog;
	// 64 位注入助手的等待上限。手动注入时用户知道自己在等，给足 40 秒；
	// 自动扫描是后台行为，卡住的是界面线程，所以压到几秒就放弃、下一轮再试。
	DWORD _Injector64TimeoutMs = 40000;
	// 32 位注入和远程卸载旧钩子也在界面线程上等。手动操作给 5 秒；自动扫描
	// 期间由 RunEduCompatInject 收紧到 1.5 秒，卡死的宿主不能把窗口钉住。
	DWORD _InjectDllTimeoutMs = 5000;
	DWORD _StaleUnloadTimeoutMs = 5000;

	// ---- 后台工作线程与界面快照 ----
	// 全部可变状态归后台线程独占；界面线程只读 PublishSnapshot() 发布的副本。
	// 界面上的重活（周期扫描、注入、结束教室、发消息）经 Dispatch() 排队到
	// 后台线程串行执行，UI 线程永远不等待后台，所以不会被判「未响应」。
	std::thread _bgThread;
	std::mutex _bgMutex;
	std::condition_variable _bgCv;
	std::deque<std::function<void()>> _bgTasks;
	bool _bgStop = false;
	std::atomic<bool> _bgThreadAlive{ false };
	std::atomic<DWORD> _bgThreadId{ 0 };
	std::atomic<bool> _bgActive{ false };
	ULONGLONG _bgNextReset = 0;
	ULONGLONG _bgNextCk = 0;
	ULONGLONG _bgNextNetUnblock = 0;   // 周期重查极域驱动是否被重新装回
	int _lastNetUnblockCode[4] = { 2, 2, 2, 2 };   // 各驱动上次解除结果，避免反复写同一条日志
	// 界面读用的快照（_snapMutex 保护；只做拷贝/读取，不在锁里做任何系统调用）。
	struct SharedSnapshot {
		std::wstring customInjectedList;
		std::wstring eduHostSummary;
		std::map<std::wstring, int> eduHostCounts;          // 产品名 → 受控宿主数
		std::map<std::wstring, std::wstring> eduInstalledPaths;
		std::map<std::wstring, std::wstring> eduLaunchPaths;
		std::set<std::wstring> userStopProducts;
		bool userStopJiYu = false;
		std::vector<CustomInjectedProcess> customInjected;
	};
	mutable std::mutex _snapMutex;
	SharedSnapshot _snap;
	bool ResolveCustomTarget(LPCWSTR target, DWORD* outPid, std::wstring* outName, std::wstring* status);
	bool IsSelfCustomTarget(DWORD pid, LPCWSTR name, std::wstring* status);
	bool DetectTargetBitness(DWORD pid, bool* outIs64, std::wstring* status);
	bool RunInjector64(DWORD pid, LPCWSTR dllPath, bool unload, std::wstring* status);
	void UnloadAllCustomInjected();

	HHOOK hMsgBoxHook;
	HWND hWndMain;

	bool setAllowGbTop = false;
	bool setAutoIncludeFullWindow = false;
	int setCkInterval = 3100;
	int screenWidth, screenHeight;
	bool gbFullManual = false;

	int _ControlHandshakeAttempts = 0;

	bool _FakeFull = false;
	bool _LastResoveBroadcastWindow = false, _LastResoveBlackScreenWindow = false;
	bool _FirstBlackScreenWindow = false;
	int _LastResolveWindowCount = 0;
	bool _FakeBroadcastFull = false, _FakeBlackScreenFull = false;
	HWND _CurrentBroadcastWnd, _CurrentBlackScreenWnd;

	bool RunCk();
	void RunResetPid();

	/* Locate and found*/

	bool FlushProcess();
	void ClearProcess();
	bool FindProcess(LPCWSTR processName, DWORD*outPid);
	bool KillProcess(DWORD pid, bool force);

	bool ReadTopDomanPassword(BOOL forceKnock);
	bool LocateStudentMainLocation();
	bool LocateStudentMain(DWORD *outFirstPid);
	bool LocateMasterHelper(DWORD *outFirstPid);
	bool CheckPidFilterd(DWORD pid);
	void AddFilterdPid(DWORD pid);
	void ClearFilterdPid();

	/* Update ui*/

	void UpdateStudentMainInfo(bool byuser);
	void UpdateState();

	/*Virus*/

	bool InstallVirus();
	bool InstallVirusForMaster();
	bool InjectDll(DWORD pid, LPCWSTR dllPath);
	bool UnInjectDll(DWORD pid, LPCWSTR moduleName);
	// 注入前检查目标里已加载的同名钩子模块。LoadLibrary 对同名模块只加引用
	// 计数，磁盘上的 DLL 换了新版也进不去进程 —— 见实现处的说明。
	bool ClearStaleHookModule(DWORD pid, LPCWSTR dllPath);
	bool UnLoadAllVirus();
	// 循环停删极域过滤驱动：TDNetFilter / TDKeybd / TDFileFilter / TDProcHook
	bool UnLoadJiYuDrivers();
	// 打开即解除：停删极域驱动 + 复位 USB/可移动存储与常见系统限制策略
	void AutoUnlockRestrictions();
	bool UnLoadJiYuProtectDriver();

	/*Window resolver*/

	bool SwitchFakeFull();
	void FakeFull(bool fk);
	void ManualFull(bool fk);
	void ManualTop(bool fk);
	bool ChecIsJIYuWindow(HWND hWnd, LPDWORD outPid, LPDWORD outTid);
	bool CheckIsTargetWindow(LPWSTR text, HWND hWnd);
	bool CheckWindowTextIsGb(const wchar_t* text);
	void FixWindow(HWND hWnd, LPWSTR text);

	static TrainerWorkerInternal * currentTrainerWorker;

	static BOOL CALLBACK EnumWindowsProc(HWND hWnd, LPARAM lParam);
	static VOID CALLBACK TimerProc(HWND, UINT, UINT_PTR, DWORD);
	static VOID CALLBACK MsgBoxCallback(LPHELPINFO lpHelpInfo);
	static LRESULT CALLBACK CBTProc(int nCode, WPARAM wParam, LPARAM lParam);
};

#endif

bool UnDecryptJiyuKnock(BYTE * Data, DWORD cbData, WCHAR *ss);
