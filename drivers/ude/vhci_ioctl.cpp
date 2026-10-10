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
#include "persistent.h"
#include "isolation.h"
#include "volume_isolation.h"
#include "wsk_receive_irp.h"
#include "wsk_receive_events.h"

#include <usbip/proto_op.h>

#include <libdrv/dbgcommon.h>
#include <libdrv/strconv.h>
#include <libdrv/security.h>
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
        bool one_attempt;

        SECURITY_CLIENT_CONTEXT client_ctx;
        bool has_client_ctx;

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
        one_attempt = src.one_attempt;

        NT_ASSERT(!request);
        request = src.request;
        src.request = WDF_NO_HANDLE;

        NT_ASSERT(!ctx_ext);
        ctx_ext = src.ctx_ext;
        src.ctx_ext = WDF_NO_HANDLE;

        NT_ASSERT(!addrinfo);
        addrinfo = src.addrinfo;
        src.addrinfo = nullptr;

        NT_ASSERT(!has_client_ctx);
        has_client_ctx = src.has_client_ctx;
        src.has_client_ctx = false;

        client_ctx = src.client_ctx;
        src.client_ctx = {};

        return *this;
}

/*
 * RAII guard that impersonates the user-mode caller around WSK name resolution
 * and socket creation/bind/connect so WFP, Windows Firewall, DNS, and AppContainer
 * policies evaluate the caller's token instead of SYSTEM.
 *
 * - Must stay stack-scoped to the initiating call: SeImpersonateClientEx/PsRevertToSelf
 *   operate on the current thread and must revert before returning STATUS_PENDING to the
 *   WDF/system thread pool. WSK/WFP captures the thread token synchronously during
 *   WskGetAddressInfo / WskSocket / WskBind / WskConnect initiation.
 * - No-op when !ctx.has_client_ctx (KernelMode / persistent attaches and retries run as SYSTEM).
 */
struct impersonation_guard
{
        _IRQL_requires_same_
        _IRQL_requires_(PASSIVE_LEVEL)
        explicit impersonation_guard(_Inout_ workitem_ctx &ctx)
        {
                PAGED_CODE();
                if (ctx.has_client_ctx) {
                        m_status = SeImpersonateClientEx(&ctx.client_ctx, nullptr);
                        m_active = NT_SUCCESS(m_status);
                        if (!m_active) {
                                Trace(TRACE_LEVEL_ERROR, "SeImpersonateClientEx %!STATUS!", m_status);
                        }
                }
        }

        _IRQL_requires_same_
        _IRQL_requires_(PASSIVE_LEVEL)
        ~impersonation_guard()
        {
                PAGED_CODE();
                if (m_active) {
                        PsRevertToSelf();
                }
        }

        impersonation_guard(const impersonation_guard&) = delete;
        impersonation_guard& operator=(const impersonation_guard&) = delete;

        constexpr auto status() const { return m_status; }
        constexpr explicit operator bool() const { return NT_SUCCESS(m_status); }

private:
        NTSTATUS m_status{STATUS_SUCCESS};
        bool m_active{};
};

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

/*
 * @see <linux>/tools/usb/usbip/src/usbipd.c, recv_request_import
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto send_req_import(_In_ device_ctx_ext &ext)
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

        return send(ext.sock, memory::stack, &req, sizeof(req));
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS recv_rep_import(_In_ device_ctx_ext &ext, _In_ memory pool, _Out_ op_import_reply &reply)
{
        PAGED_CODE();
        reply = {};

        auto st = recv_op_common(ext.sock, OP_REP_IMPORT);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        st = recv(ext.sock, pool, &reply, sizeof(reply));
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
PAGED auto import_remote_device(_Inout_ device_ctx_ext &ext)
{
        PAGED_CODE();

        auto st = send_req_import(ext);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "Send OP_REQ_IMPORT %!STATUS!", st);
                return st;
        }

        op_import_reply reply;
        st = recv_rep_import(ext, memory::stack, reply);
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
PAGED NTSTATUS plugin(_In_ UDECXUSBDEVICE device, _Inout_ int &port, _Inout_ bool &plugged)
{
        PAGED_CODE();
        NT_ASSERT(!plugged);

        if (port = vhci::claim_roothub_port(device); port) {
                TraceDbg("port %d claimed", port);
        } else {
                Trace(TRACE_LEVEL_ERROR, "All roothub ports are occupied");
                return USBIP_ERROR_PORTFULL;
        }

        auto &dev = *get_device_ctx(device);
        auto speed = dev.speed();

        UDECX_USB_DEVICE_PLUG_IN_OPTIONS options; 
        UDECX_USB_DEVICE_PLUG_IN_OPTIONS_INIT(&options);

        auto &portnum = speed < USB_SPEED_SUPER ? options.Usb20PortNumber : options.Usb30PortNumber;
        portnum = port;

        auto st = UdecxUsbDevicePlugIn(device, &options);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "UdecxUsbDevicePlugIn %!STATUS!", st);
                return st;
        } else { // UdecxUsbDevicePlugOutAndDelete must be called instead of WdfObjectDelete
                plugged = true;
        }

        auto f = dev.wsk_events() ? events::start_receive_data : start_receive_data_irp;
        return f(device);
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
PAGED auto connected(_In_ WDFREQUEST request, _Inout_ workitem_ctx &ctx, _Inout_ device_ctx_ext &ext)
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

        st = import_remote_device(ext);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        if (ext.attr.config.iso.mode != vhci::isolation::none && !get_flag(get_vhci_ctx(ctx.vhci)->filter_attached)) {
                Trace(TRACE_LEVEL_ERROR, "usbip2_filter is not attached to root hub; refusing isolated plug-in");
                return STATUS_DEVICE_NOT_READY;
        }

        UDECXUSBDEVICE dev{};
        st = device::create(dev, ctx.vhci, ctx.ctx_ext);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        ctx.ctx_ext = WDF_NO_HANDLE; // now dev owns it

        bool plugout_and_delete{};
        st = plugin(dev, out->port, plugout_and_delete);

        if (!NT_SUCCESS(st)) {
                device::detach(dev, plugout_and_delete);
                if (!plugout_and_delete) {
                        WdfObjectDelete(dev);
                }
                return st;
        }

        Trace(TRACE_LEVEL_INFORMATION, "dev %04x plugged in, port %d", ptr04x(dev), out->port);

        auto dc = get_device_ctx(dev);
        device_state_changed(*dc, vhci::state::plugged);

        WdfRequestSetInformation(request, out_sz);
        return STATUS_SUCCESS;
}

/*
 * @see Using IRPs with Winsock Kernel Functions
 */
_Function_class_(IO_COMPLETION_ROUTINE)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS irp_complete(
        _In_ DEVICE_OBJECT*, _In_ IRP *irp, _In_reads_(_Inexpressible_("varies")) void *context)
{
        if (irp->PendingReturned) {
                IoMarkIrpPending(irp); // must be called
        }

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
        _In_ WDFREQUEST request,
        _Inout_ workitem_ctx &ctx,
        _Inout_ device_ctx_ext &ext, _In_ const ADDRINFOEXW &ai)
{
        PAGED_CODE();

        if (auto &sa = *reinterpret_cast<SOCKADDR_INET*>(ai.ai_addr); sa.si_family == AF_INET) {
                auto &v4 = sa.Ipv4;
                TraceDbg("%!IPADDR!", v4.sin_addr.s_addr);
        } else {
                auto &v6 = sa.Ipv6;
                TraceDbg("%!BIN!", WppBinary(&v6.sin6_addr, sizeof(v6.sin6_addr)));
        }

        impersonation_guard imp(ctx);
        if (!imp) {
                return imp.status();
        }

        auto st = create_socket(ext.sock, ai, &ext);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        WDFWORKITEM wi{};
        st = create_workitem(wi, ctx.vhci); // see comments
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfWorkItemCreate %!STATUS!", st);
                return st;
        }

        auto &next = *get_workitem_ctx(wi);
        next.take(ctx);

        set_args(next.args, __func__, &ai);

        auto irp = WdfRequestWdmGetIrp(request);
        IoSetCompletionRoutine(irp, irp_complete, wi, true, true, true);

        st = connect(ext.sock, ai.ai_addr, irp); // completion handler will be called anyway
        TraceDbg("%!STATUS!", st);

        return STATUS_PENDING;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto on_connect(
        _In_ WDFREQUEST request,
        _Inout_ workitem_ctx &ctx,
        _Inout_ device_ctx_ext &ext,
        _In_ const ADDRINFOEXW &ai)
{
        PAGED_CODE();

        auto st = WdfRequestGetStatus(request);

        if (NT_SUCCESS(st)) {
                st = connected(request, ctx, ext);
                NT_ASSERT(st != STATUS_PENDING);
        } else {
                NT_VERIFY(NT_SUCCESS(close(ext.sock)));
                free(ext.sock);

                if (st != STATUS_CANCELLED && ai.ai_next) {
                        st = connect(request, ctx, ext, *ai.ai_next);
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

        if (reattach && !can_reattach(vhci_dev, hash, st)) {
                return;
        }

        auto filter = attr.config.iso;

        if (filter.mode == vhci::isolation::session && libdrv::is_valid(attr.caller_user_sid)) {
                filter.owner.sid = attr.caller_user_sid; // scope session-isolated cancellation to the attaching user
        }

        stop_attach_attempts(vhci, hash, &filter, cancel_scope::exact_mode);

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
        auto st = WdfRequestGetStatus(request);
        TraceDbg("%s %!STATUS!", ctx.args.function, st);

        if (get_flag(vhci.removing)) {
                st = STATUS_CANCELLED;
                TraceDbg("req %04x, set %!STATUS!, vhci is being removing", ptr04x(request), st);
        } else if (auto ai = ctx.args.ai) {
                st = on_connect(request, ctx, ext, *ai);
        } else if (NT_SUCCESS(st)) { // on_addrinfo
                NT_ASSERT(ctx.addrinfo);
                st = connect(request, ctx, ext, *ctx.addrinfo);
        }

        if (st == STATUS_PENDING) {
                return; // the successor owns the request and allocation cleanup
        }

        if (!NT_SUCCESS(st)) {
                WdfRequestSetInformation(request, 0);
        }

        if (!ctx.one_attempt) {
                update_attach_attempts(ctx.vhci, vhci, ext.attr, st);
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

        if (auto &has = ctx.has_client_ctx) {
                SeDeleteClientSecurity(&ctx.client_ctx);
                ctx.client_ctx = {};
                has = false;
        }

        if (auto &mem = ctx.ctx_ext) {
                auto &ext = get_device_ctx_ext(mem); // or ctx.ext()

                close_socket(ext.sock);
                device_state_changed(ctx.vhci, ext.attr, 0, vhci::state::disconnected);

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
        _In_ WDFREQUEST request, _In_ WDFWORKITEM wi, _Inout_ workitem_ctx &ctx, _Inout_ device_ctx_ext &ext)
{
        PAGED_CODE();

        impersonation_guard imp(ctx);
        if (!imp) {
                return imp.status();
        }

        ADDRINFOEXW hints {
                .ai_flags = AI_NUMERICSERV,
                .ai_family = AF_UNSPEC,
                .ai_socktype = SOCK_STREAM,
                .ai_protocol = IPPROTO_TCP // zero isn't work
        };

        set_args(ctx.args, __func__);

        auto irp = WdfRequestWdmGetIrp(request);
        IoSetCompletionRoutine(irp, irp_complete, wi, true, true, true);

        NT_ASSERT(!ctx.addrinfo);
        auto st = wsk::getaddrinfo(ctx.addrinfo, &ext.attr.node_name, &ext.attr.service_name, &hints, irp);
        TraceDbg("%!STATUS!", st);

        return STATUS_PENDING;
}

/*
 * Enforces the per-user port quota for non-admin user-mode callers and captures
 * the caller's client security context for impersonation during WSK resolution
 * and connect. Fails closed (denies attach rather than falling back to SYSTEM)
 * if the user-mode IRP/thread is missing or SeCreateClientSecurity fails.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto init_client_security(
        _In_ WDFREQUEST request, _In_ WDFDEVICE vhci,
        _In_ const device_attributes &attr, _Inout_ workitem_ctx &ctx)
{
        PAGED_CODE();

        if (!attr.is_admin_caller && libdrv::is_valid(attr.caller_user_sid)) {
                auto max_ports = get_vhci_ctx(vhci)->max_user_ports;
                if (vhci::count_user_devices(vhci, attr.caller_user_sid) >= max_ports) {
                        Trace(TRACE_LEVEL_WARNING, "user port quota (%d) exceeded", max_ports);
                        return STATUS_QUOTA_EXCEEDED;
                }
        }

        if (WdfRequestGetRequestorMode(request) == KernelMode) {
                return STATUS_SUCCESS;
        }

        auto irp = WdfRequestWdmGetIrp(request);
        auto thread = irp ? irp->Tail.Overlay.Thread : nullptr;

        if (!thread) {
                Trace(TRACE_LEVEL_ERROR, "user-mode request has no IRP/Thread");
                return STATUS_ACCESS_DENIED;
        }

        SECURITY_QUALITY_OF_SERVICE qos {
                .Length = sizeof(qos),
                .ImpersonationLevel = SecurityImpersonation,
                .ContextTrackingMode = SECURITY_STATIC_TRACKING,
                .EffectiveOnly = true
        };

        auto st = SeCreateClientSecurity(thread, &qos, false, &ctx.client_ctx);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "SeCreateClientSecurity %!STATUS!", st);
                return st;
        }

        NT_ASSERT(!ctx.has_client_ctx);
        ctx.has_client_ctx = true;

        return STATUS_SUCCESS;
}

/*
 * Security Note:
 * Because the VHCI device object grants World (Everyone) Read/Write access (see initialize() in vhci.cpp),
 * an unprivileged caller can issue PLUGIN_HARDWARE / PLUGIN_HARDWARE_ONCE with arbitrary host and service
 * (port) parameters. Even with caller impersonation on initial user-mode attaches, the driver still
 * performs outbound TCP connections from kernel mode (potential SSRF / network reconnaissance), and
 * KernelMode retries run as SYSTEM.
 *
 * Implemented and optional restrictions:
 * 1. Caller impersonation & quotas (implemented): Captures the user-mode caller's SECURITY_CLIENT_CONTEXT
 *    via SeCreateClientSecurity and impersonates via SeImpersonateClientEx around wsk::getaddrinfo
 *    and socket connect so outbound network traffic is evaluated against per-user Windows Filtering
 *    Platform (WFP) / firewall rules instead of SYSTEM. Per-user port quotas (vhci_ctx::max_user_ports)
 *    prevent non-admin callers from exhausting all roothub ports.
 * 2. Caller privilege check: Call is_admin_request() or SeSinglePrivilegeCheck(SE_LOAD_DRIVER_PRIVILEGE)
 *    before scheduling the connection work item.
 * 3. Destination filtering: Validate the target host and port (e.g., restrict to standard USB/IP
 *    port 3240, or disallow loopback [127.0.0.1, ::1], link-local, or private RFC 1918 addresses).
 * 4. Device ACL: Restrict the device object SDDL to SDDL_DEVOBJ_SYS_ALL_ADM_RWX_WORLD_R so only
 *    administrators can open the device for write/IOCTL dispatch.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto plugin_hardware(
        _In_ WDFREQUEST request, _In_ const vhci::ioctl::plugin_hardware &r,
        _In_ bool is_ex, _In_ bool once)
{
        PAGED_CODE();
        auto &cfg = r.config;

        if (!is_valid(cfg.iso.mode)) {
                Trace(TRACE_LEVEL_ERROR, "invalid isolation mode %d", int(cfg.iso.mode));
                return STATUS_INVALID_PARAMETER;
        }

        auto vhci = get_vhci(request);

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
        ctx.one_attempt = once;

        st = create_device_ctx_ext(ctx.ctx_ext, vhci, r);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        auto &ext = ctx.ext();

        Trace(TRACE_LEVEL_INFORMATION, "%!USTR!:%!USTR!/%!USTR!, serial '%s', once %d, wsk events %d, %!vhci_isolation!",
                                        &ext.attr.node_name, &ext.attr.service_name, &ext.attr.busid,
                                        ext.attr.config.serial, once, cfg.wsk_events, int(cfg.iso.mode));

        if (is_ex) {
                auto &ex = static_cast<const vhci::ioctl::plugin_hardware_ex&>(r);
                ext.attr.caller_user_sid = ex.caller_user_sid;
                ext.attr.caller_logon_sid = ex.caller_logon_sid;
                ext.attr.is_admin_caller = ex.is_admin_caller;
        } else {
                ext.attr.is_admin_caller = is_admin_request(request);
        }

        st = init_requestor_isolation(request, ext.attr);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        if (ext.attr.config.iso.mode != vhci::isolation::none && !get_flag(get_vhci_ctx(vhci)->filter_attached)) {
                Trace(TRACE_LEVEL_ERROR, "usbip2_filter is not attached to root hub; refusing isolated attach");
                return STATUS_DEVICE_NOT_READY;
        }

        st = init_client_security(request, vhci, ext.attr, ctx);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        device_state_changed(vhci, ext.attr, 0, vhci::state::connecting);

        st = getaddrinfo(request, wi, ctx, ext); // completion handler will be called if STATUS_PENDING
        if (st == STATUS_PENDING) {
                wi_ptr.release();
        }
        return st;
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
PAGED NTSTATUS stop_attach_attempts(
        _In_ WDFREQUEST request, _In_ size_t /*output_len*/, _In_ size_t /*input_len*/)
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

        out->size = sizeof(*out);
        out->count = stop_attach_attempts(*ctx, location_hash, is_admin ? nullptr : &owner,
                                          is_admin ? cancel_scope::all : cancel_scope::user_access);

        WdfRequestSetInformation(request, out_sz);
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS plugin_hardware(_In_ WDFREQUEST request, _In_ bool once)
{
        PAGED_CODE();
        WdfRequestSetInformation(request, 0);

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

        st = validate_serial_number(in->config.serial);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "validate_serial_number %!STATUS!", st);
                return st;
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

        return plugin_hardware(request, *in, is_ex, once);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto detach_all(
        _In_ WDFDEVICE vhci, _In_ int port, _In_opt_ const vhci::device_owner *owner,
        _In_ bool session_logoff, _In_ bool isolated_only)
{
        PAGED_CODE();

        if (owner) {
                auto ctx = get_vhci_ctx(vhci);
                stop_attach_attempts(*ctx, 0, owner,
                                     session_logoff ? cancel_scope::session_logoff : cancel_scope::user_access);
        }

        auto plugout_and_delete = port != vhci::ioctl::PORT_ALL_CLOSEONLY;
        vhci::detach_all_devices(vhci, plugout_and_delete, owner, session_logoff, isolated_only);

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto detach_device(
        _In_ WDFDEVICE vhci, _In_ int port, _In_ ULONG source_id,
        _In_ bool is_admin, _In_ const vhci::device_owner &owner, _In_ bool reattach)
{
        PAGED_CODE();

        wdf::ObjectRef dev;
        auto st = vhci::get_device(vhci, port, dev);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto d = get_device_ctx(dev.get());
        if (source_id && d->attributes().source_id != source_id) {
                TraceDbg("port %d, stale source_id %lx != %lx", port, source_id, d->attributes().source_id);
                return STATUS_DEVICE_NOT_CONNECTED;
        }

        if (!is_admin && is_access_denied(*d, owner)) {
                return STATUS_ACCESS_DENIED;
        }

        device::detach_and_delete(dev.get<UDECXUSBDEVICE>(), reattach);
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
PAGED NTSTATUS get_plugout_args(
        _In_ WDFREQUEST request, _Out_ int &port, _Out_ ULONG &source_id,
        _Out_ bool &is_admin, _Out_ vhci::device_owner &owner,
        _Out_ bool &session_logoff, _Out_ bool &isolated_only)
{
        PAGED_CODE();
        source_id = 0;
        session_logoff = false;
        isolated_only = false;

        if (WdfRequestGetRequestorMode(request) == KernelMode) {

                const vhci::ioctl::plugout_hardware_ex *r;
                auto st = retrieve_plugout_input(request, r);
                if (!NT_SUCCESS(st)) {
                        return st;
                }

                port = r->port;
                source_id = r->source_id;
                is_admin = !r->has_owner;
                owner = r->owner;
                session_logoff = r->session_logoff;
                isolated_only = r->isolated_only;

                return STATUS_SUCCESS;
        }

        const vhci::ioctl::plugout_hardware *r;
        auto st = retrieve_plugout_input(request, r);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        port = r->port;
        return get_caller_owner(request, is_admin, owner);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS plugout_hardware(_In_ WDFREQUEST request, _In_ bool reattach)
{
        PAGED_CODE();

        int port;
        ULONG source_id;
        bool is_admin;
        vhci::device_owner owner;
        bool session_logoff;
        bool isolated_only;

        auto st = get_plugout_args(request, port, source_id, is_admin, owner, session_logoff, isolated_only);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        if (!(port > 0 || port == vhci::ioctl::PORT_ALL || port == vhci::ioctl::PORT_ALL_CLOSEONLY)) {
                return STATUS_INVALID_PARAMETER;
        }

        if (port == vhci::ioctl::PORT_ALL_CLOSEONLY && !is_admin) {
                return STATUS_ACCESS_DENIED;
        }

        TraceDbg("port %d, source_id %lx, reattach %!bool!, session %lu, admin %!bool!",
                  port, source_id, reattach, owner.session_id, is_admin);

        auto vhci = get_vhci(request);

        return port > 0 ?
               detach_device(vhci, port, source_id, is_admin, owner, reattach) :
               detach_all(vhci, port, is_admin ? nullptr : &owner, session_logoff, isolated_only);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS get_imported_devices(
        _In_ WDFREQUEST request, _In_ size_t /*output_len*/, _In_ size_t /*input_len*/)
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

        for (int port = 1; port <= ctx.devices_cnt; ++port) {

                auto device = vhci::get_device(vhci, port);
                if (!device) {
                        continue;
                }
                auto &dev = *get_device_ctx(device.get());

                if (!is_admin && is_access_denied(dev, owner)) {
                        continue; // owned by another session or user with isolation enabled, hide it from this non-admin caller
                }

                if (cnt == max_cnt) {
                        return STATUS_BUFFER_TOO_SMALL;
                }

                auto res = fill(out->devices[cnt++], dev);
                if (!NT_SUCCESS(res)) {
                        return res;
                }
        }

        TraceDbg("%lu device(s) reported", cnt);

        auto written = vhci::ioctl::get_imported_devices_size(cnt);
        NT_ASSERT(written <= out_sz);
        WdfRequestSetInformation(request, written);

        return STATUS_SUCCESS;
}

/*
 * Security Note:
 * Because the VHCI device object grants World (Everyone) Read/Write access (see initialize() in vhci.cpp),
 * set_persistent() explicitly enforces is_admin_request() and returns STATUS_ACCESS_DENIED for
 * non-administrative callers before modifying the persistent device list in HKLM
 * (DriverRegKeyPersistentState), which is parsed and connected by plugin_persistent_devices()
 * on driver initialization.
 *
 * To prevent malformed input and registry corruption, validate_persistent_devices() validates:
 * 1. Buffer length and alignment (wide character aligned, capped at 64 KB).
 * 2. Proper null and double-null termination of the REG_MULTI_SZ structure.
 * 3. Bounded device count (cannot exceed ctx.devices_cnt).
 * 4. Full semantic parsing of each entry via parse_device_str() and fill_location() (syntax, valid
 *    alphanumeric serial, attach flags, isolation/SID, location hash).
 * Any malformed entry is rejected before modifying the registry.
 *
 * @see get_persistent_devices
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto set_persistent(
        _In_ WDFREQUEST request, _In_ size_t /*output_len*/, _In_ size_t /*input_len*/)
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

        st = validate_persistent_devices(buf, bytes, ctx.devices_cnt);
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

/*
 * @see get_persistent_devices
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_persistent(
        _In_ WDFREQUEST request, _In_ size_t /*output_len*/, _In_ size_t /*input_len*/)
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

        if (!is_admin_request(request)) {
                sid_blob caller_sid;
                st = get_requestor_sid(WdfRequestWdmGetIrp(request), caller_sid);
                if (!NT_SUCCESS(st)) {
                        return STATUS_ACCESS_DENIED;
                }

                ULONG actual{};
                auto type = REG_NONE;
                st = WdfRegistryQueryValue(key.get(), &val_name, 0, nullptr, &actual, &type);

                if (st != STATUS_SUCCESS && st != STATUS_BUFFER_OVERFLOW) {
                        Trace(TRACE_LEVEL_ERROR, "WdfRegistryQueryValue(%!USTR!) %!STATUS!", &val_name, st);
                        return st;
                } else if (type != REG_MULTI_SZ) {
                        Trace(TRACE_LEVEL_ERROR, "WdfRegistryQueryValue(%!USTR!): type(%lu) != REG_MULTI_SZ(%lu)", &val_name, type, REG_MULTI_SZ);
                        return STATUS_INVALID_CONFIG_VALUE;
                } else if (!actual) {
                        WdfRequestSetInformation(request, 0);
                        return STATUS_SUCCESS;
                }

                unique_ptr tmp(uninitialized, PagedPool, actual);
                if (!tmp) {
                        return STATUS_INSUFFICIENT_RESOURCES;
                }

                st = WdfRegistryQueryValue(key.get(), &val_name, actual, tmp.get(), &actual, &type);
                if (!NT_SUCCESS(st)) {
                        return st;
                }

                size_t written{};
                st = filter_persistent_devices(tmp.get<wchar_t>(), actual, caller_sid,
                                               static_cast<wchar_t*>(buf), length, &written);
                if (NT_SUCCESS(st)) {
                        WdfRequestSetInformation(request, written);
                }
                return st;
        }

        ULONG actual{};
        auto type = REG_NONE;
        auto len = static_cast<ULONG>(min(length, static_cast<size_t>(MAXULONG)));
        st = WdfRegistryQueryValue(key.get(), &val_name, len, buf, &actual, &type);

        if (st != STATUS_SUCCESS && st != STATUS_BUFFER_OVERFLOW) {
                static_assert(!NT_SUCCESS(STATUS_BUFFER_OVERFLOW));
                Trace(TRACE_LEVEL_ERROR, "WdfRegistryQueryValue(%!USTR!) %!STATUS!, length %Iu", &val_name, st, length);
        } else if (type != REG_MULTI_SZ) {
                Trace(TRACE_LEVEL_ERROR, "WdfRegistryQueryValue(%!USTR!): type(%lu) != REG_MULTI_SZ(%lu)", &val_name, type, REG_MULTI_SZ);
                st = STATUS_INVALID_CONFIG_VALUE;
        } else if (NT_SUCCESS(st)) {
                NT_ASSERT(actual <= len);
                WdfRequestSetInformation(request, actual);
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
                .MaximumLength = static_cast<USHORT>(cb + sizeof(wchar_t)),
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

        if (!(dev.is_session_isolated() || dev.is_user_isolated())) {
                return STATUS_INVALID_DEVICE_REQUEST;
        }

        if (!is_admin && is_access_denied(dev, owner)) {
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
                auto &vctx = *get_vhci_ctx(vhci);
                InterlockedExchange(&vctx.filter_attached, pdo != nullptr);

                *out = {};
                out->size = sizeof(*out);

                Trace(TRACE_LEVEL_INFORMATION, "hub filter %s", pdo ? "registered" : "unregistered");
                WdfRequestSetInformation(request, sizeof(*out));
                return STATUS_SUCCESS;
        }

        wdf::ObjectRef device;
        st = vhci::get_device(vhci, in->port, device);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        auto &dev = *get_device_ctx(device.get());

        auto &attr = dev.attributes();
        if (pdo) {
                save_pdo_properties(attr, pdo);
                set_flag(dev.filter_verified);
        }

        out->size = sizeof(*out);
        out->port = in->port;
        out->pdo = nullptr;
        out->filter_token = dev.filter_token;
        out->data = attr.config.iso;

        if (out->data.mode == vhci::isolation::session) {
                out->data.owner.sid = attr.caller_user_sid;
        }

        TraceDbg("dev %04x, port %d, session %lu, %!vhci_isolation!",
                ptr04x(device.get()), in->port, dev.owner().session_id, int(out->data.mode));

        WdfRequestSetInformation(request, sizeof(*out));
        return STATUS_SUCCESS;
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
        _In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, 
        _In_ size_t OutputBufferLength, _In_ size_t InputBufferLength,
        _In_ ULONG IoControlCode)
{
        PAGED_CODE();

        TraceDbg("req %04x, %s(%#08lX), OutputBufferLength %Iu, InputBufferLength %Iu", 
                  ptr04x(Request), device_control_name(IoControlCode), IoControlCode, 
                  OutputBufferLength, InputBufferLength);

        bool once{};
        bool reattach{};

        NTSTATUS st;

        switch (IoControlCode) {
        case vhci::ioctl::PLUGIN_HARDWARE_ONCE:
                once = true;
                [[fallthrough]];
        case vhci::ioctl::PLUGIN_HARDWARE:
                st = plugin_hardware(Request, once);
                break;
        case vhci::ioctl::PLUGOUT_HARDWARE_AND_REATTACH:
                if (WdfRequestGetRequestorMode(Request) != KernelMode) {
                        st = STATUS_ACCESS_DENIED;
                        break;
                }
                reattach = true;
                [[fallthrough]];
        case vhci::ioctl::PLUGOUT_HARDWARE:
                st = plugout_hardware(Request, reattach);
                break;
        case vhci::ioctl::ISOLATE_PORT_VOLUME:
                st = isolate_port_volume(Request);
                break;
        case IOCTL_USB_USER_REQUEST:
                NT_ASSERT(!has_urb(Request));
                {
                        const USBUSER_REQUEST_HEADER *hdr;
                        auto ret = retrieve_input_buffer(Request, hdr);
                        if (NT_SUCCESS(ret)) {
                                TraceDbg("USB_USER_REQUEST -> %s(%#08lX)", usbuser_request_name(hdr->UsbUserRequest), 
                                          hdr->UsbUserRequest);
                        }
                }
                [[fallthrough]];
        default:
                auto vhci = WdfIoQueueGetDevice(Queue);

                if (WdfRequestGetRequestorMode(Request) != KernelMode &&
                    !is_admin_request(Request) &&
                    vhci::has_isolated_device(vhci)) {
                        st = STATUS_ACCESS_DENIED;
                        break;
                }

                st = UdecxWdfDeviceTryHandleUserIoctl(vhci, Request) ? // PASSIVE_LEVEL
                        STATUS_PENDING : STATUS_INVALID_DEVICE_REQUEST;
        }

        if (st != STATUS_PENDING) {
                TraceDbg("%!STATUS!, Information %Ix", st, WdfRequestGetInformation(Request));
                WdfRequestComplete(Request, st);
        }
}

/*
 * There is an internal lock on the registry, but that’s just to ensure that registry operations are atomic; 
 * that is, that if one thread writes a value to the registry and another thread reads that same value 
 * from the registry, then the value that comes back is either the value before the write took place 
 * or the value after the write took place, but not some sort of mixture of the two.
 *
 * @see Raymond Chen, The inability to lock someone out of the registry is a feature, not a bug
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED decltype(get_persistent) *get_parallel_handler(_In_ ULONG IoControlCode)
{
        PAGED_CODE();

        switch (IoControlCode) {
        case vhci::ioctl::GET_IMPORTED_DEVICES:
                return get_imported_devices;
        case vhci::ioctl::SET_PERSISTENT:
                return set_persistent;
        case vhci::ioctl::GET_PERSISTENT:
                return get_persistent;
        case vhci::ioctl::STOP_ATTACH_ATTEMPTS:
                return stop_attach_attempts;
        default:
                return nullptr;
        }
}

_Function_class_(EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
PAGED void device_control_parallel(
        _In_ WDFQUEUE Queue,
        _In_ WDFREQUEST Request,
        _In_ size_t OutputBufferLength,
        _In_ size_t InputBufferLength,
        _In_ ULONG IoControlCode)
{
        PAGED_CODE();

        NTSTATUS st;

        if (auto handler = get_parallel_handler(IoControlCode)) {
                TraceDbg("req %04x, %s(%#08lX), OutputBufferLength %Iu, InputBufferLength %Iu", 
                          ptr04x(Request), device_control_name(IoControlCode), IoControlCode, 
                          OutputBufferLength, InputBufferLength);

                st = handler(Request, OutputBufferLength, InputBufferLength);
        } else {
                auto vhci = WdfIoQueueGetDevice(Queue);
                auto def_queue = WdfDeviceGetDefaultQueue(vhci);

                st = WdfRequestForwardToIoQueue(Request, def_queue); // -> device_control

                if (NT_SUCCESS(st)) [[likely]] {
                        st = STATUS_PENDING;
                } else {
                        Trace(TRACE_LEVEL_ERROR, "WdfRequestForwardToIoQueue %!STATUS!", st);
                }
        }

        if (st != STATUS_PENDING) {
                TraceDbg("%!STATUS!, Information %Ix", st, WdfRequestGetInformation(Request));
                WdfRequestComplete(Request, st);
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
        ++vhci.events_subscribers;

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

        waitlock lck(vhci.events_lock);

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

        st = WdfRequestForwardToIoQueue(request, vhci.reads);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfRequestForwardToIoQueue %!STATUS!", st);
                if (st == STATUS_WDF_BUSY) { // the queue is not accepting new requests, purged
                        st = STATUS_END_OF_FILE; // ReadFile will return TRUE and set lpNumberOfBytesRead to zero
                }
                WdfRequestCompleteWithInformation(request, st, 0);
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

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::vhci::create_queues(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();
        const auto PowerManaged = WdfFalse;

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ExecutionLevel = WdfExecutionLevelPassive;
        attr.ParentObject = vhci;

        WDF_IO_QUEUE_CONFIG cfg;
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&cfg, WdfIoQueueDispatchSequential); // WdfDeviceGetDefaultQueue
        cfg.PowerManaged = PowerManaged;
        cfg.EvtIoDeviceControl = device_control;
        cfg.EvtIoInternalDeviceControl = internal_device_control;
        cfg.EvtIoRead = device_read;

        auto st = WdfIoQueueCreate(vhci, &cfg, &attr, nullptr);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfIoQueueCreate %!STATUS!", st);
                return st;
        }

        WDF_IO_QUEUE_CONFIG_INIT(&cfg, WdfIoQueueDispatchParallel);
        cfg.PowerManaged = PowerManaged;
        cfg.EvtIoDeviceControl = device_control_parallel;

        WDFQUEUE queue{};
        st = WdfIoQueueCreate(vhci, &cfg, &attr, &queue);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfIoQueueCreate %!STATUS!", st);
                return st;
        }

        st = WdfDeviceConfigureRequestDispatching(vhci, queue, WdfRequestTypeDeviceControl);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfDeviceConfigureRequestDispatching %!STATUS!", st);
        }
        return st;
}
