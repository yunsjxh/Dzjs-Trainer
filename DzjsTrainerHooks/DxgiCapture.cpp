#include "stdafx.h"
#include "HooksCommon.h"
#include "DxgiCapture.h"

// d3d11.h / dxgi1_6.h 只用到接口声明和 __uuidof，不调用任何导出函数：
// 不链接 d3d11.lib、dxgi.lib，避免宿主里多一条 d3d11.dll 的静态导入。
#include <d3d11.h>
#include <dxgi1_6.h>

namespace {

// ---------------------------------------------------------------------------
// vtable 槽补丁记录
//
// 和 g_LdmIatPatches 是同一类东西：改的不是指令而是函数指针槽，卸载时要写回。
// 区别在于这里的槽在 dxgi.dll 的只读段里，属于**进程共享的接口表** —— 改一次
// 所有同接口实例都命中，所以记录是「槽地址 → 原函数」，不是「模块 + 偏移」。
// ---------------------------------------------------------------------------
struct VtblPatch {
	void** slot;
	void*  orig;
};

std::vector<VtblPatch> g_patches;
SRWLOCK g_patchLock = SRWLOCK_INIT;

volatile LONG g_started   = 0;   // Start 只跑一次
volatile LONG g_installed = 0;   // 输出表已打过槽
volatile LONG g_unloading = 0;
volatile LONG g_inflight  = 0;   // 正在我们钩子里的调用数（等价 DetourScope）
volatile LONG g_dupPatched = 0;
volatile LONG g_acquireLog = 0;

HANDLE g_stopEvent   = nullptr;
HANDLE g_retryThread = nullptr;
HANDLE g_shareThread = nullptr;

// [JTSettings] DxgiRewrite：0 = 完全不装，1 = 装钩子只记日志，2 = 装钩子并改写像素。
// 通用默认 0 是刻意的：改的是宿主的 D3D11 设备上下文，在没确认目标机真走 DXGI 之前，
// 连槽都不要打 —— 打错了是宿主采集失效，不是我们自己出问题。
// Veyon 例外：veyon-server.exe 用内置 UltraVNC 的服务端，抓屏走 ddengine64.dll
// 的 DXGI 桌面复制（IDXGIOutputDuplication），GDI 截屏钩子碰不到；worker 同属
// Veyon 也按 2 处理。WeeBack 的 scrsender.exe 同样同时有 GDI 与 DXGI 两条采集
// 路径（CDxgiDesktopCapture / CGdiDesktopCapture），默认也按 2 处理。
// 矩联电子教室（MatrixClass）的学生端 matrixclass-student.exe 同样先走 DXGI
// 桌面复制、失败才退回 GDI BitBlt（internal/media/capture_windows.go），
// 默认也按 2 处理。
// ini 里显式写了 DxgiRewrite 时仍以 ini 为准。
int g_rewrite = 0;
bool g_rewritePixels = false;

static bool VHostDefaultsDxgiRewrite()
{
	WCHAR path[MAX_PATH] = {};
	const DWORD n = GetModuleFileNameW(nullptr, path, _countof(path));
	if (n == 0 || n >= _countof(path)) return false;
	const WCHAR* base = wcsrchr(path, L'\\');
	base = base ? base + 1 : path;
	return _wcsicmp(base, L"veyon-server.exe") == 0
		|| _wcsicmp(base, L"veyon-worker.exe") == 0
		|| _wcsicmp(base, L"scrsender.exe") == 0
		|| _wcsicmp(base, L"matrixclass-student.exe") == 0;
}

typedef HRESULT (STDMETHODCALLTYPE *fnDuplicateOutput)(IDXGIOutput1*, IUnknown*, IDXGIOutputDuplication**);
typedef HRESULT (STDMETHODCALLTYPE *fnDuplicateOutput1)(IDXGIOutput5*, IUnknown*, UINT, const DXGI_FORMAT*, IDXGIOutputDuplication**);
typedef HRESULT (STDMETHODCALLTYPE *fnAcquireNextFrame)(IDXGIOutputDuplication*, UINT, DXGI_OUTDUPL_FRAME_INFO*, IDXGIResource**);
typedef HRESULT (STDMETHODCALLTYPE *fnGetFrameDirtyRects)(IDXGIOutputDuplication*, UINT, RECT*, UINT*);

fnDuplicateOutput    g_origDuplicateOutput    = nullptr;
fnDuplicateOutput1   g_origDuplicateOutput1   = nullptr;
fnAcquireNextFrame   g_origAcquireNextFrame   = nullptr;
fnGetFrameDirtyRects g_origGetFrameDirtyRects = nullptr;

// staging 纹理：替换帧要先落到 CPU 可写的纹理，再 CopyResource 回 dup 纹理。
// 按 device + 尺寸缓存，切屏/换显卡时重建。
SRWLOCK g_stageLock = SRWLOCK_INIT;
ID3D11Device*        g_stageDev = nullptr;
ID3D11Texture2D*     g_stageTex = nullptr;
UINT                 g_stageW = 0;
UINT                 g_stageH = 0;

// ---------------------------------------------------------------------------
// vtable 槽偏移
//
// 按 SDK 头文件里的声明顺序直接数槽位，槽是「接口指针 + 索引 * sizeof(void*)」。
// 不再用「虚成员函数指针里藏着 vtable 偏移」的写法 —— MSVC 只在 x64 按
// 「偏移|1」编码，x86 是指向 thunk 的代码地址，同一份源码两边算出来的不是一个
// 东西，之前数错槽位（19 当成 DuplicateOutput，实际是 GetDisplayModeList1）
// 导致整条链一次都没命中。
//
// IDXGIOutput1：IUnknown 3 + IDXGIObject 4 + IDXGIOutput 12 = 19 项，
//   GetDisplayModeList1(19) / FindClosestMatchingMode1(20) /
//   GetDisplaySurfaceData1(21) / DuplicateOutput(22)。
// IDXGIOutput2/3/4 各补 1 个方法；IDXGIOutput5 的 DuplicateOutput1 排第 26。
// IDXGIOutputDuplication：QueryInterface..GetDesc 占 0..7，
//   AcquireNextFrame(8) / GetFrameDirtyRects(9)。
// ---------------------------------------------------------------------------
size_t VDuplicateOutputSlot()    { return 22 * sizeof(void*); }
size_t VDuplicateOutput1Slot()   { return 26 * sizeof(void*); }
size_t VAcquireNextFrameSlot()   { return 8 * sizeof(void*); }
size_t VGetFrameDirtyRectsSlot() { return 9 * sizeof(void*); }

// ---------------------------------------------------------------------------
// 槽改写 / 还原
// ---------------------------------------------------------------------------
bool VPatchSlot(void** vtbl, size_t offset, void* detour, void** original)
{
	if (!vtbl || !detour) return false;
	void** slot = (void**)((BYTE*)vtbl + offset);

	AcquireSRWLockExclusive(&g_patchLock);
	for (size_t i = 0; i < g_patches.size(); ++i) {
		if (g_patches[i].slot == slot) {
			ReleaseSRWLockExclusive(&g_patchLock);
			return true;   // 同一张表只改一次
		}
	}

	void* orig = *slot;
	DWORD oldProt = 0;
	if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
		ReleaseSRWLockExclusive(&g_patchLock);
		VDebugLog(L"DxgiCapture VirtualProtect failed slot=%p err=%lu", slot, GetLastError());
		return false;
	}
	*slot = detour;
	VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
	FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));

	VtblPatch rec = { slot, orig };
	g_patches.push_back(rec);
	ReleaseSRWLockExclusive(&g_patchLock);

	if (original && !*original) *original = orig;
	return true;
}

HRESULT STDMETHODCALLTYPE hkDuplicateOutput(IDXGIOutput1*, IUnknown*, IDXGIOutputDuplication**);
HRESULT STDMETHODCALLTYPE hkDuplicateOutput1(IDXGIOutput5*, IUnknown*, UINT, const DXGI_FORMAT*, IDXGIOutputDuplication**);
HRESULT STDMETHODCALLTYPE hkAcquireNextFrame(IDXGIOutputDuplication*, UINT, DXGI_OUTDUPL_FRAME_INFO*, IDXGIResource**);
HRESULT STDMETHODCALLTYPE hkGetFrameDirtyRects(IDXGIOutputDuplication*, UINT, RECT*, UINT*);

void VRecordSharedDupVtable(void** vtbl);

// ---------------------------------------------------------------------------
// duplication 表：拿到实例之后才打得进去
// ---------------------------------------------------------------------------
void VPatchDuplicationTable(IDXGIOutputDuplication* dup)
{
	if (!dup) return;
	void** vtbl = *(void***)dup;
	const bool a = VPatchSlot(vtbl, VAcquireNextFrameSlot(), (void*)hkAcquireNextFrame, (void**)&g_origAcquireNextFrame);
	const bool d = VPatchSlot(vtbl, VGetFrameDirtyRectsSlot(), (void*)hkGetFrameDirtyRects, (void**)&g_origGetFrameDirtyRects);
	InterlockedExchange(&g_dupPatched, 1);
	VRecordSharedDupVtable(vtbl);
	static volatile LONG s_log = 0;
	if (InterlockedIncrement(&s_log) <= 3)
		VDebugLog(L"DxgiCapture duplication vtbl=%p acquire=%d dirty=%d", vtbl, a ? 1 : 0, d ? 1 : 0);
}

// 对单个派生接口表打槽。宿主通常直接 QI IDXGIOutput5/6，也可能只用
// IDXGIOutput1，所以每一层都要过一遍：接口表按接口分开，不共享。
// 返回 1 表示这张表至少改了一个槽。
int VPatchOneOutputInterface(IDXGIOutput* output, REFIID iid, bool hasDuplicateOutput1)
{
	void* iface = nullptr;
	if (FAILED(output->QueryInterface(iid, &iface)) || !iface) return 0;

	void** vtbl = *(void***)iface;
	int patched = 0;
	if (VPatchSlot(vtbl, VDuplicateOutputSlot(), (void*)hkDuplicateOutput, (void**)&g_origDuplicateOutput))
		++patched;
	if (hasDuplicateOutput1 &&
		VPatchSlot(vtbl, VDuplicateOutput1Slot(), (void*)hkDuplicateOutput1, (void**)&g_origDuplicateOutput1))
		++patched;

	// Release 槽没被改，直接走 vtable[2]
	((IUnknown*)iface)->Release();
	return patched;
}

// 对一个 IDXGIOutput 的所有派生接口表打槽。返回改成功的槽数。
int VPatchOutput(IDXGIOutput* output)
{
	int patched = 0;
	patched += VPatchOneOutputInterface(output, __uuidof(IDXGIOutput1), false);
	patched += VPatchOneOutputInterface(output, __uuidof(IDXGIOutput2), false);
	patched += VPatchOneOutputInterface(output, __uuidof(IDXGIOutput3), false);
	patched += VPatchOneOutputInterface(output, __uuidof(IDXGIOutput4), false);
	patched += VPatchOneOutputInterface(output, __uuidof(IDXGIOutput5), true);
	patched += VPatchOneOutputInterface(output, __uuidof(IDXGIOutput6), true);
	return patched;
}

bool VEnumerateAndPatch()
{
	HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll");
	if (!hDxgi) return false;

	typedef HRESULT (WINAPI *fnCreateFactory1)(REFIID, void**);
	fnCreateFactory1 create1 = (fnCreateFactory1)GetProcAddress(hDxgi, "CreateDXGIFactory1");
	if (!create1) {
		VDebugLog(L"DxgiCapture CreateDXGIFactory1 missing");
		return false;
	}

	IDXGIFactory1* factory = nullptr;
	HRESULT hr = create1(__uuidof(IDXGIFactory1), (void**)&factory);
	if (FAILED(hr) || !factory) {
		VDebugLog(L"DxgiCapture CreateDXGIFactory1 hr=%08lX", hr);
		return false;
	}

	int tables = 0, outputs = 0;
	for (UINT a = 0; a < 16; ++a) {
		IDXGIAdapter1* adapter = nullptr;
		if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
		if (!adapter) break;
		for (UINT o = 0; o < 8; ++o) {
			IDXGIOutput* output = nullptr;
			if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
			if (!output) break;
			++outputs;
			tables += VPatchOutput(output);
			output->Release();
		}
		adapter->Release();
	}
	factory->Release();

	if (tables == 0) {
		VDebugLog(L"DxgiCapture no output interface table (outputs=%d)", outputs);
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// 替换帧写进 duplication 纹理
// ---------------------------------------------------------------------------
bool VEnsureStaging(ID3D11Device* dev, UINT w, UINT h)
{
	if (g_stageTex && g_stageDev == dev && g_stageW == w && g_stageH == h)
		return true;
	if (g_stageTex) { g_stageTex->Release(); g_stageTex = nullptr; }
	if (g_stageDev) { g_stageDev->Release(); g_stageDev = nullptr; }

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = w;
	desc.Height = h;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

	ID3D11Texture2D* tex = nullptr;
	HRESULT hr = dev->CreateTexture2D(&desc, nullptr, &tex);
	if (FAILED(hr) || !tex) {
		VDebugLog(L"DxgiCapture CreateTexture2D %ux%u hr=%08lX", w, h, hr);
		return false;
	}
	dev->AddRef();
	g_stageDev = dev;
	g_stageTex = tex;
	g_stageW = w;
	g_stageH = h;
	return true;
}

bool VRewriteWanted()
{
	if (InterlockedCompareExchange(&g_unloading, 0, 0) != 0) return false;
	if (!g_rewritePixels) return false;
	return VVideoReplacementEnabled();
}

// 不透明黑：替换模式开着但没有可用画面时必须填这个，而不是留着宿主真实帧。
// 布局与 DispFilter 那条路一致 —— 三色为 0、alpha 不透明，按 BGRA 和 RGBA
// 两种解释都不会透出真实桌面。
void VFillOpaqueBlackBgra(BYTE* dst, LONG stride, LONG w, LONG h)
{
	for (LONG y = 0; y < h; ++y) {
		DWORD* row = (DWORD*)(dst + (size_t)y * (size_t)stride);
		for (LONG x = 0; x < w; ++x) row[x] = 0xFF000000u;
	}
}

void VRewriteFrame(IDXGIOutputDuplication* dup, IDXGIResource* res)
{
	if (!VRewriteWanted() || !res) return;
	(void)dup;   // 尺寸/坐标都从帧纹理自己取，这里保留参数便于以后按输出区分

	ID3D11Texture2D* tex = nullptr;
	if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex)) || !tex) {
		static volatile LONG s_qiLog = 0;
		if (InterlockedIncrement(&s_qiLog) <= 3)
			VDebugLog(L"DxgiCapture frame is not ID3D11Texture2D");
		return;
	}

	D3D11_TEXTURE2D_DESC desc = {};
	tex->GetDesc(&desc);
	if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.Width == 0 || desc.Height == 0) {
		static volatile LONG s_fmtLog = 0;
		if (InterlockedIncrement(&s_fmtLog) <= 5)
			VDebugLog(L"DxgiCapture skip format=%d %ux%u", (int)desc.Format, desc.Width, desc.Height);
		tex->Release();
		return;
	}

	ID3D11Device* dev = nullptr;
	tex->GetDevice(&dev);
	if (!dev) { tex->Release(); return; }

	bool rewritten = false;
	AcquireSRWLockExclusive(&g_stageLock);
	if (VEnsureStaging(dev, desc.Width, desc.Height)) {
		ID3D11DeviceContext* ctx = nullptr;
		dev->GetImmediateContext(&ctx);
		if (ctx) {
			D3D11_MAPPED_SUBRESOURCE mapped = {};
			if (SUCCEEDED(ctx->Map(g_stageTex, 0, D3D11_MAP_WRITE, 0, &mapped))) {
				const LONG stride = (LONG)mapped.RowPitch;
				const LONG w = (LONG)desc.Width;
				const LONG h = (LONG)desc.Height;
				// 先铺黑再叠画面：取不到画面就停在黑屏，绝不让宿主把真实桌面编码出去。
				VFillOpaqueBlackBgra((BYTE*)mapped.pData, stride, w, h);
				const bool painted = VFillReplacementBgraOutput((BYTE*)mapped.pData, stride, w, h);
				ctx->Unmap(g_stageTex, 0);
				ctx->CopyResource(tex, g_stageTex);
				rewritten = true;

				static volatile LONG s_fallbackLog = 0;
				if (!painted && InterlockedIncrement(&s_fallbackLog) <= 5)
					VDebugLog(L"DxgiCapture no frame, filled opaque black %ldx%ld", w, h);
			}
			ctx->Release();
		}
	}
	ReleaseSRWLockExclusive(&g_stageLock);

	dev->Release();
	tex->Release();

	static volatile LONG s_paintLog = 0;
	if (rewritten) {
		const LONG n = InterlockedIncrement(&s_paintLog);
		if (n <= 5 || (n % 500) == 0)
			VDebugLog(L"DxgiCapture frame rewritten #%ld %ux%u", n, desc.Width, desc.Height);
	}
}

// ---------------------------------------------------------------------------
// 钩子
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE hkDuplicateOutput(IDXGIOutput1* self, IUnknown* device, IDXGIOutputDuplication** out)
{
	fnDuplicateOutput orig = g_origDuplicateOutput;
	if (!orig) return E_FAIL;
	// 卸载中直接透传：不计数，卸载线程才等得到 in-flight 归零
	if (InterlockedCompareExchange(&g_unloading, 0, 0) != 0) return orig(self, device, out);

	InterlockedIncrement(&g_inflight);
	HRESULT hr = orig(self, device, out);
	if (SUCCEEDED(hr) && out && *out) {
		VPatchDuplicationTable(*out);
		VDebugLog(L"DxgiCapture DuplicateOutput ok dup=%p", *out);
	}
	else {
		VDebugLog(L"DxgiCapture DuplicateOutput hr=%08lX", hr);
	}
	InterlockedDecrement(&g_inflight);
	return hr;
}

HRESULT STDMETHODCALLTYPE hkDuplicateOutput1(IDXGIOutput5* self, IUnknown* device, UINT flags,
                                            const DXGI_FORMAT* formats, IDXGIOutputDuplication** out)
{
	fnDuplicateOutput1 orig = g_origDuplicateOutput1;
	if (!orig) return E_FAIL;
	if (InterlockedCompareExchange(&g_unloading, 0, 0) != 0) return orig(self, device, flags, formats, out);

	InterlockedIncrement(&g_inflight);
	HRESULT hr = orig(self, device, flags, formats, out);
	if (SUCCEEDED(hr) && out && *out) {
		VPatchDuplicationTable(*out);
		VDebugLog(L"DxgiCapture DuplicateOutput1 ok flags=%u dup=%p", flags, *out);
	}
	else {
		VDebugLog(L"DxgiCapture DuplicateOutput1 hr=%08lX", hr);
	}
	InterlockedDecrement(&g_inflight);
	return hr;
}

HRESULT STDMETHODCALLTYPE hkAcquireNextFrame(IDXGIOutputDuplication* self, UINT timeout,
                                             DXGI_OUTDUPL_FRAME_INFO* info, IDXGIResource** res)
{
	fnAcquireNextFrame orig = g_origAcquireNextFrame;
	if (!orig) return E_FAIL;
	if (InterlockedCompareExchange(&g_unloading, 0, 0) != 0) return orig(self, timeout, info, res);

	InterlockedIncrement(&g_inflight);
	HRESULT hr = orig(self, timeout, info, res);
	if (SUCCEEDED(hr) && res && *res) {
		VRewriteFrame(self, *res);
		const LONG n = InterlockedIncrement(&g_acquireLog);
		if (n <= 10 || (n % 1000) == 0)
			VDebugLog(L"DxgiCapture acquire #%ld hr=%08lX rewrite=%d frames=%llu",
			          n, hr, g_rewritePixels ? 1 : 0,
			          info ? (unsigned long long)info->AccumulatedFrames : 0ull);
	}
	InterlockedDecrement(&g_inflight);
	return hr;
}

HRESULT STDMETHODCALLTYPE hkGetFrameDirtyRects(IDXGIOutputDuplication* self, UINT maxBytes,
                                               RECT* rects, UINT* bytes)
{
	fnGetFrameDirtyRects orig = g_origGetFrameDirtyRects;
	if (!orig) return E_FAIL;
	if (InterlockedCompareExchange(&g_unloading, 0, 0) != 0) return orig(self, maxBytes, rects, bytes);
	if (!VRewriteWanted()) return orig(self, maxBytes, rects, bytes);

	// 整帧都换过内容，脏区就必须报整屏：只报原来的变化区，宿主只编码那一块，
	// 屏幕其余部分还是替换之前的画面。
	DXGI_OUTDUPL_DESC desc = {};
	self->GetDesc(&desc);

	InterlockedIncrement(&g_inflight);
	HRESULT hr = orig(self, maxBytes, rects, bytes);
	if (rects && bytes && maxBytes >= sizeof(RECT)) {
		rects[0].left = 0;
		rects[0].top = 0;
		rects[0].right = (LONG)desc.ModeDesc.Width;
		rects[0].bottom = (LONG)desc.ModeDesc.Height;
		*bytes = sizeof(RECT);
		hr = S_OK;
	}
	InterlockedDecrement(&g_inflight);
	return hr;
}

// ---------------------------------------------------------------------------
// 安装 / 卸载
// ---------------------------------------------------------------------------
// UltraVNC 的 DeskDupEngine 在进程启动时就建好了 IDXGIOutputDuplication，
// 等我们注入时 DuplicateOutput 早已调过，只钩 IDXGIOutput1 的输出表碰不到
// 已经存在的对象。DXGI 的 duplication 实现共用一张静态 vtable：自己走一遍
// DuplicateOutput，hkDuplicateOutput 里就会把 AcquireNextFrame 槽打上，
// 存量对象也随之生效。失败只记日志，不影响后续新对象被钩住。
void VPrimeDuplicationTable()
{
	if (g_dupPatched) return;
	HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll");
	HMODULE hD3d11 = GetModuleHandleW(L"d3d11.dll");
	if (!hDxgi || !hD3d11) return;

	typedef HRESULT (WINAPI *fnCreateFactory1)(REFIID, void**);
	fnCreateFactory1 createFactory = (fnCreateFactory1)GetProcAddress(hDxgi, "CreateDXGIFactory1");
	typedef HRESULT (WINAPI *fnD3D11CreateDevice)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
		const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
	fnD3D11CreateDevice createDevice = (fnD3D11CreateDevice)GetProcAddress(hD3d11, "D3D11CreateDevice");
	if (!createFactory || !createDevice) return;

	IDXGIFactory1* factory = nullptr;
	if (FAILED(createFactory(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory) return;
	for (UINT a = 0; a < 4 && !g_dupPatched; ++a) {
		IDXGIAdapter1* adapter = nullptr;
		if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND || !adapter) break;
		for (UINT o = 0; o < 2 && !g_dupPatched; ++o) {
			IDXGIOutput* output = nullptr;
			if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND || !output) break;
			IDXGIOutput1* out1 = nullptr;
			if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&out1)) && out1) {
				ID3D11Device* dev = nullptr;
				ID3D11DeviceContext* ctx = nullptr;
				D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
				const HRESULT dhr = createDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
					D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
					&dev, &fl, &ctx);
				if (SUCCEEDED(dhr) && dev) {
					IDXGIOutputDuplication* dup = nullptr;
					const HRESULT hr = out1->DuplicateOutput(dev, &dup);
					if (dup) dup->Release();
					VDebugLog(L"DxgiCapture prime hr=%08lX dupPatched=%ld", hr, g_dupPatched);
				} else {
					VDebugLog(L"DxgiCapture prime device hr=%08lX", dhr);
				}
				if (ctx) ctx->Release();
				if (dev) dev->Release();
				out1->Release();
			}
			output->Release();
		}
		adapter->Release();
	}
	factory->Release();
}

// ---------------------------------------------------------------------------
// 跨进程共享 duplication 表地址
//
// 实测：同一个进程里第二次调 IDXGIOutput1::DuplicateOutput 会直接返回
// E_INVALIDARG（0x80070057），不管换不换 device。veyon-server 的 UltraVNC
// 采集对象先于我们注入存在，它的 prime 永远失败，拿不到实例就摸不到
// duplication 那张静态表；而 veyon-worker 里没人占坑，prime 是成功的。
// 同机所有进程的 dxgi.dll 加载基址一致（系统 DLL 同址映射），所以：
//   · 拿到实例的进程把 vtbl 的 RVA 连同 dxgi 的 TimeDateStamp/SizeOfImage
//     落一个小文件到 logs 目录；
//   · 拿不到实例的进程轮询这个文件，核对身份后直接改自己这份 dxgi 的槽。
// 校验尺寸和时间戳是为了防 dxgi 更新后沿用上一版 RVA。
// ---------------------------------------------------------------------------
bool VDxgiModuleIdentity(HMODULE h, DWORD* stamp, DWORD* imgSize)
{
	if (!h || !stamp || !imgSize) return false;
	const BYTE* base = (const BYTE*)h;
	const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
	const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
	*stamp = nt->FileHeader.TimeDateStamp;
	*imgSize = nt->OptionalHeader.SizeOfImage;
	return *imgSize > 0;
}

void VRecordSharedDupVtable(void** vtbl)
{
	static volatile LONG once = 0;
	if (InterlockedExchange(&once, 1) != 0) return;
	HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll");
	DWORD stamp = 0, size = 0;
	if (!hDxgi || !vtbl || !VDxgiModuleIdentity(hDxgi, &stamp, &size)) return;
	const BYTE* p = (const BYTE*)vtbl;
	if (p < (const BYTE*)hDxgi) return;
	const unsigned long long rva = (unsigned long long)(p - (const BYTE*)hDxgi);
	if (rva >= size) return;

	WCHAR path[MAX_PATH] = {};
	VResolveHookDataFile(path, _countof(path), L"DzjsTrainerDxgiVtbl.txt");
	if (!path[0]) return;
	HANDLE hf = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
		CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hf == INVALID_HANDLE_VALUE) return;
	char buf[96] = {};
	const int n = _snprintf_s(buf, _countof(buf), _TRUNCATE, "%08lX %08lX %016llX\r\n",
		(unsigned long)stamp, (unsigned long)size, rva);
	DWORD written = 0;
	if (n > 0) WriteFile(hf, buf, (DWORD)n, &written, nullptr);
	CloseHandle(hf);
}

bool VApplySharedDupVtable()
{
	if (InterlockedCompareExchange(&g_dupPatched, 0, 0) != 0) return true;
	HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll");
	DWORD stamp = 0, size = 0;
	if (!hDxgi || !VDxgiModuleIdentity(hDxgi, &stamp, &size)) return false;

	WCHAR path[MAX_PATH] = {};
	VResolveHookDataFile(path, _countof(path), L"DzjsTrainerDxgiVtbl.txt");
	if (!path[0]) return false;
	HANDLE hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hf == INVALID_HANDLE_VALUE) return false;
	char buf[96] = {};
	DWORD rd = 0;
	const BOOL ok = ReadFile(hf, buf, sizeof(buf) - 1, &rd, nullptr);
	CloseHandle(hf);
	if (!ok || rd == 0) return false;

	unsigned long fstamp = 0, fsize = 0;
	unsigned long long rva = 0;
	if (sscanf_s(buf, "%lx %lx %llx", &fstamp, &fsize, &rva) != 3) return false;
	if (fstamp != (unsigned long)stamp || fsize != (unsigned long)size) return false;
	if (rva == 0 || rva + 15 * sizeof(void*) > size) return false;

	void** vtbl = (void**)((BYTE*)hDxgi + rva);
	for (int i = 0; i < 15; ++i) {
		const BYTE* fn = (const BYTE*)vtbl[i];
		if (fn < (const BYTE*)hDxgi || fn >= (const BYTE*)hDxgi + size) return false;
	}
	const bool a = VPatchSlot(vtbl, VAcquireNextFrameSlot(), (void*)hkAcquireNextFrame, (void**)&g_origAcquireNextFrame);
	const bool d = VPatchSlot(vtbl, VGetFrameDirtyRectsSlot(), (void*)hkGetFrameDirtyRects, (void**)&g_origGetFrameDirtyRects);
	InterlockedExchange(&g_dupPatched, 1);
	VDebugLog(L"DxgiCapture shared dup table vtbl=%p acquire=%d dirty=%d rva=%llX",
		vtbl, a ? 1 : 0, d ? 1 : 0, rva);
	return a || d;
}

DWORD WINAPI VSharePollThread(LPVOID)
{
	for (;;) {
		if (InterlockedCompareExchange(&g_unloading, 0, 0) != 0) break;
		if (InterlockedCompareExchange(&g_dupPatched, 0, 0) != 0) break;
		if (VApplySharedDupVtable()) break;
		if (WaitForSingleObject(g_stopEvent, 500) != WAIT_TIMEOUT) break;
	}
	return 0;
}

bool VInstallOnce()
{
	if (InterlockedCompareExchange(&g_installed, 1, 0) != 0) return true;
	if (!VEnumerateAndPatch()) {
		InterlockedExchange(&g_installed, 0);
		return false;
	}
	VDebugLog(L"DxgiCapture installed slots=%d rewrite=%d",
	          (int)g_patches.size(), g_rewritePixels ? 1 : 0);
	VPrimeDuplicationTable();
	if (InterlockedCompareExchange(&g_dupPatched, 0, 0) == 0) {
		// prime 被已有 duplication 挡住（E_INVALIDARG）：等能拿到实例的进程把表地址共享出来。
		VApplySharedDupVtable();
		if (InterlockedCompareExchange(&g_dupPatched, 0, 0) == 0 && !g_shareThread)
			g_shareThread = CreateThread(nullptr, 0, VSharePollThread, nullptr, 0, nullptr);
	}
	return true;
}

DWORD WINAPI VRetryThread(LPVOID)
{
	for (;;) {
		if (InterlockedCompareExchange(&g_unloading, 0, 0) != 0) break;
		if (InterlockedCompareExchange(&g_installed, 0, 0) == 0) {
			if (GetModuleHandleW(L"dxgi.dll") && VInstallOnce()) break;
		}
		else {
			break;
		}
		if (WaitForSingleObject(g_stopEvent, 1500) != WAIT_TIMEOUT) break;
	}
	return 0;
}

} // namespace

// ---------------------------------------------------------------------------
// 对外
// ---------------------------------------------------------------------------
bool VDxgiCaptureStart()
{
	if (InterlockedCompareExchange(&g_started, 1, 0) != 0)
		return g_installed != 0;

	WCHAR w[16] = {};
	GetPrivateProfileStringW(L"JTSettings", L"DxgiRewrite",
		VHostDefaultsDxgiRewrite() ? L"2" : L"0", w, 16, mainIniPath);
	const int mode = (w[0] >= L'0' && w[0] <= L'9') ? (int)(w[0] - L'0') : 0;
	g_rewrite = (mode >= 1 && mode <= 2) ? mode : (mode > 2 ? 2 : 0);
	g_rewritePixels = (g_rewrite == 2);

	// 0 档什么都不做：不打槽、不起线程。宿主不走 DXGI 时这条路本来就没用，
	// 走了也不该由一个默认关闭的功能去动它的采集表。
	if (g_rewrite == 0) {
		VDebugLog(L"DxgiCapture disabled (DxgiRewrite=0)");
		return false;
	}

	g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!g_stopEvent) {
		InterlockedExchange(&g_started, 0);
		return false;
	}

	if (GetModuleHandleW(L"dxgi.dll"))
		VInstallOnce();

	g_retryThread = CreateThread(nullptr, 0, VRetryThread, nullptr, 0, nullptr);
	if (!g_retryThread) {
		CloseHandle(g_stopEvent);
		g_stopEvent = nullptr;
		InterlockedExchange(&g_started, 0);
		return false;
	}
	return true;
}

bool VDxgiCaptureUninstall()
{
	InterlockedExchange(&g_unloading, 1);
	if (g_stopEvent) SetEvent(g_stopEvent);
	if (g_retryThread) {
		WaitForSingleObject(g_retryThread, 3000);
		CloseHandle(g_retryThread);
		g_retryThread = nullptr;
	}
	if (g_shareThread) {
		WaitForSingleObject(g_shareThread, 3000);
		CloseHandle(g_shareThread);
		g_shareThread = nullptr;
	}
	if (g_stopEvent) {
		CloseHandle(g_stopEvent);
		g_stopEvent = nullptr;
	}

	// 等在飞调用走完再写回函数指针：槽一还原，新调用就直接进 dxgi 了。
	const ULONGLONG deadline = GetTickCount64() + 2000;
	while (InterlockedCompareExchange(&g_inflight, 0, 0) != 0 && GetTickCount64() < deadline)
		Sleep(1);

	int restored = 0;
	AcquireSRWLockExclusive(&g_patchLock);
	for (size_t i = g_patches.size(); i-- > 0;) {
		void** slot = g_patches[i].slot;
		DWORD oldProt = 0;
		if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) continue;
		*slot = g_patches[i].orig;
		VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
		FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
		++restored;
	}
	g_patches.clear();
	ReleaseSRWLockExclusive(&g_patchLock);

	AcquireSRWLockExclusive(&g_stageLock);
	if (g_stageTex) { g_stageTex->Release(); g_stageTex = nullptr; }
	if (g_stageDev) { g_stageDev->Release(); g_stageDev = nullptr; }
	ReleaseSRWLockExclusive(&g_stageLock);

	g_origDuplicateOutput = nullptr;
	g_origDuplicateOutput1 = nullptr;
	g_origAcquireNextFrame = nullptr;
	g_origGetFrameDirtyRects = nullptr;
	InterlockedExchange(&g_installed, 0);
	InterlockedExchange(&g_dupPatched, 0);
	InterlockedExchange(&g_started, 0);

	VDebugLog(L"DxgiCapture uninstall restored=%d", restored);
	return true;
}

bool VDxgiCaptureInstalled()
{
	return InterlockedCompareExchange(&g_installed, 0, 0) != 0;
}
