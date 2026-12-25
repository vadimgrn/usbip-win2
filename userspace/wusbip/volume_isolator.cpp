/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "volume_isolator.h"

#include <libusbip/vhci.h>

#include <algorithm>
#include <cassert>

namespace
{

constexpr DWORD volume_isolation_timeout_ms = 4000;

constexpr bool matches_source(_In_ ULONG current, _In_ std::optional<ULONG> expected) noexcept
{
        return !expected || current == *expected;
}

bool contains_volume(
        _In_ const std::vector<usbip::isolated_volume> &vols,
        _In_ const usbip::isolated_volume &target) noexcept
{
        auto matches = [&target] (const auto &v) noexcept {
                return v.drive_letter == target.drive_letter && v.nt_device == target.nt_device;
        };
        return std::ranges::any_of(vols, matches);
}

} // namespace


VolumeIsolator::~VolumeIsolator()
{
        stop();
}

void VolumeIsolator::start(_In_ error_callback on_error)
{
        assert(!m_thread.joinable());
        m_on_error = std::move(on_error);
        m_thread = std::jthread([this] (std::stop_token stoken) { worker_loop(std::move(stoken)); });
}

void VolumeIsolator::stop()
{
        if (m_thread.joinable()) {
                m_thread.request_stop();
                m_cv.notify_all();
                m_thread.join();
        }
}

std::optional<std::pair<int, ULONG>> VolumeIsolator::pop_and_claim(_In_ const std::stop_token &stoken)
{
        std::unique_lock lck(m_mtx);

        while (!stoken.stop_requested()) {
                if (!m_cv.wait(lck, stoken, [this] { return !m_queue.empty(); })) {
                        return std::nullopt;
                }

                auto item = m_queue.front();
                m_queue.pop_front();

                auto [port, source_id] = item;
                if (auto it = m_isolated.find(port);
                    it != m_isolated.end() && it->second.first == source_id) {
                        continue;
                }
                if (!m_in_progress.try_emplace(port, source_id).second) {
                        continue;
                }

                return item;
        }

        return std::nullopt;
}

bool VolumeIsolator::claim_sync(_In_ int port)
{
        std::scoped_lock lck(m_mtx);
        std::erase_if(m_queue, [port] (const auto &item) { return item.first == port; });
        return !m_isolated.contains(port) && m_in_progress.try_emplace(port, 0UL).second;
}

bool VolumeIsolator::erase_in_progress(_In_ int port, _In_ std::optional<ULONG> expected_source_id)
{
        std::scoped_lock lck(m_mtx);
        auto it = m_in_progress.find(port);
        if (it != m_in_progress.end() && matches_source(it->second, expected_source_id)) {
                m_in_progress.erase(it);
                return true;
        }
        return false;
}

std::pair<DWORD, bool> VolumeIsolator::isolate_claimed(
        _In_ HANDLE vhci,
        _In_ int port,
        _In_ std::optional<ULONG> expected_source_id,
        _In_ std::stop_token stoken)
{
        auto vols = usbip::isolate_port_volumes(vhci, port, volume_isolation_timeout_ms, stoken);
        if (stoken.stop_requested()) {
                auto removed = erase_in_progress(port, expected_source_id);
                if (!expected_source_id) {
                        if (vols) {
                                usbip::cleanup_isolated_volumes(*vols);
                        }
                        if (removed) {
                                usbip::vhci::detach(vhci, port);
                        }
                }
                return {ERROR_CANCELLED, false};
        }

        if (!vols) {
                auto err = GetLastError();
                auto removed = erase_in_progress(port, expected_source_id);
                if (err == WAIT_TIMEOUT || err == ERROR_CANCELLED) {
                        return {ERROR_SUCCESS, removed};
                }
                if (removed) {
                        usbip::vhci::detach(vhci, port);
                }
                return {err, removed};
        }

        bool still_active{};
        std::vector<usbip::isolated_volume> displaced;
        {
                std::scoped_lock lck(m_mtx);
                if (auto it = m_in_progress.find(port);
                    it != m_in_progress.end() && matches_source(it->second, expected_source_id)) {
                        auto sid = it->second;
                        m_in_progress.erase(it);
                        if (auto iso = m_isolated.find(port); iso != m_isolated.end()) {
                                displaced = std::move(iso->second.second);
                                auto in_new = [&vols] (const auto &v) noexcept { return contains_volume(*vols, v); };
                                std::erase_if(displaced, in_new);
                                iso->second = { sid, std::move(*vols) };
                        } else {
                                m_isolated.emplace(port, std::pair{ sid, std::move(*vols) });
                        }
                        still_active = true;
                }
        }
        if (!still_active) {
                usbip::cleanup_isolated_volumes(*vols);
        } else if (!displaced.empty()) {
                usbip::cleanup_isolated_volumes(displaced);
        }

        return {ERROR_SUCCESS, still_active};
}

void VolumeIsolator::worker_loop(_In_ std::stop_token stoken)
{
        while (auto item = pop_and_claim(stoken)) {
                auto [port, source_id] = *item;

                auto vhci = usbip::vhci::open();
                if (!vhci) {
                        erase_in_progress(port, source_id);
                        continue;
                }

                if (auto [err, was_active] = isolate_claimed(vhci.get(), port, source_id, stoken);
                    err && was_active && m_on_error) {
                        m_on_error(port, err);
                }
        }
}

DWORD VolumeIsolator::isolate_sync(_In_ HANDLE vhci, _In_ int port, _In_ std::stop_token stoken)
{
        if (port <= 0 || !claim_sync(port)) {
                return ERROR_SUCCESS;
        }

        return isolate_claimed(vhci, port, std::nullopt, std::move(stoken)).first;
}

void VolumeIsolator::enqueue(_In_ int port, _In_ ULONG source_id)
{
        if (port <= 0) {
                return;
        }

        {
                std::scoped_lock lck(m_mtx);
                if (auto it = m_isolated.find(port); it != m_isolated.end()) {
                        if (!it->second.first) {
                                it->second.first = source_id;
                                return;
                        }
                        if (it->second.first == source_id) {
                                return;
                        }
                }
                if (auto it = m_in_progress.find(port); it != m_in_progress.end()) {
                        if (!it->second) {
                                it->second = source_id;
                                return;
                        }
                        if (it->second == source_id) {
                                return;
                        }
                }
                if (std::ranges::contains(m_queue, std::pair{port, source_id})) {
                        return;
                }
                m_queue.emplace_back(port, source_id);
        }
        m_cv.notify_one();
}

void VolumeIsolator::cleanup(_In_ int port, _In_ ULONG source_id)
{
        if (port <= 0) {
                return;
        }

        std::vector<usbip::isolated_volume> vols;
        {
                std::scoped_lock lck(m_mtx);
                std::erase_if(m_queue, [port, source_id] (const auto &item) {
                        return item.first == port && (!source_id || !item.second || item.second == source_id);
                });
                if (auto it = m_in_progress.find(port);
                    it != m_in_progress.end() && (!source_id || !it->second || it->second == source_id)) {
                        m_in_progress.erase(it);
                }
                if (auto it = m_isolated.find(port);
                    it != m_isolated.end() && (!source_id || !it->second.first || it->second.first == source_id)) {
                        vols = std::move(it->second.second);
                        m_isolated.erase(it);
                }
        }

        usbip::cleanup_isolated_volumes(vols);
}
