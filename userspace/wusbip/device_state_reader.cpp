/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "device_state_reader.h"

#include <libusbip/remote.h>

#include <cassert>
#include <cstddef>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

namespace
{

using namespace usbip;

std::optional<device_state> read_device_state_overlapped(
        _In_ HANDLE dev,
        _Inout_ std::vector<std::byte> &buf,
        _In_ HANDLE io_evt,
        _In_ HANDLE stop_evt,
        _In_ const std::stop_token &stoken)
{
        if (stoken.stop_requested()) {
                SetLastError(ERROR_OPERATION_ABORTED);
                return std::nullopt;
        }

        if (!ResetEvent(io_evt)) {
                return std::nullopt;
        }

        DWORD actual{};
        OVERLAPPED ov { .hEvent = io_evt };

        if (!ReadFile(dev, buf.data(), static_cast<DWORD>(buf.size()), &actual, &ov)) {
                if (GetLastError() != ERROR_IO_PENDING) {
                        return std::nullopt;
                }

                HANDLE handles[] { stop_evt, io_evt };
                switch (WaitForMultipleObjects(static_cast<DWORD>(std::size(handles)), handles, false, INFINITE)) {
                case WAIT_OBJECT_0:
                        vhci::cancel_io(dev, &ov);
                        GetOverlappedResult(dev, &ov, &actual, true);
                        SetLastError(ERROR_OPERATION_ABORTED);
                        return std::nullopt;
                case WAIT_OBJECT_0 + 1:
                        if (!GetOverlappedResult(dev, &ov, &actual, false)) {
                                return std::nullopt;
                        }
                        break;
                default: {
                        auto err = GetLastError();
                        vhci::cancel_io(dev, &ov);
                        GetOverlappedResult(dev, &ov, &actual, true);
                        SetLastError(err);
                        return std::nullopt;
                }
                }
        }

        if (!actual) {
                SetLastError(ERROR_HANDLE_EOF);
                return std::nullopt;
        }

        return vhci::get_device_state(buf.data(), actual);
}

} // namespace


DeviceStateReader::DeviceStateReader(_In_ Handle read) :
        m_read(std::move(read))
{
        assert(m_read);
}

DeviceStateReader::~DeviceStateReader()
{
        stop();
}

void DeviceStateReader::start(_In_ state_callback on_state, _In_ error_callback on_error)
{
        assert(!m_thread.joinable());
        m_on_state = std::move(on_state);
        m_on_error = std::move(on_error);
        m_thread = std::jthread([this] (std::stop_token stoken) { read_loop(std::move(stoken)); });
}

void DeviceStateReader::stop()
{
        if (m_thread.joinable()) {
                m_thread.request_stop();
                m_thread.join();
        }
}

void DeviceStateReader::read_loop(_In_ std::stop_token stoken)
{
        auto io_evt = create_cancel_event();
        auto stop_evt = create_cancel_event();
        if (!(io_evt && stop_evt)) {
                if (m_on_error) {
                        m_on_error("create_cancel_event", GetLastError());
                }
                return;
        }

        std::stop_callback stop_cb(stoken, [evt = stop_evt.get()] noexcept { SetEvent(evt); });
        std::vector<std::byte> buf(vhci::get_device_state_size());

        while (!stoken.stop_requested()) {
                auto state = read_device_state_overlapped(m_read.get(), buf, io_evt.get(), stop_evt.get(), stoken);
                if (!state || stoken.stop_requested()) {
                        break;
                }
                if (m_on_state) {
                        m_on_state(std::move(*state));
                }
        }

        if (auto err = GetLastError(); !(err == ERROR_OPERATION_ABORTED || stoken.stop_requested())) {
                if (m_on_error) {
                        m_on_error("vhci::read_device_state", err);
                }
        }
}
