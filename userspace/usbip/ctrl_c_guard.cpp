/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "ctrl_c_guard.h"

#include <libusbip/vhci.h>

#include <cassert>
#include <optional>
#include <utility>

namespace
{

/*
 * SRWLOCK is used instead of std::mutex because:
 * - AcquireSRWLockExclusive/ReleaseSRWLockExclusive never throw, matching the noexcept
 *   contracts of install(), ~ctrl_c_guard(), and the SetConsoleCtrlHandler callback.
 * - SRWLOCK_INIT guarantees constant initialization and trivial destruction (no atexit
 *   teardown), keeping the global lock safe if the OS control-handler thread runs
 *   during process startup or shutdown.
 */
class srw_exclusive_lock
{
public:
        explicit srw_exclusive_lock(_Inout_ SRWLOCK &lock) noexcept : m_lock(lock)
        {
                AcquireSRWLockExclusive(&m_lock);
        }

        ~srw_exclusive_lock() noexcept
        {
                ReleaseSRWLockExclusive(&m_lock);
        }

        srw_exclusive_lock(const srw_exclusive_lock&) = delete;
        srw_exclusive_lock& operator=(const srw_exclusive_lock&) = delete;

private:
        SRWLOCK &m_lock;
};

SRWLOCK s_lock = SRWLOCK_INIT;
HANDLE s_dev{};
std::optional<std::stop_source> s_ssrc;
const usbip::ctrl_c_guard *s_active{};

} // namespace


void usbip::ctrl_c_guard::install(_In_opt_ HANDLE dev, _In_ std::stop_source ssrc) noexcept
{
        {
                srw_exclusive_lock lck(s_lock);

                assert(!s_active && "Only one ctrl_c_guard instance can be active at a time");
                assert(!s_dev && !s_ssrc);

                s_active = this;
                s_dev = (dev == INVALID_HANDLE_VALUE) ? HANDLE{} : dev;
                s_ssrc.emplace(std::move(ssrc));
        }

        m_registered = SetConsoleCtrlHandler(handler, true);
        assert(m_registered);

        if (!m_registered) {
                srw_exclusive_lock lck(s_lock);
                s_dev = HANDLE{};
                s_ssrc.reset();
                s_active = nullptr;
        }
}

usbip::ctrl_c_guard::ctrl_c_guard()
{
        std::stop_source ssrc;
        m_token = ssrc.get_token();
        install(HANDLE{}, std::move(ssrc));
}

usbip::ctrl_c_guard::ctrl_c_guard(_In_ HANDLE dev)
{
        std::stop_source ssrc;
        m_token = ssrc.get_token();
        install(dev, std::move(ssrc));
}

usbip::ctrl_c_guard::ctrl_c_guard(_Inout_ std::stop_source &ssrc) noexcept :
        m_token(ssrc.get_token())
{
        install(HANDLE{}, ssrc);
}

usbip::ctrl_c_guard::~ctrl_c_guard() noexcept
{
        if (!m_registered) {
                return;
        }

        [[maybe_unused]] auto ok = SetConsoleCtrlHandler(handler, false);
        assert(ok);

        srw_exclusive_lock lck(s_lock);

        s_dev = HANDLE{};
        s_ssrc.reset();

        assert(s_active == this && "ctrl_c_guard destroyed out of order");
        s_active = nullptr;
}

BOOL WINAPI usbip::ctrl_c_guard::handler(DWORD ctrl_type) noexcept
{
        if (!(ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT)) {
                return false;
        }

        auto handled = false;
        std::optional<std::stop_source> ssrc;

        {
                srw_exclusive_lock lck(s_lock);

                if (s_dev) {
                        auto dev = std::exchange(s_dev, HANDLE{});
                        vhci::cancel_io(dev);
                        handled = true;
                }

                if (s_ssrc) {
                        ssrc = std::move(s_ssrc);
                        s_ssrc.reset();
                        handled = true;
                }
        }

        if (ssrc) {
                ssrc->request_stop();
        }

        return handled;
}
