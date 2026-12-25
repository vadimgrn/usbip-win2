/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include <windows.h>
#include <shlwapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <strsafe.h>

#include <libusbip/format_message.h>

#include <libusbip/src/setupapi.h>
#include <libusbip/src/strconv.h>
#include <libusbip/src/file_ver.h>

#include <CLI11/CLI11.hpp>
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <memory>
#include <optional>
#include <print>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <initguid.h>
#include <devpkey.h>

/*
 * See: devcon utility
 * https://github.com/microsoft/Windows-driver-samples/tree/master/setup/devcon
 */

namespace
{

using namespace usbip;

template <typename F>
class scope_exit
{
public:
        explicit scope_exit(F f) : m_f(std::move(f)) {}
        ~scope_exit() noexcept { if (m_active) m_f(); }
        void release() noexcept { m_active = false; }

        scope_exit(const scope_exit&) = delete;
        scope_exit& operator=(const scope_exit&) = delete;

private:
        F m_f;
        bool m_active{true};
};

struct devnode_install_args
{
        std::wstring infpath;
        std::wstring hwid;
};

struct devnode_remove_args
{
        std::wstring hwid;
        std::wstring enumerator;
        bool dry_run{};
};

struct remove_stats
{
        int matched{};
        int removed{};
};

template <typename F>
auto pack(F &&cmd)
{
        return [cmd = std::forward<F>(cmd)] {
                if (!cmd()) {
                        throw CLI::RuntimeError(EXIT_FAILURE);
                }
        };
}

void errmsg(_In_ LPCSTR api, _In_ LPCWSTR str = L"", _In_ DWORD err = GetLastError())
{
        auto mod = GetModuleHandle(L"setupapi.dll");
        auto u8_msg = format_message(mod, err);

        if (str && *str) {
                std::println(stderr, "{}({}) error {:#x} {}", api, wchar_to_utf8_or(str), err, u8_msg);
        } else {
                std::println(stderr, "{} error {:#x} {}", api, err, u8_msg);
        }

        if (err == ERROR_ACCESS_DENIED) {
                std::println(stderr, "Administrator privileges are required.");
        }
}

auto get_version()
{
        win::FileVersion fv;
        auto ver = fv.GetFileVersion();
        return wchar_to_utf8_or(ver);
}

std::string non_empty_validator(const std::string &s)
{
        return s.empty() ? "Value must not be empty" : std::string{};
}

/*
 * @return REG_MULTI_SZ
 */
auto make_hwid(_In_ std::wstring_view hwid)
{
        std::wstring s;
        s.reserve(hwid.size() + 2);
        s.append(hwid);
        s.push_back(L'\0'); // first string
        s.push_back(L'\0'); // end of the list
        return s;
}

struct device_class
{
        GUID guid{GUID_NULL};
        std::wstring name;
};

std::optional<device_class> get_class_info(_In_ PCWSTR infname)
{
        device_class cls;
        WCHAR name[MAX_CLASS_NAME_LEN];

        if (SetupDiGetINFClass(infname, &cls.guid, name, static_cast<DWORD>(std::size(name)), nullptr)) {
                cls.name = name;
                return cls;
        }

        errmsg("SetupDiGetINFClass", infname);
        return std::nullopt;
}

void remind_reboot()
{
        std::println("Reboot is required to finish setup.");
}

template <typename Visitor>
DWORD enum_device_info(_In_ HDEVINFO di, Visitor &&func)
{
        SP_DEVINFO_DATA dd{ .cbSize = sizeof(dd) };

        for (DWORD i = 0; ; ++i) {
                if (SetupDiEnumDeviceInfo(di, i, &dd)) {
                        if (func(di, dd)) {
                                return ERROR_SUCCESS;
                        }
                } else if (auto err = GetLastError(); err == ERROR_NO_MORE_ITEMS) {
                        return ERROR_SUCCESS;
                } else {
                        return err;
                }
        }
}

DWORD get_device_property(
        _In_ HDEVINFO di, _In_ SP_DEVINFO_DATA &dd,
        _In_ const DEVPROPKEY &key,
        _Out_ DEVPROPTYPE &type,
        _Inout_ std::vector<BYTE> &prop)
{
        constexpr int max_attempts = 3;
        type = DEVPROP_TYPE_EMPTY;

        for (int attempt = 0; attempt < max_attempts; ++attempt) {
                if (DWORD actual{}; // bytes
                    SetupDiGetDeviceProperty(di, &dd, &key, &type, prop.data(), static_cast<DWORD>(prop.size()), &actual, 0)) {
                        prop.resize(actual);
                        return ERROR_SUCCESS;
                } else if (auto err = GetLastError(); err == ERROR_INSUFFICIENT_BUFFER && actual > prop.size()) {
                        prop.resize(actual);
                } else {
                        prop.clear();
                        return err;
                }
        }

        prop.clear();
        return ERROR_INSUFFICIENT_BUFFER;
}

std::vector<std::wstring> get_device_hardware_ids(_In_ HDEVINFO di, _In_ SP_DEVINFO_DATA &dd)
{
        DEVPROPTYPE type = DEVPROP_TYPE_EMPTY;
        std::vector<BYTE> buf;

        if (auto err = get_device_property(di, dd, DEVPKEY_Device_HardwareIds, type, buf)) {
                if (err != ERROR_NOT_FOUND) {
                        errmsg("SetupDiGetDeviceProperty", L"HardwareIds", err);
                }
                return {};
        }

        if (type != DEVPROP_TYPE_STRING_LIST || buf.size() < sizeof(wchar_t)) {
                return {};
        }

        auto ws_view = std::wstring_view(reinterpret_cast<const wchar_t*>(buf.data()), buf.size() / sizeof(wchar_t));
        return split_multi_sz(ws_view);
}

std::optional<std::wstring> get_device_instance_id(_In_ HDEVINFO di, _In_ SP_DEVINFO_DATA &dd)
{
        DEVPROPTYPE type = DEVPROP_TYPE_EMPTY;
        std::vector<BYTE> buf;

        if (auto err = get_device_property(di, dd, DEVPKEY_Device_InstanceId, type, buf)) {
                if (err != ERROR_NOT_FOUND) {
                        errmsg("SetupDiGetDeviceProperty", L"InstanceId", err);
                }
                return std::nullopt;
        }

        if (type != DEVPROP_TYPE_STRING || buf.size() < sizeof(wchar_t)) {
                return std::nullopt;
        }
        auto str = reinterpret_cast<const wchar_t*>(buf.data());

        if (size_t cb; SUCCEEDED(StringCbLength(str, buf.size(), &cb))) {
                return std::wstring(str, cb/sizeof(*str));
        }

        return std::nullopt;
}

/*
 * @param infpath must be an absolute path
 * @see devcon, cmd/cmd_remove
 * @see devcon hwids ROOT\USBIP_WIN2\*
 */
auto install_devnode_and_driver(_In_ const devnode_install_args &r)
{
        auto cls = get_class_info(r.infpath.c_str());
        if (!cls) {
                return false;
        }

        hdevinfo dev_list(SetupDiCreateDeviceInfoList(&cls->guid, nullptr));
        if (!dev_list) {
                errmsg("SetupDiCreateDeviceInfoList", cls->name.c_str());
                return false;
        }

        SP_DEVINFO_DATA dev_data{ .cbSize = sizeof(dev_data) };

        if (!SetupDiCreateDeviceInfo(dev_list.get(), cls->name.c_str(), &cls->guid, nullptr, 0, DICD_GENERATE_ID, &dev_data)) {
                errmsg("SetupDiCreateDeviceInfo");
                return false;
        }

        auto id = make_hwid(r.hwid);
        auto id_sz = static_cast<DWORD>(id.size() * sizeof(wchar_t));

        if (!SetupDiSetDeviceRegistryProperty(dev_list.get(), &dev_data, SPDRP_HARDWAREID,
                                              reinterpret_cast<const BYTE*>(id.data()), id_sz)) {
                errmsg("SetupDiSetDeviceRegistryProperty");
                return false;
        }

        if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, dev_list.get(), &dev_data)) {
                errmsg("SetupDiCallClassInstaller");
                return false;
        }

        auto undo_register = [dev_list = dev_list.get(), &dev_data] noexcept {
                if (!SetupDiCallClassInstaller(DIF_REMOVE, dev_list, &dev_data)) {
                        auto err = GetLastError();
                        try {
                                errmsg("SetupDiCallClassInstaller", L"DIF_REMOVE", err);
                        } catch (...) {}
                }
        };
        scope_exit rollback(undo_register);

        SP_DEVINSTALL_PARAMS params{ .cbSize = sizeof(params) };

        bool reboot{};
        if (SetupDiGetDeviceInstallParams(dev_list.get(), &dev_data, &params)) {
                reboot = params.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART);
        }

        // the same as "pnputil /add-driver usbip2_ude.inf /install"

        BOOL RebootRequired{};
        if (!UpdateDriverForPlugAndPlayDevices(nullptr, r.hwid.c_str(), r.infpath.c_str(), INSTALLFLAG_FORCE, &RebootRequired)) {
                errmsg("UpdateDriverForPlugAndPlayDevices");
                return false;
        }

        rollback.release();

        if (reboot || RebootRequired) {
                remind_reboot();
        }

        return true;
}

auto uninstall_device(
        _In_ HDEVINFO di, _In_ SP_DEVINFO_DATA &dd, _In_ const devnode_remove_args &r, _Inout_ remove_stats &stats, _Inout_ bool &reboot)
{
        auto ids = get_device_hardware_ids(di, dd);
        if (ids.empty()) {
                return false;
        }

        auto found = std::ranges::any_of(ids, [&r] (const auto &id) {
                return PathMatchSpecEx(id.c_str(), r.hwid.c_str(), PMSF_NORMAL) == S_OK;
        });

        if (!found) {
                return false;
        }

        ++stats.matched;
        auto id = get_device_instance_id(di, dd);

        if (r.dry_run) {
                if (id) {
                        std::println("{}", wchar_to_utf8_or(*id));
                }
        } else if (BOOL NeedReboot{}; !DiUninstallDevice(nullptr, di, &dd, 0, &NeedReboot)) {
                errmsg("DiUninstallDevice", id ? id->c_str() : L"");
        } else {
                ++stats.removed;
                if (NeedReboot) {
                        reboot = true;
                }
        }

        return false;
}

/*
 * pnputil /remove-device /deviceid <HWID>
 * a) /remove-device is available since Windows 10 version 2004
 * b) /deviceid flag is available since Windows 11 version 21H2
 *
 * DIGCF_ALLCLASSES is used to find devices without a driver (Class = Unknown or Class = NoDriver).
 *
 * @see devcon, cmd/cmd_remove
 * @see devcon hwids ROOT\USBIP_WIN2\*
 */
auto remove_devnode(_In_ const devnode_remove_args &r)
{
        auto enumerator = r.enumerator.empty() ? nullptr : r.enumerator.c_str();

        hdevinfo di(SetupDiGetClassDevs(nullptr, enumerator, nullptr, DIGCF_ALLCLASSES));
        if (!di) {
                errmsg("SetupDiGetClassDevs");
                return false;
        }

        remove_stats stats;
        bool reboot{};
        auto f = [&r, &stats, &reboot] (auto hdi, auto &dd) { return uninstall_device(hdi, dd, r, stats, reboot); };

        auto err = enum_device_info(di.get(), f);
        if (err) {
                errmsg("SetupDiEnumDeviceInfo", L"", err);
        }

        if (reboot) {
                remind_reboot();
        }

        if (r.dry_run) {
                std::println("{} matching device(s) found.", stats.matched);
        } else {
                std::println("{} device(s) were removed.", stats.removed);
        }

        return !err && (r.dry_run ? (stats.matched > 0) : (stats.matched > 0 && stats.removed == stats.matched));
}

void add_devnode_install_cmd(_In_ CLI::App &app)
{
        auto r = std::make_shared<devnode_install_args>();
        auto cmd = app.add_subcommand("install", "Install a device node and its driver");

        cmd->add_option("infpath", r->infpath, "Path to the driver's .inf file")
                ->check(CLI::ExistingFile)
                ->required();

        cmd->add_option("hwid", r->hwid, "Hardware Id of the device")
                ->check(non_empty_validator)
                ->required();

        auto f = [r]
        {
                r->infpath = std::filesystem::absolute(r->infpath).wstring();
                return install_devnode_and_driver(*r);
        };
        cmd->callback(pack(std::move(f)));
}

void add_devnode_remove_cmd(_In_ CLI::App &app)
{
        auto r = std::make_shared<devnode_remove_args>();
        auto cmd = app.add_subcommand("remove", "Uninstall a device and remove its device nodes");

        cmd->add_option("hwid", r->hwid, "Hardware Id of the device")
                ->check(non_empty_validator)
                ->required();
        cmd->add_option("enumerator", r->enumerator, "An identifier of a Plug and Play enumerator");

        cmd->add_flag("-n,--dry-run", r->dry_run,
                      "Print InstanceId of devices that will be removed instead of removing them");

        auto f = [r] { return remove_devnode(*r); };
        cmd->callback(pack(std::move(f)));
}

int run(_In_ int argc, _Inout_ wchar_t* argv[])
{
        CLI::App app("usbip2 drivers installation utility");

        app.set_version_flag("-V,--version", get_version);

        add_devnode_install_cmd(app);
        add_devnode_remove_cmd(app);

        app.require_subcommand(1);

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


int wmain(_In_ int argc, _Inout_ wchar_t* argv[])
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
