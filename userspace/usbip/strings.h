/*
 * Copyright (c) 2021-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libusbip/vhci.h>
#include <usbspec.h>

#include <expected>
#include <format>
#include <string>
#include <string_view>

namespace usbip
{

class UsbIds;
std::string get_product(const UsbIds &ids, uint16_t vendor, uint16_t product);
std::string get_class(const UsbIds &ids, uint8_t class_, uint8_t subclass, uint8_t protocol);

const char *get_speed_str(USB_DEVICE_SPEED speed) noexcept;

constexpr auto to_string(receive_mode mode) noexcept
{
        switch (mode) {
        case receive_mode::zero_copy: return "zero-copy";
        case receive_mode::low_latency: return "low-latency";
        }
        return "unknown";
}

constexpr auto to_string(isolation iso) noexcept
{
        switch (iso) {
        case isolation::none: return "none";
        case isolation::session: return "session";
        case isolation::user: return "user";
        }
        return "unknown";
}

std::string get_isolation_str(_In_ const device_config &d);
std::expected<std::string, DWORD> resolve_user_sid(_In_ const std::string &user);

} // namespace usbip


template <>
struct std::formatter<usbip::device_config> : std::formatter<std::string_view>
{
        auto format(const usbip::device_config &d, auto &ctx) const
        {
                auto s = std::format("{}:{}/{}, serial:{}, mode:{}, isolation:{}",
                                d.location.hostname, d.location.service, d.location.busid,
                                d.serial, usbip::to_string(d.recv_mode), usbip::get_isolation_str(d));
                if (!d.reconnect) {
                        s += ", reconnect:no";
                }
                return std::formatter<std::string_view>::format(s, ctx);
        }
};
