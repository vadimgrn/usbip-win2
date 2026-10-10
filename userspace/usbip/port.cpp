/*
 * Copyright (c) 2021-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "usbip.h"
#include "ctrl_c_guard.h"
#include "strings.h"
#include "log.h"

#include <libusbip/vhci.h>
#include <libusbip/persistent.h>

#include <print>

namespace
{

using namespace usbip;

void print(_In_ const imported_device &d)
{
        auto product = get_product(get_ids(), d.vendor, d.product);

        auto bus = static_cast<uint16_t>(d.devid >> 16);
        auto dev = static_cast<uint16_t>(d.devid & 0xFFFF);

        constexpr auto &fmt = R"(Port {:02}: device in use at {}
         {}
           -> usbip://{}:{}/{}
           -> remote bus/dev: {:03}/{:03}
           -> serial: {}
           -> mode: {}
           -> isolation: {})";

        auto &loc = d.config.location;

        std::println(fmt, d.port, get_speed_str(d.speed),
                        product,
                        loc.hostname, loc.service, loc.busid,
                        bus, dev,
                        d.config.serial,
                        to_string(d.config.recv_mode),
                        get_isolation_str(d.config));
}

} // namespace


bool usbip::cmd_port(const port_args &args)
{
        auto dev = vhci::open();
        if (!dev) {
                log::error(get_last_error_msg());
                return false;
        }

        auto devices = vhci::get_imported_devices(dev.get());
        if (!devices) {
                log::error(get_last_error_msg());
                return false;
        }

        log::debug("{} imported usb device(s)", devices->size());

        std::optional<std::vector<device_config>> persistent;
        if (args.persistent) {
                persistent.emplace();
                persistent->reserve(devices->size());
        }

        auto remaining = args.ports;
        auto header_printed = false;
        std::vector<int> map_ports;

        for (const auto &d: *devices) {
                assert(d.port);
                if (args.ports.empty() || remaining.erase(d.port)) {
                        if (!header_printed) {
                                header_printed = true;
                                std::println("Imported USB devices\n"
                                             "====================");
                        }
                        print(d);
                        if (persistent) {
                                if (d.config.iso_mode == isolation::session) {
                                        if (args.ports.empty()) {
                                                std::println(stderr,
                                                        "warning: skipping port {}: session-isolated devices cannot be stashed as persistent",
                                                        d.port);
                                        } else {
                                                log::error("port {} is session-isolated and cannot be stashed as persistent; use '--isolate user'",
                                                           d.port);
                                                return false;
                                        }
                                } else {
                                        persistent->push_back(d.config);
                                }
                        }
                        if (args.map_volumes && should_isolate_volumes_in_session(d.config)) {
                                map_ports.push_back(d.port);
                        }
                }
        }

        if (!remaining.empty()) {
                log::error("requested port(s) not found");
                return false;
        }

        if (persistent) {
                if (!vhci::set_persistent(dev.get(), *persistent)) {
                        log::error(get_last_error_msg());
                        return false;
                }
                log::debug("{} persistent device(s) stashed", persistent->size());
        }

        if (args.map_volumes) {
                ctrl_c_guard guard(dev.get());
                bool ok = true;
                for (int port: map_ports) {
                        if (guard.token().stop_requested()) {
                                ok = false;
                                break;
                        }
                        if (!isolate_and_print_volumes(dev.get(), port, false, guard.token())) {
                                if (!guard.token().stop_requested()) {
                                        vhci::detach(dev.get(), port);
                                }
                                ok = false;
                        }
                }
                return ok;
        }

        return true;
}
