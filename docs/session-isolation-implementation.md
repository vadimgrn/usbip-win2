# Device Isolation Architecture & Implementation (Session- and User-Based)

Implements complete, multi-layered device and storage volume isolation for Windows Remote Desktop Services (RDS), multi-user environments, and shared workstations. Devices attached with isolation are invisible, inaccessible, and unusable by foreign user sessions or foreign user accounts.

**Isolation Modes Supported:**
1. **Session-Based (`-i session`, `isolation::session`)**: Binds the device to the attaching Terminal Server `SessionId`. Scopes device visibility, PnP devnode enumeration, driver handle access, and drive letters to the interactive logon session.
2. **User-Based (`-i user`, `isolation::user`)**: Binds the device to the caller's immutable Windows Security Identifier (SID from `TokenUser`). Persists ownership across session reconnects, Fast User Switching, and Terminal Services session reassignments. Denies access to foreign users and foreign administrators.

**Status:** Compiles clean and test-signs across both **x64** and **ARM64** platforms (`usbip2_ude.sys` + `usbip2_filter.sys` + `libusbip.dll` + `usbip.exe` + `wusbip.exe` + Inno Setup installers). Compile-time compatibility verified via `libusbip_check` under C++17.

---

## 1. Architectural Model & Defense-in-Depth

The solution employs a four-layer defense-in-depth architecture covering the control plane, PnP devnode hierarchy, device IRP dispatch, and the storage data plane:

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
|    - Passes fltr.pdo in INTERNAL_GET_PORT_ISOLATION so usbip2_ude.sys records     |
|      DEVPKEY_Device_InstanceId and references the USB PDO                         |
|    - Attaches child FiDOs to usbccgp.sys (MI_xx) and HidUsb (HID\VID_...) PDOs    |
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
                                         |
                                         v
+-----------------------------------------------------------------------------------+
| 4. Storage & Volume Data Plane (usbip2_ude.sys, libdrv, libusbip, usbip, wusbip)  |
|    - Kernel PnP Hook: IoRegisterPlugPlayNotification (VOLUME / DISK / CDROM)        |
|      hardens volume, disk, and CD-ROM device stacks and unlinks \GLOBAL??\X:      |
|    - Kernel IOCTL: ISOLATE_PORT_VOLUME verifies volume-to-port disk extents,      |
|      deletes or returns removed \GLOBAL??\X:, and hardens volume & disk DACLs     |
|    - Drive Letter Redirection: libusbip maps the drive letter inside the caller's |
|      session namespace (\Sessions\<Id>\DosDevices\<LogonId>\X:) without elevation |
|    - Kernel Object DACL Hardening: Protects volume & disk device objects with     |
|      SDDL D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;<LogonSID>)(A;OICI;GA;;;<UserSID>)      |
|    - Explicit Default-Deny: Administrators (BA) omitted from data plane DACL      |
|    - Non-Storage Fast-Path: Inspects USB descriptors (is_non_storage)             |
|    - Kernel-Only DACLs: Never writes persistent SID ACLs onto on-disk NTFS media  |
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
- **Data Plane (Read/Write)**: Foreign administrators are strictly denied access to the device handles (`IRP_MJ_CREATE` rejects non-owning callers with `STATUS_ACCESS_DENIED`) and storage data (the volume and disk device DACLs omit `Administrators`, enforcing default-deny under the Windows Security Reference Monitor).

### 3.1 Privilege & Elevation Boundaries (Standard User vs. Administrator)

Windows Storage volume objects (`\Device\HarddiskVolumeN`), disk objects (`\Device\HarddiskN\DR0`), and global mount points (`\GLOBAL??\X:`) are owned by `SYSTEM` and `Administrators`, so unlinking `\GLOBAL??\X:` or modifying volume/disk DACLs directly from user mode normally requires administrative elevation (`ERROR_ACCESS_DENIED` for standard users).

To allow **standard, non-elevated users** to achieve full device and storage volume isolation safely without administrative elevation (and without introducing a separate privileged Windows service), **usbip-win2** performs privileged storage hardening in kernel mode inside `usbip2_ude.sys`:

1. **Owner Identity Capture at Attach (`plugin_hardware`)**:
   - Captures the caller's User SID (`TokenUser`) and Logon SID (`TokenGroups` `SE_GROUP_LOGON_ID`) into `device_attributes` (and preserves them across retries via `plugin_hardware_ex`).
2. **USB PDO Property Binding (`INTERNAL_GET_PORT_ISOLATION`)**:
   - When `usbip2_filter.sys` queries port isolation on child start, it passes `fltr.pdo`. `usbip2_ude.sys` records the child USB PDO's `DEVPKEY_Device_InstanceId`, references the `usb_pdo` (`DEVICE_OBJECT`), sets `filter_verified`, and returns `caller_user_sid` for session-mode filter checks. When the root hub filter registers (`port == 0, pdo != nullptr`), `usbip2_ude.sys` also launches any deferred boot-time isolated persistent attaches.
3. **Automatic PnP Volume/Disk/CD-ROM Arrival Hardening (`GUID_DEVINTERFACE_VOLUME`, `GUID_DEVINTERFACE_DISK`, `GUID_DEVINTERFACE_CDROM`)**:
   - `usbip2_ude.sys` registers kernel PnP interface notifications for `GUID_DEVINTERFACE_VOLUME`, `GUID_DEVINTERFACE_DISK`, and `GUID_DEVINTERFACE_CDROM`. When an interface arrives, `usbip2_ude.sys` verifies ownership against isolated USB ports (via `DEVPKEY_Device_Parent` matching `DEVPKEY_Device_InstanceId` or `usb_pdo`'s `DEVPKEY_Device_Children`, with an `IOCTL_STORAGE_GET_DEVICE_NUMBER` fallback for empty removable card-reader slots), hardens the underlying device stacks via `ObOpenObjectByPointer` (`IopSetDeviceSecurityDescriptors`), deletes `\GLOBAL??\X:` (recording the letter for `ISOLATE_PORT_VOLUME`), and fails closed by detaching isolated storage devices if hardening fails.
4. **Owner-Gated Kernel Volume Isolation IOCTL (`ISOLATE_PORT_VOLUME`)**:
   - Accepts a drive letter (optional) and volume path from userspace, verifies port ownership, verifies that the volume physically resides on the specified port's USB PDO, hardens both `\Device\HarddiskVolumeN` and the underlying `GUID_DEVINTERFACE_DISK` stack DACLs via `ZwSetSecurityObject`, and removes `\GLOBAL??\X:` via `ZwMakeTemporaryObject` (or returns the letter already removed by `on_volume_arrival`).
5. **Session-Local Drive Mapping in Userspace (`libusbip`)**:
   - `libusbip` calls `ISOLATE_PORT_VOLUME` for privileged global unmapping and volume/disk DACL hardening, then creates the session-local `X:` symbolic link inside the caller's own interactive session namespace (`\Sessions\<Id>\DosDevices\<LogonId>\`) via `DefineDosDeviceW(DDD_RAW_TARGET_PATH, ...)`, which standard users are permitted to modify.

**Conclusion**: Standard, non-elevated users achieve complete USB device and storage volume isolation (including `\GLOBAL??` unmapping and volume/disk DACL restriction) without administrative elevation or persistent on-disk ACL side effects.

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
Encapsulates token extraction, SID comparison, and kernel object security helpers using pure NT kernel APIs (`PsReferenceImpersonationToken`, `PsReferencePrimaryToken`, `SeQueryInformationToken`, `RtlEqualSid`, `ZwSetSecurityObject`, `ZwMakeTemporaryObject`):
- `get_requestor_sid(irp, sid)`: Inspects thread impersonation token first, falling back to process primary token (`TokenUser`).
- `get_requestor_logon_sid(irp, sid)`: Extracts the caller's interactive logon SID (`SE_GROUP_LOGON_ID` from `TokenGroups`).
- `is_caller_sid(irp, expected_sid)`: Validates caller SID against expected SID, always passing `KernelMode`.
- `is_system_request(irp)`: Validates caller against `SeLocalSystemSid` (or `KernelMode`).
- `is_service_sid(sid)`: Validates caller against built-in `NT AUTHORITY` service SIDs (`SeLocalSystemSid`, `SeLocalServiceSid`, `SeNetworkServiceSid`) so UMDF (`WUDFHost.exe`), `Audiosrv`, `FrameServer`, and `SCardSvr` can open device stacks in `isolation::user` mode.
- `is_admin_request(irp)`: Validates caller against `SeAliasAdminsSid` (or `KernelMode`).
- `set_volume_dacl(devobj, user_sid, logon_sid)`: Opens `devobj` directly via `ObOpenObjectByPointer`, builds a protected security descriptor (`SE_DACL_PROTECTED`) granting `GENERIC_ALL` with `OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE` to `SYSTEM`, `user_sid`, and `logon_sid` (omitting `Administrators`), and applies it across the attached stack via `ZwSetSecurityObject`.
- `set_device_dacl(devobj, user_sid)`: Opens a direct kernel handle to `devobj` via `ObOpenObjectByPointer(..., nullptr, KernelMode, &h)` and builds a 4-ACE protected DACL via `init_device_acl` (`SYSTEM`, `LOCAL SERVICE`, `NETWORK SERVICE`, and `user_sid`). Because the handle has `FileObject == NULL`, `ZwSetSecurityObject` triggers `ntoskrnl!IopSetDeviceSecurityDescriptors`, walking `AttachedDevice` from `PDO -> FiDO -> FDO` to lock down the entire device stack (including class FDOs such as `usbser.sys`, `hidclass.sys`, `usbaudio.sys`, `usbvideo.sys`, and `WinUSB.sys`) while permitting `SYSTEM` and `LOCAL SERVICE` (`WUDFHost`, audio/smartcard services).
- `remove_global_drive_letter(letter, expected_target)` / `remove_global_drive_letter(expected_target, letter)`: Opens `\GLOBAL??\<X>:` (or scans `A:`..`Z:`), verifies its symlink target matches `expected_target` (`\Device\HarddiskVolumeN`), and marks the global symbolic link temporary via `ZwMakeTemporaryObject`.
- `operator==(a, b)`: Performs length check and `RtlEqualSid`.

### 4.3 Upper Filter Dispatch Gate & Composite / HID Filtering (`drivers/ude_filter/`)
- **Composite & HID Child/Grandchild PDO Attachment (`pnp.cpp`)**: For isolated parents (`!is_unisolated_parent`), intercepts `IRP_MN_QUERY_DEVICE_RELATIONS` (`BusRelations`) across filter tiers (`is_hub()`, `is_device()`, and `is_function()`), attaching child `is_function()` FiDOs to both `\Driver\usbccgp` (`USB\VID_...&MI_xx`) and `\Driver\HidUsb` (`HID\VID_...`, i.e., `hidclass.sys` child/grandchild PDOs) via `is_filterable_child_driver()`. For `isolation::none` parents, child `is_function()` FiDO attachment and `BusRelations` interception are skipped cleanly (any `DEVPKEY_Device_SessionId` on `isolation::session` FiDOs is cleared in `IRP_MN_REMOVE_DEVICE`) and `FILE_DEVICE_SECURE_OPEN` is restored when `!orig_secure_open`. `USBD_CreateHandle`, `IRP_MN_QUERY_INTERFACE`, and URB post-processing remain restricted to top-level `is_device()` FiDOs so URBs are never intercepted twice.
- **`isolation::user` HID System Input Denial (`pnp.cpp`)**: In `isolation::user` mode (`do_apply_isolation`), denies start (`STATUS_ACCESS_DENIED`) on `\Driver\HidUsb` system input PDOs (`HID_DEVICE_SYSTEM_KEYBOARD`, `HID_DEVICE_SYSTEM_MOUSE`, `HID_DEVICE_UP:0001_U:0002/0006/0007`, `HID_DEVICE_UP:000D_*`) or failed property queries so `win32kbase.sys` cannot route input to a foreign console user, while allowing non-system HID collections (e.g., FIDO2/U2F).
- **`DEVPKEY_Device_SessionId` Stamping (`pnp.cpp`)**: Stamps `DEVPKEY_Device_SessionId` in `IRP_MN_START_DEVICE` on top-level USB PDOs, `usbccgp` child `MI_xx` PDOs, and `HidUsb` child/grandchild `HID\...` PDOs for `isolation::session`.
- **Stack-Wide Kernel DACL Propagation (`pnp.cpp`)**: In `apply_isolation` (`IRP_MN_START_DEVICE`), calls `libdrv::set_device_dacl(fltr.pdo, dev.iso.owner.sid)` whenever `owner.has_sid()` is valid (`isolation::user` and `isolation::session`), hardening every `DEVICE_OBJECT` from the PDO up through the top FDO (`PDO -> FiDO -> FDO`) before user-mode applications open class interfaces or FDO symbolic links (such as `\GLOBAL??\COMx -> \Device\USBSER000`).
- **`IRP_MJ_CREATE` & `USB\ROOT_HUB30` IOCTL Dispatch Gates (`driver.cpp`)**:
  - `create()` fast-passes `isolation::none` (`is_access_allowed`) and otherwise validates `IRP_MJ_CREATE` before requests reach underlying stacks:
    - **Session Mode**: Requires `req_session == dev.session_id && owner.has_sid() && is_user_access_allowed(owner, irp)` (or Session 0 with `is_service_sid(sid)`, or `KernelMode`).
    - **User Mode**: Requires `is_service_sid(sid) || (owner.has_sid() && owner.sid == sid)` (or `KernelMode`).
    - Rejects unauthorized callers (including foreign Administrators) with `STATUS_ACCESS_DENIED`.
  - `device_control()` enforces `is_hub_ioctl_allowed` at `PASSIVE_LEVEL` for `USB\ROOT_HUB30` node-connection IOCTLs, `IOCTL_USB_HUB_CYCLE_PORT`, and `IOCTL_USB_RESET_HUB`, falling back to `query_port_isolation(..., nullptr)` if the port has not registered yet and denying foreign users and foreign administrators on isolated ports.

### 4.4 Kernel-Assisted Storage Volume Redirection and DACL Hardening (`drivers/ude/`, `drivers/libdrv/`, `userspace/libusbip/`)
For storage class devices:
- **Automatic PnP Volume Arrival Hardening & Drive Letter Fallback**: `usbip2_ude.sys` registers `IoRegisterPlugPlayNotification` for `GUID_DEVINTERFACE_VOLUME`, `GUID_DEVINTERFACE_DISK`, and `GUID_DEVINTERFACE_CDROM` (synchronized with an `EX_RUNDOWN_REF` and `WDFWORKITEM`). Both `interface_arrival_cb` and the arrival workitem short-circuit immediately (`has_isolated_storage_device`) when no isolated storage device is attached so `isolation::none` setups incur zero host storage-stack overhead. When an isolated storage device is present, arrival handlers verify whether the volume, disk, or CD-ROM belongs to an isolated port, harden `\Device\HarddiskVolumeN`, `GUID_DEVINTERFACE_DISK` (`\Device\HarddiskN\DR0`), and `\Device\CdRomN` device stacks via `ObOpenObjectByPointer` (`IopSetDeviceSecurityDescriptors`), remove `\GLOBAL??\X:` (recording the letter or CD-ROM mapping in `device_attributes::volume_letters`), and fail closed (`detach_isolated_storage_devices`) if retry/verification fails.
- **Kernel Volume-to-Port Ownership Verification**: Both PnP arrival hardening and `ISOLATE_PORT_VOLUME` (which strictly enforces `is_access_denied`, denying foreign admins) verify every volume's extents (`IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS`, with an `IOCTL_STORAGE_GET_DEVICE_NUMBER` fallback for empty removable slots returning `STATUS_NO_MEDIA_IN_DEVICE`) against `GUID_DEVINTERFACE_DISK` PDOs whose `DEVPKEY_Device_Parent` matches the port's `DEVPKEY_Device_InstanceId` or whose `DEVICE_OBJECT*` appears in `usb_pdo`'s `DEVPKEY_Device_Children`. On match, `set_volume_dacl` hardens both the volume and disk stack DACLs against foreign users and foreign Administrators opening `\\.\PhysicalDriveN`.
- **Hybrid Kernel/Userspace Drive Letter Redirection**: `libusbip` resolves `\Device\HarddiskVolumeN`, calls `vhci::ioctl::ISOLATE_PORT_VOLUME` (`isolate_volume_kernel`) so `usbip2_ude.sys` hardens the volume and disk DACLs and deletes (or returns) `\GLOBAL??\X:`, and then calls `DefineDosDeviceW(DDD_RAW_TARGET_PATH, ...)` in the caller's interactive session to map `X:` inside `\Sessions\<Id>\DosDevices\<LogonId>\X:`.
- **Kernel-Only In-Memory DACLs (No On-Disk NTFS Mutation)**: Hardening `\Device\HarddiskVolumeN` (without trailing backslash) sets the in-memory device object DACL checked by `ntoskrnl!IopParseDevice` (`FILE_DEVICE_DISK` bypasses `TOKEN_HAS_TRAVERSE_PRIVILEGE` and enforces `FILE_TRAVERSE` on the device object DACL for all file/directory opens), blocking foreign users and foreign administrators without writing persistent SID-locked ACLs into `$Secure` on portable NTFS drives.
- **Non-Storage Device Fast Bailout**: Inspects `USB_DEVICE_DESCRIPTOR` / configuration descriptors (`imported_device_hardware::is_non_storage()`) in the driver so conclusively non-storage devices bypass volume discovery immediately without waiting for timeouts.

### 4.5 Automatic Session Logoff & Termination Cleanup (`drivers/ude/`)
To prevent Session ID recycling from exposing orphaned `isolation::session` devices to a subsequent user assigned the same `SessionId`:
- `usbip2_ude.sys` registers `IoRegisterContainerNotification` (`IoSessionStateNotification`) for `IO_SESSION_STATE_LOGOFF_EVENT | IO_SESSION_STATE_TERMINATION_EVENT` in `create_vhci` (`register_session_notification`) and unregisters it in `vhci_cleanup` (`unregister_session_notification`).
- When a session logs off or terminates, `session_notification_cb` queries `IoGetContainerInformation(IoSessionStateInformation, ...)` for `SessionId`, aborts in-flight session attaches (DNS, TCP connect, and `OP_REP_IMPORT`) via `vhci::abort_pending_attaches`, cancels pending attach retries via `stop_attach_attempts(vhci, ...)`, and queues an owner-scoped `async_detach_and_delete_all(vhci_dev, &owner)` using kernel-internal `plugout_hardware_ex` on `ctx.target_self`.
- `complete()` coerces aborted or canceled attaches to `STATUS_CANCELLED` before calling `update_attach_attempts()` on the passive parallel default IOCTL queue (with plug-in and plug-out serialized by `vhci_ctx::ude_lock`), and `detach_all()` calls `stop_attach_attempts(*get_vhci_ctx(vhci), ...)` only when `owner && session_logoff` (`cancel_scope::session_logoff`) without letting non-admin `usbip detach -a` cancel unrelated `isolation::none` retries.
- `plugout_hardware` recognizes `KernelMode` requests with `plugout_hardware_ex` and scopes `detach_all` to the specified `device_owner`, detaching all `isolation::session` devices belonging to that `SessionId` on logoff (`!owner.has_sid()`) while enforcing `caller_user_sid` matching for user-mode callers and leaving `isolation::user` and `isolation::none` devices untouched.
- **Boot-Time Persistent Attach Ordering (`vhci.cpp`, `persistent.cpp`, `vhci_ioctl.cpp`)**: Non-isolated persistent devices launch in `vhci_self_managed_io_init`, while `isolation::user` persistent devices defer until `USB\ROOT_HUB30` registers the hub filter (`get_port_isolation(port == 0, pdo != nullptr)`, guarded by `isolated_persistent_started`) with `caller_user_sid` populated from `config.iso.owner.sid` so attempt #0 never fails with `STATUS_DEVICE_NOT_READY`.

### 4.6 Per-User Port Quotas (`drivers/ude/`)
To prevent non-admin port exhaustion on the shared VHCI (while retaining standard kernel-mode `SYSTEM` WSK outbound connections across all isolation modes):
- **Per-User Port Quotas (`context.h`, `vhci.cpp`, `isolation.cpp`, `vhci_ioctl.cpp`)**: `vhci_ctx::max_user_ports` defaults to `8` (`DEF_MAX = 8`, configurable via `MaxPortsPerUser` under `DriverRegKeyParameters`, clamped to `1..devices_cnt`). `init_requestor_isolation` records `caller_user_sid` across all user-mode attaches (including `-i none`), and `vhci::register_pending_attach` / `claim_roothub_port` enforce `max_user_ports` across both plugged devices and in-flight attaches, rejecting non-admin requests with `STATUS_QUOTA_EXCEEDED` once `count >= max_user_ports`.

---

## 5. Changes Across the Stack

| Component | File | Description |
|---|---|---|
| Core Types | `include/usbip/vhci.h`, `userspace/libusbip/vhci.h` | Added `sid_blob`, `device_owner`, `isolation::user`, `device_config::user`, `ISOLATE_PORT_VOLUME` (`output_size()`), `get_port_isolation::pdo` |
| Security Library | `drivers/libdrv/security.h`, `security.cpp`, `dbgcommon.cpp` | Implemented `get_requestor_sid`, `get_requestor_logon_sid`, `is_caller_sid`, `is_system_request`, `is_service_sid`, `is_admin_request`, `set_volume_dacl`, `set_device_dacl` (stack-wide `PDO->FDO` DACL propagation), `remove_global_drive_letter`, `is_valid`, `operator==` |
| UDE Isolation & Context | `drivers/ude/isolation.h`, `isolation.cpp`, `context.h`, `context.cpp`, `volume_isolation.cpp` | Stored `device_owner`, caller user/logon SIDs (including `caller_user_sid` on `-i none` for quota accounting), `max_user_ports`, `volume_letters`, and USB PDO `instance_id` / referenced `usb_pdo`; enforced `caller_user_sid` in `isolation::session`; short-circuited storage arrival callbacks via `has_isolated_storage_device`; hardened volume, disk, & `\Device\CdRomN` DACLs via `ObOpenObjectByPointer`; added empty-slot `GET_DEVICE_NUMBER` fallback, retry-exhaustion detach, & `\GLOBAL??\X:` fallback; removed `harden_volume_root` |
| UDE Device & IOCTL | `drivers/ude/ioctl.h`, `device.h`, `device.cpp`, `persistent.cpp`, `vhci_ioctl.cpp`, `device_ioctl.cpp`, `vhci.h`, `vhci.cpp` | Enforced `MaxPortsPerUser` across plugged devices and in-flight attaches (`vhci::register_pending_attach` / `claim_roothub_port`); retired sequential IOCTL queue in favor of passive parallel default queue with unified WSK/handshake cancellation; deferred `isolated_only` persistent attaches until hub filter attach; preserved caller SIDs across reattach (`plugin_hardware_ex`); restricted `PLUGIN_HARDWARE_ONCE` and `PLUGOUT_HARDWARE_AND_REATTACH` to `KernelMode` callers; moved reconnect control to `imported_device_params::reconnect`; closed logoff retry race without cancelling `isolation::none` retries; verified EP0 `filter_verified` on isolated ports; whitelisted read-only controller discovery IOCTLs; denied foreign admins on `ISOLATE_PORT_VOLUME`; returned `caller_user_sid` for session mode in `get_port_isolation` |
| Upper Filter Core | `drivers/ude_filter/device.h`, `device.cpp` | Replaced `is_hub` bool with 3-tier hierarchy (`is_hub()`, `is_device()`, `is_function()`), `is_filterable_child_driver()` (`\Driver\usbccgp` + `\Driver\HidUsb`), shared `previous` tracking |
| Upper Filter PnP & URB | `drivers/ude_filter/pnp.cpp`, `int_dev_ctrl.cpp` | Attached child/grandchild FiDOs to `usbccgp` `MI_xx` and `HidUsb` `HID\...` PDOs for isolated parents (skipping child `is_function()` attachment for `isolation::none`); restored `orig_secure_open` for `isolation::none`; denied `HidUsb` system input PDOs in `isolation::user`; cleared `DEVPKEY_Device_SessionId` on `session` device removal; stamped `DEVPKEY_Device_SessionId`; applied stack-wide `set_device_dacl`; skipped URB/query-interface interception on child function FiDOs |
| Upper Filter Gate | `drivers/ude_filter/driver.cpp` | Fast-passed `isolation::none` in `is_access_allowed`; gated `IRP_MJ_CREATE` (`is_service_sid` + owner SID) and `USB\ROOT_HUB30` node-connection / `CYCLE_PORT` / `RESET_HUB` IOCTLs (denying foreign admins, with `query_port_isolation` fallback) |
| Volume Isolation | `userspace/libusbip/volume_isolation.h`, `src/dos_devices.{h,cpp}`, `src/port_volumes.{h,cpp}`, `src/volume_isolation.cpp` | Added `isolate_volume_kernel` (`ISOLATE_PORT_VOLUME`) accepting kernel-removed drive letters; redirected drive letters in session (including `GUID_DEVINTERFACE_CDROM`); pruned dead session symlinks (`try_cleanup_stale_drive`); polled partitions round-robin; added non-storage fast bailout |
| CLI Attach & Detach | `userspace/usbip/usbip.cpp`, `attach.cpp`, `detach.cpp`, `port.cpp` | Added `-i, --isolate <none\|session\|user>` & `-u, --user`; invoked volume isolation for session and user modes (incl. `port -v`); prevented stashing `session` devices; cleaned up session drive letters on detach |
| GUI Integration | `userspace/wusbip/wusbip.h`, `wusbip.cpp` | Keyed volume isolation by `(port, source_id)`; preserved last-known isolation mode/user across manual reattach/save; handled volume isolation and session drive-letter cleanup on attach/detach |
| SDK Verification | `userspace/libusbip_check/main.cpp` | Verified C++17 compatibility with `isolation::user` |

---

## 6. Threat Matrix & Residuals Closed

| Security Concern | Previous Behavior | Hardened Multi-Layer Behavior |
|---|---|---|
| **PnP Devnode Visibility** | Device appeared in Device Manager for all sessions | `DEVPKEY_Device_SessionId` stamped on child USB PDO, `usbccgp` `MI_xx`, and `HidUsb` `HID\...` PDOs; hidden from Device Manager in foreign sessions |
| **Direct Device & Class FDO Opening** | Any process could open `\\.\USB#VID_...`, `HID\...`, or named class FDO symlinks (`COMx`, audio/video) | Stack-wide `set_device_dacl` (`PDO -> FiDO -> FDO`, omitting `Everyone` & `Administrators`) plus FiDO `IRP_MJ_CREATE` reject foreign users, cross-user `runas`, and foreign admins with `STATUS_ACCESS_DENIED` |
| **Port Quota** | Unlimited non-admin port claims | `MaxPortsPerUser` (default `8`) prevents single non-admin user port starvation; outbound WSK connects remain in `SYSTEM` context for compatibility |
| **Storage Drive Letters** | MountMgr assigned drive letter in `\GLOBAL??`; visible to all sessions | Drive letter removed from `\GLOBAL??` (with kernel fallback in `on_volume_arrival`) and redirected to `\Sessions\<Id>\DosDevices\<LogonId>\` |
| **Storage Data & Raw Disk Access** | All sessions (including admin) could read/write storage volume or `\\.\PhysicalDriveN` | Both `\Device\HarddiskVolumeN` and `GUID_DEVINTERFACE_DISK` (`\Device\HarddiskN\DR0`) DACLs restricted to `SYSTEM`, caller Logon SID, and User SID; foreign users and foreign admins receive `ERROR_ACCESS_DENIED` without mutating on-disk NTFS ACLs |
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

2. **Unpartitioned Disks, CD-ROMs, and Storage Spaces**
   - Unpartitioned USB disks (`GUID_DEVINTERFACE_DISK`) and USB CD-ROMs (`GUID_DEVINTERFACE_CDROM` / `\Device\CdRomN`) are hardened in kernel mode on PnP arrival and mapped per-session in `libusbip`. Storage Spaces (`spaceport.sys`) virtual disks require administrative privileges to create and enumerate on `ROOT\SPACEPORT` rather than `USB\`, so they are outside user-mode USB disk isolation scope.

3. **Session Drive Letter Cleanup & Boot-Persistent `-i user` Mapping**
   - If a device disconnects unexpectedly (network drop, logoff teardown, or admin detach) without the owning session running `cleanup_port_volumes()`, the session-local `X:` symbolic link in `\Sessions\<Id>\DosDevices\<LogonId>\` remains until session logoff or reconnect, when `libusbip` (`try_cleanup_stale_drive`) automatically prunes stale dead `\Device\HarddiskVolume*` / `\Device\CdRom*` session symlinks so drive letters are reclaimed cleanly instead of drifting (`E:` -> `F:`).
   - Boot-time persistent `isolation::user` storage devices attach before any user logon session exists: kernel mode strips `\GLOBAL??\X:` and restricts disk/volume/CD-ROM DACLs to `SYSTEM` + `owner.sid`, and session drive letters are mapped automatically when the owning user launches `wusbip` or runs `usbip port -v` (`--map-volumes`).
   - For a UAC split-token administrator, running `usbip attach -i session` (or `-i user`) from an elevated console creates the `X:` symlink inside the elevated token's logon-session `DosDevices` namespace (`\Sessions\<Id>\DosDevices\<ElevatedLogonId>\X:`). Non-elevated `explorer.exe` (`<FilteredLogonId>`) will not see `X:` unless `EnableLinkedConnections` is enabled or `usbip attach` / `usbip port -v` / `wusbip` is run non-elevated.

4. **Disconnected (Abandoned) RDS Sessions vs. Logoff**
   - `register_session_notification` listens for `IO_SESSION_STATE_LOGOFF_EVENT | IO_SESSION_STATE_TERMINATION_EVENT` and intentionally ignores `IO_SESSION_STATE_DISCONNECT_EVENT` so devices survive temporary RDP disconnects and Fast User Switching. Disconnected sessions that are never logged off retain their attached devices until an RDS session timeout or administrator detach occurs.

### 7.5 Per-User / Per-Session Virtual HCI Instances (Architectural Option #3)
An alternative control-plane architecture is spawning one virtual `usbip2_ude.sys` host controller (`ROOT\USBIP_WIN2\UDE`) per user or per session—either dynamically via a root bus enumerator / software-device (`SwDeviceCreate`) broker service or via multiple `devnode.exe` controller instances:
- **What Per-User / Per-Session VHCIs Solve:**
  - **Native Handle-Level SDDL Isolation**: Each virtual HCI `WDFDEVICE` can be created with an instance-specific SDDL (`D:P(A;;GA;;;SY)(A;;GA;;;<UserSID>)`), blocking cross-user `CreateFile` opens of foreign VHCI instances at the Object Manager layer without relying solely on per-IOCTL checks.
  - **Isolated Port Pools & Event Queues**: Each user gets an independent `UDECXUSBDEVICE[]` roothub array (`devices_cnt`), event subscriber list, and retry queue, structurally eliminating port-pool contention and cross-user event fan-out.
  - **No Shared VHCI IOCTL Filtering**: Control-plane filtering (`GET_IMPORTED_DEVICES`, `PLUGOUT_HARDWARE`, `STOP_ATTACH_ATTEMPTS`) becomes inherent per controller instance.
- **What Per-User VHCIs Do *Not* Solve (Why Child PDO Isolation Remains Mandatory):**
  - **No PnP Child Inheritance from Host Controller FDOs**: In Windows PnP, child PDOs enumerated beneath a virtual USB host controller (`USB\ROOT_HUB30` → `USB\VID_...` → `usbccgp` `MI_xx` / `HidUsb` `HID\...` / `disk.sys` / `usbser.sys`) are created in the global PnP device tree (`\Device\USBPDO-N`) with class default SDDLs (`Everyone: RW`) and without `DEVPKEY_Device_SessionId` or container SDDL inheritance from the parent VHCI FDO.
  - Consequently, even with one dedicated VHCI per user, Windows still requires `usbip2_filter.sys` (child PDO `DEVPKEY_Device_SessionId` stamping, `IRP_MJ_CREATE` filtering, and stack-wide `set_device_dacl`) plus `usbip2_ude.sys` volume/disk DACL hardening and global-drive-letter redirection to prevent foreign sessions or foreign admins from opening attached child devices and storage volumes.
  - Because `usbip2_ude.inf` already allows multiple root-enumerated instances (`DICD_GENERATE_ID`), a per-user/session VHCI model can be layered cleanly on top of the current architecture in the future if a lifecycle broker service (e.g., creating controllers via `SwDeviceCreate` or logon tasks and retiring them on logoff) becomes desirable.

---

## 8. Viability Assessment
- **Is the solution viable?** **Yes.** For the primary multi-user USB/IP workloads on Windows (RDS/Terminal Server, shared workstations, Fast User Switching)—particularly **USB storage drives**, **WinUSB / vendor-specific / dongle / smartcard devices**, and **session-scoped PnP devices (`-i session`)**—this architecture delivers kernel-enforced isolation without requiring administrative elevation from end users or a privileged background Windows service.
- **Why `-i session` is the primary recommended mode**: Windows' own RDS USB redirection (`TsUsbFlt.sys`) relies on the same OS primitive (`DEVPKEY_Device_SessionId` on the USB PDO + per-session `DosDevices`). Combined with `caller_user_sid` enforcement, `usbccgp` `MI_xx` child PDO filtering, kernel volume/disk DACL hardening, and automatic teardown on logoff (`IoRegisterContainerNotification`), `-i session` aligns natively with the Windows I/O and PnP architecture.
- **Role of `-i user`**: Best suited for **storage volumes**, **direct `USB\VID_...` (WinUSB) devices**, and **boot-time persistent attachments** where ownership must survive across session logoffs or `SessionId` reassignments.
