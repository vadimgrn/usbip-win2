/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "int_dev_ctrl.h"
#include "trace.h"
#include "int_dev_ctrl.tmh"

#include "irp.h"
#include "driver.h"

#include <libdrv/remove_lock.h>
#include <libdrv/ch9.h>
#include <libdrv/usbd_helper.h>
#include <libdrv/dbgcommon.h>
#include <libdrv/ioctl.h>
#include <libdrv/utils.h>
#include <libdrv/select.h>
#include <libdrv/usbdsc.h>
#include <usbip/offsetof_ex.h>

#include <ntintsafe.h>

using namespace usbip;
using namespace libdrv;

namespace
{

struct irp_args
{
        IRP *orig_irp;
        void *tag;
};

union select_config_context
{
        void *as_context{};
        struct {
                UINT64 before_seq : 63;
                UINT64 valid : 1;
        } s;
};
static_assert(sizeof(select_config_context) == sizeof(void*));

constexpr bool is_post_process_urb(_In_ USHORT function)
{
        switch (function) {
        case URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL:
        case URB_FUNCTION_SYNC_RESET_PIPE:
        case URB_FUNCTION_SYNC_CLEAR_STALL:
        case URB_FUNCTION_SELECT_INTERFACE:
        case URB_FUNCTION_SELECT_CONFIGURATION:
                return true;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void fail_urb_irp(_Inout_ IRP *irp, _In_ NTSTATUS st, _In_ USBD_STATUS usbd_st)
{
        NT_ASSERT(!NT_SUCCESS(st));
        NT_ASSERT(USBD_ERROR(usbd_st));

        if (auto urb = urb_from_irp(irp)) {
                urb->UrbHeader.Status = usbd_st;
        }

        irp->IoStatus.Status = st;
        irp->IoStatus.Information = 0;
}

/*
 * DeviceObject can be NULL in exactly one situation: when a driver self-allocates an IRP
 * (e.g. via IoAllocateIrp) without an extra stack location and without manually stamping
 * its own device object into the current stack location before setting the completion routine.
 */
_Function_class_(IO_COMPLETION_ROUTINE)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS request_complete(
        _In_ DEVICE_OBJECT*, _In_ IRP *irp, _In_reads_opt_(_Inexpressible_("varies")) void *context)
{
        auto &fltr = *static_cast<filter_ext*>(context);
        auto &args = get_params_others<irp_args>(IoGetCurrentIrpStackLocation(irp));

        remove_lock_guard lck(fltr.remove_lock, adopt_lock, args.tag);
        NT_ASSERT(lck.tag() != irp);

        auto orig_irp = args.orig_irp;
        NT_ASSERT(orig_irp);

        irp_ptr rip(irp);
        unique_ptr buf(irp->AssociatedIrp.SystemBuffer);

        auto st = irp->IoStatus.Status;
        auto usbd_st = USBD_STATUS_SUCCESS;

        if (auto req = buf.get<vhci::ioctl::filter_usb_request>();
            req && irp->IoStatus.Information >= req->output_size()) {
                static_assert(sizeof(usbd_st) == sizeof(req->usbd_status));
                usbd_st = static_cast<USBD_STATUS>(req->usbd_status);
        }

        auto vhci = get_hub_vhci(*fltr.parent);

        if (!NT_SUCCESS(st) || USBD_ERROR(usbd_st)) {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, irp %04x -> vhci %04x, %!STATUS!, USBD_STATUS_%s",
                        ptr04x(fltr.self), ptr04x(irp), ptr04x(vhci), st, get_usbd_status(usbd_st));

                fail_urb_irp(orig_irp,
                                !NT_SUCCESS(st) ? st : STATUS_UNSUCCESSFUL,
                                USBD_ERROR(usbd_st) ? usbd_st : USBD_STATUS_INTERNAL_HC_ERROR);
        } else {
                TraceDbg("dev %04x, irp %04x -> vhci %04x, %!STATUS!, USBD_STATUS_%s",
                                ptr04x(fltr.self), ptr04x(irp), ptr04x(vhci), st, get_usbd_status(usbd_st));
        }

        CompleteRequest(orig_irp);
        return StopCompletion;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
vhci::ioctl::filter_usb_request* alloc_filter_request(
        _Inout_ unique_ptr &buf, _Out_ ULONG &buf_size,
        _In_ ULONG port, _In_ UINT64 device_id,
        _In_ vhci::ioctl::filter_usb_op op, _In_ ULONG pipe_count)
{
        buf.reset();
        buf_size = 0;

        ULONG pipes_bytes{};
        auto st = RtlULongMult(pipe_count, static_cast<ULONG>(sizeof(vhci::ioctl::filter_pipe_mapping)), &pipes_bytes);
        if (!NT_SUCCESS(st)) {
                return nullptr;
        }

        const auto hdr_size = static_cast<ULONG>(offsetof_ex(vhci::ioctl::filter_usb_request, pipes));
        st = RtlULongAdd(hdr_size, pipes_bytes, &buf_size);
        if (!NT_SUCCESS(st)) {
                return nullptr;
        }

        buf = unique_ptr(NonPagedPoolNx, buf_size);
        if (!buf) {
                Trace(TRACE_LEVEL_ERROR, "Can't allocate %lu bytes", buf_size);
                return nullptr;
        }

        auto req = buf.get<vhci::ioctl::filter_usb_request>();
        req->size = buf_size;
        req->device_id = device_id;
        req->port = static_cast<int>(port);
        req->pipe_count = pipe_count;
        req->op = op;

        return req;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
_IRQL_requires_same_
NTSTATUS send_request(
        _In_ filter_ext &fltr, _In_ DEVICE_OBJECT *vhci, _Inout_ remove_lock_guard &lck,
        _Inout_ unique_ptr &buf, _In_ ULONG buf_size, _In_ IRP *orig_irp)
{
        irp_ptr irp(vhci->StackSize + 1, false); // plus one for this driver's parameters
        if (!irp) {
                Trace(TRACE_LEVEL_ERROR, "IoAllocateIrp error");
                fail_urb_irp(orig_irp, STATUS_INSUFFICIENT_RESOURCES, USBD_STATUS_INSUFFICIENT_RESOURCES);
                return ContinueCompletion;
        }

        IoSetNextIrpStackLocation(irp.get());
        auto next = IoGetNextIrpStackLocation(irp.get());

        next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
        auto &ioctl = next->Parameters.DeviceIoControl;

        ioctl.IoControlCode = vhci::ioctl::INTERNAL_FILTER_USB_REQUEST;
        ioctl.InputBufferLength = buf_size;
        ioctl.OutputBufferLength = static_cast<ULONG>(vhci::ioctl::filter_usb_request::output_size());

        irp->AssociatedIrp.SystemBuffer = buf.release();

        IoSetCompletionRoutine(irp.get(), request_complete, &fltr, true, true, true);

        auto &args = get_params_others<irp_args>(IoGetCurrentIrpStackLocation(irp.get()));
        args.orig_irp = orig_irp;
        args.tag = lck.clear();

        TraceDbg("dev %04x, irp %04x -> vhci %04x", ptr04x(fltr.self), ptr04x(irp.get()), ptr04x(vhci));

        IoCallDriver(vhci, irp.release()); // completion routine will be called anyway
        return StopCompletion;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void copy_pipes(
        _Out_writes_(intf.NumberOfPipes) vhci::ioctl::filter_pipe_mapping *dst,
        _In_ const USBD_INTERFACE_INFORMATION &intf)
{
        for (ULONG i = 0; i < intf.NumberOfPipes; ++i) {
                const auto &p = intf.Pipes[i];
                dst[i] = { .pipe_handle = p.PipeHandle, .endpoint_address = p.EndpointAddress };
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS send_clear_endpoint_stall(
        _In_ filter_ext &fltr, _In_ DEVICE_OBJECT *vhci, _In_ ULONG port, _In_ UINT64 device_id,
        _Inout_ remove_lock_guard &lck, _In_ const URB &urb, _In_ IRP *orig_irp)
{
        const auto &r = urb.UrbPipeRequest;
        if (r.Hdr.Length < sizeof(r)) {
                Trace(TRACE_LEVEL_ERROR, "Invalid URB length %hu", r.Hdr.Length);
                fail_urb_irp(orig_irp, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER);
                return ContinueCompletion;
        }

        TraceDbg("dev %04x, %s, PipeHandle %04x", ptr04x(fltr.self),
                  urb_function_str(r.Hdr.Function), ptr04x(r.PipeHandle));

        unique_ptr buf;
        ULONG buf_size{};
        auto req = alloc_filter_request(buf, buf_size, port, device_id,
                                        vhci::ioctl::filter_usb_op::clear_endpoint_stall, 0);
        if (!req) {
                fail_urb_irp(orig_irp, STATUS_INSUFFICIENT_RESOURCES, USBD_STATUS_INSUFFICIENT_RESOURCES);
                return ContinueCompletion;
        }

        req->clear_endpoint_stall.pipe_handle = r.PipeHandle;
        return send_request(fltr, vhci, lck, buf, buf_size, orig_irp);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
__declspec(noinline) void trace_select_configuration(
        _In_ const filter_ext &fltr, _In_ const _URB_SELECT_CONFIGURATION &r)
{
        char str[SELECT_CONFIGURATION_STR_BUFSZ];
        TraceDbg("dev %04x, %s", ptr04x(fltr.self), select_configuration_str(str, sizeof(str), &r));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
__declspec(noinline) void trace_select_interface(
        _In_ const filter_ext &fltr, _In_ const _URB_SELECT_INTERFACE &r)
{
        char buf[SELECT_INTERFACE_STR_BUFSZ];
        TraceDbg("dev %04x, %s", ptr04x(fltr.self), select_interface_str(buf, sizeof(buf), r));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS send_select_interface(
        _In_ filter_ext &fltr, _In_ DEVICE_OBJECT *vhci, _In_ ULONG port, _In_ UINT64 device_id,
        _Inout_ remove_lock_guard &lck, _In_ const _URB_SELECT_INTERFACE &r, _In_ IRP *orig_irp)
{
        if (WPP_LEVEL_FLAGS_ENABLED(TRACE_LEVEL_VERBOSE, FLAG_DBG)) {
                trace_select_interface(fltr, r);
        }

        auto end = reinterpret_cast<const char*>(&r) + r.Hdr.Length;
        if (!(r.Hdr.Length >= offsetof(_URB_SELECT_INTERFACE, Interface) && is_valid(&r.Interface, end))) {
                Trace(TRACE_LEVEL_ERROR, "Invalid _URB_SELECT_INTERFACE");
                fail_urb_irp(orig_irp, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER);
                return ContinueCompletion;
        }

        const auto &intf = r.Interface;

        unique_ptr buf;
        ULONG buf_size{};
        auto req = alloc_filter_request(buf, buf_size, port, device_id,
                                        vhci::ioctl::filter_usb_op::select_interface, intf.NumberOfPipes);

        if (!req) {
                fail_urb_irp(orig_irp, STATUS_INSUFFICIENT_RESOURCES, USBD_STATUS_INSUFFICIENT_RESOURCES);
                return ContinueCompletion;
        }

        req->select_interface.interface_number = intf.InterfaceNumber;
        req->select_interface.alternate_setting = intf.AlternateSetting;
        copy_pipes(req->pipes, intf);

        return send_request(fltr, vhci, lck, buf, buf_size, orig_irp);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool validate_select_configuration(_In_ const _URB_SELECT_CONFIGURATION &r, _Out_ ULONG &pipe_count)
{
        pipe_count = 0;

        if (r.Hdr.Length < offsetof(_URB_SELECT_CONFIGURATION, Interface)) {
                Trace(TRACE_LEVEL_ERROR, "Invalid _URB_SELECT_CONFIGURATION");
                return false;
        }

        auto cd = r.ConfigurationDescriptor; // null if unconfigured
        if (!cd) {
                return true;
        }

        if (!is_valid(*cd)) {
                Trace(TRACE_LEVEL_ERROR, "Invalid ConfigurationDescriptor");
                return false;
        }

        auto cfg_end = reinterpret_cast<const char*>(&r) + r.Hdr.Length;
        auto intf = &r.Interface;

        int i = 0;
        for (; i < cd->bNumInterfaces && is_valid(intf, cfg_end); ++i, intf = next(intf)) {
                auto st = RtlULongAdd(pipe_count, intf->NumberOfPipes, &pipe_count);
                if (!NT_SUCCESS(st)) {
                        return false;
                }
        }

        if (i != cd->bNumInterfaces) {
                Trace(TRACE_LEVEL_ERROR, "Invalid interface %d of %u in _URB_SELECT_CONFIGURATION", i, cd->bNumInterfaces);
                return false;
        }

        return true;
}

/*
 * @see drivers/usb/usbip/stub_rx.c, tweak_set_configuration_cmd
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS send_select_configuration(
        _In_ filter_ext &fltr, _In_ DEVICE_OBJECT *vhci, _In_ ULONG port, _In_ UINT64 device_id,
        _Inout_ remove_lock_guard &lck, _In_ const _URB_SELECT_CONFIGURATION &r, _In_ IRP *orig_irp,
        _In_ select_config_context sc = {})
{
        if (WPP_LEVEL_FLAGS_ENABLED(TRACE_LEVEL_VERBOSE, FLAG_DBG)) {
                trace_select_configuration(fltr, r);
        }

        ULONG pipe_count{};
        if (!validate_select_configuration(r, pipe_count)) {
                fail_urb_irp(orig_irp, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER);
                return ContinueCompletion;
        }

        unique_ptr buf;
        ULONG buf_size{};
        auto req = alloc_filter_request(buf, buf_size, port, device_id,
                                        vhci::ioctl::filter_usb_op::select_configuration, pipe_count);

        if (!req) {
                fail_urb_irp(orig_irp, STATUS_INSUFFICIENT_RESOURCES, USBD_STATUS_INSUFFICIENT_RESOURCES);
                return ContinueCompletion;
        }

        req->select_configuration.before_seq = sc.s.before_seq;
        req->select_configuration.has_before_seq = sc.s.valid;

        if (auto cd = r.ConfigurationDescriptor) {
                req->select_configuration.config_value = cd->bConfigurationValue;

                auto intf = &r.Interface;
                ULONG idx{};

                for (int i = 0; i < cd->bNumInterfaces; ++i, intf = next(intf)) {
                        NT_ASSERT(is_valid(intf, reinterpret_cast<const char*>(&r) + r.Hdr.Length));
                        NT_ASSERT(idx + intf->NumberOfPipes <= pipe_count);
                        copy_pipes(req->pipes + idx, *intf);
                        idx += intf->NumberOfPipes;
                }

                NT_ASSERT(idx == pipe_count);
        }

        return send_request(fltr, vhci, lck, buf, buf_size, orig_irp);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS post_process_urb(
        _In_ filter_ext &fltr, _Inout_ remove_lock_guard &lck, _In_ const URB &urb, _In_ IRP *orig_irp,
        _In_ select_config_context sc = {})
{
        auto &hdr = urb.UrbHeader;

        if (!is_post_process_urb(hdr.Function)) {
                TraceDbg("dev %04x, %s", ptr04x(fltr.self), urb_function_str(hdr.Function));
                return ContinueCompletion;
        }

        auto device_id = get_device_id(fltr);
        auto port = get_device_port(fltr);
        auto vhci = get_hub_vhci(*fltr.parent);

        if (!(device_id && port && vhci)) {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, missing port(%lu)/device_id(%I64u)/vhci(%04x)",
                      ptr04x(fltr.self), port, device_id, ptr04x(vhci));
                fail_urb_irp(orig_irp, STATUS_INVALID_DEVICE_STATE, USBD_STATUS_INTERNAL_HC_ERROR);
                return ContinueCompletion;
        }

        switch (hdr.Function) {
        case URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL:
        case URB_FUNCTION_SYNC_RESET_PIPE:
        case URB_FUNCTION_SYNC_CLEAR_STALL:
                return send_clear_endpoint_stall(fltr, vhci, port, device_id, lck, urb, orig_irp);
        case URB_FUNCTION_SELECT_INTERFACE:
                return send_select_interface(fltr, vhci, port, device_id, lck, urb.UrbSelectInterface, orig_irp);
        case URB_FUNCTION_SELECT_CONFIGURATION:
                return send_select_configuration(fltr, vhci, port, device_id, lck, urb.UrbSelectConfiguration, orig_irp, sc);
        default:
                NT_ASSERT(!"hdr.Function");
                return ContinueCompletion;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr auto get_request_type(_In_ const URB &urb)
{
        UCHAR bmRequestType;

        switch (urb.UrbHeader.Function) {
        case URB_FUNCTION_VENDOR_DEVICE:
                bmRequestType = USB_TYPE_VENDOR | USB_RECIP_DEVICE;
                break;
        case URB_FUNCTION_VENDOR_INTERFACE:
                bmRequestType = USB_TYPE_VENDOR | USB_RECIP_INTERFACE;
                break;
        case URB_FUNCTION_VENDOR_ENDPOINT:
                bmRequestType = USB_TYPE_VENDOR | USB_RECIP_ENDPOINT;
                break;
        case URB_FUNCTION_VENDOR_OTHER:
                bmRequestType = USB_TYPE_VENDOR | USB_RECIP_OTHER;
                break;
        case URB_FUNCTION_CLASS_DEVICE:
                bmRequestType = USB_TYPE_CLASS | USB_RECIP_DEVICE;
                break;
        case URB_FUNCTION_CLASS_INTERFACE:
                bmRequestType = USB_TYPE_CLASS | USB_RECIP_INTERFACE;
                break;
        case URB_FUNCTION_CLASS_ENDPOINT:
                bmRequestType = USB_TYPE_CLASS | USB_RECIP_ENDPOINT;
                break;
        case URB_FUNCTION_CLASS_OTHER:
                bmRequestType = USB_TYPE_CLASS | USB_RECIP_OTHER;
                break;
        default:
                return UCHAR{};
        }

        NT_ASSERT(bmRequestType);
        auto &r = urb.UrbControlVendorClassRequest;

        if (!(r.Hdr.Length >= sizeof(r) && r.TransferBufferLength <= MAXUSHORT)) {
                return UCHAR{};
        }

        auto dir_in = IsTransferDirectionIn(r.TransferFlags);
        bmRequestType |= (dir_in ? USB_DIR_IN : USB_DIR_OUT);

        return bmRequestType;
}

union legacy_ctrl_context
{
        void *as_context{};
        struct {
                USHORT function;
                USHORT reserved1;
                UCHAR request_type_reserved_bits;
                bool default_pipe_transfer;
        } s;
};
static_assert(sizeof(legacy_ctrl_context) == sizeof(void*));

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto vendor_class_to_control(_Inout_ URB &urb, _In_ UCHAR bmRequestType)
{
        auto &d = urb.UrbControlTransfer;
        auto &s = urb.UrbControlVendorClassRequest;

        static_assert(sizeof(d) == sizeof(s));

        static_assert(offsetof(_URB_CONTROL_VENDOR_OR_CLASS_REQUEST, TransferFlags) ==
                      offsetof(_URB_CONTROL_TRANSFER, TransferFlags));

        static_assert(offsetof(_URB_CONTROL_VENDOR_OR_CLASS_REQUEST, RequestTypeReservedBits) ==
                      offsetof(_URB_CONTROL_TRANSFER, SetupPacket));

        static_assert(offsetof(_URB_CONTROL_VENDOR_OR_CLASS_REQUEST, Reserved1) ==
                      offsetof(_URB_CONTROL_TRANSFER, SetupPacket) + offsetof(USB_DEFAULT_PIPE_SETUP_PACKET, wLength));

        NT_ASSERT(d.Hdr.Length >= sizeof(d));

        legacy_ctrl_context ctx;
        ctx.s.function = s.Hdr.Function;
        ctx.s.reserved1 = s.Reserved1;
        ctx.s.request_type_reserved_bits = s.RequestTypeReservedBits;
        ctx.s.default_pipe_transfer = d.TransferFlags & USBD_DEFAULT_PIPE_TRANSFER;

        d.Hdr.Function = URB_FUNCTION_CONTROL_TRANSFER;
        // NT_ASSERT(!d.PipeHandle); // s.Reserved, fails for some devices

        d.TransferFlags |= USBD_DEFAULT_PIPE_TRANSFER;

        s.RequestTypeReservedBits = bmRequestType;
        s.Reserved1 = static_cast<USHORT>(s.TransferBufferLength); // get_setup_packet(d).wLength

        NT_ASSERT(ctx.as_context);
        return ctx.as_context;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void control_to_vendor_class(_Inout_ URB &urb, _In_ void *context)
{
        legacy_ctrl_context ctx{ .as_context = context };
        auto &r = urb.UrbControlVendorClassRequest;

        r.Hdr.Function = ctx.s.function;
        if (!ctx.s.default_pipe_transfer) {
                r.TransferFlags &= ~USBD_DEFAULT_PIPE_TRANSFER; // clear flag
        }
        r.RequestTypeReservedBits = ctx.s.request_type_reserved_bits;
        r.Reserved1 = ctx.s.reserved1;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED bool query_config_seq(_In_ filter_ext &fltr, _Out_ UINT64 &seq)
{
        PAGED_CODE();
        seq = 0;

        auto device_id = get_device_id(fltr);
        auto port = get_device_port(fltr);
        auto vhci = get_hub_vhci(*fltr.parent);

        if (!(device_id && port && vhci)) {
                return false;
        }

        sync_irp irp(defer_init);
        auto st = irp.ctor(vhci->StackSize, false);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_WARNING, "dev %04x, sync_irp ctor %!STATUS!", ptr04x(fltr.self), st);
                return false;
        }

        constexpr auto req_sz = static_cast<ULONG>(vhci::ioctl::filter_usb_request_size(0));
        static_assert(req_sz == vhci::ioctl::filter_usb_request::query_config_seq_output_size());

        vhci::ioctl::filter_usb_request req {
                .port = static_cast<int>(port),
                .device_id = device_id,
                .op = vhci::ioctl::filter_usb_op::query_config_seq,
        };
        req.size = req_sz;

        auto next = IoGetNextIrpStackLocation(irp.get());
        next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
        next->Parameters.DeviceIoControl.IoControlCode = vhci::ioctl::INTERNAL_FILTER_USB_REQUEST;
        next->Parameters.DeviceIoControl.InputBufferLength = req_sz;
        next->Parameters.DeviceIoControl.OutputBufferLength = req_sz;

        irp->AssociatedIrp.SystemBuffer = &req;

        st = IoCallDriver(vhci, irp.get());
        st = irp.wait_for_completion(st);

        if (!NT_SUCCESS(st)) {
                if (st == STATUS_DEVICE_NOT_CONNECTED) {
                        TraceDbg("dev %04x, query_config_seq %!STATUS!", ptr04x(fltr.self), st);
                } else {
                        Trace(TRACE_LEVEL_WARNING, "dev %04x, query_config_seq %!STATUS!", ptr04x(fltr.self), st);
                }
                return false;
        }

        if (irp->IoStatus.Information < req_sz || req.size < req_sz || USBD_ERROR(req.usbd_status)) {
                Trace(TRACE_LEVEL_WARNING,
                      "dev %04x, query_config_seq invalid reply (info %Iu, size %lu, USBD_STATUS_%s)",
                      ptr04x(fltr.self), irp->IoStatus.Information, req.size,
                      get_usbd_status(static_cast<USBD_STATUS>(req.usbd_status)));
                return false;
        }

        seq = req.query_config_seq.config_seq;

        TraceDbg("dev %04x, query_config_seq -> %I64u", ptr04x(fltr.self), seq);
        return true;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void* query_select_config_context(_In_ filter_ext &fltr)
{
        if (KeGetCurrentIrql() > APC_LEVEL) {
                Trace(TRACE_LEVEL_WARNING, "dev %04x, SELECT_CONFIGURATION at IRQL %u > APC_LEVEL; skipping seq snapshot",
                      ptr04x(fltr.self), KeGetCurrentIrql());
                return nullptr;
        }

        UINT64 seq{};
        if (!query_config_seq(fltr, seq)) {
                return nullptr;
        }

        select_config_context ctx {
                .s{ .before_seq = seq, .valid = 1 }
        };

        NT_ASSERT(ctx.s.before_seq == seq);
        return ctx.as_context;
}

/*
 * IRP -> usbip2_filter.sys -> ucx01000.sys -> udecx.sys -> usbip2_ude.sys
 * IRP can be completed by ucx01000 or udecx, in such case usbip2_ude will not receive it.
 * To detect such issues, all IRPs are inspected upon completion.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS post_process_irp(
        _In_ filter_ext &fltr, _Inout_ remove_lock_guard &lck, _In_ IRP *irp, _In_ select_config_context sc = {})
{
        auto status = irp->IoStatus.Status;

        if (auto ctl = DeviceIoControlCode(irp); ctl != IOCTL_INTERNAL_USB_SUBMIT_URB) {
                TraceDbg("dev %04x, %s, %!STATUS!", ptr04x(fltr.self), internal_device_control_name(ctl), status);

        } else if (auto urb = urb_from_irp(irp); !urb) {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, submit URB has no URB pointer", ptr04x(fltr.self));

        } else if (!NT_SUCCESS(status) || USBD_ERROR(urb->UrbHeader.Status)) {
                auto &hdr = urb->UrbHeader;
                Trace(TRACE_LEVEL_ERROR, "dev %04x, %s, USBD_STATUS_%s, %!STATUS!", ptr04x(fltr.self),
                        urb_function_str(hdr.Function), get_usbd_status(hdr.Status), status);
        } else {
                return post_process_urb(fltr, lck, *urb, irp, sc);
        }

        return ContinueCompletion;
}

_Function_class_(IO_COMPLETION_ROUTINE)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS select_config_complete(
        _In_ DEVICE_OBJECT *devobj, _In_ IRP *irp, _In_reads_opt_(_Inexpressible_("varies")) void *context)
{
        auto &fltr = *get_filter_ext(devobj);
        remove_lock_guard lck(fltr.remove_lock, adopt_lock, irp);

        if (irp->PendingReturned) {
                IoMarkIrpPending(irp);
        }

        select_config_context sc{ .as_context = context };
        return post_process_irp(fltr, lck, irp, sc);
}

_Function_class_(IO_COMPLETION_ROUTINE)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS irp_complete(
        _In_ DEVICE_OBJECT *devobj, _In_ IRP *irp, _In_reads_opt_(_Inexpressible_("varies")) void *context)
{
        auto &fltr = *get_filter_ext(devobj);
        remove_lock_guard lck(fltr.remove_lock, adopt_lock, irp);

        if (irp->PendingReturned) {
                IoMarkIrpPending(irp);
        }

        if (!fltr.is_device()) {
                NT_ASSERT(!context);
        } else if (context) { // legacy control transfer
                auto urb = urb_from_irp(irp);
                control_to_vendor_class(*urb, context);
                TraceDbg("dev %04x, irp %04x, %!STATUS!, USBD_STATUS_%s", ptr04x(fltr.self),
                          ptr04x(irp), irp->IoStatus.Status, get_usbd_status(urb->UrbHeader.Status));
        } else {
                return post_process_irp(fltr, lck, irp);
        }

        return ContinueCompletion;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void* try_legacy_ctrl(_In_ filter_ext &fltr, _In_ IRP *irp, _Inout_ URB &urb)
{
        auto bmRequestType = get_request_type(urb);
        if (!bmRequestType) {
                return nullptr;
        }

        TraceDbg("dev %04x, irp %04x -> target %04x, %s", ptr04x(fltr.self), ptr04x(irp),
                  ptr04x(fltr.target), urb_function_str(urb.UrbHeader.Function));

        return vendor_class_to_control(urb, bmRequestType);
}

} // namespace


_IRQL_requires_max_(DISPATCH_LEVEL)
_IRQL_requires_same_
_Function_class_(DRIVER_DISPATCH)
_Dispatch_type_(IRP_MJ_INTERNAL_DEVICE_CONTROL)
NTSTATUS usbip::int_dev_ctrl(_In_ DEVICE_OBJECT *devobj, _In_ IRP *irp)
{
        auto &fltr = *get_filter_ext(devobj);

        remove_lock_guard lck(fltr.remove_lock, irp);
        if (!lck) {
                auto st = lck.status();
                Trace(TRACE_LEVEL_ERROR, "Acquire remove lock %!STATUS!", st);
                return CompleteRequest(irp, st);
        }

        void *ctx{};
        auto completion = irp_complete;
        bool mark_pending{};

        if (DeviceIoControlCode(irp) == IOCTL_INTERNAL_USB_SUBMIT_URB) {
                auto urb = urb_from_irp(irp);

                if (!(urb && urb->UrbHeader.Length >= sizeof(urb->UrbHeader))) {
                        Trace(TRACE_LEVEL_ERROR, "dev %04x, invalid URB (%04x, Length %hu)",
                              ptr04x(fltr.self), ptr04x(urb), urb ? urb->UrbHeader.Length : USHORT{});
                        return CompleteRequest(irp, STATUS_INVALID_PARAMETER);
                }

                if (!fltr.is_device()) {
                        //
                } else if (urb->UrbHeader.Function == URB_FUNCTION_SELECT_CONFIGURATION) {
                        mark_pending = true;
                        completion = select_config_complete;
                        ctx = query_select_config_context(fltr);
                } else if (is_post_process_urb(urb->UrbHeader.Function)) {
                        mark_pending = true;
                } else {
                        ctx = try_legacy_ctrl(fltr, irp, *urb);
                }
        }

        IoCopyCurrentIrpStackLocationToNext(irp);
        IoSetCompletionRoutine(irp, completion, ctx, true, true, true);

        if (mark_pending) {
                IoMarkIrpPending(irp);
        }

        lck.clear();
        auto st = IoCallDriver(fltr.target, irp);

        return mark_pending ? STATUS_PENDING : st;
}
