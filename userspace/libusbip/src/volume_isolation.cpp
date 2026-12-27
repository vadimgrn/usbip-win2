/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "volume_isolation.h"
#include "../vhci.h"

#include "dos_devices.h"
#include "port_volumes.h"
#include "output.h"
#include "stop_event.h"

#include <usbip/vhci.h>
#include <resources/messages.h>

#include <strsafe.h>

#include <algorithm>
#include <chrono>
#include <thread>

namespace
{

using namespace usbip;

constexpr DWORD win32_from_hresult(_In_ HRESULT hr) noexcept
{
        if (SUCCEEDED(hr)) {
                return ERROR_SUCCESS;
        }

        if (auto code = HRESULT_CODE(hr); code && HRESULT_FACILITY(hr) == FACILITY_WIN32) {
                return code;
        }

        return ERROR_CAN_NOT_COMPLETE;
}

/*
 * Waits for the specified duration or until cancel_event is signaled.
 * @return ERROR_SUCCESS if the sleep timed out, ERROR_CANCELLED if signaled,
 *         or a Win32 error code on failure.
 */
DWORD sleep_or_cancel(_In_ DWORD ms, _In_opt_ HANDLE cancel_event) noexcept
{
        if (!cancel_event) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                return ERROR_SUCCESS;
        }

        switch (WaitForSingleObject(cancel_event, ms)) {
        case WAIT_TIMEOUT:
                return ERROR_SUCCESS;
        case WAIT_OBJECT_0:
                return ERROR_CANCELLED;
        case WAIT_FAILED:
                return GetLastError();
        default:
                return ERROR_INVALID_HANDLE;
        }
}

DWORD remaining_sleep_ms(
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_ std::chrono::steady_clock::time_point now,
        _In_ DWORD max_ms) noexcept
{
        auto rem = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
        return rem <= 0 ? 0 : static_cast<DWORD>(std::min<long long>(rem, max_ms));
}

/*
 * Repeatedly invokes `probe()` until it returns a ready result (non-nullopt) or error,
 * `cancel_event` is signaled (ERROR_CANCELLED), or `deadline` expires (WAIT_TIMEOUT).
 */
template<typename Fn>
auto poll_until(
        _In_ Fn &&probe,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_ DWORD interval_ms,
        _In_opt_ HANDLE cancel_event)
        -> std::expected<typename std::invoke_result_t<Fn&>::value_type::value_type, DWORD>
{
        for (;;) {
                if (auto err = check_cancelled(cancel_event)) {
                        return std::unexpected(err);
                }

                auto res = probe();
                if (!res) {
                        return std::unexpected(res.error());
                }

                if (auto &r = *res) {
                        return std::move(*r);
                }

                auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                        return std::unexpected(WAIT_TIMEOUT);
                }

                if (auto ms = remaining_sleep_ms(deadline, now, interval_ms);
                    auto err = sleep_or_cancel(ms, cancel_event)) {
                        return std::unexpected(err);
                }
        }
}

DWORD isolate_volume_kernel(
        _In_ HANDLE vhci, _In_ int port, _In_ const std::wstring &nt_device, _Inout_ wchar_t &drive_letter)
{
        vhci::ioctl::isolate_port_volume req {
                .drive_letter = drive_letter,
                .port = port,
        };
        req.size = sizeof(req);

        if (auto hr = StringCchCopy(req.nt_device, std::size(req.nt_device), nt_device.c_str()); FAILED(hr)) {
                libusbip::output("StringCchCopy error {:#x}", static_cast<ULONG>(hr));
                return win32_from_hresult(hr);
        }

        constexpr auto outlen = req.output_size();

        if (DWORD bytes_returned; // must be set if the last arg is NULL
            !DeviceIoControl(vhci, vhci::ioctl::ISOLATE_PORT_VOLUME,
                             &req, sizeof(req), &req, outlen, &bytes_returned, nullptr)) {

                auto err = GetLastError();
                libusbip::output(L"DeviceIoControl(ISOLATE_PORT_VOLUME, port={}, '{}') error {}", port, nt_device, err);
                return err;
        } else if (bytes_returned != outlen) [[unlikely]] {
                libusbip::output(L"DeviceIoControl(ISOLATE_PORT_VOLUME, port={}, '{}') returned {} bytes (expected {})",
                                 port, nt_device, bytes_returned, outlen);
                return USBIP_ERROR_DRIVER_RESPONSE;
        } else if (!drive_letter) {
                drive_letter = req.drive_letter;
        }

        return ERROR_SUCCESS;
}

constexpr bool is_transient_volume_error(_In_ DWORD err) noexcept
{
        switch (err) {
        case ERROR_NOT_READY:
        case ERROR_BUSY:
        case ERROR_SHARING_VIOLATION:
        case ERROR_MEDIA_CHANGED:
                return true;
        }
        return false;
}

constexpr bool is_missing_volume_error(_In_ DWORD err) noexcept
{
        switch (err) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_DEV_NOT_EXIST:
        case ERROR_DEVICE_NOT_CONNECTED:
        case ERROR_DEVICE_REMOVED:
                return true;
        }
        return false;
}

constexpr const char *to_string(_In_ vhci::port_storage st) noexcept
{
        switch (st) {
        case vhci::port_storage::detached:
                return "detached";
        case vhci::port_storage::not_isolated:
                return "not isolated for this session";
        case vhci::port_storage::non_storage:
                return "non-storage";
        case vhci::port_storage::maybe_storage:
                return "maybe-storage";
        }
        return "unknown";
}

std::expected<bool, DWORD> is_port_maybe_storage(
        _In_ HANDLE vhci, _In_ int port, _In_opt_ const char *skip_action = nullptr)
{
        auto st = vhci::get_port_storage(vhci, port);
        if (!st) {
                return std::unexpected(st.error());
        }

        if (*st != vhci::port_storage::maybe_storage) {
                if (skip_action) {
                        libusbip::output("Port {} device is {}; skipping {}", port, to_string(*st), skip_action);
                }
                return false;
        }

        return true;
}

/*
 * Polls `query()` until it yields a non-empty result or the port is no longer maybe_storage,
 * then sleeps briefly (up to 400 ms) so additional sibling devices/volumes can settle before
 * taking a final snapshot.
 */
template<typename QueryFn>
auto wait_for_port_items(
        _In_ HANDLE vhci, _In_ int port, _In_ QueryFn &&query,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_opt_ HANDLE cancel_event)
        -> std::expected<typename std::invoke_result_t<QueryFn&>::value_type, DWORD>
{
        using T = typename std::invoke_result_t<QueryFn&>::value_type;

        auto probe = [vhci, port, &query] -> std::expected<std::optional<T>, DWORD>
        {
                if (auto res = query(); !res) {
                        return std::unexpected(res.error());
                } else if (!res->empty()) {
                        return std::move(*res);
                }

                if (auto maybe = is_port_maybe_storage(vhci, port, "volume wait"); !maybe) {
                        return std::unexpected(maybe.error());
                } else if (!*maybe) {
                        return T{};
                }

                return std::nullopt;
        };

        auto res = poll_until(probe, deadline, 200, cancel_event);
        if (!res || res->empty()) {
                return res;
        }

        auto ms = remaining_sleep_ms(deadline, std::chrono::steady_clock::now(), 400);
        if (!ms) {
                return res;
        }

        if (auto err = sleep_or_cancel(ms, cancel_event)) {
                return std::unexpected(err);
        }

        if (auto updated = query()) {
                if (!updated->empty()) {
                        return updated;
                }

                if (auto maybe = is_port_maybe_storage(vhci, port); !maybe) {
                        return std::unexpected(maybe.error());
                } else if (!*maybe) {
                        return T{};
                }
        }

        return res;
}

std::expected<port_storage_devices, DWORD> wait_for_port_storage_devices(
        _In_ HANDLE vhci, _In_ int port,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_opt_ HANDLE cancel_event)
{
        auto vhci_devinst = get_vhci_devinst();
        if (!vhci_devinst) {
                return std::unexpected(vhci_devinst.error());
        }

        auto query = [dev = *vhci_devinst, port]
        {
                return get_port_storage_devices(dev, port);
        };

        return wait_for_port_items(vhci, port, query, deadline, cancel_event);
}

std::expected<std::vector<std::wstring>, DWORD> wait_for_disk_volumes(
        _In_ HANDLE vhci, _In_ int port,
        _In_ const std::vector<DWORD> &disks,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_opt_ HANDLE cancel_event)
{
        if (disks.empty()) {
                return std::vector<std::wstring>{};
        }

        auto query = [&disks] { return get_volumes_for_disks(disks, false); };
        return wait_for_port_items(vhci, port, query, deadline, cancel_event);
}

std::expected<std::vector<std::wstring>, DWORD> wait_for_port_volumes(
        _In_ HANDLE vhci, _In_ int port,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_opt_ HANDLE cancel_event)
{
        auto devs = wait_for_port_storage_devices(vhci, port, deadline, cancel_event);
        if (!devs) {
                return std::unexpected(devs.error());
        }

        std::vector<std::wstring> result;

        if (!devs->disks.empty()) {

                auto disk_deadline = deadline;
                if (!devs->cdroms.empty()) {
                        auto now = std::chrono::steady_clock::now();
                        if (now < deadline) {
                                disk_deadline = now + (deadline - now)/2;
                        }
                }

                auto vols = wait_for_disk_volumes(vhci, port, devs->disks, disk_deadline, cancel_event);
                if (!vols) {
                        if (vols.error() != WAIT_TIMEOUT || devs->cdroms.empty()) {
                                return std::unexpected(vols.error());
                        }
                        libusbip::output("wait_for_disk_volumes timed out; continuing with CD-ROM volume(s)");
                } else {
                        result = std::move(*vols);
                }
        }

        for (auto &cd: format_cdrom_devices(devs->cdroms)) {
                result.push_back(std::move(cd));
        }

        return result;
}

struct volume_state
{
        isolated_volume vol;
        bool hardened{};
        DWORD dacl_error{ERROR_SUCCESS};
        bool pending{true};
};

std::vector<isolated_volume> extract_volumes(_Inout_ std::vector<volume_state> &states)
{
        std::vector<isolated_volume> volumes;
        volumes.reserve(states.size());

        for (auto &st: states) {
                volumes.push_back(std::move(st.vol));
        }

        return volumes;
}

DWORD isolate_volume_step(
        _In_ HANDLE dev, _In_ int port,
        _Inout_ volume_state &st,
        _Inout_ std::optional<std::chrono::steady_clock::time_point> &first_mapped_time)
{
        wchar_t letter{};

        if (auto err = isolate_volume_kernel(dev, port, st.vol.nt_device, letter)) {

                if (is_missing_volume_error(err)) {
                        st.dacl_error = ERROR_SUCCESS;
                        st.pending = false;
                        return ERROR_SUCCESS;
                }

                if (is_transient_volume_error(err)) {
                        if (!st.hardened) {
                                st.dacl_error = err;
                        }
                        return ERROR_SUCCESS;
                }

                if (!st.hardened) {
                        libusbip::output(L"Volume '{}' DACL hardening failed: error {}",
                                         st.vol.nt_device, err);
                        return err;
                }

                st.pending = false;
                return ERROR_SUCCESS;
        }

        st.hardened = true;
        st.dacl_error = ERROR_SUCCESS;

        if (letter) {
                if (define_session_drive_letter(letter, st.vol.nt_device)) {
                        st.vol.drive_letter = letter;
                }
                if (!first_mapped_time) {
                        first_mapped_time = std::chrono::steady_clock::now();
                }
                st.pending = false;
        }

        return ERROR_SUCCESS;
}

std::expected<std::vector<isolated_volume>, DWORD> isolate_volumes(
        _In_ HANDLE dev,
        _In_ int port,
        _Inout_ std::vector<std::wstring> &nt_devices,
        _In_ std::chrono::steady_clock::time_point deadline,
        _In_ unsigned long timeout_ms,
        _In_opt_ HANDLE cancel_event)
{
        std::vector<volume_state> states;
        states.reserve(nt_devices.size());

        for (auto &nt: nt_devices) {
                states.push_back(volume_state{
                        .vol = isolated_volume{ .nt_device = std::move(nt) },
                });
        }

        auto fail = [&states] (DWORD err) -> std::unexpected<DWORD>
        {
                cleanup_isolated_volumes(extract_volumes(states));
                return std::unexpected(err);
        };

        auto isolate_deadline = deadline;
        if (timeout_ms) {
                auto min_budget = std::chrono::milliseconds(std::min<unsigned long>(timeout_ms, 1000));
                isolate_deadline = std::max(deadline, std::chrono::steady_clock::now() + min_budget);
        }

        std::optional<std::chrono::steady_clock::time_point> first_mapped_time;

        for (;;) {
                if (auto err = check_cancelled(cancel_event)) {
                        return fail(err);
                }

                bool has_pending = false;
                bool all_hardened = true;

                for (auto &st: states) {
                        if (!st.pending) {
                                continue;
                        }
                        if (auto err = isolate_volume_step(dev, port, st, first_mapped_time)) {
                                return fail(err);
                        }
                        if (st.pending) {
                                has_pending = true;
                                all_hardened = all_hardened && st.hardened;
                        }
                }

                if (!has_pending) {
                        break;
                }

                auto effective_deadline = first_mapped_time && all_hardened ?
                        std::min(isolate_deadline, *first_mapped_time + std::chrono::milliseconds(500)) :
                        isolate_deadline;

                auto now = std::chrono::steady_clock::now();
                if (now >= effective_deadline) {
                        break;
                }

                if (auto err = sleep_or_cancel(remaining_sleep_ms(effective_deadline, now, 50), cancel_event)) {
                        return fail(err);
                }
        }

        for (const auto &st: states) {
                if (st.dacl_error) {
                        libusbip::output(L"Volume '{}' DACL hardening failed: error {}",
                                         st.vol.nt_device, st.dacl_error);
                        return fail(st.dacl_error);
                }
        }

        return extract_volumes(states);
}

} // namespace


/*
 * Discovers and isolates storage volumes associated with a USB port.
 *
 * Safe to call unconditionally after vhci::attach() returns a valid port (> 0);
 * returns immediately with an empty vector if the port is not isolated for the
 * calling session/user, is detached, or is already known to be non-storage.
 *
 * Privileged volume isolation (\GLOBAL?? drive letter removal and volume/disk DACL
 * hardening) is performed in kernel mode by the VHCI driver via ISOLATE_PORT_VOLUME
 * (in addition to automatic kernel PnP volume arrival DACL hardening), so standard
 * non-admin users receive full isolation while this function creates the session-local
 * DosDevices drive letter in the caller's interactive session.
 */
auto usbip::isolate_port_volumes(
        _In_ HANDLE dev,
        _In_ int port,
        _In_ unsigned long timeout_ms,
        _In_opt_ HANDLE cancel_event) -> std::optional<std::vector<isolated_volume>>
{
        if (port <= 0) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return std::nullopt;
        }

        if (check_cancelled(cancel_event)) {
                return std::nullopt;
        }

        if (auto maybe = is_port_maybe_storage(dev, port, "volume isolation"); !maybe) {
                SetLastError(maybe.error());
                return std::nullopt;
        } else if (!*maybe) {
                return std::vector<isolated_volume>{};
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

        auto vols = wait_for_port_volumes(dev, port, deadline, cancel_event);
        if (!vols) {
                SetLastError(vols.error());
                return std::nullopt;
        }

        if (vols->empty()) {
                return std::vector<isolated_volume>{};
        }

        if (auto isolated = isolate_volumes(dev, port, *vols, deadline, timeout_ms, cancel_event)) {
                return std::move(*isolated);
        } else {
                SetLastError(isolated.error());
                return std::nullopt;
        }
}

std::optional<std::vector<usbip::isolated_volume>> usbip::isolate_port_volumes(
        _In_ HANDLE dev, _In_ int port, _In_ unsigned long timeout_ms, _In_ std::stop_token stoken)
{
        if (auto evt = stop_event(stoken)) {
                return isolate_port_volumes(dev, port, timeout_ms, evt.get());
        }

        return std::nullopt;
}

bool usbip::cleanup_port_volumes(_In_ int port)
{
        if (port <= 0) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return false;
        }

        auto vhci_devinst = get_vhci_devinst();
        if (!vhci_devinst) {
                SetLastError(vhci_devinst.error());
                return false;
        }

        auto disks = get_storage_devices_for_port(*vhci_devinst, port, GUID_DEVINTERFACE_DISK);
        auto cdroms = get_storage_devices_for_port(*vhci_devinst, port, GUID_DEVINTERFACE_CDROM);

        DWORD err = ERROR_SUCCESS;

        if (!disks) {
                err = disks.error();
        } else if (!disks->empty()) {
                if (auto volumes = get_volumes_for_disks(*disks, true)) {
                        remove_volumes_drive_letters(*volumes);
                } else {
                        err = volumes.error();
                }
        }

        if (!cdroms) {
                if (!err) {
                        err = cdroms.error();
                }
        } else {
                remove_volumes_drive_letters(format_cdrom_devices(*cdroms));
        }

        if (err) {
                SetLastError(err);
        }

        return !err;
}
