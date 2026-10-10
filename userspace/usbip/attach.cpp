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

bool isolate_volumes_for_attach(
        _In_ HANDLE dev, _In_ int port, _In_ const device_config &cfg,
        _In_ bool terse, _In_ std::stop_token stoken)
{
        if (cfg.iso_mode == isolation::none) {
                return true;
        }

        if (!should_isolate_volumes_in_session(cfg)) {
                log::debug("port {}: volume DACL/unmap handled in kernel for target user", port);
                return true;
        }

        if (!isolate_and_print_volumes(dev, port, terse, stoken)) {
                vhci::detach(dev, port);
                return false;
        }

        return true;
}

bool attach_persistent_devices(_In_ HANDLE dev, _In_ std::stop_token stoken)
{
        auto v = vhci::get_persistent(dev);
        if (!v) {
                log::error(get_last_error_msg());
                return false;
        }

        auto ok = true;

        for (const auto &cfg: *v) {
                if (stoken.stop_requested()) {
                        ok = false;
                        break;
                }

                std::println("{}", cfg);

                if (stoken.stop_requested()) {
                        log::error(get_last_error_msg(ERROR_CANCELLED));
                        ok = false;
                        break;
                }

                if (auto port = vhci::attach(dev, {cfg})) {
                        if (!isolate_volumes_for_attach(dev, port, cfg, false, stoken)) {
                                ok = false;
                        }
                } else {
                        log::error(get_last_error_msg());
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
                log::error(get_last_error_msg());
                return false;
        }

        if (args.terse) {
                std::println("{}", port);
        } else {
                std::println("successfully attached to port {}", port);
        }

        return isolate_volumes_for_attach(dev, port, cmd_args.config, args.terse, stoken);
}

} // namespace


bool usbip::should_isolate_volumes_in_session(_In_ const device_config &cfg) noexcept
{
        return cfg.iso_mode == isolation::session ||
               (cfg.iso_mode == isolation::user && (cfg.user.empty() || is_current_user_sid(cfg.user)));
}

bool usbip::isolate_and_print_volumes(
        _In_ HANDLE dev, _In_ int port, _In_ bool terse, _In_ std::stop_token stoken)
{
        auto vols = isolate_port_volumes(dev, port, 4000, stoken);
        if (!vols) {
                auto err = GetLastError();
                if (err == ERROR_CANCELLED || err == ERROR_ACCESS_DENIED || err == ERROR_INVALID_PARAMETER) {
                        log::error("isolate_port_volumes(port={}) failed: {}", port, get_last_error_msg(err));
                        return false;
                }
                log::debug("isolate_port_volumes(port={}) error: {}", port, get_last_error_msg(err));
                return true;
        }

        bool ok = true;
        for (const auto &v: *vols) {
                auto vol_name = v.drive_letter ?
                        std::format("{}:", static_cast<char>(v.drive_letter)) :
                        wchar_to_utf8_or(v.nt_device);

                if (v.dacl_error) {
                        log::error("storage volume {} isolation failed: {}",
                                   vol_name, get_last_error_msg(v.dacl_error));
                        ok = false;
                        continue;
                }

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

        return ok;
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
