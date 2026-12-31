#pragma once
// 客户端加密小工具（DZJS-API/1）。
//
// 这套代码给聊天室、应用市场这类需要真正"双向加密"的接口用：
//
//   上行  请求正文 = AES-256-CBC(json) ；每次请求随机一个 32 字节会话密钥 K，
//         用服务器 RSA 公钥（与票据同一把，kPublicKeyDer）包裹后随请求发出；
//         再叠加内置私钥签名头 X-Dzjs-Api-Sig 证明来自官方客户端。
//   下行  响应正文 = AES-256-CBC(json)，密钥由 K 单向派生（区别于上行密钥）；
//         响应头仍带 X-Dzjs-Ticket（同一把 RSA 私钥签），客户端先验签再解密。
//
// 为什么 RSA 公钥加密而不是对称密钥：客户端是开源的，任何编进 exe 的对称密钥
// 都能被直接抄走；公钥只能加密，解不开 K，抓包的人拿不到会话密钥。私钥只在
// 服务器上，和票据共用一把，不必再养第二对。
//
// 为什么 AES-CBC + HMAC 而不是 CNG 的 GCM：主程序 GUI 进程里 CNG 不可用
// （见 UpdaterTicket.h 顶部说明），CryptoAPI 的 CALG_AES_256 是实测可用的
// 另一套实现。先加密后 MAC（encrypt-then-MAC），两个方向用不同密钥。

#include "UpdaterTicket.h"
#include <algorithm>

namespace jup_api
{
	enum { kKeyBytes = 32, kIvBytes = 16, kMacBytes = 32 };

	// ------------------------------------------------------------ Base64

	inline std::string B64Encode(const unsigned char* data, size_t length)
	{
		static const char table[] =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string out;
		out.reserve(((length + 2) / 3) * 4);
		size_t i = 0;
		while (i + 3 <= length) {
			const unsigned int v = (static_cast<unsigned int>(data[i]) << 16) |
				(static_cast<unsigned int>(data[i + 1]) << 8) |
				static_cast<unsigned int>(data[i + 2]);
			out.push_back(table[(v >> 18) & 63]);
			out.push_back(table[(v >> 12) & 63]);
			out.push_back(table[(v >> 6) & 63]);
			out.push_back(table[v & 63]);
			i += 3;
		}
		if (i + 1 == length) {
			const unsigned int v = static_cast<unsigned int>(data[i]) << 16;
			out.push_back(table[(v >> 18) & 63]);
			out.push_back(table[(v >> 12) & 63]);
			out.push_back('=');
			out.push_back('=');
		}
		else if (i + 2 == length) {
			const unsigned int v = (static_cast<unsigned int>(data[i]) << 16) |
				(static_cast<unsigned int>(data[i + 1]) << 8);
			out.push_back(table[(v >> 18) & 63]);
			out.push_back(table[(v >> 12) & 63]);
			out.push_back(table[(v >> 6) & 63]);
			out.push_back('=');
		}
		return out;
	}

	inline std::string B64Encode(const std::string& bytes)
	{
		return B64Encode(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
	}

	inline bool B64Decode(const std::string& text, std::string& out)
	{
		out.clear();
		if (text.size() % 4 != 0) return false;
		auto value = [](char ch) -> int {
			if (ch >= 'A' && ch <= 'Z') return ch - 'A';
			if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
			if (ch >= '0' && ch <= '9') return ch - '0' + 52;
			if (ch == '+') return 62;
			if (ch == '/') return 63;
			return -1;
		};
		out.reserve((text.size() / 4) * 3);
		for (size_t i = 0; i < text.size(); i += 4) {
			const int a = value(text[i]);
			const int b = value(text[i + 1]);
			if (a < 0 || b < 0) return false;
			const bool padC = text[i + 2] == '=';
			const bool padD = text[i + 3] == '=';
			const int c = padC ? 0 : value(text[i + 2]);
			const int d = padD ? 0 : value(text[i + 3]);
			if (c < 0 || d < 0) return false;
			const unsigned int v = (static_cast<unsigned int>(a) << 18) |
				(static_cast<unsigned int>(b) << 12) |
				(static_cast<unsigned int>(c) << 6) | static_cast<unsigned int>(d);
			out.push_back(static_cast<char>((v >> 16) & 0xff));
			if (!padC) out.push_back(static_cast<char>((v >> 8) & 0xff));
			if (!padD) out.push_back(static_cast<char>(v & 0xff));
			if (padC && i + 4 != text.size()) return false;
		}
		return true;
	}

	// ------------------------------------------------------------ 摘要 / HMAC

	inline std::string Sha256Hex(const std::string& data)
	{
		return jup_ticket::Sha256Hex(data);
	}

	inline std::string HmacSha256Hex(const std::string& key, const std::string& data)
	{
		unsigned char keyBlock[64] = {};
		unsigned char digest[32] = {};
		if (key.size() > sizeof(keyBlock)) {
			jup_ticket::detail::Sha256(key.data(), key.size(), digest);
			memcpy(keyBlock, digest, sizeof(digest));
		}
		else if (!key.empty()) {
			memcpy(keyBlock, key.data(), key.size());
		}
		unsigned char ipad[64];
		unsigned char opad[64];
		for (size_t i = 0; i < sizeof(keyBlock); ++i) {
			ipad[i] = static_cast<unsigned char>(keyBlock[i] ^ 0x36);
			opad[i] = static_cast<unsigned char>(keyBlock[i] ^ 0x5c);
		}
		jup_ticket::detail::Sha256Context ctx;
		jup_ticket::detail::Sha256Reset(&ctx);
		jup_ticket::detail::Sha256Update(&ctx, ipad, sizeof(ipad));
		jup_ticket::detail::Sha256Update(&ctx, reinterpret_cast<const unsigned char*>(data.data()), data.size());
		jup_ticket::detail::Sha256Finish(&ctx, digest);
		jup_ticket::detail::Sha256Reset(&ctx);
		jup_ticket::detail::Sha256Update(&ctx, opad, sizeof(opad));
		jup_ticket::detail::Sha256Update(&ctx, digest, sizeof(digest));
		jup_ticket::detail::Sha256Finish(&ctx, digest);
		return jup_ticket::ToHex(digest, sizeof(digest));
	}

	// 常量时间字符串比较（长度相同才比）。
	inline bool EqualConst(const std::string& left, const std::string& right)
	{
		if (left.size() != right.size()) return false;
		unsigned char diff = 0;
		for (size_t i = 0; i < left.size(); ++i) {
			diff |= static_cast<unsigned char>(left[i] ^ right[i]);
		}
		return diff == 0;
	}

	// ------------------------------------------------------------ 密钥派生

	struct SessionKeys {
		std::string c2sEnc;
		std::string c2sMac;
		std::string s2cEnc;
		std::string s2cMac;
	};

	inline std::string DeriveLabel(const char* label, const std::string& master)
	{
		unsigned char digest[32] = {};
		std::string input = std::string(label) + master;
		jup_ticket::detail::Sha256(input.data(), input.size(), digest);
		return std::string(reinterpret_cast<const char*>(digest), sizeof(digest));
	}

	inline SessionKeys DeriveKeys(const std::string& master)
	{
		SessionKeys keys;
		keys.c2sEnc = DeriveLabel("DZJS-API-ENC|", master);
		keys.c2sMac = DeriveLabel("DZJS-API-MAC|", master);
		keys.s2cEnc = DeriveLabel("DZJS-API-RENC|", master);
		keys.s2cMac = DeriveLabel("DZJS-API-RMAC|", master);
		return keys;
	}

	// ------------------------------------------------------------ AES-256-CBC

	// 把 32 字节 AES-256 密钥导入成 CryptoAPI 句柄。注意不能 CryptGenKey ——
	// 那会生成一把随机密钥，跟我们传进来的 key 毫无关系。
	inline HCRYPTKEY ImportAesKey(HCRYPTPROV provider, const std::string& key)
	{
		struct {
			BLOBHEADER header;
			DWORD keySize;
			BYTE material[32];
		} blob = {};
		blob.header.bType = PLAINTEXTKEYBLOB;
		blob.header.bVersion = CUR_BLOB_VERSION;
		blob.header.aiKeyAlg = CALG_AES_256;
		blob.keySize = 32;
		memcpy(blob.material, key.data(), 32);
		HCRYPTKEY handle = 0;
		if (!CryptImportKey(provider, reinterpret_cast<const BYTE*>(&blob), sizeof(blob), 0, 0, &handle)) {
			return 0;
		}
		return handle;
	}


	inline bool AesCbc(bool encrypt, const std::string& key, const std::string& iv,
		const std::string& input, std::string& output)
	{
		output.clear();
		if (key.size() != 32 || iv.size() != 16) return false;
		HCRYPTPROV provider = 0;
		if (!CryptAcquireContextW(&provider, nullptr, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
			CRYPT_VERIFYCONTEXT)) {
			return false;
		}
		HCRYPTKEY aesKey = ImportAesKey(provider, key);
		bool ok = false;
		if (aesKey) {
			DWORD mode = CRYPT_MODE_CBC;
			BYTE ivBytes[16] = {};
			memcpy(ivBytes, iv.data(), iv.size());
			if (CryptSetKeyParam(aesKey, KP_MODE, reinterpret_cast<const BYTE*>(&mode), 0) &&
				CryptSetKeyParam(aesKey, KP_IV, ivBytes, 0)) {
				const size_t capacity = input.size() + 32;
				std::vector<BYTE> buffer(capacity, 0);
				if (!input.empty()) memcpy(buffer.data(), input.data(), input.size());
				DWORD length = static_cast<DWORD>(input.size());
				if (CryptEncrypt(aesKey, 0, TRUE, 0, buffer.data(), &length,
					static_cast<DWORD>(capacity))) {
					output.assign(reinterpret_cast<const char*>(buffer.data()), length);
					ok = true;
				}
			}
			CryptDestroyKey(aesKey);
		}
		CryptReleaseContext(provider, 0);
		return ok;
	}

	// 解密：密文长度必须是 16 的倍数，结果末尾 PKCS#7 填充会被去掉。
	inline bool AesDecrypt(const std::string& key, const std::string& iv,
		const std::string& cipher, std::string& output)
	{
		output.clear();
		if (key.size() != 32 || iv.size() != 16 || cipher.empty() || cipher.size() % 16 != 0) {
			return false;
		}
		HCRYPTPROV provider = 0;
		if (!CryptAcquireContextW(&provider, nullptr, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
			CRYPT_VERIFYCONTEXT)) {
			return false;
		}
		HCRYPTKEY aesKey = ImportAesKey(provider, key);
		bool ok = false;
		if (aesKey) {
			DWORD mode = CRYPT_MODE_CBC;
			BYTE ivBytes[16] = {};
			memcpy(ivBytes, iv.data(), iv.size());
			if (CryptSetKeyParam(aesKey, KP_MODE, reinterpret_cast<const BYTE*>(&mode), 0) &&
				CryptSetKeyParam(aesKey, KP_IV, ivBytes, 0)) {
				std::vector<BYTE> buffer(cipher.begin(), cipher.end());
				DWORD length = static_cast<DWORD>(buffer.size());
				if (CryptDecrypt(aesKey, 0, TRUE, 0, buffer.data(), &length)) {
					output.assign(reinterpret_cast<const char*>(buffer.data()), length);
					ok = true;
				}
			}
			CryptDestroyKey(aesKey);
		}
		CryptReleaseContext(provider, 0);
		return ok;
	}

	// ------------------------------------------------------------ RSA 公钥加密

	// 用内置服务器公钥（RSA-2048，PKCS#1 v1.5）加密一段短数据（这里固定是
	// 32 字节会话密钥）。失败返回 false。
	//
	// 走 CryptoAPI，不走 CNG：GUI 进程里 BCrypt 不可用。公钥经 CryptImportPublicKeyInfo
	// 导入为 CALG_RSA_KEYX 后可以直接喂给 CryptEncrypt。
	inline bool RsaEncryptPublic(const std::string& plain, std::string& cipherOut)
	{
		cipherOut.clear();
		if (plain.empty() || plain.size() > 200) return false;

		DWORD infoSize = 0;
		if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, jup_ticket::kPublicKeyDer,
			sizeof(jup_ticket::kPublicKeyDer), 0, nullptr, nullptr, &infoSize) || infoSize == 0) {
			return false;
		}
		std::vector<unsigned char> infoBuffer(infoSize);
		if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, jup_ticket::kPublicKeyDer,
			sizeof(jup_ticket::kPublicKeyDer), 0, nullptr, infoBuffer.data(), &infoSize)) {
			return false;
		}
		CERT_PUBLIC_KEY_INFO* publicInfo = reinterpret_cast<CERT_PUBLIC_KEY_INFO*>(infoBuffer.data());

		HCRYPTPROV provider = 0;
		bool ok = false;
		if (CryptAcquireContextW(&provider, nullptr, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
			CRYPT_VERIFYCONTEXT)) {
			HCRYPTKEY key = 0;
			if (CryptImportPublicKeyInfo(provider, X509_ASN_ENCODING, publicInfo, &key)) {
				BYTE buffer[256] = {};
				memcpy(buffer, plain.data(), plain.size());
				DWORD length = static_cast<DWORD>(plain.size());
				if (CryptEncrypt(key, 0, TRUE, 0, buffer, &length, sizeof(buffer))) {
					// CryptoAPI 的 RSA 整块按小端序进出，OpenSSL 用的是大端序；
					// 不反转的话服务端 openssl_private_decrypt 会解出一段乱码
					// （返回 true 但长度不对），和验签那处是同一个坑。
					cipherOut.assign(reinterpret_cast<const char*>(buffer), length);
					std::reverse(cipherOut.begin(), cipherOut.end());
					ok = true;
				}
				CryptDestroyKey(key);
			}
			CryptReleaseContext(provider, 0);
		}
		return ok;
	}

	// ------------------------------------------------------------ 信封

	// aad = "DZJS-API/1|C2S|<purpose>|<nonce>|<ts>"
	inline std::string RequestAad(const std::string& purpose, const std::string& nonce,
		unsigned long long timestamp)
	{
		return "DZJS-API/1|C2S|" + purpose + "|" + nonce + "|" + std::to_string(timestamp);
	}

	// aad = "DZJS-API/1|S2C|<purpose>|<nonce>|<serverTs>"
	inline std::string ResponseAad(const std::string& purpose, const std::string& nonce,
		unsigned long long serverTimestamp)
	{
		return "DZJS-API/1|S2C|" + purpose + "|" + nonce + "|" + std::to_string(serverTimestamp);
	}

	// 加密：输出 blob = base64(iv||cipher)，mac = hex(HMAC-SHA256(macKey, aad|blob))
	inline bool Seal(const std::string& encKey, const std::string& macKey,
		const std::string& aad, const std::string& plaintext,
		std::string& blobOut, std::string& macOut)
	{
		blobOut.clear();
		macOut.clear();
		unsigned char ivRaw[kIvBytes] = {};
		jup_ticket::RandomBytes(ivRaw, sizeof(ivRaw));
		const std::string iv(reinterpret_cast<const char*>(ivRaw), sizeof(ivRaw));
		std::string cipher;
		if (!AesCbc(true, encKey, iv, plaintext, cipher)) return false;
		blobOut = B64Encode(iv + cipher);
		macOut = HmacSha256Hex(macKey, aad + "|" + blobOut);
		return true;
	}

	// 解密并校验 MAC；MAC 不过直接失败，不尝试解密。
	inline bool Open(const std::string& encKey, const std::string& macKey,
		const std::string& aad, const std::string& blob, const std::string& macHex,
		std::string& plaintextOut)
	{
		plaintextOut.clear();
		const std::string expect = HmacSha256Hex(macKey, aad + "|" + blob);
		if (!EqualConst(expect, macHex)) return false;
		std::string raw;
		if (!B64Decode(blob, raw) || raw.size() < kIvBytes + 16 || (raw.size() - kIvBytes) % 16 != 0) {
			return false;
		}
		const std::string iv = raw.substr(0, kIvBytes);
		const std::string cipher = raw.substr(kIvBytes);
		return AesDecrypt(encKey, iv, cipher, plaintextOut);
	}
}
