/*
 * Copyright (c) 2021-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <cstddef>
#include <guiddef.h>

#ifdef _KERNEL_MODE
  #include <wdm.h>
  #include <minwindef.h>
#else
  #include <windows.h>
  #include <winioctl.h>
#endif

#include "ch9.h"
#include "consts.h"
#include "offsetof_ex.h"

/*
 * Strings encoding is UTF8. 
 */

namespace usbip
{

/**
 * Check that the string consists only of ASCII alphanumeric characters.
 * @param s null-ternimated ASCII string
 * @param maxlen max buffer size
 * @return < 0 if parameters/characters are invalid,
 *         otherwise the same as strnlen(s, maxlen)
 */
constexpr SSIZE_T is_ascii_alnum(_In_opt_ const char *s, SSIZE_T maxlen) noexcept;

constexpr auto is_ascii(unsigned char ch) noexcept { return ch < 0x80; }

/*
 * @see ntifs.h, struct SID
 */
struct sid_blob
{
        ULONG length; // data[length]
        UCHAR data[68]; // SECURITY_MAX_SID_SIZE, ntifs.h
};

} // namespace usbip


namespace usbip::vhci
{

DEFINE_GUID(GUID_DEVINTERFACE_USBIP_VHCI,
        0xB4030C06, 0xDC5F, 0x4FCC, 0x87, 0xEB, 0xE5, 0x51, 0x5A, 0x09, 0x35, 0xC0);

#ifndef USBIP_VHCI_ISOLATION_DEFINED
#define USBIP_VHCI_ISOLATION_DEFINED
  enum class isolation : unsigned char { none, session, user }; // see libusbip/vhci.h
#endif

static_assert(sizeof(session::system) == sizeof(ULONG)); // session id type

struct device_owner
{
        ULONG session_id; // Terminal Server Session ID
        sid_blob sid;     // User account SID (TokenUser)

        constexpr auto has_session() const noexcept
        {
                return !(session_id == session::invalid || session_id == session::system);
        }

        constexpr bool has_sid() const noexcept { return sid.length; }
};

/*
 * In imported_device_config::iso (PLUGIN_HARDWARE, GET_IMPORTED_DEVICES),
 * owner.sid is populated only for isolation::user and must be empty otherwise.
 * Internal get_port_isolation::data also populates owner.sid for isolation::session.
 */
struct isolation_data
{
        device_owner owner;
        isolation mode;
};

struct base
{
        ULONG size; // IN, self size
};

struct imported_device_location
{
        char busid[BUS_ID_SIZE];
        char service[32]; // NI_MAXSERV
        char host[1025];  // NI_MAXHOST in ws2def.h
};

struct imported_device_config
{
        imported_device_location location;
        bool wsk_events;
        char serial[SERIAL_BUFSZ];
        isolation_data iso;
};

/**
 * storage_flags - monotonic bitmask populated in driver from
 * USB_DEVICE_DESCRIPTOR and full USB_CONFIGURATION_DESCRIPTOR
 * during enumeration.
 *
 * Starts at 0 until asynchronous USB enumeration delivers the full
 * configuration descriptor (and remains 0 with older drivers), so
 * flag_config_seen is needed to distinguish "unknown" (0, keep polling)
 * from "inspected and conclusively non-storage" (flag_config_seen alone).
 *
 * Using two monotonic |= bits ensures flag_maybe_storage (from
 * bDeviceClass or any configuration/interface descriptor) permanently
 * overrides flag_config_seen regardless of descriptor order or multiple
 * configurations.
 */
struct imported_device_hardware
{
        UINT32 devid;
//      static_assert(sizeof(devid) == sizeof(usbip_header_basic::devid));

        usb_device_speed speed;
        static_assert(sizeof(speed) == sizeof(int));

        UINT16 vendor;
        UINT16 product;

        UCHAR iserial; // USB_DEVICE_DESCRIPTOR.iSerialNumber

        enum : UCHAR {
                flag_config_seen = 1, // full USB_CONFIGURATION_DESCRIPTOR inspected
                flag_maybe_storage = 2, // bDeviceClass or any bInterfaceClass is Storage (0x08) or Vendor-Specific (0xFF)
        };
        UCHAR storage_flags;

        constexpr bool is_non_storage() const noexcept
        {
                return (storage_flags & (flag_config_seen | flag_maybe_storage)) == flag_config_seen;
        }
};

struct imported_device
{
        int port; // OUT, >= 1 or zero if an error
        ULONG location_hash; // OUT, hash(host,service,busid), driver-internal (ignored in userspace)

        imported_device_config config;
        imported_device_hardware hw;
        bool caller_owned; // OUT, GET_IMPORTED_DEVICES only: true if isolated and owned by the caller
};
static_assert(!offsetof(imported_device, port)); // must be the first member
static_assert(offsetof(imported_device, location_hash) == sizeof(imported_device::port));

enum class state { unplugged, connecting, connected, plugged, disconnected, unplugging };

/*
 * There can be multiple event sources for one device,
 * each of them emits events with a unique source_id.
 */
struct device_state : base
{
        state state;
        ULONG source_id;
        imported_device device;
};

constexpr auto is_valid(isolation mode) noexcept
{
        switch (mode) {
        case isolation::none:
        case isolation::session:
        case isolation::user:
                return true;
        }

        return false;
}

constexpr auto pack_attach_flags(bool once, bool wsk_events, isolation iso = isolation::none) noexcept
{
        return  (static_cast<ULONG>(iso)  << 2) |
                (static_cast<ULONG>(once) << 1) |
                 static_cast<ULONG>(wsk_events);
}

/*
 * Unknown flags are ignored.
 */
constexpr void unpack_attach_flags(
        _Inout_ bool &once, _Inout_ bool &wsk_events, _Inout_ isolation &iso, ULONG flags) noexcept
{
        wsk_events = flags & 1;
        once = flags & 2;
        iso = static_cast<isolation>((flags >> 2) & 0x3);
}

constexpr void unpack_attach_flags(_Inout_ bool &once, _Inout_ bool &wsk_events, ULONG flags) noexcept
{
        isolation iso;
        unpack_attach_flags(once, wsk_events, iso, flags);
}

} // namespace usbip::vhci


namespace usbip::vhci::ioctl
{

enum class function { // 12 bit
        plugin_hardware = 0x800, // values of less than 0x800 are reserved for Microsoft
        plugout_hardware, 
        get_imported_devices,
        set_persistent,
        get_persistent,
        stop_attach_attempts,
        plugin_hardware_once,
        plugout_hardware_and_reattach,
        internal_get_port_isolation,
        internal_filter_usb_request,
        isolate_port_volume,
};

constexpr auto make(function id, ULONG access = FILE_READ_DATA | FILE_WRITE_DATA)
{
        return CTL_CODE(FILE_DEVICE_UNKNOWN, static_cast<int>(id), METHOD_BUFFERED, access);
}

enum {
        PLUGIN_HARDWARE = make(function::plugin_hardware),
        PLUGOUT_HARDWARE = make(function::plugout_hardware),
        GET_IMPORTED_DEVICES = make(function::get_imported_devices),
        SET_PERSISTENT = make(function::set_persistent),
        GET_PERSISTENT = make(function::get_persistent),
        STOP_ATTACH_ATTEMPTS = make(function::stop_attach_attempts),
        PLUGIN_HARDWARE_ONCE = make(function::plugin_hardware_once),
        PLUGOUT_HARDWARE_AND_REATTACH = make(function::plugout_hardware_and_reattach), // for internal use only
        INTERNAL_GET_PORT_ISOLATION = make(function::internal_get_port_isolation, FILE_ANY_ACCESS),
        INTERNAL_FILTER_USB_REQUEST = make(function::internal_filter_usb_request, FILE_ANY_ACCESS),
        ISOLATE_PORT_VOLUME = make(function::isolate_port_volume),
};

inline constexpr size_t persistent_max_bytes = 64*1024; // SET_PERSISTENT / GET_PERSISTENT buffer limit
static_assert(persistent_max_bytes <= ~ULONG{} && !(persistent_max_bytes % sizeof(wchar_t)));

struct plugin_hardware : base
{
        int port; // OUT, >= 1 or zero if an error
        imported_device_config config;

        static constexpr auto output_size() noexcept
        {
                return offset_plus_size(plugin_hardware, port);
        }
};
static_assert(offsetof_ex(plugin_hardware, port) == sizeof(base)); // must be the first member

struct stop_attach_attempts : base
{
        int count; // OUT, number of canceled requests
        imported_device_location location;

        static constexpr auto output_size() noexcept
        {
                return offset_plus_size(stop_attach_attempts, count);
        }
};
static_assert(offsetof_ex(stop_attach_attempts, count) == sizeof(base)); // must be the first member

enum { PORT_ALL = -1 };

struct plugout_hardware : base
{
        int port;
};

struct get_imported_devices : base
{
        imported_device devices[ANYSIZE_ARRAY];
};

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto get_imported_devices_size(_In_ ULONG n) noexcept
{
        return offsetof_ex(get_imported_devices, devices) + n*sizeof(*get_imported_devices::devices);
}

struct get_port_isolation : base
{
        int port; // IN/OUT, >= 1 or zero if an error
        void *pdo; // IN, DEVICE_OBJECT* of the USB PDO on port
        UINT64 device_id; // OUT, monotonic non-zero per-device id for ude_filter -> vhci requests
        isolation_data data; // OUT
};

enum class filter_usb_op : UCHAR
{
        select_configuration = 1,
        select_interface,
        clear_endpoint_stall,
        query_config_seq,
};

struct filter_pipe_mapping
{
        void *pipe_handle; // USBD_PIPE_HANDLE
        UCHAR endpoint_address;
};

struct filter_usb_request : base
{
        LONG usbd_status; // OUT, USBD_STATUS
        int port; // IN, >= 1
        UINT64 device_id; // IN, matches get_port_isolation::device_id
        ULONG pipe_count; // IN, entries in pipes[] for select_configuration/select_interface
        filter_usb_op op; // IN

        union {
                struct {
                        UINT64 before_seq; // IN, snapshot from query_config_seq before forwarding URB
                        UCHAR config_value; // IN, 0 = unconfigured
                        bool has_before_seq; // IN, true if before_seq was captured
                } select_configuration;

                struct {
                        UINT64 config_seq; // OUT, monotonic UDE configuration generation
                } query_config_seq;

                struct {
                        UCHAR interface_number;
                        UCHAR alternate_setting;
                } select_interface;

                struct {
                        void *pipe_handle;
                } clear_endpoint_stall;
        };

        filter_pipe_mapping pipes[ANYSIZE_ARRAY]; // IN, select_configuration/select_interface

        static constexpr auto output_size() noexcept
        {
                return offset_plus_size(filter_usb_request, usbd_status);
        }

        static constexpr auto query_config_seq_output_size() noexcept
        {
                return offsetof_ex(filter_usb_request, pipes);
        }
};
static_assert(offsetof_ex(filter_usb_request, usbd_status) == sizeof(base)); // must be the first member

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr auto filter_usb_request_size(_In_ ULONG pipe_count) noexcept
{
        return offsetof_ex(filter_usb_request, pipes) + pipe_count*sizeof(*filter_usb_request::pipes);
}

/*
 * drive_letter:
 * - IN:  L'A'-L'Z' (or L'a'-L'z') to remove that specific \GLOBAL??\<drive_letter>: link if its
 *        target matches nt_device; or L'\0' to look up a letter already removed by on_volume_arrival
 *        (or scan \GLOBAL??\A:..Z: for nt_device and remove it).
 * - OUT: the global drive letter (L'A'-L'Z') removed from \GLOBAL?? so userspace can map it in
 *        the caller's session DosDevices, or L'\0' if none was assigned yet.
 */
struct isolate_port_volume : base
{
        wchar_t drive_letter; // IN/OUT
        int port; // IN, >= 1
        wchar_t nt_device[MAX_PATH]; // IN, e.g. \Device\HarddiskVolumeN

        static constexpr auto output_size() noexcept
        {
                return offset_plus_size(isolate_port_volume, drive_letter);
        }
};
static_assert(offsetof_ex(isolate_port_volume, drive_letter) == sizeof(base)); // must be the first member

} // namespace usbip::vhci::ioctl


/*
 * UTF-8 is designed so that all ASCII characters (0–127)
 * are represented by a single byte with the high bit set to 0.
 */
constexpr SSIZE_T usbip::is_ascii_alnum(_In_opt_ const char *s, SSIZE_T maxlen) noexcept
{
        if (!(s && maxlen >= 0)) {
                return -1;
        }

        for (SSIZE_T i = 0; i < maxlen; ++i) {

                unsigned char c = s[i];
                if (!c) {
                        return i;
                }

                auto alnum = (c <= 'z' && c >= 'a') ||
                             (c <= 'Z' && c >= 'A') ||
                             (c <= '9' && c >= '0');

                if (!alnum) {
                        return -1;
                }
        }

        return maxlen;
}

static_assert(usbip::is_ascii_alnum(nullptr, 1) < 0);
static_assert(usbip::is_ascii_alnum("", -1) < 0);
static_assert(usbip::is_ascii_alnum("", 0) == 0);
static_assert(usbip::is_ascii_alnum("", 1) == 0);
static_assert(usbip::is_ascii_alnum("1", 2) == 1);
static_assert(usbip::is_ascii_alnum("1@", 3) < 0);
static_assert(usbip::is_ascii_alnum("1", 1) == 1);
static_assert(usbip::is_ascii_alnum("1\0W", 4) == 1);
