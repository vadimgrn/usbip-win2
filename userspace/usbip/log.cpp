/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "log.h"

#include <cstdio>
#include <print>
#include <windows.h>

namespace
{

bool g_debug;

bool set_color_support() noexcept
{
        auto h = GetStdHandle(STD_ERROR_HANDLE);
        if (!h || h == INVALID_HANDLE_VALUE) {
                return false;
        }

        if (DWORD mode; !GetConsoleMode(h, &mode)) {
                return false;
        } else if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) {
                //
        } else if (!SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
                return false;
        }

        return true;
}

/*
 * GetStdHandle() returns NULL (not INVALID_HANDLE_VALUE) when the process has no associated standard handles.
 */
bool has_color_support() noexcept
{
        static const auto supported = set_color_support();
        return supported;
}

void print_msg(std::string_view color_prefix, std::string_view plain_prefix, std::string_view msg)
{
        std::println(stderr, "{}: {}", has_color_support() ? color_prefix : plain_prefix, msg);
}

} // namespace


void usbip::log::init() noexcept
{
        has_color_support();
}

void usbip::log::set_debug(bool enable) noexcept
{
        g_debug = enable;
}

bool usbip::log::is_debug() noexcept
{
        return g_debug;
}

void usbip::log::critical(std::string_view msg)
{
        print_msg("\x1b[1;31mcritical\x1b[0m", "critical", msg);
}

void usbip::log::vcritical(std::string_view fmt, std::format_args args)
{
        critical(std::vformat(fmt, args));
}

void usbip::log::error(std::string_view msg)
{
        print_msg("\x1b[31merror\x1b[0m", "error", msg);
}

void usbip::log::verror(std::string_view fmt, std::format_args args)
{
        error(std::vformat(fmt, args));
}

void usbip::log::debug(std::string_view msg)
{
        if (g_debug) {
                print_msg("\x1b[36mdebug\x1b[0m", "debug", msg);
        }
}

void usbip::log::vdebug(std::string_view fmt, std::format_args args)
{
        if (g_debug) {
                debug(std::vformat(fmt, args));
        }
}

void usbip::log::debug_msg(std::string_view msg)
{
        debug(msg);
}
