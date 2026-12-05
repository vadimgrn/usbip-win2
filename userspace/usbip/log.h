/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <cstdio>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <windows.h>

namespace usbip::log
{

inline bool g_debug = false;

inline void set_debug(bool enable) noexcept
{
        g_debug = enable;
}

inline bool is_debug() noexcept
{
        return g_debug;
}

/*
 * GetStdHandle() returns NULL (not INVALID_HANDLE_VALUE) when the process has no associated standard handles.
 */
inline bool has_color_support() noexcept
{
        static const bool supported = []
        {
                auto handle = GetStdHandle(STD_ERROR_HANDLE);
                if (!handle || handle == INVALID_HANDLE_VALUE) {
                        return false;
                }

                if (DWORD mode; !GetConsoleMode(handle, &mode)) {
                        return false;
                } else if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) {
                        //
                } else if (!SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
                        return false;
                }

                return true;
        } ();

        return supported;
}

inline void init() noexcept
{
        has_color_support();
}

inline void error(std::string_view msg)
{
        if (has_color_support()) {
                std::println(stderr, "\x1b[31merror\x1b[0m: {}", msg);
        } else {
                std::println(stderr, "error: {}", msg);
        }
}

template <typename... Args>
void error(std::format_string<Args...> fmt, Args&&... args)
{
        auto msg = std::format(fmt, std::forward<Args>(args)...);
        error(std::string_view{msg});
}

inline void critical(std::string_view msg)
{
        if (has_color_support()) {
                std::println(stderr, "\x1b[1;31mcritical\x1b[0m: {}", msg);
        } else {
                std::println(stderr, "critical: {}", msg);
        }
}

template <typename... Args>
void critical(std::format_string<Args...> fmt, Args&&... args)
{
        auto msg = std::format(fmt, std::forward<Args>(args)...);
        critical(std::string_view{msg});
}

inline void debug(std::string_view msg)
{
        if (g_debug) {
                if (has_color_support()) {
                        std::println(stderr, "\x1b[36mdebug\x1b[0m: {}", msg);
                } else {
                        std::println(stderr, "debug: {}", msg);
                }
        }
}

template <typename... Args>
void debug(std::format_string<Args...> fmt, Args&&... args)
{
        if (g_debug) {
                auto msg = std::format(fmt, std::forward<Args>(args)...);
                debug(std::string_view{msg});
        }
}

inline void debug_msg(std::string_view msg)
{
        debug(msg);
}

} // namespace usbip::log
