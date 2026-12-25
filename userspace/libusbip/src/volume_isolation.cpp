/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "volume_isolation.h"
#include "../vhci.h"

#include "output.h"
#include "setupapi.h"
#include "stop_event.h"

#include <usbip/vhci.h>
#include <resources/messages.h>

#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <strsafe.h>

#include <thread>
#include <algorithm>
#include <mutex>

namespace
{

using namespace usbip;
static_assert(max_device_id_len == MAX_DEVICE_ID_LEN);

// Leaf lock synchronizing drive-letter lookup, definition, and removal within the process.
std::mutex g_drive_letter_mtx;

constexpr bool is_drive_letter(_In_ wchar_t ch) noexcept
{
        return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
}

constexpr DWORD win32_from_hresult(_In_ HRESULT hr) noexcept
{
        if (SUCCEEDED(hr)) {
                return ERROR_SUCCESS;
        }

        if (auto code = HRESULT_CODE(hr); code && HRESULT_FACILITY(hr) == FACILITY_WIN32) {
                return code;
        }

        return ERROR_CAN_NOT_COMPLETE;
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
 * Resolves a volume path — either a Win32 volume GUID path (`\\?\Volume{guid}\`)
 * or a `GUID_DEVINTERFACE_VOLUME` device interface symbolic link (`\\?\STORAGE#Volume#...`)
 * — to its target NT device path (e.g. \Device\HarddiskVolumeN) via QueryDosDevice.
 * Returns std::nullopt on failure (logged to debug output); callers skip unresolvable
 * volumes as non-viable candidates during discovery without requiring error codes.
 *
 * Volume paths resolve to a single NT target (\Device\HarddiskVolumeN, ~25 chars),
 * so MAX_PATH easily fits the multi-string result.
 *
 * @param vol_guid_path volume GUID path or GUID_DEVINTERFACE_VOLUME symbolic link
 * @see to_dos_device_name
 */
std::optional<std::wstring> resolve_volume_device(_In_ std::wstring_view vol_guid_path)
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

/*
 * Waits for the specified duration or until cancel_event is signaled.
 * @return ERROR_SUCCESS if the sleep timed out, ERROR_CANCELLED if signaled,
 *         or a Win32 error code on failure.
 */
DWORD sleep_or_cancel(_In_ DWORD ms, _In_opt_ HANDLE cancel_event) noexcept
{
        if (!cancel_event) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                return ERROR_SUCCESS;
        }

        switch (WaitForSingleObject(cancel_event, ms)) {
        case WAIT_TIMEOUT:
                return ERROR_SUCCESS;
        case WAIT_OBJECT_0:
                return ERROR_CANCELLED;
        case WAIT_FAILED:
                return GetLastError();
        default:
                return ERROR_INVALID_HANDLE;
        }
}

DWORD remaining_sleep_ms(
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_ std::chrono::steady_clock::time_point now,
        _In_ DWORD max_ms) noexcept
{
        auto rem = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
        return rem <= 0 ? 0 : static_cast<DWORD>(std::min<long long>(rem, max_ms));
}

/*
 * Repeatedly invokes `probe()` until it returns a ready result (non-nullopt) or error,
 * `cancel_event` is signaled (ERROR_CANCELLED), or `deadline` expires (WAIT_TIMEOUT).
 */
template<typename Fn>
auto poll_until(
        _In_ Fn &&probe,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_ DWORD interval_ms,
        _In_opt_ HANDLE cancel_event)
        -> std::expected<typename std::invoke_result_t<Fn&>::value_type::value_type, DWORD>
{
        for (;;) {
                if (auto err = check_cancelled(cancel_event)) {
                        return std::unexpected(err);
                }

                auto res = probe();
                if (!res) {
                        return std::unexpected(res.error());
                }

                if (auto &r = *res) {
                        return std::move(*r);
                }

                auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                        return std::unexpected(WAIT_TIMEOUT);
                }

                if (auto ms = remaining_sleep_ms(deadline, now, interval_ms);
                    auto err = sleep_or_cancel(ms, cancel_event)) {
                        return std::unexpected(err);
                }
        }
}

/*
 * Retrieves the DEVINST handle of our VHCI USB host controller.
 * Returns USBIP_ERROR_VHCI_NOT_FOUND if the controller is not present.
 */
std::expected<DEVINST, DWORD> get_vhci_devinst()
{
        hdevinfo di(SetupDiGetClassDevs(&vhci::GUID_DEVINTERFACE_USBIP_VHCI, nullptr, nullptr,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));

        if (!di) {
                auto err = GetLastError();
                libusbip::output("SetupDiGetClassDevs(GUID_DEVINTERFACE_USBIP_VHCI) error {}", err);
                return std::unexpected(err);
        }

        if (SP_DEVINFO_DATA dd{ .cbSize = sizeof(dd) };
            SetupDiEnumDeviceInfo(di.get(), 0, &dd)) {
                return dd.DevInst;
        }

        auto err = GetLastError();
        if (err == ERROR_NO_MORE_ITEMS) {
                err = USBIP_ERROR_VHCI_NOT_FOUND;
        }

        libusbip::output("SetupDiEnumDeviceInfo(GUID_DEVINTERFACE_USBIP_VHCI) error {}", err);
        return std::unexpected(err);
}

/*
 * Retrieves the 1-based USB hub port number (DEVPKEY_Device_Address) of a devnode.
 * Returns 0 if the property is missing, uncommitted, or invalid.
 */
int get_device_address(_In_ DEVINST devinst) noexcept
{
        if (!devinst) {
                return 0;
        }

        DEVPROPTYPE typ{};
        ULONG port{};
        ULONG len = sizeof(port);

        auto ret = CM_Get_DevNode_Property(devinst, &DEVPKEY_Device_Address, &typ,
                                           reinterpret_cast<BYTE*>(&port), &len, 0);

        return ret == CR_SUCCESS && typ == DEVPROP_TYPE_UINT32 && len == sizeof(port) ?
               static_cast<int>(port) : 0;
}

/*
 * Traverses the devnode hierarchy from the disk up to the host controller.
 * Returns the 1-based USB hub port number (DEVPKEY_Device_Address) of the disk
 * ONLY if the disk is connected to our VHCI host controller devnode.
 *
 * Returns 0 if the disk is not on our USB port, or if properties are not yet available.
 * Non-USB disks (NVMe, SATA, etc.) and USB disks on other (physical or foreign virtual)
 * hubs fail ancestry verification.
 * For our virtual USB device, failure can occur transiently during PnP arrival before properties
 * are committed (or upon surprise removal); returning 0 allows the caller's polling loop to retry.
 *
 * @param disk_devinst Devnode instance handle of the disk
 * @param vhci_devinst Devnode instance handle of our VHCI controller
 * @return 1-based USB port number on our hub, or 0 on failure/unrelated disk
 */
auto get_disk_port_number(_In_ DEVINST disk_devinst, _In_ DEVINST vhci_devinst) noexcept
{
        for (DEVINST cur = disk_devinst, child{}, parent;
             CM_Get_Parent(&parent, cur, 0) == CR_SUCCESS; cur = parent) {

                if (parent == vhci_devinst) {
                        return get_device_address(child);
                }

                child = cur;
        }

        return 0;
}

/*
 * Retrieves the device interface path for an enumerated device interface.
 * Returns std::nullopt on failure (logged to debug output) to allow enumeration loops
 * to skip transient or inaccessible interfaces without aborting the discovery scan.
 */
std::optional<std::wstring> get_device_interface_path(_In_ HDEVINFO di, _In_ SP_DEVICE_INTERFACE_DATA &idata)
{
        DWORD req_sz{};
        if (SetupDiGetDeviceInterfaceDetail(di, &idata, nullptr, 0, &req_sz, nullptr)) {
                assert(!"SetupDiGetDeviceInterfaceDetail");
                return std::nullopt;
        }

        if (auto err = GetLastError(); err != ERROR_INSUFFICIENT_BUFFER) {
                libusbip::output("SetupDiGetDeviceInterfaceDetail error {}", err);
                return std::nullopt;
        }

        SP_DEVICE_INTERFACE_DETAIL_DATA *detail;

        if (req_sz < sizeof(*detail)) {
                return std::nullopt;
        }

        auto buf = std::make_unique_for_overwrite<BYTE[]>(req_sz);

        detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA*>(buf.get());
        detail->cbSize = sizeof(*detail);

        if (!SetupDiGetDeviceInterfaceDetail(di, &idata, detail, req_sz, nullptr, nullptr)) {
                auto err = GetLastError();
                libusbip::output("SetupDiGetDeviceInterfaceDetail error {}", err);
                return std::nullopt;
        }

        return detail->DevicePath;
}

std::optional<STORAGE_DEVICE_NUMBER> query_storage_device_number(_In_ HANDLE dev) noexcept
{
        STORAGE_DEVICE_NUMBER sdn{};
        DWORD bytes_returned; // must be set if the last arg is NULL

        if (!DeviceIoControl(dev, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &sdn, sizeof(sdn), &bytes_returned, nullptr)) {
                auto err = GetLastError();
                libusbip::output("DeviceIoControl(IOCTL_STORAGE_GET_DEVICE_NUMBER) error {}", err);
                return std::nullopt;
        }

        if (bytes_returned < sizeof(sdn)) {
                libusbip::output("DeviceIoControl(IOCTL_STORAGE_GET_DEVICE_NUMBER) returned {} bytes (expected {})",
                                  bytes_returned, sizeof(sdn));

                return std::nullopt;
        }

        return sdn;
}

/*
 * Opens a disk device interface and queries its physical disk number via IOCTL_STORAGE_GET_DEVICE_NUMBER.
 * Returns std::nullopt on failure (logged to debug output) to indicate the disk number could not be
 * determined, allowing callers to skip non-queryable disks without halting enumeration.
 */
std::optional<DWORD> get_storage_device_number(_In_ const std::wstring &device_path)
{
        Handle disk(CreateFile(device_path.c_str(), 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr));

        if (!disk) {
                auto err = GetLastError();
                libusbip::output(L"CreateFile('{}') error {}", device_path, err);
                return std::nullopt;
        }

        if (auto sdn = query_storage_device_number(disk.get())) {
                return sdn->DeviceNumber;
        }

        return std::nullopt;
}

std::optional<DWORD> get_iface_device_number(_In_ HDEVINFO di, _In_ SP_DEVINFO_DATA &dd, _In_ const GUID &iface_guid)
{
        SP_DEVICE_INTERFACE_DATA idata { .cbSize = sizeof(idata) };

        if (!SetupDiEnumDeviceInterfaces(di, &dd, &iface_guid, 0, &idata)) {
                auto err = GetLastError();
                libusbip::output("SetupDiEnumDeviceInterfaces error {}", err);
                return std::nullopt;
        }

        if (auto path = get_device_interface_path(di, idata)) {
                return get_storage_device_number(*path);
        }

        return std::nullopt;
}

std::expected<std::vector<DWORD>, DWORD> get_storage_devices_for_port(
        _In_ DEVINST vhci_devinst, _In_ int port, _In_ const GUID &iface_guid)
{
        assert(port > 0);

        hdevinfo di(SetupDiGetClassDevs(&iface_guid, nullptr, nullptr,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));

        if (!di) {
                auto err = GetLastError();
                libusbip::output("SetupDiGetClassDevs error {}", err);
                return std::unexpected(err);
        }

        std::vector<DWORD> numbers;

        for (DWORD i = 0; ; ++i) {

                SP_DEVINFO_DATA dd { .cbSize = sizeof(dd) };

                if (!SetupDiEnumDeviceInfo(di.get(), i, &dd)) {
                        if (auto err = GetLastError(); err != ERROR_NO_MORE_ITEMS) {
                                libusbip::output("SetupDiEnumDeviceInfo error {}", err);
                                return std::unexpected(err);
                        }
                        break;
                }

                if (get_disk_port_number(dd.DevInst, vhci_devinst) == port) {
                        if (auto num = get_iface_device_number(di.get(), dd, iface_guid)) {
                                numbers.push_back(*num);
                        }
                }
        }

        return numbers;
}

std::vector<std::wstring> format_cdrom_devices(_In_ const std::vector<DWORD> &cdrom_numbers)
{
        std::vector<std::wstring> res;
        res.reserve(cdrom_numbers.size());

        for (auto num: cdrom_numbers) {
                res.push_back(std::format(L"\\Device\\CdRom{}", num));
        }

        return res;
}

DWORD query_disk_extents(
        _In_ HANDLE vol,
        _Out_writes_bytes_(sz) VOLUME_DISK_EXTENTS *buf, _In_ DWORD sz,
        _Out_ DWORD &bytes_returned, _In_ bool retry_on_more_data = false)
{
        if (DeviceIoControl(vol, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, buf, sz, &bytes_returned, nullptr)) {
                return ERROR_SUCCESS;
        }

        auto err = GetLastError();
        if (!(err == ERROR_MORE_DATA && retry_on_more_data)) {
                libusbip::output("DeviceIoControl(IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS) error {}", err);
        }
        return err;
}

std::optional<std::vector<DWORD>> get_volume_disk_numbers(_In_ HANDLE vol, _In_ DWORD cnt)
{
        auto req_sz = sizeof_anysize_struct(VOLUME_DISK_EXTENTS, Extents, cnt);

        auto buf = std::make_unique_for_overwrite<char[]>(req_sz);
        auto pextents = reinterpret_cast<VOLUME_DISK_EXTENTS*>(buf.get());

        DWORD bytes_returned;
        if (query_disk_extents(vol, pextents, static_cast<DWORD>(req_sz), bytes_returned) != ERROR_SUCCESS) {
                return std::nullopt;
        }

        if (bytes_returned < sizeof(*pextents)) {
                return std::nullopt;
        }

        auto n = pextents->NumberOfDiskExtents;
        if (!(n && n <= cnt && // 1 is OK, can shrink between the two DeviceIoControl calls
              bytes_returned >= sizeof_anysize_struct(VOLUME_DISK_EXTENTS, Extents, n))) {
                return std::nullopt;
        }

        std::vector<DWORD> disks;
        disks.reserve(n);

        for (DWORD i = 0; i < n; ++i) {
                disks.push_back(pextents->Extents[i].DiskNumber);
        }

        return disks;
}

/*
 * Retrieves the physical disk numbers backing a volume via IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
 * falling back to IOCTL_STORAGE_GET_DEVICE_NUMBER for removable media/unsupported responses.
 * Returns std::nullopt on failure (logged to debug output). Non-disk, raw, or virtual volumes
 * naturally fail this query and are skipped as non-matching without propagating an error code.
 */
std::optional<std::vector<DWORD>> get_volume_disk_numbers(_In_ HANDLE vol)
{
        VOLUME_DISK_EXTENTS extents{};

        const auto &cnt = extents.NumberOfDiskExtents;
        static_assert(!offsetof(VOLUME_DISK_EXTENTS, NumberOfDiskExtents));

        DWORD bytes_returned;

        switch (query_disk_extents(vol, &extents, sizeof(extents), bytes_returned, true)) {
        case ERROR_SUCCESS:
                if (bytes_returned == sizeof(extents) && cnt == 1) {
                        return std::vector<DWORD>{ extents.Extents[0].DiskNumber };
                }
                return std::nullopt;
        case ERROR_MORE_DATA: // &cnt is a first member, see static_assert above
                if (bytes_returned >= sizeof(cnt) && cnt > 1 && cnt <= 64) { // arbitrary upper limit, matches drivers/ude/volume_isolation.cpp
                        return get_volume_disk_numbers(vol, cnt);
                }
                return std::nullopt;
        case ERROR_NOT_READY:
        case ERROR_NO_MEDIA_IN_DRIVE:
        case ERROR_BAD_COMMAND:
        case ERROR_INVALID_FUNCTION:
        case ERROR_NOT_SUPPORTED:
                if (auto sdn = query_storage_device_number(vol);
                    sdn && sdn->DeviceType == FILE_DEVICE_DISK) {
                        return std::vector<DWORD>{ sdn->DeviceNumber };
                }
                return std::nullopt;
        default:
                return std::nullopt;
        }
}

/*
 * Evaluates whether the disks backing a volume interface match the specified disks and resolves its NT path.
 * When match_all is true, every extent must belong to disk_numbers; when false, any matching extent suffices
 * (so spanned volumes are surfaced to ISOLATE_PORT_VOLUME for fail-closed STATUS_ACCESS_DENIED).
 * Returns std::nullopt if the volume cannot be opened, fails matching, or cannot be resolved.
 */
std::optional<std::wstring> get_volume_nt_device(
        _In_ const std::wstring &path, _In_ const std::vector<DWORD> &disk_numbers, _In_ bool match_all)
{
        Handle vol(CreateFile(path.c_str(), 0,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr));
        if (!vol) {
                auto err = GetLastError();
                libusbip::output(L"CreateFile('{}') error {}", path, err);
                return std::nullopt;
        }

        auto vol_disks = get_volume_disk_numbers(vol.get());
        if (!vol_disks) {
                return std::nullopt;
        }

        auto pred = [&disk_numbers] (auto num)
        {
                return std::ranges::contains(disk_numbers, num);
        };

        auto matched = match_all ? std::ranges::all_of(*vol_disks, pred) : std::ranges::any_of(*vol_disks, pred);
        if (!matched) {
                return std::nullopt;
        }

        return resolve_volume_device(path);
}

std::expected<std::vector<std::wstring>, DWORD> get_volumes_for_disks(
        _In_ const std::vector<DWORD> &disk_numbers, _In_ bool match_all = true)
{
        std::vector<std::wstring> volumes;

        if (disk_numbers.empty()) {
                return volumes;
        }

        hdevinfo di(SetupDiGetClassDevs(&GUID_DEVINTERFACE_VOLUME, nullptr, nullptr,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));

        if (!di) {
                auto err = GetLastError();
                libusbip::output("SetupDiGetClassDevs(GUID_DEVINTERFACE_VOLUME) error {}", err);
                return std::unexpected(err);
        }

        for (DWORD i = 0; ; ++i) {

                SP_DEVICE_INTERFACE_DATA idata { .cbSize = sizeof(idata) };

                if (!SetupDiEnumDeviceInterfaces(di.get(), nullptr, &GUID_DEVINTERFACE_VOLUME, i, &idata)) {
                        if (auto err = GetLastError(); err != ERROR_NO_MORE_ITEMS) {
                                libusbip::output("SetupDiEnumDeviceInterfaces(GUID_DEVINTERFACE_VOLUME) error {}", err);
                                return std::unexpected(err);
                        }
                        break;
                }

                if (auto path = get_device_interface_path(di.get(), idata)) {
                        if (auto nt_dev = get_volume_nt_device(*path, disk_numbers, match_all)) {
                                volumes.push_back(std::move(*nt_dev));
                        }
                }
        }

        return volumes;
}

bool remove_drive_letter(_In_ const wchar_t *drive, _In_ const wchar_t *nt_device) noexcept
{
        if (constexpr DWORD flags = DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE | DDD_RAW_TARGET_PATH;
            !DefineDosDevice(flags, drive, nt_device)) {
                auto err = GetLastError();
                libusbip::output(L"DefineDosDevice(remove '{}' -> '{}') error {}", drive, nt_device, err);
                return false;
        }

        return true;
}

void remove_volume_drive_letters(_In_ const std::wstring &nt_device)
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

DWORD isolate_volume_kernel(
        _In_ HANDLE vhci, _In_ int port, _In_ const std::wstring &nt_device, _Inout_ wchar_t &drive_letter)
{
        vhci::ioctl::isolate_port_volume req {
                .drive_letter = drive_letter,
                .port = port,
        };
        req.size = sizeof(req);

        if (auto hr = StringCchCopy(req.nt_device, std::size(req.nt_device), nt_device.c_str()); FAILED(hr)) {
                libusbip::output("StringCchCopy error {:#x}", static_cast<unsigned long>(hr));
                return win32_from_hresult(hr);
        }

        constexpr auto outlen = req.output_size();

        if (DWORD bytes_returned; // must be set if the last arg is NULL
            !DeviceIoControl(vhci, vhci::ioctl::ISOLATE_PORT_VOLUME,
                             &req, sizeof(req), &req, outlen, &bytes_returned, nullptr)) {

                auto err = GetLastError();
                libusbip::output(L"DeviceIoControl(ISOLATE_PORT_VOLUME, port={}, '{}') error {}", port, nt_device, err);
                return err;
        } else if (bytes_returned != outlen) [[unlikely]] {
                libusbip::output(L"DeviceIoControl(ISOLATE_PORT_VOLUME, port={}, '{}') returned {} bytes (expected {})",
                                 port, nt_device, bytes_returned, outlen);
                return USBIP_ERROR_DRIVER_RESPONSE;
        } else if (!drive_letter) {
                drive_letter = req.drive_letter;
        }

        return ERROR_SUCCESS;
}

constexpr bool is_transient_volume_error(_In_ DWORD err) noexcept
{
        switch (err) {
        case ERROR_NOT_READY:
        case ERROR_BUSY:
        case ERROR_SHARING_VIOLATION:
        case ERROR_MEDIA_CHANGED:
                return true;
        }
        return false;
}

constexpr bool is_missing_volume_error(_In_ DWORD err) noexcept
{
        switch (err) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_DEV_NOT_EXIST:
        case ERROR_DEVICE_NOT_CONNECTED:
        case ERROR_DEVICE_REMOVED:
                return true;
        }
        return false;
}

bool is_drive_occupied(_In_ const wchar_t *drive) noexcept
{
        wchar_t target[MAX_PATH];
        return QueryDosDevice(drive, target, std::size(target)) ||
               GetLastError() != ERROR_FILE_NOT_FOUND;
}

bool is_removable_volume_target(_In_ std::wstring_view target) noexcept
{
        constexpr std::wstring_view vol_prefix = LR"(\Device\HarddiskVolume)";
        constexpr std::wstring_view cd_prefix = LR"(\Device\CdRom)";

        return (target.size() > vol_prefix.size() &&
                equal_ordinal(target.substr(0, vol_prefix.size()), vol_prefix, true)) ||
               (target.size() > cd_prefix.size() &&
                equal_ordinal(target.substr(0, cd_prefix.size()), cd_prefix, true));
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

        const wchar_t path[] { L'\\', L'\\', L'.', L'\\', drive[0], L':', L'\0' };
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

                const wchar_t drive[] { ch, L':', L'\0' };
                if (!is_drive_occupied(drive)) {
                        return ch;
                }
        }

        for (auto ch = L'D'; ch <= L'Z'; ++ch) {
                const wchar_t drive[] { ch, L':', L'\0' };
                if (try_cleanup_stale_drive(drive)) {
                        return ch;
                }
        }

        return L'\0';
}

wchar_t find_existing_drive_letter(_In_ std::wstring_view nt_device) noexcept
{
        for (auto ch = L'A'; ch <= L'Z'; ++ch) {
                const wchar_t drive[] { ch, L':', L'\0' };
                if (is_drive_target(drive, nt_device)) {
                        return ch;
                }
        }

        return L'\0';
}

bool define_session_drive_letter(_Inout_ wchar_t &drive_letter, _In_ const std::wstring &nt_device)
{
        if (!is_drive_letter(drive_letter) || nt_device.empty()) {
                return false;
        }

        std::scoped_lock lck(g_drive_letter_mtx);

        wchar_t drive[] { drive_letter, L':', L'\0' };

        if (is_drive_target(drive, nt_device)) {
                return true;
        }

        if (auto existing = find_existing_drive_letter(nt_device)) {
                drive_letter = existing;
                return true;
        }

        if (is_drive_occupied(drive) && !try_cleanup_stale_drive(drive)) {
                auto free_letter = find_free_drive_letter();
                if (!free_letter) {
                        libusbip::output(L"Drive '{}' is in use and no free drive letter is available for '{}'",
                                         drive, nt_device);
                        return false;
                }

                libusbip::output(L"Drive '{}' is in use; using '{}:' for '{}'",
                                 drive, free_letter, nt_device);

                drive_letter = free_letter;
                drive[0] = free_letter;
        }

        if (!DefineDosDevice(DDD_RAW_TARGET_PATH, drive, nt_device.c_str())) {
                auto err = GetLastError();
                libusbip::output(L"DefineDosDevice('{}' -> '{}') error {}", drive, nt_device, err);
                return false;
        }

        return true;
}

struct port_storage_devices
{
        std::vector<DWORD> disks;
        std::vector<DWORD> cdroms;

        bool empty() const noexcept { return disks.empty() && cdroms.empty(); }
};

constexpr const char *to_string(_In_ vhci::port_storage st) noexcept
{
        switch (st) {
        case vhci::port_storage::detached:
                return "detached";
        case vhci::port_storage::not_isolated:
                return "not isolated for this session";
        case vhci::port_storage::non_storage:
                return "non-storage";
        case vhci::port_storage::maybe_storage:
                return "maybe-storage";
        }
        return "unknown";
}

std::expected<port_storage_devices, DWORD> get_port_storage_devices(_In_ DEVINST vhci_devinst, _In_ int port)
{
        auto disks = get_storage_devices_for_port(vhci_devinst, port, GUID_DEVINTERFACE_DISK);
        if (!disks) {
                return std::unexpected(disks.error());
        }

        auto cdroms = get_storage_devices_for_port(vhci_devinst, port, GUID_DEVINTERFACE_CDROM);
        if (!cdroms) {
                return std::unexpected(cdroms.error());
        }

        return port_storage_devices {
                .disks = std::move(*disks),
                .cdroms = std::move(*cdroms),
        };
}

/*
 * Polls `query()` until it yields a non-empty result or the port is no longer maybe_storage,
 * then sleeps briefly (up to 400 ms) so additional sibling devices/volumes can settle before
 * taking a final snapshot.
 */
template<typename QueryFn>
auto wait_for_port_items(
        _In_ HANDLE vhci, _In_ int port, _In_ QueryFn &&query,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_opt_ HANDLE cancel_event)
        -> std::expected<typename std::invoke_result_t<QueryFn&>::value_type, DWORD>
{
        using T = typename std::invoke_result_t<QueryFn&>::value_type;

        auto probe = [vhci, port, &query] -> std::expected<std::optional<T>, DWORD>
        {
                if (auto res = query(); !res) {
                        return std::unexpected(res.error());
                } else if (!res->empty()) {
                        return std::move(*res);
                }

                if (auto st = vhci::get_port_storage(vhci, port); !st) {
                        return std::unexpected(st.error());
                } else if (*st != vhci::port_storage::maybe_storage) {
                        libusbip::output("Port {} device is {}; skipping volume wait", port, to_string(*st));
                        return T{};
                }

                return std::nullopt;
        };

        auto res = poll_until(probe, deadline, 200, cancel_event);
        if (!res || res->empty()) {
                return res;
        }

        auto ms = remaining_sleep_ms(deadline, std::chrono::steady_clock::now(), 400);
        if (!ms) {
                return res;
        }

        if (auto err = sleep_or_cancel(ms, cancel_event)) {
                return std::unexpected(err);
        }

        if (auto updated = query()) {
                if (!updated->empty()) {
                        return updated;
                }

                if (auto st = vhci::get_port_storage(vhci, port); !st) {
                        return std::unexpected(st.error());
                } else if (*st != vhci::port_storage::maybe_storage) {
                        return T{};
                }
        }

        return res;
}

std::expected<port_storage_devices, DWORD> wait_for_port_storage_devices(
        _In_ HANDLE vhci, _In_ int port,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_opt_ HANDLE cancel_event)
{
        auto vhci_devinst = get_vhci_devinst();
        if (!vhci_devinst) {
                return std::unexpected(vhci_devinst.error());
        }

        auto query = [dev = *vhci_devinst, port]
        {
                return get_port_storage_devices(dev, port);
        };

        return wait_for_port_items(vhci, port, query, deadline, cancel_event);
}

std::expected<std::vector<std::wstring>, DWORD> wait_for_disk_volumes(
        _In_ HANDLE vhci, _In_ int port,
        _In_ const std::vector<DWORD> &disks,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_opt_ HANDLE cancel_event)
{
        if (disks.empty()) {
                return std::vector<std::wstring>{};
        }

        auto query = [&disks] { return get_volumes_for_disks(disks, false); };
        return wait_for_port_items(vhci, port, query, deadline, cancel_event);
}

std::expected<std::vector<std::wstring>, DWORD> wait_for_port_volumes(
        _In_ HANDLE vhci, _In_ int port,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_opt_ HANDLE cancel_event)
{
        auto devs = wait_for_port_storage_devices(vhci, port, deadline, cancel_event);
        if (!devs) {
                return std::unexpected(devs.error());
        }

        std::vector<std::wstring> result;

        if (!devs->disks.empty()) {
                auto disk_deadline = deadline;
                if (!devs->cdroms.empty()) {
                        auto now = std::chrono::steady_clock::now();
                        if (now < deadline) {
                                disk_deadline = now + (deadline - now) / 2;
                        }
                }

                auto vols = wait_for_disk_volumes(vhci, port, devs->disks, disk_deadline, cancel_event);
                if (!vols) {
                        if (vols.error() != WAIT_TIMEOUT || devs->cdroms.empty()) {
                                return std::unexpected(vols.error());
                        }
                        libusbip::output("wait_for_disk_volumes timed out; continuing with CD-ROM volume(s)");
                } else {
                        result = std::move(*vols);
                }
        }

        for (auto &cd: format_cdrom_devices(devs->cdroms)) {
                result.push_back(std::move(cd));
        }

        return result;
}

} // namespace


/*
 * Discovers and isolates storage volumes associated with a USB port.
 *
 * Safe to call unconditionally after vhci::attach() returns a valid port (> 0);
 * returns immediately with an empty vector if the port is not isolated for the
 * calling session/user, is detached, or is already known to be non-storage.
 *
 * Privileged volume isolation (\GLOBAL?? drive letter removal and volume/disk DACL
 * hardening) is performed in kernel mode by the VHCI driver via ISOLATE_PORT_VOLUME
 * (in addition to automatic kernel PnP volume arrival DACL hardening), so standard
 * non-admin users receive full isolation while this function creates the session-local
 * DosDevices drive letter in the caller's interactive session.
 */
auto usbip::isolate_port_volumes(
        _In_ HANDLE dev,
        _In_ int port,
        _In_ unsigned long timeout_ms,
        _In_opt_ HANDLE cancel_event) -> std::optional<std::vector<isolated_volume>>
{
        if (port <= 0) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return std::nullopt;
        }

        if (check_cancelled(cancel_event)) {
                return std::nullopt;
        }

        if (auto st = vhci::get_port_storage(dev, port); !st) {
                SetLastError(st.error());
                return std::nullopt;
        } else if (*st != vhci::port_storage::maybe_storage) {
                libusbip::output("Port {} device is {}; skipping volume isolation", port, to_string(*st));
                return std::vector<isolated_volume>{};
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

        auto vols = wait_for_port_volumes(dev, port, deadline, cancel_event);
        if (!vols) {
                SetLastError(vols.error());
                return std::nullopt;
        }

        if (vols->empty()) {
                return std::vector<isolated_volume>{};
        }

        std::vector<isolated_volume> volumes;
        volumes.reserve(vols->size());

        std::vector<bool> hardened(vols->size(), false);
        std::vector<DWORD> dacl_errors(vols->size(), ERROR_SUCCESS);
        std::vector<size_t> pending;
        pending.reserve(vols->size());

        for (size_t i = 0; i < vols->size(); ++i) {
                volumes.push_back(isolated_volume { .nt_device = (*vols)[i] });
                pending.push_back(i);
        }

        auto isolate_deadline = deadline;
        if (timeout_ms) {
                auto min_budget = std::chrono::milliseconds(std::min<unsigned long>(timeout_ms, 1000));
                isolate_deadline = std::max(deadline, std::chrono::steady_clock::now() + min_budget);
        }

        std::optional<std::chrono::steady_clock::time_point> first_mapped_time;

        while (!pending.empty()) {
                if (auto err = check_cancelled(cancel_event)) {
                        cleanup_isolated_volumes(volumes);
                        SetLastError(err);
                        return std::nullopt;
                }

                std::vector<size_t> next_pending;
                for (auto idx: pending) {
                        auto &v = volumes[idx];
                        wchar_t letter{};
                        if (auto err = isolate_volume_kernel(dev, port, v.nt_device, letter)) {
                                if (is_missing_volume_error(err)) {
                                        dacl_errors[idx] = ERROR_SUCCESS;
                                } else if (is_transient_volume_error(err)) {
                                        if (!hardened[idx]) {
                                                dacl_errors[idx] = err;
                                        }
                                        next_pending.push_back(idx);
                                } else if (!hardened[idx]) {
                                        libusbip::output(L"Volume '{}' DACL hardening failed: error {}",
                                                         v.nt_device, err);
                                        cleanup_isolated_volumes(volumes);
                                        SetLastError(err);
                                        return std::nullopt;
                                }
                        } else {
                                hardened[idx] = true;
                                dacl_errors[idx] = ERROR_SUCCESS;

                                if (letter) {
                                        if (define_session_drive_letter(letter, v.nt_device)) {
                                                v.drive_letter = letter;
                                        }
                                        if (!first_mapped_time) {
                                                first_mapped_time = std::chrono::steady_clock::now();
                                        }
                                } else {
                                        next_pending.push_back(idx);
                                }
                        }
                }

                pending = std::move(next_pending);
                if (pending.empty()) {
                        break;
                }

                bool all_hardened = std::ranges::all_of(pending, [&hardened] (size_t idx) {
                        return hardened[idx];
                });

                auto effective_deadline = first_mapped_time && all_hardened ?
                        std::min(isolate_deadline, *first_mapped_time + std::chrono::milliseconds(500)) :
                        isolate_deadline;

                auto now = std::chrono::steady_clock::now();
                if (now >= effective_deadline) {
                        break;
                }

                if (auto err = sleep_or_cancel(remaining_sleep_ms(effective_deadline, now, 50), cancel_event)) {
                        cleanup_isolated_volumes(volumes);
                        SetLastError(err);
                        return std::nullopt;
                }
        }

        for (size_t i = 0; i < dacl_errors.size(); ++i) {
                if (auto err = dacl_errors[i]) {
                        libusbip::output(L"Volume '{}' DACL hardening failed: error {}",
                                         volumes[i].nt_device, err);
                        cleanup_isolated_volumes(volumes);
                        SetLastError(err);
                        return std::nullopt;
                }
        }

        return volumes;
}

std::optional<std::vector<usbip::isolated_volume>> usbip::isolate_port_volumes(
        _In_ HANDLE dev, _In_ int port, _In_ unsigned long timeout_ms, _In_ std::stop_token stoken)
{
        if (auto evt = stop_event(stoken)) {
                return isolate_port_volumes(dev, port, timeout_ms, evt.get());
        }

        return std::nullopt;
}

bool usbip::cleanup_port_volumes(_In_ int port)
{
        if (port <= 0) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return false;
        }

        auto vhci_devinst = get_vhci_devinst();
        if (!vhci_devinst) {
                SetLastError(vhci_devinst.error());
                return false;
        }

        auto disks = get_storage_devices_for_port(*vhci_devinst, port, GUID_DEVINTERFACE_DISK);
        auto cdroms = get_storage_devices_for_port(*vhci_devinst, port, GUID_DEVINTERFACE_CDROM);

        DWORD err = ERROR_SUCCESS;

        if (!disks) {
                err = disks.error();
        } else if (!disks->empty()) {
                if (auto volumes = get_volumes_for_disks(*disks, true)) {
                        for (const auto &nt_device: *volumes) {
                                remove_volume_drive_letters(nt_device);
                        }
                } else {
                        err = volumes.error();
                }
        }

        if (!cdroms) {
                if (!err) {
                        err = cdroms.error();
                }
        } else {
                for (const auto &nt_device: format_cdrom_devices(*cdroms)) {
                        remove_volume_drive_letters(nt_device);
                }
        }

        if (err) {
                SetLastError(err);
                return false;
        }

        return true;
}

void usbip::cleanup_isolated_volumes(_In_ const std::vector<isolated_volume> &volumes)
{
        std::scoped_lock lck(g_drive_letter_mtx);

        for (const auto &v: volumes) {
                if (is_drive_letter(v.drive_letter) && !v.nt_device.empty()) {
                        const wchar_t drive[] { v.drive_letter, L':', L'\0' };
                        remove_drive_letter(drive, v.nt_device.c_str());
                }
        }
}
