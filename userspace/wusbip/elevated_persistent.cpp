/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "elevated_persistent.h"
#include "utils.h"

#include <libusbip/persistent.h>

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

constexpr char ascii_tolower(_In_ char ch) noexcept
{
        return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

constexpr bool equal_ascii_ci(_In_ std::string_view a, _In_ std::string_view b) noexcept
{
        return std::ranges::equal(a, b, [] (char ca, char cb) {
                return ascii_tolower(ca) == ascii_tolower(cb);
        });
}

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
            has_invalid_chars(dev.serial) || has_invalid_chars(dev.user)) {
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
        _In_ std::string_view caller_sid, _In_ const std::vector<device_config> &devices)
{
        if (!has_sid_prefix(caller_sid) || has_invalid_chars(caller_sid)) {
                return std::unexpected(ERROR_INVALID_PARAMETER);
        }

        std::string out = std::format("caller_sid={}\n", caller_sid);

        for (const auto &dev: devices) {
                if (!append_device_line(out, dev)) {
                        return std::unexpected(ERROR_INVALID_PARAMETER);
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

        ~temp_file_guard()
        {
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

        wchar_t file[MAX_PATH]{};
        if (!GetTempFileNameW(dir, L"usb", 0, file)) {
                return GetLastError();
        }
        guard.path = file;

        Handle h(CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr));
        if (!h) {
                return GetLastError();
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

        return ERROR_SUCCESS;
}

DWORD read_payload_file(_In_ const wchar_t *path, _Out_ std::string &data)
{
        data.clear();

        Handle h(CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!h) {
                return GetLastError();
        }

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

struct local_mem_deleter
{
        void operator()(_In_opt_ HLOCAL p) const noexcept
        {
                if (p) {
                        LocalFree(p);
                }
        }
};

std::expected<std::vector<device_config>, DWORD> merge_persistent_devices(
        _In_ const std::vector<device_config> &existing,
        _In_ std::vector<device_config> desired,
        _In_ std::string_view caller_sid)
{
        std::vector<device_config> merged;
        merged.reserve(existing.size() + desired.size());

        std::set<device_location> foreign_locations;
        for (const auto &d: existing) {
                if (d.iso_mode == isolation::user && !equal_ascii_ci(d.user, caller_sid)) {
                        foreign_locations.insert(d.location);
                        merged.push_back(d);
                }
        }

        for (const auto &d: desired) {
                if (foreign_locations.contains(d.location)) {
                        return std::unexpected(ERROR_ACCESS_DENIED);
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
        HANDLE raw_tok{};
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_tok)) {
                return std::unexpected(GetLastError());
        }
        Handle tok(raw_tok);

        DWORD req_sz{};
        if (!GetTokenInformation(tok.get(), TokenUser, nullptr, 0, &req_sz)) {
                if (auto err = GetLastError(); err != ERROR_INSUFFICIENT_BUFFER) {
                        return std::unexpected(err);
                }
        }

        auto buf = std::make_unique_for_overwrite<BYTE[]>(req_sz);
        if (!GetTokenInformation(tok.get(), TokenUser, buf.get(), req_sz, &req_sz)) {
                return std::unexpected(GetLastError());
        }

        const auto &tu = *reinterpret_cast<const TOKEN_USER*>(buf.get());
        char *raw_str{};
        if (!ConvertSidToStringSidA(tu.User.Sid, &raw_str)) {
                return std::unexpected(GetLastError());
        }
        std::unique_ptr<char, local_mem_deleter> sid_str(raw_str);

        return std::string(sid_str.get());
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
        Handle proc(sei.hProcess);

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
        if (auto err = read_payload_file(payload_path, raw)) {
                return err;
        }

        std::string caller_sid;
        std::vector<device_config> desired;
        if (!parse_payload(raw, caller_sid, desired)) {
                return ERROR_INVALID_DATA;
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
