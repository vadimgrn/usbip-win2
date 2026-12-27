/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <sal.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace usbip
{

/**
 * Resolves a volume path — either a Win32 volume GUID path (`\\?\Volume{guid}\`)
 * or a `GUID_DEVINTERFACE_VOLUME` device interface symbolic link (`\\?\STORAGE#Volume#...`)
 * — to its target NT device path (e.g. \Device\HarddiskVolumeN) via QueryDosDevice.
 * Returns std::nullopt on failure (logged to debug output).
 */
std::optional<std::wstring> resolve_volume_device(_In_ std::wstring_view vol_guid_path);

/**
 * Defines a session-local DosDevices drive letter for `nt_device`.
 * If `drive_letter` is already occupied by a live non-removable target,
 * selects a free letter (or reclaims a stale removable symlink) and updates `drive_letter`.
 */
bool define_session_drive_letter(_Inout_ wchar_t &drive_letter, _In_ const std::wstring &nt_device);

/**
 * Removes all drive letters in the caller's DosDevices namespace targeting `nt_device`.
 */
void remove_volume_drive_letters(_In_ const std::wstring &nt_device);

/**
 * Removes all drive letters in the caller's DosDevices namespace targeting any device in `nt_devices`.
 */
void remove_volumes_drive_letters(_In_ const std::vector<std::wstring> &nt_devices);

} // namespace usbip
