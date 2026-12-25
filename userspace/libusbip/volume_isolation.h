/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include "dllspec.h"

#include <sal.h>

#include <string>
#include <vector>
#include <optional>

#if __cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L)
  #include <stop_token>
#endif

using HANDLE = void*; // windows.h

namespace usbip
{

struct isolated_volume
{
        std::wstring nt_device; ///< NT device namespace path for the volume (e.g. \Device\HarddiskVolumeN)
        wchar_t drive_letter{}; ///< drive letter in caller's session DosDevices, or L'\0' if unassigned/failed
};

/**
 * Discovers and isolates storage volumes associated with a USB port.
 * Moves the drive letter from \GLOBAL?? to the caller's session DosDevices,
 * and sets the volume DACL so only SYSTEM and current session's logon SID have access.
 *
 * @param dev handle of the driver device opened for serialized (non-overlapped) I/O
 * @param port roothub port number (1-based)
 * @param timeout_ms time to wait for volume arrival in milliseconds
 * @param cancel_event optional manual-reset event handle to cancel the volume isolation early
 *        (use create_cancel_event() to create it)
 * @return list of isolated volumes, call GetLastError() if std::nullopt is returned
 *         (if DACL hardening fails on any volume, mapped drive letters are cleaned up
 *         and std::nullopt is returned; WAIT_TIMEOUT means no storage volumes arrived
 *         within timeout_ms)
 *
 * @note When to call:
 *       - Safe to call unconditionally after vhci::attach() succeeds with a valid port number (port > 0).
 *       - Immediately returns an empty vector if the port is not isolated for the calling
 *         session/user (e.g. isolation::none, or isolation::session/isolation::user owned by
 *         another session/user), is detached, or is already known to be non-storage.
 *       - Intended for storage class devices (e.g. flash drives, external disks). Non-storage
 *         devices quickly bail out once their USB descriptors are inspected.
 *       - In GUI or interactive applications, run on a background worker thread with a cancel
 *         event or stop_token so the UI remains responsive during asynchronous PnP enumeration.
 *       - Privileged isolation (removing the global mount point from \GLOBAL?? and hardening
 *         the volume and disk device DACLs) is performed in kernel mode by the VHCI
 *         driver (alongside automatic volume arrival DACL hardening via PnP notifications).
 *         Standard non-admin users therefore obtain full isolation without elevation, while
 *         this function maps the session-local drive letter in the caller's interactive session.
 *
 * @see create_cancel_event
 * @see vhci::attach
 */
USBIP_API std::optional<std::vector<isolated_volume>> isolate_port_volumes(
        _In_ HANDLE dev,
        _In_ int port,
        _In_ unsigned long timeout_ms = 4000,
        _In_opt_ HANDLE cancel_event = HANDLE{});


#if __cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L)

/**
 * Discovers and isolates storage volumes associated with a USB port.
 *
 * @param dev handle of the driver device opened for serialized (non-overlapped) I/O
 * @param port roothub port number (1-based)
 * @param timeout_ms time to wait for volume arrival in milliseconds
 * @param stoken stop token to cancel the volume isolation early
 * @return list of isolated volumes, call GetLastError() if std::nullopt is returned
 *         (if DACL hardening fails on any volume, mapped drive letters are cleaned up
 *         and std::nullopt is returned; WAIT_TIMEOUT means no storage volumes arrived
 *         within timeout_ms)
 *
 * @note When to call:
 *       - Safe to call unconditionally after vhci::attach() succeeds with a valid port number (port > 0);
 *         returns an empty vector immediately if the port is not isolated for the calling session/user,
 *         is detached, or is non-storage.
 *       - Run on a background worker thread; the stop_token allows the caller to abort the wait.
 * @see vhci::attach
 */
USBIP_API std::optional<std::vector<isolated_volume>> isolate_port_volumes(
        _In_ HANDLE dev, _In_ int port, _In_ unsigned long timeout_ms, _In_ std::stop_token stoken);

#endif // __cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L)

/**
 * Removes cached session-local drive letters previously mapped by isolate_port_volumes().
 * Safe to call after surprise removal or TCP/IP disconnect when the PnP devnode is gone.
 */
USBIP_API void cleanup_isolated_volumes(_In_ const std::vector<isolated_volume> &volumes);

} // namespace usbip
