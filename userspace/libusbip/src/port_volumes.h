/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <windows.h>
#include <cfgmgr32.h>

#include <expected>
#include <string>
#include <vector>

namespace usbip
{

struct port_storage_devices
{
        std::vector<DWORD> disks;
        std::vector<DWORD> cdroms;

        bool empty() const noexcept { return disks.empty() && cdroms.empty(); }
};

/**
 * Retrieves the DEVINST handle of our VHCI USB host controller.
 * Returns USBIP_ERROR_VHCI_NOT_FOUND if the controller is not present.
 */
std::expected<DEVINST, DWORD> get_vhci_devinst();

std::expected<std::vector<DWORD>, DWORD> get_storage_devices_for_port(
        _In_ DEVINST vhci_devinst, _In_ int port, _In_ const GUID &iface_guid);

std::expected<port_storage_devices, DWORD> get_port_storage_devices(
        _In_ DEVINST vhci_devinst, _In_ int port);

std::expected<std::vector<std::wstring>, DWORD> get_volumes_for_disks(
        _In_ const std::vector<DWORD> &disk_numbers, _In_ bool match_all = true);

std::vector<std::wstring> format_cdrom_devices(_In_ const std::vector<DWORD> &cdrom_numbers);

} // namespace usbip
