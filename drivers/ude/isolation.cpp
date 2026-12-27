/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "isolation.h"
#include "trace.h"
#include "isolation.tmh"

#include "context.h"
#include "vhci.h"
#include "device.h"
#include "persistent.h"

#include <libdrv/security.h>

using namespace usbip;
using namespace libdrv;

namespace
{

struct vhci_session_ctx
{
        void *session_notification; // IoRegisterContainerNotification(IoSessionStateNotification)
        LONG filter_attached; // set when ude_filter attaches to ROOT_HUB30
        LONG isolated_persistent_started; // set once isolated boot-time persistent attaches are launched

        WDFSPINLOCK lock;
        LIST_ENTRY pending_attaches; // device_ctx_ext::attach_entry for in-flight isolation::session attaches
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(vhci_session_ctx, get_vhci_session_ctx)

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_requestor_session_id(_In_ WDFREQUEST request)
{
        PAGED_CODE();
        auto irp = WdfRequestWdmGetIrp(request);
        return libdrv::get_requestor_session_id(irp);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_requestor_owner(_In_ WDFREQUEST request, _Out_ vhci::device_owner &owner)
{
        PAGED_CODE();
        auto irp = WdfRequestWdmGetIrp(request);
        owner.session_id = libdrv::get_requestor_session_id(irp);
        return get_requestor_sid(irp, owner.sid);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto init_session_isolation(_In_ WDFREQUEST request, _Inout_ vhci::device_owner &owner)
{
        PAGED_CODE();

        if (WdfRequestGetRequestorMode(request) == KernelMode) {
                if (!owner.has_session()) {
                        Trace(TRACE_LEVEL_ERROR, "session_id is required for session isolation");
                        return STATUS_INVALID_PARAMETER;
                }
                return STATUS_SUCCESS;
        }

        owner = { .session_id = get_requestor_session_id(request) };

        if (!owner.has_session()) {
                Trace(TRACE_LEVEL_ERROR, "get_requestor_session_id");
                return STATUS_ACCESS_DENIED;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto init_user_isolation(_In_ WDFREQUEST request, _Inout_ vhci::device_owner &owner)
{
        PAGED_CODE();

        auto has_sid = owner.has_sid();
        auto kernel_mode = WdfRequestGetRequestorMode(request) == KernelMode;

        if (!has_sid) {
                if (kernel_mode) {
                        Trace(TRACE_LEVEL_ERROR, "SID is required for user isolation");
                        return STATUS_INVALID_PARAMETER;
                }

                auto st = get_requestor_owner(request, owner);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "get_requestor_owner %!STATUS!", st);
                        return STATUS_ACCESS_DENIED;
                }
        }

        if (!is_user_sid(owner.sid)) {
                Trace(TRACE_LEVEL_ERROR, "invalid user SID");
                return STATUS_INVALID_SID;
        }

        if (!has_sid || kernel_mode) {
                return STATUS_SUCCESS;
        }

        if (auto irp = WdfRequestWdmGetIrp(request);
            is_admin_request(irp) || is_caller_sid(irp, owner.sid)) {

                owner.session_id = libdrv::get_requestor_session_id(irp);
                return STATUS_SUCCESS;
        } else {
                Trace(TRACE_LEVEL_ERROR, "caller is not admin and SID does not match");
                return STATUS_ACCESS_DENIED;
        }
}

/*
 * @return STATUS_SUCCESS, something else is not allowed for this callback
 */
_Function_class_(IO_SESSION_NOTIFICATION_FUNCTION)
_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS NTAPI session_notification_cb(
        _In_ void *session_obj,
        _In_ void*, // io_obj
        _In_ ULONG event,
        _In_ void *context,
        _In_reads_bytes_opt_(payload_len) void*, // payload
        [[maybe_unused]] _In_ ULONG payload_len)
{
        PAGED_CODE();

        if (!(event == IoSessionEventLogoff || event == IoSessionEventTerminated)) {
                return STATUS_SUCCESS;
        }

        auto vhci_dev = static_cast<WDFDEVICE>(context);
        NT_ASSERT(vhci_dev);

        auto &vhci = *get_vhci_ctx(vhci_dev);
        if (get_flag(vhci.removing)) {
                return STATUS_SUCCESS;
        }

        IO_SESSION_STATE_INFORMATION info;
        auto st = IoGetContainerInformation(IoSessionStateInformation, session_obj, &info, sizeof(info));
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoGetContainerInformation %!STATUS!", st);
                return STATUS_SUCCESS;
        }

        vhci::device_owner owner{ .session_id = info.SessionId };
        if (!owner.has_session()) { // ignore Session 0 and invalid SessionId
                return STATUS_SUCCESS;
        }

        auto aborted = session::abort_pending_attaches(vhci_dev, owner.session_id);
        auto stopped = stop_attach_attempts(vhci, { .scope = cancel_scope::session_logoff, .owner = &owner });

        Trace(TRACE_LEVEL_INFORMATION,
              "session %lu, event %lu, aborted %d pending and stopped %d attach attempt(s)",
              owner.session_id, event, aborted, stopped);

        async_detach_and_delete_all(vhci_dev, { .owner = &owner, .session_logoff = true });
        return STATUS_SUCCESS;
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::session::is_admin_request(_In_ WDFREQUEST request)
{
        PAGED_CODE();
        auto irp = WdfRequestWdmGetIrp(request);
        return libdrv::is_admin_request(irp);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::session::init_requestor_isolation(
        _In_ WDFREQUEST request, _Inout_ vhci::isolation_data &iso)
{
        PAGED_CODE();
        using vhci::isolation;

        if (iso.mode != isolation::user && iso.owner.has_sid()) {
                Trace(TRACE_LEVEL_ERROR, "SID specified without user isolation");
                return STATUS_INVALID_PARAMETER;
        }

        switch (iso.mode) {
        case isolation::none:
                iso.owner = {};
                return STATUS_SUCCESS;
        case isolation::session:
                return init_session_isolation(request, iso.owner);
        case isolation::user:
                return init_user_isolation(request, iso.owner);
        }

        return STATUS_INVALID_PARAMETER;
}

/*
 * Resolves caller ownership and privilege.
 * For administrators (including KernelMode callers), only the session ID is recorded;
 * extracting a User SID is unnecessary because administrators bypass user isolation
 * restrictions, and would fail with STATUS_NO_TOKEN for KernelMode threads lacking tokens.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::session::get_caller_owner(
        _In_ WDFREQUEST request, _Out_ bool &is_admin, _Out_ vhci::device_owner &owner)
{
        PAGED_CODE();

        is_admin = is_admin_request(request);
        owner = {};

        if (is_admin && WdfRequestGetRequestorMode(request) == KernelMode) {
                owner.session_id = get_requestor_session_id(request);
                return STATUS_SUCCESS;
        }

        auto st = get_requestor_owner(request, owner);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "get_requestor_owner %!STATUS!", st);
        }
        return st;
}

/*
 * Evaluation order does not matter: session and user isolation modes are
 * mutually exclusive based on config.iso.mode, so checking session isolation
 * first cannot bypass user isolation.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::session::is_owner(_In_ const device_ctx &dev, _In_ const vhci::device_owner &owner)
{
        PAGED_CODE();

        if (dev.is_session_isolated()) {
                if (dev.owner().session_id != owner.session_id) {
                        return false;
                }
                auto &user_sid = dev.attributes().caller.user_sid;
                return owner.has_sid() && is_valid(user_sid) ? owner.sid == user_sid : true;
        }

        if (dev.is_user_isolated()) {
                return dev.owner().sid == owner.sid;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::session::is_session_owner(_In_ const device_ctx &dev, _In_ const vhci::device_owner &owner)
{
        PAGED_CODE();
        return dev.is_session_isolated() && dev.owner().session_id == owner.session_id;
}

/*
 * Evaluation order does not matter: session and user isolation modes are
 * mutually exclusive based on config.iso.mode, so checking session isolation
 * first cannot bypass user isolation.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::session::is_access_denied(_In_ const device_ctx &dev, _In_ const vhci::device_owner &owner)
{
        PAGED_CODE();

        if (dev.is_session_isolated()) {
                if (dev.owner().session_id != owner.session_id) {
                        return true;
                }
                auto &user_sid = dev.attributes().caller.user_sid;
                return is_valid(user_sid) && user_sid != owner.sid;
        }

        if (dev.is_user_isolated()) {
                return dev.owner().sid != owner.sid;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::session::is_access_denied(_In_ const device_ctx &dev, _In_ const fileobject_ctx &fobj)
{
        PAGED_CODE();
        NT_ASSERT(!fobj.is_admin);
        return is_access_denied(dev, fobj.owner);
}

/*
 * Evaluation order matters: User SID takes precedence over Session ID.
 * User-isolated owners possess both a Session ID and a User SID; checking
 * has_session() first would match on session ID and bypass SID verification.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::session::is_access_denied(
        _In_ const device_attributes &attr, _In_ const fileobject_ctx &fobj)
{
        PAGED_CODE();

        NT_ASSERT(!fobj.is_admin);
        auto &owner = attr.config.iso.owner;

        if (owner.has_sid()) {
                return owner.sid != fobj.owner.sid;
        }

        if (owner.has_session()) {
                if (owner.session_id != fobj.owner.session_id) {
                        return true;
                }
                auto &user_sid = attr.caller.user_sid;
                return is_valid(user_sid) && user_sid != fobj.owner.sid;
        }

        return false;
}

/*
 * Evaluation order does not affect logical correctness (both session ID and
 * User SID must match to grant access), but checking session ID first allows
 * cross-session requests to short-circuit quickly before the more expensive
 * token query and SID comparison.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::session::is_access_denied(_In_ const fileobject_ctx &fobj, _In_ WDFREQUEST request)
{
        PAGED_CODE();
        auto irp = WdfRequestWdmGetIrp(request);

        if (fobj.is_admin && !libdrv::is_admin_request(irp)) {
                return true;
        }

        if (fobj.owner.session_id != get_requestor_session_id(irp)) {
                return true;
        }

        if (fobj.owner.has_sid()) {
                return !is_caller_sid(irp, fobj.owner.sid);
        }

        return false;
}

/*
 * attr.config.iso is mandatory for USB device isolation; caller.user_sid is also
 * captured for user-mode isolation::none attaches (per-user port quota accounting)
 * and caller.logon_sid is stored for volume DACL hardening (logon SIDs may be absent
 * and empty SIDs are handled by volume isolation).
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::session::init_requestor_isolation(
        _In_ WDFREQUEST request, _Inout_ device_attributes &attr)
{
        PAGED_CODE();

        auto st = init_requestor_isolation(request, attr.config.iso);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto &iso = attr.config.iso;
        auto &caller = attr.caller;

        if (WdfRequestGetRequestorMode(request) == KernelMode) {
                if (iso.mode == vhci::isolation::user && !is_valid(caller.user_sid)) {
                        caller.user_sid = iso.owner.sid;
                }
                return STATUS_SUCCESS;
        }

        caller.user_sid = {};
        caller.logon_sid = {};

        auto irp = WdfRequestWdmGetIrp(request);

        if (iso.mode == vhci::isolation::user) {
                caller.user_sid = iso.owner.sid;
                if (is_caller_sid(irp, caller.user_sid)) {
                        get_requestor_logon_sid(irp, caller.logon_sid);
                }
        } else if (iso.mode == vhci::isolation::session) {
                st = get_requestor_sid(irp, caller.user_sid);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "get_requestor_sid %!STATUS!", st);
                        return STATUS_ACCESS_DENIED;
                }
                get_requestor_logon_sid(irp, caller.logon_sid);
        } else {
                st = get_requestor_sid(irp, caller.user_sid);
                if (!NT_SUCCESS(st) && !caller.is_admin) {
                        Trace(TRACE_LEVEL_ERROR, "get_requestor_sid %!STATUS!", st);
                        return STATUS_ACCESS_DENIED;
                }
        }

        return STATUS_SUCCESS;
}

/*
 * IO_SESSION_STATE_DISCONNECT_EVENT is intentionally omitted so session-isolated
 * devices survive temporary disconnects (e.g., RDP disconnects and Fast User Switching).
 * Cleanup runs only when the session ends (logoff or termination) and its SessionId
 * may be recycled by Windows.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::session::register_session_notification(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, vhci_session_ctx);

        vhci_session_ctx *ctx{};
        auto st = WdfObjectAllocateContext(vhci, &attr, reinterpret_cast<PVOID*>(&ctx));
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfObjectAllocateContext %!STATUS!", st);
                return st;
        }

        InitializeListHead(&ctx->pending_attaches);

        WDF_OBJECT_ATTRIBUTES lock_attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&lock_attr);
        lock_attr.ParentObject = vhci;

        st = WdfSpinLockCreate(&lock_attr, &ctx->lock);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfSpinLockCreate %!STATUS!", st);
                return st;
        }

        IO_SESSION_STATE_NOTIFICATION note {
                .Size = sizeof(note),
                .IoObject = WdfDeviceWdmGetDeviceObject(vhci),
                .EventMask = IO_SESSION_STATE_LOGOFF_EVENT | IO_SESSION_STATE_TERMINATION_EVENT,
                .Context = vhci,
        };

        st = IoRegisterContainerNotification(
                        IoSessionStateNotification,
                        reinterpret_cast<PIO_CONTAINER_NOTIFICATION_FUNCTION>(session_notification_cb),
                        &note, sizeof(note), &ctx->session_notification);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoRegisterContainerNotification %!STATUS!", st);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::session::unregister_session_notification(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        auto ctx = get_vhci_session_ctx(vhci);
        if (!ctx) {
                return;
        }

        if (auto &p = ctx->session_notification) {
                IoUnregisterContainerNotification(p);
                p = nullptr;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::session::is_filter_attached(_In_ WDFDEVICE vhci)
{
        auto ctx = get_vhci_session_ctx(vhci);
        return ctx && get_flag(ctx->filter_attached);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::session::start_isolated_persistent_devices(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        auto ctx = get_vhci_session_ctx(vhci);
        if (ctx && get_flag(ctx->filter_attached) && !set_flag(ctx->isolated_persistent_started)) {
                plugin_persistent_devices(vhci, persistent_filter::isolated_only);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::session::register_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext)
{
        if (ext.attr.config.iso.mode != vhci::isolation::session) {
                return;
        }

        auto ctx = get_vhci_session_ctx(vhci);
        if (!(ctx && ctx->lock)) {
                return;
        }

        wdf::spinlock lck(ctx->lock);
        if (IsListEmpty(&ext.attach_entry)) {
                InsertTailList(&ctx->pending_attaches, &ext.attach_entry);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::session::unregister_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext)
{
        auto ctx = get_vhci_session_ctx(vhci);
        if (!(ctx && ctx->lock)) {
                return;
        }

        wdf::spinlock lck(ctx->lock);
        ext.abort_event = nullptr;
        if (!IsListEmpty(&ext.attach_entry)) {
                RemoveEntryList(&ext.attach_entry);
                InitializeListHead(&ext.attach_entry);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::session::set_pending_attach_abort_event(
        _In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext, _In_opt_ KEVENT *event)
{
        auto ctx = get_vhci_session_ctx(vhci);
        if (!(ctx && ctx->lock)) {
                return !get_flag(ext.session_aborted);
        }

        wdf::spinlock lck(ctx->lock);
        if (event && get_flag(ext.session_aborted)) {
                return false;
        }

        ext.abort_event = event;
        return !get_flag(ext.session_aborted);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int usbip::session::abort_pending_attaches(_In_ WDFDEVICE vhci, _In_ ULONG session_id)
{
        auto ctx = get_vhci_session_ctx(vhci);
        if (!(ctx && ctx->lock)) {
                return 0;
        }

        int cnt = 0;
        wdf::spinlock lck(ctx->lock);

        for (auto e = ctx->pending_attaches.Flink; e != &ctx->pending_attaches; e = e->Flink) {
                auto &ext = *CONTAINING_RECORD(e, device_ctx_ext, attach_entry);
                auto &iso = ext.attr.config.iso;
                if (iso.mode == vhci::isolation::session && iso.owner.session_id == session_id) {
                        set_flag(ext.session_aborted);
                        if (ext.abort_event) {
                                KeSetEvent(ext.abort_event, IO_NO_INCREMENT, false);
                        }
                        ++cnt;
                }
        }

        return cnt;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::session::on_filter_state_changed(_In_ WDFDEVICE vhci, _In_ bool attached)
{
        PAGED_CODE();

        auto &vctx = *get_vhci_ctx(vhci);
        if (auto ctx = get_vhci_session_ctx(vhci)) {
                InterlockedExchange(&ctx->filter_attached, attached);
        }

        Trace(TRACE_LEVEL_INFORMATION, "hub filter %s", attached ? "registered" : "unregistered");

        if (attached) {
                if (!get_flag(vctx.removing)) {
                        start_isolated_persistent_devices(vhci);
                }
        } else if (!get_flag(vctx.removing) && vhci::has_isolated_device(vhci)) {
                Trace(TRACE_LEVEL_ERROR, "hub filter unregistered while isolated devices active; detaching");
                async_detach_and_delete_all(vhci, { .isolated_only = true });
        }
}
