#pragma once
// 更新清单的获取与版本比较。
//
// 这段逻辑原先只在独立的更新器 EXE（UpdaterMain.cpp）里，主程序拿不到，
// 所以主程序无法自己探测新版本。现在抽成独立模块，编译进主程序链接的
// 静态库（DzjsTrainerUpdater.vcxproj），主程序即可直接调用。
//
// 更新器 EXE 仍然保留它自己那份（不改动已经能工作的代码）。

#include <string>

namespace UpdaterManifest {

struct Info {
	std::wstring version;   // 清单里的版本号，例如 1.0.4
	std::wstring notes;     // 更新说明（可含换行）
	std::wstring url;       // 安装包地址（可能是相对路径）
	std::wstring sha256;    // 安装包 SHA-256（小写十六进制，可能为空）
	// 失败原因（成功时为空）。清单请求现在要通过时效票据校验，
	// 失败可能是"服务器没给票据""签名不符""本机时间差太多"等完全不同的情况，
	// 只回一个 false 会让用户和排查者都无从下手。
	std::wstring error;
};

// 拉取清单。成功返回 true 且 info.version / info.url 非空。
// 依次尝试：随机子域 x2 -> 顶点域名。每个端点都要先通过时效票据校验。
// 失败时 info.error 里是最后一次的原因，可以直接展示给用户。
bool Fetch(Info& info);

// 拉取赞助者名单（DZJS-SPONSORS/1）。成功后 body 是服务器原样的 UTF-8 文本，
// 每行 "lollipop=名字" 或 "milktea=名字|想说的话"，以 # 开头的是注释。
//
// 与清单不同，这个请求是双向签名的：
//   上行  客户端用内置私钥签 X-Dzjs-Sponsor-Sig，服务端验
//   下行  服务端用票据私钥签 X-Dzjs-Ticket，客户端验（同一套 Verify）
//
// 名单会出现在程序界面上，能被改就等于能在别人的软件里署名或挂收款码，
// 所以下行真实性必须有；上行签名则是为了让接口不被当免费 CDN 刷。
// 失败时 error 里是最后一次的原因，调用方可以原样显示。
bool FetchSponsors(std::string& body, std::wstring& error);

// 拉取官网更新日志（站点根的 version.txt，纯文本，按版本分块）。
// 与清单不同，这是公开的静态文件：不签名、不验票据，也不用挑战。
// 失败时 error 里是原因，调用方可以原样显示在页面上。
bool FetchChangelog(std::string& body, std::wstring& error);

// 加密 API 调用（聊天室 / 应用市场，purpose = "chat" / "market"）。
//
// 上下行都加密：每次请求随机会话密钥用服务器 RSA 公钥包裹，正文 AES-256-CBC，
// 两个方向密钥不同；另叠加上行客户端签名与下行票据签名。成功时 responsePlain
// 是服务器回的解密后 JSON 文本；失败时 error 是原因（可能是服务器返回的错误文字）。
bool ApiCall(const std::string& purpose, const std::string& requestJson,
	std::string& responsePlain, std::wstring& error);

// 顶点域名下的服务器根，例如 https://host/update-server/
// 清单里给相对路径时，内置更新用它补成绝对地址。
std::wstring ApexBaseUrl();

// 版本比较：left < right 返回 -1，相等 0，left > right 返回 1。
// 缺失的分量按 0 处理（1.0.5 与 1.0.5.0 视为相同）。
int CompareVersions(const std::wstring& left, const std::wstring& right);

// 启动最早期调一次：先把 Schannel/Negotiate 的出站凭据取一遍，让 secur32 的
// 进程本地包列表在那之前就初始化好。主程序进程里的 WinHTTP TLS 一直报
// SEC_E_SECPKG_NOT_FOUND，而同一份代码在独立进程里正常 —— 如果问题出在
// "首次枚举被启动期的某个动作搞坏"，那提前做掉就能修好；如果这里就失败，
// 说明进程一出生就没有可用的 SSPI，与后续动作无关。返回值即 Schannel 是否可用。
bool WarmupSspi();

// 分层自检：包枚举 / 每个包的凭据 / CNG 提供程序 / 模块加载状态。
// 每进程只跑一次，写在进程内 TLS 失败之后调用。
void DiagnoseSspi();

} // namespace UpdaterManifest
