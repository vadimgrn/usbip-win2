/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "device.h"
#include "trace.h"
#include "device.tmh"

#include "ioctl.h"
#include "vhci.h"
#include "driver.h"
#include "persistent.h"
#include "volume_isolation.h"
#include "ring_buffer.h"
#include "device_ioctl.h"
#include "request_list.h"
#include "endpoint_list.h"
#include "wsk_receive_irp.h"
#include "wsk_receive_events.h"

#include <libdrv/lists.h>
#include <libdrv/rundown.h>
#include <libdrv/dbgcommon.h>

namespace
{

using namespace usbip;
using namespace libdrv;

constexpr auto to_udex_speed(_Out_ UDECX_USB_DEVICE_SPEED &result, usb_device_speed speed)
{
        switch (speed) {
        case USB_SPEED_SUPER_PLUS:
        case USB_SPEED_SUPER:
                result = UdecxUsbSuperSpeed;
                break;
        case USB_SPEED_WIRELESS:
        case USB_SPEED_HIGH:
                result = UdecxUsbHighSpeed;
                break;
        case USB_SPEED_FULL:
                result = UdecxUsbFullSpeed;
                break;
        case USB_SPEED_LOW:
                result = UdecxUsbLowSpeed;
                break;
        case USB_SPEED_UNKNOWN:
                [[fallthrough]];
        default:
                return STATUS_INVALID_PARAMETER;
        }

        return STATUS_SUCCESS;
}

/*
 * Not PAGED: EvtCleanupCallback on a UDECXUSBDEVICE can be invoked at DISPATCH_LEVEL.
 * Remaining devices are detached beforehand in vhci_self_managed_io_cleanup (PASSIVE_LEVEL).
 */
_Function_class_(EVT_WDF_OBJECT_CONTEXT_CLEANUP)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void device_cleanup(_In_ WDFOBJECT object)
{
        auto &dev = *get_device_ctx(object); // is a UDECXUSBDEVICE

        Trace(TRACE_LEVEL_INFORMATION, "%04x, cancelable(%I64u) / sent(%I64d) requests",
                ptr04x(object), dev.requests.cancelable_cnt, dev.sends.sent_cnt);

        // all resources must be freed
        NT_ASSERT(IsListEmpty(&dev.endpoints.list));
        NT_ASSERT(empty(&dev.sends.pending));
        NT_ASSERT(IsListEmpty(&dev.requests.sent));
        NT_ASSERT(IsListEmpty(&dev.requests.completions));
        NT_ASSERT(!dev.requests.active_sent);
        NT_ASSERT(!dev.requests.next_timeout);
        NT_ASSERT(get_flag(dev.unplugged));
        NT_ASSERT(!dev.port);
        NT_ASSERT(!dev.recv.thread);
        NT_ASSERT(!dev.recv.buf);
}

/*
 * Not PAGED: EvtDestroyCallback on a UDECXUSBDEVICE can be invoked at DISPATCH_LEVEL.
 * Keep ctx_ext alive until all WdfObjectReference(device) holders have dropped their
 * references so concurrent callers (e.g. volume isolation, IOCTLs) can safely read
 * dev.attributes() after UdecxUsbDevicePlugOutAndDelete runs device_cleanup.
 */
_Function_class_(EVT_WDF_OBJECT_CONTEXT_DESTROY)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void device_destroy(_In_ WDFOBJECT object)
{
        Trace(TRACE_LEVEL_INFORMATION, "%04x", ptr04x(object));
        auto &dev = *get_device_ctx(object);

        if (auto &h = dev.ctx_ext) { // the parent is vhci controller
                get_device_ctx_ext(h).ctx = nullptr;
                WdfObjectDelete(h);
                WdfObjectDereference(h);
                h = WDF_NO_HANDLE;
        }
}

/*
 * Under the default UdecxWdfDeviceResetActionResetEachUsbDevice, AllDevicesReset is
 * informational and indicates this per-device reset is part of resetting all devices
 * on the controller.
 * @see UDECX_WDF_DEVICE_CONFIG.UDECX_WDF_DEVICE_RESET_ACTION
 */
_Function_class_(EVT_UDECX_USB_DEVICE_POST_ENUMERATION_RESET)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void device_reset(
        _In_ WDFDEVICE vhci, _In_ UDECXUSBDEVICE dev, _In_ WDFREQUEST request, _In_ BOOLEAN AllDevicesReset)
{
        NT_ASSERT(!has_urb(request));

        TraceDbg("vhci %04x, dev %04x, req %04x, AllDevicesReset %d",
                  ptr04x(vhci), ptr04x(dev), ptr04x(request), AllDevicesReset);

        auto st = device::reset_port(dev, request);

        switch (st) {
        case STATUS_PENDING:
                return;
        case STATUS_CANCELLED:
        case STATUS_DEVICE_NOT_CONNECTED:
                TraceDbg("dev %04x, reset port %!STATUS!", ptr04x(dev), st);
                break;
        default:
                Trace(TRACE_LEVEL_ERROR, "dev %04x, reset port %!STATUS!", ptr04x(dev), st);
        }

        WdfRequestComplete(request, st);
}

_Function_class_(EVT_WDF_OBJECT_CONTEXT_CLEANUP)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void NTAPI endpoint_cleanup(_In_ WDFOBJECT object)
{
        auto endpoint = static_cast<UDECXUSBENDPOINT>(object);
        auto &endp = *get_endpoint_ctx(endpoint);
        auto &d = endp.descriptor;

        TraceDbg("endp %04x{Address %#x: %s %s[%d]}, PipeHandle %04x",
                  ptr04x(endpoint), d.bEndpointAddress, usbd_pipe_type_str(usb_endpoint_type(d)),
                  usb_endpoint_dir_out(d) ? "Out" : "In", usb_endpoint_num(d), ptr04x(endp.PipeHandle));

        remove_endpoint_list(endp);
}

/*
 * FIXME: UDE never(?) call this callback for stalled endpoints.
 */
_Function_class_(EVT_UDECX_USB_ENDPOINT_RESET)
_IRQL_requires_same_
void endpoint_reset(_In_ UDECXUSBENDPOINT endp, _In_ WDFREQUEST request)
{
        NT_ASSERT(!has_urb(request));
        TraceDbg("endp %04x, req %04x", ptr04x(endp), ptr04x(request));

        auto st = device::clear_endpoint_stall(endp, request);
        if (st != STATUS_PENDING) {
                Trace(TRACE_LEVEL_ERROR, "endp %04x, %!STATUS!", ptr04x(endp), st);
                WdfRequestComplete(request, st);
        }
}

/*
 * WdfIoQueuePurge delivers queued canceled requests to EvtIoCanceledOnQueue and dispatches
 * EvtRequestCancel for driver-owned cancelable requests. While the purge is in progress,
 * WdfRequestMarkCancelableEx returns STATUS_CANCELLED for a request whose WskSend has
 * just completed, which routes it through CMD_UNLINK and the completion DPC as well.
 * The purge-complete callback runs only after the driver has completed every delivered
 * request, so no manual sweep of in-flight requests is needed here.
 */
_Function_class_(EVT_UDECX_USB_ENDPOINT_PURGE)
_IRQL_requires_same_
void endpoint_purge(_In_ UDECXUSBENDPOINT endpoint)
{
        auto &endp = *get_endpoint_ctx(endpoint);

        TraceDbg("dev %04x, endp %04x, queue %04x", ptr04x(endp.device), ptr04x(endpoint), ptr04x(endp.queue));

        auto purge_complete = [] ([[maybe_unused]] auto queue, auto ctx) // EVT_WDF_IO_QUEUE_STATE
        {
                auto endpoint = static_cast<UDECXUSBENDPOINT>(ctx);
                NT_ASSERT(get_endpoint(queue) == endpoint);

                UdecxUsbEndpointPurgeComplete(endpoint);
        };

        WdfIoQueuePurge(endp.queue, purge_complete, endpoint);
}

_Function_class_(EVT_UDECX_USB_ENDPOINT_START)
_IRQL_requires_same_
void endpoint_start(_In_ UDECXUSBENDPOINT endp)
{
        auto queue = get_endpoint_ctx(endp)->queue;
        TraceDbg("endp %04x, queue %04x", ptr04x(endp), ptr04x(queue));
        WdfIoQueueStart(queue);
}

/*
 * Bring the device from low power state and enter working state.
 * The power request may be completed asynchronously by returning STATUS_PENDING,
 * and then later completing it by calling UdecxUsbDeviceLinkPowerExitComplete
 * with the actual completion code.
 */
_Function_class_(EVT_UDECX_USB_DEVICE_D0_ENTRY)
_IRQL_requires_same_
NTSTATUS d0_entry(_In_ WDFDEVICE vhci, _In_ UDECXUSBDEVICE dev)
{
        TraceDbg("vhci %04x, dev %04x", ptr04x(vhci), ptr04x(dev));
        return STATUS_SUCCESS;
}

/*
 * Send the virtual USB device to a low power state.
 * The power request may be completed asynchronously by returning STATUS_PENDING,
 * and then later calling UdecxUsbDeviceLinkPowerExitComplete with the actual completion code.
 *
 * @see UdecxUsbDeviceSignalWake, UdecxUsbDeviceSignalFunctionWake
 */
_Function_class_(EVT_UDECX_USB_DEVICE_D0_EXIT)
_IRQL_requires_same_
NTSTATUS d0_exit(_In_ WDFDEVICE vhci, _In_ UDECXUSBDEVICE dev, _In_ UDECX_USB_DEVICE_WAKE_SETTING WakeSetting)
{
        TraceDbg("vhci %04x, dev %04x, %!UDECX_USB_DEVICE_WAKE_SETTING!", ptr04x(vhci), ptr04x(dev), WakeSetting);

        switch (WakeSetting) {
        case UdecxUsbDeviceWakeDisabled:
                break;
        case UdecxUsbDeviceWakeEnabled:
                NT_ASSERT(get_device_ctx(dev)->speed() < USB_SPEED_SUPER);
                break;
        case UdecxUsbDeviceWakeNotApplicable: // SuperSpeed device
                NT_ASSERT(get_device_ctx(dev)->speed() >= USB_SPEED_SUPER);
                break;
        }

        return STATUS_SUCCESS;
}

/*
 * @see UdecxUsbDeviceSignalFunctionWake
 * @see UdecxUsbDeviceSetFunctionSuspendAndWakeComplete
 */
_Function_class_(EVT_UDECX_USB_DEVICE_SET_FUNCTION_SUSPEND_AND_WAKE)
_IRQL_requires_same_
NTSTATUS function_suspend_and_wake(
        _In_ WDFDEVICE vhci,
        _In_ UDECXUSBDEVICE dev,
        _In_ ULONG Interface,
        _In_ UDECX_USB_DEVICE_FUNCTION_POWER FunctionPower)
{
        TraceDbg("vhci %04x, dev %04x, Interface %lu, %!UDECX_USB_DEVICE_FUNCTION_POWER!",
                  ptr04x(vhci), ptr04x(dev), Interface, FunctionPower);

        NT_ASSERT(get_device_ctx(dev)->speed() >= USB_SPEED_SUPER);

        switch (FunctionPower) {
        case UdecxUsbDeviceFunctionNotSuspended:
                break;
        case UdecxUsbDeviceFunctionSuspendedCannotWake:
                break;
        case UdecxUsbDeviceFunctionSuspendedCanWake:
                break;
        }

        return STATUS_SUCCESS;
}

_Function_class_(EVT_WDF_IO_QUEUE_IO_CANCELED_ON_QUEUE)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void cancel_queued_request(_In_ WDFQUEUE queue, _In_ WDFREQUEST request)
{
        auto endp = get_endpoint(queue);
        auto &ctx = *get_endpoint_ctx(endp);

        auto st = device::init_request_ctx(request, ctx.device);
        if (!NT_SUCCESS(st)) {
                UdecxUrbCompleteWithNtStatus(request, st); // low-resource fallback, cannot use the DPC without request_ctx
        } else {
                device::enqueue_for_completion(request, STATUS_CANCELLED);
        }
}

/*
 * UDE can call EvtIoInternalDeviceControl concurrently for different queues of the same device.
 * I've caught concurrent CTRL and BULK transfer for a flash drive.
 * FIXME: can UDE reorder requests?
 *
 * WdfSynchronizationScopeDevice can't be used to serialize calls of WskSend because
 * it can be called concurrently from UDECX_USB_ENDPOINT_CALLBACKS.EvtUsbEndpointPurge.
 * If set SynchronizationScopeDevice for UDECXUSBENDPOINT, UdecxUsbEndpointCreate
 * will return STATUS_WDF_SYNCHRONIZATION_SCOPE_INVALID. For these reasons,
 * device_ctx::sends.pending is used to serialize WskSend calls.
 *
 * Using power-managed queues for I/O requests that require the device to be in its working state,
 * and using queues that are not power-managed for all other requests.
 * Virtual device does not require power. For that reason all queues are not power-managed.
 * @see Power Management for I/O Queues
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_endpoint_queue(
        _Inout_ WDFQUEUE &queue, _In_ UDECXUSBENDPOINT endpoint, _In_ WDF_IO_QUEUE_DISPATCH_TYPE dispatch_type)
{
        PAGED_CODE();

        WDF_IO_QUEUE_CONFIG cfg;
        WDF_IO_QUEUE_CONFIG_INIT(&cfg, dispatch_type);
        cfg.PowerManaged = WdfFalse;
        cfg.EvtIoInternalDeviceControl = device::internal_control;
        cfg.EvtIoCanceledOnQueue = cancel_queued_request;

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, UDECXUSBENDPOINT);
//      attr.SynchronizationScope = WdfSynchronizationScopeQueue; // EvtIoInternalDeviceControl is used only
        attr.ParentObject = endpoint;

        auto &endp = *get_endpoint_ctx(endpoint);
        auto &dev = *get_device_ctx(endp.device);

        auto st = WdfIoQueueCreate(dev.vhci, &cfg, &attr, &queue);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfIoQueueCreate %!STATUS!", st);
                return st;
        }
        get_endpoint(queue) = endpoint;

        UdecxUsbEndpointSetWdfIoQueue(endpoint, queue);
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_endpoint(
        _Out_ UDECXUSBENDPOINT &result, _In_ UDECXUSBDEVICE device,
        _Inout_ PUDECXUSBENDPOINT_INIT &init, _In_ const USB_ENDPOINT_DESCRIPTOR &epd)
{
        PAGED_CODE();
        result = WDF_NO_HANDLE;

        auto &dev = *get_device_ctx(device);
        rundown_guard ep_guard(dev.endpoints.rundown);
        if (!ep_guard || get_flag(dev.unplugged)) {
                TraceDbg("dev %04x, unplugged", ptr04x(device));
                return STATUS_DEVICE_NOT_CONNECTED;
        }

        UdecxUsbEndpointInitSetEndpointAddress(init, epd.bEndpointAddress);

        UDECX_USB_ENDPOINT_CALLBACKS cb;
        UDECX_USB_ENDPOINT_CALLBACKS_INIT(&cb, endpoint_reset);
        cb.EvtUsbEndpointStart = endpoint_start; // does not work without it
        cb.EvtUsbEndpointPurge = endpoint_purge;

        UdecxUsbEndpointInitSetCallbacks(init, &cb);

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, endpoint_ctx);
        attr.EvtCleanupCallback = endpoint_cleanup;
        attr.ParentObject = device;

        UDECXUSBENDPOINT ep;
        auto st = UdecxUsbEndpointCreate(&init, &attr, &ep);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "UdecxUsbEndpointCreate %!STATUS!", st);
                return st;
        }
        set_flag(dev.endpoints.configured);
        wdf::object_delete ep_ptr(ep);

        auto &endp = *get_endpoint_ctx(ep);
        endp.device = device;
        InitializeListHead(&endp.entry);

        NT_ASSERT(epd.bLength >= sizeof(epd));
        RtlCopyMemory(endp.descriptor_raw, &epd, epd.bLength);

        auto dispatch = usb_endpoint_type(epd) == UsbdPipeTypeControl ?
                        WdfIoQueueDispatchSequential : WdfIoQueueDispatchParallel;

        st = create_endpoint_queue(endp.queue, ep, dispatch);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto &d = endp.descriptor;

        TraceDbg("dev %04x, endp %04x{Length %d, Address %#04x{%s %s[%d]}, Attributes %#x, MaxPacketSize %#x, "
                 "Interval %d, Audio{Refresh %#x, SynchAddress %#x}}, queue %04x%!BIN!",
                ptr04x(device), ptr04x(ep), d.bLength, d.bEndpointAddress,
                usbd_pipe_type_str(usb_endpoint_type(d)), usb_endpoint_dir_out(d) ? "Out" : "In",
                usb_endpoint_num(d), d.bmAttributes, d.wMaxPacketSize, d.bInterval, d.bRefresh,
                d.bSynchAddress, ptr04x(endp.queue), WppBinary(&d, d.bLength));

        result = ep_ptr.release<UDECXUSBENDPOINT>();
        return STATUS_SUCCESS;
}

_Function_class_(EVT_UDECX_USB_DEVICE_ENDPOINT_ADD)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS endpoint_add(_In_ UDECXUSBDEVICE device, _In_ UDECX_USB_ENDPOINT_INIT_AND_METADATA *data)
{
        PAGED_CODE();
        auto &dev = *get_device_ctx(device);

        if (get_flag(dev.unplugged)) {
                TraceDbg("dev %04x, unplugged", ptr04x(device));
                return STATUS_DEVICE_NOT_CONNECTED;
        }

        if (session::is_filter_unverified(dev)) {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, port %d, isolated device missing ude_filter verification; detaching",
                                          ptr04x(device), dev.port);

                device::async_detach_and_delete(device, false);
                return STATUS_ACCESS_DENIED;
        }

        auto epd = data->EndpointDescriptor;
        auto len = data->EndpointDescriptorBufferLength;

        if (!(epd && len >= sizeof(*epd) && len == epd->bLength)) {
                Trace(TRACE_LEVEL_ERROR, "EndpointDescriptor %p, EndpointDescriptorBufferLength %lu", epd, len);
                return STATUS_INVALID_BUFFER_SIZE;
        }

        UDECXUSBENDPOINT ep;
        auto st = create_endpoint(ep, device, data->UdecxUsbEndpointInit, *epd);

        if (NT_SUCCESS(st)) {
                auto ctx = get_endpoint_ctx(ep);
                insert_endpoint_list(*ctx);
        }

        return st;
}

_Function_class_(EVT_UDECX_USB_DEVICE_DEFAULT_ENDPOINT_ADD)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS default_endpoint_add(_In_ UDECXUSBDEVICE dev, _In_ _UDECXUSBENDPOINT_INIT *init)
{
        PAGED_CODE();

        UDECXUSBENDPOINT ep;
        return create_endpoint(ep, dev, init, EP0);
}

/*
 * WdfRequestGetIoQueue(request) returns queue that does not belong to the device (not its EP0 or others).
 * get_endpoint(WdfRequestGetIoQueue(request)) causes BSOD.
 *
 * Completing a request with an error status after UdecxUsbDevicePlugOutAndDelete causes
 * hanging of the driver during the unloading because UDE will not destroy UDECXUSBDEVICE.
 *
 * UDEX does not call ConfigurationChange for composite devices.
 * UDEX passes wrong InterfaceNumber, NewInterfaceSetting for InterfaceSettingChange.
 * For that reasons the Upper Filter Driver is used that intercepts SELECT_CONFIGURATION,
 * SELECT_INTERFACE URBs and notifies this driver.
 *
 * Function drivers that submit URBs directly to the USBHUB3 PDO (e.g. NDIS-WDM miniports)
 * bypass the upper filter, so DeviceConfigurationChange sends SET_CONFIGURATION directly.
 * filter_request.cpp correlates requests via device_ctx::endpoints.config_state and
 * query_config_seq, deduplicating paired paths while still handling composite devices,
 * independent same-value selections, PipeHandle updates, and SELECT_INTERFACE.
 *
 * @see ude_filter/int_dev_ctrl.cpp, int_dev_ctrl
 * @see filter_request.cpp, do_handle_usb_request
 */
_Function_class_(EVT_UDECX_USB_DEVICE_ENDPOINTS_CONFIGURE)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void endpoints_configure(
        _In_ UDECXUSBDEVICE device, _In_ WDFREQUEST request, _In_ UDECX_ENDPOINTS_CONFIGURE_PARAMS *params)
{
        NT_ASSERT(!has_urb(request)); // but MajorFunction == IRP_MJ_INTERNAL_DEVICE_CONTROL
        auto &dev = *get_device_ctx(device);
        set_flag(dev.endpoints.configured);

        if (auto n = params->EndpointsToConfigureCount) {
                TraceDbg("dev %04x, EndpointsToConfigure[%lu]%!BIN!", ptr04x(device), n,
                          WppBinary(params->EndpointsToConfigure, USHORT(n*sizeof(*params->EndpointsToConfigure))));
        }

        if (auto n = params->ReleasedEndpointsCount) {
                TraceDbg("dev %04x, ReleasedEndpoints[%lu]%!BIN!", ptr04x(device), n,
                          WppBinary(params->ReleasedEndpoints, USHORT(n*sizeof(*params->ReleasedEndpoints))));
        }

        auto st = STATUS_SUCCESS;

        switch (params->ConfigureType) {
        case UdecxEndpointsConfigureTypeDeviceInitialize: // for internal use, can be called several times
                dev.endpoints.config_state.clear_unclaimed();
                TraceDbg("dev %04x, DeviceInitialize", ptr04x(device));
                break;
        case UdecxEndpointsConfigureTypeDeviceConfigurationChange:
                dev.endpoints.config_state.clear_unclaimed();
                TraceDbg("dev %04x, ConfigurationValue %d", ptr04x(device), params->NewConfigurationValue);

                if (get_flag(dev.unplugged)) {
                        TraceDbg("dev %04x, unplugged, skipping SET_CONFIGURATION", ptr04x(device));
                        break;
                }

                if (params->NewConfigurationValue && session::is_filter_unverified(dev)) {
                        Trace(TRACE_LEVEL_ERROR,
                              "dev %04x, port %d, isolated device missing ude_filter verification; detaching",
                              ptr04x(device), dev.port);

                        device::async_detach_and_delete(device, false);
                        st = STATUS_ACCESS_DENIED;
                        break;
                }

                st = device::set_configuration(device, request, params->NewConfigurationValue, true);
                if (st == STATUS_PENDING) {
                        return;
                }

                if (get_flag(dev.unplugged)) {
                        TraceDbg("dev %04x, unplugged during SET_CONFIGURATION (%!STATUS!), completing with STATUS_SUCCESS",
                                 ptr04x(device), st);
                        st = STATUS_SUCCESS;
                } else if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "dev %04x, set_configuration %!STATUS!", ptr04x(device), st);
                }
                break;
        case UdecxEndpointsConfigureTypeInterfaceSettingChange:
                TraceDbg("dev %04x, InterfaceNumber %d, NewInterfaceSetting %d",
                          ptr04x(device), params->InterfaceNumber, params->NewInterfaceSetting);
                break;
        case UdecxEndpointsConfigureTypeEndpointsReleasedOnly:
                dev.endpoints.config_state.clear_unclaimed();
                TraceDbg("dev %04x, EndpointsReleasedOnly", ptr04x(device)); // WdfObjectDelete(ReleasedEndpoints[i]) can cause BSOD
                break;
        }

        WdfRequestComplete(request, st);
}

/*
 * _UDECXUSBDEVICE_INIT* must be freed if UdecxUsbDeviceCreate fails.
 * UdecxUsbDeviceInitFree must not be called on success, Udecx does that itself.
 */
struct device_init_ptr
{
        device_init_ptr(WDFDEVICE vhci) : ptr(UdecxUsbDeviceInitAllocate(vhci)) {}

        ~device_init_ptr()
        {
                if (ptr) {
                        UdecxUsbDeviceInitFree(ptr);
                }
        }

        device_init_ptr(const device_init_ptr&) = delete;
        device_init_ptr& operator=(const device_init_ptr&) = delete;

        explicit operator bool() const { return ptr; }

        _UDECXUSBDEVICE_INIT *ptr{};
};

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto prepare_init(_In_ _UDECXUSBDEVICE_INIT *init, _In_ usb_device_speed speed)
{
        PAGED_CODE();
        NT_ASSERT(init);

        UDECX_USB_DEVICE_SPEED udex_speed;
        auto st = to_udex_speed(udex_speed, speed);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "invalid usb_device_speed %d", speed);
                return st;
        }

        TraceDbg("%!usb_device_speed! -> %!UDECX_USB_DEVICE_SPEED!", speed, udex_speed);

        UDECX_USB_DEVICE_STATE_CHANGE_CALLBACKS cb;
        UDECX_USB_DEVICE_CALLBACKS_INIT(&cb);

        cb.EvtUsbDeviceLinkPowerEntry = d0_entry; // required if the device supports USB remote wake
        cb.EvtUsbDeviceLinkPowerExit = d0_exit;

        if (speed >= USB_SPEED_SUPER) { // required
                cb.EvtUsbDeviceSetFunctionSuspendAndWake = function_suspend_and_wake;
        }

        cb.EvtUsbDeviceReset = device_reset;

        cb.EvtUsbDeviceDefaultEndpointAdd = default_endpoint_add;
        cb.EvtUsbDeviceEndpointAdd = endpoint_add;
        cb.EvtUsbDeviceEndpointsConfigure = endpoints_configure;

        UdecxUsbDeviceInitSetStateChangeCallbacks(init, &cb);

        UdecxUsbDeviceInitSetSpeed(init, udex_speed);
        UdecxUsbDeviceInitSetEndpointsType(init, UdecxEndpointTypeDynamic);

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_spin_lock(_Out_ WDFSPINLOCK *handle, _In_ WDFOBJECT parent)
{
        PAGED_CODE();

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = parent;

        auto st = WdfSpinLockCreate(&attr, handle);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfSpinLockCreate %!STATUS!", st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto init_device(_In_ UDECXUSBDEVICE device, _Inout_ device_ctx &dev)
{
        PAGED_CODE();

        static LONG64 dev_id;
        dev.id = static_cast<UINT64>(InterlockedIncrement64(&dev_id));
        NT_ASSERT(dev.id);

        InitializeListHead(&dev.endpoints.list);
        InitializeListHead(&dev.requests.sent);
        InitializeListHead(&dev.requests.completions);
        KeInitializeSpinLock(&dev.requests.lock);
        KeInitializeEvent(&dev.requests.drained_event, NotificationEvent, true);
        InitializeSListHead(&dev.sends.pending);
        ExInitializeRundownProtection(&dev.sends.rundown);
        ExInitializeRundownProtection(&dev.endpoints.rundown);

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = device;

        auto st = WdfWaitLockCreate(&attr, &dev.state_lock);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfWaitLockCreate %!STATUS!", st);
                return st;
        }

        st = create_spin_lock(&dev.endpoints.lock, device);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        st = device::create_request_completion_dpc(device, dev);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        return device::create_request_timeout_timer(device, dev);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto create_detach_request_inbuf(
        _In_ WDF_OBJECT_ATTRIBUTES &attr, _In_ const vhci::ioctl::plugout_hardware_ex &src)
{
        WDFMEMORY mem{};
        vhci::ioctl::plugout_hardware_ex *req{};

        auto st = WdfMemoryCreate(&attr, NonPagedPoolNx, 0, sizeof(*req),
                                  &mem, reinterpret_cast<PVOID*>(&req));

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfMemoryCreate %!STATUS!", st);
                NT_ASSERT(!mem);
                return mem;
        }

        *req = src;
        req->size = sizeof(*req);

        return mem;
}

/*
 * Call UdecxUsbDevicePlugOutAndDelete if UdecxUsbDevicePlugIn was successful.
 * After UdecxUsbDevicePlugOutAndDelete the client driver can no longer use UDECXUSBDEVICE.
 *
 * If call UdecxUsbDevicePlugOutAndDelete shortly after UdecxUsbDevicePlugIn,
 * it is highly likely it will not delete UDECXUSBDEVICE immediately. In such case
 * UDECXUSBDEVICE.EvtCleanupCallback will be called during the deletion of VHCI device.
 *
 * This only happens if UdecxUsbDevicePlugOutAndDelete was called when endpoints
 * were not created and EVT_UDECX_USB_DEVICE_ENDPOINTS_CONFIGURE was not called.
 * In such case WdfObjectDelete will destroy the device immediately and without a BSOD.
 *
 * We have to close a socket and free a port in detach() instead of device_cleanup,
 * otherwise next plugin_hardware will fail with ST_DEV_BUSY because the socket is still connected.
 *
 * @param ext its WDFMEMORY must be WdfObjectReference-d before the call
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void plugout_and_delete(
        _In_ WDFDEVICE vhci, _In_ UDECXUSBDEVICE device,
        _In_ const device_attributes &attr, _In_ int port, _In_ bool force_delete)
{
        PAGED_CODE();
        device_state_changed(vhci, attr, port, vhci::state::unplugging);

        auto st = UdecxUsbDevicePlugOutAndDelete(device);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, UdecxUsbDevicePlugOutAndDelete %!STATUS!", ptr04x(device), st);
                return;
        }
        // device and device_ctx may already be destroyed, do not use

        Trace(TRACE_LEVEL_INFORMATION, "dev %04x, done, force delete %d", ptr04x(device), force_delete);
        device_state_changed(vhci, attr, port, vhci::state::unplugged);

        if (force_delete) { // FIXME: may cause BSOD if something changes in future UDE releases
                WdfObjectDelete(device);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void do_async_detach_and_delete(
        _In_ WDFDEVICE vhci, _In_ const vhci::ioctl::plugout_hardware_ex &req, _In_ bool reattach = false)
{
        auto &ctx = *get_vhci_ctx(vhci);

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = vhci;

        auto req_ptr = create_request(ctx.target_self, attr);
        if (!req_ptr) {
                return;
        }
        auto request = req_ptr.get<WDFREQUEST>();

        TraceDbg("req %04x, port %d, source_id %lx, reattach %!bool!", ptr04x(request), req.port, req.source_id, reattach);

        attr.ParentObject = request;
        auto inbuf = create_detach_request_inbuf(attr, req);
        if (!inbuf) {
                return;
        }

        auto code = reattach ? vhci::ioctl::PLUGOUT_HARDWARE_AND_REATTACH : vhci::ioctl::PLUGOUT_HARDWARE;

        auto st = WdfIoTargetFormatRequestForIoctl(ctx.target_self, request, code, inbuf, nullptr, WDF_NO_HANDLE, nullptr);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfIoTargetFormatRequestForIoctl %!STATUS!", st);
                return;
        }

        auto completion = [] (auto request, auto, auto, auto ctx)
        {
                auto st = WdfRequestGetStatus(request);
                auto port = static_cast<int>(reinterpret_cast<intptr_t>(ctx));
                TraceDbg("req %04x, port %d, %!STATUS!", ptr04x(request), port, st);

                WdfObjectDelete(request);
        };

        auto context = reinterpret_cast<void*>(static_cast<intptr_t>(req.port));
        WdfRequestSetCompletionRoutine(request, completion, context);

        if (!WdfRequestSend(request, ctx.target_self, WDF_NO_SEND_OPTIONS)) {
                auto err = WdfRequestGetStatus(request);
                Trace(TRACE_LEVEL_ERROR, "WdfRequestSend %!STATUS!", err);
        } else {
                req_ptr.release(); // will be deleted in the completion routine
        }
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::device::create(_Out_ UDECXUSBDEVICE &device, _In_ WDFDEVICE vhci, _In_ WDFMEMORY ctx_ext)
{
        PAGED_CODE();

        device = WDF_NO_HANDLE;
        auto &ext = get_device_ctx_ext(ctx_ext);

        device_init_ptr init(vhci);

        auto st = init ? prepare_init(init.ptr, ext.attr.hw.speed) : STATUS_INSUFFICIENT_RESOURCES;
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "UDECXUSBDEVICE_INIT %!STATUS!", st);
                return st;
        }

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, device_ctx);
        attr.EvtCleanupCallback = device_cleanup;
        attr.EvtDestroyCallback = device_destroy;
        attr.ParentObject = vhci;

        st = UdecxUsbDeviceCreate(&init.ptr, &attr, &device);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "UdecxUsbDeviceCreate %!STATUS!", st);
                return st;
        }
        wdf::object_delete dev_ptr(device);

        NT_ASSERT(!init); // zeroed by UdecxUsbDeviceCreate
        auto &ctx = *get_device_ctx(device);

        ctx.vhci = vhci;
        ctx.ctx_ext = ctx_ext;
        ext.ctx = &ctx;

        st = init_device(device, ctx);
        if (NT_SUCCESS(st) && (ctx.is_session_isolated() || ctx.is_user_isolated())) {
                st = session::init_device_isolation(device);
        }

        if (NT_SUCCESS(st)) {
                WdfObjectReference(ctx_ext); // owned by device until device_destroy
                Trace(TRACE_LEVEL_INFORMATION, "dev %04x", ptr04x(device));
                dev_ptr.release();
        } else {
                device = WDF_NO_HANDLE;
                ext.ctx = nullptr;
                ctx.ctx_ext = WDF_NO_HANDLE; // the work item still owns it
                set_flag(ctx.unplugged);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::device::async_detach_and_delete(_In_ UDECXUSBDEVICE device, _In_ bool reattach)
{
        auto &dev = *get_device_ctx(device);

        vhci::ioctl::plugout_hardware_ex req{};
        req.port = dev.port;
        req.source_id = dev.attributes().source_id;

        do_async_detach_and_delete(dev.vhci, req, reattach);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::async_detach_and_delete_all(_In_ WDFDEVICE vhci, _In_ const detach_all_options &opt)
{
        vhci::ioctl::plugout_hardware_ex req{};
        req.port = vhci::ioctl::PORT_ALL;
        req.session_logoff = opt.session_logoff;
        req.isolated_only = opt.isolated_only;

        if (opt.owner) {
                req.owner = *opt.owner;
                req.has_owner = true;
        }

        do_async_detach_and_delete(vhci, req);
}

/*
 * Callers passing plugout_and_delete = true must run at PASSIVE_LEVEL under
 * vhci_ctx::ude_lock (serializing against device::create / plugin).
 * Callers from other contexts or IRQLs must use async_detach_and_delete.
 *
 * @see vhci_ioctl.cpp, plugout_hardware.
 *
 * Call UdecxUsbDevicePlugOutAndDelete if UdecxUsbDevicePlugIn was successful.
 * After UdecxUsbDevicePlugOutAndDelete the client driver can no longer use UDECXUSBDEVICE.
 *
 * FIXME:
 * If call UdecxUsbDevicePlugOutAndDelete shortly after UdecxUsbDevicePlugIn,
 * it is highly likely it will not delete UDECXUSBDEVICE immediately.
 * In such case UDECXUSBDEVICE.EvtCleanupCallback will be called during the deletion of VHCI device only.
 * The reason is unknown, there are no any clarifications in API documentation about that.
 *
 * Therefore we have to close a socket and free a port here instead of device_cleanup,
 * otherwise next plugin_hardware will fail with ST_DEV_BUSY because the socket is still connected.
 *
 * FIXME: inability to delete UDECXUSBDEVICE causes leak of resources, drivers' memory consumption
 * raises over the time. Driver Verifier cannot detect it because all will be freed on driver unload.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED wdm::object_reference usbip::device::detach(
        _In_ UDECXUSBDEVICE device, _In_ bool plugout_and_delete, _In_ bool reattach, _In_ bool abortive)
{
        PAGED_CODE();
        wdm::object_reference thread;

        auto &dev = *get_device_ctx(device);
        auto vhci = dev.vhci;

        if (set_flag(dev.unplugged)) {
                TraceDbg("dev %04x, already unplugged", ptr04x(device));
                return thread;
        }

        bool was_plugged{};
        {
                wdf::waitlock lck(dev.state_lock);
                was_plugged = dev.plugged;
        }

        bool socket_closed{};
        if (auto f = dev.wsk_events() ? events::stop_receive_data : stop_receive_data_irp) {
                thread = f(device, socket_closed, abortive);
        }

        ExWaitForRundownProtectionRelease(&dev.sends.rundown); // cannot send after that
        ExWaitForRundownProtectionRelease(&dev.endpoints.rundown); // cannot create endpoints after that
        cancel_all_sent_requests(dev);
        stop_request_timeout_timer(dev);
        flush_request_completions(dev);

        if (socket_closed) {
                Trace(TRACE_LEVEL_INFORMATION, "dev %04x, connection closed", ptr04x(device));
                device_state_changed(dev, vhci::state::disconnected);
        }

        auto port = vhci::reclaim_roothub_port(device);
        if (port) {
                Trace(TRACE_LEVEL_INFORMATION, "port %d released", port);
        }

        wdf::ObjectRef ref(dev.ctx_ext); // prevent its destruction after UdecxUsbDevicePlugOutAndDelete
        auto &ext = get_device_ctx_ext(dev.ctx_ext);

        session::clear_pdo_properties(dev);

        if (plugout_and_delete) {
                if (was_plugged) {
                        auto force_delete = !get_flag(dev.endpoints.configured);
                        ::plugout_and_delete(vhci, device, ext.attr, port, force_delete);
                } else {
                        WdfObjectDelete(device);
                }
        }

        if (!reattach) {
                //
        } else if (ext.attr.params.reconnect) {
                auto ctx = get_vhci_ctx(vhci);
                auto delayed = plugout_and_delete && was_plugged;
                start_attach_attempts(vhci, *ctx, ext.attr, delayed); // keep the same owner across reattach
        } else {
                TraceDbg("port %d, reattach disabled", port);
        }

        return thread;
}
