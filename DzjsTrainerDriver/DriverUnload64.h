#pragma once

#include "Driver64.h"

NTSTATUS
JdrvForceUnloadDriver(
    _In_ const JDRV_FORCE_UNLOAD_REQUEST* Request,
    _In_ ULONG InputLength,
    _In_ JDRV_FORCE_UNLOAD_RESPONSE* Response,
    _In_ ULONG OutputLength,
    _Out_ ULONG_PTR* Information
    );
