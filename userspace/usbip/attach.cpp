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

bool attach_persistent_devices(_In_ HANDLE dev, _In_ std::stop_token stoken)
{
        auto v = vhci::get_persistent(dev);
        if (!v) {
                auto err = stoken.stop_requested() ? ERROR_CANCELLED : GetLastError();
                log::error(get_last_error_msg(err));
                return false;
        }

        auto ok = true;

        for (const auto &cfg: *v) {
                if (stoken.stop_requested()) {
                        log::error(get_last_error_msg(ERROR_CANCELLED));
                        ok = false;
                        break;
                }

                std::println("{}", cfg);

                if (stoken.stop_requested()) {
                        log::error(get_last_error_msg(ERROR_CANCELLED));
                        ok = false;
                        break;
                }

                if (!vhci::attach(dev, cfg)) {
                        auto err = stoken.stop_requested() ? ERROR_CANCELLED : GetLastError();
                        log::error(get_last_error_msg(err));
                        ok = false;
                        if (stoken.stop_requested()) {
                                break;
                        }
                }
        }

        return ok;
}

bool stop_attach_attempts(_In_ HANDLE dev, _In_opt_ const device_location *loc)
{
        auto cnt = vhci::stop_attach_attempts(dev, loc);
        auto ok = cnt >= 0;

        if (ok) {
                log::debug("{} request(s) stopped", cnt);
        } else {
                log::error(get_last_error_msg());
        }

        return ok;
}

bool attach_device(_In_ HANDLE dev, const attach_args &args, _In_ std::stop_token stoken)
{
        auto user_sid = resolve_user_sid(args.user);
        if (!user_sid) {
                log::error(get_last_error_msg(user_sid.error()));
                return false;
        }

        if (stoken.stop_requested()) {
                log::error(get_last_error_msg(ERROR_CANCELLED));
                return false;
        }

        device_config cfg {
                .location = {
                        .hostname = args.remote,
                        .service = global_args.tcp_port,
                        .busid = args.busid,
                },
                .serial = args.serial,
                .recv_mode = args.recv_mode,
                .iso_mode = args.iso_mode,
                .user = std::move(*user_sid),
                .reconnect = !args.once,
        };

        auto port = vhci::attach(dev, cfg);
        if (!port) {
                auto err = stoken.stop_requested() ? ERROR_CANCELLED : GetLastError();
                log::error(get_last_error_msg(err));
                return false;
        }

        if (args.terse) {
                std::println("{}", port);
        } else {
                std::println("successfully attached to port {}", port);
        }

        return true;
}

} // namespace


bool usbip::cmd_attach(const attach_args &args)
{
        auto dev = vhci::open();
        if (!dev) {
                log::error(get_last_error_msg());
                return false;
        }

        ctrl_c_guard guard(dev.get());

        if (args.persistent) {
                return attach_persistent_devices(dev.get(), guard.token());
        }

        if (args.stop_all) {
                return stop_attach_attempts(dev.get(), nullptr);
        }

        if (args.stop) {
                device_location loc {
                        .hostname = args.remote,
                        .service = global_args.tcp_port,
                        .busid = args.busid,
                };
                return stop_attach_attempts(dev.get(), &loc);
        }

        return attach_device(dev.get(), args, guard.token());
}
