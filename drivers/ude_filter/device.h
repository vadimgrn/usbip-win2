/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/codeseg.h>
#include <usbip/vhci.h>

#include <usb.h>

namespace usbip
{

/*
 * Sentinel for uninitialized or failed isolation state so zeroed memory (isolation::none == 0)
 * cannot accidentally fail open in access checks before IRP_MN_START_DEVICE completes.
 */
constexpr auto isolation_invalid = static_cast<vhci::isolation>(-1);

/*
 * Device extension for all FiDOs attached by ude_filter across three hierarchy levels:
 * 1. Root Hub FiDO (is_hub()): parent == nullptr (attached to USB\ROOT_HUB30&USBIP_WIN2).
 * 2. Top-level USB Device FiDO (is_device()): parent->is_hub() (attached to USB\VID_... child PDOs
 *    of the root hub). Queries port isolation from VHCI, hooks USB_BUS_INTERFACE_USBDI_GUID,
 *    and forwards SELECT_CONFIGURATION/SELECT_INTERFACE/RESET_PIPE requests directly to VHCI.
 * 3. Child/Grandchild Function FiDO (is_function()): parent && !parent->is_hub() (attached to
 *    \Driver\usbccgp MI_xx and \Driver\HidUsb HID\... PDOs). Inherits port/isolation from
 *    parent->device and enforces IRP_MJ_CREATE, DEVPKEY_Device_SessionId, and set_device_dacl
 *    without intercepting URBs a second time.
 */
struct filter_ext
{
        DEVICE_OBJECT *self; // back pointer to the Filter Device Object for which this is the extension
        DEVICE_OBJECT *target; // = IoAttachDeviceToDeviceStack(self, pdo); next lower object in the device stack
        DEVICE_OBJECT *pdo; // the second argument of DRIVER_ADD_DEVICE

        filter_ext *parent; // nullptr for root hub, hub for USB device, USB device or function for usbccgp/HidUsb child PDO
        DEVICE_RELATIONS *previous; // children (for root hub, composite parent device, or HidUsb function)

        IO_REMOVE_LOCK remove_lock;

        FAST_MUTEX children_lock;
        LIST_ENTRY children; // direct child FiDOs linked via device.sibling_entry

        LONG removing; // non-zero after IRP_MN_QUERY_REMOVE_DEVICE succeeds or IRP_MN_SURPRISE_REMOVAL
        LONG surprise_removed; // non-zero after IRP_MN_SURPRISE_REMOVAL

        bool orig_secure_open; // true if target->Characteristics originally had FILE_DEVICE_SECURE_OPEN

        union {
                struct {
                        DEVICE_OBJECT *vhci; // UDE host controller, must be dereferenced
                } hub; // is_hub()

                struct {
                        FAST_MUTEX iso_lock;
                        LIST_ENTRY sibling_entry; // linked into parent->children for !is_hub()
                        vhci::isolation_data iso;
                        ULONG port;
                        UINT64 device_id; // valid only for is_device()
                        LONG bus_present; // non-zero while PDO is still reported in parent->BusRelations
                } device; // !is_hub() (both is_device() and is_function())
        };

        constexpr bool is_hub() const { return !parent; }
        constexpr bool is_device() const { return parent && parent->is_hub(); } // top-level USB device on root hub only
        constexpr bool is_function() const { return parent && !parent->is_hub(); } // usbccgp MI_xx or HidUsb HID\... child PDO
};

inline auto get_filter_ext(_In_ DEVICE_OBJECT *devobj)
{
        NT_ASSERT(devobj);
        return static_cast<filter_ext*>(devobj->DeviceExtension);
}

_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED DEVICE_RELATIONS* clone_relations(_In_ const DEVICE_RELATIONS &src);

_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED DEVICE_RELATIONS* clone_relations_retry(
        _In_ const DEVICE_RELATIONS &src, _In_ ULONG max_attempts = 3, _In_ LONGLONG delay_ms = 50);

_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED void destroy_relations(_Inout_ DEVICE_RELATIONS* &relations);

_Function_class_(DRIVER_ADD_DEVICE)
_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED NTSTATUS add_device(_In_ DRIVER_OBJECT *drvobj, _In_ DEVICE_OBJECT *pdo);

_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED NTSTATUS do_add_device(
        _In_ DRIVER_OBJECT *drvobj,
        _In_ DEVICE_OBJECT *pdo,
        _In_opt_ filter_ext *parent,
        _Out_opt_ filter_ext **out_fltr = nullptr);


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_filterable_child_driver(_In_opt_ const DRIVER_OBJECT *driver);

enum class attach_state { bare, attached, other_attached };

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED attach_state get_attach_state(_In_ const DRIVER_OBJECT *drvobj, _In_ DEVICE_OBJECT *pdo);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS query_port_isolation(
        _Inout_ filter_ext &hub, _In_ int port, _In_opt_ DEVICE_OBJECT *pdo,
        _Out_ vhci::isolation_data &data, _Out_opt_ UINT64 *device_id = nullptr);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS register_hub_filter(_Inout_ filter_ext &hub, _In_ bool attach);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool get_hub_port_isolation(
        _Inout_ filter_ext &hub, _In_ ULONG port, _Out_ vhci::isolation_data &iso);

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED vhci::isolation_data get_isolation(_Inout_ filter_ext &fltr);

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED void get_device_isolation(
        _Inout_ filter_ext &fltr, _Out_ ULONG &port, _Out_ vhci::isolation_data &iso);

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED void set_device_isolation(
        _Inout_ filter_ext &fltr, _In_ ULONG port, _In_ const vhci::isolation_data &iso);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline UINT64 get_device_id(_In_ const filter_ext &fltr)
{
        NT_ASSERT(fltr.is_device());
        return static_cast<UINT64>(InterlockedCompareExchange64(
                const_cast<LONG64*>(reinterpret_cast<const LONG64*>(&fltr.device.device_id)), 0, 0));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void set_device_id(_Inout_ filter_ext &fltr, _In_ UINT64 id)
{
        NT_ASSERT(fltr.is_device());
        InterlockedExchange64(reinterpret_cast<LONG64*>(&fltr.device.device_id), static_cast<LONG64>(id));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline ULONG get_device_port(_In_ const filter_ext &fltr)
{
        NT_ASSERT(!fltr.is_hub());
        return static_cast<ULONG>(InterlockedCompareExchange(
                const_cast<LONG*>(reinterpret_cast<const LONG*>(&fltr.device.port)), 0, 0));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool is_removing(_In_ const filter_ext &fltr)
{
        return InterlockedCompareExchange(const_cast<LONG*>(&fltr.removing), 0, 0);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void set_removing(_Inout_ filter_ext &fltr, _In_ bool removing)
{
        InterlockedExchange(&fltr.removing, removing);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool is_surprise_removed(_In_ const filter_ext &fltr)
{
        return InterlockedCompareExchange(const_cast<LONG*>(&fltr.surprise_removed), 0, 0);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void set_surprise_removed(_Inout_ filter_ext &fltr, _In_ bool surprise_removed)
{
        InterlockedExchange(&fltr.surprise_removed, surprise_removed);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool is_bus_present(_In_ const filter_ext &fltr)
{
        NT_ASSERT(!fltr.is_hub());
        return InterlockedCompareExchange(const_cast<LONG*>(&fltr.device.bus_present), 0, 0);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void set_bus_present(_Inout_ filter_ext &fltr, _In_ bool present)
{
        NT_ASSERT(!fltr.is_hub());
        InterlockedExchange(&fltr.device.bus_present, present);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool is_device_present(_In_ const filter_ext &fltr)
{
        return is_bus_present(fltr) && !is_surprise_removed(fltr);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline DEVICE_OBJECT* get_hub_vhci(_In_ const filter_ext &hub)
{
        NT_ASSERT(hub.is_hub());
        return static_cast<DEVICE_OBJECT*>(InterlockedCompareExchangePointer(
                const_cast<PVOID*>(reinterpret_cast<void* const*>(&hub.hub.vhci)), nullptr, nullptr));
}

_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED void destroy(_Inout_ filter_ext &f);

} // namespace usbip
