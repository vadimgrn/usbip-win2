/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 *
 * @see https://github.com/desowin/usbpcap/tree/master/USBPcapDriver
 */

#include "driver.h"
#include "trace.h"
#include "driver.tmh"

#include "irp.h"
#include "pnp.h"
#include "int_dev_ctrl.h"
#include "query_interface.h"

#include <libdrv/dbgcommon.h>
#include <libdrv/security.h>
#include <libdrv/remove_lock.h>
#include <libdrv/wdm_cpp.h>

#include <usbioctl.h>

using namespace usbip;
using namespace libdrv;

namespace
{

_Function_class_(DRIVER_UNLOAD)
_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED void driver_unload(_In_ DRIVER_OBJECT *drvobj)
{
        PAGED_CODE();
        Trace(TRACE_LEVEL_INFORMATION, "%04x", ptr04x(drvobj));
        query_interface_cleanup();
        WPP_CLEANUP(drvobj);
}

_Function_class_(IO_COMPLETION_ROUTINE)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS irp_complete(
        _In_ DEVICE_OBJECT*, _In_ IRP *irp, _In_reads_opt_(_Inexpressible_("varies")) void *context)
{
        auto fltr = static_cast<filter_ext*>(context);
        remove_lock_guard{fltr->remove_lock, adopt_lock, irp};

        if (irp->PendingReturned) {
                IoMarkIrpPending(irp);
        }

        return ContinueCompletion;
}

_Function_class_(DRIVER_DISPATCH)
_Dispatch_type_(IRP_MJ_OTHER)
_IRQL_requires_max_(DISPATCH_LEVEL)
_IRQL_requires_same_
NTSTATUS dispatch_lower(_In_ DEVICE_OBJECT *devobj, _Inout_ IRP *irp)
{
        auto &fltr = *get_filter_ext(devobj);

        remove_lock_guard lck(fltr.remove_lock, irp);
        if (!lck) {
                auto st = lck.status();
                Trace(TRACE_LEVEL_ERROR, "Acquire remove lock %!STATUS!", st);
                return CompleteRequest(irp, st);
        }

        IoCopyCurrentIrpStackLocationToNext(irp);
        IoSetCompletionRoutine(irp, irp_complete, &fltr, true, true, true);

        lck.clear();
        return IoCallDriver(fltr.target, irp);
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED auto is_user_access_allowed(_In_ const vhci::device_owner &owner, _In_opt_ const sid_blob *caller_sid)
{
        PAGED_CODE();
        return caller_sid && (is_service_sid(*caller_sid) || (owner.has_sid() && owner.sid == *caller_sid));
}

/*
 * KernelMode callers are already allowed by create()/device_control() before access checks run,
 * so this only evaluates UserMode requests. Unlike session::system (Session 0 services),
 * session::invalid is not allowed here because it indicates session resolution failed and
 * must fail closed. Session 0 callers are permitted only if their token is a built-in service SID.
 */
_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED auto is_session_access_allowed(
        _In_ const vhci::device_owner &owner, _In_opt_ const sid_blob *caller_sid, _In_ ULONG session_id)
{
        PAGED_CODE();

        if (session_id == session::system) {
                return caller_sid && is_service_sid(*caller_sid);
        }

        if (!(owner.has_session() && owner.session_id == session_id)) {
                return false;
        }

        return owner.has_sid() && is_user_access_allowed(owner, caller_sid);
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED auto is_isolation_access_allowed(
        _In_ const vhci::isolation_data &iso, _In_opt_ const sid_blob *caller_sid, _In_ ULONG session_id)
{
        PAGED_CODE();

        switch (iso.mode) {
        using vhci::isolation;
        case isolation::none:
                return true;
        case isolation::session:
                return is_session_access_allowed(iso.owner, caller_sid, session_id);
        case isolation::user:
                return is_user_access_allowed(iso.owner, caller_sid);
        }

        Trace(TRACE_LEVEL_ERROR, "invalid mode %d", static_cast<int>(iso.mode));
        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(PASSIVE_LEVEL)
PAGED auto is_isolation_access_allowed(_In_ const vhci::isolation_data &iso, _In_ IRP *irp, _In_ ULONG session_id)
{
        PAGED_CODE();

        if (iso.mode == vhci::isolation::none) {
                return true;
        }

        sid_blob sid;
        auto st = get_requestor_sid(irp, sid);

        return is_isolation_access_allowed(iso, NT_SUCCESS(st) ? &sid : nullptr, session_id);
}

_IRQL_requires_same_
_IRQL_requires_max_(PASSIVE_LEVEL)
PAGED auto is_access_allowed(_Inout_ filter_ext &fltr, _In_ IRP *irp)
{
        PAGED_CODE();
        NT_ASSERT(!fltr.is_hub());

        auto iso = get_isolation(fltr);
        if (iso.mode == vhci::isolation::none) {
                return true;
        }

        auto session_id = get_create_requestor_session_id(irp);
        return is_isolation_access_allowed(iso, irp, session_id);
}

_IRQL_requires_same_
_IRQL_requires_max_(PASSIVE_LEVEL)
PAGED bool is_node_connection_ioctl(_In_ ULONG ioctl)
{
        PAGED_CODE();

        switch (ioctl) {
        case IOCTL_USB_GET_NODE_CONNECTION_INFORMATION:
        case IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX:
        case IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2:
        case IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION:
        case IOCTL_USB_GET_NODE_CONNECTION_DRIVERKEY_NAME:
        case IOCTL_USB_GET_NODE_CONNECTION_NAME:
        case IOCTL_USB_GET_NODE_CONNECTION_ATTRIBUTES:
        case IOCTL_USB_HUB_CYCLE_PORT:
#ifdef IOCTL_USB_GET_NODE_CONNECTION_SUPERSPEEDPLUS_INFORMATION
        case IOCTL_USB_GET_NODE_CONNECTION_SUPERSPEEDPLUS_INFORMATION:
#endif
                return true;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(PASSIVE_LEVEL)
PAGED bool is_hub_reset_allowed(_Inout_ filter_ext &hub, _In_ IRP *irp, _In_ ULONG session_id)
{
        PAGED_CODE();
        NT_ASSERT(hub.is_hub());

        sid_blob sid;
        auto st = get_requestor_sid(irp, sid);
        const sid_blob *caller_sid = NT_SUCCESS(st) ? &sid : nullptr;

        wdm::fast_mutex lck(hub.children_lock);

        for (auto e = hub.children.Flink; e != &hub.children; e = e->Flink) {
                auto child = CONTAINING_RECORD(e, filter_ext, device.sibling_entry);
                if (!is_device_present(*child)) {
                        continue;
                }
                auto iso = get_isolation(*child);
                if (!is_isolation_access_allowed(iso, caller_sid, session_id)) {
                        return false;
                }
        }

        return true;
}

_IRQL_requires_same_
_IRQL_requires_max_(PASSIVE_LEVEL)
PAGED bool is_hub_ioctl_allowed(_Inout_ filter_ext &fltr, _In_ IRP *irp)
{
        PAGED_CODE();
        NT_ASSERT(fltr.is_hub());
        NT_ASSERT(irp->RequestorMode != KernelMode);

        auto stack = IoGetCurrentIrpStackLocation(irp);
        auto &dev_ctrl = stack->Parameters.DeviceIoControl;

        if (dev_ctrl.IoControlCode == IOCTL_USB_RESET_HUB) {
                auto session_id = get_requestor_session_id(irp);
                return is_hub_reset_allowed(fltr, irp, session_id);
        }

        if (!is_node_connection_ioctl(dev_ctrl.IoControlCode)) {
                return true;
        }

        if (!(irp->AssociatedIrp.SystemBuffer && dev_ctrl.InputBufferLength >= sizeof(ULONG))) {
                return true; // let usbhub3 validate malformed input
        }

        auto port = *static_cast<const ULONG*>(irp->AssociatedIrp.SystemBuffer);
        if (!(port && port <= MAX_HUB_PORTS)) {
                return true; // invalid port number, let usbhub3 reject it
        }

        vhci::isolation_data iso;
        if (!get_hub_port_isolation(fltr, port, iso)) {
                auto st = query_port_isolation(fltr, static_cast<int>(port), nullptr, iso);
                if (st == STATUS_DEVICE_NOT_CONNECTED || st == STATUS_INVALID_PARAMETER) {
                        return true; // unoccupied or invalid port, let usbhub3 handle it
                }
                if (!NT_SUCCESS(st)) {
                        return false; // fail closed if isolation state cannot be queried
                }
        }

        if (iso.mode == vhci::isolation::none) {
                return true;
        }

        auto session_id = get_requestor_session_id(irp);
        return is_isolation_access_allowed(iso, irp, session_id);
}

_Function_class_(DRIVER_DISPATCH)
_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)
_IRQL_requires_max_(DISPATCH_LEVEL)
_IRQL_requires_same_
NTSTATUS device_control(_In_ DEVICE_OBJECT *devobj, _Inout_ IRP *irp)
{
        auto &fltr = *get_filter_ext(devobj);

        remove_lock_guard lck(fltr.remove_lock, irp);
        if (!lck) {
                auto st = lck.status();
                Trace(TRACE_LEVEL_ERROR, "Acquire remove lock %!STATUS!", st);
                return CompleteRequest(irp, st);
        }

        if (fltr.is_hub() && irp->RequestorMode != KernelMode &&
            (KeGetCurrentIrql() != PASSIVE_LEVEL || !is_hub_ioctl_allowed(fltr, irp))) {
                Trace(TRACE_LEVEL_WARNING, "hub %04x, ioctl access denied", ptr04x(devobj));
                return CompleteRequest(irp, STATUS_ACCESS_DENIED);
        }

        IoCopyCurrentIrpStackLocationToNext(irp);
        IoSetCompletionRoutine(irp, irp_complete, &fltr, true, true, true);

        lck.clear();
        return IoCallDriver(fltr.target, irp);
}

/*
 * The operating system sends an IRP_MJ_CREATE request to open a handle to a file object or device object.
 * Acquire the remove lock around forwarding so a kernel-mode reference racing with IRP_MN_REMOVE_DEVICE
 * cannot observe a cleared fltr.target.
 */
_Function_class_(DRIVER_DISPATCH)
_Dispatch_type_(IRP_MJ_CREATE)
_IRQL_requires_same_
_IRQL_requires_max_(PASSIVE_LEVEL)
PAGED NTSTATUS create(_In_ DEVICE_OBJECT *devobj, _In_ IRP *irp)
{
        PAGED_CODE();

        auto &fltr = *get_filter_ext(devobj);

        remove_lock_guard lck(fltr.remove_lock, irp);
        if (!lck) {
                auto st = lck.status();
                Trace(TRACE_LEVEL_ERROR, "Acquire remove lock %!STATUS!", st);
                return CompleteRequest(irp, st);
        }

        if (fltr.is_hub() || irp->RequestorMode == KernelMode || is_access_allowed(fltr, irp)) {
                return ForwardIrp(fltr, irp);
        }

        Trace(TRACE_LEVEL_WARNING, "dev %04x, access denied", ptr04x(devobj));
        return CompleteRequest(irp, STATUS_ACCESS_DENIED);
}

} // namespace


_Function_class_(DRIVER_INITIALIZE)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
CS_INIT EXTERN_C NTSTATUS DriverEntry(_In_ DRIVER_OBJECT *drvobj, _In_ UNICODE_STRING *RegistryPath)
{
        ExInitializeDriverRuntime(0); // @see ExAllocatePool2

        WPP_INIT_TRACING(drvobj, RegistryPath);
        Trace(TRACE_LEVEL_INFORMATION, "%04x, '%!USTR!'", ptr04x(drvobj), RegistryPath);

        query_interface_init();

        drvobj->DriverUnload = driver_unload;
        drvobj->DriverExtension->AddDevice = add_device;

        for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i) {
                drvobj->MajorFunction[i] = dispatch_lower;
        }

        drvobj->MajorFunction[IRP_MJ_CREATE] = create;
        drvobj->MajorFunction[IRP_MJ_DEVICE_CONTROL] = device_control;
        drvobj->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = int_dev_ctrl;
        drvobj->MajorFunction[IRP_MJ_PNP] = pnp;

        return STATUS_SUCCESS;
}
