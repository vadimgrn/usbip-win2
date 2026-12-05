/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include "../dllspec.h"

#include <cstdint>
#include <memory>
#include <string_view>
#include <tuple>
#include <utility>

#include <windows.h>

namespace win
{

class Resource
{
public:
        USBIP_API Resource(_In_opt_ HMODULE hModule, _In_ LPCTSTR name, _In_ LPCTSTR type);
        USBIP_API ~Resource();

        Resource(const Resource&) = delete;
        Resource& operator =(const Resource&) = delete;

        USBIP_API Resource(Resource&& obj) noexcept;
        USBIP_API Resource& operator =(Resource&& obj) noexcept;

        USBIP_API explicit operator bool() const noexcept;
        auto operator!() const noexcept { return !bool(*this); }

        USBIP_API DWORD load(_In_opt_ HMODULE hModule, _In_ LPCTSTR name, _In_ LPCTSTR type);

        USBIP_API void* data() const noexcept;
        USBIP_API DWORD size(HMODULE hModule) const noexcept;

        USBIP_API std::string_view str() const noexcept;

private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
};

} // namespace win


namespace usbip
{

class UsbIds
{
public:
        USBIP_API UsbIds() noexcept;

        /**
         * @param content Buffer containing usb.ids data. Must outlive this UsbIds instance.
         */
        USBIP_API explicit UsbIds(std::string_view content);
        USBIP_API ~UsbIds();

        UsbIds(const UsbIds&) = delete;
        UsbIds& operator =(const UsbIds&) = delete;

        USBIP_API UsbIds(UsbIds&& obj) noexcept;
        USBIP_API UsbIds& operator =(UsbIds&& obj) noexcept;

        [[nodiscard]] USBIP_API explicit operator bool() const noexcept;
        [[nodiscard]] bool operator!() const noexcept { return !bool(*this); }

        /**
         * @param content Buffer containing usb.ids data. Must outlive this UsbIds instance.
         */
        USBIP_API void load(std::string_view content);

        [[nodiscard]] USBIP_API std::pair<std::string_view, std::string_view>
                find_product(uint16_t vid, uint16_t pid) const noexcept;

        [[nodiscard]] USBIP_API std::tuple<std::string_view, std::string_view, std::string_view>
                find_class_subclass_proto(uint8_t class_id, uint8_t subclass_id, uint8_t prot_id) const noexcept;
private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
};

} // namespace usbip
