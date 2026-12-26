// DriverObject 强拆：绕过 SCM / FltMgr 的停止握手，直接对目标驱动对象下手。
//
// 顺序：
//   1. 按服务名 / DriverObject 名称引用目标（先试常见对象路径，再枚举 \Driver 按 ServiceKeyName 匹配）；
//   2. 拦掉核心系统驱动和无 DriverUnload 的驱动；
//   3. 系统线程里：封住 CREATE/READ/WRITE/DEVICE_CONTROL/INTERNAL_DEVICE_CONTROL 入口，
//      直接调用 DriverObject->DriverUnload，删除 DeviceObject 链，ObMakeTemporaryObject，
//      最后释放引用。
// 该操作不可回滚，目标仍在处理 IRP 或线程未退出时可能导致蓝屏，只在明确确认后用。

#include "Driver64.h"
#include "DriverUnload64.h"
#include "UnloadToken64.h"

// 请求里 name 之后紧跟 144 字节解锁令牌，结构布局和用户态 IoStructs.h 一致。
C_ASSERT(sizeof(JDRV_UNLOAD_TOKEN) == 144);
C_ASSERT(FIELD_OFFSET(JDRV_FORCE_UNLOAD_REQUEST, token) == 144);
C_ASSERT(sizeof(JDRV_FORCE_UNLOAD_REQUEST) == 288);

#define JDRV_FU_POOL_TAG 'uFdJ'
#define JDRV_FU_LOOKUP_TAG 'lFdJ'
#define JDRV_FU_MAX_DEVICES 128UL
#define JDRV_FU_WAIT_TIMEOUT_MS 15000UL
#define JDRV_FU_OBJECT_NAME_CHARS 128UL
#define JDRV_FU_DIRECTORY_BUFFER_BYTES 0x10000UL
#define JDRV_FU_DIRECTORY_MAX_ENTRIES 4096UL

typedef struct _JDRV_FU_OBJECT_DIRECTORY_INFORMATION {
    UNICODE_STRING Name;
    UNICODE_STRING TypeName;
} JDRV_FU_OBJECT_DIRECTORY_INFORMATION, *PJDRV_FU_OBJECT_DIRECTORY_INFORMATION;

typedef struct _JDRV_FU_CONTEXT {
    volatile LONG ReferenceCount;
    PDRIVER_OBJECT DriverObject;
    PDRIVER_UNLOAD DriverUnload;
    NTSTATUS Status;
    NTSTATUS DetailStatus;
    ULONG Stage;
    ULONG ResultFlags;
    ULONG DevicesDeleted;
    PDRIVER_DISPATCH SavedMajor[IRP_MJ_MAXIMUM_FUNCTION + 1];
    BOOLEAN DispatchSealed;
} JDRV_FU_CONTEXT, *PJDRV_FU_CONTEXT;

// WDK 头文件没有声明这些内核入口，按 NT 定义补齐。
NTSYSAPI
NTSTATUS
NTAPI
ObReferenceObjectByName(
    _In_ PUNICODE_STRING ObjectName,
    _In_ ULONG Attributes,
    _In_opt_ PACCESS_STATE PassedAccessState,
    _In_opt_ ACCESS_MASK DesiredAccess,
    _In_ POBJECT_TYPE ObjectType,
    _In_ KPROCESSOR_MODE AccessMode,
    _Inout_opt_ PVOID ParseContext,
    _Out_ PVOID* Object
    );

extern POBJECT_TYPE* IoDriverObjectType;

NTSYSAPI
NTSTATUS
NTAPI
ZwQueryDirectoryObject(
    _In_ HANDLE DirectoryHandle,
    _Out_writes_bytes_opt_(Length) PVOID Buffer,
    _In_ ULONG Length,
    _In_ BOOLEAN ReturnSingleEntry,
    _In_ BOOLEAN RestartScan,
    _Inout_ PULONG Context,
    _Out_opt_ PULONG ReturnLength
    );

// 绝对不能碰的核心驱动（按 DriverObject 名 / ServiceKeyName 匹配，忽略大小写）。
static const PCWSTR g_JdrvFuBlockedNames[] = {
    L"ntoskrnl", L"ntkrnlmp", L"ntkrnlpa", L"hal", L"halacpi",
    L"fltMgr", L"ntfs", L"fastfat", L"exfat", L"refs", L"refsntfs",
    L"volume", L"volmgr", L"volmgrx", L"volsnap", L"volfltr",
    L"mountmgr", L"disk", L"partmgr", L"classpnp", L"storport",
    L"stornvme", L"storahci", L"storqosflt", L"atapi", L"cdrom",
    L"cng", L"ci", L"CLFS", L"ksecdd", L"ksecpkg", L"mssecflt",
    L"mssecCore", L"bindflt", L"WdFilter", L"WdNisDrv", L"Wdf01000",
    L"WdfLdr", L"luafv", L"wcifs", L"CldFlt", L"FileInfo", L"Wof",
    L"FileCrypt", L"tcpip", L"netbt", L"afd", L"HTTP", L"PEAUTH",
    L"ACPI", L"ACPI_HAL", L"pci", L"usbhub", L"USBHUB3", L"USBXHCI",
    L"usbccgp", L"HidUsb", L"kbdclass", L"mouclass", L"kbdhid",
    L"mouhid", L"i8042prt", L"vdrvroot", L"spaceport", L"iorate",
    L"WMIxWDM", L"FsDepends", L"NdisVirtualBus", L"WFPLWFS", L"tdx",
    L"UCPD"
};

/* 不用 ntstrsafe：它的 printf worker 在这里引到用户态 stdio 符号。自己拼名字就够。 */
static ULONG
JdrvFuWideLength(
    _In_opt_z_ const WCHAR* Text
    )
{
    ULONG length = 0UL;

    if (Text == NULL) {
        return 0UL;
    }
    while (Text[length] != L'\0') {
        length += 1UL;
    }
    return length;
}

static BOOLEAN
JdrvFuConcatName(
    _Out_writes_(DestChars) WCHAR* Dest,
    _In_ ULONG DestChars,
    _In_z_ const WCHAR* Prefix,
    _In_reads_(NameChars) const WCHAR* Name,
    _In_opt_ ULONG NameChars
    )
{
    ULONG position = 0UL;
    ULONG index;

    if (Dest == NULL || DestChars == 0UL || Prefix == NULL || Name == NULL) {
        return FALSE;
    }
    for (index = 0UL; Prefix[index] != L'\0'; ++index) {
        if (position + 1UL >= DestChars) {
            return FALSE;
        }
        Dest[position] = Prefix[index];
        position += 1UL;
    }
    if (NameChars == 0UL) {
        NameChars = JdrvFuWideLength(Name);
    }
    for (index = 0UL; index < NameChars; ++index) {
        if (position + 1UL >= DestChars) {
            return FALSE;
        }
        Dest[position] = Name[index];
        position += 1UL;
    }
    Dest[position] = L'\0';
    return TRUE;
}

/* 忽略大小写比较：Left 取 LeftChars 个字符，Right 以 NUL 结尾。 */
static BOOLEAN
JdrvFuWideEquals(
    _In_reads_(LeftChars) const WCHAR* Left,
    _In_ ULONG LeftChars,
    _In_z_ const WCHAR* Right
    )
{
    ULONG index = 0UL;

    if (Left == NULL || Right == NULL) {
        return FALSE;
    }
    while (Right[index] != L'\0') {
        if (index >= LeftChars) {
            return FALSE;
        }
        if (RtlUpcaseUnicodeChar(Left[index]) != RtlUpcaseUnicodeChar(Right[index])) {
            return FALSE;
        }
        index += 1UL;
    }
    return index == LeftChars;
}

static BOOLEAN
JdrvFuNameIsBlocked(
    _In_z_ const WCHAR* LeafName
    )
{
    ULONG index;
    ULONG chars;

    if (LeafName == NULL) {
        return FALSE;
    }
    chars = JdrvFuWideLength(LeafName);
    for (index = 0UL; index < RTL_NUMBER_OF(g_JdrvFuBlockedNames); ++index) {
        if (JdrvFuWideEquals(LeafName, chars, g_JdrvFuBlockedNames[index])) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN
JdrvFuServiceKeyIsBlocked(
    _In_ const UNICODE_STRING* ServiceKeyName
    )
{
    ULONG index;

    if (ServiceKeyName == NULL || ServiceKeyName->Buffer == NULL || ServiceKeyName->Length == 0UL) {
        return FALSE;
    }
    for (index = 0UL; index < RTL_NUMBER_OF(g_JdrvFuBlockedNames); ++index) {
        if (JdrvFuWideEquals(
                ServiceKeyName->Buffer,
                ServiceKeyName->Length / sizeof(WCHAR),
                g_JdrvFuBlockedNames[index])) {
            return TRUE;
        }
    }
    return FALSE;
}

static NTSTATUS
JdrvFuReferenceCandidate(
    _In_z_ const WCHAR* CandidateName,
    _Outptr_ PDRIVER_OBJECT* DriverObjectOut
    )
{
    UNICODE_STRING objectName;
    NTSTATUS status;

    *DriverObjectOut = NULL;
    RtlInitUnicodeString(&objectName, CandidateName);
    // ObReferenceObjectByName 返回对象引用而不是句柄，不能带 OBJ_KERNEL_HANDLE。
    status = ObReferenceObjectByName(
        &objectName,
        OBJ_CASE_INSENSITIVE,
        NULL,
        0,
        *IoDriverObjectType,
        KernelMode,
        NULL,
        (PVOID*)DriverObjectOut);
    if (!NT_SUCCESS(status)) {
        *DriverObjectOut = NULL;
    }
    return status;
}

static const WCHAR*
JdrvFuExtractLeaf(
    _In_ const WCHAR* Name
    )
{
    const WCHAR* leaf = Name;
    const WCHAR* cursor = Name;

    while (*cursor != L'\0') {
        if (*cursor == L'\\') {
            leaf = cursor + 1;
        }
        cursor += 1;
    }
    return leaf;
}

/* SCM 服务名常常和 DriverObject 名不同，枚举 \Driver 按 ServiceKeyName 兜底。 */
static NTSTATUS
JdrvFuReferenceByServiceLeaf(
    _In_z_ const WCHAR* LeafName,
    _Outptr_ PDRIVER_OBJECT* DriverObjectOut
    )
{
    HANDLE directory = NULL;
    UNICODE_STRING directoryName;
    OBJECT_ATTRIBUTES attributes;
    PVOID buffer = NULL;
    ULONG context = 0UL;
    ULONG index;
    NTSTATUS status;
    NTSTATUS result = STATUS_OBJECT_NAME_NOT_FOUND;

    *DriverObjectOut = NULL;
    RtlInitUnicodeString(&directoryName, L"\\Driver");
    InitializeObjectAttributes(
        &attributes,
        &directoryName,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
        NULL,
        NULL);
    status = ZwOpenDirectoryObject(&directory, DIRECTORY_QUERY, &attributes);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, JDRV_FU_DIRECTORY_BUFFER_BYTES, JDRV_FU_LOOKUP_TAG);
    if (buffer == NULL) {
        ZwClose(directory);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (index = 0UL; index < JDRV_FU_DIRECTORY_MAX_ENTRIES; ++index) {
        PJDRV_FU_OBJECT_DIRECTORY_INFORMATION entry = (PJDRV_FU_OBJECT_DIRECTORY_INFORMATION)buffer;
        ULONG returnLength = 0UL;
        WCHAR candidateName[JDRV_FU_OBJECT_NAME_CHARS];
        PDRIVER_OBJECT candidateObject = NULL;
        NTSTATUS candidateStatus;

        RtlZeroMemory(buffer, sizeof(JDRV_FU_OBJECT_DIRECTORY_INFORMATION));
        status = ZwQueryDirectoryObject(
            directory,
            buffer,
            JDRV_FU_DIRECTORY_BUFFER_BYTES,
            TRUE,
            (index == 0UL) ? TRUE : FALSE,
            &context,
            &returnLength);
        if (!NT_SUCCESS(status)) {
            break;
        }
        if (entry->Name.Buffer == NULL || entry->Name.Length == 0UL) {
            continue;
        }
        if (!JdrvFuConcatName(
                candidateName,
                RTL_NUMBER_OF(candidateName),
                L"\\Driver\\",
                entry->Name.Buffer,
                entry->Name.Length / sizeof(WCHAR))) {
            continue;
        }
        candidateStatus = JdrvFuReferenceCandidate(candidateName, &candidateObject);
        if (!NT_SUCCESS(candidateStatus) || candidateObject == NULL) {
            continue;
        }
        {
            BOOLEAN matches = FALSE;
            if (candidateObject->DriverExtension != NULL &&
                JdrvFuWideEquals(
                    candidateObject->DriverExtension->ServiceKeyName.Buffer,
                    candidateObject->DriverExtension->ServiceKeyName.Length / sizeof(WCHAR),
                    LeafName)) {
                matches = TRUE;
            }
            if (!matches) {
                const WCHAR* candidateLeaf = JdrvFuExtractLeaf(candidateName);
                if (JdrvFuWideEquals(candidateLeaf, JdrvFuWideLength(candidateLeaf), LeafName)) {
                    matches = TRUE;
                }
            }
            if (matches) {
                *DriverObjectOut = candidateObject;
                result = STATUS_SUCCESS;
                break;
            }
        }
        ObDereferenceObject(candidateObject);
    }

    ExFreePoolWithTag(buffer, JDRV_FU_LOOKUP_TAG);
    ZwClose(directory);
    return result;
}

static NTSTATUS
JdrvFuResolveDriverObject(
    _In_z_ const WCHAR* RequestedName,
    _In_z_ const WCHAR* LeafName,
    _Outptr_ PDRIVER_OBJECT* DriverObjectOut
    )
{
    WCHAR candidate[JDRV_FU_OBJECT_NAME_CHARS];

    *DriverObjectOut = NULL;
    if (RequestedName[0] == L'\\') {
        if (JdrvFuConcatName(candidate, RTL_NUMBER_OF(candidate), L"", RequestedName, 0UL) &&
            NT_SUCCESS(JdrvFuReferenceCandidate(candidate, DriverObjectOut))) {
            return STATUS_SUCCESS;
        }
    }
    else if (JdrvFuConcatName(candidate, RTL_NUMBER_OF(candidate), L"\\Driver\\", RequestedName, 0UL) &&
             NT_SUCCESS(JdrvFuReferenceCandidate(candidate, DriverObjectOut))) {
        return STATUS_SUCCESS;
    }
    // 文件系统和 mini-filter 的 DriverObject 可能在 \FileSystem\ 或 \FileSystem\Filters\ 下。
    if (JdrvFuConcatName(candidate, RTL_NUMBER_OF(candidate), L"\\FileSystem\\", LeafName, 0UL) &&
        NT_SUCCESS(JdrvFuReferenceCandidate(candidate, DriverObjectOut))) {
        return STATUS_SUCCESS;
    }
    if (JdrvFuConcatName(candidate, RTL_NUMBER_OF(candidate), L"\\FileSystem\\Filters\\", LeafName, 0UL) &&
        NT_SUCCESS(JdrvFuReferenceCandidate(candidate, DriverObjectOut))) {
        return STATUS_SUCCESS;
    }
    if (JdrvFuConcatName(candidate, RTL_NUMBER_OF(candidate), L"\\Driver\\", LeafName, 0UL) &&
        NT_SUCCESS(JdrvFuReferenceCandidate(candidate, DriverObjectOut))) {
        return STATUS_SUCCESS;
    }
    return JdrvFuReferenceByServiceLeaf(LeafName, DriverObjectOut);
}

static NTSTATUS
JdrvFuBlockedDispatch(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp
    )
{
    UNREFERENCED_PARAMETER(DeviceObject);

    Irp->IoStatus.Status = STATUS_ACCESS_DENIED;
    Irp->IoStatus.Information = 0UL;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_ACCESS_DENIED;
}

/* 删除前先完整校验设备链：成环、混入其它驱动或仍被引用时一个都不删。 */
static NTSTATUS
JdrvFuCollectDevices(
    _In_ PDRIVER_OBJECT DriverObject,
    _Out_writes_(MaxDevices) PDEVICE_OBJECT* Devices,
    _In_ ULONG MaxDevices,
    _Out_ ULONG* CountOut
    )
{
    ULONG count = 0UL;
    PDEVICE_OBJECT current = NULL;

    *CountOut = 0UL;
    __try {
        current = DriverObject->DeviceObject;
        while (current != NULL) {
            ULONG index;
            if (count >= MaxDevices) {
                return STATUS_BUFFER_OVERFLOW;
            }
            for (index = 0UL; index < count; ++index) {
                if (Devices[index] == current) {
                    return STATUS_INVALID_DEVICE_REQUEST;
                }
            }
            if (current->DriverObject != DriverObject) {
                return STATUS_OBJECT_TYPE_MISMATCH;
            }
            if (current->ReferenceCount != 0 || current->AttachedDevice != NULL) {
                return STATUS_DEVICE_BUSY;
            }
            Devices[count] = current;
            count += 1UL;
            current = current->NextDevice;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    *CountOut = count;
    return STATUS_SUCCESS;
}

static VOID
JdrvFuWorkerThread(
    _In_ PVOID StartContext
    )
{
    PJDRV_FU_CONTEXT context = (PJDRV_FU_CONTEXT)StartContext;
    PDRIVER_OBJECT driverObject;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG index;

    if (context == NULL || context->DriverObject == NULL) {
        PsTerminateSystemThread(STATUS_INVALID_PARAMETER);
        return;
    }
    driverObject = context->DriverObject;

    // 1. 封住会把 IRP 送进目标驱动的入口。改完的指针不恢复：拆解失败时也不能再放请求进来。
    for (index = 0UL; index <= IRP_MJ_MAXIMUM_FUNCTION; ++index) {
        context->SavedMajor[index] = driverObject->MajorFunction[index];
    }
    driverObject->MajorFunction[IRP_MJ_CREATE] = JdrvFuBlockedDispatch;
    driverObject->MajorFunction[IRP_MJ_READ] = JdrvFuBlockedDispatch;
    driverObject->MajorFunction[IRP_MJ_WRITE] = JdrvFuBlockedDispatch;
    driverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = JdrvFuBlockedDispatch;
    driverObject->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = JdrvFuBlockedDispatch;
    context->DispatchSealed = TRUE;
    context->Stage = JDRV_FORCE_UNLOAD_STAGE_DISPATCH_SEALED;

    // 2. 直接调 DriverUnload。SCM / FltMgr 的拒绝在这一步被绕过。
    if (context->DriverUnload != NULL) {
        __try {
            context->DriverUnload(driverObject);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            status = (NTSTATUS)GetExceptionCode();
        }
        context->ResultFlags |= JDRV_FORCE_UNLOAD_RESULT_UNLOAD_CALLED;
        if (!NT_SUCCESS(status)) {
            goto Finish;
        }
        driverObject->DriverUnload = NULL;
        context->Stage = JDRV_FORCE_UNLOAD_STAGE_DRIVER_UNLOAD;
    }

    // 3. 删掉残留的 DeviceObject（先校验链，再逐个删除）。
    if (driverObject->DeviceObject != NULL) {
        PDEVICE_OBJECT devices[JDRV_FU_MAX_DEVICES];
        ULONG deviceCount = 0UL;

        status = JdrvFuCollectDevices(driverObject, devices, JDRV_FU_MAX_DEVICES, &deviceCount);
        if (!NT_SUCCESS(status)) {
            goto Finish;
        }
        for (index = 0UL; index < deviceCount; ++index) {
            IoDeleteDevice(devices[index]);
            context->DevicesDeleted += 1UL;
        }
        if (driverObject->DeviceObject != NULL) {
            status = STATUS_DEVICE_BUSY;
            goto Finish;
        }
    }
    context->Stage = JDRV_FORCE_UNLOAD_STAGE_DEVICES_DELETED;

    // 4. 设为临时对象：自身的引用释放后，对象管理器可以把 DriverObject 一起回收。
    __try {
        ObMakeTemporaryObject(driverObject);
        context->ResultFlags |= JDRV_FORCE_UNLOAD_RESULT_OBJECT_TEMPORARY;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        // 对象清理失败不影响前面已经完成的拆解。
    }
    context->Stage = JDRV_FORCE_UNLOAD_STAGE_DONE;

Finish:
    context->Status = status;
    if (!NT_SUCCESS(status)) {
        context->DetailStatus = status;
    }
    ObDereferenceObject(driverObject);
    if (InterlockedDecrement(&context->ReferenceCount) == 0) {
        ExFreePoolWithTag(context, JDRV_FU_POOL_TAG);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID
JdrvFuReleaseContext(
    _In_ PJDRV_FU_CONTEXT context
    )
{
    if (context == NULL) {
        return;
    }
    if (InterlockedDecrement(&context->ReferenceCount) == 0) {
        ExFreePoolWithTag(context, JDRV_FU_POOL_TAG);
    }
}

NTSTATUS
JdrvForceUnloadDriver(
    _In_ const JDRV_FORCE_UNLOAD_REQUEST* Request,
    _In_ ULONG InputLength,
    _In_ JDRV_FORCE_UNLOAD_RESPONSE* Response,
    _In_ ULONG OutputLength,
    _Out_ ULONG_PTR* Information
    )
{
    WCHAR requested[JDRV_FORCE_UNLOAD_NAME_CHARS + 1];
    JDRV_UNLOAD_TOKEN token;
    ULONG requestedChars = 0UL;
    const WCHAR* leafName;
    PDRIVER_OBJECT driverObject = NULL;
    PJDRV_FU_CONTEXT context = NULL;
    HANDLE threadHandle = NULL;
    PETHREAD threadObject = NULL;
    LARGE_INTEGER timeout;
    NTSTATUS status;
    NTSTATUS waitStatus;

    if (Request == NULL || Response == NULL || Information == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (InputLength < sizeof(JDRV_FORCE_UNLOAD_REQUEST) ||
        OutputLength < sizeof(JDRV_FORCE_UNLOAD_RESPONSE)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (Request->size != sizeof(JDRV_FORCE_UNLOAD_REQUEST) ||
        Request->version != JDRV_PROTOCOL_VERSION) {
        return STATUS_INVALID_PARAMETER;
    }

    // METHOD_BUFFERED 的请求和响应共用同一块 SystemBuffer：先拷名字和令牌，再清响应。
    RtlCopyMemory(requested, Request->name, JDRV_FORCE_UNLOAD_NAME_CHARS * sizeof(WCHAR));
    requested[JDRV_FORCE_UNLOAD_NAME_CHARS] = L'\0';
    RtlCopyMemory(&token, &Request->token, sizeof(token));
    while (requestedChars < JDRV_FORCE_UNLOAD_NAME_CHARS && requested[requestedChars] != L'\0') {
        requestedChars += 1UL;
    }

    RtlZeroMemory(Response, sizeof(*Response));
    Response->size = sizeof(*Response);
    Response->version = JDRV_PROTOCOL_VERSION;
    *Information = sizeof(*Response);

    // 同等级保护：强拆必须带 CTL_UNINIT 同一份 ECDSA 解锁令牌。没有令牌的
    // 管理员进程只能拿到 STATUS_PRIVILEGE_NOT_HELD，碰不到任何 DriverObject。
    status = JdrvValidateUnloadToken(&token, sizeof(token));
    RtlSecureZeroMemory(&token, sizeof(token));
    if (!NT_SUCCESS(status)) {
        Response->status = STATUS_PRIVILEGE_NOT_HELD;
        Response->detailStatus = status;
        return STATUS_SUCCESS;
    }

    if (requestedChars == 0UL || requestedChars >= JDRV_FORCE_UNLOAD_NAME_CHARS) {
        Response->status = STATUS_INVALID_PARAMETER;
        Response->detailStatus = STATUS_INVALID_PARAMETER;
        return STATUS_SUCCESS;
    }

    leafName = JdrvFuExtractLeaf(requested);
    if (leafName[0] == L'\0') {
        Response->status = STATUS_INVALID_PARAMETER;
        Response->detailStatus = STATUS_INVALID_PARAMETER;
        return STATUS_SUCCESS;
    }

    status = JdrvFuResolveDriverObject(requested, leafName, &driverObject);
    if (!NT_SUCCESS(status)) {
        Response->status = status;
        Response->detailStatus = status;
        return STATUS_SUCCESS;
    }
    Response->stage = JDRV_FORCE_UNLOAD_STAGE_RESOLVED;

    if (driverObject == JdrvGetOwnDriverObject()) {
        ObDereferenceObject(driverObject);
        Response->status = STATUS_ACCESS_DENIED;
        Response->detailStatus = STATUS_ACCESS_DENIED;
        return STATUS_SUCCESS;
    }
    if (JdrvFuNameIsBlocked(leafName) ||
        (driverObject->DriverExtension != NULL &&
         JdrvFuServiceKeyIsBlocked(&driverObject->DriverExtension->ServiceKeyName))) {
        ObDereferenceObject(driverObject);
        Response->status = STATUS_ACCESS_DENIED;
        Response->detailStatus = STATUS_ACCESS_DENIED;
        return STATUS_SUCCESS;
    }
    if (driverObject->DriverStart == NULL || driverObject->DriverSize == 0) {
        ObDereferenceObject(driverObject);
        Response->status = STATUS_INVALID_DEVICE_STATE;
        Response->detailStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_SUCCESS;
    }
    if (driverObject->DriverUnload == NULL) {
        ObDereferenceObject(driverObject);
        Response->status = STATUS_PROCEDURE_NOT_FOUND;
        Response->detailStatus = STATUS_PROCEDURE_NOT_FOUND;
        return STATUS_SUCCESS;
    }

    context = (PJDRV_FU_CONTEXT)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*context), JDRV_FU_POOL_TAG);
    if (context == NULL) {
        ObDereferenceObject(driverObject);
        Response->status = STATUS_INSUFFICIENT_RESOURCES;
        Response->detailStatus = STATUS_INSUFFICIENT_RESOURCES;
        return STATUS_SUCCESS;
    }
    RtlZeroMemory(context, sizeof(*context));
    context->ReferenceCount = 2L;
    context->DriverObject = driverObject;
    context->DriverUnload = driverObject->DriverUnload;
    context->Stage = JDRV_FORCE_UNLOAD_STAGE_RESOLVED;

    status = PsCreateSystemThread(
        &threadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        JdrvFuWorkerThread,
        context);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(context, JDRV_FU_POOL_TAG);
        ObDereferenceObject(driverObject);
        Response->status = status;
        Response->detailStatus = status;
        return STATUS_SUCCESS;
    }
    status = ObReferenceObjectByHandle(
        threadHandle,
        SYNCHRONIZE,
        *PsThreadType,
        KernelMode,
        (PVOID*)&threadObject,
        NULL);
    if (!NT_SUCCESS(status)) {
        ZwClose(threadHandle);
        JdrvFuReleaseContext(context);
        Response->status = status;
        Response->detailStatus = status;
        return STATUS_SUCCESS;
    }

    timeout.QuadPart = -((LONGLONG)JDRV_FU_WAIT_TIMEOUT_MS * 10LL * 1000LL);
    waitStatus = KeWaitForSingleObject(threadObject, Executive, KernelMode, FALSE, &timeout);
    ObDereferenceObject(threadObject);
    ZwClose(threadHandle);

    if (waitStatus == STATUS_SUCCESS) {
        Response->status = context->Status;
        Response->detailStatus = context->DetailStatus;
        Response->stage = context->Stage;
        Response->resultFlags = context->ResultFlags;
        Response->devicesDeleted = context->DevicesDeleted;
    }
    else {
        // 超时：系统线程还在跑，不读取会被并发写的字段，只报等待结果。
        Response->status = waitStatus;
        Response->detailStatus = waitStatus;
    }
    JdrvFuReleaseContext(context);
    return STATUS_SUCCESS;
}
