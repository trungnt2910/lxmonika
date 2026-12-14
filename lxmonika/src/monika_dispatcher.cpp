#include "monika.h"

#include "os.h"

#include "AutoResource.h"

//
// Pico provider dispatchers
//

// Mess up these concepts, and the runtime consequences will be severe.
static_assert(MaDetails::KernelProcess<PEPROCESS>, "Concept broken");
static_assert(!MaDetails::KernelProcess<PETHREAD>, "Concept broken");
static_assert(!MaDetails::KernelProcess<PVOID>, "Concept broken");

static_assert(MaDetails::KernelThread<PETHREAD>, "Concept broken");
static_assert(!MaDetails::KernelThread<PEPROCESS>, "Concept broken");
static_assert(!MaDetails::KernelThread<PVOID>, "Concept broken");

static_assert(MaDetails::KernelProcessOrThread<PEPROCESS>, "Concept broken");
static_assert(MaDetails::KernelProcessOrThread<PETHREAD>, "Concept broken");
static_assert(!MaDetails::KernelProcessOrThread<PVOID>, "Concept broken");

#define MA_DISPATCH_FREE            (0x1)
#define MA_DISPATCH_NO_FALLBACK     (0x2)

#define MA_DISPATCH_TO_PROVIDER(type, object, function, ...)                                    \
    do                                                                                          \
    {                                                                                           \
        PMA_CONTEXT pContext_ = NULL;                                                           \
        if (NT_SUCCESS(MapGetObjectContext(object, &pContext_)))                                \
        {                                                                                       \
            __try                                                                               \
            {                                                                                   \
                if (MapProviderRoutines[pContext_->Provider].function != NULL)                  \
                {                                                                               \
                    return MapProviderRoutines[pContext_->Provider].function(__VA_ARGS__);      \
                }                                                                               \
            }                                                                                   \
            __finally                                                                           \
            {                                                                                   \
                if constexpr ((type) & MA_DISPATCH_FREE)                                        \
                {                                                                               \
                    MapFreeContext(pContext_);                                                  \
                }                                                                               \
            }                                                                                   \
        }                                                                                       \
        else if constexpr (!((type) & MA_DISPATCH_NO_FALLBACK))                                 \
        {                                                                                       \
            /* Would be impossible for lxmonika-managed processes/threads. */                   \
            /* Also, letting this through would cause infinite recursion. */                    \
            MA_ASSERT(!MapTooLate);                                                             \
            if (MapOriginalProviderRoutines.function != NULL)                                   \
            {                                                                                   \
                return MapOriginalProviderRoutines.function(__VA_ARGS__);                       \
            }                                                                                   \
        }                                                                                       \
    } while (FALSE)

extern "C"
VOID
MapSystemCallDispatch(
    _In_ PPS_PICO_SYSTEM_CALL_INFORMATION SystemCall
)
{
    MA_DISPATCH_TO_PROVIDER(0, PsGetCurrentThread(), DispatchSystemCall, SystemCall);
}

extern "C"
VOID
MapThreadExit(
    _In_ PETHREAD Thread
)
{
    MA_DISPATCH_TO_PROVIDER(MA_DISPATCH_FREE, Thread, ExitThread, Thread);
}

extern "C"
VOID
MapProcessExit(
    _In_ PEPROCESS Process
)
{
    MA_DISPATCH_TO_PROVIDER(MA_DISPATCH_FREE, Process, ExitProcess, Process);
}

extern "C"
BOOLEAN
MapDispatchException(
    _Inout_ PEXCEPTION_RECORD ExceptionRecord,
    _Inout_ PKEXCEPTION_FRAME ExceptionFrame,
    _Inout_ PKTRAP_FRAME TrapFrame,
    _In_ ULONG Chance,
    _In_ KPROCESSOR_MODE PreviousMode
)
{
    MA_DISPATCH_TO_PROVIDER(MA_DISPATCH_NO_FALLBACK, PsGetCurrentThread(),
        DispatchException,
            ExceptionRecord,
            ExceptionFrame,
            TrapFrame,
            Chance,
            PreviousMode
    );

    // This happens when a process like taskmgr.exe attachs one of its threads to a Pico process.
    // The current thread would not be a Pico thread (and has no Pico context), but NT still calls
    // the Pico exception dispatcher.
    MA_DISPATCH_TO_PROVIDER(0, PsGetCurrentProcess(),
        DispatchException,
            ExceptionRecord,
            ExceptionFrame,
            TrapFrame,
            Chance,
            PreviousMode
    );

    return FALSE;
}

extern "C"
NTSTATUS
MapTerminateProcess(
    _In_ PEPROCESS Process,
    _In_ NTSTATUS TerminateStatus
)
{
    MA_DISPATCH_TO_PROVIDER(0, Process, TerminateProcess, Process, TerminateStatus);

    return STATUS_NOT_IMPLEMENTED;
}

extern "C"
_Ret_range_(<= , FrameCount)
ULONG
MapWalkUserStack(
    _In_ PKTRAP_FRAME TrapFrame,
    _Out_writes_to_(FrameCount, return) PVOID* Callers,
    _In_ ULONG FrameCount
)
{
    MA_DISPATCH_TO_PROVIDER(0, PsGetCurrentThread(),
        WalkUserStack,
            TrapFrame,
            Callers,
            FrameCount
    );

    return 0;
}

extern "C"
NTSTATUS
MapGetAllocatedProcessImageName(
    _In_ PEPROCESS Process,
    _Outptr_ PUNICODE_STRING* ImageName
)
{
    // Respect any callbacks registered by providers.
    MA_DISPATCH_TO_PROVIDER(MA_DISPATCH_NO_FALLBACK, Process,
        GetAllocatedProcessImageName,
            Process,
            ImageName
    );

    PMA_CONTEXT pContext = NULL;
    if (NT_SUCCESS(MapGetObjectContext(Process, &pContext))
        && pContext->ImageFileName.Buffer != NULL)
    {
        *ImageName = (PUNICODE_STRING)ExAllocatePool2(
            POOL_FLAG_PAGED, sizeof(UNICODE_STRING), '  aM'
        );

        if (*ImageName == NULL)
        {
            return STATUS_NO_MEMORY;
        }

        // Shallow copy. Only ImageName will be freed later.
        **ImageName = pContext->ImageFileName;

        return STATUS_SUCCESS;
    }

    // As our last resort, fall back to the original routines.
    MA_DISPATCH_TO_PROVIDER(0, Process,
        GetAllocatedProcessImageName,
            Process,
            ImageName
    );

    return STATUS_NOT_FOUND;
}

//
// Pico routine dispatchers
//

#define MA_DISPATCH_TO_KERNEL(object, index, error, nullerror, function, ...)                   \
    do                                                                                          \
    {                                                                                           \
        PMA_CONTEXT pContext = NULL;                                                            \
        if (NT_SUCCESS(MapGetObjectContext(object, index, &pContext)))                          \
        {                                                                                       \
            if (MapOriginalRoutines.function != NULL)                                           \
            {                                                                                   \
                return MapOriginalRoutines.function(__VA_ARGS__);                               \
            }                                                                                   \
            else                                                                                \
            {                                                                                   \
                return nullerror;                                                               \
            }                                                                                   \
        }                                                                                       \
        else                                                                                    \
        {                                                                                       \
            return error;                                                                       \
        }                                                                                       \
    } while (FALSE)

#define MA_SYSTEM_AT_LEAST(version)                                                             \
    (MapSystemAbiVersion >= (version))

#define MA_PROVIDER_AT_LEAST(index, version)                                                    \
    (MapAdditionalProviderRoutines[(index)].AbiVersion >= (version))

static
NTSTATUS
MapCreateProcess(
    _In_ DWORD ProviderIndex,
    _In_ PPS_PICO_PROCESS_ATTRIBUTES ProcessAttributes,
    _In_opt_ PPS_PICO_CREATE_INFO CreateInfo,
    _Outptr_ PHANDLE ProcessHandle
)
{
    if (ProcessAttributes == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    PMA_CONTEXT pContext = MapAllocateContext(
        ProviderIndex, ProcessAttributes->Context, CreateInfo
    );
    if (pContext == NULL)
    {
        return STATUS_NO_MEMORY;
    }
    AUTO_RESOURCE(pContext, MapFreeContext);

    ProcessAttributes->Context = pContext;

    NTSTATUS status;
    HANDLE hdlProcess = NULL;

    static BOOLEAN MapRanAbiCheck = FALSE;

    if (MA_SYSTEM_AT_LEAST(NTDDI_WIN10_RS4))
    {
        status = ((PS_PICO_CREATE_PROCESS_RS4*)(PVOID)MapOriginalRoutines.CreateProcess)(
            ProcessAttributes, CreateInfo, &hdlProcess);
    }
    else if (MA_SYSTEM_AT_LEAST(NTDDI_WIN10_RS2) && !MapRanAbiCheck)
    {
        MapRanAbiCheck = TRUE;

        Logger::LogTrace("Running ABI check before initial CreateProcess dispatch.");

        // It would be nice if we could run this during initialization.
        // However, starting processes when the system has not finished initializing
        // is not a fun thing to do and has caused BSODs during testing.
        // Instead, we wait until everything is ready and a provider starts requesting
        // Pico processes.
        //
        // For threads, the ABI change occurred at RS2 instead of RS4.
        // Fortunately, we can detect RS2 through parameter struct sizes alone.

        // Still use the RS4 callback.
        PS_PICO_CREATE_INFO psTempInfo = CreateInfo != NULL ?
            *CreateInfo : PS_PICO_CREATE_INFO { };

        status = ((PS_PICO_CREATE_PROCESS_RS4*)(PVOID)MapOriginalRoutines.CreateProcess)(
            ProcessAttributes, &psTempInfo, &hdlProcess);

        Logger::LogTrace("First call returned, status=", LogHex, status);

        if (NT_SUCCESS(status))
        {
            if (hdlProcess == NULL)
            {
                Logger::LogTrace("Call succeeded but output parameter is wrong.");
                Logger::LogTrace("Old ABI detected.");

                // This is actually RS3 or lower.
                // The handle is in psTempInfo.
                memcpy(&hdlProcess, &psTempInfo, sizeof(HANDLE));
            }
            else
            {
                Logger::LogTrace("RS4 ABI detected.");

                // This is RS4, not RS2.
                MapSystemAbiVersion = NTDDI_WIN10_RS4;
            }
        }
        else
        {
            // On some other archs, ProcessAttributes is affected instead of hdlProcess.
            // The function would fail due to ProcessAttributes being invalid.
            // The first member, ParentProcess, would be NULL and considered an invalid handle.

            Logger::LogTrace("Call failed, retrying with TH1 variant.");

            // Retry with the TH1 variant.
            status = ((PS_PICO_CREATE_PROCESS_TH1*)(PVOID)MapOriginalRoutines.CreateProcess)(
                ProcessAttributes, &hdlProcess);

            if (!NT_SUCCESS(status))
            {
                Logger::LogTrace("TH1 variant also failed, status=", LogHex, status);
                Logger::LogTrace("Invalidating ABI check results.");
                MapRanAbiCheck = FALSE;
            }
            else
            {
                Logger::LogTrace("Old ABI detected.");
            }
        }
    }
    else // TH1
    {
        status = ((PS_PICO_CREATE_PROCESS_TH1*)(PVOID)MapOriginalRoutines.CreateProcess)(
            ProcessAttributes, &hdlProcess);
    }

    ProcessAttributes->Context = pContext->Context;

    MA_RETURN_IF_FAIL(status);
    AUTO_RESOURCE(hdlProcess, [](auto hdl)
    {
        PEPROCESS pProcess = NULL;
        AUTO_RESOURCE(pProcess, ObfDereferenceObject);

        if (NT_SUCCESS(ObReferenceObjectByHandle(
            hdl,
            0,
            *PsProcessType,
            KernelMode,
            (PVOID*)&pProcess,
            0
        )))
        {
            if (MapOriginalRoutines.TerminateProcess != NULL)
            {
                MapOriginalRoutines.TerminateProcess(pProcess, STATUS_UNSUCCESSFUL);
            }
            else
            {
                // The callback may not be available on earlier Windows versions.

                HANDLE hdlKernelProcess = NULL;
                AUTO_RESOURCE(hdlKernelProcess, ZwClose);

                if (NT_SUCCESS(ObOpenObjectByPointer(
                    pProcess,
                    OBJ_KERNEL_HANDLE,
                    NULL,
                    PROCESS_ALL_ACCESS,
                    *PsProcessType,
                    KernelMode,
                    &hdlKernelProcess
                )))
                {
                    ZwTerminateProcess(hdlKernelProcess, STATUS_UNSUCCESSFUL);
                }
            }
        }

        ZwClose(hdl);
    });

    if (MA_PROVIDER_AT_LEAST(pContext->Provider, NTDDI_WIN10_RS1))
    {
        ACCESS_MASK maskDesired = MapProviderRoutines[pContext->Provider].OpenProcessAllowedAccess;

        if (!MA_SYSTEM_AT_LEAST(NTDDI_WIN10_RS1)
            || maskDesired != MapOriginalProviderRoutines.OpenProcessAllowedAccess)
        {
            // The system does not respect the desired access.

            // For CreateProcess, ntoskrnl apparently generates kernel handles.
            // OBJ_KERNEL_HANDLE must be passed while cloning, otherwise, WSL would fail.

            MA_RETURN_IF_FAIL(ZwDuplicateObject(
                ZwCurrentProcess(),
                hdlProcess,
                ZwCurrentProcess(),
                &hdlProcess,
                maskDesired,
                OBJ_KERNEL_HANDLE,
                DUPLICATE_SAME_ATTRIBUTES | DUPLICATE_CLOSE_SOURCE
            ));
        }
    }

    if (NT_SUCCESS(status))
    {
        *ProcessHandle = hdlProcess;

        // Keep the process and its context alive on success.
        hdlProcess = NULL;
        pContext = NULL;
    }

    return status;
}

static
NTSTATUS
MapCreateThread(
    _In_ DWORD ProviderIndex,
    _In_ PPS_PICO_THREAD_ATTRIBUTES ThreadAttributes,
    _In_opt_ PPS_PICO_CREATE_INFO CreateInfo,
    _Outptr_ PHANDLE ThreadHandle
)
{
    if (ThreadAttributes == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    // RS1 introduces an ABI break for PS_PICO_THREAD_ATTRIBUTES on x64 Windows.
    // Handle these shenanigans here.
    union
    {
        PS_PICO_THREAD_ATTRIBUTES Default;
        PS_PICO_THREAD_ATTRIBUTES_TH1 Th1;
        PS_PICO_THREAD_ATTRIBUTES_RS1 Rs1;
    } psThreadAttributes;

#define MA_PICO_FIELDS(Shared, Rs1Only, Last)   \
    Shared(Process)                             \
    Shared(UserStack)                           \
    Shared(StartRoutine)                        \
    Shared(StartParameter1)                     \
    Shared(StartParameter2)                     \
    Shared(UserFsBase)                          \
    Shared(UserGsBase)                          \
    Rs1Only(UserFsSeg)                          \
    Rs1Only(UserGsSeg)                          \
    Rs1Only(Rax)                                \
    Rs1Only(Rbx)                                \
    Rs1Only(Rcx)                                \
    Rs1Only(Rdx)                                \
    Rs1Only(Rdi)                                \
    Rs1Only(Rsi)                                \
    Rs1Only(Rbp)                                \
    Rs1Only(R8)                                 \
    Rs1Only(R9)                                 \
    Rs1Only(R10)                                \
    Rs1Only(R11)                                \
    Rs1Only(R12)                                \
    Rs1Only(R13)                                \
    Rs1Only(R14)                                \
    Rs1Only(R15)                                \
    Last(Context)

#define MA_PICO_BIND(Field) Field,
#define MA_PICO_BIND_LAST(Field) Field
#define MA_PICO_SKIP(Field)
#define MA_PICO_HAS_FIELD(Field) && requires(T Attributes) { Attributes.Field; }
#define MA_PICO_COPY(Field) attributes.Field = (decltype(attributes.Field))Source.Field;

    const auto CopyThreadAttributes = [&](auto& SystemAttributes, PVOID*& SystemContext)
    {
        using TH1 = decltype(SystemAttributes.Th1);
        using RS1 = decltype(SystemAttributes.Rs1);

        if constexpr (MaDetails::IsSameType<TH1, RS1>::Value)
        {
            // For most archs, there is no ABI break. The two names are typedefs to the same struct.
            SystemAttributes.Default = *ThreadAttributes;
            SystemContext = &SystemAttributes.Default.Context;
        }
        else
        {
            // Check both the named fields and the number of fields in each layout.
            constexpr auto CheckFields = []<typename T>() consteval
            {
                if constexpr (MaDetails::IsSameType<T, TH1>::Value)
                {
                    static_assert(true MA_PICO_FIELDS(
                        MA_PICO_HAS_FIELD, MA_PICO_SKIP, MA_PICO_HAS_FIELD
                    ));
                    [[maybe_unused]] const auto [
                        MA_PICO_FIELDS(MA_PICO_BIND, MA_PICO_SKIP, MA_PICO_BIND_LAST)
                    ] = T{};
                }
                else
                {
                    static_assert(true MA_PICO_FIELDS(
                        MA_PICO_HAS_FIELD, MA_PICO_HAS_FIELD, MA_PICO_HAS_FIELD
                    ));
                    [[maybe_unused]] const auto [
                        MA_PICO_FIELDS(MA_PICO_BIND, MA_PICO_BIND, MA_PICO_BIND_LAST)
                    ] = T{};
                }
            };
            CheckFields.template operator()<TH1>();
            CheckFields.template operator()<RS1>();

            const auto Convert = []<typename Destination>(const auto& Source) -> Destination
            {
                // RS1-only fields start at zero when translating from TH1.
                Destination attributes{};
                MA_PICO_FIELDS(MA_PICO_COPY, MA_PICO_SKIP, MA_PICO_COPY)
                return attributes;
            };

            const BOOLEAN bProviderAtLeastRs1 =
                MA_PROVIDER_AT_LEAST(ProviderIndex, NTDDI_WIN10_RS1);
            const auto* pProviderTh1 = (const TH1*)ThreadAttributes;
            const auto* pProviderRs1 = (const RS1*)ThreadAttributes;

            if (MA_SYSTEM_AT_LEAST(NTDDI_WIN10_RS1))
            {
                SystemAttributes.Rs1 = bProviderAtLeastRs1
                    ? *pProviderRs1
                    : Convert.template operator()<RS1>(*pProviderTh1);
                SystemContext = &SystemAttributes.Rs1.Context;
            }
            else // TH1
            {
                SystemAttributes.Th1 = bProviderAtLeastRs1
                    ? Convert.template operator()<TH1>(*pProviderRs1)
                    : *pProviderTh1;
                SystemContext = &SystemAttributes.Th1.Context;
            }
        }
    };

    PVOID* pSystemThreadAttributesContext = NULL;
    CopyThreadAttributes(psThreadAttributes, pSystemThreadAttributesContext);

#undef MA_PICO_COPY
#undef MA_PICO_HAS_FIELD
#undef MA_PICO_SKIP
#undef MA_PICO_BIND_LAST
#undef MA_PICO_BIND
#undef MA_PICO_FIELDS

    BOOLEAN bBelongsToProvider = FALSE;

    {
        PEPROCESS pHostProcess = NULL;
        MA_RETURN_IF_FAIL(ObReferenceObjectByHandle(
            ThreadAttributes->Process,
            0,
            *PsProcessType,
            KernelMode,
            (PVOID*)&pHostProcess,
            0
        ));
        AUTO_RESOURCE(pHostProcess, ObfDereferenceObject);

        PMA_CONTEXT pHostProcessContext = NULL;
        MA_RETURN_IF_FAIL(MapGetObjectContext(pHostProcess, &pHostProcessContext));

        bBelongsToProvider = pHostProcessContext != NULL
            && pHostProcessContext->Provider == ProviderIndex;
    }

    if (!bBelongsToProvider)
    {
        return STATUS_INVALID_PARAMETER;
    }

    PMA_CONTEXT pContext = MapAllocateContext(
        ProviderIndex, *pSystemThreadAttributesContext, CreateInfo
    );
    if (pContext == NULL)
    {
        return STATUS_NO_MEMORY;
    }
    AUTO_RESOURCE(pContext, MapFreeContext);

    *pSystemThreadAttributesContext = pContext;

    NTSTATUS status;
    HANDLE hdlThread = NULL;

    if (MA_SYSTEM_AT_LEAST(NTDDI_WIN10_RS2))
    {
        status = ((PS_PICO_CREATE_THREAD_RS2*)(PVOID)MapOriginalRoutines.CreateThread)(
            &psThreadAttributes.Default, CreateInfo, &hdlThread);
    }
    else // TH1
    {
        status = ((PS_PICO_CREATE_THREAD_TH1*)(PVOID)MapOriginalRoutines.CreateThread)(
            &psThreadAttributes.Default, &hdlThread);
    }

    *pSystemThreadAttributesContext = pContext->Context;

    MA_RETURN_IF_FAIL(status);
    AUTO_RESOURCE(hdlThread, [](auto hdl)
    {
        PETHREAD pThread = NULL;
        AUTO_RESOURCE(pThread, ObfDereferenceObject);

        if (NT_SUCCESS(ObReferenceObjectByHandle(
            hdl,
            0,
            *PsThreadType,
            KernelMode,
            (PVOID*)&pThread,
            0
        )))
        {
            // Always known to be available.
            MapOriginalRoutines.TerminateThread(pThread, STATUS_UNSUCCESSFUL, TRUE);
        }

        ZwClose(hdl);
    });

    if (MA_PROVIDER_AT_LEAST(pContext->Provider, NTDDI_WIN10_RS1))
    {
        ACCESS_MASK maskDesired = MapProviderRoutines[pContext->Provider].OpenThreadAllowedAccess;

        if (!MA_SYSTEM_AT_LEAST(NTDDI_WIN10_RS1)
            || maskDesired != MapOriginalProviderRoutines.OpenThreadAllowedAccess)
        {
            // The system does not respect the desired access.

            // For CreateThread, however, Windows generates USER mode handles.
            // OBJ_KERNEL_HANDLE must NOT be passed, or a BSOD will occur.

            MA_RETURN_IF_FAIL(ZwDuplicateObject(
                ZwCurrentProcess(),
                hdlThread,
                ZwCurrentProcess(),
                &hdlThread,
                maskDesired,
                0,
                DUPLICATE_SAME_ATTRIBUTES | DUPLICATE_CLOSE_SOURCE
            ));
        }
    }

    if (NT_SUCCESS(status))
    {
        *ThreadHandle = hdlThread;

        // Keep the thread and its context alive on success.
        hdlThread = NULL;
        pContext = NULL;
    }

    return status;
}

static
PVOID
MapGetProcessContext(
    _In_ DWORD ProviderIndex,
    _In_ PEPROCESS Process
)
{
    PMA_CONTEXT pContext = NULL;
    if (!NT_SUCCESS(MapGetObjectContext(Process, &pContext))
        || pContext->Provider != ProviderIndex)
    {
        return NULL;
    }

    return pContext->Context;
}

static
PVOID
MapGetThreadContext(
    _In_ DWORD ProviderIndex,
    _In_ PETHREAD Thread
)
{
    PMA_CONTEXT pContext = NULL;
    if (!NT_SUCCESS(MapGetObjectContext(Thread, &pContext))
        || pContext->Provider != ProviderIndex)
    {
        return NULL;
    }

    return pContext->Context;
}

static
VOID
MapSetThreadDescriptorBase(
    _In_ DWORD ProviderIndex,
    _In_ PS_PICO_THREAD_DESCRIPTOR_TYPE Type,
    _In_ ULONG_PTR Base
)
{
    MA_DISPATCH_TO_KERNEL(PsGetCurrentThread(), ProviderIndex,
        (VOID)STATUS_INVALID_PARAMETER, (VOID)STATUS_NOT_SUPPORTED,
        SetThreadDescriptorBase, Type, Base);
}

static
NTSTATUS
MapTerminateProcess(
    _In_ DWORD ProviderIndex,
    _Inout_ PEPROCESS Process,
    _In_ NTSTATUS ExitStatus
)
{
    // TODO: Why __inout for the Process parameter?

    PMA_CONTEXT pContext = NULL;
    MA_RETURN_IF_FAIL(MapGetObjectContext(Process, ProviderIndex, &pContext));

    // By terminating a process, the provider agrees that it does not need the process anymore.
    // However, a parent provider might still reference it in some way, for example, Linux's wait4.
    // Therefore, instead of directly telling the kernel to dispose of the process, we transfer
    // control to the parent provider and return as normal.

    if (pContext->Parent != NULL)
    {
        // Replaces the current context structure with the parent's context structure.
        // We need do swap the contents in-place since NT does not allow us to change the context
        // pointer.
        return MapPopContext(pContext);
    }
    else
    {
        // No more known parents waiting for the process.
        // Directly terminate it and wait for MapProcessExit to clean up the context.
        return MapOriginalRoutines.TerminateProcess(Process, ExitStatus);
    }
}

static
NTSTATUS
MapSetContextThreadInternal(
    _In_ DWORD ProviderIndex,
    _In_ PETHREAD Thread,
    _In_ PCONTEXT ThreadContext,
    _In_ KPROCESSOR_MODE ProbeMode,
    _In_ KPROCESSOR_MODE CtxMode,
    _In_ BOOLEAN PerformUnwind
)
{
    MA_DISPATCH_TO_KERNEL(Thread, ProviderIndex,
        STATUS_INVALID_PARAMETER, STATUS_NOT_SUPPORTED,
        SetContextThreadInternal, Thread, ThreadContext, ProbeMode, CtxMode, PerformUnwind);
}

static
NTSTATUS
MapGetContextThreadInternal(
    _In_ DWORD ProviderIndex,
    _In_ PETHREAD Thread,
    _Inout_ PCONTEXT ThreadContext,
    _In_ KPROCESSOR_MODE ProbeMode,
    _In_ KPROCESSOR_MODE CtxMode,
    _In_ BOOLEAN PerformUnwind
)
{
    MA_DISPATCH_TO_KERNEL(Thread, ProviderIndex,
        STATUS_INVALID_PARAMETER, STATUS_NOT_SUPPORTED,
        GetContextThreadInternal, Thread, ThreadContext, ProbeMode, CtxMode, PerformUnwind);
}

static
NTSTATUS
MapTerminateThread(
    _In_ DWORD ProviderIndex,
    _Inout_ PETHREAD Thread,
    _In_ NTSTATUS ExitStatus,
    _In_ BOOLEAN DirectTerminate
)
{
    // The same strategy is applied as MapTerminateProcess, see the above function for details.

    PMA_CONTEXT pContext = NULL;
    MA_RETURN_IF_FAIL(MapGetObjectContext(Thread, ProviderIndex, &pContext));

    if (pContext->Parent != NULL)
    {
        return MapPopContext(pContext);
    }
    else
    {
        // No more known parents waiting for the process.
        // Directly terminate it and wait for MapProcessExit to clean up the context.
        return MapOriginalRoutines.TerminateThread(Thread, ExitStatus, DirectTerminate);
    }
}

static
NTSTATUS
MapSuspendThread(
    _In_ DWORD ProviderIndex,
    _Inout_ PETHREAD Thread,
    _Out_opt_ PULONG PreviousSuspendCount
)
{
    MA_DISPATCH_TO_KERNEL(Thread, ProviderIndex,
        STATUS_INVALID_PARAMETER, STATUS_NOT_SUPPORTED,
        SuspendThread, Thread, PreviousSuspendCount);
}

static
NTSTATUS
MapResumeThread(
    _In_ DWORD ProviderIndex,
    _Inout_ PETHREAD Thread,
    _Out_opt_ PULONG PreviousSuspendCount
)
{
    MA_DISPATCH_TO_KERNEL(Thread, ProviderIndex,
        STATUS_INVALID_PARAMETER, STATUS_NOT_SUPPORTED,
        ResumeThread, Thread, PreviousSuspendCount);
}

#define MONIKA_PROVIDER(index)                                                                  \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoCreateProcess##index(                                                             \
            _In_ PPS_PICO_PROCESS_ATTRIBUTES ProcessAttributes,                                 \
            _In_opt_ PPS_PICO_CREATE_INFO CreateInfo,                                           \
            _Outptr_ PHANDLE ProcessHandle                                                      \
        )                                                                                       \
    {                                                                                           \
        return MapCreateProcess(index, ProcessAttributes, CreateInfo, ProcessHandle);           \
    }                                                                                           \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoCreateProcessTh1##index(                                                          \
            _In_ PPS_PICO_PROCESS_ATTRIBUTES ProcessAttributes,                                 \
            _Outptr_ PHANDLE ProcessHandle                                                      \
        )                                                                                       \
    {                                                                                           \
        return MapCreateProcess(index, ProcessAttributes, NULL, ProcessHandle);                 \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoCreateThread##index(                                                              \
            _In_ PPS_PICO_THREAD_ATTRIBUTES ThreadAttributes,                                   \
            _In_opt_ PPS_PICO_CREATE_INFO CreateInfo,                                           \
            _Outptr_ PHANDLE ThreadHandle                                                       \
        )                                                                                       \
    {                                                                                           \
        return MapCreateThread(index, ThreadAttributes, CreateInfo, ThreadHandle);              \
    }                                                                                           \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoCreateThreadTh1##index(                                                           \
            _In_ PPS_PICO_THREAD_ATTRIBUTES ThreadAttributes,                                   \
            _Outptr_ PHANDLE ThreadHandle                                                       \
        )                                                                                       \
    {                                                                                           \
        return MapCreateThread(index, ThreadAttributes, NULL, ThreadHandle);                    \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    PVOID                                                                                       \
        MaPicoGetProcessContext##index(                                                         \
            _In_ PEPROCESS Process                                                              \
        )                                                                                       \
    {                                                                                           \
        return MapGetProcessContext(index, Process);                                            \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    PVOID                                                                                       \
        MaPicoGetThreadContext##index(                                                          \
            _In_ PETHREAD Thread                                                                \
        )                                                                                       \
    {                                                                                           \
        return MapGetThreadContext(index, Thread);                                              \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    VOID                                                                                        \
        MaPicoSetThreadDescriptorBase##index(                                                   \
            _In_ PS_PICO_THREAD_DESCRIPTOR_TYPE Type,                                           \
            _In_ ULONG_PTR Base                                                                 \
        )                                                                                       \
    {                                                                                           \
        return MapSetThreadDescriptorBase(index, Type, Base);                                   \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoTerminateProcess##index(                                                          \
            __inout PEPROCESS Process,                                                          \
            __in NTSTATUS ExitStatus                                                            \
        )                                                                                       \
    {                                                                                           \
        return MapTerminateProcess(index, Process, ExitStatus);                                 \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoSetContextThreadInternal##index(                                                  \
            __in PETHREAD Thread,                                                               \
            __in PCONTEXT ThreadContext,                                                        \
            __in KPROCESSOR_MODE ProbeMode,                                                     \
            __in KPROCESSOR_MODE CtxMode,                                                       \
            __in BOOLEAN PerformUnwind                                                          \
        )                                                                                       \
    {                                                                                           \
        return MapSetContextThreadInternal(index,                                               \
            Thread, ThreadContext, ProbeMode, CtxMode, PerformUnwind);                          \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoGetContextThreadInternal##index(                                                  \
            __in PETHREAD Thread,                                                               \
            __inout PCONTEXT ThreadContext,                                                     \
            __in KPROCESSOR_MODE ProbeMode,                                                     \
            __in KPROCESSOR_MODE CtxMode,                                                       \
            __in BOOLEAN PerformUnwind                                                          \
        )                                                                                       \
    {                                                                                           \
        return MapGetContextThreadInternal(index,                                               \
            Thread, ThreadContext, ProbeMode, CtxMode, PerformUnwind);                          \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoTerminateThread##index(                                                           \
            __inout PETHREAD Thread,                                                            \
            __in NTSTATUS ExitStatus,                                                           \
            __in BOOLEAN DirectTerminate                                                        \
        )                                                                                       \
    {                                                                                           \
        return MapTerminateThread(index, Thread, ExitStatus, DirectTerminate);                  \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoSuspendThread##index(                                                             \
            _In_ PETHREAD Thread,                                                               \
            _Out_opt_ PULONG PreviousSuspendCount                                               \
        )                                                                                       \
    {                                                                                           \
        return MapSuspendThread(index, Thread, PreviousSuspendCount);                           \
    }                                                                                           \
                                                                                                \
    extern "C"                                                                                  \
    NTSTATUS                                                                                    \
        MaPicoResumeThread##index(                                                              \
            _In_ PETHREAD Thread,                                                               \
            _Out_opt_ PULONG PreviousSuspendCount                                               \
        )                                                                                       \
    {                                                                                           \
        return MapResumeThread(index, Thread, PreviousSuspendCount);                            \
    }
#include "monika_providers.cpp"
#undef MONIKA_PROVIDER
