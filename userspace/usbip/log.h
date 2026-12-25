/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <format>
#include <string_view>

namespace usbip::log
{

void init() noexcept;

void set_debug(bool enable) noexcept;
bool is_debug() noexcept;

void critical(std::string_view msg);
void vcritical(std::string_view fmt, std::format_args args);

template <typename... Args>
void critical(std::format_string<Args...> fmt, Args&&... args)
{
        vcritical(fmt.get(), std::make_format_args(args...));
}

void error(std::string_view msg);
void verror(std::string_view fmt, std::format_args args);

template <typename... Args>
void error(std::format_string<Args...> fmt, Args&&... args)
{
        verror(fmt.get(), std::make_format_args(args...));
}

void warning(std::string_view msg);
void vwarning(std::string_view fmt, std::format_args args);

template <typename... Args>
void warning(std::format_string<Args...> fmt, Args&&... args)
{
        vwarning(fmt.get(), std::make_format_args(args...));
}

void debug(std::string_view msg);
void vdebug(std::string_view fmt, std::format_args args);

template <typename... Args>
void debug(std::format_string<Args...> fmt, Args&&... args)
{
        if (is_debug()) {
                vdebug(fmt.get(), std::make_format_args(args...));
        }
}

void debug_msg(std::string_view msg);

} // namespace usbip::log
