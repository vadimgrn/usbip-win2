Code review for drivers projects: libdrv, vhci_filter, ude_filter, ude.
Pay attention to real issues, skip code formatting stuff, .editorconfig mismatch, etc.

---

### 1. IRQL, Paging, and Memory Residency
- **Calling `PAGED` / `CS_INIT` code at `DISPATCH_LEVEL`**:
  - Any path holding a `KSPIN_LOCK` / `WDFSPINLOCK`, or running inside an IRP completion routine, DPC (`EvtDpcFunc`), timer (`EvtTimerFunc`), `EvtRequestCancel`, or WSK callback (`WskReceiveEvent` / `WskDisconnectEvent`), can run at `DISPATCH_LEVEL`.
  - Subtle trap: dropping the last `WdfObjectReference` or calling `WdfObjectDelete` at `DISPATCH_LEVEL` runs `EvtCleanupCallback` / `EvtDestroyCallback` at `DISPATCH_LEVEL` (e.g., `free(device_attributes&)` in [context.h](file:///D:/usbip-win2/drivers/ude/context.h#L397-L403) must stay non-paged).
- **Calling `PASSIVE_LEVEL`-only APIs at `APC_LEVEL`**:
  - `ExAcquireFastMutex` raises IRQL to `APC_LEVEL` (`FAST_MUTEX` is used in [ude_filter/device.h](file:///D:/usbip-win2/drivers/ude_filter/device.h#L41-L52) and [vhci_filter/driver.h](file:///D:/usbip-win2/drivers/vhci_filter/driver.h#L23)).
  - `PAGED_CODE()` passes at `APC_LEVEL`, so `DISPATCH_LEVEL` checks won't catch this, yet many `Zw*`, `Io*`, `Se*`, registry, and synchronous I/O routines require `PASSIVE_LEVEL` (kernel APCs enabled).
- **Touching `PagedPool` at `DISPATCH_LEVEL`**:
  - Reading/writing `PagedPool` allocations, `UNICODE_STRING::Buffer` backed by paged pool, or WDF memory objects with paged pool while holding a spinlock or inside a completion routine/DPC.
- **Blocking at `DISPATCH_LEVEL`**:
  - `KeWaitForSingleObject`, `WdfWaitLockAcquire` (with non-zero/infinite timeout), `ExWaitForRundownProtectionRelease`, `IoReleaseRemoveLockAndWait`, `WdfTimerStop(..., TRUE)`, `WdfDpcCancel(..., TRUE)`, or synchronous `WdfIoTargetSend*`.
- **IRQL mismatch / leaks**:
  - Early error returns that skip restoring IRQL, or calling `*AtDpcLevel` lock variants when the caller may actually be at `PASSIVE_LEVEL`.

---

### 2. Race Conditions (Between What and What)

#### A. Request Lifecycle (in `ude`)
- **Response vs. Cancel vs. Timeout vs. Detach**:
  - `WdfRequestUnmarkCancelable` returning `STATUS_CANCELLED` means `EvtRequestCancel` is running or about to run — completing the request before `EvtRequestCancel` exits causes double-completion or UAF (`cancel_callback_pending` in [context.h](file:///D:/usbip-win2/drivers/ude/context.h#L317)).
  - Server `RET_SUBMIT` / `RET_UNLINK` arriving concurrently with `EvtRequestCancel` (`CMD_UNLINK`), `timeout_timer`, socket disconnect, or `plugout_hardware`.
- **Send Completion vs. Response Arrival**:
  - A fast server can reply `RET_SUBMIT` *before* the local `WskSend` IRP completion callback has finished referencing the `WDFREQUEST` / MDL (`send_completion_pending` vs. `response_in_progress`).
- **Wire Ordering on a Shared TCP Socket**:
  - Concurrent `WskSend` calls without strict serialization interleave USB/IP headers and payloads on the TCP stream.
- **Stale / Reused Identifiers**:
  - Late `RET_SUBMIT` / `RET_UNLINK` matching a reused `seqnum`, or a delayed async `plugout_hardware_ex` / reattach timer firing after a port was detached and reused by a newer device (guarded by `source_id` in [context.h](file:///D:/usbip-win2/drivers/ude/context.h#L102-L120)).

#### B. Device & Endpoint Lifecycle (in `ude`)
- **In-Flight Attach vs. Abort / Cancel / Session Logoff / VHCI Removal**:
  - `WskGetAddressInfo` / `WskConnect` running while `plugin_hardware` is canceled, the user session logs off, or VHCI enters removal (`device_ctx_ext::attach` and `vhci_ctx::removing` in [context.h](file:///D:/usbip-win2/drivers/ude/context.h#L77-L148)).
- **Plug-in / Receive Startup vs. Immediate Detach**:
  - `UdecxUsbDevicePlugIn` and receive-loop startup racing with `plugout_hardware` or server disconnect (`ude_lock`, `state_lock`, `plugged` vs. `unplugged`).
- **Endpoint Reconfiguration vs. Active Transfers**:
  - `EvtDeviceEndpointsConfigure` / `ude_filter` `SELECT_CONFIGURATION`, `SELECT_INTERFACE`, `RESET_PIPE` racing with queued/in-flight transfers (`endpoints.rundown`, `endpoints.config_state`, `sends.rundown`).
- **WSK Callbacks vs. Socket Close**:
  - `WskReceiveEvent` / `WskDisconnectEvent` firing concurrently with `WskCloseSocket`, or closing a socket while `WskSend` / `WskReceive` IRPs are still in flight.
  - Ring-buffer producer (`WskReceiveEvent` at `DISPATCH_LEVEL`) vs. consumer / abort latch (`recv.aborted`).

#### C. WDM Filter PnP & Device Tree (in `ude_filter` / `vhci_filter`)
- **`BusRelations` vs. Child PnP Removal**:
  - Parent `IRP_MN_QUERY_DEVICE_RELATIONS` (`BusRelations`) racing with child `IRP_MN_START_DEVICE`, `IRP_MN_SURPRISE_REMOVAL`, or `IRP_MN_REMOVE_DEVICE` (`children_lock`, `bus_present`, `previous` in [ude_filter/device.h](file:///D:/usbip-win2/drivers/ude_filter/device.h#L36-L61)).
- **Incoming I/O vs. `IRP_MN_REMOVE_DEVICE`**:
  - `IRP_MJ_CREATE`, `IRP_MJ_INTERNAL_DEVICE_CONTROL`, or `IRP_MN_QUERY_INTERFACE` arriving during removal — must hold `IO_REMOVE_LOCK` across dispatch/completion and wait via `IoReleaseRemoveLockAndWait` *before* `IoDetachDevice`/`IoDeleteDevice`.
- **Direct-Call Interface Lifetime**:
  - `USB_BUS_INTERFACE_USBDI_GUID` callbacks hooked by `ude_filter` invoked concurrently with or after device removal (not guarded by IRP dispatch `IO_REMOVE_LOCK`).
- **PnP State Transitions**:
  - `IRP_MN_QUERY_REMOVE_DEVICE` -> `IRP_MN_CANCEL_REMOVE_DEVICE` vs. `IRP_MN_SURPRISE_REMOVAL` (`removing` / `surprise_removed` flags).
- **Cross-Driver Calls (`ude_filter` -> `ude`)**:
  - `query_port_isolation` / `register_hub_filter` / URB forwarding racing with VHCI teardown (`hub.vhci` reference validity).

#### D. Control Device & Notifications
- `IRP_MJ_CREATE` / `IRP_MJ_READ` / `IRP_MJ_CLEANUP` / `IRP_MJ_CLOSE` racing with VHCI broadcasting state changes across `vhci_ctx::events.fileobjects`.

---

### 3. Deadlocks & Lock-Usage Bugs
- **Lock-Order Inversion (AB / BA)**:
  - Check consistent ordering across `ude_lock`, `ports.lock`, `events.lock`, `reattach.lock`, `state_lock`, `endpoints.lock`, `requests.lock`, `children_lock`, and `iso_lock`.
- **Calling Re-entrant APIs While Holding a Lock**:
  - Completing a `WDFREQUEST`, calling `IoCallDriver`, `WdfObjectDelete`, `WdfTimerStop(..., TRUE)`, `WdfDpcCancel(..., TRUE)`, `WdfRequestCancelSentRequest`, or `Udecx*` while holding a spinlock, waitlock, or fast mutex can synchronously re-enter our own callback and deadlock.
- **Self-Deadlock**:
  - Re-acquiring a non-recursive lock (`KSPIN_LOCK`, `WDFSPINLOCK`, `WDFWAITLOCK`, `FAST_MUTEX`) on the same thread.
- **Unnamed RAII Lock Temporaries**:
  - `wdf::spinlock(lock);` / `wdf::waitlock(lock);` releases immediately at the semicolon, leaving the critical section unprotected.

---

### 4. Object Lifetime, Reference Counting & Teardown Order
- **Dangling Context Pointers in Async Callbacks**:
  - Passing raw `device_ctx*`, `device_ctx_ext*`, `filter_ext*`, or `wsk::SOCKET*` to work items, timers, DPCs, WSK `SocketContext`, or IRP completions without holding a reference (`WdfObjectReference`, `ObReferenceObject`, `EX_RUNDOWN_REF`, or `IO_REMOVE_LOCK`) until the callback finishes.
- **WDF Child Objects vs. `WdfObjectReference`**:
  - A `WdfObjectReference` keeps a parent object's memory alive, **not** its child WDF objects (`WDFSPINLOCK`, `WDFTIMER`, `WDFDPC`), which are disposed during parent cleanup — hence embedded `KSPIN_LOCK`/`KEVENT` in [context.h](file:///D:/usbip-win2/drivers/ude/context.h#L62-L64) and [context.h](file:///D:/usbip-win2/drivers/ude/context.h#L230-L238).
- **Missing Drains Before Teardown**:
  - Freeing buffers/sockets/contexts while timers, DPCs, work items, WSK IRPs, or receive threads can still run.
- **Unbalanced References / Locks / Allocations**:
  - Missing `WdfObjectDereference`, `ObDereferenceObject` (especially `DEVICE_RELATIONS::Objects[i]` and `hub.vhci`), `ExReleaseRundownProtection`, `IoReleaseRemoveLock` (on error paths after `lck.clear()`), or pool/MDL/IRP leaks on error/cancel branches.

---

### 5. IRP & WDF Request Protocol Violations
- **WDM IRP Completion Bugs**:
  - Missing `if (Irp->PendingReturned) IoMarkIrpPending(Irp);` in a completion routine returning `STATUS_CONTINUE_COMPLETION`.
  - Returning `STATUS_PENDING` without `IoMarkIrpPending`, or marking pending and returning a synchronous status.
  - Touching `Irp` *after* `IoCallDriver` (it may already be freed on another CPU) unless a completion routine returns `STATUS_MORE_PROCESSING_REQUIRED`.
  - Using `IoSkipCurrentIrpStackLocation` together with `IoSetCompletionRoutine` (must use `IoCopyCurrentIrpStackLocationToNext`).
  - Modifying `Irp->IoStatus.Status` on pass-through `IRP_MJ_PNP` IRPs we don't handle.
- **WDF Request Bugs**:
  - Double-completing or forgetting to complete a `WDFREQUEST` on error/cancel/requeue paths.
  - Completing with `Information` exceeding the caller's output buffer length.

---

### 6. MDLs, Buffers, Untrusted Input & Zero-Copy I/O
- **Partial MDL Unlock Bug**:
  - Never call `MmUnlockPages` on a partial MDL created by `IoBuildPartialMdl` (triggers `0xC4` / `PFN_SHARE_COUNT` BSOD).
  - Source MDL must stay alive and locked until all partial MDLs / WSK buffers referencing it complete.
  - Check `Offset + Length` does not exceed the source MDL's `ByteCount` or `WSK_BUF` MDL chain total length.
- **Mapping & URB Buffer Combinations**:
  - Always check `MmGetSystemAddressForMdlSafe` for `nullptr` (can fail under low PTE/memory pressure).
  - URBs may supply `TransferBufferMDL` only, `TransferBuffer` only, both, or neither (`TransferBufferLength == 0`).
- **Untrusted Network PDUs (Remote USB/IP Server)**:
  - Validate `actual_length` (`>= 0` and `<= TransferBufferLength`, see [wsk_receive.h](file:///D:/usbip-win2/drivers/ude/wsk_receive.h#L33-L45)), `number_of_packets` (overflow when multiplying by descriptor size), per-packet ISO `offset` / `length` / `actual_length`, OUT vs. IN payload expectations, and malformed USB descriptors (`bLength == 0` -> infinite loop, `bLength` smaller than header, `offset + bLength > total_len`).
- **Untrusted Userspace IOCTL Input**:
  - Validate input/output buffer sizes, integer overflows in `count * sizeof(T)`, string bounds/null-termination (`<ntstrsafe.h>`, never CRT `str*`/`wcs*`), double-fetch (TOCTOU) if touching user memory, and zero output structs (`= {}`) so kernel stack padding isn't leaked to userspace.

---

### 7. `NTSTATUS` & Error-Handling Traps
- **`NT_SUCCESS(STATUS_TIMEOUT)` is `TRUE` (`0x00000102`)**:
  - Never use `NT_SUCCESS` on `WdfWaitLockAcquire`, `KeWaitForSingleObject`, or `WskCaptureProviderNPI` — check `status == STATUS_SUCCESS`.
- **`NT_ERROR(status)` ignores Warnings (`0x8xxxxxxx`)**:
  - Routines like `RtlString*` and `WdfRegistryQuery*` return `STATUS_BUFFER_OVERFLOW` (`0x80000005`, warning) on truncation. Always check `!NT_SUCCESS(status)`.
- **Buffer-Sizing Warnings**:
  - `WskControlClient` / `WskControlSocket` / `ZwQuery*` return `STATUS_BUFFER_OVERFLOW` / `STATUS_BUFFER_TOO_SMALL` while writing the required size; checking only `NT_SUCCESS` discards that size.
- **`NT_SUCCESS(STATUS_PENDING)` is `TRUE`**:
  - Proceeding as if an async call completed synchronously (reading outputs or freeing stack-allocated events/IRPs) corrupts memory.
- **Status Mapping**:
  - Confusing `NTSTATUS`, `USBD_STATUS`, and Linux USB/IP negative errno (`-EPIPE`, `-ENOENT`, `-ECONNRESET`, `-EXDEV`, etc.).

---

### 8. Security & Device Isolation
- **Fail-Open Initialization**:
  - Zero-initialized memory accidentally meaning `isolation::none` before `IRP_MN_START_DEVICE` completes (see `isolation_invalid` in [ude_filter/device.h](file:///D:/usbip-win2/drivers/ude_filter/device.h#L18)).
- **Wrong Thread / Token Context**:
  - Inspecting `PsGetCurrentProcess()` or thread tokens in an arbitrary thread (work item / completion / queued callback) instead of the original requestor context; mishandling impersonation vs. primary token or `KernelMode` callers (see [isolation.h](file:///D:/usbip-win2/drivers/ude/isolation.h#L24-L30)).
- **Isolation Escape Paths**:
  - Child PDOs (`usbccgp` MI_xx, `HidUsb`, storage volumes) missing DACL/session enforcement, missing `FILE_DEVICE_SECURE_OPEN` on relative opens, or event subscribers receiving events for another user/session's device.

---

### 9. Power, Shutdown, Stack & ARM64 Portability
- **Power & System Shutdown**:
  - Blocking indefinitely in power/shutdown callbacks (`0x9F DRIVER_POWER_STATE_FAILURE`), or failing to handle dropped TCP connections after S3/S4 sleep/resume (`vhci_ctx::shutdown.rundown`).
- **Kernel Stack Exhaustion (~12–24 KB)**:
  - Large stack buffers/structs, deep recursion over device trees, or synchronous completion loops (e.g., `WskReceive`/`WskSend` completing inline and re-issuing recursively from its own completion callback).
- **ARM64 Weak Memory Ordering & Alignment**:
  - Shared flags/pointers read/written without locks or `Interlocked*` / acquire-release barriers can pass on x64 (TSO) and fail sporadically on ARM64.
  - Unaligned casts into packed USB descriptors or wire structs.
  - WoW64 (32-bit userspace -> 64-bit driver) struct layout mismatches if pointer-sized fields appear in IOCTL structs.

---

### 10. Highest-Value Checks When Auditing or Testing
- Enable **Driver Verifier** with *Special Pool*, *Force IRQL Checking*, *Deadlock Detection*, *I/O Verification*, and *Pool Tracking* — it turns hidden IRQL, UAF, lock-order, and IRP-pending bugs into immediate, diagnosable bugchecks.
- Run **PREfast (`/analyze`)** and **CodeQL** with strict SAL annotations (`_IRQL_requires_`, `_IRQL_requires_max_`, `_In_reads_bytes_`).
- Stress the hardest race windows: rapid attach/detach loops, network drop mid-transfer, cancel storms, concurrent multi-session logoff during attach, and sleep/resume while devices are active.
