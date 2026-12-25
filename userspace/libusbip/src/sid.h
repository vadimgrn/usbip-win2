/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include "../vhci.h"

#include <string>
#include <string_view>
#include <expected>
#include <optional>

namespace usbip
{

struct sid_blob;

/**
 * Get SID for the current user (TokenUser).
 * @return binary sid_blob on success, otherwise error code
 */
std::expected<sid_blob, DWORD> get_user_sid() noexcept;

/**
 * @param sid binary SID blob
 * @return string SID in "S-1-..." format on success, otherwise error code
 */
std::expected<std::string, DWORD> to_string(_In_ const sid_blob &sid);

/**
 * Parses an explicit string SID in "S-1-..." format (rejecting SDDL aliases
 * and embedded nulls) without calling LookupAccountSid. User-account SID
 * validation is enforced by the driver.
 * @param sid_str string SID
 * @return binary sid_blob on success, otherwise error code
 * @see has_sid_prefix
 * @see to_string
 */
std::expected<sid_blob, DWORD> parse_sid(_In_ const std::string &sid_str) noexcept;

/**
 * @param sid binary SID blob
 * @return lowercase hex encoding ('0'-'9', 'a'-'f'), or empty string if sid is invalid
 * @see parse_sid_hex
 */
std::string to_string_hex(_In_ const sid_blob &sid);

/**
 * @param hex hex encoding ('0'-'9', 'a'-'f', 'A'-'F'), result of to_string_hex
 * @return SID blob on success, otherwise std::nullopt
 * @see to_string_hex
 */
std::optional<sid_blob> parse_sid_hex(_In_ std::wstring_view hex) noexcept;

/*
 * ConvertStringSidToSid also accepts two-character SDDL SID constants
 * (e.g. "WD" = Everyone, "BA" = Administrators, "LA" = Administrator,
 * "LG" = Guest, "SY" = SYSTEM). Requiring the "S-1-" prefix and
 * rejecting embedded nulls ensures only explicit string SIDs in
 * S-R-I-S... format are accepted.
 */
constexpr bool has_sid_prefix(_In_ std::string_view sid_str) noexcept
{
        return (sid_str.starts_with("S-1-") || sid_str.starts_with("s-1-")) &&
                sid_str.find('\0') == std::string_view::npos;
}

} // namespace usbip
