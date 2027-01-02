/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include "context.h"
#include "device.h"

namespace libdrv
{
        class irp_ptr;
}

namespace usbip
{

_Function_class_(EVT_WDF_DRIVER_DEVICE_ADD)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS DeviceAdd(_In_ WDFDRIVER, _Inout_ WDFDEVICE_INIT *init);

} // namespace usbip


namespace usbip::vhci
{

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS claim_roothub_port(_In_ UDECXUSBDEVICE device, _Out_ int &port);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int reclaim_roothub_port(_In_ UDECXUSBDEVICE device);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool has_device(_In_ WDFDEVICE vhci, _In_ ULONG location_hash);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto has_device(_In_ WDFDEVICE vhci, _In_ const imported_device &dev)
{
        return has_device(vhci, dev.location_hash);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool has_device(_In_ WDFDEVICE vhci, _In_ const device_attributes &attr);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS register_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void unregister_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS arm_wsk_irp(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext, _Inout_ libdrv::irp_ptr &irp);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS consume_wsk_irp(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void abort_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int abort_pending_attaches(_In_ WDFDEVICE vhci, _In_ ULONG session_id = session::invalid);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool has_isolated_device(_In_ WDFDEVICE vhci);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool has_isolated_storage_device(_In_ WDFDEVICE vhci);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void detach_isolated_storage_devices(_In_ WDFDEVICE vhci);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS get_device(_In_ WDFDEVICE vhci, _In_ int port, _Out_ wdf::ObjectRef &device);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto get_device(_In_ WDFDEVICE vhci, _In_ int port)
{
        wdf::ObjectRef dev;
        get_device(vhci, port, dev);
        return dev;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void detach_all_devices(
        _In_ WDFDEVICE vhci,
        _In_ const detach_all_options &opt = {});

struct imported_device;
enum class state;

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS fill(_Out_ imported_device &dev, _In_ const device_attributes &r, _In_ int port);

inline auto fill(_Out_ imported_device &dev, _In_ const device_ctx &ctx)
{
        return fill(dev, ctx.attributes(), ctx.port);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void complete_read(_In_ WDFREQUEST request, _In_ WDFMEMORY evt);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void replay_plugged_devices(_In_ WDFDEVICE vhci, _Inout_ fileobject_ctx &fobj);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void device_plugged(_Inout_ device_ctx &dev);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void device_state_changed(
        _In_ WDFDEVICE vhci, _In_ const device_attributes &attr, _In_ int port, _In_ state state);

inline void device_state_changed(_In_ const device_ctx &dev, _In_ state state)
{
        device_state_changed(dev.vhci, dev.attributes(), dev.port, state);
}

} // namespace usbip::vhci
