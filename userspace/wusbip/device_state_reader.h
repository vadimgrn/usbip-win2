/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <windows.h>
#include <libusbip/vhci.h>

#include <functional>
#include <stop_token>
#include <thread>

class DeviceStateReader
{
public:
        using state_callback = std::function<void(usbip::device_state)>;
        using error_callback = std::function<void(const char *op, DWORD err)>;

        explicit DeviceStateReader(_In_ usbip::Handle read);
        ~DeviceStateReader();

        DeviceStateReader(const DeviceStateReader&) = delete;
        DeviceStateReader& operator=(const DeviceStateReader&) = delete;

        void start(_In_ state_callback on_state, _In_ error_callback on_error);
        void stop();

private:
        usbip::Handle m_read;
        state_callback m_on_state;
        error_callback m_on_error;
        std::jthread m_thread;

        void read_loop(_In_ std::stop_token stoken);
};
