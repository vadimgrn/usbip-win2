/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <stop_token>
#include <windows.h>

namespace usbip
{

/**
 * RAII guard that installs a console control handler (SetConsoleCtrlHandler)
 * to gracefully cancel long-running operations upon receiving Ctrl+C or Ctrl+Break.
 *
 * Supports cancelling either:
 * - Cooperative operations via std::stop_token (e.g. connect).
 * - Pending driver I/O on the VHCI device handle via vhci::cancel_io (e.g. attach).
 *
 * The first Ctrl+C or Ctrl+Break triggers graceful cancellation and consumes
 * the targets; a subsequent signal falls through to the default OS handler so
 * a stuck operation can still be terminated.
 *
 * Only a single instance of ctrl_c_guard may be active in the process at any
 * given time.
 */
class ctrl_c_guard
{
public:
        /**
         * Initializes an internal std::stop_source and registers the console handler.
         * Use token() to pass the cancellation token to cancellable functions.
         */
        ctrl_c_guard() : ctrl_c_guard(HANDLE{}) {}

        /**
         * Initializes an internal std::stop_source (accessible via token()) and
         * registers the console handler to cancel pending I/O on the given VHCI
         * device handle.
         * @param dev handle of the VHCI driver device
         */
        explicit ctrl_c_guard(_In_ HANDLE dev);

        /**
         * Registers the console handler to request stop on an external std::stop_source.
         * @param ssrc reference to the stop_source to request stop on
         */
        explicit ctrl_c_guard(_Inout_ std::stop_source &ssrc) noexcept;

        /**
         * Unregisters the console control handler and clears active cancellation targets.
         */
        ~ctrl_c_guard() noexcept;

        ctrl_c_guard(const ctrl_c_guard&) = delete;
        ctrl_c_guard& operator=(const ctrl_c_guard&) = delete;

        /**
         * @return std::stop_token associated with this guard
         */
        [[nodiscard]] std::stop_token token() const noexcept { return m_token; }

private:
        std::stop_token m_token;
        bool m_registered{};

        void install(_In_opt_ HANDLE dev, _In_ std::stop_source ssrc) noexcept;
        static BOOL WINAPI handler(DWORD ctrl_type) noexcept;
};

} // namespace usbip
