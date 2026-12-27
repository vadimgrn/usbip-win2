/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "port_volumes.h"
#include "dos_devices.h"
#include "output.h"
#include "setupapi.h"
#include "../win_handle.h"

#include <usbip/vhci.h>
#include <resources/messages.h>

#include <initguid.h>
#include <devpkey.h>

#include <algorithm>
#include <cassert>
#include <format>
#include <memory>
#include <optional>

namespace
{

using namespace usbip;
static_assert(max_device_id_len == MAX_DEVICE_ID_LEN);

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
int get_disk_port_number(_In_ DEVINST disk_devinst, _In_ DEVINST vhci_devinst) noexcept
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

        auto matched = match_all ? std::ranges::all_of(*vol_disks, pred) :
                                   std::ranges::any_of(*vol_disks, pred);

        if (matched) {
                return resolve_volume_device(path);
        }

        return std::nullopt;
}

} // namespace


std::expected<DEVINST, DWORD> usbip::get_vhci_devinst()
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

std::expected<std::vector<DWORD>, DWORD> usbip::get_storage_devices_for_port(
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

std::expected<port_storage_devices, DWORD> usbip::get_port_storage_devices(
        _In_ DEVINST vhci_devinst, _In_ int port)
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

std::expected<std::vector<std::wstring>, DWORD> usbip::get_volumes_for_disks(
        _In_ const std::vector<DWORD> &disk_numbers, _In_ bool match_all)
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

std::vector<std::wstring> usbip::format_cdrom_devices(_In_ const std::vector<DWORD> &cdrom_numbers)
{
        std::vector<std::wstring> v;
        v.reserve(cdrom_numbers.size());

        for (auto num: cdrom_numbers) {
                v.push_back(std::format(L"\\Device\\CdRom{}", num));
        }

        return v;
}
