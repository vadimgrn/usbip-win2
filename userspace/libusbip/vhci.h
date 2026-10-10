/*
 * Copyright (c) 2021-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include "dllspec.h"
#include "win_handle.h"

#include <usbspec.h>

#include <string>
#include <string_view>
#include <vector>
#include <optional>

/*
 * Strings encoding is UTF8.
 */

namespace usbip::vhci
{

/*
 * A virtual device isolation can be session/user based.
 */
#ifndef USBIP_VHCI_ISOLATION_DEFINED
#define USBIP_VHCI_ISOLATION_DEFINED
  enum class isolation : unsigned char { none, session, user };
#endif

/**
 * How to optimize data reception over the network
 * - zero_copy - use a dedicated thread which executes a loop with two blocking calls
 *   - receive USBIP header
 *   - receive USBIP payload, if any
 *   - Data is written directly to URB.TransferBuffer, there is no additional copying
 *   - Should be used for storage devices, webcams etc.
 * - low_latency - use WSK Event Callback Functions
 *   - Receive thread is not used, but the data is first written
 *     to an intermediate ring buffer, then copied to URB.TransferBuffer
 *   - Should be used for devices that generate small amounts of data
 *     but at a high frequency, such as HID keyboard/mouse, etc.
 */
enum class receive_mode : unsigned char { zero_copy, low_latency };

} // namespace usbip::vhci


namespace usbip
{

using vhci::isolation;
using vhci::receive_mode;

struct device_location
{
        std::string hostname;
        std::string service; ///< TCP/IP port number or symbolic name
        std::string busid;
};

/**
 * Possible values for user (used only when iso_mode is isolation::user):
 * - Empty string (""): automatically resolves to the calling process's current User SID (TokenUser).
 * - String SID: e.g. "S-1-5-21-..." (see lookup_account_name / lookup_account_sid, ConvertSidToStringSidA / ConvertStringSidToSidA).
 *
 * @see generate_device_serial
 * @see validate_device_serial
 * @see get_device_serial_maxlen
 * @see lookup_account_name
 * @see lookup_account_sid
 */
struct device_config
{
        device_location location;
        std::string serial; ///< optional device serial number if you want to set/override it
        receive_mode recv_mode = receive_mode::zero_copy; ///< how to optimize data reception over the network
        isolation iso_mode = isolation::none; ///< device isolation mode
        std::string user; ///< optional string SID for isolation::user
};

struct imported_device
{
        device_config config;
        int port{}; ///< hub port number, >= 1

        UINT32 devid{};
        USB_DEVICE_SPEED speed{}; // UsbLowSpeed

        UINT16 vendor{};
        UINT16 product{};
};

enum class state { unplugged, connecting, connected, plugged, disconnected, unplugging };

/**
 * There can be multiple event sources for the same device,
 * each of them emits events with a unique source_id.
 */
struct device_state
{
        imported_device device;
        state state{}; // state::unplugged
        ULONG source_id{};
};

/**
 * @return max length of usb device serial number, constant
 */
USBIP_API int get_device_serial_maxlen() noexcept;

/**
 * Serial number must contain no more than N alphanumeric ASCII characters.
 * @param serial number of usb device
 * @return call GetLastError() if false is returned
 * @see get_device_serial_maxlen
 */
USBIP_API bool validate_device_serial(_In_ const std::string &serial) noexcept;

/**
 * The function is thread-safe.
 * @return unique serial number for the device
 */
USBIP_API std::string generate_device_serial();

/**
 * Resolves a Windows user account name to its string SID ("S-1-...").
 * Only real user accounts (SidTypeUser) are accepted.
 * @note Calls LookupAccountName, which may block on domain controller queries
 *       and is not cancelable.
 * @param account_name user account name in "[DOMAIN\\]Username" format
 * @return string SID, or empty string on error (call GetLastError())
 */
USBIP_API std::string lookup_account_name(_In_ std::string_view account_name);

/**
 * Resolves a string SID ("S-1-...") to its Windows user account name.
 * Only real user accounts (SidTypeUser) are accepted.
 * @note Calls LookupAccountSid, which may block on domain controller queries
 *       and is not cancelable.
 * @param sid string in "S-1-..." format
 * @return account name in "DOMAIN\\user" (or "user") format,
 *         or empty string on error (call GetLastError())
 */
USBIP_API std::string lookup_account_sid(_In_ const std::string &sid);

/**
 * Checks whether the given string SID ("S-1-...") matches the current process's User SID.
 * @param sid string in "S-1-..." format
 * @return true if sid is valid and matches the caller's User SID
 */
USBIP_API bool is_current_user_sid(_In_ std::string_view sid) noexcept;

} // namespace usbip


namespace usbip::vhci
{

/**
 * Open driver's device interface
 * @param overlapped open the device for asynchronous I/O
 * @return handle, call GetLastError() if it is invalid
 */
USBIP_API Handle open(_In_ bool overlapped = false);

/**
 * @param dev handle of the driver device
 * @return imported devices if the result contains a value, otherwise call GetLastError()
 */
USBIP_API std::optional<std::vector<imported_device>> get_imported_devices(_In_ HANDLE dev);

struct attach_args
{
        device_config config;
        bool once{}; ///< do not start automatic attach attempts if cannot connect
};

/**
 * @param dev handle of the driver device
 * @param args arguments
 * @return hub port number, >= 1. Call GetLastError() if zero is returned.
 * @note Does not call isolate_port_volumes(). Attach only triggers virtual hardware
 *       plug-in and returns immediately; storage volumes are enumerated asynchronously
 *       by Windows PnP and MountMgr over several seconds (the VHCI driver automatically
 *       hardens arriving volume DACLs in kernel mode). Callers attaching storage devices
 *       with isolation enabled (args.config.iso_mode != isolation::none) should call
 *       isolate_port_volumes() immediately after attach() succeeds to migrate any global
 *       drive letter into their session DosDevices namespace and finish root ACL setup.
 * @see isolate_port_volumes
 */
USBIP_API int attach(_In_ HANDLE dev, _In_ const attach_args &args);

/**
 * @param dev handle of the driver device
 * @param location stop attach attempts to this device or stop all active attach attempts if NULL
 * @return number of canceled requests, call GetLastError() if -1 is returned
 */
USBIP_API int stop_attach_attempts(_In_ HANDLE dev, _In_opt_ const device_location *location);

enum { port_all_closeonly = -2, port_all };

/**
 * Detaches a port. Automatically cleans up any session-isolated volumes before detaching.
 *
 * @param dev handle of the driver device
 * @param port hub port number starting from 1
 *        port_all - detach all ports
 *        port_all_closeonly - close tcp/ip connections for all ports,
 *              use to skip unnecessary steps on Windows reboot/shutdown
 * @return call GetLastError() if false is returned
 * @note Unlike global drive letters, session DosDevices links are not removed automatically
 *       by Windows PnP on device teardown. They are cleaned up before hardware plugout
 *       while the DevNode hierarchy is still intact to avoid orphan drive letters in the user session.
 */
USBIP_API bool detach(_In_ HANDLE dev, _In_ int port);

/**
 * Cancel pending synchronous or asynchronous I/O operations on the VHCI driver device.
 * @param dev handle of the driver device
 * @param overlapped optional pointer to the OVERLAPPED structure of a specific request to cancel,
 *                   or nullptr to cancel all pending requests on the handle
 * @return call GetLastError() if false is returned
 */
USBIP_API bool cancel_io(_In_ HANDLE dev, _In_opt_ OVERLAPPED *overlapped = nullptr) noexcept;

/**
 * @return textual representation of the given constant
 */
USBIP_API const char* get_state_str(_In_ state state) noexcept;

/**
 * Read this number of bytes and pass them to get_device_state()
 * @return bytes to read from the device handle, constant
 */
USBIP_API DWORD get_device_state_size() noexcept;

/**
 * @param data that was read from the device handle
 * @param length data length, must be equal to get_device_state_size()
 * @return state constructed from passed data if the result contains a value, otherwise call GetLastError()
 */
USBIP_API std::optional<device_state> get_device_state(_In_ const void *data, _In_ DWORD length);

/**
 * @param dev handle of the driver device that must be opened for serialized I/O
 * @return state that was obtained by read operation on the given handle
           if the result contains a value, otherwise call GetLastError()
 */
USBIP_API std::optional<device_state> read_device_state(_In_ HANDLE dev);

} // namespace usbip::vhci
