/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "ctrl_c_guard.h"

#include <libusbip/vhci.h>

#include <cassert>
#include <cstdint>
#include <utility>

namespace
{

SRWLOCK s_lock = SRWLOCK_INIT;
HANDLE s_dev;
std::stop_source s_ssrc(std::nostopstate);
const usbip::ctrl_c_guard *s_active;
uint64_t s_generation;
bool s_handled;


/*
 * SRWLOCK is used instead of std::mutex because:
 * - AcquireSRWLockExclusive/ReleaseSRWLockExclusive never throw, matching the noexcept
 *   contracts of install(), ~ctrl_c_guard(), and the SetConsoleCtrlHandler callback.
 * - SRWLOCK_INIT guarantees constant initialization and trivial destruction of the lock
 *   itself (no atexit teardown), keeping synchronization safe if the OS control-handler
 *   thread runs during process startup or shutdown.
 */
class srw_exclusive_lock
{
public:
        [[nodiscard]] explicit srw_exclusive_lock(_Inout_ SRWLOCK &lock) noexcept : m_lock(lock)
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

} // namespace


void usbip::ctrl_c_guard::install(_In_opt_ HANDLE dev, _In_ std::stop_source ssrc) noexcept
{
        {
                srw_exclusive_lock lck(s_lock);

                assert(!s_active && "Only one ctrl_c_guard instance can be active at a time");
                if (s_active) {
                        return;
                }

                assert(!s_dev && !s_ssrc.stop_possible());

                s_active = this;
                s_dev = dev == INVALID_HANDLE_VALUE ? HANDLE{} : dev;
                s_ssrc = std::move(ssrc);
                s_handled = false;
                ++s_generation;
        }

        m_registered = SetConsoleCtrlHandler(handler, true);
        assert(m_registered);

        if (!m_registered) {
                srw_exclusive_lock lck(s_lock);
                if (s_active == this) {
                        s_dev = HANDLE{};
                        s_ssrc = std::stop_source(std::nostopstate);
                        s_handled = false;
                        s_active = nullptr;
                }
        }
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
        s_ssrc = std::stop_source(std::nostopstate);
        s_handled = false;

        assert(s_active == this && "ctrl_c_guard destroyed out of order");
        s_active = nullptr;
}

BOOL WINAPI usbip::ctrl_c_guard::handler(DWORD ctrl_type) noexcept
{
        if (!(ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT)) {
                return false;
        }

        bool handled{};
        bool cancel_dev{};
        uint64_t gen{};
        std::stop_source ssrc(std::nostopstate);

        {
                srw_exclusive_lock lck(s_lock);

                if (s_active && !s_handled) {
                        s_handled = true;
                        gen = s_generation;
                        cancel_dev = s_dev != HANDLE{};

                        if (s_ssrc.stop_possible()) {
                                ssrc = std::exchange(s_ssrc, std::stop_source(std::nostopstate));
                        }

                        handled = cancel_dev || ssrc.stop_possible();
                }
        }

        if (ssrc.stop_possible()) {
                ssrc.request_stop();
        }

        if (cancel_dev) {
                srw_exclusive_lock lck(s_lock);
                if (s_generation == gen && s_dev) {
                        auto dev = std::exchange(s_dev, HANDLE{});
                        // Keep s_lock held so ~ctrl_c_guard() cannot finish and let the caller close dev mid-CancelIoEx.
                        vhci::cancel_io(dev);
                }
        }

        return handled;
}
