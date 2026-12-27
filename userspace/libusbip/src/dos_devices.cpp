/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "dos_devices.h"
#include "../volume_isolation.h"
#include "../win_handle.h"

#include "output.h"
#include "strconv.h"

#include <windows.h>

#include <iterator>
#include <mutex>

namespace
{

using namespace usbip;

/*
 * Leaf lock synchronizing drive-letter lookup, definition, and removal within the process
 */
std::mutex g_drive_letter_mtx;

constexpr bool is_drive_letter(_In_ wchar_t ch) noexcept
{
        return (ch >= L'A' && ch <= L'Z') ||
               (ch >= L'a' && ch <= L'z');
}

/*
 * Win32 volume GUID paths can arrive in several valid formats:
 * - `\\?\Volume{guid}\` from FindFirstVolume/GetVolumeNameForVolumeMountPoint
 * - `\\?\Volume{guid}` device interface paths without trailing slash
 * - `\\.\Volume{guid}`
 * - `\??\Volume{guid}`
 * - `Volume{guid}\`
 * - `Volume{guid}`
 *
 * The purpose of the function is to convert all of these variations into the single
 * canonical representation expected QueryDosDevice (which rejects `\\?\`, `\\.\`, `\??\` and trailing `\`).
 *
 * @param path volume GUID path
 */
auto to_dos_device_name(_In_ std::wstring_view path) noexcept
{
        for (auto prefix : { LR"(\\?\)", LR"(\\.\)", LR"(\??\)" }) {
                if (path.starts_with(prefix)) {
                        path.remove_prefix(std::char_traits<wchar_t>::length(prefix));
                        break;
                }
        }

        while (path.ends_with(L'\\')) {
                path.remove_suffix(1);
        }

        return path;
}

/*
 * Checks whether the given drive letter (e.g. "E:") is currently mapped to the specified
 * NT device path (e.g. \Device\HarddiskVolumeN). Unassigned or non-existent drive letters
 * fail QueryDosDevice and return false.
 *
 * QueryDosDevice returns a multi-string of all active/shadowed targets;
 * even if both session DosDevices and \GLOBAL?? map \Device\HarddiskVolumeN,
 * their combined length (~52 chars) fits well within MAX_PATH.
 *
 * NOTE on string comparison:
 * 1. Why <filesystem> (std::filesystem::path) is NOT used:
 *    - std::filesystem::path is designed for Win32 filesystem paths, whereas NT device targets
 *      (like \Device\HarddiskVolumeN) are Object Manager namespace symlink targets, not file paths.
 *    - Constructing std::filesystem::path(target) on every iteration of the drive letter loop
 *      ('A' through 'Z') incurs unnecessary heap allocations and redundant path decomposition/parsing.
 * 2. Why equal_ordinal is OK (and preferred):
 *    - Microsoft explicitly recommends CompareStringOrdinal (wrapped by usbip::equal_ordinal) for
 *      system object names, NT device paths, and internal identifiers because it performs exact,
 *      non-linguistic, binary-level case-insensitive comparisons without locale overhead or risk of
 *      linguistic distortion.
 *    - Both `target` (from QueryDosDevice) and `nt_device` are canonical NT device paths
 *      (e.g. \Device\HarddiskVolumeN) with matching forward/backward slash normalization, so ordinal
 *      case-insensitive matching is exact, correct, and zero-allocation.
 *
 * @param drive Drive letter device name in "X:" format
 * @param nt_device Target NT device path to match against QueryDosDevice results
 * @return true if the active target of `drive` matches `nt_device`
 */
bool is_drive_target(_In_ const wchar_t *drive, _In_ std::wstring_view nt_device) noexcept
{
        wchar_t target[MAX_PATH];

        return QueryDosDevice(drive, target, std::size(target)) &&
               equal_ordinal(target, nt_device, true);
}

bool remove_drive_letter(_In_ const wchar_t *drive, _In_ const wchar_t *nt_device) noexcept
{
        constexpr DWORD flags = DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE | DDD_RAW_TARGET_PATH;

        if (!DefineDosDevice(flags, drive, nt_device)) {
                auto err = GetLastError();
                libusbip::output(L"DefineDosDevice(remove '{}' -> '{}') error {}", drive, nt_device, err);
                return false;
        }

        return true;
}

bool is_drive_occupied(_In_ const wchar_t *drive) noexcept
{
        wchar_t target[MAX_PATH];

        return QueryDosDevice(drive, target, std::size(target)) ||
               GetLastError() != ERROR_FILE_NOT_FOUND;
}

bool is_removable_hdd(_In_ std::wstring_view target) noexcept
{
        constexpr std::wstring_view prefix = LR"(\Device\HarddiskVolume)";

        return target.size() > prefix.size() &&
               equal_ordinal(target.substr(0, prefix.size()), prefix, true);
}

bool is_removable_cdrom(_In_ std::wstring_view target) noexcept
{
        constexpr std::wstring_view prefix = LR"(\Device\CdRom)";

        return target.size() > prefix.size() &&
               equal_ordinal(target.substr(0, prefix.size()), prefix, true);
}

bool is_removable_volume_target(_In_ std::wstring_view target) noexcept
{
        return is_removable_hdd(target) || is_removable_cdrom(target);
}

bool try_cleanup_stale_drive(_In_ const wchar_t *drive) noexcept
{
        wchar_t target[MAX_PATH];
        if (!QueryDosDevice(drive, target, std::size(target))) {
                return GetLastError() == ERROR_FILE_NOT_FOUND;
        }

        if (!is_removable_volume_target(target)) {
                return false;
        }

        const wchar_t path[] { L'\\', L'\\', L'.', L'\\', *drive, L':', L'\0' };

        Handle h(CreateFile(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr));

        if (h) {
                return false;
        }

        switch (GetLastError()) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_DEV_NOT_EXIST:
                remove_drive_letter(drive, target);
                return !is_drive_occupied(drive);
        }

        return false;
}

wchar_t find_free_drive_letter() noexcept
{
        const auto mask = GetLogicalDrives();

        for (auto ch = L'D'; ch <= L'Z'; ++ch) {

                if (mask & (1UL << (ch - L'A'))) {
                        continue;
                }

                if (const wchar_t drive[] { ch, L':', L'\0' };
                    !is_drive_occupied(drive)) {
                        return ch;
                }
        }

        for (auto ch = L'D'; ch <= L'Z'; ++ch) {
                if (const wchar_t drive[] { ch, L':', L'\0' };
                    try_cleanup_stale_drive(drive)) {
                        return ch;
                }
        }

        return L'\0';
}

wchar_t find_existing_drive_letter(_In_ std::wstring_view nt_device) noexcept
{
        for (auto ch = L'A'; ch <= L'Z'; ++ch) {
                if (const wchar_t drive[] { ch, L':', L'\0' };
                    is_drive_target(drive, nt_device)) {
                        return ch;
                }
        }

        return L'\0';
}

} // namespace


/*
 * Volume paths resolve to a single NT target (\Device\HarddiskVolumeN, ~25 chars),
 * so MAX_PATH easily fits the multi-string result.
 *
 * @param vol_guid_path volume GUID path or GUID_DEVINTERFACE_VOLUME symbolic link
 * @see to_dos_device_name
 */
std::optional<std::wstring> usbip::resolve_volume_device(_In_ std::wstring_view vol_guid_path)
{
        std::wstring name(to_dos_device_name(vol_guid_path));

        if (wchar_t target[MAX_PATH];
            QueryDosDevice(name.c_str(), target, std::size(target))) {
                return target;
        }

        auto err = GetLastError();
        libusbip::output(L"QueryDosDevice('{}') error {}", name, err);
        return std::nullopt;
}

bool usbip::define_session_drive_letter(_Inout_ wchar_t &drive_letter, _In_ const std::wstring &nt_device)
{
        if (!is_drive_letter(drive_letter) || nt_device.empty()) {
                return false;
        }

        std::scoped_lock lck(g_drive_letter_mtx);

        wchar_t drive[] { drive_letter, L':', L'\0' };

        if (is_drive_target(drive, nt_device)) {
                return true;
        }

        if (auto letter = find_existing_drive_letter(nt_device)) {
                drive_letter = letter;
                return true;
        }

        if (is_drive_occupied(drive) && !try_cleanup_stale_drive(drive)) {

                auto free_letter = find_free_drive_letter();
                if (!free_letter) {
                        libusbip::output(L"Drive '{}' is in use and no free drive letter is available for '{}'",
                                         drive, nt_device);
                        return false;
                }

                libusbip::output(L"Drive '{}' is in use; using '{}:' for '{}'", drive, free_letter, nt_device);

                drive_letter = free_letter;
                *drive = free_letter;
        }

        if (!DefineDosDevice(DDD_RAW_TARGET_PATH, drive, nt_device.c_str())) {
                auto err = GetLastError();
                libusbip::output(L"DefineDosDevice('{}' -> '{}') error {}", drive, nt_device, err);
                return false;
        }

        return true;
}

void usbip::remove_volume_drive_letters(_In_ const std::wstring &nt_device)
{
        if (nt_device.empty()) {
                return;
        }

        std::scoped_lock lck(g_drive_letter_mtx);

        for (auto ch = L'A'; ch <= L'Z'; ++ch) {
                const wchar_t drive[] { ch, L':', L'\0' };

                while (is_drive_target(drive, nt_device)) {
                        if (!remove_drive_letter(drive, nt_device.c_str())) {
                                break;
                        }
                }
        }
}

void usbip::remove_volumes_drive_letters(_In_ const std::vector<std::wstring> &nt_devices)
{
        for (auto &nt_device: nt_devices) {
                remove_volume_drive_letters(nt_device);
        }
}

void usbip::cleanup_isolated_volumes(_In_ const std::vector<isolated_volume> &volumes)
{
        std::scoped_lock lck(g_drive_letter_mtx);

        for (auto &v: volumes) {
                if (is_drive_letter(v.drive_letter) && !v.nt_device.empty()) {
                        const wchar_t drive[] { v.drive_letter, L':', L'\0' };
                        remove_drive_letter(drive, v.nt_device.c_str());
                }
        }
}
