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

#include <unordered_set>
#include <utility>

int main(int argc, char*[])
{
        if (argc != -1) {
                return 0;
        }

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

        // win_handle.h & generic_handle.h
        Handle h;
        Handle h2(std::move(h));
        h = std::move(h2);
        [[maybe_unused]] bool eq = (h == h2);
        [[maybe_unused]] bool neq = (h != h2);
        swap(h, h2);
        [[maybe_unused]] bool valid = static_cast<bool>(h) || !h;
        [[maybe_unused]] auto raw = h.release();
        h.reset();
        h.close();
        std::unordered_set<Handle> handles;
        handles.emplace();
        NullableHandle nh;
        HModule module;
        HLocal hl;

        // win_socket.h
        InitWinSock2 ws2;
        [[maybe_unused]] bool ws2_ok = static_cast<bool>(ws2) && !ws2;
        Socket s;
        WSAEvent wevt;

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
        if (imported && !imported->empty()) {
                const auto &imp = imported->front();
                [[maybe_unused]] auto imp_port = imp.port;
                [[maybe_unused]] auto imp_devid = imp.devid;
                [[maybe_unused]] auto imp_speed = imp.speed;
                [[maybe_unused]] auto imp_vendor = imp.vendor;
                [[maybe_unused]] auto imp_product = imp.product;
                [[maybe_unused]] auto imp_reconnect = imp.config.reconnect;
        }

        device_config cfg{};
        cfg.location.hostname = "localhost";
        cfg.location.service = "3240";
        cfg.location.busid = "1-1";
        cfg.serial = "test";
        cfg.recv_mode = receive_mode::low_latency;
        cfg.recv_mode = receive_mode::zero_copy;
        cfg.reconnect = false;
        cfg.reconnect = true;
        cfg.iso_mode = isolation::none;
        cfg.iso_mode = isolation::session;
        cfg.iso_mode = isolation::user;
        cfg.user = "S-1-5-21-0-0-0-1000";

        [[maybe_unused]] auto attached_port = vhci::attach(dev.get(), cfg);
        [[maybe_unused]] auto stopped_cnt = vhci::stop_attach_attempts(dev.get(), &cfg.location);
        [[maybe_unused]] auto stopped_all = vhci::stop_attach_attempts(dev.get(), nullptr);
        [[maybe_unused]] auto detached = vhci::detach(dev.get(), 1);
        [[maybe_unused]] auto detached_all = vhci::detach(dev.get(), vhci::port_all);
        [[maybe_unused]] auto cancelled = vhci::cancel_io(dev.get());
        [[maybe_unused]] auto cancelled_ovl = vhci::cancel_io(dev.get(), nullptr);

        [[maybe_unused]] auto state_str = vhci::get_state_str(state::plugged);
        [[maybe_unused]] auto state_size = vhci::get_device_state_size();
        [[maybe_unused]] auto dev_state = vhci::get_device_state(nullptr, 0);
        if (dev_state) {
                [[maybe_unused]] auto &st_dev = dev_state->device;
                [[maybe_unused]] auto st_val = dev_state->state;
                [[maybe_unused]] auto st_src = dev_state->source_id;
        }
        [[maybe_unused]] auto read_state = vhci::read_device_state(dev.get());

        // persistent.h
        std::vector<device_config> pdevs{ cfg };
        [[maybe_unused]] auto set_pers = vhci::set_persistent(dev.get(), pdevs);
        [[maybe_unused]] auto get_pers = vhci::get_persistent(dev.get());

        // volume_isolation.h
        if (auto vols = isolate_port_volumes(dev.get(), 1); vols && !vols->empty()) {
                [[maybe_unused]] auto &nt_dev = vols->front().nt_device;
                [[maybe_unused]] auto letter = vols->front().drive_letter;
                cleanup_isolated_volumes(*vols);
        }
        if (auto vols = isolate_port_volumes(dev.get(), 1, 100, nullptr); vols && !vols->empty()) {
                [[maybe_unused]] auto &nt_dev = vols->front().nt_device;
                [[maybe_unused]] auto letter = vols->front().drive_letter;
                cleanup_isolated_volumes(*vols);
        }
#if __cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L)
        if (auto vols = isolate_port_volumes(dev.get(), 1, 100, ssrc.get_token()); vols && !vols->empty()) {
                [[maybe_unused]] auto &nt_dev = vols->front().nt_device;
        }
#endif
}

