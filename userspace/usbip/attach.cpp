/*
 * Copyright (c) 2021-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "usbip.h"
#include "ctrl_c_guard.h"
#include "strings.h"
#include "log.h"

#include <libusbip/vhci.h>
#include <libusbip/persistent.h>
#include <libusbip/volume_isolation.h>
#include <libusbip/src/strconv.h>

#include <print>

namespace
{

using namespace usbip;

std::optional<std::vector<isolated_volume>> isolate_volumes(
        _In_ HANDLE dev, _In_ int port, _In_ std::stop_token stoken)
{
        auto vols = isolate_port_volumes(dev, port, 4000, stoken);
        if (!vols) {
                auto err = stoken.stop_requested() ? ERROR_CANCELLED : GetLastError();
                if (err == WAIT_TIMEOUT) {
                        log::debug("isolate_port_volumes(port={}) timed out: {}", port, get_last_error_msg(err));
                        return std::vector<isolated_volume>{};
                }
                log::error("isolate_port_volumes(port={}) failed: {}", port, get_last_error_msg(err));
                return std::nullopt;
        }

        return vols;
}

void print_isolated_volumes(_In_ const std::vector<isolated_volume> &vols, _In_ bool terse)
{
        for (const auto &v: vols) {
                auto vol_name = v.drive_letter ?
                        std::format("{}:", static_cast<char>(v.drive_letter)) :
                        wchar_to_utf8_or(v.nt_device);

                if (!v.drive_letter) {
                        log::debug("storage volume {}: DACL restricted (no session drive letter assigned)", vol_name);
                        continue;
                }

                auto msg = std::format("storage volume {} isolated to current session (DACL restricted)", vol_name);
                if (terse) {
                        log::debug(msg);
                } else {
                        std::println("{}", msg);
                }
        }
}

std::optional<std::vector<isolated_volume>> isolate_volumes_for_attach(
        _In_ HANDLE dev, _In_ int port, _In_ std::stop_token stoken)
{
        auto vols = isolate_volumes(dev, port, std::move(stoken));
        if (!vols) {
                vhci::detach(dev, port);
        }

        return vols;
}

bool attach_persistent_devices(_In_ HANDLE dev, _In_ std::stop_token stoken)
{
        auto v = vhci::get_persistent(dev);
        if (!v) {
                auto err = stoken.stop_requested() ? ERROR_CANCELLED : GetLastError();
                log::error(get_last_error_msg(err));
                return false;
        }

        auto ok = true;
        bool cancelled_logged = false;

        for (const auto &cfg: *v) {
                if (stoken.stop_requested()) {
                        if (!cancelled_logged) {
                                log::error(get_last_error_msg(ERROR_CANCELLED));
                        }
                        ok = false;
                        break;
                }

                std::println("{}", cfg);

                if (stoken.stop_requested()) {
                        log::error(get_last_error_msg(ERROR_CANCELLED));
                        ok = false;
                        break;
                }

                if (auto port = vhci::attach(dev, { .config = cfg })) {
                        if (auto vols = isolate_volumes_for_attach(dev, port, stoken)) {
                                print_isolated_volumes(*vols, false);
                        } else {
                                cancelled_logged = stoken.stop_requested();
                                ok = false;
                        }
                } else {
                        auto err = stoken.stop_requested() ? ERROR_CANCELLED : GetLastError();
                        cancelled_logged = stoken.stop_requested();
                        log::error(get_last_error_msg(err));
                        ok = false;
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

        vhci::attach_args cmd_args {
                .config = {
                        .location = {
                                .hostname = args.remote,
                                .service = global_args.tcp_port,
                                .busid = args.busid,
                        },
                        .serial = args.serial,
                        .recv_mode = args.recv_mode,
                        .iso_mode = args.iso_mode,
                        .user = std::move(*user_sid),
                },
                .once = args.once,
        };

        auto port = vhci::attach(dev, cmd_args);
        if (!port) {
                auto err = stoken.stop_requested() ? ERROR_CANCELLED : GetLastError();
                log::error(get_last_error_msg(err));
                return false;
        }

        auto vols = isolate_volumes_for_attach(dev, port, std::move(stoken));
        if (!vols) {
                return false;
        }

        if (args.terse) {
                std::println("{}", port);
        } else {
                std::println("successfully attached to port {}", port);
        }

        print_isolated_volumes(*vols, args.terse);
        return true;
}

} // namespace


bool usbip::isolate_and_print_volumes(
        _In_ HANDLE dev, _In_ int port, _In_ bool terse, _In_ std::stop_token stoken)
{
        auto vols = isolate_volumes(dev, port, std::move(stoken));
        if (!vols) {
                return false;
        }

        print_isolated_volumes(*vols, terse);
        return true;
}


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
