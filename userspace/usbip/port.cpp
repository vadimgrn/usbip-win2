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
        assert(d.port > 0);
        auto product = get_product(get_ids(), d.vendor, d.product);

        auto bus = static_cast<uint16_t>(d.devid >> 16);
        auto dev = static_cast<uint16_t>(d.devid & 0xFFFF);

        constexpr auto &fmt = R"(Port {:02}: device in use at {}
         {}
           -> usbip://{}:{}/{}
           -> remote bus/dev: {:03}/{:03}
           -> serial: {}
           -> mode: {}
           -> isolation: {}
           -> reconnect: {})";

        auto &loc = d.config.location;

        std::println(fmt, d.port, get_speed_str(d.speed),
                        product,
                        loc.hostname, loc.service, loc.busid,
                        bus, dev,
                        d.config.serial,
                        to_string(d.config.recv_mode),
                        get_isolation_str(d.config),
                        d.config.reconnect ? "yes" : "no");
}

void print(_In_ const std::vector<imported_device> &devices)
{
        if (devices.empty()) {
                return;
        }

        std::println("Imported USB devices\n"
                     "====================");

        for (const auto &d: devices) {
                print(d);
        }
}

bool filter_devices(_Inout_ std::vector<imported_device> &devices, _In_ const std::set<int> &ports)
{
        if (ports.empty()) {
                return true;
        }

        auto remaining = ports;
        auto pred = [&remaining] (const imported_device &d)
        {
                assert(d.port > 0);
                return !remaining.erase(d.port);
        };

        std::erase_if(devices, pred);

        if (!remaining.empty()) {
                log::error("requested port(s) not found");
                return false;
        }

        return true;
}

bool stash_persistent(
        _In_ HANDLE dev,
        _In_ const std::vector<imported_device> &devices,
        _In_ bool explicit_ports)
{
        std::vector<device_config> persistent;
        persistent.reserve(devices.size());

        for (const auto &d: devices) {
                if (d.config.iso_mode == isolation::session) {
                        if (!explicit_ports) {
                                log::warning("skipping port {}: session-isolated devices cannot be stashed as persistent", d.port);
                                continue;
                        }
                        log::error("port {} is session-isolated and cannot be stashed as persistent; use '--isolate user'", d.port);
                        return false;
                }

                if (!d.config.reconnect) {
                        if (!explicit_ports) {
                                log::warning("skipping port {}: devices with reconnect disabled cannot be stashed as persistent", d.port);
                                continue;
                        }
                        log::error("port {} has reconnect disabled and cannot be stashed as persistent", d.port);
                        return false;
                }

                persistent.push_back(d.config);
        }

        if (!vhci::set_persistent(dev, persistent)) {
                log::error(get_last_error_msg());
                return false;
        }

        log::debug("{} persistent device(s) stashed", persistent.size());
        return true;
}

bool map_volumes(_In_ HANDLE dev, _In_ const std::vector<imported_device> &devices)
{
        ctrl_c_guard guard(dev);
        bool ok = true;

        for (const auto &d: devices) {
                if (guard.token().stop_requested()) {
                        ok = false;
                        break;
                }
                if (!isolate_and_print_volumes(dev, d.port, false, guard.token())) {
                        if (!guard.token().stop_requested()) {
                                vhci::detach(dev, d.port);
                        }
                        ok = false;
                }
        }

        return ok;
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

        if (!filter_devices(*devices, args.ports)) {
                return false;
        }

        print(*devices);

        if (args.persistent) {
                assert(!args.map_volumes);
                return stash_persistent(dev.get(), *devices, !args.ports.empty());
        }

        if (args.map_volumes) {
                return map_volumes(dev.get(), *devices);
        }

        return true;
}
