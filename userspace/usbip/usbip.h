/*
 * Copyright (c) 2021-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libusbip/vhci.h>
#include <libusbip/remote.h>

#include <set>
#include <stop_token>
#include <string>

namespace usbip
{

class UsbIds;
const UsbIds& get_ids();

std::string get_last_error_msg(DWORD msg_id = GetLastError());

struct global_args
{
        std::string tcp_port = get_tcp_port();
};
inline global_args global_args;

struct attach_args
{
        // --remote
        std::string remote;
        std::string busid;
        std::string serial;
        bool terse{};
        bool stop{};
        bool once{};
        receive_mode recv_mode = receive_mode::zero_copy;
        isolation iso_mode = isolation::none;
        std::string user;

        // --persistent,--stashed
        bool persistent{};

        // --stop-all
        bool stop_all{};
};
bool cmd_attach(const attach_args &args);

struct detach_args
{
        int port = vhci::port_all;
};
bool cmd_detach(const detach_args &args);

struct list_args
{
        // --remote
        std::string remote;

        // --persistent,--stashed
        bool persistent{};
};
bool cmd_list(const list_args &args);

struct port_args
{
        std::set<int> ports;
        bool persistent{};
        bool map_volumes{};
};
bool cmd_port(const port_args &args);

bool should_isolate_volumes_in_session(_In_ const device_config &cfg) noexcept;
bool isolate_and_print_volumes(_In_ HANDLE dev, _In_ int port, _In_ bool terse, _In_ std::stop_token stoken);

} // namespace usbip
