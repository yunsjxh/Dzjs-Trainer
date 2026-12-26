#pragma once

#include <Windows.h>
#include <string>

enum DRIVER_TRUST_REASON {
    DRIVER_TRUST_UNTRUSTED = 0,
    DRIVER_TRUST_SYSTEM_PROTECTED = 1,
    DRIVER_TRUST_STATIC_PUBLISHER = 2,
    DRIVER_TRUST_DYNAMIC_PUBLISHER = 3,
    DRIVER_TRUST_MD5 = 4
};

struct DRIVER_TRUST_RESULT {
    DRIVER_TRUST_REASON reason;
    LONG trustStatus;
    WCHAR publisher[256];
};

BOOL QueryDriverSignature(
    LPCWSTR driverPath,
    LPWSTR publisher,
    DWORD publisherCharacters,
    LONG* trustStatus);

// 比 QueryDriverSignature 多带回证书指纹，并且验签失败时也尽量把签名主体带回来
// （驱动管理页要用它判断归属，自签名/证书链不受信的文件也能看到是谁签的）。
BOOL QueryDriverSignatureDetails(
    LPCWSTR driverPath,
    std::wstring* publisher,
    std::wstring* thumbprint,
    LONG* trustStatus);

BOOL VerifyAllowedDriverSignature(
    LPCWSTR driverPath,
    LPWSTR publisher,
    DWORD publisherCharacters,
    LONG* trustStatus);

BOOL EvaluateDriverTrust(
    LPCWSTR driverPath,
    DRIVER_TRUST_RESULT* result);
