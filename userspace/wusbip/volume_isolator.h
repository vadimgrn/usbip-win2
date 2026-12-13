/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <windows.h>
#include <libusbip/volume_isolation.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

class VolumeIsolator
{
public:
        using error_callback = std::function<void(int port, DWORD err)>;

        VolumeIsolator() = default;
        ~VolumeIsolator();

        VolumeIsolator(const VolumeIsolator&) = delete;
        VolumeIsolator& operator=(const VolumeIsolator&) = delete;

        void start(_In_ error_callback on_error);
        void stop();

        void enqueue(_In_ int port, _In_ ULONG source_id);
        DWORD isolate_sync(_In_ HANDLE vhci, _In_ int port, _In_ std::stop_token stoken);
        void cleanup(_In_ int port, _In_ ULONG source_id);

private:
        std::mutex m_mtx;
        std::condition_variable_any m_cv;
        std::deque<std::pair<int, ULONG>> m_queue;
        std::map<int, ULONG> m_in_progress;
        std::map<int, std::pair<ULONG, std::vector<usbip::isolated_volume>>> m_isolated;
        error_callback m_on_error;
        std::jthread m_thread;

        void worker_loop(_In_ std::stop_token stoken);
        std::optional<std::pair<int, ULONG>> pop_and_claim(_In_ const std::stop_token &stoken);
        bool claim_sync(_In_ int port);
        bool erase_in_progress(_In_ int port, _In_ std::optional<ULONG> expected_source_id);

        std::pair<DWORD, bool> isolate_claimed(
                _In_ HANDLE vhci,
                _In_ int port,
                _In_ std::optional<ULONG> expected_source_id,
                _In_ std::stop_token stoken);
};
