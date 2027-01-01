/*
 * Copyright (c) 2024-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "device_columns.h"
#include "utils.h"

#include <libusbip/vhci.h>
#include <libusbip/src/usb_ids.h>

#include <wx/translation.h>

namespace
{

using namespace usbip;

/*
 * Canonical locale-independent strings persisted in wxConfig.
 * UI display strings are translated lazily inside to_string(receive_mode).
 */
constexpr auto &recv_zero_copy = L"zero-copy";
constexpr auto &recv_low_latency = L"low-latency";

constexpr auto &iso_none = L"none";
constexpr auto &iso_session = L"session";
constexpr auto &iso_user = L"user";

/*
 * @see get_cmp_key
 */
auto make_cmp_key(_In_ const device_location &loc)
{
        device_columns dc;

        get_url(dc) = make_server_url(loc);
        dc[COL_BUSID] = wxString::FromUTF8(loc.busid);

        return dc;
}

/*
 * @param vendor_id  can be zero
 * @param product_id can be zero
 */
void set_vendor_product(_Inout_ device_columns &dc, _In_ UINT16 vendor_id, _In_ UINT16 product_id)
{
        auto [vendor, product] = get_ids().find_product(vendor_id, product_id);

        for (auto [col, id, str]: { std::make_tuple(COL_VENDOR, vendor_id, vendor),
                                    std::make_tuple(COL_PRODUCT, product_id, product) }) {

                if (id) {
                        dc[col] = str.empty() ? wxString::Format(L"%04x", id) : wxString::FromUTF8(str.data(), str.size());
                }
        }
}

} // namespace


/*
 * port, vendor, product can be zero, speed can be UsbLowSpeed aka zero.
 */
bool usbip::is_empty(_In_ const imported_device &d) noexcept
{
        return !d.devid;
}

const wchar_t* usbip::to_check_string(_In_ bool checked) noexcept
{
        return checked ? L"\u2713" : wxEmptyString; // CHECK MARK, 2714 HEAVY CHECK MARK
}

bool usbip::from_check_string(_In_ const wxString &s) noexcept
{
        return !s.empty();
}

const wxString& usbip::to_string(_In_ receive_mode mode)
{
        static const wxString zero_copy(_("zero-copy"));
        static const wxString low_latency(_("low-latency"));

        return mode == receive_mode::low_latency ? low_latency : zero_copy;
}

const wchar_t* usbip::to_config_string(_In_ receive_mode mode) noexcept
{
        return mode == receive_mode::low_latency ? recv_low_latency : recv_zero_copy;
}

auto usbip::to_receive_mode(_In_ const wxString &mode) -> receive_mode
{
        return mode == recv_low_latency || mode == to_string(receive_mode::low_latency) ?
                receive_mode::low_latency : receive_mode::zero_copy;
}

const wxString& usbip::to_string(_In_ isolation mode)
{
        static const wxString none(_("none"));
        static const wxString session(_("session"));
        static const wxString user(_("user"));

        switch (mode) {
        case isolation::session:
                return session;
        case isolation::user:
                return user;
        case isolation::none:
        default:
                return none;
        }
}

const wchar_t* usbip::to_config_string(_In_ isolation mode) noexcept
{
        switch (mode) {
        case isolation::session:
                return iso_session;
        case isolation::user:
                return iso_user;
        case isolation::none:
        default:
                return iso_none;
        }
}

auto usbip::to_isolation(_In_ const wxString &mode) -> isolation
{
        if (mode == iso_session || mode == to_string(isolation::session)) {
                return isolation::session;
        }
        if (mode == iso_user || mode == to_string(isolation::user)) {
                return isolation::user;
        }
        return isolation::none;
}

auto usbip::make_device_config(_In_ const device_columns &dc) -> device_config
{
        wxString hostname;
        wxString service;
        split_server_url(get_url(dc), hostname, service);

        return device_config {
                .location {
                        .hostname = hostname.utf8_string(),
                        .service = service.utf8_string(),
                        .busid = dc[COL_BUSID].utf8_string()
                },
                .serial = dc[COL_SERIAL].utf8_string(),
                .recv_mode = to_receive_mode(dc[COL_RECEIVE_MODE]),
                .iso_mode = to_isolation(dc[COL_ISOLATION]),
                .reconnect = from_check_string(dc[COL_RECONNECT])
        };
}

auto usbip::make_device_columns(_In_ const imported_device &dev) ->
        std::pair<device_columns, unsigned int>
{
        auto res = std::make_pair(make_cmp_key(dev.config.location), 0U);
        auto& [dc, flags] = res;

        dc[COL_RECONNECT] = to_check_string(dev.config.reconnect);
        dc[COL_RECEIVE_MODE] = to_string(dev.config.recv_mode);
        dc[COL_ISOLATION] = to_string(dev.config.iso_mode);
        flags |= mkflags({COL_RECONNECT, COL_RECEIVE_MODE, COL_ISOLATION});

        if (!dev.config.serial.empty()) {
                dc[COL_SERIAL] = wxString::FromUTF8(dev.config.serial);
                flags |= mkflag(COL_SERIAL);
        }

        if (is_empty(dev)) {
                wxASSERT(!dev.devid);
                wxASSERT(!dev.speed);
                wxASSERT(!dev.vendor);
                wxASSERT(!dev.product);
                wxASSERT(!dev.port);
                return res;
        }

        dc[COL_DEVID] = wxString::Format(L"%08x", dev.devid);
        dc[COL_SPEED] = get_speed_str(dev.speed); // do not use _(), get_speed_val must return original value

        set_vendor_product(dc, dev.vendor, dev.product);
        flags |= mkflags({COL_DEVID, COL_SPEED, COL_VENDOR, COL_PRODUCT});

        if (dev.port) {
                dc[COL_PORT] = wxString::Format(L"%03d", dev.port); // XXX for proper sorting
                flags |= mkflag(COL_PORT);
        }

        return res;
}

auto usbip::make_device_columns(_In_ const device_state &st) ->
        std::pair<device_columns, unsigned int>
{
        auto ret = make_device_columns(st.device);
        auto &[dc, flags] = ret;

        dc[COL_STATE] = to_string(st.state);
        dc[COL_SOURCE_ID] = to_wxstring(st.source_id);

        flags |= mkflags({COL_STATE, COL_SOURCE_ID});
        return ret;
}

wxString usbip::to_wxstring(_In_ unsigned long source_id)
{
        static_assert(sizeof(ULONG) == sizeof(source_id));

        wxString s;
        if (source_id) {
                s = wxString::Format(L"%lx", source_id);
        }
        return s;
}
