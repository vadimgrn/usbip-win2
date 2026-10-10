/*
 * Copyright (c) 2021-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "usbip.h"
#include "resource.h"

#include <libusbip/vhci.h>
#include <libusbip/output.h>
#include <libusbip/win_handle.h>
#include <libusbip/win_socket.h>
#include <libusbip/format_message.h>

#include <libusbip/src/usb_ids.h>
#include <libusbip/src/strconv.h>
#include <libusbip/src/file_ver.h>

#include <resources/messages.h>

#include "log.h"
#include "strings.h"

#include <CLI11/CLI11.hpp>
#include <memory>
#include <print>
#include <sstream>

namespace
{

using namespace usbip;

const auto MAX_HUB_PORTS = 255; // @see drivers/usbip_ude/vhci.cpp, set_usb_ports_cnt

auto get_ids_data()
{
        win::Resource r(GetModuleHandle(nullptr), MAKEINTRESOURCE(IDR_USB_IDS), RT_RCDATA);
        assert(r);
        return r.str();
}

auto get_version()
{
        win::FileVersion fv;
        auto ver = fv.GetFileVersion();
        return wchar_to_utf8_or(ver);
}

template <typename Cmd, typename Args>
auto pack(Cmd &&cmd, std::shared_ptr<Args> args)
{
        return [cmd = std::forward<Cmd>(cmd), args = std::move(args)] {
                if (!cmd(*args)) {
                        throw CLI::RuntimeError(EXIT_FAILURE);
                }
        };
}

auto serial_validator(const std::string &serial)
{
        std::string s;
        if (!validate_device_serial(serial)) {
                s = get_last_error_msg();
                if (s.empty()) {
                        s = "invalid device serial number";
                }
        }
        return s;
}

auto add_receive_mode_option(CLI::App &app, receive_mode &mode)
{
        constexpr auto zero_copy = to_string(receive_mode::zero_copy);
        constexpr auto low_latency = to_string(receive_mode::low_latency);

        auto receive = [&mode, low_latency] (const auto &choice) noexcept
        {
                mode = choice == low_latency ? receive_mode::low_latency : receive_mode::zero_copy;
        };

        return app.add_option_function<std::string>("-m,--receive-mode", receive, "How to receive data from the network")
                ->check(CLI::IsMember({zero_copy, low_latency}))
                ->default_str(zero_copy);
}

auto add_isolate_option(CLI::App &app, isolation &mode)
{
        constexpr auto iso_none = to_string(isolation::none);
        constexpr auto iso_session = to_string(isolation::session);
        constexpr auto iso_user = to_string(isolation::user);

        auto isolate = [&mode, iso_session, iso_user] (const auto &choice) noexcept
        {
                if (choice == iso_session) {
                        mode = isolation::session;
                } else if (choice == iso_user) {
                        mode = isolation::user;
                } else {
                        mode = isolation::none;
                }
        };

        return app.add_option_function<std::string>("-i,--isolate", isolate,
                "Device isolation mode (none: shared, session: current session, user: --user or current user)")
                ->check(CLI::IsMember({iso_none, iso_session, iso_user}))
                ->default_str(iso_none);
}

void add_cmd_attach(CLI::App &app)
{
        auto r = std::make_shared<attach_args>();

        auto cmd = app.add_subcommand("attach", "Attach remote/persistent USB device(s)")
                ->callback(pack(cmd_attach, r))
                ->require_option(1);

        auto rem = cmd->add_option_group("Remote", "Attach remote USB device");

        rem->add_option("-r,--remote", r->remote, "Hostname/IP of a USB/IP server with exported USB devices")
                ->required();

        rem->add_option("-b,--bus-id", r->busid, "Bus Id of the USB device on a server")
                ->required();

        auto stop = rem->add_flag("-x,--stop", r->stop, "Stop attach attempts to this device")
                ->disable_flag_override();

        rem->add_option("--serial", r->serial, "device serial number")
                ->check(serial_validator)
                ->excludes(stop);

        rem->add_flag("-t,--terse", r->terse, "Show port number as a result")->excludes(stop);
        rem->add_flag("--once", r->once, "Do not start automatic attach attempts if cannot connect")->excludes(stop);

        add_receive_mode_option(*rem, r->recv_mode)->excludes(stop);

        auto iso = add_isolate_option(*rem, r->iso_mode)->excludes(stop);

        auto user = rem->add_option("-u,--user", r->user,
                "Windows account ([DOMAIN\\]Username or SID) for user isolation, defaults to current user")
                ->needs(iso)
                ->excludes(stop);

        rem->parse_complete_callback([r, user] {
                if (*user) {
                        if (r->iso_mode != isolation::user) {
                                throw CLI::ValidationError(user->get_name(), "can only be used with '--isolate user'");
                        }
                        if (r->user.empty()) {
                                throw CLI::ValidationError(user->get_name(), "user account cannot be empty");
                        }
                }
        });

        auto stop_all = cmd->add_option_group("Stop")
                ->add_flag("-X,--stop-all", r->stop_all, "Stop all active attach attempts")
                ->disable_flag_override();

        stop->excludes(stop_all);

        cmd->add_option_group("Persistent", "Attach persistent USB device(s)")
                ->add_flag("-s,--stashed,--persistent", r->persistent, "Attach persistent device(s) stashed by 'port --stash'")
                ->disable_flag_override();
}

void add_cmd_detach(CLI::App &app)
{
        auto r = std::make_shared<detach_args>();

        auto cmd = app.add_subcommand("detach", "Detach a remote USB device")
                ->callback(pack(cmd_detach, r))
                ->require_option(1);

        auto opt_port = cmd->add_option("-p,--port", r->port, "Hub port number the device is plugged in")
                ->check(CLI::Range(1, MAX_HUB_PORTS));

        cmd->add_option("-a,--all", "Detach all devices")
                ->each([&port = r->port] (const auto&) noexcept { port = vhci::port_all_closeonly; }) // will not be called if argument is not passed
                ->check(CLI::IsMember({"closeonly"}))
                ->expected(0, 1)
                ->excludes(opt_port);
}

void add_cmd_list(CLI::App &app)
{
        auto r = std::make_shared<list_args>();

        auto cmd = app.add_subcommand("list", "List exportable/persistent USB devices")
                ->callback(pack(cmd_list, r))
                ->require_option(1);

        cmd->add_option_group("Remote", "List exportable USB devices")
                ->add_option("-r,--remote", r->remote, "List exportable devices on a remote")
                ->required();

        cmd->add_option_group("Persistent", "List persistent USB devices")
                ->add_flag("-s,--stashed,--persistent", r->persistent, "List persistent devices stashed by 'port --stash'")
                ->disable_flag_override();
}

void add_cmd_port(CLI::App &app)
{
        auto r = std::make_shared<port_args>();

        auto cmd = app.add_subcommand("port", "Show/stash imported USB devices")
                ->callback(pack(cmd_port, r));

        auto stash = cmd->add_flag("-s,--stash,--persistent", r->persistent,
                      "Devices listed by the command will be attached every time the driver is loaded (aka persistent devices)");

        cmd->add_flag("-v,--map-volumes", r->map_volumes,
                      "Map session-local drive letters for isolated storage devices")
                ->excludes(stash);

        cmd->add_option("number", r->ports, "Hub port number")
                ->check(CLI::Range(1, MAX_HUB_PORTS))
                ->expected(1, MAX_HUB_PORTS);
}

auto &msgtable_dll = L"resources"; // resource-only DLL that contains RT_MESSAGETABLE

auto& get_resource_module() noexcept
{
        static HModule mod(LoadLibraryEx(msgtable_dll, nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR));
        return mod;
}

void init(CLI::App &app)
{
        app.set_version_flag("-V,--version", get_version);

        app.add_flag_callback("-d,--debug",
                [] {
                        log::set_debug(true);
                        libusbip::set_debug_output(log::debug_msg);
                }, "Debug output");

        app.add_option_function<uint16_t>("-t,--tcp-port",
                [] (uint16_t port) { global_args.tcp_port = std::to_string(port); },
                "TCP/IP port number of USB/IP server")
                ->check(CLI::Range(1024, USHRT_MAX))
                ->default_str(global_args.tcp_port);

        add_cmd_attach(app);
        add_cmd_detach(app);
        add_cmd_list(app);
        add_cmd_port(app);

        app.require_subcommand(1);
}

auto run(int argc, wchar_t *argv[])
{
        log::init();

        if (!get_resource_module()) {
                auto err = GetLastError();
                log::critical("can't load '{}.dll', error {:#x} {}", "resources", err, format_message(err));
                return EXIT_FAILURE;
        }

        InitWinSock2 ws2;
        if (!ws2) {
                log::critical("can't initialize Windows Sockets 2, {}", get_last_error_msg());
                return EXIT_FAILURE;
        }

        CLI::App app("USB/IP client");
        init(app);

        try {
                app.parse(argc, argv);
        } catch (const CLI::ParseError &e) {
                std::ostringstream out;
                std::ostringstream err;
                auto rc = app.exit(e, out, err);

                if (auto s = out.view(); !s.empty()) {
                        std::print(stdout, "{}", s);
                }
                if (auto s = err.view(); !s.empty()) {
                        std::print(stderr, "{}", s);
                }
                return rc;
        }

        return EXIT_SUCCESS;
}

} // namespace


std::string usbip::get_last_error_msg(DWORD msg_id)
{
        auto &mod = get_resource_module();
        return format_message(mod.get(), msg_id);
}

const UsbIds& usbip::get_ids()
{
        static UsbIds ids(get_ids_data());
        assert(ids);
        return ids;
}

int wmain(int argc, wchar_t *argv[])
{
        try {
                return run(argc, argv);
        } catch (const std::exception &e) {
                try {
                        std::println(stderr, "exception: {}", e.what());
                } catch (...) {}
                return EXIT_FAILURE;
        }
}
