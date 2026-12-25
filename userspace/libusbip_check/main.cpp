/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

// Test libusbip API for C++17 compatibility.

#include <resources/messages.h>
#include <libusbip/format_message.h>
#include <libusbip/win_handle.h>
#include <libusbip/win_socket.h>
#include <libusbip/output.h>
#include <libusbip/remote.h>
#include <libusbip/vhci.h>
#include <libusbip/persistent.h>
#include <libusbip/volume_isolation.h>
#include <libusbip/src/setupapi.h>
#include <libusbip/src/hkey.h>

#include <unordered_set>

int main()
{
        using namespace usbip;

        // messages.h
        static_assert(USBIP_ERROR_SUCCESS == 0);
        [[maybe_unused]] USBIP_STATUS msg_err = USBIP_ERROR_SERIAL_NUMBER;

        // output.h
        libusbip::set_debug_output([] (std::string) {});
        [[maybe_unused]] auto &dbg = libusbip::get_debug_output();

        // format_message.h
        wformat_message(ERROR_INVALID_PARAMETER);
        wformat_message(nullptr, ERROR_INVALID_PARAMETER);
        wformat_message(FORMAT_MESSAGE_FROM_SYSTEM, nullptr, ERROR_INVALID_PARAMETER, 0);
        format_message(ERROR_INVALID_PARAMETER);
        format_message(nullptr, ERROR_INVALID_PARAMETER);

        // win_handle.h
        Handle h;
        std::unordered_set<Handle> handles;
        handles.emplace();
        NullableHandle nh;
        HModule module;
        HLocal hl;

        // win_socket.h
        InitWinSock2 ws2;
        Socket s;
        WSAEvent wevt;

        // setupapi.h & hkey.h
        hdevinfo devinfo;
        HInf inf;
        HspFileQ fq;
        HKey key;

        // remote.h
        [[maybe_unused]] auto port = get_tcp_port();
        auto cancel_evt = create_cancel_event();
        [[maybe_unused]] auto cancel_evt_signaled = create_cancel_event(true);
        auto s1 = connect("", "1234");
        auto s2 = connect("", "1234", cancel_evt.get());
#if __cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L)
        std::stop_source ssrc;
        auto s3 = connect("", "1234", ssrc.get_token());
#endif
        if (s1) {
                [[maybe_unused]] auto devices = get_exportable_devices(s1.get());
                [[maybe_unused]] auto cancelled = cancel_io(s1.get());
        }

        // vhci.h
        [[maybe_unused]] auto max_serial = get_device_serial_maxlen();
        [[maybe_unused]] auto valid_serial = validate_device_serial("test");
        [[maybe_unused]] auto gen_serial = generate_device_serial();

        [[maybe_unused]] auto resolved_sid = lookup_account_name("DOMAIN\\user");
        [[maybe_unused]] auto resolved_acc = lookup_account_sid("S-1-5-21-0-0-0-1000");

        auto dev = vhci::open();
        auto dev_ovl = vhci::open(true);

        [[maybe_unused]] auto imported = vhci::get_imported_devices(dev.get());

        vhci::attach_args args{};
        args.config.location.hostname = "localhost";
        args.config.location.service = "3240";
        args.config.location.busid = "1-1";
        args.config.serial = "test";
        args.config.recv_mode = receive_mode::zero_copy;
        args.once = true;
        args.config.iso_mode = isolation::session;
        args.config.iso_mode = isolation::user;
        args.config.user = "S-1-5-21-0-0-0-1000";

        [[maybe_unused]] auto attached_port = vhci::attach(dev.get(), args);
        [[maybe_unused]] auto stopped_cnt = vhci::stop_attach_attempts(dev.get(), &args.config.location);
        [[maybe_unused]] auto stopped_all = vhci::stop_attach_attempts(dev.get(), nullptr);
        [[maybe_unused]] auto detached = vhci::detach(dev.get(), 1);
        [[maybe_unused]] auto cancelled = vhci::cancel_io(dev.get());
        [[maybe_unused]] auto cancelled_ovl = vhci::cancel_io(dev.get(), nullptr);

        [[maybe_unused]] auto state_str = vhci::get_state_str(state::plugged);
        [[maybe_unused]] auto state_size = vhci::get_device_state_size();
        [[maybe_unused]] auto dev_state = vhci::get_device_state(nullptr, 0);
        [[maybe_unused]] auto read_state = vhci::read_device_state(dev.get());

        // persistent.h
        std::vector<device_config> pdevs{ args.config };
        [[maybe_unused]] auto set_pers = vhci::set_persistent(dev.get(), pdevs);
        [[maybe_unused]] auto get_pers = vhci::get_persistent(dev.get());

        // volume_isolation.h
        if (auto vols = isolate_port_volumes(dev.get(), 1, 100, nullptr); vols && !vols->empty()) {
                [[maybe_unused]] auto &nt_dev = vols->front().nt_device;
                cleanup_isolated_volumes(*vols);
        }
#if __cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L)
        if (auto vols = isolate_port_volumes(dev.get(), 1, 100, ssrc.get_token()); vols && !vols->empty()) {
                [[maybe_unused]] auto &nt_dev = vols->front().nt_device;
        }
#endif
}

