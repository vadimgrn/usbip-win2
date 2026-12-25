/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "utils.h"
#include "resource.h"

#include <libusbip/remote.h>
#include <libusbip/win_socket.h>
#include <libusbip/format_message.h>
#include <libusbip/src/usb_ids.h>
#include <libusbip/src/file_ver.h>

#include <wx/log.h>
#include <wx/translation.h>

namespace
{

static_assert(UsbLowSpeed == 0);
static_assert(UsbFullSpeed == 1);
static_assert(UsbHighSpeed == 2);
static_assert(UsbSuperSpeed == 3);

constexpr const wchar_t *g_usb_speed_str[] { L"Low", L"Full", L"High", L"Super" }; // indexed by enum USB_DEVICE_SPEED

auto &msgtable_dll = L"resources"; // resource-only DLL that contains RT_MESSAGETABLE

auto& get_resource_module() noexcept
{
        constexpr auto flags = LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
                               LOAD_LIBRARY_AS_DATAFILE |
                               LOAD_LIBRARY_AS_IMAGE_RESOURCE;
        static usbip::HModule mod(LoadLibraryEx(msgtable_dll, nullptr, flags));
        return mod;
}

auto get_ids_data()
{
        win::Resource r(GetModuleHandle(nullptr), MAKEINTRESOURCE(IDR_USB_IDS), RT_RCDATA);
        wxASSERT(r);
        return r.str();
}

} // namespace


auto win::get_file_version() -> const FileVersion&
{
        static FileVersion v;
        wxASSERT(v);
        return v;
}

/*
 * Use for libusbip.dll errors only.
 * @see wxSysErrorMsg
 */
wxString usbip::get_last_error_msg(_In_ DWORD msg_id)
{
        auto &mod = get_resource_module();
        return wformat_message(mod.get(), msg_id);
}

auto usbip::get_vhci() -> Handle&
{
        static auto handle = vhci::open();
        return handle;
}

auto usbip::get_ids() -> const UsbIds&
{
        static UsbIds ids(get_ids_data());
        wxASSERT(ids);
        return ids;
}

bool usbip::init(_Inout_ wxString &err)
{
        wxASSERT(err.empty());

        if (!get_resource_module()) {
                auto ec = GetLastError();
                err = wxString::Format(_("Cannot load '%s.dll'\nError %lu\n%s"), msgtable_dll, ec, wformat_message(ec));
                return false;
        }

        static InitWinSock2 ws2;
        if (!ws2) {
                auto ec = GetLastError();
                err = wxString::Format(_("WSAStartup error %lu\n%s"), ec, wxSysErrorMsg(ec));
                return false;
        }

        return static_cast<bool>(get_vhci());
}

const wchar_t* usbip::get_speed_str(_In_ USB_DEVICE_SPEED speed) noexcept
{
        auto idx = static_cast<int>(speed);
        return idx >= 0 && idx < std::ssize(g_usb_speed_str) ? g_usb_speed_str[idx] : L"?";
}

std::optional<USB_DEVICE_SPEED> usbip::get_speed_val(_In_ const wxString &speed) noexcept
{
        for (int i = 0; i < std::ssize(g_usb_speed_str); ++i) {
                if (speed.IsSameAs(g_usb_speed_str[i], false)) {
                        return static_cast<USB_DEVICE_SPEED>(i);
                }
        }

        return std::nullopt;
}

auto usbip::make_imported_device(
        _In_ std::string hostname, _In_ std::string service, _In_ const usb_device &dev) -> imported_device
{
        return imported_device {
                .config = {
                        .location = {
                                .hostname = std::move(hostname),
                                .service = std::move(service),
                                .busid = dev.busid
                        },
                        .serial = {},
                },

                .devid = make_devid(dev.busnum, dev.devnum),
                .speed = dev.speed,

                .vendor = dev.idVendor,
                .product = dev.idProduct,
        };
}

wxString usbip::make_device_url(_In_ const device_location &loc)
{
        auto url = loc.hostname + ':' + loc.service + '/' + loc.busid;
        return wxString::FromUTF8(url);
}

wxString usbip::make_server_url(_In_ const device_location &loc)
{
        auto url = loc.hostname + ':' + loc.service;
        return wxString::FromUTF8(url);
}

wxString usbip::make_server_url(_In_ const wxString &hostname, _In_ const wxString &service)
{
        return hostname + L':' + service;
}

/*
 * All three bounds checks are required:
 * - pos != wxString::npos prevents (npos + 1) from wrapping around to 0.
 * - pos > 0 and pos + 1 < url.length() ensure non-empty hostname and service
 *   (rejecting malformed inputs such as ":port", "host:", or ":").
 */
bool usbip::split_server_url(_In_ const wxString &url, _Inout_ wxString &hostname, _Inout_ wxString &service)
{
        auto pos = url.find_last_of(L':');
        auto found = pos != url.npos && pos > 0 && pos + 1 < url.length();

        if (found) {
                hostname = url.substr(0, pos);
                service = url.substr(pos + 1);
        }

        return found;
}

/*
 * 25FC black medium square
 * 26AA medium white circle, 26AB medium black circle
 */
wxString usbip::to_string(_In_ state state)
{
        wxString s;

        switch (state) {
        case state::unplugged:
                s = L'\u25FB'; // white medium square
                break;
        case state::plugged:
                s = L'\u25A3'; // white square containing small black square
                break;
        default:
                s = wxString::FromAscii(vhci::get_state_str(state));
        }

        return s;
}
