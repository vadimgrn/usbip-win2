/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/wdf_cpp.h>

#include <usb.h>
#include <wdfusb.h>
#include <UdeCx.h>

namespace usbip
{
        struct device_ctx;
}

namespace usbip::device
{

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void send_cmd_unlink_and_complete(_In_ UDECXUSBDEVICE device, _In_ WDFREQUEST request, _In_ NTSTATUS status);

/*
 * Enforces _URB_CONTROL_TRANSFER_EX::Timeout. A real host controller aborts
 * such a transfer when the deadline expires, but usbip does not carry URB
 * timeouts on the wire: <linux>/drivers/usb/usbip/stub_rx.c forwards cmd_submit
 * to the stub driver whose usb_submit_urb ignores URB timeouts. Devices that
 * neither reply nor stall a request (e.g. Kyocera MA2000w, GET_DESCRIPTOR MS OS
 * String 0xEE) hang enumeration forever, so the deadline is enforced locally.
 * @see control_transfer_timeout_dpc, arm_control_transfer_timeout
 */
_Function_class_(EVT_WDF_DPC)
_IRQL_requires_same_
_IRQL_requires_(DISPATCH_LEVEL)
void NTAPI control_transfer_timeout_dpc(_In_ WDFDPC dpc);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS create_timeout_dpc(_In_ UDECXUSBDEVICE device, _Inout_ device_ctx &dev);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void arm_control_transfer_timeout(_Inout_ device_ctx &dev, _In_ WDFREQUEST request, _In_ ULONG timeout_ms);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void send_cmd_unlink_and_cancel(_In_ UDECXUSBDEVICE device, _In_ WDFREQUEST request)
{
        send_cmd_unlink_and_complete(device, request, STATUS_CANCELLED);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
USB_DEFAULT_PIPE_SETUP_PACKET make_set_configuration(_In_ UCHAR ConfigurationValue);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
USB_DEFAULT_PIPE_SETUP_PACKET make_set_interface(_In_ UCHAR InterfaceNumber, _In_ UCHAR AlternateSetting);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
USB_DEFAULT_PIPE_SETUP_PACKET make_clear_endpoint_stall(_In_ UCHAR EndpointAddress);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
USB_DEFAULT_PIPE_SETUP_PACKET make_reset_port(_In_ USHORT port);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS set_configuration(
        _In_ UDECXUSBDEVICE device, _In_opt_ WDFREQUEST request, _In_ UCHAR ConfigurationValue);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS set_interface(
        _In_ UDECXUSBDEVICE device, _In_opt_ WDFREQUEST request, 
        _In_ UCHAR InterfaceNumber, _In_ UCHAR AlternateSetting);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS clear_endpoint_stall(_In_ UDECXUSBENDPOINT endpoint, _In_opt_ WDFREQUEST request);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS reset_port(_In_ UDECXUSBDEVICE device, _In_opt_ WDFREQUEST request);

_Function_class_(EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void NTAPI internal_control(
        _In_ WDFQUEUE queue,
        _In_ WDFREQUEST request,
        _In_ size_t OutputBufferLength,
        _In_ size_t InputBufferLength,
        _In_ ULONG IoControlCode);

} // namespace usbip::device
