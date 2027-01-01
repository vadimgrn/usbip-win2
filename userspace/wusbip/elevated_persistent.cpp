/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "elevated_persistent.h"
#include "utils.h"

#include <libusbip/persistent.h>

#include <aclapi.h>
#include <rpc.h>
#include <shellapi.h>
#include <sddl.h>

#include <algorithm>
#include <expected>
#include <format>
#include <memory>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace usbip;

HLocal parse_sid(_In_ const std::string &s) noexcept
{
        PSID raw{};
        if (!ConvertStringSidToSidA(s.c_str(), &raw)) {
                return {};
        }
        HLocal sid(raw);
        if (!IsValidSid(sid.get())) {
                return {};
        }
        return sid;
}

std::wstring utf8_to_wide(_In_ std::string_view s)
{
        if (s.empty() || s.size() > static_cast<size_t>(MAXINT)) {
                return {};
        }
        auto len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (len <= 0) {
                return {};
        }
        std::wstring out(static_cast<size_t>(len), L'\0');
        auto written = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
        out.resize(written > 0 ? static_cast<size_t>(written) : 0);
        return out;
}

int compare_utf8_ci(_In_ std::string_view a, _In_ std::string_view b)
{
        auto wa = utf8_to_wide(a);
        auto wb = utf8_to_wide(b);
        auto res = CompareStringOrdinal(wa.c_str(), static_cast<int>(wa.size()),
                                        wb.c_str(), static_cast<int>(wb.size()), TRUE);
        if (res == CSTR_LESS_THAN) {
                return -1;
        }
        if (res == CSTR_GREATER_THAN) {
                return 1;
        }
        if (res == CSTR_EQUAL) {
                return 0;
        }
        return a < b ? -1 : (a > b ? 1 : 0);
}

struct location_ci_less
{
        bool operator()(_In_ const device_location &a, _In_ const device_location &b) const
        {
                if (auto c = compare_utf8_ci(a.hostname, b.hostname)) {
                        return c < 0;
                }
                if (auto c = compare_utf8_ci(a.service, b.service)) {
                        return c < 0;
                }
                return compare_utf8_ci(a.busid, b.busid) < 0;
        }
};

constexpr bool has_sid_prefix(_In_ std::string_view s) noexcept
{
        return (s.starts_with("S-1-") || s.starts_with("s-1-")) &&
               s.find('\0') == std::string_view::npos;
}

constexpr bool has_invalid_chars(_In_ std::string_view s) noexcept
{
        using namespace std::string_view_literals;
        return s.find_first_of(";=\r\n\0"sv) != std::string_view::npos;
}

bool append_device_line(_Inout_ std::string &out, _In_ const device_config &dev)
{
        const auto &loc = dev.location;
        if (loc.hostname.empty() || has_invalid_chars(loc.hostname) ||
            loc.service.empty() || has_invalid_chars(loc.service) ||
            loc.busid.empty() || has_invalid_chars(loc.busid) ||
            has_invalid_chars(dev.serial) || has_invalid_chars(dev.user) ||
            !dev.reconnect) {
                return false;
        }

        switch (dev.iso_mode) {
        case isolation::none:
                if (!dev.user.empty()) {
                        return false;
                }
                break;
        case isolation::user:
                if (!has_sid_prefix(dev.user)) {
                        return false;
                }
                break;
        case isolation::session:
        default:
                return false;
        }

        out += std::format("host={};port={};busid={}", loc.hostname, loc.service, loc.busid);

        if (!dev.serial.empty()) {
                out += std::format(";serial={}", dev.serial);
        }

        if (dev.recv_mode == receive_mode::low_latency) {
                out += ";recv_mode=low-latency";
        } else if (dev.recv_mode != receive_mode::zero_copy) {
                return false;
        }

        if (dev.iso_mode == isolation::user) {
                out += std::format(";isolate=user;user={}", dev.user);
        }

        out.push_back('\n');
        return true;
}

std::expected<std::string, DWORD> serialize_payload(
        _In_ const std::string &caller_sid, _In_ const std::vector<device_config> &devices)
{
        if (!has_sid_prefix(caller_sid) || has_invalid_chars(caller_sid)) {
                return std::unexpected(ERROR_INVALID_PARAMETER);
        }

        auto caller_psid = parse_sid(caller_sid);
        if (!caller_psid) {
                return std::unexpected(ERROR_INVALID_SID);
        }

        std::string out = std::format("caller_sid={}\n", caller_sid);

        for (const auto &dev: devices) {
                if (!append_device_line(out, dev)) {
                        return std::unexpected(ERROR_INVALID_PARAMETER);
                }
                if (dev.iso_mode == isolation::user) {
                        auto dev_sid = parse_sid(dev.user);
                        if (!dev_sid) {
                                return std::unexpected(ERROR_INVALID_SID);
                        }
                        if (!EqualSid(dev_sid.get(), caller_psid.get())) {
                                return std::unexpected(ERROR_ACCESS_DENIED);
                        }
                }
        }

        return out;
}

struct parsed_fields
{
        bool host{};
        bool port{};
        bool busid{};
        bool serial{};
        bool recv_mode{};
        bool isolate{};
        bool user{};
};

bool assign_once(_Inout_ bool &seen, _Inout_ std::string &dst, _In_ std::string_view val)
{
        if (seen) {
                return false;
        }
        dst.assign(val);
        seen = true;
        return true;
}

bool parse_recv_mode(_Inout_ bool &seen, _Inout_ receive_mode &dst, _In_ std::string_view val) noexcept
{
        if (seen) {
                return false;
        }
        if (val == "zero-copy") {
                dst = receive_mode::zero_copy;
        } else if (val == "low-latency") {
                dst = receive_mode::low_latency;
        } else {
                return false;
        }
        seen = true;
        return true;
}

bool parse_isolation(_Inout_ bool &seen, _Inout_ isolation &dst, _In_ std::string_view val) noexcept
{
        if (seen) {
                return false;
        }
        if (val == "none") {
                dst = isolation::none;
        } else if (val == "user") {
                dst = isolation::user;
        } else {
                return false;
        }
        seen = true;
        return true;
}

bool parse_device_token(
        _Inout_ device_config &dev,
        _Inout_ parsed_fields &seen,
        _In_ std::string_view key,
        _In_ std::string_view val)
{
        if (key == "host") {
                return assign_once(seen.host, dev.location.hostname, val);
        }
        if (key == "port") {
                return assign_once(seen.port, dev.location.service, val);
        }
        if (key == "busid") {
                return assign_once(seen.busid, dev.location.busid, val);
        }
        if (key == "serial") {
                return assign_once(seen.serial, dev.serial, val);
        }
        if (key == "recv_mode") {
                return parse_recv_mode(seen.recv_mode, dev.recv_mode, val);
        }
        if (key == "isolate") {
                return parse_isolation(seen.isolate, dev.iso_mode, val);
        }
        if (key == "user") {
                return assign_once(seen.user, dev.user, val);
        }
        return false;
}

bool parse_device_line(_In_ std::string_view line, _Out_ device_config &dev)
{
        dev = {};
        parsed_fields seen;

        for (const auto part: line | std::views::split(';')) {
                std::string_view token(part.begin(), part.end());
                auto eq = token.find('=');
                if (eq == std::string_view::npos) {
                        return false;
                }

                auto key = token.substr(0, eq);
                auto val = token.substr(eq + 1);
                if (key.empty() || val.empty() || has_invalid_chars(val)) {
                        return false;
                }

                if (!parse_device_token(dev, seen, key, val)) {
                        return false;
                }
        }

        if (!(seen.host && seen.port && seen.busid)) {
                return false;
        }

        if (dev.iso_mode == isolation::user) {
                return has_sid_prefix(dev.user);
        }

        return dev.iso_mode == isolation::none && dev.user.empty();
}

bool parse_payload(
        _In_ std::string_view text,
        _Out_ std::string &caller_sid,
        _Out_ std::vector<device_config> &devices)
{
        caller_sid.clear();
        devices.clear();

        bool got_caller{};

        for (const auto raw_line: text | std::views::split('\n')) {
                std::string_view line(raw_line.begin(), raw_line.end());
                if (line.ends_with('\r')) {
                        line.remove_suffix(1);
                }
                if (line.empty()) {
                        continue;
                }

                if (!got_caller) {
                        constexpr std::string_view prefix = "caller_sid=";
                        if (!line.starts_with(prefix)) {
                                return false;
                        }
                        auto sid = line.substr(prefix.size());
                        if (!has_sid_prefix(sid) || has_invalid_chars(sid)) {
                                return false;
                        }
                        caller_sid.assign(sid);
                        got_caller = true;
                        continue;
                }

                device_config dev;
                if (!parse_device_line(line, dev)) {
                        return false;
                }
                devices.push_back(std::move(dev));
        }

        return got_caller;
}

std::expected<std::wstring, DWORD> get_self_exe_path()
{
        std::wstring path(MAX_PATH, L'\0');

        for (;;) {
                auto len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
                if (!len) {
                        return std::unexpected(GetLastError());
                }
                if (len < path.size()) {
                        path.resize(len);
                        return path;
                }
                if (path.size() >= 32768) {
                        return std::unexpected(ERROR_FILENAME_EXCED_RANGE);
                }
                path.resize(path.size() * 2);
        }
}

struct temp_file_guard
{
        std::wstring path;
        Handle handle;

        ~temp_file_guard()
        {
                handle.close();
                if (!path.empty()) {
                        DeleteFileW(path.c_str());
                }
        }
};

DWORD write_temp_payload(_In_ const std::string &data, _Inout_ temp_file_guard &guard)
{
        wchar_t dir[MAX_PATH + 1]{};
        auto dir_len = GetTempPathW(static_cast<DWORD>(std::size(dir)), dir);
        if (!dir_len || dir_len >= std::size(dir)) {
                return dir_len ? ERROR_BUFFER_OVERFLOW : GetLastError();
        }

        std::wstring_view temp_dir(dir, dir_len);
        Handle h;

        for (int attempt = 0; attempt < 8; ++attempt) {
                UUID uuid{};
                auto rpc_st = UuidCreate(&uuid);
                if (!(rpc_st == RPC_S_OK || rpc_st == RPC_S_UUID_LOCAL_ONLY)) {
                        return static_cast<DWORD>(rpc_st);
                }

                auto candidate = std::format(
                        L"{}wusbip-{:08x}-{:04x}-{:04x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}.tmp",
                        temp_dir,
                        uuid.Data1, uuid.Data2, uuid.Data3,
                        uuid.Data4[0], uuid.Data4[1], uuid.Data4[2], uuid.Data4[3],
                        uuid.Data4[4], uuid.Data4[5], uuid.Data4[6], uuid.Data4[7]);

                h.reset(CreateFileW(candidate.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                    CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr));
                if (h) {
                        guard.path = std::move(candidate);
                        break;
                }

                auto err = GetLastError();
                if (err != ERROR_FILE_EXISTS) {
                        return err;
                }
        }

        if (!h) {
                return ERROR_FILE_EXISTS;
        }

        size_t offset = 0;
        while (offset < data.size()) {
                auto chunk = static_cast<DWORD>(std::min<size_t>(data.size() - offset, MAXDWORD));
                DWORD written{};
                if (!WriteFile(h.get(), data.data() + offset, chunk, &written, nullptr)) {
                        return GetLastError();
                }
                if (!written) {
                        return ERROR_WRITE_FAULT;
                }
                offset += written;
        }

        if (!FlushFileBuffers(h.get())) {
                return GetLastError();
        }

        guard.handle = std::move(h);
        return ERROR_SUCCESS;
}

DWORD read_payload_file(
        _In_ const wchar_t *path, _Out_ std::string &data, _Out_ HLocal &owner_sd, _Out_ PSID &file_owner)
{
        data.clear();
        owner_sd.reset();
        file_owner = nullptr;

        Handle h(CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!h) {
                return GetLastError();
        }

        if (GetFileType(h.get()) != FILE_TYPE_DISK) {
                return ERROR_INVALID_PARAMETER;
        }

        PSECURITY_DESCRIPTOR raw_sd{};
        PSID owner{};
        if (auto err = GetSecurityInfo(h.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                       &owner, nullptr, nullptr, nullptr, &raw_sd);
            err != ERROR_SUCCESS) {
                return err;
        }
        owner_sd.reset(raw_sd);

        if (!(owner && IsValidSid(owner))) {
                return ERROR_INVALID_SID;
        }
        file_owner = owner;

        LARGE_INTEGER size{};
        if (!GetFileSizeEx(h.get(), &size)) {
                return GetLastError();
        }

        constexpr LONGLONG max_payload_bytes = 128 * 1024;
        if (size.QuadPart <= 0 || size.QuadPart > max_payload_bytes) {
                return ERROR_INVALID_DATA;
        }

        data.resize(static_cast<size_t>(size.QuadPart));

        size_t offset = 0;
        while (offset < data.size()) {
                auto chunk = static_cast<DWORD>(data.size() - offset);
                DWORD read_bytes{};
                if (!ReadFile(h.get(), data.data() + offset, chunk, &read_bytes, nullptr)) {
                        return GetLastError();
                }
                if (!read_bytes) {
                        return ERROR_HANDLE_EOF;
                }
                offset += read_bytes;
        }

        return ERROR_SUCCESS;
}

struct sid_deleter
{
        void operator()(_In_opt_ PSID p) const noexcept
        {
                if (p) {
                        FreeSid(p);
                }
        }
};

std::expected<std::vector<device_config>, DWORD> merge_persistent_devices(
        _In_ const std::vector<device_config> &existing,
        _In_ std::vector<device_config> desired,
        _In_ const std::string &caller_sid)
{
        auto caller_psid = parse_sid(caller_sid);
        if (!caller_psid) {
                return std::unexpected(ERROR_INVALID_SID);
        }

        std::vector<device_config> merged;
        merged.reserve(existing.size() + desired.size());

        std::set<device_location, location_ci_less> foreign_locations;
        for (const auto &d: existing) {
                if (d.iso_mode == isolation::user) {
                        auto entry_sid = parse_sid(d.user);
                        if (!entry_sid || !EqualSid(entry_sid.get(), caller_psid.get())) {
                                foreign_locations.insert(d.location);
                                merged.push_back(d);
                        }
                }
        }

        std::set<device_location, location_ci_less> desired_locations;
        for (const auto &d: desired) {
                if (d.iso_mode == isolation::user) {
                        auto entry_sid = parse_sid(d.user);
                        if (!entry_sid) {
                                return std::unexpected(ERROR_INVALID_SID);
                        }
                        if (!EqualSid(entry_sid.get(), caller_psid.get())) {
                                return std::unexpected(ERROR_ACCESS_DENIED);
                        }
                } else if (d.iso_mode == isolation::none) {
                        if (!d.user.empty()) {
                                return std::unexpected(ERROR_INVALID_DATA);
                        }
                } else {
                        return std::unexpected(ERROR_INVALID_DATA);
                }

                if (foreign_locations.contains(d.location)) {
                        return std::unexpected(ERROR_ACCESS_DENIED);
                }

                if (!d.reconnect) {
                        return std::unexpected(ERROR_INVALID_DATA);
                }

                if (!desired_locations.insert(d.location).second) {
                        return std::unexpected(ERROR_INVALID_DATA);
                }
        }

        for (auto &d: desired) {
                merged.push_back(std::move(d));
        }

        return merged;
}

} // namespace


bool usbip::is_current_process_admin() noexcept
{
        SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
        PSID raw_sid{};
        if (!AllocateAndInitializeSid(&nt_auth, 2,
                                      SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
                                      0, 0, 0, 0, 0, 0, &raw_sid)) {
                return false;
        }
        std::unique_ptr<void, sid_deleter> admins_sid(raw_sid);

        BOOL is_member{};
        return CheckTokenMembership(nullptr, admins_sid.get(), &is_member) && is_member;
}

std::expected<std::string, DWORD> usbip::get_current_user_sid()
{
        alignas(TOKEN_USER) char buf[TOKEN_USER_MAX_SIZE];

        DWORD actual{};
        if (!GetTokenInformation(GetCurrentProcessToken(), TokenUser, buf, sizeof(buf), &actual)) {
                return std::unexpected(GetLastError());
        }
        if (actual < sizeof(TOKEN_USER)) {
                return std::unexpected(ERROR_INVALID_DATA);
        }

        const auto &tu = *reinterpret_cast<const TOKEN_USER*>(buf);
        LPSTR raw_str{};
        if (!ConvertSidToStringSidA(tu.User.Sid, &raw_str)) {
                return std::unexpected(GetLastError());
        }
        HLocal sid_str(raw_str);

        return std::string(raw_str);
}

DWORD usbip::save_persistent_elevated(
        _In_opt_ HWND hwnd,
        _In_ const std::string &caller_sid,
        _In_ const std::vector<device_config> &devices)
{
        auto payload = serialize_payload(caller_sid, devices);
        if (!payload) {
                return payload.error();
        }

        temp_file_guard temp;
        if (auto err = write_temp_payload(*payload, temp)) {
                return err;
        }

        auto exe = get_self_exe_path();
        if (!exe) {
                return exe.error();
        }

        auto params = std::format(L"{} \"{}\"", set_persistent_arg, temp.path);

        SHELLEXECUTEINFOW sei {
                .cbSize = sizeof(sei),
                .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC,
                .hwnd = hwnd,
                .lpVerb = L"runas",
                .lpFile = exe->c_str(),
                .lpParameters = params.c_str(),
                .nShow = SW_HIDE,
        };

        if (!ShellExecuteExW(&sei)) {
                return GetLastError();
        }
        NullableHandle proc(sei.hProcess);
        if (!proc) {
                return ERROR_CAN_NOT_COMPLETE;
        }

        switch (WaitForSingleObject(proc.get(), 30'000)) {
        case WAIT_OBJECT_0: {
                DWORD exit_code = ERROR_CAN_NOT_COMPLETE;
                return GetExitCodeProcess(proc.get(), &exit_code) ? exit_code : GetLastError();
        }
        case WAIT_TIMEOUT:
                return ERROR_TIMEOUT;
        default:
                return GetLastError();
        }
}

DWORD usbip::run_set_persistent_helper(_In_ const wchar_t *payload_path)
{
        if (!(payload_path && *payload_path)) {
                return ERROR_INVALID_PARAMETER;
        }

        std::string raw;
        HLocal owner_sd;
        PSID file_owner{};
        if (auto err = read_payload_file(payload_path, raw, owner_sd, file_owner)) {
                return err;
        }

        std::string caller_sid;
        std::vector<device_config> desired;
        if (!parse_payload(raw, caller_sid, desired)) {
                return ERROR_INVALID_DATA;
        }

        auto caller_psid = parse_sid(caller_sid);
        if (!caller_psid) {
                return ERROR_INVALID_SID;
        }

        if (!(EqualSid(file_owner, caller_psid.get()) ||
              IsWellKnownSid(file_owner, WinBuiltinAdministratorsSid) ||
              IsWellKnownSid(file_owner, WinLocalSystemSid))) {
                return ERROR_ACCESS_DENIED;
        }

        auto vhci = vhci::open();
        if (!vhci) {
                return GetLastError();
        }

        auto existing = vhci::get_persistent(vhci.get());
        if (!existing) {
                return GetLastError();
        }

        auto merged = merge_persistent_devices(*existing, std::move(desired), caller_sid);
        if (!merged) {
                return merged.error();
        }

        return vhci::set_persistent(vhci.get(), *merged) ? ERROR_SUCCESS : GetLastError();
}
