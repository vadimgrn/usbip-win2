/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "sid.h"
#include "strconv.h"
#include "../win_handle.h"

#include <usbip/vhci.h>
#include <usbip/hex.h>

#include <sddl.h>
#include <format>

namespace
{

using namespace usbip;

static_assert(se_group_logon_id == SE_GROUP_LOGON_ID);

/**
 * @see libdrv/security.cpp
 */
constexpr auto check_sid_length_range(size_t bytes) noexcept
{
        static_assert(sizeof(sid_blob::data) == SECURITY_MAX_SID_SIZE);

        return  bytes >= offsetof(SID, SubAuthority) &&
                bytes <= sizeof(sid_blob::data);
}

/**
 * @see libdrv::is_valid
 */
auto is_valid(_In_ const sid_blob &sid) noexcept
{
        auto psid = const_cast<UCHAR*>(sid.data);

        return  check_sid_length_range(sid.length) &&
                IsValidSid(psid) &&
                sid.length == GetLengthSid(psid);
}

std::expected<std::string, DWORD> sid_to_string(_In_ PSID sid)
{
        if (LPSTR s; ConvertSidToStringSidA(sid, &s)) { // gracefully handles null/invalid sid
                HLocal del(s);
                return s;
        }

        return std::unexpected(GetLastError());
}

/**
 * @param sid_str standard SID string notation
 * @param use only SidTypeUser is accepted
 * @return HLocal(PSID) on success
 * @note LookupAccountSid is not called to check that SID_NAME_USE == SidTypeUser,
 *       it may block on domain controller queries and is not cancelable.
 *       has_sid_prefix eliminates some non-user accounts (well known names, etc.).
 * @note ConvertStringSidToSid can succeed and still produce an invalid SID
 *       (IsValidSid == FALSE), e.g. wrong revision ("S-2-5-18", "S-0-5-18")
 *       or more than SID_MAX_SUB_AUTHORITIES (15) subauthorities.
 * @see has_sid_prefix
 */
auto to_sid(_In_ const std::string &sid_str, _In_ std::optional<SID_NAME_USE> use) noexcept
        -> std::expected<HLocal, DWORD>
{
        if (use && !(*use == SidTypeUser && has_sid_prefix(sid_str))) {
                return std::unexpected(ERROR_INVALID_PARAMETER); // sid_str can be valid SID
        }

        if (PSID sid; !ConvertStringSidToSidA(sid_str.c_str(), &sid)) { // handle null/empty string
                return std::unexpected(GetLastError());
        } else if (HLocal ptr(sid); !IsValidSid(sid)) {
                return std::unexpected(ERROR_INVALID_SID);
        } else {
                return ptr;
        }
}

/**
 * CopySid only checks destination capacity against GetLengthSid without
 * validating SID revision or subauthority count: it succeeds for wrong
 * revisions and fails with ERROR_INSUFFICIENT_BUFFER (not ERROR_INVALID_SID)
 * when SubAuthorityCount > SID_MAX_SUB_AUTHORITIES.
 * Validating sid upfront ensures ERROR_INVALID_SID is returned consistently
 * and makes is_valid(blob) a guaranteed postcondition.
 */
std::expected<sid_blob, DWORD> to_sid_blob(_In_ PSID sid) noexcept
{
        assert(IsValidSid(sid));

        sid_blob blob{};
        if (!CopySid(sizeof(blob.data), blob.data, sid)) {
                return std::unexpected(GetLastError());
        }

        blob.length = GetLengthSid(blob.data);

        assert(is_valid(blob));
        return blob;
}

std::expected<sid_blob, DWORD> get_user_sid(_In_ HANDLE token) noexcept
{
        alignas(TOKEN_USER) char buf[TOKEN_USER_MAX_SIZE];

        if (DWORD actual; !GetTokenInformation(token, TokenUser, buf, sizeof(buf), &actual)) {
                return std::unexpected(GetLastError());
        }

        auto tu = reinterpret_cast<TOKEN_USER*>(buf);
        return to_sid_blob(tu->User.Sid);
}

/**
 * @param sid must point to valid SID
 * @return account name in "domain\\user" or "user" format for SidTypeUser,
 *         or error code on failure
 */
std::expected<std::string, DWORD> lookup_account_sid(_In_ PSID sid, _In_ std::optional<SID_NAME_USE> use)
{
        assert(sid);

        DWORD name_cch{};
        DWORD domain_cch{};
        SID_NAME_USE name_use;

        [[maybe_unused]] auto ok = LookupAccountSid(nullptr, sid, nullptr, &name_cch,
                                                    nullptr, &domain_cch, &name_use);

        assert(!ok);
        if (auto err = GetLastError(); err != ERROR_INSUFFICIENT_BUFFER) {
                return std::unexpected(err);
        }

        auto name = std::make_unique_for_overwrite<wchar_t[]>(name_cch);
        auto domain = std::make_unique_for_overwrite<wchar_t[]>(domain_cch);

        if (!LookupAccountSid(nullptr, sid, name.get(), &name_cch, domain.get(), &domain_cch, &name_use)) {
                return std::unexpected(GetLastError());
        }

        if (use && *use != name_use) {
                return std::unexpected(ERROR_NONE_MAPPED);
        }

        std::wstring_view usr(name.get(), name_cch);
        if (domain_cch && domain[0]) {
                std::wstring_view dom(domain.get(), domain_cch);
                auto s = std::format(L"{}\\{}", dom, usr);
                return wchar_to_utf8(s);
        }

        return wchar_to_utf8(usr);
}

/**
 * Forward `use` to `to_sid` rather than passing `std::nullopt`:
 * `LookupAccountSid` only validates `SID_NAME_USE`, not string syntax.
 * Passing `std::nullopt` would skip `has_sid_prefix`, allowing two-character
 * SDDL user aliases ("LA", "LG", both of which resolve to `SidTypeUser`) and
 * strings with embedded nulls (silently truncated by `ConvertStringSidToSidA`)
 * to bypass validation when `use == SidTypeUser`.
 */
auto lookup_account_sid(_In_ const std::string &sid_str, _In_ std::optional<SID_NAME_USE> use)
        -> std::expected<std::string, DWORD>
{
        if (auto sid = to_sid(sid_str, use)) {
                return lookup_account_sid(sid->get(), use);
        } else {
                return std::unexpected(sid.error());
        }
}

auto lookup_account_name(_In_ const std::wstring &account_name, _In_ std::optional<SID_NAME_USE> use)
        -> std::expected<sid_blob, DWORD>
{
        if (account_name.empty() || account_name.find(L'\0') != std::wstring::npos) {
                return std::unexpected(ERROR_INVALID_PARAMETER);
        }

        sid_blob sid{};
        DWORD domain_cch{};
        SID_NAME_USE name_use;

        [[maybe_unused]] auto ok = LookupAccountName(nullptr, account_name.c_str(),
                                        nullptr, &sid.length, nullptr, &domain_cch, &name_use);

        assert(!ok);
        if (auto err = GetLastError(); err != ERROR_INSUFFICIENT_BUFFER) {
                return std::unexpected(err);
        }

        if (!check_sid_length_range(sid.length)) {
                return std::unexpected(ERROR_INVALID_SID);
        }

        if (auto domain = std::make_unique_for_overwrite<wchar_t[]>(domain_cch);
            !LookupAccountName(nullptr, account_name.c_str(), sid.data, &sid.length,
                               domain.get(), &domain_cch, &name_use)) {
                return std::unexpected(GetLastError());
        }

        if (use && *use != name_use) {
                return std::unexpected(ERROR_NONE_MAPPED);
        }

        if (!is_valid(sid)) {
                return std::unexpected(ERROR_INVALID_SID);
        }

        return sid;
}

} // namespace


auto usbip::get_user_sid() noexcept -> std::expected<sid_blob, DWORD>
{
        return ::get_user_sid(GetCurrentProcessToken());
}

bool usbip::is_current_user_sid(_In_ std::string_view sid) noexcept
{
        if (sid.empty()) {
                return false;
        }

        try {
                auto parsed = parse_sid(std::string(sid));
                auto current = get_user_sid();
                return parsed && current &&
                       EqualSid(const_cast<UCHAR*>(parsed->data), const_cast<UCHAR*>(current->data));
        } catch (...) {
                return false;
        }
}

std::expected<sid_blob, DWORD> usbip::parse_sid(_In_ const std::string &sid_str) noexcept
{
        if (auto sid = to_sid(sid_str, SidTypeUser)) {
                return to_sid_blob(sid->get());
        } else {
                return std::unexpected(sid.error());
        }
}

std::string usbip::lookup_account_name(_In_ std::string_view account_name)
{
        if (account_name.empty() || account_name.find('\0') != std::string_view::npos) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return {};
        }

        DWORD err;

        if (auto name = utf8_to_wchar(account_name); !name) {
                err = name.error();
        } else if (auto sid = ::lookup_account_name(*name, SidTypeUser); !sid) {
                err = sid.error();
        } else if (auto s = sid_to_string(sid->data); !s) {
                err = s.error();
        } else {
                return std::move(*s);
        }

        SetLastError(err);
        return {};
}

std::string usbip::lookup_account_sid(_In_ const std::string &sid)
{
        if (auto name = ::lookup_account_sid(sid, SidTypeUser)) {
                return std::move(*name);
        } else {
                SetLastError(name.error());
                return {};
        }
}

auto usbip::to_string(_In_ const sid_blob &sid) -> std::expected<std::string, DWORD>
{
        if (!is_valid(sid)) {
                return std::unexpected(ERROR_INVALID_SID);
        }

        return sid_to_string(const_cast<UCHAR*>(sid.data));
}

std::string usbip::to_string_hex(_In_ const sid_blob &sid)
{
        std::string hex;

        if (!is_valid(sid)) {
                return hex;
        }

        hex.reserve(2*sid.length);

        for (ULONG i = 0; i < sid.length; ++i) {
                std::format_to(std::back_inserter(hex), "{:02x}", sid.data[i]);
        }

        return hex;
}

auto usbip::parse_sid_hex(_In_ std::wstring_view hex) noexcept -> std::optional<sid_blob>
{
        if (hex.size() % 2) {
                return std::nullopt;
        }

        const auto len = hex.size()/2;
        if (!check_sid_length_range(len)) {
                return std::nullopt;
        }

        sid_blob sid {
                .length = static_cast<ULONG>(len)
        };

        for (ULONG i = 0; i < sid.length; ++i) {

                auto hi = from_hex(hex[2*i]);
                auto lo = from_hex(hex[2*i + 1]);

                if (hi < 0 || lo < 0) {
                        return std::nullopt;
                }

                sid.data[i] = static_cast<UCHAR>((hi << 4) | lo);
        }

        if (!is_valid(sid)) {
                return std::nullopt;
        }

        return sid;
}
