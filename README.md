\# w32ctx



\*\*A header-only win32k execution context for Windows kernel drivers, synchronised to the desktop compositor's frame clock.\*\*



`w32ctx.h` lets a driver run a caller-supplied callback \*\*on DWM's own GUI thread\*\*, once per composed frame, inside a valid win32k context — without impersonating a thread at call time, without attaching to another process on the hot path, and without a side-channel hook.



```c

PW32\_CONTEXT ctx;

RetrieveContext(NULL, \&ctx);      // find a GUI thread, borrow it, install the detour

AttachToWin32(ctx, MyCallback);   // fires every composed frame

DetachFromWin32(ctx);             // disarm, restore, release

```



\## The idea in one paragraph



Modern Windows no longer routes DirectX calls through win32k data pointers, so the classic DirectX hook is dead. But \*\*DirectComposition\*\* calls still go through data pointers, and DWM invokes DirectComposition's present function at the display refresh rate. Hook that single slot, filter for the compositor as the caller, and every invocation hands you a fresh frame — already on the compositor's GUI thread, already in a valid win32k context.



\## How it works



The library is two halves, and \*\*the ordering between them is the whole design.\*\*



<details>

<summary><b>Bootstrap — the borrowed half (runs once, on your thread)</b></summary>

<br>



```

RetrieveContext()

&#x20; find a GUI thread in the target process

&#x20;   -> reference it, snapshot its win32 thread object + CID

&#x20;   -> push that context onto the calling thread (optionally attach)

&#x20;   -> resolve W32GetSessionState() for \*that\* session

&#x20;   -> atomically swap the DComposition present slot

&#x20;   -> pop the borrowed context

```



Impersonation is needed \*\*only to install the detour\*\*. `W32GetSessionState()` resolves the per-session table from the \*current\* thread's context, so you must be in the correct session to hook the correct table.



</details>



<details>

<summary><b>Steady state — the native half (runs every frame, on the compositor's thread)</b></summary>

<br>



```

NtDCompositionPresent -> Dispatch()

&#x20; -> claim the armed callback (one atomic exchange)

&#x20; -> MyCallback(\&frame)

&#x20; -> chain to the original present

```



Once the detour is live it runs inside the compositor itself, where impersonation is redundant by definition.



</details>



\## API



| Function | Contract |

|---|---|

| `RetrieveContext(config, \&ctx)` | Locates a GUI thread in the target, borrows its context, installs the detour, releases the borrowed context. `PASSIVE\_LEVEL`. One context per system. |

| `RunAsWin32(ctx, callback)` | Arms a \*\*one-shot\*\*; blocks until the callback runs or the timeout expires. |

| `AttachToWin32(ctx, callback)` | Arms \*\*persistently\*\*; waits for the first invocation to confirm liveness, then returns armed. |

| `DetachFromWin32(ctx)` | Disarms, waits for any in-flight callback, restores the original present pointer, releases the context. |

| `PushContext(ctx)` / `PopContext(ctx)` | Manual access to the borrowed half, for callers that must call win32k from their own thread. Push returns holding the context; pop from the same thread. |

| `SetWin32Timeout(ms)` | Default wait for the arming calls; applies to newly created contexts. |

| `GetWin32Export(module, routine)` | Module export lookup, shared with callers needing win32k routines inside a callback. |



\### The callback frame



The detour must satisfy the intercepted routine's ABI, so you are not handed that calling convention directly. The shim builds a frame and calls you:



```c

typedef struct \_W32\_FRAME {

&#x20;   ULONG64 Arguments\[3];   // verbatim arguments of the intercepted routine

&#x20;   ULONG64 Result;         // set when Handled == TRUE

&#x20;   BOOLEAN Handled;        // FALSE = chain to the original present

} W32\_FRAME;



typedef VOID (W32\_CALLBACK)(PW32\_FRAME Frame);

```



\- Leave `Handled` \*\*FALSE\*\* to observe and chain to the original present.

\- Set it \*\*TRUE\*\* with `Result` to override the present return.



\## Usage



```c

\#include "w32ctx.h"



static PW32\_CONTEXT g\_Context;



static VOID OnFrame(PW32\_FRAME Frame)

{

&#x20;   UNREFERENCED\_PARAMETER(Frame);

&#x20;   /\* Runs on the compositor's GUI thread at PASSIVE\_LEVEL.

&#x20;      Must not block. Must not call back into w32ctx. \*/

}



NTSTATUS DriverEntry(PDRIVER\_OBJECT DriverObject, PUNICODE\_STRING RegistryPath)

{

&#x20;   NTSTATUS status = RetrieveContext(NULL, \&g\_Context);

&#x20;   if (!NT\_SUCCESS(status))

&#x20;       return status;



&#x20;   status = AttachToWin32(g\_Context, OnFrame);

&#x20;   if (!NT\_SUCCESS(status)) {

&#x20;       DetachFromWin32(g\_Context);

&#x20;       g\_Context = NULL;

&#x20;       return status;

&#x20;   }



&#x20;   /\* ... \*/



&#x20;   DriverObject->DriverUnload = DriverUnload;

&#x20;   return STATUS\_SUCCESS;

}



static VOID DriverUnload(PDRIVER\_OBJECT DriverObject)

{

&#x20;   /\* The callback lives in this image: unhook before the image can go away. \*/

&#x20;   if (g\_Context != NULL) {

&#x20;       DetachFromWin32(g\_Context);

&#x20;       g\_Context = NULL;

&#x20;   }

}

```



\## Contracts



> \[!WARNING]

> These are not suggestions. Violating them will bugcheck the machine.



\- All entry points are `PASSIVE\_LEVEL` only.

\- Callbacks run at `PASSIVE\_LEVEL` on the compositor's GUI thread, inside the frame. \*\*They must not block\*\* — every microsecond stalls composition for the whole desktop.

\- Callbacks \*\*must not call back into this API.\*\* The `CallbackThread` guard returns `STATUS\_INVALID\_DEVICE\_STATE` instead of self-deadlocking.

\- `PushContext` returns holding the context; `PopContext` must run on the \*\*same thread\*\*.

\- Never unload the driver with a context still armed or a callback still in flight. `DetachFromWin32` returns `STATUS\_DEVICE\_BUSY` in that case — \*\*retry it, do not ignore it.\*\*



> \[!CAUTION]

> \*\*Include from exactly one translation unit per driver.\*\* All state is file-scope `static`, so a second inclusion yields a second context and a second shim; the second `RetrieveContext` would hook over the first and build a chain that never terminates.



\## Configuration



```c

typedef struct \_W32\_CONFIG {

&#x20;   PCSTR   TargetProcessName;   // "dwm.exe"

&#x20;   ULONG32 TableOffset;         // 144 - DComposition table in the session state

&#x20;   ULONG32 PresentOffset;       // 16  - present slot within that table

&#x20;   BOOLEAN AttachProcess;       // TRUE - attach while the borrowed half is active

&#x20;   BOOLEAN PatchSecurityContext;// TRUE - 24H2 fast-resource bypass

} W32\_CONFIG;

```



Pass `NULL` for the defaults shown above.



\## Offsets



The only build-specific numbers in the file, verified against \*\*24H2 (26100)\*\*. Everything else is resolved at run time.



| Constant | Value | Meaning |

|---|---|---|

| `W32\_OFF\_KTHREAD\_WIN32THREAD` | `0x1c8` | `\_KTHREAD->Win32Thread` |

| `W32\_OFF\_ETHREAD\_CID` | `0x508` | `\_ETHREAD->Cid` |

| `W32\_OFF\_EPROCESS\_THREADLISTHEAD` | `0x370` | `\_EPROCESS->ThreadListHead` |

| `W32\_OFF\_ETHREAD\_THREADLISTENTRY` | `0x578` | `\_ETHREAD->ThreadListEntry` |

| `W32\_OFF\_EPROCESS\_ACTIVELINKS` | `0x1d8` | `\_EPROCESS->ActiveProcessLinks` |

| `W32\_OFF\_EPROCESS\_IMAGENAME` | `0x338` | `\_EPROCESS->ImageFileName` |

| `W32\_OFF\_EPROCESS\_OBJECTTABLE` | `0x300` | `\_EPROCESS->ObjectTable` |

| `W32\_OFF\_SESSIONSTATE\_TABLES` | `0x88` | session state → table array |

| `W32\_OFF\_WIN32THREAD\_SECCONTEXT` | `0x30` | 24H2 security-context slot |



> \[!NOTE]

> Point the slot at the wrong session's table and the library refuses with `STATUS\_INVALID\_ADDRESS` rather than hooking garbage.



\## Limitations



\- Targets the compositor's present slot. If the compositor stops calling that slot — or the table stops being writable under HVCI/KDP — `RetrieveContext` fails cleanly with `STATUS\_UNSUCCESSFUL` instead of silently doing nothing. \*\*No CR0/WP workaround is included.\*\*

\- Synchronisation is with the \*\*compositor's\*\* frame rate, not the target application's. That is the intended property, and also the caveat: an application rendering faster or slower than the display will not line up with your callback.

\- Offsets are not derived automatically. Re-verify them per build; `PatchSecurityContext` is the first flag to turn off if the fast-resource path has changed.

\- `DetachFromWin32` drains with a timed heuristic rather than a real grace period. A retired-context list would be stricter; it was left out to keep this a single header.



\## Lineage



Merged from two published projects, both by \[@dognews](https://github.com/dognews):



\- \[`gui\_impersonate.h`](https://gist.github.com/dognews/37063b9aa20d87fcdf1371da801aeeba) — GUI thread impersonation. Contributes the \*\*borrowed half\*\*.

\- \[`DirectCompositionHook`](https://github.com/dognews/DirectCompositionHook) — synchronised kernel drawing. Contributes the \*\*detour\*\*, the session-state chain, and the dispatch shape.



<details>

<summary><b>Changes made in the merge</b></summary>

<br>



\- Impersonation narrowed from the execution path to the install path.

\- Hook lifecycle added (arm, disarm, restore).

\- The frame-argument ABI wrapped behind an own callback type.

\- A `NtUserEnableWindowGDIScaledDpiMessage` communication hook removed as unnecessary once a synchronous rendezvous exists.

\- Defects fixed: module-walk termination, `W32GetSessionState` module lookup, `ReleaseContext` restoring `NULL` instead of the previous value, unreferenced-object validation before touching thread fields, and pool-tag/offset type truncation.



</details>



\## Disclaimer



> \[!CAUTION]

> \*\*Kernel-mode research code.\*\* It patches a system table inside win32k and must be used only on systems you own or are explicitly authorised to test. It will bugcheck when misused, and offsets, structures and behaviour change between Windows builds. \*\*Test in a VM with kernel debugging attached.\*\*

