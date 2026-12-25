/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "strconv.h"

#include <windows.h>
#include <strsafe.h>

#include <format>
#include <limits>

std::expected<std::wstring, DWORD> usbip::utf8_to_wchar(_In_ std::string_view s)
{
        if (s.empty()) {
                return std::wstring{};
        }

        if (s.size() > std::numeric_limits<int>::max()) { // guard static_cast<int>(s.size()) below
                return std::unexpected(ERROR_INVALID_PARAMETER);
        }

        auto f = [] (const auto &s, auto buf, auto cch) noexcept
        {
                return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                s.data(), static_cast<int>(s.size()), buf, cch);
        };

        auto cch = f(s, nullptr, 0);
        if (!cch) {
                return std::unexpected(GetLastError());
        }

        std::wstring ws(cch, L'\0');

        if (auto n = f(s, ws.data(), cch); !n) [[unlikely]] {
                return std::unexpected(GetLastError());
        } else if (n != cch) [[unlikely]] {
                ws.resize(n);
        }

        return ws;
}

std::expected<std::string, DWORD> usbip::wchar_to_utf8(_In_ std::wstring_view ws)
{
        if (ws.empty()) {
                return std::string{};
        }

        if (ws.size() > std::numeric_limits<int>::max()) { // guard static_cast<int>(ws.size()) below
                return std::unexpected(ERROR_INVALID_PARAMETER);
        }

        auto f = [] (const auto &ws, auto buf, auto cb) noexcept
        {
                return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, ws.data(),
                                static_cast<int>(ws.size()), buf, cb, nullptr, nullptr);
        };

        auto cb = f(ws, nullptr, 0);
        if (!cb) {
                return std::unexpected(GetLastError());
        }

        std::string s(cb, '\0');

        if (auto n = f(ws, s.data(), cb); !n) [[unlikely]] {
                return std::unexpected(GetLastError());
        } else if (n != cb) [[unlikely]] {
                s.resize(n);
        }

        return s;
}

std::wstring usbip::utf8_to_wchar_or(_In_ std::string_view s, _In_ std::optional<std::wstring_view> val)
{
        auto ws = utf8_to_wchar(s);

        if (ws) {
                //
        } else if (val) {
                ws = *val;
        } else {
                ws = std::format(L"utf8_to_wchar error {}", ws.error());
        }

        return std::move(*ws);
}

std::string usbip::wchar_to_utf8_or(_In_ std::wstring_view ws, _In_ std::optional<std::string_view> val)
{
        auto s = wchar_to_utf8(ws);

        if (s) {
                //
        } else if (val) {
                s = *val;
        } else {
                s = std::format("wchar_to_utf8 error {}", s.error());
        }

        return std::move(*s);
}

std::vector<std::wstring> usbip::split_multi_sz(_In_ std::wstring_view str)
{
        std::vector<std::wstring> v;

        while (auto pos = std::min(str.find(L'\0'), str.size())) {
                v.emplace_back(str.data(), pos);
                str.remove_prefix(std::min(pos + 1, str.size())); // skip L'\0'
        }

        return v;
}

std::wstring usbip::make_multi_sz(_In_ const std::vector<std::wstring> &v)
{
        std::wstring str;

        for (auto &s: v) {
                if (auto sub = std::wstring_view(s).substr(0, s.find(L'\0')); !sub.empty()) {
                        str += sub;
                        str += L'\0';
                }
        }

        if (str.empty()) {
                str += L'\0';
        }

        str += L'\0';
        return str;
}

std::wstring_view usbip::trim_right(_In_ std::wstring_view s, _In_ std::wstring_view chars) noexcept
{
        auto pos = s.find_last_not_of(chars);
        return pos == std::wstring_view::npos ? std::wstring_view{} : s.substr(0, pos + 1);
}

std::string_view usbip::trim_right(_In_ std::string_view s, _In_ std::string_view chars) noexcept
{
        auto pos = s.find_last_not_of(chars);
        return pos == std::string_view::npos ? std::string_view{} : s.substr(0, pos + 1);
}

std::wstring& usbip::trim_right(_Inout_ std::wstring &s, _In_ std::wstring_view chars)
{
        s.resize(trim_right(std::wstring_view(s), chars).size());
        return s;
}

std::string& usbip::trim_right(_Inout_ std::string &s, _In_ std::string_view chars)
{
        s.resize(trim_right(std::string_view(s), chars).size());
        return s;
}

/*
 * Microsoft explicitly recommends CompareStringOrdinal over CompareStringW, lstrcmpiW,
 * or CRT functions for non-linguistic comparisons (file system paths, registry values,
 * internal wire protocol tokens, XML/JSON tags).
 */
bool usbip::equal_ordinal(_In_ std::wstring_view a, _In_ std::wstring_view b, _In_ bool ignore_case) noexcept
{
        if (a.size() != b.size()) {
                return false;
        }

        if (a.empty()) {
                return true;
        }

        return a.size() <= std::numeric_limits<int>::max() &&
               CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                    b.data(), static_cast<int>(b.size()), ignore_case) == CSTR_EQUAL;
}

std::string_view usbip::to_string_view(_In_opt_ const char *s, size_t maxlen) noexcept
{
        if (size_t cch; SUCCEEDED(StringCchLengthA(s, maxlen, &cch))) {
                return {s, cch};
        }

        return {};
}
