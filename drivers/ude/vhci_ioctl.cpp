/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include <ntifs.h>

#include "vhci_ioctl.h"
#include "trace.h"
#include "vhci_ioctl.tmh"

#include "driver.h"
#include "context.h"
#include "vhci.h"
#include "device.h"
#include "network.h"
#include "ioctl.h"
#include "filter_request.h"
#include "persistent.h"
#include "isolation.h"
#include "volume_isolation.h"
#include "wsk_receive_irp.h"
#include "wsk_receive_events.h"

#include <usbip/proto_op.h>

#include <libdrv/dbgcommon.h>
#include <libdrv/irp.h>
#include <libdrv/strconv.h>
#include <libdrv/security.h>
#include <libdrv/timeout.h>
#include <libdrv/utils.h>

#include <ntstrsafe.h>
#include <usbuser.h>

namespace
{

using namespace wdf;
using namespace usbip;
using namespace libdrv;
using namespace session;

static_assert(sizeof(vhci::imported_device_location::service) == NI_MAXSERV);
static_assert(sizeof(vhci::imported_device_location::host) == NI_MAXHOST);

struct irp_args
{
        const char *function;
        const ADDRINFOEXW *ai;
};

struct workitem_ctx
{
        WDFDEVICE vhci;
        WDFREQUEST request;

        WDFMEMORY ctx_ext;
        auto& ext() const { return get_device_ctx_ext(ctx_ext); }

        ADDRINFOEXW *addrinfo; // list head
        irp_args args;
        bool internal;
        bool connecting_emitted;
        bool request_cancelable;

        workitem_ctx& operator=(const workitem_ctx&) = delete;
        workitem_ctx& operator=(workitem_ctx &&src);

        void take(_Inout_ workitem_ctx &src)
        {
                *this = static_cast<workitem_ctx&&>(src);
        }
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(workitem_ctx, get_workitem_ctx)

workitem_ctx& workitem_ctx::operator=(workitem_ctx &&src)
{
        if (this == &src) {
                return *this;
        }

        vhci = src.vhci;
        args = src.args;
        internal = src.internal;
        connecting_emitted = src.connecting_emitted;
        src.connecting_emitted = false;
        request_cancelable = src.request_cancelable;
        src.request_cancelable = false;

        NT_ASSERT(!request);
        request = src.request;
        src.request = WDF_NO_HANDLE;

        NT_ASSERT(!ctx_ext);
        ctx_ext = src.ctx_ext;
        src.ctx_ext = WDF_NO_HANDLE;

        NT_ASSERT(!addrinfo);
        addrinfo = src.addrinfo;
        src.addrinfo = nullptr;

        return *this;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void set_args(
        _Inout_ irp_args &r, _In_ const char *function, _In_opt_ const ADDRINFOEXW *ai = nullptr)
{
        PAGED_CODE();
        r.function = function;
        r.ai = ai;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void log(_In_ const usbip_usb_device &d)
{
        PAGED_CODE();
        TraceDbg("usbip_usb_device(path '%s', busid %s, busnum %d, devnum %d, %!usb_device_speed!,"
                "vid %#x, pid %#x, rev %#x, class/sub/proto %x/%x/%x, "
                "bConfigurationValue %d, bNumConfigurations %d, bNumInterfaces %d)",
                d.path, d.busid, d.busnum, d.devnum, d.speed,
                d.idVendor, d.idProduct, d.bcdDevice,
                d.bDeviceClass, d.bDeviceSubClass, d.bDeviceProtocol,
                d.bConfigurationValue, d.bNumConfigurations, d.bNumInterfaces);
}

struct plugin_cancel_ctx
{
        WDFDEVICE vhci;
        WDFMEMORY ctx_ext;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(plugin_cancel_ctx, get_plugin_cancel_ctx)

_Function_class_(EVT_WDF_REQUEST_CANCEL)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void cancel_plugin_request(_In_ WDFREQUEST request)
{
        auto &cctx = *get_plugin_cancel_ctx(request);
        auto vhci = cctx.vhci;
        auto mem = cctx.ctx_ext;
        cctx.ctx_ext = WDF_NO_HANDLE; // last touch of request

        auto &ext = get_device_ctx_ext(mem);
        vhci::abort_pending_attach(vhci, ext);
        KeSetEvent(&ext.attach.cancel_done, IO_NO_INCREMENT, false);
        WdfObjectDereference(mem);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS mark_request_cancelable(_In_ WDFREQUEST request, _Inout_ workitem_ctx &ctx)
{
        PAGED_CODE();

        auto cctx = get_plugin_cancel_ctx(request);
        if (!cctx) {
                WDF_OBJECT_ATTRIBUTES attr;
                WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, plugin_cancel_ctx);
                auto st = WdfObjectAllocateContext(request, &attr, reinterpret_cast<PVOID*>(&cctx));
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "WdfObjectAllocateContext(plugin_cancel_ctx) %!STATUS!", st);
                        return st;
                }
        }

        cctx->vhci = ctx.vhci;
        cctx->ctx_ext = ctx.ctx_ext;
        WdfObjectReference(ctx.ctx_ext);

        auto st = WdfRequestMarkCancelableEx(request, cancel_plugin_request);
        if (!NT_SUCCESS(st)) {
                cctx->ctx_ext = WDF_NO_HANDLE;
                WdfObjectDereference(ctx.ctx_ext);
                return st;
        }

        ctx.request_cancelable = true;
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool unmark_request_cancelable(_In_ WDFREQUEST request, _Inout_ workitem_ctx &ctx)
{
        PAGED_CODE();

        if (!ctx.request_cancelable) {
                return false;
        }

        ctx.request_cancelable = false;

        auto st = WdfRequestUnmarkCancelable(request);
        if (st == STATUS_CANCELLED) {
                NT_VERIFY(KeWaitForSingleObject(&ctx.ext().attach.cancel_done, Executive, KernelMode, false, nullptr) == STATUS_SUCCESS);
                return true;
        }

        NT_ASSERT(NT_SUCCESS(st));

        auto cctx = get_plugin_cancel_ctx(request);
        NT_ASSERT(cctx && cctx->ctx_ext == ctx.ctx_ext);
        auto mem = cctx->ctx_ext;
        cctx->ctx_ext = WDF_NO_HANDLE;
        WdfObjectDereference(mem);

        return false;
}

/*
 * @see <linux>/tools/usb/usbip/src/usbipd.c, recv_request_import
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto send_req_import(_In_ device_ctx_ext &ext, _In_ const io_abort &abort)
{
        PAGED_CODE();

        struct {
                op_common hdr{ USBIP_VERSION, OP_REQ_IMPORT, ST_OK };
                op_import_request body{};
        } req;

        static_assert(sizeof(req) == sizeof(req.hdr) + sizeof(req.body)); // packed
        auto &busid = ext.attr.busid;

        auto &dst = req.body.busid;
        auto st = unicode_to_utf8(dst, sizeof(dst), busid);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "unicode_to_utf8('%!USTR!') %!STATUS!", &busid, st);
                return st;
        }

        byteswap(req.hdr);
        byteswap(req.body);

        return send(ext.sock, memory::stack, &req, sizeof(req), abort);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS recv_rep_import(
        _In_ device_ctx_ext &ext, _In_ memory pool, _Out_ op_import_reply &reply, _In_ const io_abort &abort)
{
        PAGED_CODE();
        reply = {};

        auto st = recv_op_common(ext.sock, OP_REP_IMPORT, abort);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        st = recv(ext.sock, pool, &reply, sizeof(reply), abort);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "Receive op_import_reply %!STATUS!", st);
                return st;
        }
        byteswap(reply);

        size_t len;
        if (!NT_SUCCESS(RtlStringCbLengthA(reply.udev.path, sizeof(reply.udev.path), &len)) ||
            !NT_SUCCESS(RtlStringCbLengthA(reply.udev.busid, sizeof(reply.udev.busid), &len))) {
                Trace(TRACE_LEVEL_ERROR, "Unterminated string in op_import_reply");
                return USBIP_ERROR_PROTOCOL;
        }

        char busid[sizeof(reply.udev.busid)];
        st = unicode_to_utf8(busid, sizeof(busid), ext.attr.busid);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "unicode_to_utf8('%!USTR!') %!STATUS!", &ext.attr.busid, st);
                return st;
        } else if (!equal_strings(reply.udev.busid, busid)) {
                Trace(TRACE_LEVEL_ERROR, "Received busid '%s' != '%s'", reply.udev.busid, busid);
                return USBIP_ERROR_PROTOCOL;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto import_remote_device(_Inout_ device_ctx_ext &ext, _In_ const io_abort &abort)
{
        PAGED_CODE();

        auto st = send_req_import(ext, abort);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "Send OP_REQ_IMPORT %!STATUS!", st);
                return st;
        }

        op_import_reply reply;
        st = recv_rep_import(ext, memory::stack, reply, abort);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto &udev = reply.udev;
        log(udev);

        {
                auto &p = ext.attr.hw;

                p.devid = make_devid(static_cast<UINT16>(udev.busnum), static_cast<UINT16>(udev.devnum));
                p.speed = static_cast<usb_device_speed>(udev.speed);
                p.vendor = udev.idVendor;
                p.product = udev.idProduct;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS plugin(_In_ UDECXUSBDEVICE device, _Inout_ int &port)
{
        PAGED_CODE();

        auto st = vhci::claim_roothub_port(device, port);
        if (!NT_SUCCESS(st)) {
                if (st == USBIP_ERROR_PORTFULL) {
                        Trace(TRACE_LEVEL_ERROR, "All roothub ports are occupied");
                } else {
                        Trace(TRACE_LEVEL_WARNING, "claim_roothub_port %!STATUS!", st);
                }
                return st;
        }
        TraceDbg("port %d claimed", port);

        auto &dev = *get_device_ctx(device);
        if (dev.is_isolated() && !is_filter_attached(dev.vhci)) {
                Trace(TRACE_LEVEL_ERROR, "usbip2_filter detached before plug-in");
                return STATUS_DEVICE_NOT_READY;
        }

        auto speed = dev.speed();

        UDECX_USB_DEVICE_PLUG_IN_OPTIONS options;
        UDECX_USB_DEVICE_PLUG_IN_OPTIONS_INIT(&options);

        auto &portnum = speed < USB_SPEED_SUPER ? options.Usb20PortNumber : options.Usb30PortNumber;
        portnum = port;

        waitlock lck(dev.state_lock);

        if (get_flag(dev.unplugged)) {
                TraceDbg("dev %04x, unplugged before plug-in", ptr04x(device));
                return STATUS_CANCELLED;
        }

        st = UdecxUsbDevicePlugIn(device, &options);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "UdecxUsbDevicePlugIn %!STATUS!", st);
                return st;
        }

        dev.plugged = true;

        auto f = dev.wsk_events() ? events::start_receive_data : start_receive_data_irp;
        st = f(device);
        if (NT_SUCCESS(st)) {
                device_state_changed(dev, vhci::state::plugged);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void query_keepalive_parameters(_Inout_ int &idle, _Inout_ int &cnt, _Inout_ int &intvl)
{
        PAGED_CODE();

        registry key;
        auto st = open(key, DriverRegKeyParameters);
        if (!NT_SUCCESS(st)) {
                return;
        }

        struct {
                UNICODE_STRING name;
                int &value;
        } const params[] = {
                { RTL_CONSTANT_STRING(L"TCP_KEEPIDLE"), idle },
                { RTL_CONSTANT_STRING(L"TCP_KEEPCNT"), cnt },
                { RTL_CONSTANT_STRING(L"TCP_KEEPINTVL"), intvl },
        };

        for (auto& [name, value]: params) {
                ULONG val{};
                st = WdfRegistryQueryULong(key.get(), &name, &val);

                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_VERBOSE, "WdfRegistryQueryULong(%!USTR!) %!STATUS!", &name, st);
                } else if (val > MAXINT) {
                        Trace(TRACE_LEVEL_ERROR, "WdfRegistryQueryULong(%!USTR!) value %lu exceeds MAXINT(%d)",
                                                  &name, val, MAXINT);
                } else {
                        value = static_cast<int>(val);
                }
        }
}

/*
 * TCP_NODELAY is not supported, see WSK_FLAG_NODELAY.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto set_options(_In_ wsk::SOCKET *sock)
{
        PAGED_CODE();

        auto keepalive = [] (auto idle, auto cnt, auto intvl) constexpr
        {
                return idle + static_cast<UINT64>(cnt)*intvl;
        };

        int idle{};
        int cnt{};
        int intvl{};

        auto st = get_keepalive_opts(sock, &idle, &cnt, &intvl);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "get_keepalive_opts %!STATUS!", st);
                return st;
        }

        Trace(TRACE_LEVEL_VERBOSE, "get keepalive: idle(%d) + cnt(%d)*intvl(%d) => %I64u sec",
                idle, cnt, intvl, keepalive(idle, cnt, intvl));

        query_keepalive_parameters(idle, cnt, intvl);

        st = set_keepalive(sock, idle, cnt, intvl);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "set_keepalive %!STATUS!", st);
                return st;
        }

        Trace(TRACE_LEVEL_VERBOSE, "set keepalive: idle(%d) + cnt(%d)*intvl(%d) => %I64u sec",
                idle, cnt, intvl, keepalive(idle, cnt, intvl));

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto connected(
        _In_ WDFREQUEST request, _Inout_ workitem_ctx &ctx, _Inout_ device_ctx_ext &ext)
{
        PAGED_CODE();
        Trace(TRACE_LEVEL_INFORMATION, "%!USTR!:%!USTR!", &ext.attr.node_name, &ext.attr.service_name);

        vhci::ioctl::plugin_hardware *out;
        constexpr auto out_sz = out->output_size();

        auto st = retrieve_output_buffer(request, out, out_sz);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "retrieve_output_buffer %!STATUS!", st);
                return st;
        }

        device_state_changed(ctx.vhci, ext.attr, 0, vhci::state::connected);

        auto &vhci = *get_vhci_ctx(ctx.vhci);
        if (get_flag(vhci.removing) || get_flag(ext.attach.aborted)) {
                return STATUS_CANCELLED;
        }

        enum { IMPORT_TIMEOUT_SEC = 20 };
        KEVENT* abort_events[] { &ext.attach.abort_event, &vhci.removing_event };
        const io_abort abort {
                .events = abort_events,
                .events_cnt = ARRAYSIZE(abort_events),
                .deadline = KeQueryUnbiasedInterruptTime() + IMPORT_TIMEOUT_SEC*static_cast<ULONGLONG>(wdm::second),
        };

        st = import_remote_device(ext, abort);

        if (unmark_request_cancelable(request, ctx)) {
                st = STATUS_CANCELLED;
        } else if (NT_SUCCESS(st) && (get_flag(vhci.removing) || get_flag(ext.attach.aborted))) {
                st = STATUS_CANCELLED;
        }

        if (!NT_SUCCESS(st)) {
                return st;
        }

        waitlock ude_lck(vhci.ude_lock);

        if (get_flag(vhci.removing) ||
            WdfRequestIsCanceled(request) ||
            get_flag(ext.attach.aborted)) {
                vhci::unregister_pending_attach(ctx.vhci, ext);
                TraceDbg("req %04x, canceled before device create", ptr04x(request));
                return STATUS_CANCELLED;
        }

        if (ext.attr.params.iso.mode != vhci::isolation::none && !is_filter_attached(ctx.vhci)) {
                vhci::unregister_pending_attach(ctx.vhci, ext);
                Trace(TRACE_LEVEL_ERROR, "usbip2_filter is not attached to root hub; refusing isolated plug-in");
                return STATUS_DEVICE_NOT_READY;
        }

        if (vhci::has_device(ctx.vhci, ext.attr)) {
                vhci::unregister_pending_attach(ctx.vhci, ext);
                return as_ntstatus(USBIP_ERROR_ST_DEV_BUSY);
        }

        UDECXUSBDEVICE dev{};
        st = device::create(dev, ctx.vhci, ctx.ctx_ext);
        if (!NT_SUCCESS(st)) {
                vhci::unregister_pending_attach(ctx.vhci, ext);
                return st;
        }
        ObjectRef dev_ref(dev);
        ctx.ctx_ext = WDF_NO_HANDLE; // now dev owns it

        st = plugin(dev, out->port);
        if (!NT_SUCCESS(st)) {
                vhci::unregister_pending_attach(ctx.vhci, ext);
                auto abortive = get_flag(vhci.removing);
                device::detach(dev, true, false, abortive);
                return st;
        }

        Trace(TRACE_LEVEL_INFORMATION, "dev %04x plugged in, port %d", ptr04x(dev), out->port);

        WdfRequestSetInformation(request, out_sz);
        return STATUS_SUCCESS;
}

/*
 * Uses a self-allocated 1-stack IRP (IoAllocateIrp(1, false)), so CurrentLocation
 * is StackCount + 1 here; do not call IoMarkIrpPending.
 * @see Using IRPs with Winsock Kernel Functions
 */
_Function_class_(IO_COMPLETION_ROUTINE)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS irp_complete(
        _In_ DEVICE_OBJECT*, _In_ IRP*, _In_reads_(_Inexpressible_("varies")) void *context)
{
        WdfWorkItemEnqueue(static_cast<WDFWORKITEM>(context));
        return StopCompletion;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_socket(_Inout_ SOCKET* &sock, _In_ const ADDRINFOEXW &ai, _In_ void *socket_ctx)
{
        PAGED_CODE();
        NT_ASSERT(!sock);

        auto st = socket(sock, static_cast<ADDRESS_FAMILY>(ai.ai_family),
                         static_cast<USHORT>(ai.ai_socktype), ai.ai_protocol,
                         WSK_FLAG_CONNECTION_SOCKET, socket_ctx, events::wsk_dispatch);

        if (!NT_SUCCESS(st)) {
                NT_ASSERT(!sock);
                Trace(TRACE_LEVEL_ERROR, "socket %!STATUS!", st);
                return st;
        }

        st = set_options(sock);

        if (NT_SUCCESS(st)) {
                SOCKADDR_INET any { // see INADDR_ANY, IN6ADDR_ANY_INIT
                        .si_family = static_cast<ADDRESS_FAMILY>(ai.ai_family)
                };

                st = bind(sock, reinterpret_cast<SOCKADDR*>(&any));
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "bind %!STATUS!", st);
                }
        }

        if (!NT_SUCCESS(st)) {
                NT_VERIFY(NT_SUCCESS(close(sock)));
                free(sock);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS create_workitem(_Out_ WDFWORKITEM &wi, _In_ WDFOBJECT parent);

/*
 * WSK can complete before this callback returns. A fresh work item
 * keeps the callbacks' worker-thread state separate during deletion.
 *
 * If a single WDFWORKITEM (wi) is reused across multiple asynchronous operations:
 *  - First for wsk::getaddrinfo
 *  - Then re-enqueued for wsk::connect (and potential retries)
 *
 * When WSK completed a connection attempt very quickly (e.g. on loopback or local LAN),
 * the completion routine enqueued the wi while its previous callback was still returning
 * on another worker thread.
 *
 * In WDF’s internal FxWorkItem::WorkItemThunk:
 * - Thread B entered the new invocation and set m_WorkItemThread = Thread B.
 * - Thread A finished its invocation and cleared m_WorkItemThread = NULL.
 * - Thread B finished and called WdfObjectDelete(wi).
 * - FxWorkItem::FlushAndRundown checked m_WorkItemThread == KeGetCurrentThread().
 *   Because Thread A had cleared the field to NULL, WDF believed another thread was executing
 *   the callback and entered WaitForSignal, deadlocking the worker on itself and blocking
 *   subsequent driver unloads/restarts.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto connect(
        _Inout_ workitem_ctx &ctx,
        _Inout_ device_ctx_ext &ext, _In_ const ADDRINFOEXW &ai)
{
        PAGED_CODE();

        if (!ai.ai_addr) {
                Trace(TRACE_LEVEL_ERROR, "ai_addr is NULL");
                return STATUS_INVALID_PARAMETER;
        }

        if (ai.ai_family == AF_INET && ai.ai_addrlen >= sizeof(SOCKADDR_IN)) {
                auto &v4 = reinterpret_cast<const SOCKADDR_IN&>(*ai.ai_addr);
                TraceDbg("%!IPADDR!", v4.sin_addr.s_addr);
        } else if (ai.ai_family == AF_INET6 && ai.ai_addrlen >= sizeof(SOCKADDR_IN6)) {
                auto &v6 = reinterpret_cast<const SOCKADDR_IN6&>(*ai.ai_addr);
                TraceDbg("%!BIN!", WppBinary(&v6.sin6_addr, sizeof(v6.sin6_addr)));
        } else {
                Trace(TRACE_LEVEL_ERROR, "Unsupported ai_family %d, ai_addrlen %Iu", ai.ai_family, ai.ai_addrlen);
                return STATUS_NOT_SUPPORTED;
        }

        irp_ptr irp(1, false);
        if (!irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        auto st = create_socket(ext.sock, ai, &ext);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        WDFWORKITEM wi{};
        st = create_workitem(wi, ctx.vhci); // see comments
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfWorkItemCreate %!STATUS!", st);
                NT_VERIFY(NT_SUCCESS(close(ext.sock)));
                free(ext.sock);
                return st;
        }
        object_delete wi_del(wi);

        auto raw_irp = irp.get();
        IoSetCompletionRoutine(raw_irp, irp_complete, wi, true, true, true);

        st = vhci::arm_wsk_irp(ctx.vhci, ext, irp);
        if (!NT_SUCCESS(st)) {
                NT_VERIFY(NT_SUCCESS(close(ext.sock)));
                free(ext.sock);
                return st;
        }

        auto &next = *get_workitem_ctx(wi);
        next.take(ctx);

        set_args(next.args, __func__, &ai);

        bool submitted{};
        st = connect(ext.sock, ai.ai_addr, raw_irp, &submitted);
        TraceDbg("%!STATUS!", st);

        if (!submitted) {
                vhci::consume_wsk_irp(next.vhci, ext);
                ctx.take(next);
                NT_VERIFY(NT_SUCCESS(close(ext.sock)));
                free(ext.sock);
                return st;
        }

        wi_del.release();
        return STATUS_PENDING;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto on_connect(
        _In_ WDFREQUEST request,
        _Inout_ workitem_ctx &ctx,
        _Inout_ device_ctx_ext &ext,
        _In_ const ADDRINFOEXW &ai,
        _In_ NTSTATUS st)
{
        PAGED_CODE();

        if (NT_SUCCESS(st)) {
                st = connected(request, ctx, ext);
                NT_ASSERT(st != STATUS_PENDING);
        } else {
                NT_VERIFY(NT_SUCCESS(close(ext.sock)));
                free(ext.sock);

                if (st != STATUS_CANCELLED && !get_flag(ext.attach.aborted) && ai.ai_next) {
                        st = connect(ctx, ext, *ai.ai_next);
                }
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void update_attach_attempts(
        _In_ WDFDEVICE vhci_dev, _Inout_ vhci_ctx &vhci,
        _In_ const device_attributes &attr, _In_ NTSTATUS st)
{
        PAGED_CODE();

        auto hash = attr.location_hash;
        bool reattach = !NT_SUCCESS(st);

        if (reattach && !(attr.params.reconnect && can_reattach(vhci_dev, hash, st))) {
                return;
        }

        auto filter = attr.params.iso;

        if (filter.mode == vhci::isolation::session && libdrv::is_valid(attr.caller.user_sid)) {
                filter.owner.sid = attr.caller.user_sid; // scope session-isolated cancellation to the attaching user
        }

        stop_attach_attempts(vhci, { .location_hash = hash, .scope = cancel_scope::exact_mode, .iso = &filter });

        if (reattach) {
                start_attach_attempts(vhci_dev, vhci, attr, true);
        }
}

_Function_class_(EVT_WDF_WORKITEM)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void NTAPI complete(_In_ WDFWORKITEM wi)
{
        PAGED_CODE();
        object_delete del(wi);

        auto &ctx = *get_workitem_ctx(wi);
        auto &vhci = *get_vhci_ctx(ctx.vhci);

        auto &ext = get_device_ctx_ext(ctx.ctx_ext);
        ObjectRef ext_ref(ctx.ctx_ext); // on_connect/connected can WdfObjectDelete it

        auto request = ctx.request;
        auto st = vhci::consume_wsk_irp(ctx.vhci, ext);
        TraceDbg("%s %!STATUS!", ctx.args.function, st);

        if (get_flag(vhci.removing) || get_flag(ext.attach.aborted)) {
                st = STATUS_CANCELLED;
                TraceDbg("req %04x, set %!STATUS!, attach aborted", ptr04x(request), st);
        } else if (auto ai = ctx.args.ai) {
                st = on_connect(request, ctx, ext, *ai, st);
        } else if (NT_SUCCESS(st)) { // on_addrinfo
                if (!ctx.addrinfo) {
                        Trace(TRACE_LEVEL_ERROR, "addrinfo is NULL");
                        st = STATUS_UNSUCCESSFUL;
                } else {
                        st = connect(ctx, ext, *ctx.addrinfo);
                }
        }

        if (st == STATUS_PENDING) {
                return; // the successor owns the request and allocation cleanup
        }

        if (!NT_SUCCESS(st)) {
                WdfRequestSetInformation(request, 0);
        }

        auto vhci_dev = ctx.vhci;
        auto internal = ctx.internal;
        auto canceled = unmark_request_cancelable(request, ctx);

        vhci::unregister_pending_attach(vhci_dev, ext);
        del.reset(); // run workitem_cleanup (close_socket, free addrinfo) before retry or completion

        if (!NT_SUCCESS(st) && (canceled || WdfRequestIsCanceled(request) || get_flag(ext.attach.aborted))) {
                st = STATUS_CANCELLED;
        }

        if (!internal) {
                update_attach_attempts(vhci_dev, vhci, ext.attr, st);
        }

        TraceDbg("req %04x, %!STATUS!", ptr04x(request), st);
        WdfRequestComplete(request, st);
}

/*
 * ctx.request could be already completed.
 */
_Function_class_(EVT_WDF_OBJECT_CONTEXT_CLEANUP)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void workitem_cleanup(_In_ WDFOBJECT object)
{
        PAGED_CODE();

        auto wi = static_cast<WDFWORKITEM>(object); // WdfWorkItemGetParentObject(wi) returns NULL
        auto &ctx = *get_workitem_ctx(wi);

        TraceDbg("req %04x, addrinfo %04x, device_ctx_ext %04x",
                  ptr04x(ctx.request), ptr04x(ctx.addrinfo), ptr04x(ctx.ctx_ext));

        wsk::free(ctx.addrinfo);
        ctx.addrinfo = nullptr;

        if (auto &mem = ctx.ctx_ext) {
                auto &ext = get_device_ctx_ext(mem); // or ctx.ext()
                auto abortive = get_flag(get_vhci_ctx(ctx.vhci)->removing);

                vhci::unregister_pending_attach(ctx.vhci, ext);
                close_socket(ext.sock, abortive);
                if (ctx.connecting_emitted) {
                        device_state_changed(ctx.vhci, ext.attr, 0, vhci::state::disconnected);
                }

                WdfObjectDelete(mem);
                mem = WDF_NO_HANDLE;
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS create_workitem(_Out_ WDFWORKITEM &wi, _In_ WDFOBJECT parent)
{
        PAGED_CODE();

        WDF_WORKITEM_CONFIG cfg;
        WDF_WORKITEM_CONFIG_INIT(&cfg, complete);
        cfg.AutomaticSerialization = false;

        WDF_OBJECT_ATTRIBUTES attr; // WdfSynchronizationScopeNone is inherited from the driver object
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, workitem_ctx);

        attr.EvtCleanupCallback = workitem_cleanup;
        attr.ParentObject = parent;

        return WdfWorkItemCreate(&cfg, &attr, &wi);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto getaddrinfo(
        _In_ WDFWORKITEM wi, _Inout_ workitem_ctx &ctx, _Inout_ device_ctx_ext &ext)
{
        PAGED_CODE();

        ADDRINFOEXW hints {
                .ai_flags = AI_NUMERICSERV,
                .ai_family = AF_UNSPEC,
                .ai_socktype = SOCK_STREAM,
                .ai_protocol = IPPROTO_TCP
        };

        irp_ptr irp(1, false);
        if (!irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        auto raw_irp = irp.get();
        IoSetCompletionRoutine(raw_irp, irp_complete, wi, true, true, true);

        auto st = vhci::arm_wsk_irp(ctx.vhci, ext, irp);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        set_args(ctx.args, __func__);

        bool submitted{};
        NT_ASSERT(!ctx.addrinfo);

        st = wsk::getaddrinfo(ctx.addrinfo, &ext.attr.node_name, &ext.attr.service_name, &hints, raw_irp, &submitted);
        TraceDbg("%!STATUS!", st);

        if (!submitted) {
                vhci::consume_wsk_irp(ctx.vhci, ext);
                NT_ASSERT(st != STATUS_PENDING);
                return st;
        }

        return STATUS_PENDING;
}

/*
 * Unprivileged callers can specify arbitrary host/service targets (World RW in vhci.cpp),
 * initiating outbound TCP connections in SYSTEM context. Non-admin callers are bounded by
 * per-user port/pending-attach quotas (vhci::register_pending_attach) and device/volume isolation.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto plugin_hardware(
        _In_ WDFREQUEST request, _In_ const vhci::ioctl::plugin_hardware &r,
        _In_ bool is_ex, _In_ bool internal)
{
        PAGED_CODE();

        auto &p = r.config.params;
        NT_ASSERT(is_valid(p.iso.mode));

        auto vhci = get_vhci(request);
        if (get_flag(get_vhci_ctx(vhci)->removing)) {
                return STATUS_CANCELLED;
        }

        WDFWORKITEM wi{};
        auto st = create_workitem(wi, vhci);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfWorkItemCreate %!STATUS!", st);
                return st;
        }
        wdf::object_delete wi_ptr(wi);

        auto &ctx = *get_workitem_ctx(wi);
        ctx.vhci = vhci;
        ctx.request = request;
        ctx.internal = internal;

        st = create_device_ctx_ext(ctx.ctx_ext, vhci, r);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        auto &ext = ctx.ext();

        Trace(TRACE_LEVEL_INFORMATION, "%!USTR!:%!USTR!/%!USTR!, serial '%s', internal %d, reconnect %d, wsk events %d, %!vhci_isolation!",
                                        &ext.attr.node_name, &ext.attr.service_name, &ext.attr.busid,
                                        ext.attr.params.serial, internal, p.reconnect,
                                        p.wsk_events, int(p.iso.mode));

        if (is_ex) {
                auto &ex = static_cast<const vhci::ioctl::plugin_hardware_ex&>(r);
                ext.attr.caller = ex.caller;
        } else {
                ext.attr.caller.is_admin = is_admin_request(request);
        }

        st = init_requestor_isolation(request, ext.attr);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        if (ext.attr.params.iso.mode != vhci::isolation::none && !is_filter_attached(vhci)) {
                Trace(TRACE_LEVEL_ERROR, "usbip2_filter is not attached to root hub; refusing isolated attach");
                return STATUS_DEVICE_NOT_READY;
        }

        if (vhci::has_device(vhci, ext.attr)) {
                return as_ntstatus(USBIP_ERROR_ST_DEV_BUSY);
        }

        st = vhci::register_pending_attach(vhci, ext);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        st = mark_request_cancelable(request, ctx);
        if (!NT_SUCCESS(st)) {
                vhci::unregister_pending_attach(vhci, ext);
                return st;
        }

        ctx.connecting_emitted = true;
        device_state_changed(vhci, ext.attr, 0, vhci::state::connecting);

        st = getaddrinfo(wi, ctx, ext); // completion handler will be called if STATUS_PENDING
        if (st == STATUS_PENDING) {
                wi_ptr.release();
        } else if (unmark_request_cancelable(request, ctx)) {
                st = STATUS_CANCELLED;
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS plugin_hardware(_In_ WDFREQUEST request, _In_ bool internal)
{
        PAGED_CODE();
        WdfRequestSetInformation(request, 0);

        if (internal && WdfRequestGetRequestorMode(request) != KernelMode) {
                return STATUS_ACCESS_DENIED;
        }

        size_t in_sz;
        const vhci::ioctl::plugin_hardware *in;

        auto st = retrieve_input_buffer(request, in, &in_sz);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        bool is_ex = WdfRequestGetRequestorMode(request) == KernelMode &&
                     in_sz == sizeof(vhci::ioctl::plugin_hardware_ex);

        if (!(in_sz == sizeof(*in) || is_ex)) {
                return STATUS_INVALID_BUFFER_SIZE;
        } else if (in->size != in_sz) {
                Trace(TRACE_LEVEL_ERROR, "struct.size %lu != sizeof(struct) %Iu", in->size, in_sz);
                return USBIP_ERROR_ABI;
        }

        st = validate_serial_number(in->config.params.serial);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "validate_serial_number %!STATUS!", st);
                return st;
        }

        if (!is_valid(in->config.params.iso.mode)) {
                Trace(TRACE_LEVEL_ERROR, "invalid isolation mode %d", int(in->config.params.iso.mode));
                return STATUS_INVALID_PARAMETER;
        }

        {
                vhci::ioctl::plugin_hardware *out;

                st = retrieve_output_buffer(request, out, out->output_size());
                if (!NT_SUCCESS(st)) {
                        return st;
                }

                out->size = sizeof(*out);
                out->port = 0;
        }

        return plugin_hardware(request, *in, is_ex, internal);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_location_hash(_In_ const vhci::imported_device_location &loc, _Out_ ULONG &hash)
{
        PAGED_CODE();
        hash = 0;

        if (!(*loc.host || *loc.service || *loc.busid)) { // empty strings
                return STATUS_SUCCESS;
        }

        device_attributes attr;
        auto st = init_device_attributes(attr, loc);

        if (NT_SUCCESS(st)) {
                TraceDbg("host '%!USTR!', service '%!USTR!', busid '%!USTR!'",
                          &attr.node_name, &attr.service_name, &attr.busid);

                hash = attr.location_hash;
                NT_ASSERT(hash);

                free(attr);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS stop_attach_attempts(_In_ WDFREQUEST request)
{
        PAGED_CODE();

        size_t in_sz;
        const vhci::ioctl::stop_attach_attempts *in;

        auto st = retrieve_input_buffer(request, in, &in_sz);

        if (!NT_SUCCESS(st)) {
                return st;
        } else if (in_sz != sizeof(*in)) {
                return STATUS_INVALID_BUFFER_SIZE;
        } else if (in->size != sizeof(*in)) {
                Trace(TRACE_LEVEL_ERROR, "stop_attach_attempts.size %lu != sizeof(stop_attach_attempts) %Iu",
                        in->size, sizeof(*in));

                return USBIP_ERROR_ABI;
        }

        vhci::ioctl::stop_attach_attempts *out;
        constexpr auto out_sz = out->output_size();

        st = retrieve_output_buffer(request, out, out_sz);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        ULONG location_hash;
        st = get_location_hash(in->location, location_hash);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        bool is_admin;
        vhci::device_owner owner;
        st = get_caller_owner(request, is_admin, owner);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto vhci = get_vhci(request);
        auto ctx = get_vhci_ctx(vhci);

        stop_attach_options opt{ .location_hash = location_hash };
        if (!is_admin) {
                opt.scope = cancel_scope::user_access;
                opt.owner = &owner;
        }

        out->size = sizeof(*out);
        out->count = stop_attach_attempts(*ctx, opt);

        WdfRequestSetInformation(request, out_sz);
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto detach_all(_In_ WDFDEVICE vhci, _In_ const detach_all_options &opt)
{
        PAGED_CODE();

        if (opt.owner && opt.session_logoff) {
                auto ctx = get_vhci_ctx(vhci);
                stop_attach_attempts(*ctx, { .scope = cancel_scope::session_logoff, .owner = opt.owner });
        }

        vhci::detach_all_devices(vhci, opt);
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto detach_device(
        _In_ WDFDEVICE vhci, _In_ int port, _In_ ULONG source_id,
        _In_ bool is_admin, _In_ const vhci::device_owner &owner, _In_ bool reattach)
{
        PAGED_CODE();

        wdf::ObjectRef device;
        auto st = vhci::get_device(vhci, port, device);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        auto &dev = *get_device_ctx(device.get());

        if (auto id = dev.attributes().source_id; source_id && id != source_id) {
                TraceDbg("port %d, stale source_id %lx != %lx", port, source_id, id);
                return STATUS_DEVICE_NOT_CONNECTED;
        }

        if (!is_admin && is_access_denied(dev, owner)) {
                return STATUS_ACCESS_DENIED;
        }

        device::detach_and_delete(device.get<UDECXUSBDEVICE>(), reattach);
        return STATUS_SUCCESS;
}

template<typename T>
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS retrieve_plugout_input(_In_ WDFREQUEST request, _Out_ const T* &r)
{
        PAGED_CODE();

        size_t r_sz;
        auto st = retrieve_input_buffer(request, r, &r_sz);

        if (!NT_SUCCESS(st)) {
                return st;
        } else if (r_sz != sizeof(*r)) {
                return STATUS_INVALID_BUFFER_SIZE;
        } else if (r->size != r_sz) {
                Trace(TRACE_LEVEL_ERROR, "struct.size %lu != sizeof(struct) %Iu", r->size, r_sz);
                return USBIP_ERROR_ABI;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS get_plugout_args(_In_ WDFREQUEST request, _Out_ vhci::ioctl::plugout_hardware_ex &args)
{
        PAGED_CODE();
        args = {};

        if (WdfRequestGetRequestorMode(request) == KernelMode) {
                const vhci::ioctl::plugout_hardware_ex *r;
                auto st = retrieve_plugout_input(request, r);
                if (NT_SUCCESS(st)) {
                        args = *r;
                }
                return st;
        }

        const vhci::ioctl::plugout_hardware *r;
        auto st = retrieve_plugout_input(request, r);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        args.port = r->port;

        bool is_admin;
        st = get_caller_owner(request, is_admin, args.owner);
        if (NT_SUCCESS(st)) {
                args.has_owner = !is_admin;
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS plugout_hardware(_In_ WDFREQUEST request, _In_ bool reattach)
{
        PAGED_CODE();

        if (reattach && WdfRequestGetRequestorMode(request) != KernelMode) {
                return STATUS_ACCESS_DENIED;
        }

        vhci::ioctl::plugout_hardware_ex args;
        auto st = get_plugout_args(request, args);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto port = args.port;
        auto is_admin = !args.has_owner;

        if (!(port > 0 || port == vhci::ioctl::PORT_ALL)) {
                return STATUS_INVALID_PARAMETER;
        }

        TraceDbg("port %d, source_id %lx, reattach %!bool!, session %lu, admin %!bool!",
                  port, args.source_id, reattach, args.owner.session_id, is_admin);

        auto vhci = get_vhci(request);
        waitlock ude_lck(get_vhci_ctx(vhci)->ude_lock);

        if (port > 0) {
                return detach_device(vhci, port, args.source_id, is_admin, args.owner, reattach);
        }

        detach_all_options opt {
                .owner = is_admin ? nullptr : &args.owner,
                .session_logoff = args.session_logoff,
                .isolated_only = args.isolated_only
        };

        return detach_all(vhci, opt);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS get_imported_devices(_In_ WDFREQUEST request)
{
        PAGED_CODE();
        WdfRequestSetInformation(request, 0);

        const vhci::ioctl::get_imported_devices *in;
        auto st = retrieve_input_buffer(request, in, sizeof(in->size));

        if (!NT_SUCCESS(st)) {
                return st;
        } else if (in->size != sizeof(*in)) {
                Trace(TRACE_LEVEL_ERROR, "get_imported_devices.size %lu != sizeof(get_imported_devices) %Iu", in->size, sizeof(*in));
                return USBIP_ERROR_ABI;
        }

        size_t out_sz;
        vhci::ioctl::get_imported_devices *out;

        st = retrieve_output_buffer(request, out, &out_sz);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        out->size = sizeof(*out);
        auto devices_size = out_sz - offsetof(vhci::ioctl::get_imported_devices, devices); // size of array

        auto max_cnt = devices_size/sizeof(*out->devices);
        NT_ASSERT(max_cnt);

        bool is_admin;
        vhci::device_owner owner;
        st = get_caller_owner(request, is_admin, owner);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto vhci = get_vhci(request);
        auto &ctx = *get_vhci_ctx(vhci);
        ULONG cnt = 0;

        for (int port = 1; port <= ctx.ports.total; ++port) {

                auto device = vhci::get_device(vhci, port);
                if (!device) {
                        continue;
                }
                auto &dev = *get_device_ctx(device.get());

                auto denied = is_access_denied(dev, owner);
                if (!is_admin && denied) {
                        continue; // owned by another session or user with isolation enabled, hide it from this non-admin caller
                }

                if (cnt == max_cnt) {
                        return STATUS_BUFFER_TOO_SMALL;
                }

                auto &out_dev = out->devices[cnt++];

                auto res = fill(out_dev, dev);
                if (!NT_SUCCESS(res)) {
                        return res;
                }

                out_dev.caller_owned = dev.is_isolated() && !denied;
        }

        TraceDbg("%lu device(s) reported", cnt);

        auto written = vhci::ioctl::get_imported_devices_size(cnt);
        NT_ASSERT(written <= out_sz);
        WdfRequestSetInformation(request, written);

        return STATUS_SUCCESS;
}

/*
 * Because the VHCI device object grants World (Everyone) Read/Write access (see initialize() in vhci.cpp),
 * set_persistent() explicitly enforces is_admin_request() and returns STATUS_ACCESS_DENIED for
 * non-administrative callers before modifying the persistent device list in HKLM
 * (DriverRegKeyPersistentState), which is parsed and connected by plugin_persistent_devices()
 * on driver initialization.
 * @see get_persistent_devices
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto set_persistent(_In_ WDFREQUEST request)
{
        PAGED_CODE();

        if (!is_admin_request(request)) {
                return STATUS_ACCESS_DENIED;
        }

        const wchar_t *buf;
        size_t bytes;
        auto st = retrieve_input_buffer(request, buf, 0, &bytes);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto vhci = get_vhci(request);
        auto &ctx = *get_vhci_ctx(vhci);

        st = validate_persistent_devices(buf, bytes, ctx.ports.total);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "validate_persistent_devices %!STATUS!, bytes %Iu", st, bytes);
                return st;
        }

        registry key;
        st = open(key, DriverRegKeyPersistentState, KEY_SET_VALUE);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        UNICODE_STRING val_name;
        RtlUnicodeStringInit(&val_name, persistent_devices_value_name);

        st = WdfRegistryAssignValue(key.get(), &val_name, REG_MULTI_SZ,
                                    static_cast<ULONG>(bytes), const_cast<wchar_t*>(buf));

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfRegistryAssignValue(%!USTR!) %!STATUS!, bytes %Iu",
                                          &val_name, st, bytes);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS query_persistent_value(
        _In_ WDFKEY key, _In_ const UNICODE_STRING &val_name,
        _Out_writes_bytes_opt_(length) void *buf, _In_ ULONG length, _Out_ ULONG &actual)
{
        PAGED_CODE();
        NT_ASSERT(buf || !length);
        actual = 0;

        auto type = REG_NONE;
        auto st = WdfRegistryQueryValue(key, &val_name, length, buf, &actual, &type);

        if (!(st == STATUS_SUCCESS || st == STATUS_BUFFER_OVERFLOW)) {
                static_assert(!NT_SUCCESS(STATUS_BUFFER_OVERFLOW));
                Trace(TRACE_LEVEL_ERROR, "WdfRegistryQueryValue(%!USTR!) %!STATUS!, length %lu",
                                          &val_name, st, length);
                return st;
        } else if (type != REG_MULTI_SZ) {
                Trace(TRACE_LEVEL_ERROR, "WdfRegistryQueryValue(%!USTR!): type(%lu) != REG_MULTI_SZ(%lu)",
                                          &val_name, type, REG_MULTI_SZ);

                return STATUS_INVALID_CONFIG_VALUE;
        }

        return buf ? st : STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS get_persistent_filtered(
        _In_ WDFREQUEST request, _In_ WDFKEY key, _In_ const UNICODE_STRING &val_name,
        _Out_writes_bytes_(length) void *buf, _In_ size_t length, _Out_ size_t &written)
{
        PAGED_CODE();

        written = 0;
        auto irp = WdfRequestWdmGetIrp(request);

        sid_blob caller_sid;
        auto st = get_requestor_sid(irp, caller_sid);
        if (!NT_SUCCESS(st)) {
                return STATUS_ACCESS_DENIED;
        }

        ULONG size;
        st = query_persistent_value(key, val_name, nullptr, 0, size);
        if (!NT_SUCCESS(st)) {
                return st;
        } else if (!size) {
                return STATUS_SUCCESS;
        }

        unique_ptr tmp(uninitialized, PagedPool, size);
        if (!tmp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        ULONG actual;
        st = query_persistent_value(key, val_name, tmp.get(), size, actual);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        NT_ASSERT(actual <= size);

        return filter_persistent_devices(tmp.get<wchar_t>(), actual, caller_sid,
                                         static_cast<wchar_t*>(buf), length, &written);
}

/*
 * @see get_persistent_devices
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_persistent(_In_ WDFREQUEST request)
{
        PAGED_CODE();
        WdfRequestSetInformation(request, 0);

        void *buf;
        size_t length;
        auto st = retrieve_output_buffer(request, buf, &length);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        registry key;
        st = open(key, DriverRegKeyPersistentState);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        UNICODE_STRING val_name;
        RtlUnicodeStringInit(&val_name, persistent_devices_value_name);

        size_t written{};

        if (is_admin_request(request)) {
                ULONG actual;
                auto len = static_cast<ULONG>(min(length, MAXULONG));
                st = query_persistent_value(key.get(), val_name, buf, len, actual);
                if (NT_SUCCESS(st)) {
                        NT_ASSERT(actual <= len);
                        written = actual;
                }
        } else {
                st = get_persistent_filtered(request, key.get(), val_name, buf, length, written);
        }

        if (NT_SUCCESS(st)) {
                WdfRequestSetInformation(request, written);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS check_isolate_port_volume(
        _In_ WDFREQUEST request,
        _Out_ const vhci::ioctl::isolate_port_volume* &in,
        _Out_ UNICODE_STRING &nt_device)
{
        PAGED_CODE();

        size_t in_sz;
        auto st = retrieve_input_buffer(request, in, &in_sz);

        if (!NT_SUCCESS(st)) {
                return st;
        } else if (in_sz != sizeof(*in)) {
                return STATUS_INVALID_BUFFER_SIZE;
        } else if (in->size != in_sz) {
                Trace(TRACE_LEVEL_ERROR, "isolate_port_volume.size %lu != sizeof %Iu", in->size, in_sz);
                return USBIP_ERROR_ABI;
        } else if (in->port <= 0 || (in->drive_letter && !is_drive_letter(in->drive_letter))) {
                return STATUS_INVALID_PARAMETER;
        }

        size_t cb;
        st = RtlStringCbLengthW(in->nt_device, sizeof(in->nt_device), &cb);
        if (!(NT_SUCCESS(st) && cb)) {
                return STATUS_INVALID_PARAMETER;
        }

        nt_device = {
                .Length = static_cast<USHORT>(cb),
                .MaximumLength = static_cast<USHORT>(cb + sizeof(*nt_device.Buffer)),
                .Buffer = const_cast<wchar_t*>(in->nt_device)
        };

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS isolate_port_volume(_In_ WDFREQUEST request)
{
        PAGED_CODE();
        WdfRequestSetInformation(request, 0);

        const vhci::ioctl::isolate_port_volume *in;
        UNICODE_STRING nt_device;
        auto st = check_isolate_port_volume(request, in, nt_device);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        vhci::ioctl::isolate_port_volume *out;
        constexpr auto out_sz = out->output_size();
        st = retrieve_output_buffer(request, out, out_sz);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        bool is_admin;
        vhci::device_owner owner;
        st = get_caller_owner(request, is_admin, owner);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto vhci = get_vhci(request);

        wdf::ObjectRef device;
        st = vhci::get_device(vhci, in->port, device);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        auto &dev = *get_device_ctx(device.get());

        if (!dev.is_isolated()) {
                return STATUS_INVALID_DEVICE_REQUEST;
        }

        if (is_access_denied(dev, owner)) {
                return STATUS_ACCESS_DENIED;
        }

        auto letter = in->drive_letter;
        st = session::isolate_device_volume(request, dev, nt_device, letter);
        if (NT_SUCCESS(st)) {
                out->size = sizeof(*out);
                out->drive_letter = letter;
                WdfRequestSetInformation(request, out_sz);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_port_isolation(_In_ WDFQUEUE queue, _In_ WDFREQUEST request)
{
        PAGED_CODE();

        const vhci::ioctl::get_port_isolation *in;
        auto st = retrieve_input_buffer(request, in);

        if (!NT_SUCCESS(st)) {
                return st;
        } else if (in->size != sizeof(*in)) {
                Trace(TRACE_LEVEL_ERROR, "iso.size %lu != sizeof(iso) %Iu", in->size, sizeof(*in));
                return as_ntstatus(USBIP_ERROR_ABI);
        }

        auto pdo = static_cast<DEVICE_OBJECT*>(in->pdo);

        vhci::ioctl::get_port_isolation *out;
        st = retrieve_output_buffer(request, out);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto vhci = WdfIoQueueGetDevice(queue);

        if (!in->port) {
                *out = {};
                out->size = sizeof(*out);
                WdfRequestSetInformation(request, sizeof(*out));

                bool attached = pdo;
                on_filter_state_changed(vhci, attached);
                return STATUS_SUCCESS;
        }

        wdf::ObjectRef device;
        st = vhci::get_device(vhci, in->port, device);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        auto &dev = *get_device_ctx(device.get());
        auto &attr = dev.attributes();

        if (pdo && dev.is_isolated()) {
                if (save_pdo_properties(dev, pdo)) {
                        set_filter_verified(dev);
                }
        }

        out->size = sizeof(*out);
        out->port = in->port;
        out->pdo = nullptr;
        out->device_id = dev.id;
        out->data = attr.params.iso;

        if (out->data.mode == vhci::isolation::session) {
                out->data.owner.sid = attr.caller.user_sid;
        }

        TraceDbg("dev %04x, port %d, session %lu, %!vhci_isolation!",
                ptr04x(device.get()), in->port, dev.owner().session_id, int(out->data.mode));

        WdfRequestSetInformation(request, sizeof(*out));
        return STATUS_SUCCESS;
}

/*
 * Allowlist of read-only host-controller metadata IOCTLs safe for non-admin
 * callers while isolated devices are attached. Other controller/USBUSER IOCTLs
 * forwarded to udecx.sys can reset ports or expose cross-session bus state.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_safe_controller_ioctl(_In_ ULONG ioctl, _In_ WDFREQUEST request)
{
        PAGED_CODE();

        switch (ioctl) {
        case IOCTL_USB_GET_ROOT_HUB_NAME:
        case IOCTL_GET_HCD_DRIVERKEY_NAME:
                return true;
        case IOCTL_USB_USER_REQUEST: {
                const USBUSER_REQUEST_HEADER *hdr{};
                auto st = retrieve_input_buffer(request, hdr);
                if (!NT_SUCCESS(st)) {
                        return false;
                }
                switch (hdr->UsbUserRequest) {
                case USBUSER_GET_CONTROLLER_INFO_0:
                case USBUSER_GET_CONTROLLER_DRIVER_KEY:
                case USBUSER_GET_ROOTHUB_SYMBOLIC_NAME:
                case USBUSER_GET_USB_DRIVER_VERSION:
                case USBUSER_GET_USB2_HW_VERSION:
                        return true;
                }
                return false;
        }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS handle_controller_ioctl(_In_ WDFDEVICE vhci, _In_ WDFREQUEST request, _In_ ULONG ioctl)
{
        PAGED_CODE();

        if (ioctl == IOCTL_USB_USER_REQUEST) {
                NT_ASSERT(!has_urb(request));
                const USBUSER_REQUEST_HEADER *hdr;
                auto st = retrieve_input_buffer(request, hdr);
                if (NT_SUCCESS(st)) {
                        TraceDbg("USB_USER_REQUEST -> %s(%#08lX)",
                                  usbuser_request_name(hdr->UsbUserRequest), hdr->UsbUserRequest);
                }
        }

        if (WdfRequestGetRequestorMode(request) != KernelMode &&
            !is_admin_request(request) &&
            vhci::has_isolated_device(vhci) &&
            !is_safe_controller_ioctl(ioctl, request)) {
                return STATUS_ACCESS_DENIED;
        }

        return UdecxWdfDeviceTryHandleUserIoctl(vhci, request) ? // PASSIVE_LEVEL
                STATUS_PENDING : STATUS_INVALID_DEVICE_REQUEST;
}

/*
 * IRP_MJ_DEVICE_CONTROL
 *
 * This is a public driver API. How to maintain its compatibility for libusbip users.
 * 1.IOCTLs are like syscalls on Linux. Once IOCTL code is released, its input/output data remain
 *   the same for lifetime.
 * 2.If this is not possible, new IOCTL code must be added.
 * 3.IOCTL could be removed (unlike syscalls) for various reasons. This will break backward compatibility.
 *   It can be declared as deprecated in some release and removed afterwards.
 *   The removed IOCTL code must never be reused.
 */
_Function_class_(EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
PAGED void device_control(
        _In_ WDFQUEUE queue, _In_ WDFREQUEST request,
        _In_ size_t output_len, _In_ size_t input_len,
        _In_ ULONG ioctl)
{
        PAGED_CODE();

        TraceDbg("req %04x, %s(%#08lX), OutputBufferLength %Iu, InputBufferLength %Iu",
                  ptr04x(request), device_control_name(ioctl), ioctl,
                  output_len, input_len);

        NTSTATUS st;

        switch (ioctl) {
        case vhci::ioctl::PLUGIN_HARDWARE:
                st = plugin_hardware(request, false);
                break;
        case vhci::ioctl::PLUGIN_HARDWARE_ONCE:
                st = plugin_hardware(request, true);
                break;
        case vhci::ioctl::PLUGOUT_HARDWARE:
                st = plugout_hardware(request, false);
                break;
        case vhci::ioctl::PLUGOUT_HARDWARE_AND_REATTACH:
                st = plugout_hardware(request, true);
                break;
        case vhci::ioctl::GET_IMPORTED_DEVICES:
                st = get_imported_devices(request);
                break;
        case vhci::ioctl::SET_PERSISTENT:
                st = set_persistent(request);
                break;
        case vhci::ioctl::GET_PERSISTENT:
                st = get_persistent(request);
                break;
        case vhci::ioctl::STOP_ATTACH_ATTEMPTS:
                st = stop_attach_attempts(request);
                break;
        case vhci::ioctl::ISOLATE_PORT_VOLUME:
                st = isolate_port_volume(request);
                break;
        default:
                st = handle_controller_ioctl(WdfIoQueueGetDevice(queue), request, ioctl);
                break;
        }

        if (st != STATUS_PENDING) {
                TraceDbg("%!STATUS!, Information %Ix", st, WdfRequestGetInformation(request));
                WdfRequestComplete(request, st);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto register_subscriber(
        _In_ WDFDEVICE device, _In_ WDFREQUEST request, _Inout_ fileobject_ctx &fobj, _Inout_ vhci_ctx &vhci)
{
        PAGED_CODE();

        if (fobj.process_events) {
                if (session::is_access_denied(fobj, request)) {
                        return STATUS_ACCESS_DENIED; // a handle opened by one session/user must not be read from another
                }
                return STATUS_SUCCESS;
        }

        auto st = get_caller_owner(request, fobj.is_admin, fobj.owner);
        if (!NT_SUCCESS(st)) {
                return STATUS_ACCESS_DENIED;
        }

        fobj.process_events = true;
        ++vhci.events.subscribers;

        vhci::replay_plugged_devices(device, fobj);
        return STATUS_SUCCESS;
}

_Function_class_(EVT_WDF_IO_QUEUE_IO_READ)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
PAGED void device_read(_In_ WDFQUEUE queue, _In_ WDFREQUEST request, _In_ size_t length)
{
        PAGED_CODE();

        auto fileobj = WdfRequestGetFileObject(request);
        auto &fobj = *get_fileobject_ctx(fileobj);

        TraceDbg("fobj %04x, request %04x, length %Iu", ptr04x(fileobj), ptr04x(request), length);

        if (length != sizeof(vhci::device_state)) {
                WdfRequestCompleteWithInformation(request, STATUS_INVALID_BUFFER_SIZE, 0);
                return;
        }

        auto device = WdfIoQueueGetDevice(queue);
        auto &vhci = *get_vhci_ctx(device);

        waitlock lck(vhci.events.lock);

        auto st = register_subscriber(device, request, fobj, vhci);
        if (!NT_SUCCESS(st)) {
                WdfRequestCompleteWithInformation(request, st, 0);
                return;
        }

        if (auto evt = static_cast<WDFMEMORY>(WdfCollectionGetFirstItem(fobj.events))) {
                vhci::complete_read(request, evt);
                WdfCollectionRemoveItem(fobj.events, 0); // decrements reference count
                return;
        }

        st = WdfRequestForwardToIoQueue(request, vhci.events.reads);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfRequestForwardToIoQueue %!STATUS!", st);
                if (st == STATUS_WDF_BUSY) { // the queue is not accepting new requests, purged
                        st = STATUS_END_OF_FILE; // ReadFile will return TRUE and set lpNumberOfBytesRead to zero
                }
                WdfRequestCompleteWithInformation(request, st, 0);
        }
}

/*
 * Runs on a parallel DISPATCH_LEVEL queue because INTERNAL_FILTER_USB_REQUEST
 * stays pending across async WSK I/O (SET_CONFIGURATION / SET_INTERFACE /
 * CLEAR_ENDPOINT_STALL) and may arrive at DISPATCH_LEVEL. Handling it on a
 * passive queue would risk deadlocking with PLUGOUT_HARDWARE/PnP; PASSIVE_LEVEL
 * internal IOCTLs (INTERNAL_GET_PORT_ISOLATION) are forwarded to the passive
 * parallel default queue.
 */
_Function_class_(EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void internal_device_control_parallel(
        _In_ WDFQUEUE queue, _In_ WDFREQUEST request,
        _In_ size_t output_len, _In_ size_t input_len,
        _In_ ULONG ioctl)
{
        auto vhci = WdfIoQueueGetDevice(queue);
        NTSTATUS st;

        if (ioctl == vhci::ioctl::INTERNAL_FILTER_USB_REQUEST) {
                TraceDbg("req %04x, %s(%#08lX), OutputBufferLength %Iu, InputBufferLength %Iu",
                          ptr04x(request), device_control_name(ioctl), ioctl, output_len, input_len);

                st = filter::handle_usb_request(vhci, request);
        } else {
                auto passive_queue = WdfDeviceGetDefaultQueue(vhci);

                st = WdfRequestForwardToIoQueue(request, passive_queue); // -> internal_device_control
                if (!NT_SUCCESS(st)) [[unlikely]] {
                        Trace(TRACE_LEVEL_ERROR, "WdfRequestForwardToIoQueue %!STATUS!", st);
                } else {
                        st = STATUS_PENDING;
                }
        }

        if (st != STATUS_PENDING) {
                TraceDbg("%!STATUS!, Information %Iu", st, WdfRequestGetInformation(request));
                WdfRequestComplete(request, st);
        }
}

_Function_class_(EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
PAGED void internal_device_control(
        _In_ WDFQUEUE queue, _In_ WDFREQUEST request,
        _In_ size_t output_len, _In_ size_t input_len,
        _In_ ULONG ioctl)
{
        PAGED_CODE();

        TraceDbg("%s(%#08lX), OutputBufferLength %Iu, InputBufferLength %Iu",
                  device_control_name(ioctl), ioctl, output_len, input_len);

        auto st = ioctl == vhci::ioctl::INTERNAL_GET_PORT_ISOLATION ?
                  get_port_isolation(queue, request) : STATUS_INVALID_DEVICE_REQUEST;

        if (st != STATUS_PENDING) {
                TraceDbg("%!STATUS!, Information %Iu", st, WdfRequestGetInformation(request));
                WdfRequestComplete(request, st);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_queue(
        _In_ WDFDEVICE vhci,
        _Inout_ WDF_IO_QUEUE_CONFIG &cfg,
        _In_ WDF_EXECUTION_LEVEL level,
        _Out_opt_ WDFQUEUE *out = nullptr)
{
        PAGED_CODE();

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ExecutionLevel = level;
        attr.ParentObject = vhci;

        cfg.PowerManaged = WdfFalse;

        auto st = WdfIoQueueCreate(vhci, &cfg, &attr, out);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfIoQueueCreate %!STATUS!", st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_dispatch_queue(
        _In_ WDFDEVICE vhci,
        _Inout_ WDF_IO_QUEUE_CONFIG &cfg,
        _In_ WDF_EXECUTION_LEVEL level,
        _In_ WDF_REQUEST_TYPE type,
        _Out_opt_ WDFQUEUE *out = nullptr)
{
        PAGED_CODE();

        WDFQUEUE queue{};
        auto st = create_queue(vhci, cfg, level, &queue);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        st = WdfDeviceConfigureRequestDispatching(vhci, queue, type);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfDeviceConfigureRequestDispatching %!STATUS!", st);
                return st;
        }

        if (out) {
                *out = queue;
        }
        return st;
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::vhci::create_queues(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        WDF_IO_QUEUE_CONFIG cfg;
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&cfg, WdfIoQueueDispatchParallel); // WdfDeviceGetDefaultQueue
        cfg.EvtIoDeviceControl = device_control;
        cfg.EvtIoInternalDeviceControl = internal_device_control;

        auto st = create_queue(vhci, cfg, WdfExecutionLevelPassive);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        WDF_IO_QUEUE_CONFIG_INIT(&cfg, WdfIoQueueDispatchSequential);
        cfg.EvtIoRead = device_read;

        st = create_dispatch_queue(vhci, cfg, WdfExecutionLevelPassive, WdfRequestTypeRead);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        WDF_IO_QUEUE_CONFIG_INIT(&cfg, WdfIoQueueDispatchParallel);
        cfg.EvtIoInternalDeviceControl = internal_device_control_parallel;

        return create_dispatch_queue(vhci, cfg, WdfExecutionLevelDispatch, WdfRequestTypeDeviceControlInternal);
}
