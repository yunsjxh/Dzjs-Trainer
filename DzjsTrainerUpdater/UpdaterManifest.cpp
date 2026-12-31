// UpdaterManifest.cpp —— 见头文件说明。
//
// 这里的实现与更新器 EXE 里的对应部分保持一致（端点策略、JSON 解析、版本比较）。
// 有意保留一份独立的实现而不是强行共享：更新器已经能正常工作，
// 不为了去重去动它。两边如果要改，记得同步。

#include "stdafx.h"
#include "UpdaterManifest.h"
#include "BuildStamp.h"
#include <winhttp.h>
#include "UpdaterTrust.h"
#include "UpdaterTicket.h"
// 赞助名单的上行签名。与反馈共用同一把客户端私钥和同一套 canonical 约定。
#include "FeedbackSign.h"
// 聊天室 / 应用市场的双向加密信封（AES-256-CBC + HMAC + RSA 公钥包裹会话密钥）。
#include "ApiCrypto.h"
#pragma comment(lib, "Winhttp.lib")
#include "../DzjsTrainer/AppPublic.h"
#include "../DzjsTrainer/DzjsTrainer.h"
#include <vector>
#include <Wininet.h>
#include <bcrypt.h>

// SECURITY_WIN32 must be defined before sspi.h or it refuses to compile.
// Defined here (not in stdafx.h) because nothing else in this module needs SSPI.
#define SECURITY_WIN32
#include <sspi.h>

#pragma comment(lib, "Wininet.lib")
#pragma comment(lib, "Bcrypt.lib")
#pragma comment(lib, "Secur32.lib")

namespace UpdaterManifest {

// 探测失败时写进主程序日志，否则用户只能看到一句"无法获取更新信息"，
// 无法判断是网络、端点还是解析的问题。
static void LogTrace(LPCWSTR format, ...)
{
	Logger* logger = JTAppGetLoggerDirect();
	if (!logger) return;
	WCHAR text[512] = {};
	va_list args;
	va_start(args, format);
	_vsnwprintf_s(text, _countof(text), _TRUNCATE, format, args);
	va_end(args);
	logger->Log(text);
}

// 泛解析域名 + 每次进程随机前缀；顶点域名作为回退。
static const wchar_t* const kUpdateHostSuffix =
	L".dzjstrainer.xn--9kq396ceqaq4si9m.cn/update-server/update.php";

// ---------------------------------------------------------------- text helpers

static std::wstring WideFromUtf8(const std::string& text)
{
	if (text.empty()) return std::wstring();
	const int count = MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
		static_cast<int>(text.size()), nullptr, 0);
	if (count <= 0) return std::wstring();
	std::wstring wide(static_cast<size_t>(count), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
		&wide[0], count);
	return wide;
}

// ---------------------------------------------------------------- endpoints

static std::wstring RandomPrefix()
{
	unsigned char bytes[4] = {};
	if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
		const ULONGLONG seed = GetTickCount64() ^ (static_cast<ULONGLONG>(GetCurrentProcessId()) << 32) ^
			static_cast<ULONGLONG>(GetCurrentThreadId());
		memcpy(bytes, &seed, sizeof(bytes));
	}
	static const wchar_t hex[] = L"0123456789abcdef";
	std::wstring prefix;
	prefix.reserve(8);
	for (unsigned char byte : bytes) {
		prefix.push_back(hex[byte >> 4]);
		prefix.push_back(hex[byte & 0x0f]);
	}
	return prefix;
}

static std::wstring ApexEndpoint()
{
	return std::wstring(L"https://") + (kUpdateHostSuffix + 1);
}

// 泛域名方便但不总是可达，所以每次都按老客户端那样走候选列表：
// 顶点域名优先，再补一个随机子域。
static std::vector<std::wstring> UpdateEndpoints()
{
	std::vector<std::wstring> endpoints;
	endpoints.reserve(2);
	// 顶点域名排第一。两个地址指向同一台服务器，随机子域只是换个 SNI 外观，
	// 没有额外冗余；而顶点域名通常已经在系统 DNS 缓存里，正常一两秒就能出结果。
	// 放前面还顺手避开一种坏情况：首个随机子域解析超时，后面那个排队等着，
	// 累计时间超过主程序那边的等待上限，第一次点击就被判失败。
	//
	// 只要两个：每个端点内部还有"代理 + 直连"两次尝试，三个端点最坏就是
	// 六轮，光等超时就能把 60 秒窗口耗尽。
	endpoints.push_back(ApexEndpoint());
	endpoints.push_back(std::wstring(L"https://") + RandomPrefix() + kUpdateHostSuffix);
	return endpoints;
}

std::wstring ApexBaseUrl()
{
	return ApexEndpoint();
}

// ---------------------------------------------------------------- SSPI probe
//
// Background: in the main program process, WinHTTP's TLS never comes up.
// WinHttpSendRequest fails with SEC_E_SECPKG_NOT_FOUND (0x80090305) before any
// handshake bytes are exchanged. The very same code, compiled into a standalone
// fixture or run in the updater child process, works fine. So the fault is not
// in the network, the certificate, or the server -- it belongs to that one
// process's SSPI client.
//
// The status code alone is nearly useless: it only says "security package not
// found". The package list is a per-process cache inside secur32, populated on
// first use via LPC to lsass. If that first enumeration fails, the cache stays
// empty and every later AcquireCredentialsHandle returns the same code -- which
// looks exactly like "Schannel is broken" but is really "one init failed once".
//
// Hence the four layers below, probed independently, so one run tells them apart.

static SECURITY_STATUS AcquireOutboundCredential(const wchar_t* package)
{
	CredHandle credential{};
	TimeStamp expiry{};
	const SECURITY_STATUS status = AcquireCredentialsHandleW(nullptr,
		const_cast<LPWSTR>(package), SECPKG_CRED_OUTBOUND, nullptr, nullptr,
		nullptr, nullptr, &credential, &expiry);
	if (status == SEC_E_OK) FreeCredentialsHandle(&credential);
	return status;
}

// Called once, as early as possible in the process lifetime -- before any
// driver is loaded, before self-protection is armed. If this already fails, the
// process was born without working SSPI and no amount of ordering will help.
bool WarmupSspi()
{
	const SECURITY_STATUS schannel = AcquireOutboundCredential(L"Schannel");
	const SECURITY_STATUS negotiate = AcquireOutboundCredential(L"Negotiate");
	LogTrace(L"SspiWarmup：schannel=0x%08X negotiate=0x%08X",
		static_cast<unsigned>(schannel), static_cast<unsigned>(negotiate));
	return schannel == SEC_E_OK;
}

// Full layered self-check. Runs at most once per process, on the first in-process
// TLS failure, so it never costs anything on a healthy machine.
void DiagnoseSspi()
{
	static LONG reported = 0;
	if (InterlockedExchange(&reported, 1) != 0) return;

	// Layer 1: how many packages enumerate at all, and are the two we need there.
	// An empty list means the lsass LPC never succeeded -- a process-level fault.
	ULONG packageCount = 0;
	PSecPkgInfoW packages = nullptr;
	const SECURITY_STATUS enumStatus = EnumerateSecurityPackagesW(&packageCount, &packages);
	bool hasSchannel = false;
	bool hasNegotiate = false;
	if (enumStatus == SEC_E_OK && packages) {
		for (ULONG i = 0; i < packageCount; ++i) {
			if (_wcsicmp(packages[i].Name, L"Schannel") == 0) hasSchannel = true;
			else if (_wcsicmp(packages[i].Name, L"Negotiate") == 0) hasNegotiate = true;
		}
		FreeContextBuffer(packages);
	}
	LogTrace(L"SspiDiag：EnumeratePackages status=0x%08X count=%lu schannel=%d negotiate=%d",
		static_cast<unsigned>(enumStatus), static_cast<unsigned long>(packageCount),
		hasSchannel ? 1 : 0, hasNegotiate ? 1 : 0);

	// Layer 2: credentials per package. Schannel failing alone points at one
	// package; both failing points at the enumeration/LPC layer above.
	LogTrace(L"SspiDiag：AcquireCredentialsHandle(Schannel)=0x%08X",
		static_cast<unsigned>(AcquireOutboundCredential(L"Schannel")));
	LogTrace(L"SspiDiag：AcquireCredentialsHandle(Negotiate)=0x%08X",
		static_cast<unsigned>(AcquireOutboundCredential(L"Negotiate")));

	// Layer 3: CNG. Schannel's primitives come from here, so a failure at this
	// level means the problem is below SSPI, not inside the package.
	BCRYPT_ALG_HANDLE algorithm = nullptr;
	const NTSTATUS cryptStatus = BCryptOpenAlgorithmProvider(&algorithm,
		BCRYPT_SHA256_ALGORITHM, nullptr, 0);
	LogTrace(L"SspiDiag：BCryptOpenAlgorithmProvider(sha256)=0x%08X",
		static_cast<unsigned>(cryptStatus));
	if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);

	// Layer 4: module inventory. "already loaded" and "cannot be loaded" are
	// completely different answers and must not be folded into one line.
	const wchar_t* const modules[] = {
		L"secur32.dll", L"schannel.dll", L"bcrypt.dll",
		L"bcryptprimitives.dll", L"winhttp.dll", L"sspicli.dll",
	};
	for (const wchar_t* module : modules) {
		const HMODULE loaded = GetModuleHandleW(module);
		if (loaded) {
			LogTrace(L"SspiDiag：module %s loaded base=%p", module,
				static_cast<void*>(loaded));
			continue;
		}
		SetLastError(0);
		const HMODULE tried = LoadLibraryW(module);
		LogTrace(L"SspiDiag：module %s NOT loaded, LoadLibrary=%p err=%lu", module,
			static_cast<void*>(tried), static_cast<unsigned long>(GetLastError()));
		if (tried) FreeLibrary(tried);
	}
}

// ---------------------------------------------------------------- HTTP

// 用 WinHTTP 而不是 WinINet。
//
// 原因写在 DzjsTrainerUpdater.h 里：主程序（GUI 进程）里调 WinINet 会直接
// ERROR_INTERNET_CANNOT_CONNECT，历史上就是为了绕开它才把探测工作推给独立的
// 更新器进程；那个进程又会 AllocConsole 弹一个黑窗口。换成 WinHTTP 后探测可以
// 在本进程里完成，既不依赖子进程，也不会再闪黑框。
// ---- 连接复用 ----
//
// 以前每个请求都新开一个 WinHTTP 会话、用完就关：每次都要重新解析域名、建 TCP、
// 做 TLS 握手。跨境线路上光这一项就是几百毫秒起步，点一下页面要等一两秒，感觉
// 像"访问有延迟"。WinHTTP 的 keep-alive 只在同一个会话/连接句柄下才生效，所以
// 这里把会话和连接缓存在进程里复用；之后的请求只花一个 RTT。
//
// 同时避开"自动检测设置"带来的 WPAD 探测：WINHTTP_ACCESS_TYPE_DEFAULT_PROXY 在
// 系统开着自动检测时会先查一次 wpad，查不到再回退直连，这段时间就是肉眼可见的
// 停顿。只有明确填了代理地址或 PAC 地址时才走系统代理。

static bool SystemProxyConfigured()
{
	WINHTTP_CURRENT_USER_IE_PROXY_CONFIG config{};
	if (!WinHttpGetIEProxyConfigForCurrentUser(&config)) return false;
	const bool configured = (config.lpszProxy && config.lpszProxy[0]) ||
		(config.lpszAutoConfigUrl && config.lpszAutoConfigUrl[0]);
	if (config.lpszProxy) GlobalFree(config.lpszProxy);
	if (config.lpszProxyBypass) GlobalFree(config.lpszProxyBypass);
	if (config.lpszAutoConfigUrl) GlobalFree(config.lpszAutoConfigUrl);
	return configured;
}

struct HttpSessionSlot {
	bool direct = true;
	HINTERNET session = nullptr;
};

struct HttpConnectionSlot {
	bool direct = true;
	std::wstring host;
	INTERNET_PORT port = 0;
	HINTERNET connection = nullptr;
};

struct HttpPool {
	SRWLOCK lock = SRWLOCK_INIT;
	std::vector<HttpSessionSlot> sessions;
	std::vector<HttpConnectionSlot> connections;
};

// 故意不析构：退出阶段 WinHTTP 可能已经卸载，交给系统回收更稳。
static HttpPool& Pool()
{
	static HttpPool* pool = new HttpPool();
	return *pool;
}

static HINTERNET AcquireSession(bool direct)
{
	HttpPool& pool = Pool();
	AcquireSRWLockShared(&pool.lock);
	for (const HttpSessionSlot& slot : pool.sessions) {
		if (slot.direct == direct && slot.session) {
			HINTERNET handle = slot.session;
			ReleaseSRWLockShared(&pool.lock);
			return handle;
		}
	}
	ReleaseSRWLockShared(&pool.lock);

	// direct: 绕开系统代理。否则按系统配置（可能走代理）。
	// 显式指定协议：不写这一项时用的是系统默认集，在只装了 TLS 1.0/1.1 的
	// 老系统上会拿一个服务器已经不再接受的老协议去握手，表现为
	// "连上了但立刻失败"，而不是一眼能看懂的协议错误。
	HINTERNET session = WinHttpOpen(L"DzjsTrainer/1.0",
		direct ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
		WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!session) return nullptr;
	DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
	WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
	WinHttpSetTimeouts(session, 6000, 6000, 6000, 6000);

	AcquireSRWLockExclusive(&pool.lock);
	pool.sessions.push_back({ direct, session });
	ReleaseSRWLockExclusive(&pool.lock);
	return session;
}

static HINTERNET AcquireConnection(HINTERNET session, bool direct, const wchar_t* host, INTERNET_PORT port)
{
	HttpPool& pool = Pool();
	AcquireSRWLockShared(&pool.lock);
	for (const HttpConnectionSlot& slot : pool.connections) {
		if (slot.direct == direct && slot.port == port && slot.connection &&
			_wcsicmp(slot.host.c_str(), host) == 0) {
			HINTERNET handle = slot.connection;
			ReleaseSRWLockShared(&pool.lock);
			return handle;
		}
	}
	ReleaseSRWLockShared(&pool.lock);

	HINTERNET connection = WinHttpConnect(session, host, port, 0);
	if (!connection) return nullptr;
	AcquireSRWLockExclusive(&pool.lock);
	pool.connections.push_back({ direct, host, port, connection });
	ReleaseSRWLockExclusive(&pool.lock);
	return connection;
}

// 请求在复用连接上失败（对端已把空闲连接关了之类）：把这条连接从池里摘掉，
// 下一次请求重新建。不立刻 CloseHandle —— 可能还有别的线程正拿着同一句柄。
static void ForgetConnection(bool direct, const wchar_t* host, INTERNET_PORT port)
{
	HttpPool& pool = Pool();
	AcquireSRWLockExclusive(&pool.lock);
	for (size_t i = 0; i < pool.connections.size(); ++i) {
		const HttpConnectionSlot& slot = pool.connections[i];
		if (slot.direct == direct && slot.port == port && _wcsicmp(slot.host.c_str(), host) == 0) {
			pool.connections.erase(pool.connections.begin() + static_cast<ptrdiff_t>(i));
			break;
		}
	}
	ReleaseSRWLockExclusive(&pool.lock);
}

static bool HttpGetWOnce(const std::wstring& url, std::string& body, std::string& ticket,
	const std::wstring& extraHeaders = std::wstring(), bool directOnly = false)
{
	body.clear();
	ticket.clear();
	const bool direct = directOnly || !SystemProxyConfigured();
	HINTERNET session = AcquireSession(direct);
	if (!session) {
		LogTrace(L"更新探测：WinHttpOpen 失败 err=%lu", GetLastError());
		return false;
	}

	URL_COMPONENTS parts{};
	parts.dwStructSize = sizeof(parts);
	WCHAR host[256] = {};
	WCHAR path[2048] = {};
	parts.lpszHostName = host;
	parts.dwHostNameLength = _countof(host);
	parts.lpszUrlPath = path;
	parts.dwUrlPathLength = _countof(path);
	bool ok = false;
	HINTERNET connection = nullptr;
	HINTERNET request = nullptr;
	if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts)) {
		LogTrace(L"更新探测：URL 解析失败 url=%s", url.c_str());
	}
	else {
		connection = AcquireConnection(session, direct, host, parts.nPort);
		if (!connection) {
			LogTrace(L"更新探测：WinHttpConnect 失败 err=%lu host=%s", GetLastError(), host);
		}
	}
	if (connection) {
		request = WinHttpOpenRequest(connection, L"GET", path, nullptr, WINHTTP_NO_REFERER,
			WINHTTP_DEFAULT_ACCEPT_TYPES,
			parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
		if (!request) {
			LogTrace(L"更新探测：WinHttpOpenRequest 失败 err=%lu", GetLastError());
		}
		else {
			WinHttpSetTimeouts(request, 6000, 6000, 6000, 6000);
		}
	}
	// 证书校验保持开启：端点用有效的通配证书，安装包哈希也走这条通道。
	// 发送和接收分开记日志：合成一个条件时只能看到"请求发送失败"，无法区分是
	// 握手失败还是 HTTP 层失败。
	BOOL sent = FALSE;
	// WinHttpSendRequest 失败时不设 Win32 last error，之前这里直接读 GetLastError()
	// 记出过 err=183(ERROR_ALREADY_EXISTS) 这种纯属残留的假数字。存下来只把它
	// 一个来源用到底。
	DWORD sendError = 0;
	if (request) {
		LogTrace(L"更新探测：目标 host=%s port=%u path=%s secure=%d",
			host, static_cast<unsigned>(parts.nPort), path,
			parts.nScheme == INTERNET_SCHEME_HTTPS ? 1 : 0);
		sent = WinHttpSendRequest(request,
			extraHeaders.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : extraHeaders.c_str(),
			extraHeaders.empty() ? 0 : static_cast<DWORD>(-1),
			WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
		if (!sent) {
			sendError = GetLastError();
			LogTrace(L"更新探测：SendRequest 失败 err=%lu", sendError);
			// 0x80090305 = SEC_E_SECPKG_NOT_FOUND: the TLS state machine never
			// started because the security package itself could not be resolved.
			// 12175 = ERROR_WINHTTP_SECURE_CHANNEL_ERROR（握手/证书失败），
			// 12157 = ERROR_WINHTTP_SECURE_FAILURE，12029 = 连接失败。
			// 只认第一个码的话，握手层坏掉时一条诊断都不会留下。
			if (sendError == 0x80090305UL || sendError == 12175UL ||
				sendError == 12157UL || sendError == 12029UL) {
				DiagnoseSspi();
			}
		}
	}
	BOOL received = FALSE;
	if (sent) {
		received = WinHttpReceiveResponse(request, nullptr);
		if (!received) {
			LogTrace(L"更新探测：ReceiveResponse 失败 err=%lu", GetLastError());
		}
	}
	// 握手已经完成、正文还没开始读：看一眼服务端证书。
	//
	// 只记日志，不再据此中断。钉公钥挡不住真冒名（域名被劫持后对方照样能
	// 申请到合法证书），却会在 Let's Encrypt 换钥匙时把旧客户端全部锁死 ——
	// 而客户端唯一的自救手段就是这条更新通道。身份改由下面的时效票据确认。
	if (received) {
		std::string observed;
		if (!JupCheckWinHttpCert(request, observed) && !observed.empty()) {
			static bool reported = false;
			if (!reported) {
				reported = true;
				LogTrace(L"更新探测：服务端公钥不在已知列表，改由时效票据确认 host=%s 实际 SPKI=%S",
					host, observed.c_str());
			}
		}
	}
	if (request && sent && received) {
		DWORD status = 0;
		DWORD statusSize = sizeof(status);
		const BOOL queried = WinHttpQueryHeaders(request,
			WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
			WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
		if (!queried) {
			LogTrace(L"更新探测：取状态码失败 err=%lu url=%s", GetLastError(), url.c_str());
		}
		else if (status < 200 || status >= 300) {
			LogTrace(L"更新探测：HTTP %lu url=%s", status, url.c_str());
		}
		else {
			ok = true;
			for (;;) {
				DWORD available = 0;
				if (!WinHttpQueryDataAvailable(request, &available)) {
					ok = false;
					break;
				}
				if (available == 0) break;
				char buffer[8192];
				DWORD read = 0;
				const DWORD want = (available < sizeof(buffer)) ? available : static_cast<DWORD>(sizeof(buffer));
				if (!WinHttpReadData(request, buffer, want, &read) || read == 0) {
					ok = false;
					break;
				}
				body.append(buffer, read);
			}
			if (!ok) LogTrace(L"更新探测：读取响应体失败 err=%lu", GetLastError());
			// 票据头必须等正文读完再取：它绑定的是正文哈希，提前取没有意义。
			if (ok) jup_ticket::ReadTicketHeader(request, ticket);
		}
	}
	else if (request) {
		LogTrace(L"更新探测：请求发送失败 err=%lu url=%s", sendError, url.c_str());
	}
	if (request) WinHttpCloseHandle(request);
	// 会话与连接留在池里；失败时只把这条连接摘掉，下次重新建。
	if (!ok && connection) ForgetConnection(direct, host, parts.nPort);
	if (!ok) body.clear();
	return ok;
}

static bool HttpGetW(const std::wstring& url, std::string& body, std::string& ticket,
	const std::wstring& extraHeaders = std::wstring())
{
	// 第一次按系统配置（可能走代理），失败后绕开代理直连一次。
	// 两次都用 DEFAULT_PROXY 是没有意义的：同一个坏掉的代理配置试两遍，
	// 只会把失败时间翻倍。
	if (HttpGetWOnce(url, body, ticket, extraHeaders, false)) return true;
	return HttpGetWOnce(url, body, ticket, extraHeaders, true);
}

// 带时效票据取清单：先发挑战，再拿正文和票据，三项都过才认。
//
// 清单是整条更新链的根：它同时决定"下哪个包"和"这个包该是什么哈希"。
// 清单被换掉的话，后面比对的 SHA-256 只是在核对攻击者自己填的值，
// 等于没有校验，所以这一环必须验身份 + 验内容。
static bool HttpGetManifest(std::string& body, std::wstring& error)
{
	error.clear();
	const jup_ticket::Challenge challenge = jup_ticket::MakeChallenge("t1");
	const std::string query = std::string("?manifest=1") + jup_ticket::ChallengeQuery(challenge);

	int index = 0;
	for (const std::wstring& endpoint : UpdateEndpoints()) {
		++index;
		std::string ticket;
		if (!HttpGetW(endpoint + WideFromUtf8(query), body, ticket)) {
			// 连不上和"连上了但被 403"在这里是同一个返回值（挑战签名不符时服务端
			// 会直接 403）。哪一种是日志里那行 "更新探测：HTTP <code>" 才分得清，
			// 所以提示语不写成确定的"网络不通"。
			error = L"无法连接更新服务器，或服务器拒绝了本次请求";
			LogTrace(L"更新探测：端点 %d 请求失败", index);
			continue;
		}
		if (body.empty()) {
			error = L"服务器返回的清单为空";
			LogTrace(L"更新探测：端点 %d 返回空正文", index);
			continue;
		}
		const jup_ticket::VerifyResult verdict = jup_ticket::Verify(ticket, challenge.nonce, body);
		if (!verdict.Ok()) {
			error = verdict.Text();
			LogTrace(L"更新探测：端点 %d 票据校验失败 —— %s", index, verdict.Text());
			continue;
		}
		LogTrace(L"更新探测：端点 %d 通过票据校验 body=%u 字节", index,
			static_cast<unsigned>(body.size()));
		return true;
	}
	body.clear();
	LogTrace(L"更新探测：全部端点失败");
	return false;
}

// ---------------------------------------------------------------- API POST

// 把清单端点换成某个加密接口（chat.php / market.php），域名候选策略沿用清单的。
static std::vector<std::wstring> ApiEndpoints(const std::string& purpose)
{
	std::vector<std::wstring> endpoints = UpdateEndpoints();
	const std::wstring manifestTail = L"/update.php";
	const std::wstring apiTail = L"/" + WideFromUtf8(purpose) + L".php";
	for (std::wstring& url : endpoints) {
		if (url.size() >= manifestTail.size() &&
			url.compare(url.size() - manifestTail.size(), manifestTail.size(), manifestTail) == 0) {
			url.replace(url.size() - manifestTail.size(), manifestTail.size(), apiTail);
		}
	}
	return endpoints;
}

static bool HttpPostOnce(const std::wstring& url, const std::wstring& headers,
	const std::string& requestBody, std::string& body, std::string& ticket, bool directOnly,
	DWORD timeoutMs)
{
	body.clear();
	ticket.clear();
	const bool direct = directOnly || !SystemProxyConfigured();
	HINTERNET session = AcquireSession(direct);
	if (!session) {
		LogTrace(L"API请求：WinHttpOpen 失败 err=%lu", GetLastError());
		return false;
	}

	URL_COMPONENTS parts{};
	parts.dwStructSize = sizeof(parts);
	WCHAR host[256] = {};
	WCHAR path[2048] = {};
	parts.lpszHostName = host;
	parts.dwHostNameLength = _countof(host);
	parts.lpszUrlPath = path;
	parts.dwUrlPathLength = _countof(path);
	bool ok = false;
	HINTERNET connection = nullptr;
	HINTERNET request = nullptr;
	if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts)) {
		LogTrace(L"API请求：URL 解析失败 url=%s", url.c_str());
	}
	else {
		connection = AcquireConnection(session, direct, host, parts.nPort);
		if (!connection) LogTrace(L"API请求：WinHttpConnect 失败 err=%lu host=%s", GetLastError(), host);
	}
	if (connection) {
		request = WinHttpOpenRequest(connection, L"POST", path, nullptr, WINHTTP_NO_REFERER,
			WINHTTP_DEFAULT_ACCEPT_TYPES,
			parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
		if (!request) LogTrace(L"API请求：WinHttpOpenRequest 失败 err=%lu", GetLastError());
		else WinHttpSetTimeouts(request, 6000, 6000, timeoutMs, timeoutMs);
	}
	BOOL sent = FALSE;
	if (request) {
		sent = WinHttpSendRequest(request,
			headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
			headers.empty() ? 0 : static_cast<DWORD>(-1),
			const_cast<char*>(requestBody.data()), static_cast<DWORD>(requestBody.size()),
			static_cast<DWORD>(requestBody.size()), 0);
		if (!sent) LogTrace(L"API请求：SendRequest 失败 err=%lu", GetLastError());
	}
	BOOL received = FALSE;
	if (sent) {
		received = WinHttpReceiveResponse(request, nullptr);
		if (!received) LogTrace(L"API请求：ReceiveResponse 失败 err=%lu", GetLastError());
	}
	if (received) {
		DWORD status = 0;
		DWORD statusSize = sizeof(status);
		const BOOL queried = WinHttpQueryHeaders(request,
			WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
			WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
		if (!queried) {
			LogTrace(L"API请求：取状态码失败 err=%lu", GetLastError());
		}
		else if (status < 200 || status >= 300) {
			// 错误响应（限流、验签失败等）是纯文本，带回来给上层做诊断用；
			// 成功响应才要求票据和加密信封。
			for (;;) {
				DWORD available = 0;
				if (!WinHttpQueryDataAvailable(request, &available) || available == 0) break;
				char buffer[4096];
				DWORD read = 0;
				if (!WinHttpReadData(request, buffer, sizeof(buffer), &read) || read == 0) break;
				body.append(buffer, read);
			}
			LogTrace(L"API请求：HTTP %lu body=%u", status, static_cast<unsigned>(body.size()));
		}
		else {
			ok = true;
			for (;;) {
				DWORD available = 0;
				if (!WinHttpQueryDataAvailable(request, &available)) { ok = false; break; }
				if (available == 0) break;
				char buffer[8192];
				DWORD read = 0;
				const DWORD want = (available < sizeof(buffer)) ? available : static_cast<DWORD>(sizeof(buffer));
				if (!WinHttpReadData(request, buffer, want, &read) || read == 0) { ok = false; break; }
				body.append(buffer, read);
			}
			if (!ok) LogTrace(L"API请求：读取响应体失败 err=%lu", GetLastError());
			if (ok) jup_ticket::ReadTicketHeader(request, ticket);
		}
	}
	if (request) WinHttpCloseHandle(request);
	if (!ok && connection) ForgetConnection(direct, host, parts.nPort);
	if (!ok && body.empty()) body.clear();
	return ok;
}

static bool HttpPostW(const std::wstring& url, const std::wstring& headers,
	const std::string& requestBody, std::string& body, std::string& ticket,
	DWORD timeoutMs = 6000)
{
	if (HttpPostOnce(url, headers, requestBody, body, ticket, false, timeoutMs)) return true;
	// 保留第一次的错误正文（服务端 4xx 的说明文本），供上层展示。
	const std::string firstBody = body;
	if (!HttpPostOnce(url, headers, requestBody, body, ticket, true, timeoutMs) && body.empty()) {
		body = firstBody;
	}
	return false;
}

// ---------------------------------------------------------------- sponsors

// 把清单端点换成名单端点：同一台服务器、同一个目录，只换最后一段文件名。
// 这样域名候选策略（顶点域名 + 两个随机子域）和清单完全一致，不必维护第二份。
static std::vector<std::wstring> SponsorEndpoints()
{
	std::vector<std::wstring> endpoints = UpdateEndpoints();
	const std::wstring manifestTail = L"/update.php";
	const std::wstring sponsorTail = L"/sponsors.php";
	for (std::wstring& url : endpoints) {
		if (url.size() >= manifestTail.size() &&
			url.compare(url.size() - manifestTail.size(), manifestTail.size(), manifestTail) == 0) {
			url.replace(url.size() - manifestTail.size(), manifestTail.size(), sponsorTail);
		}
	}
	return endpoints;
}

bool FetchSponsors(std::string& body, std::wstring& error)
{
	body.clear();
	error.clear();

	// nonce 与时间戳一起进签名：服务端只认 ±5 分钟，且要求头里的 nonce 与
	// 查询串一致，抓一份旧请求改个参数就过不去。
	unsigned char raw[16] = {};
	jup_ticket::RandomBytes(raw, sizeof(raw));
	const std::string nonce = jup_ticket::ToHex(raw, sizeof(raw));
	jup_ticket::SecureZero(raw, sizeof(raw));
	const unsigned long long timestamp = jup_ticket::UnixNow();

	const std::string canonical = std::string("DZJS-SPONSORS/1|") +
		std::to_string(timestamp) + "|" + nonce;

	std::string signature;
	if (!jup_feedback_sign::Sign(canonical, signature, error)) {
		// 开源构建用的是示例私钥，服务端必然拒收。这里就把原因说清楚，
		// 免得用户以为是网络问题。
		LogTrace(L"赞助名单：上行签名失败 —— %s", error.c_str());
		return false;
	}

	// WinHttpSendRequest 的 header 串必须以 CRLF 结尾，且长度传 -1 时才按
	// 以 NUL 结尾的宽串处理。
	const std::wstring header = L"X-Dzjs-Sponsor-Sig: 1|" +
		std::to_wstring(timestamp) + L"|" + WideFromUtf8(nonce) + L"|" +
		WideFromUtf8(signature) + L"\r\n";
	const std::string query = std::string("?n=") + nonce + "&t=" +
		std::to_string(timestamp) + "&v=" + CURRENT_VERSION;

	int index = 0;
	for (const std::wstring& endpoint : SponsorEndpoints()) {
		++index;
		std::string ticket;
		std::string candidate;
		if (!HttpGetW(endpoint + WideFromUtf8(query), candidate, ticket, header)) {
			// 连不上和"连上了但被 403"在这里是同一个返回值，日志里那行
			// "HTTP <code>" 才分得清是哪种。
			error = L"无法连接服务器，或服务器拒绝了本次请求";
			LogTrace(L"赞助名单：端点 %d 请求失败", index);
			continue;
		}
		if (candidate.empty()) {
			error = L"服务器返回的名单为空";
			LogTrace(L"赞助名单：端点 %d 返回空正文", index);
			continue;
		}
		const jup_ticket::VerifyResult verdict = jup_ticket::Verify(ticket, nonce, candidate);
		if (!verdict.Ok()) {
			error = verdict.Text();
			LogTrace(L"赞助名单：端点 %d 票据校验失败 —— %s", index, verdict.Text());
			continue;
		}
		body = candidate;
		LogTrace(L"赞助名单：端点 %d 通过校验 body=%u 字节", index,
			static_cast<unsigned>(body.size()));
		return true;
	}
	LogTrace(L"赞助名单：全部端点失败");
	return false;
}

// ---------------------------------------------------------------- changelog

// version.txt 在站点根，不在 update-server/ 里：把整段尾换成它。
// 域名候选照旧沿用清单那一套，泛解析和顶点域名指向同一台机器。
static std::vector<std::wstring> ChangelogEndpoints()
{
	std::vector<std::wstring> endpoints = UpdateEndpoints();
	const std::wstring manifestTail = L"/update-server/update.php";
	const std::wstring changelogTail = L"/version.txt";
	for (std::wstring& url : endpoints) {
		if (url.size() >= manifestTail.size() &&
			url.compare(url.size() - manifestTail.size(), manifestTail.size(), manifestTail) == 0) {
			url.replace(url.size() - manifestTail.size(), manifestTail.size(), changelogTail);
		}
	}
	return endpoints;
}

bool FetchChangelog(std::string& body, std::wstring& error)
{
	body.clear();
	error.clear();

	int index = 0;
	for (const std::wstring& endpoint : ChangelogEndpoints()) {
		++index;
		std::string ticket;
		std::string candidate;
		// 静态文本没有票据，ticket 传空串即可；HttpGetW 只在拿到票时才要求验签。
		if (!HttpGetW(endpoint, candidate, ticket)) {
			LogTrace(L"更新日志：端点 %d 请求失败", index);
			continue;
		}
		if (candidate.empty()) {
			LogTrace(L"更新日志：端点 %d 返回空正文", index);
			continue;
		}
		body = candidate;
		LogTrace(L"更新日志：端点 %d 取到 %u 字节", index, static_cast<unsigned>(body.size()));
		return true;
	}
	error = L"没能连上官网";
	LogTrace(L"更新日志：全部端点失败");
	return false;
}

// ---------------------------------------------------------------- JSON

// 极简的 JSON 字符串取值：只处理 "key": "value" 这一种形态，够清单用。
static bool JsonString(const std::string& json, const char* key, std::string& value)
{
	const std::string needle = std::string("\"") + key + "\"";
	size_t pos = json.find(needle);
	if (pos == std::string::npos) return false;
	pos = json.find(':', pos + needle.size());
	if (pos == std::string::npos) return false;
	++pos;
	while (pos < json.size() && static_cast<unsigned char>(json[pos]) <= ' ') ++pos;
	if (pos >= json.size() || json[pos] != '"') return false;

	std::string result;
	for (++pos; pos < json.size(); ++pos) {
		const char ch = json[pos];
		if (ch == '"') { value = result; return true; }
		if (ch != '\\') { result.push_back(ch); continue; }
		if (pos + 1 >= json.size()) break;
		const char escape = json[++pos];
		switch (escape) {
		case 'n': result.push_back('\n'); break;
		case 't': result.push_back('\t'); break;
		case 'r': result.push_back('\r'); break;
		case 'b': result.push_back('\b'); break;
		case 'f': result.push_back('\f'); break;
		case '/': result.push_back('/'); break;
		case '\\': result.push_back('\\'); break;
		case '"': result.push_back('"'); break;
		case 'u': {
			if (pos + 4 >= json.size()) return false;
			unsigned code = 0;
			for (int i = 1; i <= 4; ++i) {
				const char digit = json[pos + i];
				unsigned part = 0;
				if (digit >= '0' && digit <= '9') part = static_cast<unsigned>(digit - '0');
				else if (digit >= 'a' && digit <= 'f') part = static_cast<unsigned>(digit - 'a' + 10);
				else if (digit >= 'A' && digit <= 'F') part = static_cast<unsigned>(digit - 'A' + 10);
				else return false;
				code = (code << 4) | part;
			}
			pos += 4;
			if (code < 0x80) {
				result.push_back(static_cast<char>(code));
			} else if (code < 0x800) {
				result.push_back(static_cast<char>(0xC0 | (code >> 6)));
				result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
			} else {
				result.push_back(static_cast<char>(0xE0 | (code >> 12)));
				result.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
				result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
			}
			break;
		}
		default: result.push_back(escape); break;
		}
	}
	return false;
}

// ---------------------------------------------------------------- encrypted API

static bool JsonUint64(const std::string& json, const char* key, unsigned long long& value)
{
	const std::string needle = std::string("\"") + key + "\"";
	size_t pos = json.find(needle);
	if (pos == std::string::npos) return false;
	pos = json.find(':', pos + needle.size());
	if (pos == std::string::npos) return false;
	++pos;
	while (pos < json.size() && static_cast<unsigned char>(json[pos]) <= ' ') ++pos;
	unsigned long long result = 0;
	size_t digits = 0;
	while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') {
		result = result * 10ull + static_cast<unsigned long long>(json[pos] - '0');
		++pos;
		++digits;
	}
	if (digits == 0) return false;
	value = result;
	return true;
}

// 加密 API 调用（DZJS-API/1）。成功后 responsePlain 是解密出来的 JSON 文本。
//
// 每一次请求都重新生成随机会话密钥 K 与 nonce：服务器那边还有 nonce 去重 +
// 时间窗，重放同一个请求包没有意义。
bool ApiCall(const std::string& purpose, const std::string& requestJson,
	std::string& responsePlain, std::wstring& error)
{
	responsePlain.clear();
	error.clear();

	// 1. 生成会话密钥与 nonce。
	unsigned char keyRaw[32] = {};
	jup_ticket::RandomBytes(keyRaw, sizeof(keyRaw));
	const std::string master(reinterpret_cast<const char*>(keyRaw), sizeof(keyRaw));
	jup_ticket::SecureZero(keyRaw, sizeof(keyRaw));
	const jup_api::SessionKeys keys = jup_api::DeriveKeys(master);

	unsigned char nonceRaw[16] = {};
	jup_ticket::RandomBytes(nonceRaw, sizeof(nonceRaw));
	const std::string nonce = jup_ticket::ToHex(nonceRaw, sizeof(nonceRaw));
	const unsigned long long timestamp = jup_ticket::UnixNow();

	// 2. 加密载荷、包裹密钥。
	std::string blob, mac, wrapped;
	if (!jup_api::Seal(keys.c2sEnc, keys.c2sMac,
		jup_api::RequestAad(purpose, nonce, timestamp), requestJson, blob, mac)) {
		error = L"请求加密失败";
		return false;
	}
	if (!jup_api::RsaEncryptPublic(master, wrapped)) {
		error = L"会话密钥加密失败";
		LogTrace(L"API[%S]：RSA 公钥加密失败", purpose.c_str());
		return false;
	}

	std::string body = "{";
	body += "\"v\":\"" + std::string(CURRENT_VERSION) + "\",";
	body += "\"p\":\"" + purpose + "\",";
	body += "\"n\":\"" + nonce + "\",";
	body += "\"t\":" + std::to_string(timestamp) + ",";
	body += "\"k\":\"" + jup_api::B64Encode(wrapped) + "\",";
	body += "\"e\":\"" + blob + "\",";
	body += "\"m\":\"" + mac + "\"}";

	// 3. 上行签名：官方客户端身份。
	const std::string canonical = "DZJS-API/1|" + std::to_string(timestamp) + "|" + nonce + "|" +
		jup_api::Sha256Hex(body);
	std::string signature;
	std::wstring signError;
	if (!jup_feedback_sign::Sign(canonical, signature, signError)) {
		error = signError.empty() ? L"请求签名失败" : signError;
		LogTrace(L"API[%S]：上行签名失败 —— %s", purpose.c_str(), error.c_str());
		return false;
	}

	const std::wstring headers = L"Content-Type: application/json\r\nX-Dzjs-Api-Sig: 1|" +
		std::to_wstring(timestamp) + L"|" + WideFromUtf8(nonce) + L"|" +
		WideFromUtf8(signature) + L"\r\n";

	// 4. 依次尝试端点，每个都要过票据、MAC 与解密三道校验。
	// 上传 zip / 聊天文件、下载聊天文件时请求体或响应体有几 MB，收发超时放宽；
	// 普通小请求保持 6 秒。
	const bool isMarketUpload = purpose == "market" &&
		(requestJson.find("\"op\":\"upload\"") != std::string::npos ||
		 requestJson.find("\"op\":\"update\"") != std::string::npos);
	const bool isChatBig = purpose == "chat" &&
		(requestJson.size() > 100000 || requestJson.find("\"op\":\"file\"") != std::string::npos);
	const DWORD postTimeoutMs = (isMarketUpload || isChatBig) ? 60000 : 6000;
	int index = 0;
	for (const std::wstring& endpoint : ApiEndpoints(purpose)) {
		++index;
		std::string response, ticket;
		if (!HttpPostW(endpoint, headers, body, response, ticket, postTimeoutMs)) {
			if (response == "replayed request") {
				// 上一次尝试其实已经送达（只是回包超时），重试被服务端按重放挡下。
				error = L"网络超时：请求可能已送达，请稍后刷新确认";
			}
			else {
				error = response.empty() ? L"无法连接服务器，或服务器拒绝了本次请求"
					: L"服务器返回错误：" + WideFromUtf8(response);
			}
			LogTrace(L"API[%S]：端点 %d 请求失败 —— %s", purpose.c_str(), index, error.c_str());
			continue;
		}
		const jup_ticket::VerifyResult verdict = jup_ticket::Verify(ticket, nonce, response);
		if (!verdict.Ok()) {
			error = verdict.Text();
			LogTrace(L"API[%S]：端点 %d 票据校验失败 —— %s", purpose.c_str(), index, verdict.Text());
			continue;
		}
		unsigned long long serverTs = 0;
		std::string encBlob, respMac;
		if (!JsonUint64(response, "t", serverTs) || !JsonString(response, "e", encBlob) ||
			!JsonString(response, "m", respMac)) {
			error = L"服务器响应格式错误";
			LogTrace(L"API[%S]：端点 %d 响应字段缺失", purpose.c_str(), index);
			continue;
		}
		std::string plain;
		if (!jup_api::Open(keys.s2cEnc, keys.s2cMac,
			jup_api::ResponseAad(purpose, nonce, serverTs), encBlob, respMac, plain)) {
			error = L"服务器响应解密失败";
			LogTrace(L"API[%S]：端点 %d 响应 MAC 或解密不符", purpose.c_str(), index);
			continue;
		}
		responsePlain = plain;
		LogTrace(L"API[%S]：端点 %d 成功 plain=%u 字节", purpose.c_str(), index,
			static_cast<unsigned>(plain.size()));
		return true;
	}
	LogTrace(L"API[%S]：全部端点失败", purpose.c_str());
	return false;
}

// ---------------------------------------------------------------- public

bool Fetch(Info& info)
{
	info = Info();

	// 记录执行环境。排查"改了没生效"时先看这行：
	// 它能证明跑的是哪个构建，并暴露账号 / 位数 / 是否提权 ——
	// 这几项都可能是"同一个请求有的进程通、有的进程不通"的原因。
	{
		WCHAR user[128] = {};
		DWORD userSize = _countof(user);
		GetUserNameW(user, &userSize);
		WCHAR module[MAX_PATH] = {};
		GetModuleFileNameW(nullptr, module, _countof(module));
		LogTrace(L"更新探测[build=%s]: user=%s pid=%lu x86=%d module=%s",
			JTBuildDateWide(), user[0] ? user : L"(未知)", GetCurrentProcessId(),
#ifdef _WIN64
			0,
#else
			1,
#endif
			module);
	}

	std::string body;
	std::wstring error;
	if (HttpGetManifest(body, error)) {
		std::string version, notes, url, sha256;
		JsonString(body, "version", version);
		JsonString(body, "notes", notes);
		JsonString(body, "url", url);
		JsonString(body, "sha256", sha256);
		info.version = WideFromUtf8(version);
		info.notes = WideFromUtf8(notes);
		info.url = WideFromUtf8(url);
		info.sha256 = WideFromUtf8(sha256);
	}
	else {
		info.error = error;
	}

	// 纯文本回退接口（?getnewver / ?getupdateinfo / ?getupdate）在这里停用：
	// 它们返回裸字符串，既没有票据也无从绑定正文，等于给"验票据"开了个后门。
	// 服务端现在都能力返回 manifest，留着只会成为唯一的绕过路径。

	LogTrace(L"更新探测：解析结果 version=\"%s\" url=%s sha256=%s", info.version.c_str(),
		info.url.empty() ? L"(空)" : L"(有)", info.sha256.empty() ? L"(空)" : L"(有)");
	return !info.version.empty() && !info.url.empty();
}

static std::vector<long> VersionParts(const std::wstring& text)
{
	std::vector<long> parts;
	const wchar_t* cursor = text.c_str();
	while (*cursor) {
		wchar_t* end = nullptr;
		const long value = wcstol(cursor, &end, 10);
		if (end == cursor) break;
		parts.push_back(value);
		cursor = end;
		if (*cursor == L'.') ++cursor;
		else if (*cursor != L'\0') break;
	}
	return parts;
}

int CompareVersions(const std::wstring& left, const std::wstring& right)
{
	std::vector<long> a = VersionParts(left);
	std::vector<long> b = VersionParts(right);
	const size_t count = a.size() > b.size() ? a.size() : b.size();
	a.resize(count, 0);
	b.resize(count, 0);
	for (size_t i = 0; i < count; ++i) {
		if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
	}
	return 0;
}

} // namespace UpdaterManifest
