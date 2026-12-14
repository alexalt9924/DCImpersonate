SESSION LOG

01 · Intake

Request: merge gui\_impersonate.h with DirectCompositionHook, rebased onto a four-verb API — RetrieveContext, RunAsWin32, AttachToWin32, and DetachFromWin32.



02 · Retrieval (07:06:40–47Z)

The gist supplies GUI-thread impersonation. The README and six kernel sources supply the per-session DirectComposition present detour and the session-state offset chain.



03 · Finding

The detour runs inside DWM's own GUI thread, which already holds a valid win32 context — so impersonation is needed only to install it, not to run it. This asymmetry set the architecture: borrow briefly, then execute natively.



04 · v1

Four-file library: header, source, sample, and notes. Added a frame-callback ABI, one-shot and persistent slots, split gates, and slot validation. Catalogued eight defects across both source projects.



05 · Revision

Scope narrowed to "single inlined header, library only." Deleted the sample, the IOCTLs, and all driver plumbing.



06 · v2

One header; everything static; single-translation-unit invariant documented. Dispatch is forward-declared because the install path takes its address. One deliberate deviation: claim-on-entry rather than detach-after — the atomic exchange is itself the exactly-once guarantee.



07 · Log

This entry.



08 · Open

Nothing compiled. Offsets taken on trust from the sources.

