# Testing Session- and User-Based Device Isolation

This document provides step-by-step instructions for testing session- and user-based device isolation in **usbip-win2**.

Device isolation ensures that in multi-user Windows environments—such as Windows Terminal Server / Remote Desktop Services (RDS), Fast User Switching (FUS), or shared workstations—USB devices attached by one session or user remain private and protected from other sessions and accounts.

---

## 1. Overview & Security Architecture

### Isolation Modes
When attaching a remote USB device via `usbip attach`, the client supports `-i, --isolate` (and `-u, --user` with `-i user`):

| Mode | Flag | Description |
|---|---|---|
| **Shared** (Default) | `-i none` | Device is unisolated (`isolation::none`). It is globally visible across all user sessions and services, can be stashed as persistent, and can be detached by any user. |
| **Session-Isolated** | `-i session` | Device is bound to the requestor's Terminal Server `SessionId` and User SID (`TokenUser`). Non-admin callers in other sessions cannot list, detach, or receive events for the device, and devnodes are hidden from foreign sessions. Cannot be stashed as persistent and auto-detaches on session logoff. |
| **User-Isolated** | `-i user [-u <account\|SID>]` | Device is bound to the target user's immutable Windows SID (`TokenUser`, defaulting to the caller; admins can specify another `[DOMAIN\]Username` or SID via `-u`). Ownership persists across RDP reconnects, FUS, and logoff, and can be stashed as persistent for boot-time attach. |

### Enforced Security Boundaries
1. **List Filtering (`GET_IMPORTED_DEVICES` / `usbip port`)**:
   Standard users only see devices owned by their session/user (plus `-i none` shared devices). Devices isolated to other sessions or users are hidden.
2. **Targeted Detach Protection (`PLUGOUT_HARDWARE` / `usbip detach -p <port>`)**:
   Attempting to detach a device owned by another session or user returns `STATUS_ACCESS_DENIED` (`ERROR_ACCESS_DENIED`, Win32 error code 5).
3. **Scoped Mass Detach (`usbip detach -a`)**:
   Detaching all devices (`port <= 0`) detaches only the caller's own isolated devices plus `-i none` shared devices; devices owned by other sessions/users remain attached, and non-admin `usbip detach -a` does **not** cancel unrelated `isolation=none` background attach attempts.
4. **Scoped Attach Cancellation (`STOP_ATTACH_ATTEMPTS` / `usbip attach -X`)**:
   Stopping active attach attempts is scoped to the caller's session and User SID; standard users cannot cancel pending attach retries initiated by another session or user.
5. **Registry Configuration Protection (`SET_PERSISTENT` / `GET_PERSISTENT`)**:
   Writing persistent auto-reattach configurations (`usbip port -s`) requires administrative privileges (`STATUS_ACCESS_DENIED` for standard users). Read-only queries (`usbip list -s`) return only shared entries and the caller's own `user`-isolated entries for non-admins.
6. **Event Stream Isolation (`IRP_MJ_READ` / GUI notifications)**:
   Driver notifications for device connection and disconnection are delivered only to subscribers matching the device owner's session/user.
7. **Administrative Separation (Management vs. Data Plane)**:
   Local administrators (`is_admin_request`) retain control-plane override to list and detach orphaned devices across all sessions/users, **but foreign administrators are denied data-plane access** (`IRP_MJ_CREATE`, `USB\ROOT_HUB30` port IOCTLs, `ISOLATE_PORT_VOLUME`, and storage volume/disk/CD-ROM DACLs omit `Administrators`).
8. **Automatic Session Logoff Cleanup (`IoRegisterContainerNotification`)**:
   When an interactive session logs off or terminates, `usbip2_ude.sys` automatically cancels pending attach attempts and detaches all `isolation::session` devices belonging to that `SessionId` (leaving `isolation::user` and `isolation::none` untouched).
9. **Per-User Port Quota (`MaxPortsPerUser`)**:
   Non-admin callers are limited to `MaxPortsPerUser` ports simultaneously (default `8`, configurable under `Parameters`), preventing a single non-admin user from exhausting the shared roothub across all modes.

---

## 2. Test Environment Setup & Prerequisites

### 2.1 System Requirements
- **Operating System**:
  - Windows Server (2022 / 2025 Standard or Datacenter) with Remote Desktop Services (RDS), **or**
  - Windows 10 / 11 Pro/Enterprise with Fast User Switching (FUS) or concurrent RDP enabled.
- **Drivers**:
  - `usbip2_ude.sys` (UDE controller driver) and `usbip2_filter.sys` (upper filter driver) installed.
  - Test-signing enabled (`bcdedit /set testsigning on`).
- **Driver Verifier (Recommended for reliability testing)**:
  Enable Driver Verifier on both drivers to detect pool corruption, leakages, or IRQL contract violations:
  ```cmd
  verifier /standard /driver usbip2_ude.sys usbip2_filter.sys
  ```
  *(Requires a system reboot if newly configured).*

### 2.2 Remote USB/IP Server Setup
- A remote Linux host running `usbipd` (e.g. `192.168.1.100:3240` or `172.20.16.75:3240`).
- At least two USB devices exported on the server (plain HID devices like keyboards or mice, or mass storage devices):
  - **Device 1**: exported at bus ID `1-1` (e.g., optical mouse)
  - **Device 2**: exported at bus ID `1-2` (e.g., keyboard)
- *Note on Linux `usbipd` behavior*: On standard Linux USB/IP implementations, when a Windows client detaches a device, the server-side driver may unbind it. If so, re-bind it before running subsequent attach tests:
  ```bash
  usbip bind -b 1-1
  usbip bind -b 1-2
  ```

### 2.3 User Accounts Setup
Create two standard (non-administrator) local users and verify the local Administrator account:

In an elevated PowerShell prompt:
```powershell
net user UserA Password123! /add
net user UserB Password123! /add
```

Verify that neither `UserA` nor `UserB` is a member of the local `Administrators` group:
```powershell
Get-LocalGroupMember -Group "Administrators"
```

### 2.4 Establishing Two Concurrent Sessions
Choose one of the following methods:

- **Method A: Fast User Switching (Local Console on Windows 10/11/Server)**
  1. Log in to the physical console as `UserA`.
  2. Press `Win + L` to lock the workstation, select **Switch User**, and log in as `UserB`.
  3. Both sessions now run concurrently in memory (`UserA` in Session A, `UserB` in Session B). Switch between them via `Win + L`.
- **Method B: Remote Desktop (RDS on Windows Server)**
  1. From a client machine, connect via RDP (`mstsc.exe`) using credentials for `UserA`.
  2. Open a second RDP window and connect using credentials for `UserB`.
- **Method C: Interactive Command Execution (PsExec / Task Scheduler)**
  Launch interactive command shells in each target session:
  ```cmd
  psexec -i <SessionIdA> -u UserA -p Password123! powershell.exe
  psexec -i <SessionIdB> -u UserB -p Password123! powershell.exe
  ```

### 2.5 Inspecting Session IDs
In each user's terminal window, verify identity and session ID:

**In User A's terminal:**
```powershell
whoami
(Get-Process -Id $PID).SessionId
```
*(Assume Session ID is `2`, designated as **Session A**).*

**In User B's terminal:**
```powershell
whoami
(Get-Process -Id $PID).SessionId
```
*(Assume Session ID is `3`, designated as **Session B**).*

**From any command prompt (system overview):**
```cmd
query user
```

---

## 3. Step-by-Step Test Procedure

### Test Case 1: Baseline Verification — Shared Mode (`--isolate=none`)
**Goal:** Verify backward compatibility. When isolation is not requested, devices remain globally accessible across all sessions.

1. **User A (Session A)** attaches Device 1 without isolation:
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i none
   ```
2. **User A (Session A)** inspects the port:
   ```cmd
   usbip port
   ```
   **Expected:** Shows Port 01 with `-> isolation: none`.
3. **User B (Session B)** inspects ports:
   ```cmd
   usbip port
   ```
   **Expected:** User B **can see** Device 1 on Port 01 with `-> isolation: none`.
4. **User B (Session B)** detaches Device 1:
   ```cmd
   usbip detach -p 1
   ```
   **Expected:** Detach succeeds (`port 1 is successfully detached`).
5. **User A (Session A)** checks `usbip port`:
   **Expected:** Empty list.

---

### Test Case 2: Session-Isolated Device Attachment & Visibility Filtering
**Goal:** Verify that devices attached with `-i session` are stamped with the caller's session ID and completely hidden from other non-admin sessions.

1. **User A (Session A)** attaches Device 1 with session isolation:
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i session
   ```
2. **User A (Session A)** checks `usbip port`:
   ```cmd
   usbip port
   ```
   **Expected Output:**
   ```text
   Imported USB devices
   ====================
   Port 01: device in use at High Speed(480Mbps)
    ...
      -> usbip://<server_ip>:3240/1-1
      ...
      -> mode: zero-copy
      -> isolation: session
   ```
3. **User B (Session B)** checks `usbip port`:
   ```cmd
   usbip port
   ```
   **Expected Output:**
   ```text
   (no output / empty list)
   ```
   *Verification:* User B **cannot see** User A's isolated device.
4. **User B (Session B)** attaches Device 2 with session isolation:
   ```cmd
   usbip attach -r <server_ip> -b 1-2 -i session
   ```
5. **User B (Session B)** checks `usbip port`:
   ```cmd
   usbip port
   ```
   **Expected Output:**
   Shows **only Port 02** (Device 2) with `-> isolation: session`. Port 01 is omitted.
6. **User A (Session A)** checks `usbip port`:
   ```cmd
   usbip port
   ```
   **Expected Output:**
   Shows **only Port 01** (Device 1). Port 02 is omitted.
   *Verification:* Bidirectional cross-session hiding confirmed.

---

### Test Case 3: Unauthorized Cross-Session Detach Prevention
**Goal:** Verify that a user in Session B cannot detach a device owned by Session A.

*Initial State: User A owns Port 01; User B owns Port 02.*

1. **User B (Session B)** attempts to detach User A's device (Port 01):
   ```cmd
   usbip detach -p 1
   ```
   **Expected Output:**
   ```text
   usbip: error: Access is denied.
   ```
   *Verification:* Driver returns `STATUS_ACCESS_DENIED`.
2. **User A (Session A)** checks `usbip port`:
   ```cmd
   usbip port
   ```
   **Expected:** Port 01 remains present, active, and fully operational.
3. **User A (Session A)** attempts to detach User B's device (Port 02):
   ```cmd
   usbip detach -p 2
   ```
   **Expected Output:**
   ```text
   usbip: error: Access is denied.
   ```
4. **User B (Session B)** checks `usbip port`:
   **Expected:** Port 02 remains present and operational.

---

### Test Case 4: Scoped Mass Detach (`detach -a`)
**Goal:** Verify that `usbip detach -a` is scoped to the requestor's session and does not disconnect devices owned by other sessions.

*Initial State: User A owns Port 01; User B owns Port 02.*

1. **User A (Session A)** runs mass detach:
   ```cmd
   usbip detach -a
   ```
   **Expected Output:**
   ```text
   all ports are detached
   ```
2. **User A (Session A)** checks `usbip port`:
   ```cmd
   usbip port
   ```
   **Expected:** Empty list (Port 01 was detached).
3. **User B (Session B)** checks `usbip port`:
   ```cmd
   usbip port
   ```
   **Expected Output:**
   Port 02 **remains attached and untouched**. User A's mass-detach had zero impact on Session B.
4. **User B (Session B)** detaches their own device:
   ```cmd
   usbip detach -p 2
   ```
   **Expected:** Detach succeeds (`port 2 is successfully detached`).

---

### Test Case 5: Scoped Attach Cancellation (`STOP_ATTACH_ATTEMPTS`)
**Goal:** Verify that a user in Session B cannot cancel pending attach retries initiated by Session A.

1. **User A (Session A)** initiates an attach to an invalid or unreachable device on the server (starting background retries):
   ```cmd
   usbip attach -r <server_ip> -b 9-99 -i session
   ```
   *(The command initiates background reconnection attempts).*
2. **User B (Session B)** attempts to cancel all attach attempts:
   ```cmd
   usbip attach -X
   ```
   **Expected Output:**
   Command stops 0 attempts (`count: 0`). User A's background retries continue running.
3. **User A (Session A)** stops attach attempts:
   ```cmd
   usbip attach -X
   ```
   **Expected Output:**
   Successfully stops User A's own pending attach attempt.

---

### Test Case 6: Registry Persistence Protection (`port -s` / `SET_PERSISTENT` / `GET_PERSISTENT`)
**Goal:** Verify that non-administrators cannot write to the system-wide persistent device configuration in `HKLM`, `session`-isolated devices cannot be stashed, and `GET_PERSISTENT` hides foreign `user`-isolated entries from other non-admin users.

1. **User A (Session A, Standard User)** attaches Device 1 with user isolation:
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i user
   ```
2. **User A (Session A, Standard User)** attempts to stash persistent configuration:
   ```cmd
   usbip port -s
   ```
   **Expected Output:**
   ```text
   usbip: error: Access is denied.
   ```
   *Verification:* Driver enforces `is_admin_request`, preventing unprivileged registry modification.
3. **Administrator** opens an elevated command prompt (Run as Administrator):
   - Verify a `session`-isolated device cannot be stashed (e.g., if a `-i session` device is attached, `usbip port -s` rejects it with `--isolate user` guidance).
   - Run `usbip port -s` with User A's `-i user` device attached:
   **Expected Output:**
   Succeeds (`1 persistent device(s) stashed`).
4. **User A vs. User B (Standard Users)** inspect persistent devices (`GET_PERSISTENT`):
   ```cmd
   usbip list -s
   ```
   **Expected Output:**
   - **User A** sees their own `-i user` persistent entry (plus any `isolation=none` entries).
   - **User B** does **not** see User A's `-i user` persistent entry (`GET_PERSISTENT` filters entries by caller SID for non-admins).
5. Clean up the stashed device using the Administrator prompt:
   ```cmd
   usbip detach -p 1
   usbip port -s
   ```
   *(Or delete the registry value directly: `reg delete "HKLM\SYSTEM\CurrentControlSet\Services\usbip2_ude\State" /v PersistentDevices /f`).*

---

### Test Case 7: Administrative Override & Orphaned Device Recovery
**Goal:** Verify that an administrator can inspect and detach devices owned by any session to recover orphaned devices (e.g., when a user disconnects or logs off without detaching).

1. **User A (Session A)** attaches Device 1:
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i session
   ```
2. **User A** disconnects from the session or locks the screen.
3. Open an **elevated Administrator prompt** (can be in any session or Session 0):
4. **Administrator** queries ports:
   ```cmd
   usbip port
   ```
   **Expected Output:**
   Administrator sees Port 01 (and all other active ports across all sessions).
5. **Administrator** detaches User A's device:
   ```cmd
   usbip detach -p 1
   ```
   **Expected Output:**
   ```text
   port 1 is successfully detached
   ```
   *Verification:* Administrative override allows freeing stuck devices without requiring a system reboot.
6. *(Optional)* **Session 0 Administrator Mass Detach**:
   From a service or elevated task running in Session 0, executing `usbip detach -a` globally detaches all devices across all sessions.

---

### Test Case 8: Device Handoff Between Sessions
**Goal:** Verify that a device can be transferred from Session A to Session B with clean ownership transfer.

1. **User A (Session A)** attaches Device 1 with `-i session`:
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i session
   ```
2. **User A (Session A)** detaches Device 1:
   ```cmd
   usbip detach -p 1
   ```
3. If necessary, re-bind on the Linux server: `usbip bind -b 1-1`.
4. **User B (Session B)** attaches Device 1 with `-i session`:
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i session
   ```
5. **User B (Session B)** checks `usbip port`:
   **Expected:** Shows Port 01 with `-> isolation: session`.
6. **User A (Session A)** checks `usbip port`:
   **Expected:** Empty list (User A no longer sees the device).
7. **User A (Session A)** attempts `usbip detach -p 1`:
   **Expected:** Fails with `Access is denied.` Ownership has cleanly transitioned to Session B.
8. Clean up: **User B** detaches Port 01.

---

### Test Case 9: Event Notification Filtering (`IRP_MJ_READ`)
**Goal:** Verify that state change events are delivered only to subscribers in the device's owning session.

1. In **Session A (User A)**, launch the GUI client `wusbip.exe` (or an application reading `IRP_MJ_READ` event stream).
2. In **Session B (User B)**, launch a second instance of `wusbip.exe`.
3. In **Session A (User A)**, attach Device 1 with `-i session`:
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i session
   ```
4. **Verification:**
   - Session A's GUI automatically updates to display the newly connected device.
   - Session B's GUI receives **no event notifications** and remains unchanged.
5. In **Session A (User A)**, detach Device 1 (`usbip detach -p 1`):
   - Session A's GUI updates to show the device removed.
   - Session B's GUI receives no events.

---

### Test Case 10: PnP Devnode Isolation & Direct Device Handle Protection
**Goal:** Verify that child device devnodes are hidden from other sessions' Device Manager, and attempts to open raw device handles from other sessions return `STATUS_ACCESS_DENIED`.

1. In **Session A (User A)**, attach a USB device (e.g. smart card, HID, or flash drive) with `-i session`:
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i session
   ```
2. **Device Manager Check**:
   - In **Session A**, open `devmgmt.msc`.
   - **Expected:** Device appears under its device class (e.g., Human Interface Devices, Smart Cards, Disk Drives).
   - In **Session B**, open `devmgmt.msc`.
   - **Expected:** Device is **not present** (hidden by `DEVPKEY_Device_SessionId`).
3. **Direct Device Open Check**:
   - In **Session B**, obtain the device interface path or symbolic link.
   - Attempt to open a handle to the device via `CreateFile` (or via a tool/script opening `\\.\USB#...`).
   - **Expected:** Fails with `ERROR_ACCESS_DENIED` (Win32 error 5) via `usbip2_filter.sys`'s `IRP_MJ_CREATE` dispatch filter.

---

### Test Case 11: Storage Volume Drive Letter & DACL Access Isolation
**Goal:** Verify that USB mass storage devices (and USB CD-ROMs / unpartitioned disks) have their drive letters redirected to the owner's session and that foreign sessions (including Administrators) are denied data read/write access.

> [!NOTE]
> **No Elevation Required:** Standard (non-admin) users can run step 1 directly. `usbip2_ude.sys` handles `\GLOBAL??\X:` unlinking and in-memory kernel DACL hardening in kernel mode (automatically upon `GUID_DEVINTERFACE_VOLUME`, `GUID_DEVINTERFACE_DISK`, and `GUID_DEVINTERFACE_CDROM` PnP arrival and via the owner-gated `ISOLATE_PORT_VOLUME` IOCTL after verifying device ownership via `DEVPKEY_Device_Parent` / `usb_pdo`), while `libusbip` creates the session-local `X:` mapping inside `\Sessions\<Id>\DosDevices\<LogonId>\`.
>
> **Kernel-Only In-Memory DACLs (All Filesystems):** Both `\Device\HarddiskVolumeN` and the underlying `GUID_DEVINTERFACE_DISK` / `GUID_DEVINTERFACE_CDROM` device objects are hardened in memory via `ObOpenObjectByPointer` (`IopSetDeviceSecurityDescriptors`) across NTFS, FAT32, exFAT, raw/unpartitioned disks, and CD-ROMs without ever mutating on-disk NTFS ACLs.

1. In **Session A (User A)**, attach a USB flash drive with `-i session`:
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i session
   ```
   **Output:**
   ```text
   successfully attached to port 1
   storage volume E: isolated to current session (DACL restricted)
   ```
2. **Drive Letter Visibility Check**:
   - In **Session A**, open File Explorer or run `dir E:\`.
   - **Expected:** Drive `E:` exists, directories/files can be read and written normally.
   - In **Session B (User B or Administrator)**, open File Explorer or run `dir E:\`.
   - **Expected:** Drive `E:` does not exist in `This PC`, and `dir E:\` returns `The system cannot find the drive specified.`
3. **Direct Volume & Raw Disk Access Check**:
   - In **Session B**, as an elevated **Administrator**, attempt to inspect or open the raw volume `\\.\HarddiskVolumeX` or physical disk `\\.\PhysicalDriveN`:
     ```cmd
     dir \\.\HarddiskVolumeX
     ```
   - **Expected:** Fails with `Access is denied.` (in-memory kernel DACL grants access strictly to `SYSTEM`, User A's User SID, and Session A's Logon SID; foreign users and foreign Administrators are omitted).
4. In **Session A (User A)**, detach the device:
   ```cmd
   usbip detach -p 1
   ```
   **Expected:** Drive `E:` session mapping is cleanly removed.

---

### Test Case 12: User-Based Device Isolation (`-i user`) Across Accounts, HID Rules, & Reconnects
**Goal:** Verify that a device attached with `-i user` is bound strictly to the owner's Windows User SID (`TokenUser`), denies USB HID system input PDOs, blocks foreign users and foreign administrators, and persists across RDP disconnect/reconnect cycles where `SessionId` may change.

1. **User A (Alice)** attaches a USB storage device with `-i user` (standard user, no elevation required; an Administrator can also attach on Alice's behalf with `-i user -u Alice`):
   ```cmd
   usbip attach -r <server_ip> -b 1-1 -i user
   ```
   **Output:**
   ```text
   successfully attached to port 1
   storage volume E: isolated to current session (DACL restricted)
   ```
2. **User B (Bob)** checks device list:
   ```cmd
   usbip port
   ```
   **Expected:** Port 1 is hidden from Bob's list.
3. **User B (Bob)** attempts to detach Alice's device:
   ```cmd
   usbip detach -p 1
   ```
   **Expected Output:**
   ```text
   usbip: error: Access is denied.
   ```
4. **User B (Bob)** attempts to access drive `E:\`:
   ```cmd
   dir E:\
   ```
   **Expected:** `The system cannot find the drive specified.`
5. **Foreign Administrator** attempts to open the device PDO, `USB\ROOT_HUB30` port IOCTLs (e.g., `USBView`), `ISOLATE_PORT_VOLUME`, or the raw volume:
   - `usbip2_filter.sys` (`IRP_MJ_CREATE` / `IRP_MJ_DEVICE_CONTROL`) and kernel volume/disk DACLs validate caller SID against Alice's SID.
   - **Expected:** Access fails with `STATUS_ACCESS_DENIED` (`Access is denied.`).
6. **HID System Input Denial Check (`-i user`)**:
   - Attach a USB keyboard or mouse with `-i user`.
   - **Expected:** `usbip2_filter.sys` denies start (`STATUS_ACCESS_DENIED`) on `\Driver\HidUsb` system input PDOs (`HID_DEVICE_SYSTEM_KEYBOARD` / `MOUSE` / digitizer) so `win32kbase.sys` cannot route input across console users (use `-i session` for keyboards/mice; non-system HID collections like FIDO2/U2F succeed).
7. **Alice disconnects and reconnects** (session reconnect where RDP may assign a new `SessionId`):
   - Alice runs `usbip port -v` (or launches `wusbip`).
   - **Expected:** Port 1 remains listed and operational for Alice, and session drive letter `E:` is mapped in Alice's new session because ownership is bound to Alice's immutable User SID rather than ephemeral `SessionId`.
8. **User A (Alice)** detaches the device:
   ```cmd
   usbip detach -p 1
   ```
   **Expected Output:**
   ```text
   port 1 is successfully detached
   ```

---

### Test Case 13: Automatic Session Logoff Cleanup
**Goal:** Verify that logging off an interactive session automatically cancels its pending attach retries and detaches `isolation::session` devices without affecting `isolation::user` or `isolation::none` devices.

1. In **Session A (User A)**, attach Device 1 with `-i session` and Device 2 with `-i user` (plus optionally start an unreachable attach retry with `-i session`).
2. **User A** signs out (log off, **not** just RDP disconnect).
3. From an **Administrator** prompt:
   ```cmd
   usbip port
   ```
   **Expected:**
   - Device 1 (`-i session`) and any `-i session` attach retries are automatically detached/stopped by `IoRegisterContainerNotification`.
   - Device 2 (`-i user`) remains attached and protected until User A logs back in or an Administrator detaches it.

---

### Test Case 14: Boot-Time Persistent `-i user` & Auto-Reattach on TCP Drop
**Goal:** Verify that boot-time persistent `-i user` devices attach cleanly at driver start without `\GLOBAL??\X:` leakage, and that TCP/IP connection drop auto-reattaches preserve ownership, DACLs, and drive letters.

1. Attach a USB storage device with `-i user` and stash as Administrator (`usbip port -s`). Test with both default `ReattachMaxAttempts` and `ReattachMaxAttempts = 0`.
2. Reboot Windows, verify the device attaches immediately once `USB\ROOT_HUB30` starts (check `usbip port` as Administrator before user logon: no `\GLOBAL??\X:`, volume/disk DACLs restricted to `SYSTEM` + owner SID).
3. Log in as the owning user and run `usbip port -v` (or launch `wusbip`):
   **Expected:** Session drive letter `E:` is mapped cleanly in the owner's session.
4. Simulate a TCP/IP connection drop (briefly stop/restart `usbipd` on the Linux host) and wait for auto-reattach (30s):
   **Expected:** After reattach, the device preserves its `-i user` owner, volume/disk DACL protection, and reclaims the same drive letter (`E:`) without leaking `F:`, `G:`... across reconnects.

---

### Test Case 15: `isolation=none` Regression Parity & `MaxPortsPerUser` Quota
**Goal:** Verify `isolation=none` preserves pre-isolation behavior (including alongside another port that is isolated) and that `MaxPortsPerUser` limits non-admin port claims.

1. With an isolated port active in another session (`-i session`), attach composite/HID/storage devices in Session B using `-i none` as a standard user.
   - Verify composite HID keyboard/mouse sub-opens work cleanly (`FILE_DEVICE_SECURE_OPEN` restored, child `is_function()` FiDOs skipped), `usbip port` shows controller info, and host local drives/VHDs incur zero interference.
   - Run `usbip detach -a` as a non-admin and verify it does **not** cancel unrelated `isolation=none` background attach retries.
2. As a non-admin user, attach devices until reaching `MaxPortsPerUser` (default `8`):
   - **Expected:** The 9th simultaneous attach (across `-i none`/`session`/`user`) fails with `STATUS_QUOTA_EXCEEDED`, while an Administrator is exempt.

---

## 4. Test Matrix Summary

| Test Case | Actor / Context | Action | Target Port / Device | Expected Outcome | Security Contract |
|---|---|---|---|---|---|
| **1. Shared Baseline** | User A | `attach -i none` | Port 1 | Visible to all sessions | Backward compatibility |
| | User B | `detach -p 1` | Port 1 | Detach succeeds | Unisolated devices are shared |
| **2. Isolated Visibility** | User A | `attach -i session` | Port 1 | Visible in Session A only | Cross-session privacy |
| | User B | `port` | Port 1 | Empty (hidden) | Information disclosure prevention |
| | User B | `attach -i session` | Port 2 | Visible in Session B only | Bidirectional isolation |
| | User A | `port` | Port 2 | Port 1 only (Port 2 hidden) | Isolation maintained |
| **3. Unauthorized Detach** | User B | `detach -p 1` | User A's Port 1 | `Access is denied` (5) | Cross-session control blocked |
| | User A | `port` | Port 1 | Device intact & functional | Device integrity preserved |
| | User A | `detach -p 2` | User B's Port 2 | `Access is denied` (5) | Symmetric protection |
| **4. Scoped Mass Detach** | User A | `detach -a` | All ports | Detaches Port 1 only | Scoped to caller's session |
| | User B | `port` | Port 2 | Port 2 intact & active | Other sessions' devices protected |
| **5. Cancel Attempts** | User B | `attach -X` | Active retries | Cancels 0 attempts | Cannot cancel another session's retries |
| | User A | `attach -X` | Active retries | Cancels User A's retries | Caller controls own retries |
| **6. Registry Protection** | Standard User | `port -s` | Persistent state | `Access is denied` (5) | Unprivileged `HKLM` write blocked |
| | Administrator | `port -s` | `-i user` device | Succeeds (`session` rejected) | Privileged configuration allowed |
| | User B | `list -s` | User A's persistent entry | Hidden from User B | Per-user persistent read filtering |
| **7. Admin Override** | Administrator | `port` | All ports | Lists all sessions' devices | Global administrative visibility |
| | Administrator | `detach -p 1` | User A's Port 1 | Detach succeeds | Recovery of orphaned devices |
| **8. Device Handoff** | User B | `attach -i session` | Port 1 | Sits in Session B | Seamless transfer of ownership |
| | User A | `detach -p 1` | Port 1 | `Access is denied` (5) | Previous owner loses control |
| **9. Event Filtering** | Subscribers | Attach/detach | Event stream | Events sent to owner only | No cross-session event leakage |
| **10. Devnode & IRP Gate** | User B | `devmgmt.msc` / `CreateFile` | User A's Device | Hidden in devmgmt; `CreateFile` returns `Access is denied` | PnP and IRP isolation |
| **11. Storage Plane Isolation** | User B / Admin B | Explorer / `dir E:\` / `PhysicalDriveN` | User A's USB Drive | Drive letter missing; volume/disk returns `Access is denied` | Storage volume, disk, & DACL isolation |
| **12. User-Based Isolation** | User B / Admin B | `port`, `detach`, `CreateFile`, `USBView` | User A's `-i user` Device | Hidden in `port`; data & port IOCTLs return `Access is denied`; HID kbd/mouse denied | SID-based device isolation |
| **13. Logoff Cleanup** | User A | Sign out | `-i session` vs `-i user` | `-i session` auto-detaches; `-i user` stays attached | No session-ID recycling leak |
| **14. Persistent & Auto-Reattach** | System / Owner | Reboot & TCP drop | Stashed `-i user` Drive | Attaches on boot without `\GLOBAL??\X:`; reclaims `E:` on reconnect | Fail-closed persistent & reattach |
| **15. `none` Parity & Quota** | Standard User | `-i none` attach / `detach -a` / 9th port | Shared devices | Composite/HID work; `detach -a` spares `none` retries; 9th port denied | Backward parity + quota |

---

## 5. Diagnostics & Troubleshooting

### 5.1 Verifying Process Session IDs
To verify which session ID a process is running in:
```powershell
(Get-Process -Id $PID).SessionId
```
To check token privileges (confirming standard user vs. administrator):
```cmd
whoami /priv
whoami /groups
```

### 5.2 Enabling Real-Time Driver Tracing (ETW / WPP)
`usbip2_ude.sys` logs detailed session and security checks via WPP Software Tracing.

1. Start tracing in an elevated prompt using `tracelog`:
   ```cmd
   tracelog -start USBIP -guid #0cb7883d-3df7-4b72-a6fc-6e93bcff6b14 -flags 0x7fffffff -level 5 -rt
   ```
2. Format and view traces in real time:
   ```cmd
   tracefmt -display -rt USBIP
   ```
3. Look for trace messages containing:
   - `get_requestor_session_id`
   - `session <N>, admin <bool>`
   - `STATUS_ACCESS_DENIED`
4. Stop tracing:
   ```cmd
   tracelog -stop USBIP
   ```

### 5.3 Common Issues
- **`usbip: error: Access is denied` on `detach`**:
  Expected behavior when attempting to detach a device owned by another session. If unexpected, verify that the caller's session ID matches the attaching session ID using `(Get-Process -Id $PID).SessionId`.
- **`usbip: error: Device busy (already exported)` on server**:
  Benign race condition with Linux `usbipd` when reattaching immediately. Run `usbip port` on the client to confirm whether the device enumerated.
- **USB HID keyboard/mouse fails to start under `-i user`**:
  Expected behavior: `usbip2_filter.sys` denies start (`STATUS_ACCESS_DENIED`) on `\Driver\HidUsb` system input PDOs in `-i user` mode because `win32kbase.sys` reads them globally in kernel mode. Attach keyboards, mice, and digitizers with `-i session` instead.
- **Orphaned devices after user logoff or disconnect**:
  `isolation::session` devices automatically detach on user logoff via `IoRegisterContainerNotification`. Disconnected (non-logged-off) RDS sessions and `isolation::user` devices remain attached and can be freed from an elevated Administrator prompt using `usbip detach -p <port>`.
