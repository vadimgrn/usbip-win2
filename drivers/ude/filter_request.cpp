/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "filter_request.h"
#include "trace.h"
#include "filter_request.tmh"

#include "vhci.h"
#include "device.h"
#include "device_ioctl.h"
#include "endpoint_list.h"
#include "isolation.h"
#include "volume_isolation.h"

#include <usbip/offsetof_ex.h>
#include <libdrv/dbgcommon.h>
#include <libdrv/usbdsc.h>

namespace
{

using namespace usbip;
using namespace libdrv;

static_assert(sizeof(LONG) == sizeof(USBD_STATUS));
static_assert(sizeof(void*) == sizeof(USBD_PIPE_HANDLE));

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void set_output(_In_ WDFREQUEST request, _In_ USBD_STATUS usbd_status)
{
        const auto out_sz = vhci::ioctl::filter_usb_request::output_size();

        void *buf{};
        auto st = WdfRequestRetrieveOutputBuffer(request, out_sz, &buf, nullptr);
        if (NT_SUCCESS(st)) {
                auto out = static_cast<vhci::ioctl::filter_usb_request*>(buf);
                out->size = out_sz;
                out->usbd_status = usbd_status;
                WdfRequestSetInformation(request, out_sz);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
USBD_STATUS to_usbd_status(_In_ NTSTATUS st)
{
        switch (st) {
        case STATUS_INVALID_HANDLE:
                return USBD_STATUS_INVALID_PIPE_HANDLE;
        case STATUS_INVALID_PARAMETER:
                return USBD_STATUS_INVALID_PARAMETER;
        case STATUS_DEVICE_NOT_CONNECTED:
                return USBD_STATUS_DEVICE_GONE;
        case STATUS_CANCELLED:
                return USBD_STATUS_CANCELED;
        default:
                return USBD_STATUS_INTERNAL_HC_ERROR;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void update_pipe_properties(
        _In_ device_ctx &dev,
        _In_reads_(pipe_count) const vhci::ioctl::filter_pipe_mapping *pipes,
        _In_ ULONG pipe_count)
{
        for (ULONG i = 0; i < pipe_count; ++i) {
                const auto &pipe = pipes[i];

                auto endp_ref = find_endpoint(dev, pipe.endpoint_address);
                if (!endp_ref) {
                        Trace(TRACE_LEVEL_ERROR, "pipes[%lu], EndpointAddress %#x -> not found",
                                                  i, pipe.endpoint_address);
                        continue;
                }
                auto endp = get_endpoint_ctx(endp_ref.get<UDECXUSBENDPOINT>());

                wdf::spinlock lck(dev.endpoint_list_lock);

                TraceDbg("pipes[%lu], EndpointAddress %#x{%s %s[%d]} -> PipeHandle %04x (was %04x)",
                        i, pipe.endpoint_address, usbd_pipe_type_str(usb_endpoint_type(endp->descriptor)),
                        usb_endpoint_dir_out(endp->descriptor) ? "Out" : "In", usb_endpoint_num(endp->descriptor),
                        ptr04x(pipe.pipe_handle), ptr04x(endp->PipeHandle));

                endp->PipeHandle = pipe.pipe_handle;
        }
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::filter::handle_usb_request(_In_ WDFDEVICE vhci, _In_ WDFREQUEST request)
{
        const auto hdr_size = static_cast<size_t>(offsetof_ex(vhci::ioctl::filter_usb_request, pipes));

        void *in_buf{};
        size_t in_len{};
        auto st = WdfRequestRetrieveInputBuffer(request, hdr_size, &in_buf, &in_len);
        if (!NT_SUCCESS(st)) {
                set_output(request, USBD_STATUS_INVALID_PARAMETER);
                return st;
        }

        const auto *in = static_cast<const vhci::ioctl::filter_usb_request*>(in_buf);
        if (in_len < hdr_size ||
            in->size != in_len ||
            in->pipe_count > (in_len - hdr_size)/sizeof(*in->pipes) ||
            in->size != vhci::ioctl::filter_usb_request_size(in->pipe_count) ||
            !in->device_id) {
                set_output(request, USBD_STATUS_INVALID_PARAMETER);
                return STATUS_INVALID_PARAMETER;
        }

        wdf::ObjectRef device;
        st = vhci::get_device(vhci, in->port, device);
        if (!NT_SUCCESS(st)) {
                set_output(request, to_usbd_status(st));
                return st;
        }

        auto hdev = device.get<UDECXUSBDEVICE>();
        auto &dev = *get_device_ctx(hdev);

        if (dev.id != in->device_id || get_flag(dev.unplugged)) {
                set_output(request, USBD_STATUS_DEVICE_GONE);
                return STATUS_DEVICE_NOT_CONNECTED;
        }

        if (dev.is_isolated() && !session::is_filter_verified(dev)) {
                Trace(TRACE_LEVEL_ERROR,
                      "dev %04x, port %d, isolated filter request missing ude_filter verification; detaching",
                      ptr04x(hdev), dev.port);
                device::async_detach_and_delete(hdev, false);
                set_output(request, USBD_STATUS_INTERNAL_HC_ERROR);
                return STATUS_ACCESS_DENIED;
        }

        if (dev.ep0 == WDF_NO_HANDLE) {
                set_output(request, USBD_STATUS_INTERNAL_HC_ERROR);
                return STATUS_INVALID_DEVICE_STATE;
        }

        switch (in->op) {
        using vhci::ioctl::filter_usb_op;
        case filter_usb_op::select_configuration:
                update_pipe_properties(dev, in->pipes, in->pipe_count);
                st = device::set_configuration(hdev, request, in->config_value);
                break;
        case filter_usb_op::select_interface:
                update_pipe_properties(dev, in->pipes, in->pipe_count);
                st = device::set_interface(hdev, request, in->interface_number, in->alternate_setting);
                break;
        case filter_usb_op::clear_endpoint_stall:
                if (in->pipe_count) {
                        st = STATUS_INVALID_PARAMETER;
                } else if (auto endp_ref = find_endpoint(dev, in->pipe_handle)) {
                        st = device::clear_endpoint_stall(endp_ref.get<UDECXUSBENDPOINT>(), request);
                } else {
                        Trace(TRACE_LEVEL_ERROR, "PipeHandle %04x not found", ptr04x(in->pipe_handle));
                        st = STATUS_INVALID_HANDLE;
                }
                break;
        default:
                st = STATUS_INVALID_PARAMETER;
                Trace(TRACE_LEVEL_ERROR, "Unexpected filter_usb_op %u", static_cast<unsigned>(in->op));
        }

        if (st != STATUS_PENDING && !NT_SUCCESS(st)) {
                set_output(request, to_usbd_status(st));
        }

        return st;
}
