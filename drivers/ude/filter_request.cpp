/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "filter_request.h"
#include "trace.h"
#include "filter_request.tmh"

#include "endpoint_list.h"
#include "device_ioctl.h"

#include <ude_filter/request.h>

#include <libdrv/dbgcommon.h>
#include <libdrv/usbdsc.h>
#include <libdrv/select.h>

namespace
{

using namespace usbip;
using namespace libdrv;

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void update_pipe_properties(_In_ device_ctx &dev, _In_ const USBD_INTERFACE_INFORMATION &intf)
{
        for (ULONG i = 0; i < intf.NumberOfPipes; ++i) {
                auto &pipe = intf.Pipes[i];

                auto endp_ref = find_endpoint(dev, pipe.EndpointAddress);
                if (!endp_ref) {
                        Trace(TRACE_LEVEL_ERROR, 
                                "interface %d.%d, Pipes[%lu], EndpointAddress %#x{%s} -> not found",
                                intf.InterfaceNumber, intf.AlternateSetting, i, pipe.EndpointAddress, 
                                usbd_pipe_type_str(pipe.PipeType));

                        continue;
                }
                auto endp = get_endpoint_ctx(endp_ref.get<UDECXUSBENDPOINT>());

                wdf::spinlock lck(dev.endpoint_list_lock);
                NT_ASSERT(usb_endpoint_type(endp->descriptor) == pipe.PipeType);

                TraceDbg("interface %d.%d, %#x/%#x/%#x, Pipes[%lu], EndpointAddress %#x{%s %s[%d]} -> PipeHandle %04x (was %04x)",
                        intf.InterfaceNumber, intf.AlternateSetting, intf.Class, intf.SubClass, intf.Protocol,
                        i, pipe.EndpointAddress, usbd_pipe_type_str(pipe.PipeType),
                        usb_endpoint_dir_out(endp->descriptor) ? "Out" : "In", usb_endpoint_num(endp->descriptor),
                        ptr04x(pipe.PipeHandle), ptr04x(endp->PipeHandle));

                endp->PipeHandle = pipe.PipeHandle;
                // endp->interface_number = intf.InterfaceNumber;
                // endp->alternate_setting = intf.AlternateSetting;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto clear_endpoint_stall(
        _In_ device_ctx &dev,
        _Inout_ USB_DEFAULT_PIPE_SETUP_PACKET &pkt,
        _In_reads_bytes_(payload_size) const char *payload,
        _In_ ULONG payload_size)
{
        if (payload_size < sizeof(_URB_PIPE_REQUEST)) {
                return STATUS_INVALID_PARAMETER;
        }

        auto &r = *reinterpret_cast<const _URB_PIPE_REQUEST*>(payload);
        if (r.Hdr.Length < sizeof(r) || r.Hdr.Length > payload_size) {
                return STATUS_INVALID_PARAMETER;
        }

        if (auto endp_ref = find_endpoint(dev, r.PipeHandle)) {
                auto endp = get_endpoint_ctx(endp_ref.get<UDECXUSBENDPOINT>());
                auto addr = endp->descriptor.bEndpointAddress;
                pkt = device::make_clear_endpoint_stall(addr);
                TraceDbg("PipeHandle %04x, bEndpointAddress %#x", ptr04x(r.PipeHandle), addr);
                return STATUS_SUCCESS;
        }

        Trace(TRACE_LEVEL_ERROR, "PipeHandle %04x not found", ptr04x(r.PipeHandle));
        return STATUS_INVALID_HANDLE;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto select_configuration(
        _In_ device_ctx &dev,
        _Inout_ USB_DEFAULT_PIPE_SETUP_PACKET &pkt,
        _In_reads_bytes_(payload_size) const char *payload,
        _In_ ULONG payload_size)
{
        if (payload_size < offsetof(_URB_SELECT_CONFIGURATION, Interface)) {
                return STATUS_INVALID_PARAMETER;
        }

        auto &r = *reinterpret_cast<const _URB_SELECT_CONFIGURATION*>(payload);
        if (r.Hdr.Length < offsetof(_URB_SELECT_CONFIGURATION, Interface) || r.Hdr.Length > payload_size) {
                return STATUS_INVALID_PARAMETER;
        }

        auto cd = r.ConfigurationDescriptor; // null if unconfigured
        if (cd) {
                auto base = reinterpret_cast<const char*>(cd);
                auto end = payload + payload_size;
                if (base < payload + r.Hdr.Length || base > end || static_cast<size_t>(end - base) < sizeof(*cd)) {
                        return STATUS_INVALID_PARAMETER;
                }
        }

        {
                char buf[SELECT_CONFIGURATION_STR_BUFSZ];
                TraceDbg("%s", select_configuration_str(buf, sizeof(buf), &r));
        }

        UCHAR cfg{}; // FIXME: can't pass -1 if unconfigured

        if (cd) {
                cfg = cd->bConfigurationValue;

                auto cfg_end = payload + r.Hdr.Length;
                auto intf = &r.Interface;

                for (int i = 0; i < cd->bNumInterfaces && is_valid(intf, cfg_end); ++i, intf = next(intf)) {
                        update_pipe_properties(dev, *intf);
                }
        }

        pkt = device::make_set_configuration(cfg);
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto select_interface(
        _In_ device_ctx &dev,
        _Inout_ USB_DEFAULT_PIPE_SETUP_PACKET &pkt,
        _In_reads_bytes_(payload_size) const char *payload,
        _In_ ULONG payload_size)
{
        if (payload_size < offsetof(_URB_SELECT_INTERFACE, Interface)) {
                return STATUS_INVALID_PARAMETER;
        }

        auto &r = *reinterpret_cast<const _URB_SELECT_INTERFACE*>(payload);
        auto end = payload + r.Hdr.Length;

        if (r.Hdr.Length < offsetof(_URB_SELECT_INTERFACE, Interface) ||
            r.Hdr.Length > payload_size ||
            !is_valid(&r.Interface, end)) {
                return STATUS_INVALID_PARAMETER;
        }

        {
                char buf[SELECT_INTERFACE_STR_BUFSZ];
                TraceDbg("%s", select_interface_str(buf, sizeof(buf), r));
        }

        auto &i = r.Interface;
        update_pipe_properties(dev, i);
        pkt = device::make_set_interface(i.InterfaceNumber, i.AlternateSetting);

        return STATUS_SUCCESS;
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::filter::unpack_request(_In_ device_ctx &dev, _Inout_ _URB_CONTROL_TRANSFER_EX &r)
{
        if (!is_request(dev.filter_token, r)) {
                r.Hdr.Status = USBD_STATUS_INVALID_PARAMETER;
                return STATUS_INVALID_PARAMETER;
        }

        r.Timeout = 0;

        auto &env = *static_cast<const request_header*>(r.TransferBuffer);
        if (env.token != dev.filter_token || env.reserved ||
            !is_request_function(env.function) || env.payload_size < sizeof(_URB_HEADER)) {
                r.Hdr.Status = USBD_STATUS_INVALID_PARAMETER;
                return STATUS_INVALID_PARAMETER;
        }

        r.TransferFlags ^= USBD_TRANSFER_DIRECTION_IN; // flip direction

        auto func_name = urb_function_str(env.function);
        TraceDbg("%s", func_name);

        auto payload = reinterpret_cast<const char*>(env.payload());
        NTSTATUS st;

        switch (auto &pkt = get_setup_packet(r); env.function) {
        case URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL:
        case URB_FUNCTION_SYNC_RESET_PIPE:
        case URB_FUNCTION_SYNC_CLEAR_STALL:
                static_assert(is_request_function(URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL));
                static_assert(is_request_function(URB_FUNCTION_SYNC_RESET_PIPE));
                static_assert(is_request_function(URB_FUNCTION_SYNC_CLEAR_STALL));
                st = clear_endpoint_stall(dev, pkt, payload, env.payload_size);
                break;
        case URB_FUNCTION_SELECT_INTERFACE:
                static_assert(is_request_function(URB_FUNCTION_SELECT_INTERFACE));
                st = select_interface(dev, pkt, payload, env.payload_size);
                break;
        case URB_FUNCTION_SELECT_CONFIGURATION:
                static_assert(is_request_function(URB_FUNCTION_SELECT_CONFIGURATION));
                st = select_configuration(dev, pkt, payload, env.payload_size);
                break;
        default:
                st = STATUS_INVALID_PARAMETER;
                Trace(TRACE_LEVEL_ERROR, "Unexpected %s", func_name);
                NT_ASSERT(!"Unexpected URB Function");
        }

        if (!NT_SUCCESS(st)) {
                r.Hdr.Status = st == STATUS_INVALID_HANDLE ? USBD_STATUS_INVALID_PIPE_HANDLE : USBD_STATUS_INVALID_PARAMETER;
        }

        return st;
}
