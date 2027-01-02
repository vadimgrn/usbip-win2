# Device Isolation Architecture & Implementation (Session- and User-Based)

Implements multi-layered device isolation for Windows Remote Desktop Services (RDS), multi-user environments, and shared workstations. Devices attached with isolation are invisible, inaccessible, and unusable by foreign user sessions or foreign user accounts.

**Isolation Modes Supported:**
1. **Session-Based (`-i session`, `isolation::session`)**: Binds the device to the attaching Terminal Server `SessionId`. Scopes device visibility, PnP devnode enumeration, and driver handle access to the interactive logon session.
2. **User-Based (`-i user`, `isolation::user`)**: Binds the device to the caller's immutable Windows Security Identifier (SID from `TokenUser`). Persists ownership across session reconnects, Fast User Switching, and Terminal Services session reassignments. Denies access to foreign users and foreign administrators.

**USB Mass Storage Policy:** Because volume-level isolation has been removed to keep the kernel and userspace attack surface small and fail-closed, USB storage devices (`USB\Class_08`, `USBSTOR`/`UASPStor`/`sfloppy`, and storage setup classes such as `DiskDrive`, `CDROM`, `FloppyDisk`, `TapeDrive`, `SCSIAdapter`, `MTD`, and `Volume`) are denied at `IRP_MN_START_DEVICE` (`STATUS_ACCESS_DENIED`) in both `isolation::session` and `isolation::user` modes. For composite devices, only storage interfaces (`MI_xx`) are denied; non-storage interfaces continue working normally. Use `-i none` (or RDP drive redirection) for USB Mass Storage.

**Status:** Compiles clean and test-signs across **x64** (and ARM64 on demand) (`usbip2_ude.sys` + `usbip2_filter.sys` + `libusbip.dll` + `usbip.exe` + `wusbip.exe` + Inno Setup installers). Compile-time compatibility verified via `libusbip_check` under C++17.

---

## 1. Architectural Model & Defense-in-Depth

The solution employs a three-layer defense-in-depth architecture covering the control plane, PnP devnode hierarchy, and device IRP dispatch:

```
+-----------------------------------------------------------------------------------+
| 1. Control Plane (usbip2_ude.sys)                                                 |
|    - plugin_hardware records caller SessionId and User SID (TokenUser)            |
|    - Per-user non-admin port quota (MaxPortsPerUser) prevents port exhaustion     |
|    - INTERNAL_GET_PORT_ISOLATION provides port isolation state to filters         |
|    - GET_IMPORTED_DEVICES, PLUGOUT_HARDWARE, and event stream filter by owner     |
|    - IoRegisterContainerNotification auto-detaches session devices on logoff      |
|    - Administrators retain management & recovery override for detach/list         |
+-----------------------------------------------------------------------------------+
                                         |
                                         v
+-----------------------------------------------------------------------------------+
| 2. PnP Devnode Plane (usbip2_filter.sys)                                          |
|    - Upper filter on USB\ROOT_HUB30 queries port isolation via internal IOCTL     |
|    - Passes fltr.pdo in INTERNAL_GET_PORT_ISOLATION so usbip2_ude.sys marks       |
|      filter_verified on isolated ports                                            |
|    - Attaches child FiDOs to usbccgp.sys (MI_xx) and HidUsb (HID\VID_...) PDOs    |
|    - Denies USB storage PDOs (USB\Class_08, USBSTOR/UASPStor/sfloppy, storage     |
|      setup classes) in both isolation::session and isolation::user (fail-closed)  |
|    - Denies HidUsb system input PDOs (keyboard/mouse/digitizer) in isolation::user |
|    - Synchronously stamps DEVPKEY_Device_SessionId on USB, MI_xx, and HID PDOs    |
|    - Applies stack-wide kernel DACL (set_device_dacl via IopSetDeviceSecurity-    |
|      Descriptors) across PDO -> FiDO -> FDO (including COM/audio/video FDOs)     |
|    - Hides devnodes from Device Manager and PnP enumerations in foreign sessions  |
+-----------------------------------------------------------------------------------+
                                         |
                                         v
+-----------------------------------------------------------------------------------+
| 3. Device IRP Security Plane (usbip2_filter.sys)                                  |
|    - Upper filter FiDO enforces FILE_DEVICE_SECURE_OPEN across entire namespace   |
|    - IRP_MJ_CREATE (create) checks SessionId and User SID against owner           |
|    - Rejects foreign users/sessions (standard & admin) with STATUS_ACCESS_DENIED  |
|    - Permits Session 0 / SYSTEM, LOCAL SERVICE (WUDFHost/audio/smartcard),        |
|      NETWORK SERVICE, and KernelMode callers                                      |
+-----------------------------------------------------------------------------------+
```

---

## 2. Comparison: Session Isolation vs. User Isolation

| Feature / Dimension | Session Isolation (`-i session`) | User-Based Isolation (`-i user`) |
|---|---|---|
| **Identity Anchor** | `SessionId` (Terminal Server) + attaching User SID (`caller_user_sid`) | Immutable User SID (`TokenUser` via `SeQueryInformationToken`) |
| **Session Disconnect / Reconnect** | If RDS reassigns a new session ID, device ownership is bound to the old ID | Retains ownership regardless of session ID reassignment |
| **Session Logoff / Termination** | `IoRegisterContainerNotification` (`IO_SESSION_STATE_LOGOFF_EVENT \| IO_SESSION_STATE_TERMINATION_EVENT`) stops attach attempts and detaches `isolation::session` devices for that `SessionId` | Remains attached and bound to User SID across logoff/reconnect |
| **Fast User Switching** | Different session ID per logged-in user | Bound to user SID; invisible/inaccessible across accounts |
| **Console `runas` / Service Impersonation** | Enforces `caller_user_sid` alongside `SessionId` (blocks cross-user `runas` in same session) | Distinguishes callers by effective user token / impersonation token |
| **PnP Devnode Stamping** | Stamps `DEVPKEY_Device_SessionId` on USB PDO, `usbccgp` `MI_xx`, and `HidUsb` `HID\...` child/grandchild PDOs | Does not stamp `DEVPKEY_Device_SessionId` (preserves access across session ID changes) |
| **Stack-Wide Kernel DACLs** | Applies `set_device_dacl` (`SYSTEM`, `LOCAL SERVICE`, `caller_user_sid`; no `Everyone`/`Administrators`) across `PDO -> FiDO -> FDO` | Applies `set_device_dacl` (`SYSTEM`, `LOCAL SERVICE`, `owner.sid`; no `Everyone`/`Administrators`) across `PDO -> FiDO -> FDO` |
| **Upper Filter Gate (`IRP_MJ_CREATE`)** | Matches `SessionId` and `caller_user_sid` | Matches `libdrv::is_caller_sid(irp, dev.owner.sid)` or `libdrv::is_service_sid(sid)` |
| **Kernel & Service Whitelist** | `KernelMode`, Session 0 (`SYSTEM`, `LOCAL SERVICE`, `NETWORK SERVICE`) | `KernelMode`, `is_service_sid` (`SYSTEM`, `LOCAL SERVICE`, `NETWORK SERVICE`) |
| **Foreign Administrator Access** | Management: allowed; Data plane: denied | Management: allowed; Data plane: denied |

---

## 3. Administrative Role Separation: Management vs. Data Plane

To satisfy the strict security requirement where administrators in foreign sessions or foreign accounts must not read or write user data:
- **Control Plane (Management)**: Local administrators can list ports and detach stuck or orphaned devices across sessions/users to prevent denial-of-service and roothub port exhaustion after unexpected user logoffs or machine disconnects.
- **Data Plane (Read/Write)**: Foreign administrators are strictly denied access to the device handles (`IRP_MJ_CREATE` rejects non-owning callers with `STATUS_ACCESS_DENIED`, and the device stack DACL omits `Administrators`, enforcing default-deny under the Windows Security Reference Monitor).

### 3.1 Privilege & Elevation Boundaries (Standard User vs. Administrator)

**Standard, non-elevated users** receive full control-plane, PnP, and IRP-level device isolation without administrative elevation or a separate privileged Windows service:

1. **Owner Identity Capture at Attach (`plugin_hardware`)**:
   - Captures the caller's User SID (`TokenUser`) into `device_attributes` (and preserves it across retries via `plugin_hardware_ex`).
2. **Filter Verification (`INTERNAL_GET_PORT_ISOLATION`)**:
   - When `usbip2_filter.sys` queries port isolation on child start, it passes `fltr.pdo`. `usbip2_ude.sys` sets `filter_verified` directly on `device_ctx` and returns `caller.user_sid` for session-mode filter checks. When the root hub filter registers (`port == 0, pdo != nullptr`), `usbip2_ude.sys` also launches any deferred boot-time isolated persistent attaches.
3. **Fail-Closed Storage Denial (`usbip2_filter.sys`)**:
   - Storage isolation (unlinking `\GLOBAL??\X:` and hardening volume/disk/CD-ROM stacks) is not performed. Instead, `usbip2_filter.sys` denies `IRP_MN_START_DEVICE` with `STATUS_ACCESS_DENIED` on USB storage PDOs in both `isolation::session` and `isolation::user`, preventing `USBSTOR.SYS` / `UASPStor.sys` / `sfloppy.sys` from starting so no disk, volume, or global drive letter is ever created.

**Conclusion**: Standard, non-elevated users achieve kernel-enforced USB device isolation without administrative elevation, while USB Mass Storage stays fail-closed in isolated modes (use `-i none` or RDP drive redirection for storage).

---

## 4. Key Implementation Details

### 4.1 Zero-Allocation Kernel SID Representation (`sid_blob`)
To eliminate pool allocations, fragmentation, and potential leaks in kernel I/O paths, `sid_blob` embeds a fixed buffer matching `SECURITY_MAX_SID_SIZE` (68 bytes):
```cpp
enum { max_sid_size = 68 }; // SECURITY_MAX_SID_SIZE

struct sid_blob
{
        ULONG length;
        UCHAR data[max_sid_size];
};
```

### 4.2 Shared Kernel Security Library (`drivers/libdrv/security.h`)
Encapsulates token extraction, SID comparison, and kernel object security helpers using pure NT kernel APIs (`PsReferenceImpersonationToken`, `PsReferencePrimaryToken`, `SeQueryInformationToken`, `ZwSetSecurityObject`):
- `get_requestor_sid(irp, sid)`: Inspects thread impersonation token first, falling back to process primary token (`TokenUser`).
- `is_caller_sid(irp, expected_sid)`: Validates caller SID against expected SID, always passing `KernelMode`.
- `is_system_request(irp)`: Validates caller against `SECURITY_LOCAL_SYSTEM_RID` (or `KernelMode`).
- `is_service_sid(sid)`: Validates caller against built-in `NT AUTHORITY` service SIDs (`SYSTEM`, `LOCAL SERVICE`, `NETWORK SERVICE`) so UMDF (`WUDFHost.exe`), `Audiosrv`, `FrameServer`, and `SCardSvr` can open device stacks in `isolation::user` mode.
- `is_admin_request(irp)`: Validates caller via `SeTokenIsAdmin` (or `KernelMode`).
- `set_device_dacl(devobj, user_sid)`: Opens a direct kernel handle to `devobj` via `ObOpenObjectByPointer(..., nullptr, KernelMode, &h)` and builds a 4-ACE protected DACL via `init_device_acl` (`SYSTEM`, `LOCAL SERVICE`, `NETWORK SERVICE`, and `user_sid`). Because the handle has `FileObject == NULL`, `ZwSetSecurityObject` triggers `ntoskrnl!IopSetDeviceSecurityDescriptors`, walking `AttachedDevice` from `PDO -> FiDO -> FDO` to lock down the entire device stack (including class FDOs such as `usbser.sys`, `hidclass.sys`, `usbaudio.sys`, `usbvideo.sys`, and `WinUSB.sys`) while permitting `SYSTEM` and `LOCAL SERVICE` (`WUDFHost`, audio/smartcard services).
- `operator==(a, b)`: Performs non-paged length check, SID validation, and `RtlEqualMemory`.

### 4.3 Upper Filter Dispatch Gate & Composite / HID Filtering (`drivers/ude_filter/`)
- **Composite & HID Child/Grandchild PDO Attachment (`pnp.cpp`)**: For isolated parents (`!is_unisolated_parent`), intercepts `IRP_MN_QUERY_DEVICE_RELATIONS` (`BusRelations`) across filter tiers (`is_hub()`, `is_device()`, and `is_function()`), attaching child `is_function()` FiDOs to both `\Driver\usbccgp` (`USB\VID_...&MI_xx`) and `\Driver\HidUsb` (`HID\VID_...`, i.e., `hidclass.sys` child/grandchild PDOs) via `is_filterable_child_driver()`. For `isolation::none` parents, child `is_function()` FiDO attachment and `BusRelations` interception are skipped cleanly (any `DEVPKEY_Device_SessionId` on `isolation::session` FiDOs is cleared in `IRP_MN_REMOVE_DEVICE`) and `FILE_DEVICE_SECURE_OPEN` is restored when `!orig_secure_open`. `USBD_CreateHandle`, `IRP_MN_QUERY_INTERFACE`, and URB post-processing remain restricted to top-level `is_device()` FiDOs so URBs are never intercepted twice.
- **Fail-Closed USB Storage Denial (`pnp.cpp`)**: In both `isolation::session` and `isolation::user` modes (`do_apply_isolation` / `deny_storage_pdo`), denies `IRP_MN_START_DEVICE` (`STATUS_ACCESS_DENIED`) for PDOs matching `USB\Class_08` (or `USB\Class_08&*`) in `DEVPKEY_Device_CompatibleIds` / `DEVPKEY_Device_HardwareIds`, services `USBSTOR` / `UASPStor` / `sfloppy` in `DEVPKEY_Device_Service`, or storage setup classes (`DiskDrive`, `CDROM`, `FloppyDisk`, `TapeDrive`, `SCSIAdapter`, `MTD`, `Volume`) in `DEVPKEY_Device_ClassGuid`, and fails closed if any property query fails. On composite devices, only the storage `MI_xx` interface is denied while non-storage interfaces continue working normally. `isolation::none` is never restricted.
- **`isolation::user` HID System Input Denial (`pnp.cpp`)**: In `isolation::user` mode (`apply_user_isolation`), denies start (`STATUS_ACCESS_DENIED`) on `\Driver\HidUsb` system input PDOs (`HID_DEVICE_SYSTEM_KEYBOARD`, `HID_DEVICE_SYSTEM_MOUSE`, `HID_DEVICE_UP:0001_U:0002/0006/0007`, `HID_DEVICE_UP:000D_*`) or failed property queries so `win32kbase.sys` cannot route input to a foreign console user, while allowing non-system HID collections (e.g., FIDO2/U2F).
- **`DEVPKEY_Device_SessionId` Stamping (`pnp.cpp`)**: Stamps `DEVPKEY_Device_SessionId` in `IRP_MN_START_DEVICE` on top-level USB PDOs, `usbccgp` child `MI_xx` PDOs, and `HidUsb` child/grandchild `HID\...` PDOs for `isolation::session`.
- **Stack-Wide Kernel DACL Propagation (`pnp.cpp`)**: In `apply_isolation` (`IRP_MN_START_DEVICE`), calls `libdrv::set_device_dacl(fltr.pdo, dev.iso.owner.sid)` whenever `owner.has_sid()` is valid (`isolation::user` and `isolation::session`), hardening every `DEVICE_OBJECT` from the PDO up through the top FDO (`PDO -> FiDO -> FDO`) before user-mode applications open class interfaces or FDO symbolic links (such as `\GLOBAL??\COMx -> \Device\USBSER000`).
- **`IRP_MJ_CREATE` & `USB\ROOT_HUB30` IOCTL Dispatch Gates (`driver.cpp`)**:
  - `create()` fast-passes `isolation::none` (`is_access_allowed`) and otherwise validates `IRP_MJ_CREATE` before requests reach underlying stacks:
    - **Session Mode**: Requires `req_session == dev.session_id && owner.has_sid() && is_user_access_allowed(owner, irp)` (or Session 0 with `is_service_sid(sid)`, or `KernelMode`).
    - **User Mode**: Requires `is_service_sid(sid) || (owner.has_sid() && owner.sid == sid)` (or `KernelMode`).
    - Rejects unauthorized callers (including foreign Administrators) with `STATUS_ACCESS_DENIED`.
  - `device_control()` enforces `is_hub_ioctl_allowed` at `PASSIVE_LEVEL` for `USB\ROOT_HUB30` node-connection IOCTLs, `IOCTL_USB_HUB_CYCLE_PORT`, and `IOCTL_USB_RESET_HUB`, falling back to `query_port_isolation(..., nullptr)` if the port has not registered yet and denying foreign users and foreign administrators on isolated ports.

### 4.4 Automatic Session Logoff & Termination Cleanup (`drivers/ude/`)
To prevent Session ID recycling from exposing orphaned `isolation::session` devices to a subsequent user assigned the same `SessionId`:
- `usbip2_ude.sys` registers `IoRegisterContainerNotification` (`IoSessionStateNotification`) for `IO_SESSION_STATE_LOGOFF_EVENT | IO_SESSION_STATE_TERMINATION_EVENT` in `create_vhci` (`register_session_notification`) and unregisters it in `vhci_cleanup` (`unregister_session_notification`).
- When a session logs off or terminates, `session_notification_cb` queries `IoGetContainerInformation(IoSessionStateInformation, ...)` for `SessionId`, aborts in-flight session attaches (DNS, TCP connect, and `OP_REP_IMPORT`) via `vhci::abort_pending_attaches`, cancels pending attach retries via `stop_attach_attempts(vhci, ...)`, and queues an owner-scoped `async_detach_and_delete_all(vhci_dev, &owner)` using kernel-internal `plugout_hardware_ex` on `ctx.target_self`.
- `complete()` coerces aborted or canceled attaches to `STATUS_CANCELLED` before calling `update_attach_attempts()` on the passive parallel default IOCTL queue (with plug-in and plug-out serialized by `vhci_ctx::ude_lock`), and `detach_all()` calls `stop_attach_attempts(*get_vhci_ctx(vhci), ...)` only when `owner && session_logoff` (`cancel_scope::session_logoff`) without letting non-admin `usbip detach -a` cancel unrelated `isolation::none` retries.
- `plugout_hardware` recognizes `KernelMode` requests with `plugout_hardware_ex` and scopes `detach_all` to the specified `device_owner`, detaching all `isolation::session` devices belonging to that `SessionId` on logoff (`!owner.has_sid()`) while enforcing `caller_user_sid` matching for user-mode callers and leaving `isolation::user` and `isolation::none` devices untouched.
- **Boot-Time Persistent Attach Ordering (`vhci.cpp`, `persistent.cpp`, `vhci_ioctl.cpp`)**: Non-isolated persistent devices launch in `vhci_self_managed_io_init`, while `isolation::user` persistent devices defer until `USB\ROOT_HUB30` registers the hub filter (`get_port_isolation(port == 0, pdo != nullptr)`, guarded by `isolated_persistent_started`) with `caller_user_sid` populated from `config.iso.owner.sid` so attempt #0 never fails with `STATUS_DEVICE_NOT_READY`.

### 4.5 Per-User Port Quotas (`drivers/ude/`)
To prevent non-admin port exhaustion on the shared VHCI (while retaining standard kernel-mode `SYSTEM` WSK outbound connections across all isolation modes):
- **Per-User Port Quotas (`context.h`, `vhci.cpp`, `isolation.cpp`, `vhci_ioctl.cpp`)**: `vhci_ctx::max_user_ports` defaults to `8` (`DEF_MAX = 8`, configurable via `MaxPortsPerUser` under `DriverRegKeyParameters`, clamped to `1..devices_cnt`). `init_requestor_isolation` records `caller_user_sid` across all user-mode attaches (including `-i none`), and `vhci::register_pending_attach` / `claim_roothub_port` enforce `max_user_ports` across both plugged devices and in-flight attaches, rejecting non-admin requests with `STATUS_QUOTA_EXCEEDED` once `count >= max_user_ports`.

---

## 5. Changes Across the Stack

| Component | File | Description |
|---|---|---|
| Core Types | `include/usbip/vhci.h`, `userspace/libusbip/vhci.h` | Added `sid_blob`, `device_owner`, `isolation::user`, `device_config::user`, `get_port_isolation::pdo` |
| Security Library | `drivers/libdrv/security.h`, `security.cpp` | Implemented `get_requestor_sid`, `is_caller_sid`, `is_system_request`, `is_service_sid`, `is_admin_request`, `set_device_dacl` (stack-wide `PDO->FDO` DACL propagation), `is_valid`, `operator==` |
| UDE Isolation & Context | `drivers/ude/isolation.h`, `isolation.cpp`, `context.h`, `context.cpp` | Stored `device_owner`, `caller.user_sid` (including `-i none` for quota accounting), `max_per_user`, and embedded `device_ctx::filter_verified`; enforced `caller.user_sid` in `isolation::session`; moved `set_filter_verified` / `is_filter_unverified` into `isolation.{h,cpp}` |
| UDE Device & IOCTL | `drivers/ude/ioctl.h`, `device.h`, `device.cpp`, `persistent.cpp`, `vhci_ioctl.cpp`, `device_ioctl.cpp`, `vhci.h`, `vhci.cpp` | Enforced `MaxPortsPerUser` across plugged devices and in-flight attaches (`vhci::register_pending_attach` / `claim_roothub_port`); retired sequential IOCTL queue in favor of passive parallel default queue with unified WSK/handshake cancellation; deferred `isolated_only` persistent attaches until hub filter attach; preserved caller SID across reattach (`plugin_hardware_ex`); restricted `PLUGIN_HARDWARE_ONCE` and `PLUGOUT_HARDWARE_AND_REATTACH` to `KernelMode` callers; moved reconnect control to `imported_device_params::reconnect`; closed logoff retry race without cancelling `isolation::none` retries; verified EP0 `filter_verified` on isolated ports; whitelisted read-only controller discovery IOCTLs; returned `caller.user_sid` for session mode in `get_port_isolation` |
| Upper Filter Core | `drivers/ude_filter/device.h`, `device.cpp` | Replaced `is_hub` bool with 3-tier hierarchy (`is_hub()`, `is_device()`, `is_function()`), `is_filterable_child_driver()` (`\Driver\usbccgp` + `\Driver\HidUsb`), shared `previous` tracking |
| Upper Filter PnP & URB | `drivers/ude_filter/pnp.cpp`, `int_dev_ctrl.cpp` | Attached child/grandchild FiDOs to `usbccgp` `MI_xx` and `HidUsb` `HID\...` PDOs for isolated parents (skipping child `is_function()` attachment for `isolation::none`); restored `orig_secure_open` for `isolation::none`; denied USB storage PDOs (`USB\Class_08`, `USBSTOR`/`UASPStor`/`sfloppy`, storage setup classes) in both `isolation::session` and `isolation::user`; denied `HidUsb` system input PDOs in `isolation::user`; cleared `DEVPKEY_Device_SessionId` on `session` device removal; stamped `DEVPKEY_Device_SessionId`; applied stack-wide `set_device_dacl`; skipped URB/query-interface interception on child function FiDOs |
| Upper Filter Gate | `drivers/ude_filter/driver.cpp` | Fast-passed `isolation::none` in `is_access_allowed`; gated `IRP_MJ_CREATE` (`is_service_sid` + owner SID) and `USB\ROOT_HUB30` node-connection / `CYCLE_PORT` / `RESET_HUB` IOCTLs (denying foreign admins, with `query_port_isolation` fallback) |
| CLI Attach & Detach | `userspace/usbip/usbip.cpp`, `attach.cpp`, `detach.cpp`, `port.cpp` | Added `-i, --isolate <none\|session\|user>` & `-u, --user`; prevented stashing `session` devices |
| GUI Integration | `userspace/wusbip/wusbip.h`, `wusbip.cpp` | Preserved last-known isolation mode/user across manual reattach/save |
| SDK Verification | `userspace/libusbip_check/main.cpp` | Verified C++17 compatibility with `isolation::user` |

---

## 6. Threat Matrix & Residuals Closed

| Security Concern | Previous Behavior | Hardened Multi-Layer Behavior |
|---|---|---|
| **PnP Devnode Visibility** | Device appeared in Device Manager for all sessions | `DEVPKEY_Device_SessionId` stamped on child USB PDO, `usbccgp` `MI_xx`, and `HidUsb` `HID\...` PDOs; hidden from Device Manager in foreign sessions |
| **Direct Device & Class FDO Opening** | Any process could open `\\.\USB#VID_...`, `HID\...`, or named class FDO symlinks (`COMx`, audio/video) | Stack-wide `set_device_dacl` (`PDO -> FiDO -> FDO`, omitting `Everyone` & `Administrators`) plus FiDO `IRP_MJ_CREATE` reject foreign users, cross-user `runas`, and foreign admins with `STATUS_ACCESS_DENIED` |
| **Port Quota** | Unlimited non-admin port claims | `MaxPortsPerUser` (default `8`) prevents single non-admin user port starvation; outbound WSK connects remain in `SYSTEM` context for compatibility |
| **USB Mass Storage in Isolated Modes** | Shared global `\GLOBAL??\X:` drive letter and volume exposure across sessions | Denied fail-closed (`STATUS_ACCESS_DENIED` at `IRP_MN_START_DEVICE`) in both `isolation::session` and `isolation::user`; composite non-storage interfaces continue working; `-i none` remains unrestricted |
| **Control Plane Privacy** | `GET_IMPORTED_DEVICES` listed all devices machine-wide | Filtered in kernel by session and User SID; standard users only see devices they own |
| **Cross-Session/User Detach** | Any caller could detach any device or call mass detach | Gated in kernel; standard users can only detach devices matching their session and User SID |
| **Attach Retries / Cancel** | Any session could cancel pending attach attempts | Gated in kernel; cancellation scoped to caller session and User SID; logoff retry race serialized |
| **Registry Persistence** | Standard users could overwrite machine-wide auto-reattach | Gated in kernel; restricted to administrators |
| **Internal-Only IOCTLs** | `PLUGIN_HARDWARE_ONCE` (`0x806`) and `PLUGOUT_HARDWARE_AND_REATTACH` (`0x807`) were reachable from user mode | Restricted to `KernelMode` callers (`STATUS_ACCESS_DENIED` from user mode, `target_self` only); userspace reconnect control moved to `imported_device_params::reconnect` on `PLUGIN_HARDWARE` (`0x800`, wire zero-init default `false`, persistent devices require `true`) |
| **Session ID Recycling on Logoff** | Session-isolated devices stayed attached after logoff and could be inherited if Windows reused the `SessionId` | `IoRegisterContainerNotification` automatically stops attach attempts and detaches `isolation::session` devices on logoff/termination |

---

## 7. Architectural Boundaries & Residual Caveats

1. **Remaining Unfiltered Non-USB Child PDOs, `isolation::user` HID Input Denial, & Device Manager Visibility**
   - `usbip2_filter.sys` filters `USB\ROOT_HUB30` child USB PDOs, `usbccgp.sys` (`USB\VID_...&MI_xx`) composite function PDOs, and `\Driver\HidUsb` (`hidclass.sys` `HID\VID_...`) HID collection PDOs, and applies stack-wide `set_device_dacl` across `PDO -> FiDO -> FDO` (protecting direct USB PDOs, `MI_xx` PDOs, `HID\...` stacks, and FDO device objects such as `usbser.sys`'s `\Device\USBSER000` backing `\GLOBAL??\COMx`, `usbaudio.sys`, `usbvideo.sys`, and `WinUSB.sys` in both `-i session` and `-i user` modes).
   - Remaining class buses that enumerate secondary grandchild PDOs outside `\Driver\usbccgp` and `\Driver\HidUsb` (for example BT/BTH or vendor sub-bus PDOs) rely on `DEVPKEY_Device_SessionId` in `-i session` mode; global symbolic links like `\GLOBAL??\COMx` remain visible by name across sessions even though opening `\Device\USBSER000` is blocked by the stack DACL for foreign users and foreign admins.
   - In `isolation::user` mode, `DEVPKEY_Device_SessionId` is intentionally omitted so ownership survives RDS session ID reassignments. Because `win32kbase.sys` opens keyboard/mouse/digitizer HID collections in `KernelMode` without per-session scoping, `usbip2_filter.sys` denies start (`STATUS_ACCESS_DENIED`) on `\Driver\HidUsb` system input PDOs in `isolation::user` mode (use `-i session` for USB keyboards, mice, and digitizers; non-system HID collections like FIDO2/U2F remain allowed). Session 0 brokered classes (Audio/Video/SmartCard) remain documented `isolation::user` caveats, and other devnodes remain visible in Device Manager while direct data opens fail at the kernel DACL and FiDO `IRP_MJ_CREATE` boundaries.

2. **USB Mass Storage Devices in Isolated Modes**
   - Storage isolation (volume/disk/CD-ROM DACL hardening and per-session `\GLOBAL??\X:` redirection) was removed to eliminate complex kernel/userspace storage-matching code and race windows.
   - In both `isolation::session` and `isolation::user`, `usbip2_filter.sys` fails `IRP_MN_START_DEVICE` with `STATUS_ACCESS_DENIED` for PDOs matching `USB\Class_08`, `USBSTOR`/`UASPStor`/`sfloppy`, or storage setup classes (failing closed if property queries fail). Vendor-specific (`0xFF`) storage bridges that do not expose class `08`, those services, or those setup classes are not matched by this check.
   - To attach USB Mass Storage, use `-i none` (shared mode) or use RDP drive redirection instead.

3. **Disconnected (Abandoned) RDS Sessions vs. Logoff**
   - `register_session_notification` listens for `IO_SESSION_STATE_LOGOFF_EVENT | IO_SESSION_STATE_TERMINATION_EVENT` and intentionally ignores `IO_SESSION_STATE_DISCONNECT_EVENT` so devices survive temporary RDP disconnects and Fast User Switching. Disconnected sessions that are never logged off retain their attached devices until an RDS session timeout or administrator detach occurs.

### 7.4 Per-User / Per-Session Virtual HCI Instances (Architectural Option #3)
An alternative control-plane architecture is spawning one virtual `usbip2_ude.sys` host controller (`ROOT\USBIP_WIN2\UDE`) per user or per session—either dynamically via a root bus enumerator / software-device (`SwDeviceCreate`) broker service or via multiple `devnode.exe` controller instances:
- **What Per-User / Per-Session VHCIs Solve:**
  - **Native Handle-Level SDDL Isolation**: Each virtual HCI `WDFDEVICE` can be created with an instance-specific SDDL (`D:P(A;;GA;;;SY)(A;;GA;;;<UserSID>)`), blocking cross-user `CreateFile` opens of foreign VHCI instances at the Object Manager layer without relying solely on per-IOCTL checks.
  - **Isolated Port Pools & Event Queues**: Each user gets an independent `UDECXUSBDEVICE[]` roothub array (`devices_cnt`), event subscriber list, and retry queue, structurally eliminating port-pool contention and cross-user event fan-out.
  - **No Shared VHCI IOCTL Filtering**: Control-plane filtering (`GET_IMPORTED_DEVICES`, `PLUGOUT_HARDWARE`, `STOP_ATTACH_ATTEMPTS`) becomes inherent per controller instance.
- **What Per-User VHCIs Do *Not* Solve (Why Child PDO Isolation Remains Mandatory):**
  - **No PnP Child Inheritance from Host Controller FDOs**: In Windows PnP, child PDOs enumerated beneath a virtual USB host controller (`USB\ROOT_HUB30` → `USB\VID_...` → `usbccgp` `MI_xx` / `HidUsb` `HID\...` / `usbser.sys`) are created in the global PnP device tree (`\Device\USBPDO-N`) with class default SDDLs (`Everyone: RW`) and without `DEVPKEY_Device_SessionId` or container SDDL inheritance from the parent VHCI FDO.
  - Consequently, even with one dedicated VHCI per user, Windows still requires `usbip2_filter.sys` (child PDO `DEVPKEY_Device_SessionId` stamping, `IRP_MJ_CREATE` filtering, stack-wide `set_device_dacl`, and storage denial in isolated modes) to prevent foreign sessions or foreign admins from opening attached child devices.
  - Because `usbip2_ude.inf` already allows multiple root-enumerated instances (`DICD_GENERATE_ID`), a per-user/session VHCI model can be layered cleanly on top of the current architecture in the future if a lifecycle broker service (e.g., creating controllers via `SwDeviceCreate` or logon tasks and retiring them on logoff) becomes desirable.

---

## 8. Viability Assessment
- **Is the solution viable?** **Yes.** For multi-user USB/IP workloads on Windows (RDS/Terminal Server, shared workstations, Fast User Switching)—particularly **WinUSB / vendor-specific / dongle / smartcard / serial devices** and **session-scoped PnP devices (`-i session`)**—this architecture delivers kernel-enforced isolation without requiring administrative elevation from end users or a privileged background Windows service.
- **Why `-i session` is the primary recommended mode**: Windows' own RDS USB redirection (`TsUsbFlt.sys`) relies on the same OS primitive (`DEVPKEY_Device_SessionId` on the USB PDO). Combined with `caller_user_sid` enforcement, `usbccgp` `MI_xx` and `HidUsb` child PDO filtering, fail-closed storage denial, and automatic teardown on logoff (`IoRegisterContainerNotification`), `-i session` aligns natively with the Windows I/O and PnP architecture.
- **Role of `-i user`**: Best suited for **direct `USB\VID_...` (WinUSB) devices**, **non-system HID tokens (FIDO2/U2F)**, and **boot-time persistent attachments** where ownership must survive across session logoffs or `SessionId` reassignments.
- **USB Mass Storage**: Not supported in isolated modes; use `-i none` or RDP drive redirection.
