/* ============================================================================
 *  w32ctx.h -- header-only, frame-synchronised win32k execution context
 *
 *  Merged from: gui_impersonate.h (GUI thread impersonation)
 *               DirectCompositionHook (per-session DComposition detour)
 *
 *  Include from EXACTLY ONE translation unit per driver.  All state is
 *  file-scope static, so including this twice gives you two independent
 *  contexts and two detour shims -- the second RetrieveContext would hook
 *  on top of the first.
 *
 *  Usage:
 *      PW32_CONTEXT ctx;
 *      RetrieveContext(NULL, &ctx);          // borrow + detour
 *      AttachToWin32(ctx, MyCallback);       // every composed frame
 *      RunAsWin32(ctx, MyCallback);          // exactly one frame, blocks
 *      DetachFromWin32(ctx);                 // unhook + release
 *
 *  Callbacks execute on the target's GUI thread, PASSIVE_LEVEL, inside the
 *  frame.  They must not block and must not call back into this API.
 * ========================================================================== */

#pragma once

#ifndef W32CTX_H
#define W32CTX_H

#include <ntifs.h>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4505)   /* unreferenced static function removed     */
#pragma warning(disable: 4100)   /* unreferenced formal parameter            */
#endif

/* win32k internal routines use __fastcall on 32-bit; one convention on x64. */
#if defined(_M_IX86)
#define W32CtxCallConv __fastcall
#else
#define W32CtxCallConv
#endif

/* ============================================================================
 *  Build-specific layout.  Everything else is resolved at run time.
 *  Verified against 24H2 (26100).
 * ========================================================================== */
#define W32_OFF_KTHREAD_WIN32THREAD      0x1c8   /* _KTHREAD->Win32Thread         */
#define W32_OFF_ETHREAD_CID              0x508   /* _ETHREAD->Cid                 */
#define W32_OFF_EPROCESS_THREADLISTHEAD  0x370   /* _EPROCESS->ThreadListHead     */
#define W32_OFF_ETHREAD_THREADLISTENTRY  0x578   /* _ETHREAD->ThreadListEntry     */
#define W32_OFF_EPROCESS_ACTIVELINKS     0x1d8   /* _EPROCESS->ActiveProcessLinks */
#define W32_OFF_EPROCESS_IMAGENAME       0x338   /* _EPROCESS->ImageFileName      */
#define W32_OFF_EPROCESS_OBJECTTABLE     0x300   /* _EPROCESS->ObjectTable        */
#define W32_OFF_SESSIONSTATE_TABLES      0x88    /* session state -> table array  */
#define W32_OFF_WIN32THREAD_SECCONTEXT   0x30    /* 24H2 security-context slot    */

#define W32_DEFAULT_TIMEOUT_MS           2000
#define W32_MAX_LIST_WALK                0x4000

#ifndef W32CTX_POOL_TAG
#define W32CTX_POOL_TAG                  'cxW3'
#endif

/* ============================================================================
 *  Public types
 * ========================================================================== */

/* The detour has to satisfy the intercepted routine's ABI, so the caller does
 * not get handed that calling convention.  The shim builds a frame, calls you,
 * then either chains to the original or honours your override. */
typedef struct _W32_FRAME
{
    ULONG64 Arguments[3];   /* verbatim arguments of the intercepted routine  */
    ULONG64 Result;         /* set when Handled == TRUE                       */
    BOOLEAN Handled;        /* FALSE = chain to original present              */
} W32_FRAME, *PW32_FRAME;

typedef VOID (W32_CALLBACK)(_Inout_ PW32_FRAME Frame);
typedef W32_CALLBACK *PW32_CALLBACK;

typedef struct _W32_CONTEXT W32_CONTEXT, *PW32_CONTEXT;

typedef struct _W32_CONFIG
{
    PCSTR   TargetProcessName;   /* composition owner, normally "dwm.exe"      */
    ULONG32 TableOffset;         /* DComposition table in the session state    */
    ULONG32 PresentOffset;       /* present slot inside that table             */

    /* Faithful to the gist: attach to the target's address space while the
     * inferior path is active.  Needed where W32GetSessionState() resolves the
     * per-session table from the current process. */
    BOOLEAN AttachProcess;

    /* 24H2 fast-resource check bypass.  First thing to turn off on a new build. */
    BOOLEAN PatchSecurityContext;
} W32_CONFIG;

/* ============================================================================
 *  Internal types
 * ========================================================================== */

typedef ULONG64 (W32CtxCallConv *W32CtxPresentFn)(ULONG64, ULONG64, ULONG64);
typedef ULONG64 (*W32CtxGetSessionStateFn)(VOID);

/* Layout is identical to the WDK's private definition; renamed to avoid a
 * redefinition if a future kit starts exporting it. */
typedef struct _W32_LDR_ENTRY
{
    LIST_ENTRY      InLoadOrderLinks;
    LIST_ENTRY      InMemoryOrderLinks;
    LIST_ENTRY      InInitializationOrderLinks;
    PVOID           DllBase;
    PVOID           EntryPoint;
    ULONG           SizeOfImage;
    UNICODE_STRING  FullDllName;
    UNICODE_STRING  BaseDllName;
} W32_LDR_ENTRY, *PW32_LDR_ENTRY;

struct _W32_CONTEXT
{
    W32_CONFIG      Config;
    ULONG           TimeoutMs;

    /* ---- inferior path (gist): borrowed GUI context --------------------- */
    PEPROCESS       Target;          /* referenced target process          */
    PETHREAD        Win32Thread;     /* referenced GUI thread               */
    ULONG64         Win32Value;      /* its win32k thread object            */
    CLIENT_ID       Win32ClientId;   /* its CID                             */

    KAPC_STATE      ApcState;
    BOOLEAN         Attached;

    /* snapshot of the calling thread, taken on push                        */
    PETHREAD        PushedThread;
    CLIENT_ID       SavedClientId;
    ULONG64         SavedWin32Value;

    /* ---- detour (DirectCompositionHook) --------------------------------- */
    LONG64*         Slot;
    ULONG64         Original;

    /* ---- dispatch ------------------------------------------------------- */
    volatile LONG64 OneShot;
    volatile LONG64 Persistent;
    volatile LONG    InFlight;
    volatile LONG    PersistentPending;
    PETHREAD         CallbackThread;   /* reentrancy guard                  */
    KEVENT           Completed;
    KEVENT           FirstRun;
    KMUTEX           PushGate;
    KMUTEX           CmdGate;
};

/* ============================================================================
 *  State
 * ========================================================================== */

static PW32_CONTEXT volatile W32CtxContext   = NULL;
static ULONG                 W32CtxTimeoutMs = W32_DEFAULT_TIMEOUT_MS;

static const W32_CONFIG W32CtxDefaultConfig =
{
    "dwm.exe",
    144,        /* DComposition table offset in the session state   */
    16,         /* present slot within that table                   */
    TRUE,       /* attach while the inferior path is active         */
    TRUE        /* 24H2 security-context patch                      */
};

static ULONG64 W32CtxCallConv W32CtxDispatch(ULONG64 Arg1, ULONG64 Arg2, ULONG64 Arg3);

/* ============================================================================
 *  Helpers
 * ========================================================================== */

static BOOLEAN W32CtxEqualName(_In_ PCSTR A, _In_ PCSTR B)
{
    while (*A != 0 && *B != 0) {
        CHAR a = *A++;
        CHAR b = *B++;
        if (a >= 'A' && a <= 'Z') a = (CHAR)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (CHAR)(b - 'A' + 'a');
        if (a != b) return FALSE;
    }
    return *A == *B;
}

static LARGE_INTEGER W32CtxTimeout(_In_ ULONG Milliseconds)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)Milliseconds * 10000;   /* 100ns units, relative */
    return t;
}

static BOOLEAN W32CtxProcessIsTerminating(_In_ PEPROCESS Process)
{
    if (*(PVOID*)((PUCHAR)Process + W32_OFF_EPROCESS_OBJECTTABLE) == NULL)
        return TRUE;
    if (PsGetProcessExitStatus(Process) != STATUS_PENDING)
        return TRUE;
    return FALSE;
}

/* MmGetSystemRoutineAddress on an exported *variable* returns its address,
 * i.e. the list head itself -- not a PLIST_ENTRY* to dereference. */
static PVOID GetWin32Export(_In_ PCWSTR ModuleName, _In_ PCSTR RoutineName)
{
    UNICODE_STRING AnchorName;
    UNICODE_STRING WantName;
    PLIST_ENTRY    ModuleList;
    PLIST_ENTRY    Link;
    ULONG          Walk = 0;

    if (ModuleName == NULL || RoutineName == NULL)
        return NULL;

    RtlInitUnicodeString(&AnchorName, L"PsLoadedModuleList");
    RtlInitUnicodeString(&WantName, ModuleName);

    ModuleList = (PLIST_ENTRY)MmGetSystemRoutineAddress(&AnchorName);
    if (ModuleList == NULL)
        return NULL;

    for (Link = ModuleList->Flink; Link != ModuleList && Walk++ < W32_MAX_LIST_WALK; Link = Link->Flink)
    {
        PW32_LDR_ENTRY Entry = CONTAINING_RECORD(Link, W32_LDR_ENTRY, InLoadOrderLinks);

        if (Entry->DllBase == NULL)
            continue;

        if (RtlEqualUnicodeString(&Entry->BaseDllName, &WantName, TRUE))
            return RtlFindExportedRoutineByName(Entry->DllBase, RoutineName);
    }

    return NULL;
}

static PEPROCESS W32CtxFindProcessByName(_In_ PCSTR Name)
{
    PEPROCESS First = PsInitialSystemProcess;
    PEPROCESS Cur   = First;
    ULONG     Walk  = 0;

    do {
        CHAR Image[16] = { 0 };

        RtlCopyMemory(Image, (PUCHAR)Cur + W32_OFF_EPROCESS_IMAGENAME, 15);

        if (W32CtxEqualName(Image, Name) && !W32CtxProcessIsTerminating(Cur)) {
            ObReferenceObject(Cur);
            return Cur;
        }

        Cur = (PEPROCESS)((PUCHAR)
              ((PLIST_ENTRY)((PUCHAR)Cur + W32_OFF_EPROCESS_ACTIVELINKS))->Flink
              - W32_OFF_EPROCESS_ACTIVELINKS);
    } while (Cur != First && Walk++ < W32_MAX_LIST_WALK);

    return NULL;
}

/* The reused gist routine, hardened: reference first (with a type check), then
 * validate ownership and liveness, then touch the win32 field. */
static BOOLEAN W32CtxResolveWin32Thread(_In_ PW32_CONTEXT Context)
{
    PLIST_ENTRY Head = (PLIST_ENTRY)((PUCHAR)Context->Target + W32_OFF_EPROCESS_THREADLISTHEAD);
    PLIST_ENTRY Link;
    ULONG       Walk = 0;

    for (Link = Head->Flink; Link != Head && Walk++ < W32_MAX_LIST_WALK; Link = Link->Flink)
    {
        PETHREAD Thread = (PETHREAD)((PUCHAR)Link - W32_OFF_ETHREAD_THREADLISTENTRY);
        ULONG64  Win32;

        if (!NT_SUCCESS(ObReferenceObjectByPointer(Thread, 0, *PsThreadType, KernelMode)))
            continue;

        if (PsGetThreadProcess(Thread) != Context->Target || PsIsThreadTerminating(Thread)) {
            ObDereferenceObject(Thread);
            continue;
        }

        Win32 = *(ULONG64*)((PUCHAR)Thread + W32_OFF_KTHREAD_WIN32THREAD);
        if (Win32 == 0) {
            ObDereferenceObject(Thread);
            continue;
        }

        Context->Win32Thread   = Thread;
        Context->Win32Value    = Win32;
        Context->Win32ClientId = *(CLIENT_ID*)((PUCHAR)Thread + W32_OFF_ETHREAD_CID);
        return TRUE;
    }

    return FALSE;
}

/* Guards against hooking a slot that is not a win32k code pointer: wrong
 * session, shifted offsets, or somebody else's table. */
static BOOLEAN W32CtxPointerInWin32k(_In_ ULONG64 Pointer)
{
    static const PCWSTR ModuleNames[] = { L"win32kfull.sys", L"win32kbase.sys", L"win32k.sys" };
    ULONG Index;

    for (Index = 0; Index < RTL_NUMBER_OF(ModuleNames); Index++)
    {
        UNICODE_STRING AnchorName;
        UNICODE_STRING WantName;
        PLIST_ENTRY    ModuleList;
        PLIST_ENTRY    Link;
        ULONG          Walk = 0;

        RtlInitUnicodeString(&AnchorName, L"PsLoadedModuleList");
        RtlInitUnicodeString(&WantName, ModuleNames[Index]);

        ModuleList = (PLIST_ENTRY)MmGetSystemRoutineAddress(&AnchorName);
        if (ModuleList == NULL)
            return FALSE;

        for (Link = ModuleList->Flink; Link != ModuleList && Walk++ < W32_MAX_LIST_WALK; Link = Link->Flink)
        {
            PW32_LDR_ENTRY Entry = CONTAINING_RECORD(Link, W32_LDR_ENTRY, InLoadOrderLinks);

            if (Entry->DllBase == NULL)
                continue;

            if (RtlEqualUnicodeString(&Entry->BaseDllName, &WantName, TRUE)) {
                ULONG64 Base = (ULONG64)Entry->DllBase;
                return (Pointer >= Base && Pointer < Base + Entry->SizeOfImage);
            }
        }
    }

    return FALSE;
}

/* ============================================================================
 *  Inferior path: borrow a GUI thread's win32 context
 * ========================================================================== */

NTSTATUS PushContext(_In_ PW32_CONTEXT Context)
{
    NTSTATUS Status;
    PETHREAD Self;

    if (Context == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return STATUS_INVALID_LEVEL;

    Status = KeWaitForSingleObject(&Context->PushGate, Executive, KernelMode, FALSE, NULL);
    if (!NT_SUCCESS(Status))
        return Status;

    if (Context->PushedThread != NULL) {
        KeReleaseMutex(&Context->PushGate, FALSE);
        return STATUS_DEVICE_BUSY;
    }

    if (W32CtxProcessIsTerminating(Context->Target)) {
        KeReleaseMutex(&Context->PushGate, FALSE);
        return STATUS_PROCESS_IS_TERMINATING;
    }

    Self = PsGetCurrentThread();

    /* Snapshot, so pop restores what was there instead of NULL (the gist
     * clobbered a pre-existing win32 thread). */
    Context->SavedWin32Value = *(ULONG64*)((PUCHAR)Self + W32_OFF_KTHREAD_WIN32THREAD);
    Context->SavedClientId   = *(CLIENT_ID*)((PUCHAR)Self + W32_OFF_ETHREAD_CID);

    if (Context->Config.AttachProcess) {
        KeStackAttachProcess(Context->Target, &Context->ApcState);
        Context->Attached = TRUE;
    }

    *(ULONG64*)((PUCHAR)Self + W32_OFF_KTHREAD_WIN32THREAD) = Context->Win32Value;
    *(CLIENT_ID*)((PUCHAR)Self + W32_OFF_ETHREAD_CID)       = Context->Win32ClientId;

    /* 24H2 bugchecks in the fast-resource path when the win32 thread still
     * points at its owner; aim it at the thread that is borrowing it. */
    if (Context->Config.PatchSecurityContext && Context->Win32Value != 0)
        *(ULONG64*)((PUCHAR)Context->Win32Value + W32_OFF_WIN32THREAD_SECCONTEXT) = (ULONG64)Self;

    Context->PushedThread = Self;
    return STATUS_SUCCESS;              /* returns holding PushGate */
}

VOID PopContext(_In_ PW32_CONTEXT Context)
{
    PETHREAD Self;

    if (Context == NULL)
        return;

    Self = PsGetCurrentThread();
    if (Context->PushedThread != Self)
        return;                         /* wrong thread: nothing to undo */

    if (Context->Config.PatchSecurityContext && Context->Win32Value != 0)
        *(ULONG64*)((PUCHAR)Context->Win32Value + W32_OFF_WIN32THREAD_SECCONTEXT) =
            (ULONG64)Context->Win32Thread;

    *(CLIENT_ID*)((PUCHAR)Self + W32_OFF_ETHREAD_CID) =
        Context->SavedClientId;
    *(ULONG64*)((PUCHAR)Self + W32_OFF_KTHREAD_WIN32THREAD) =
        Context->SavedWin32Value;

    if (Context->Attached) {
        KeUnstackDetachProcess(&Context->ApcState);
        Context->Attached = FALSE;
    }

    Context->PushedThread = NULL;
    KeReleaseMutex(&Context->PushGate, FALSE);
}

/* ============================================================================
 *  Detour plumbing
 * ========================================================================== */

static NTSTATUS W32CtxInstallDetour(_In_ PW32_CONTEXT Context)
{
    W32CtxGetSessionStateFn GetSessionState;
    ULONG64                 SessionState;
    ULONG64                 Table;
    LONG64*                 Slot;
    ULONG64                 Original;

    /* W32GetSessionState resolves the *current session's* table -- which is
     * why the inferior path must be active here.  Without it we would hook
     * session 0's table and the target would never reach the shim. */
    GetSessionState = (W32CtxGetSessionStateFn)GetWin32Export(L"win32kbase.sys", "W32GetSessionState");
    if (GetSessionState == NULL)
        GetSessionState = (W32CtxGetSessionStateFn)GetWin32Export(L"win32k.sys", "W32GetSessionState");
    if (GetSessionState == NULL)
        return STATUS_PROCEDURE_NOT_FOUND;

    SessionState = GetSessionState();
    if (SessionState == 0)
        return STATUS_UNSUCCESSFUL;

    Table = *(ULONG64*)(SessionState + W32_OFF_SESSIONSTATE_TABLES);
    if (Table == 0)
        return STATUS_UNSUCCESSFUL;

    Table = *(ULONG64*)(Table + Context->Config.TableOffset);
    if (Table == 0)
        return STATUS_UNSUCCESSFUL;

    Slot     = (LONG64*)(Table + Context->Config.PresentOffset);
    Original = (ULONG64)*Slot;

    if (Original == 0 || Original == (ULONG64)(ULONG_PTR)&W32CtxDispatch)
        return STATUS_UNSUCCESSFUL;

    if (!W32CtxPointerInWin32k(Original))
        return STATUS_INVALID_ADDRESS;  /* wrong session / stale offsets */

    Context->Slot     = Slot;
    Context->Original = Original;

    InterlockedExchange64(Slot, (LONGLONG)(ULONG_PTR)&W32CtxDispatch);

    if ((ULONG64)*Slot != (ULONG64)(ULONG_PTR)&W32CtxDispatch)
        return STATUS_UNSUCCESSFUL;     /* read-only: HVCI / KDP          */

    return STATUS_SUCCESS;
}

/* ============================================================================
 *  Dispatch: runs on the target's GUI thread, inside the composed frame
 * ========================================================================== */

static ULONG64 W32CtxCallConv W32CtxDispatch(ULONG64 Arg1, ULONG64 Arg2, ULONG64 Arg3)
{
    PW32_CONTEXT Context = W32CtxContext;
    W32_FRAME    Frame;
    LONGLONG     Callback;

    if (Context == NULL)
        return 0;                       /* unreachable while hooked */

    if (PsGetCurrentProcess() != Context->Target)
        return ((W32CtxPresentFn)Context->Original)(Arg1, Arg2, Arg3);

    /* Claiming *is* the detach: one atomic exchange guarantees "exactly once"
     * even if two frames race into the shim. */
    Callback = InterlockedExchange64(&Context->OneShot, 0);
    if (Callback == 0)
        Callback = InterlockedCompareExchange64(&Context->Persistent, 0, 0);
    if (Callback == 0)
        return ((W32CtxPresentFn)Context->Original)(Arg1, Arg2, Arg3);

    Context->CallbackThread = PsGetCurrentThread();
    InterlockedIncrement(&Context->InFlight);

    Frame.Arguments[0] = Arg1;
    Frame.Arguments[1] = Arg2;
    Frame.Arguments[2] = Arg3;
    Frame.Result       = 0;
    Frame.Handled      = FALSE;

    ((W32_CALLBACK*)(ULONG_PTR)Callback)(&Frame);

    if (!Frame.Handled)
        Frame.Result = ((W32CtxPresentFn)Context->Original)(Arg1, Arg2, Arg3);

    InterlockedDecrement(&Context->InFlight);
    Context->CallbackThread = NULL;

    KeSetEvent(&Context->Completed, IO_NO_INCREMENT, FALSE);

    if (InterlockedCompareExchange(&Context->PersistentPending, 0, 1) == 1)
        KeSetEvent(&Context->FirstRun, IO_NO_INCREMENT, FALSE);

    return Frame.Result;
}

/* An in-flight callback is still executing the includer's image; wait for it
 * with three consecutive clean samples before the driver can go away. */
static BOOLEAN W32CtxDrainCallbacks(_In_ PW32_CONTEXT Context, _In_ ULONG Milliseconds)
{
    LARGE_INTEGER Delay;
    ULONG         Clean = 0;
    ULONG         Elapsed = 0;

    Delay.QuadPart = -10000;            /* 1 ms */

    while (Elapsed++ < Milliseconds)
    {
        if (InterlockedCompareExchange(&Context->InFlight, 0, 0) == 0) {
            if (++Clean >= 3)
                return TRUE;
        } else {
            Clean = 0;
        }

        KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }

    return Clean >= 3;
}

/* ============================================================================
 *  Public API
 * ========================================================================== */

/* Locate a GUI thread in the target, temporarily borrow its win32 context,
 * install the DComposition detour, release the borrowed context.
 * PASSIVE_LEVEL.  One context per system. */
NTSTATUS RetrieveContext(_In_opt_ const W32_CONFIG* Config, _Out_ PW32_CONTEXT* Context)
{
    const W32_CONFIG* Cfg = (Config != NULL) ? Config : &W32CtxDefaultConfig;
    PW32_CONTEXT      Ctx;
    NTSTATUS          Status;
    BOOLEAN           Pushed = FALSE;

    if (Context == NULL)
        return STATUS_INVALID_PARAMETER;
    *Context = NULL;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return STATUS_INVALID_LEVEL;

    Ctx = (PW32_CONTEXT)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Ctx), W32CTX_POOL_TAG);
    if (Ctx == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(Ctx, sizeof(*Ctx));
    Ctx->Config    = *Cfg;
    Ctx->TimeoutMs = W32CtxTimeoutMs;

    KeInitializeMutex(&Ctx->PushGate, 0);
    KeInitializeMutex(&Ctx->CmdGate, 0);
    KeInitializeEvent(&Ctx->Completed, NotificationEvent, FALSE);
    KeInitializeEvent(&Ctx->FirstRun, SynchronizationEvent, FALSE);

    /* 1. inferior path: find the target and one of its GUI threads */
    Ctx->Target = W32CtxFindProcessByName(Ctx->Config.TargetProcessName);
    if (Ctx->Target == NULL) {
        Status = STATUS_NOT_FOUND;
        goto Fail;
    }

    if (!W32CtxResolveWin32Thread(Ctx)) {
        Status = STATUS_NOT_FOUND;
        goto Fail;
    }

    /* 2. borrow its context just long enough to reach win32k */
    Status = PushContext(Ctx);
    if (!NT_SUCCESS(Status))
        goto Fail;
    Pushed = TRUE;

    /* 3. publish before the swap so the shim always has a valid context */
    if (InterlockedCompareExchangePointer((PVOID volatile*)&W32CtxContext, Ctx, NULL) != NULL) {
        Status = STATUS_ALREADY_REGISTERED;
        goto Fail;
    }

    /* 4. detour DComposition present */
    Status = W32CtxInstallDetour(Ctx);
    if (!NT_SUCCESS(Status)) {
        InterlockedExchangePointer((PVOID volatile*)&W32CtxContext, NULL);
        goto Fail;
    }

    /* 5. give the context back */
    PopContext(Ctx);
    Pushed = FALSE;

    *Context = Ctx;
    return STATUS_SUCCESS;

Fail:
    if (Pushed)
        PopContext(Ctx);

    if (Ctx->Win32Thread != NULL)
        ObDereferenceObject(Ctx->Win32Thread);
    if (Ctx->Target != NULL)
        ObDereferenceObject(Ctx->Target);

    ExFreePoolWithTag(Ctx, W32CTX_POOL_TAG);
    return Status;
}

/* Arm a one-shot: the next composed frame on a target thread calls Callback.
 * Blocks until that call has run, or the timeout expires.
 * PASSIVE_LEVEL, never from inside a callback. */
NTSTATUS RunAsWin32(_In_ PW32_CONTEXT Context, _In_ W32_CALLBACK* Callback)
{
    NTSTATUS      Status;
    LARGE_INTEGER Timeout;
    LONGLONG      Leftover;

    if (Context == NULL || Callback == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return STATUS_INVALID_LEVEL;
    if (Context->CallbackThread == PsGetCurrentThread())
        return STATUS_INVALID_DEVICE_STATE;

    Status = KeWaitForSingleObject(&Context->CmdGate, Executive, KernelMode, FALSE, NULL);
    if (!NT_SUCCESS(Status))
        return Status;

    if (InterlockedCompareExchange64(&Context->Persistent, 0, 0) != 0) {
        KeReleaseMutex(&Context->CmdGate, FALSE);
        return STATUS_DEVICE_BUSY;              /* DetachFromWin32 first */
    }

    KeClearEvent(&Context->Completed);
    InterlockedExchange64(&Context->OneShot, (LONGLONG)(ULONG_PTR)Callback);

    Timeout = W32CtxTimeout(Context->TimeoutMs);
    Status  = KeWaitForSingleObject(&Context->Completed, Executive, KernelMode, FALSE, &Timeout);

    /* Disarm.  Non-zero means we removed an unclaimed pointer, so the callback
     * never ran and never will. */
    Leftover = InterlockedExchange64(&Context->OneShot, 0);

    if (Leftover == 0 && Status == STATUS_TIMEOUT) {
        /* The shim may have claimed it a few instructions before we disarmed
         * (call in flight, not pending).  Wait for it so the caller's code
         * cannot vanish underneath it. */
        Timeout = W32CtxTimeout(Context->TimeoutMs);
        Status  = KeWaitForSingleObject(&Context->Completed, Executive, KernelMode, FALSE, &Timeout);
    }

    KeReleaseMutex(&Context->CmdGate, FALSE);
    return Status;
}

/* Same, but re-armed every frame.  Waits for the first invocation so the
 * caller knows the arm is live, then returns. */
NTSTATUS AttachToWin32(_In_ PW32_CONTEXT Context, _In_ W32_CALLBACK* Callback)
{
    NTSTATUS      Status;
    LARGE_INTEGER Timeout;

    if (Context == NULL || Callback == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return STATUS_INVALID_LEVEL;
    if (Context->CallbackThread == PsGetCurrentThread())
        return STATUS_INVALID_DEVICE_STATE;

    Status = KeWaitForSingleObject(&Context->CmdGate, Executive, KernelMode, FALSE, NULL);
    if (!NT_SUCCESS(Status))
        return Status;

    if (InterlockedCompareExchange64(&Context->OneShot, 0, 0) != 0) {
        KeReleaseMutex(&Context->CmdGate, FALSE);
        return STATUS_DEVICE_BUSY;              /* one-shot still armed */
    }

    KeClearEvent(&Context->FirstRun);
    InterlockedExchange64(&Context->Persistent, (LONGLONG)(ULONG_PTR)Callback);
    InterlockedExchange(&Context->PersistentPending, 1);

    Timeout = W32CtxTimeout(Context->TimeoutMs);
    Status  = KeWaitForSingleObject(&Context->FirstRun, Executive, KernelMode, FALSE, &Timeout);

    if (!NT_SUCCESS(Status)) {
        /* Not live: never leave a hook armed behind an error return. */
        InterlockedExchange64(&Context->Persistent, 0);
        InterlockedExchange(&Context->PersistentPending, 0);
    }

    KeReleaseMutex(&Context->CmdGate, FALSE);
    return Status;
}

/* Disarm, wait for any in-flight callback, restore the original present
 * pointer, release the context. */
NTSTATUS DetachFromWin32(_In_ PW32_CONTEXT Context)
{
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG64  Previous;

    if (Context == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return STATUS_INVALID_LEVEL;
    if (Context->CallbackThread == PsGetCurrentThread())
        return STATUS_INVALID_DEVICE_STATE;
    if (Context->PushedThread != NULL)
        return STATUS_DEVICE_BUSY;              /* PopContext first */

    Status = KeWaitForSingleObject(&Context->CmdGate, Executive, KernelMode, FALSE, NULL);
    if (!NT_SUCCESS(Status))
        return Status;

    InterlockedExchange64(&Context->OneShot, 0);
    InterlockedExchange64(&Context->Persistent, 0);
    InterlockedExchange(&Context->PersistentPending, 0);

    /* Unhook first: after this no new thread can enter the shim. */
    if (Context->Slot != NULL)
    {
        Previous = (ULONG64)InterlockedCompareExchange64(
            Context->Slot,
            (LONGLONG)Context->Original,
            (LONGLONG)(ULONG_PTR)&W32CtxDispatch);

        if (Previous != (ULONG64)(ULONG_PTR)&W32CtxDispatch)
            Status = STATUS_UNSUCCESSFUL;       /* hooked over: leave it alone */

        Context->Slot = NULL;
    }

    InterlockedExchangePointer((PVOID volatile*)&W32CtxContext, NULL);

    if (!W32CtxDrainCallbacks(Context, 100)) {
        /* Still inside the includer's image.  Keep the context alive so the
         * caller can retry instead of returning into freed pool. */
        KeReleaseMutex(&Context->CmdGate, FALSE);
        return STATUS_DEVICE_BUSY;
    }

    KeReleaseMutex(&Context->CmdGate, FALSE);

    if (Context->Win32Thread != NULL)
        ObDereferenceObject(Context->Win32Thread);
    if (Context->Target != NULL)
        ObDereferenceObject(Context->Target);

    ExFreePoolWithTag(Context, W32CTX_POOL_TAG);
    return Status;
}

/* Default wait for RunAsWin32 / AttachToWin32; applies to new contexts. */
VOID SetWin32Timeout(_In_ ULONG Milliseconds)
{
    if (Milliseconds != 0)
        W32CtxTimeoutMs = Milliseconds;
}

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#endif /* W32CTX_H */
