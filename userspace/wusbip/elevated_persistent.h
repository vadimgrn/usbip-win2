/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libusbip/vhci.h>

#include <expected>
#include <string>
#include <vector>

namespace usbip
{

inline constexpr wchar_t set_persistent_arg[] = L"--set-persistent";

bool is_current_process_admin() noexcept;
std::expected<std::string, DWORD> get_current_user_sid();

DWORD save_persistent_elevated(
        _In_opt_ HWND hwnd,
        _In_ const std::string &caller_sid,
        _In_ const std::vector<device_config> &devices);

DWORD run_set_persistent_helper(_In_ const wchar_t *payload_path);

} // namespace usbip
