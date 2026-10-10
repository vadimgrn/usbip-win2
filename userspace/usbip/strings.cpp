/*
 * Copyright (c) 2021-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "strings.h"
#include "log.h"

#include <libusbip/src/sid.h>
#include <libusbip/src/usb_ids.h>

#include <format>
#include <utility>


const char* usbip::get_speed_str(USB_DEVICE_SPEED speed) noexcept
{
        static constexpr const char *names[] {
                "Low Speed(1.5Mbps)",
                "Full Speed(12Mbps)",
                "High Speed(480Mbps)",
                "Super Speed(5000Mbps)",
        };

        static_assert(UsbLowSpeed == 0);
        static_assert(UsbFullSpeed == 1);
        static_assert(UsbHighSpeed == 2);
        static_assert(UsbSuperSpeed == 3);

        auto idx = std::to_underlying(speed);
        return idx >= 0 && idx < std::ssize(names) ? names[idx] : "Unknown Speed";
}

std::string usbip::get_product(const UsbIds &ids, uint16_t vendor, uint16_t product)
{
        auto [vend, prod] = ids.find_product(vendor, product);
        return std::format("{} : {} ({:04x}:{:04x})",
                vend.empty() ? "unknown vendor" : vend,
                prod.empty() ? "unknown product" : prod,
                vendor, product);
}

std::string usbip::get_class(const UsbIds &ids, uint8_t class_, uint8_t subclass, uint8_t protocol)
{
        if (!(class_ || subclass || protocol)) {
                return "(Defined at Interface level) (00/00/00)";
        }

        auto [c, s, p] = ids.find_class_subclass_proto(class_, subclass, protocol);
        return std::format("{}/{}/{} ({:02x}/{:02x}/{:02x})",
                c.empty() ? "?" : c,
                s.empty() ? "?" : s,
                p.empty() ? "?" : p,
                class_, subclass, protocol);
}

std::string usbip::get_isolation_str(_In_ const device_config &d)
{
        if (d.iso_mode != isolation::user || d.user.empty()) {
                return to_string(d.iso_mode);
        }

        if (auto account = lookup_account_sid(d.user); !account.empty()) {
                return account;
        }

        log::debug("lookup_account_sid('{}') error {}", d.user, GetLastError());
        return d.user;
}

auto usbip::resolve_user_sid(_In_ const std::string &user) -> std::expected<std::string, DWORD>
{
        if (user.empty() || has_sid_prefix(user)) {
                return user; // already a string SID ("S-1-..."), skip lookup_account_name
        }

        if (auto sid = lookup_account_name(user); !sid.empty()) {
                return sid; // resolved "[DOMAIN\]Username" -> "S-1-..."
        }

        return std::unexpected(GetLastError());
}
