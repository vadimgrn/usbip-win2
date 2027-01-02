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

#include <usbip/vhci.h>

namespace
{

using namespace usbip;
using namespace libdrv;

static_assert(sizeof(vhci::ioctl::filter_pipe_mapping::pipe_handle) == sizeof(USBD_PIPE_HANDLE));
static_assert(sizeof(vhci::ioctl::filter_usb_request::usbd_status) == sizeof(USBD_STATUS));

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr auto to_usbd_status(_In_ NTSTATUS st)
{
        switch (st) {
        case STATUS_INVALID_HANDLE:
                return USBD_STATUS_INVALID_PIPE_HANDLE;
        case STATUS_BUFFER_TOO_SMALL:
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
void set_output(_In_ WDFREQUEST request, _In_ USBD_STATUS usbd_status)
{
        vhci::ioctl::filter_usb_request *out{};
        constexpr auto out_sz = out->output_size();

        auto st = wdf::retrieve_output_buffer(request, out, out_sz);
        if (NT_SUCCESS(st)) {
                out->size = out_sz;
                out->usbd_status = usbd_status;
                WdfRequestSetInformation(request, out_sz);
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

                wdm::spin_lock lck(dev.endpoints.lock);

                TraceDbg("pipes[%lu], EndpointAddress %#x{%s %s[%d]} -> PipeHandle %04x (was %04x)",
                        i, pipe.endpoint_address, usbd_pipe_type_str(usb_endpoint_type(endp->descriptor)),
                        usb_endpoint_dir_out(endp->descriptor) ? "Out" : "In", usb_endpoint_num(endp->descriptor),
                        ptr04x(pipe.pipe_handle), ptr04x(endp->PipeHandle));

                endp->PipeHandle = pipe.pipe_handle;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto retrieve_input(_In_ WDFREQUEST request, _Out_ const vhci::ioctl::filter_usb_request* &in)
{
        constexpr auto hdr_size = offsetof_ex(vhci::ioctl::filter_usb_request, pipes);

        size_t in_len;
        auto st = wdf::retrieve_input_buffer(request, in, hdr_size, &in_len);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto ok = in_len >= hdr_size &&
                  in->size == in_len &&
                  in->pipe_count <= (in_len - hdr_size)/sizeof(*in->pipes) &&
                  in->size == vhci::ioctl::filter_usb_request_size(in->pipe_count) &&
                  in->device_id;

        if (!ok) {
                in = nullptr;
                return STATUS_INVALID_PARAMETER;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS do_handle_usb_request(_In_ WDFDEVICE vhci, _In_ WDFREQUEST request)
{
        const vhci::ioctl::filter_usb_request *in;
        auto st = retrieve_input(request, in);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        wdf::ObjectRef device;
        st = vhci::get_device(vhci, in->port, device);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto hdev = device.get<UDECXUSBDEVICE>();
        auto &dev = *get_device_ctx(hdev);

        if (dev.id != in->device_id || get_flag(dev.unplugged)) {
                return STATUS_DEVICE_NOT_CONNECTED;
        }

        if (session::is_filter_unverified(dev)) {
                Trace(TRACE_LEVEL_ERROR,
                      "dev %04x, port %d, isolated filter request missing ude_filter verification; detaching",
                      ptr04x(hdev), dev.port);

                device::async_detach_and_delete(hdev, false);
                return STATUS_ACCESS_DENIED;
        }

        switch (in->op) {
        using vhci::ioctl::filter_usb_op;
        case filter_usb_op::select_configuration: {
                update_pipe_properties(dev, in->pipes, in->pipe_count);
                auto &sc = in->select_configuration;
                if (dev.endpoints.config_state.claim(sc.config_value, sc.has_before_seq, sc.before_seq)) {
                        TraceDbg("dev %04x, ConfigurationValue %d already set via UDE (before_seq %I64u, valid %!bool!)",
                                 ptr04x(hdev), sc.config_value, sc.before_seq, sc.has_before_seq);
                        return STATUS_SUCCESS;
                }
                return device::set_configuration(hdev, request, sc.config_value);
        }
        case filter_usb_op::query_config_seq: {
                if (in->pipe_count) {
                        return STATUS_INVALID_PARAMETER;
                }
                auto seq = dev.endpoints.config_state.seq();

                vhci::ioctl::filter_usb_request *out{};
                constexpr auto out_sz = out->query_config_seq_output_size();

                st = wdf::retrieve_output_buffer(request, out, out_sz);
                if (!NT_SUCCESS(st)) {
                        return st;
                }

                out->size = out_sz;
                out->usbd_status = USBD_STATUS_SUCCESS;
                out->query_config_seq.config_seq = seq;
                WdfRequestSetInformation(request, out_sz);
                return STATUS_SUCCESS;
        }
        case filter_usb_op::select_interface:
                update_pipe_properties(dev, in->pipes, in->pipe_count);
                return device::set_interface(hdev, request,
                                in->select_interface.interface_number,
                                in->select_interface.alternate_setting);
        case filter_usb_op::clear_endpoint_stall:
                if (in->pipe_count) {
                        return STATUS_INVALID_PARAMETER;
                }
                if (auto ep = find_endpoint(dev, in->clear_endpoint_stall.pipe_handle)) {
                        return device::clear_endpoint_stall(ep.get<UDECXUSBENDPOINT>(), request);
                }
                Trace(TRACE_LEVEL_ERROR, "PipeHandle %04x not found", ptr04x(in->clear_endpoint_stall.pipe_handle));
                return STATUS_INVALID_HANDLE;
        default:
                Trace(TRACE_LEVEL_ERROR, "Unexpected filter_usb_op %u", static_cast<unsigned int>(in->op));
                return STATUS_INVALID_PARAMETER;
        }
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::filter::handle_usb_request(_In_ WDFDEVICE vhci, _In_ WDFREQUEST request)
{
        auto st = do_handle_usb_request(vhci, request);
        if (st != STATUS_PENDING && !WdfRequestGetInformation(request)) {
                set_output(request, NT_SUCCESS(st) ? USBD_STATUS_SUCCESS : to_usbd_status(st));
        }
        return st;
}
