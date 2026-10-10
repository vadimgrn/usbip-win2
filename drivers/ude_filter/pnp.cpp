/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "pnp.h"
#include "trace.h"
#include "pnp.tmh"

#include "driver.h"
#include "irp.h"
#include "query_interface.h"

#include <libdrv/remove_lock.h>
#include <libdrv/unique_ptr.h>
#include <libdrv/dbgcommon.h>
#include <libdrv/ioctl.h>
#include <libdrv/security.h>

#include <usbbusif.h>
#include <wdmguid.h>

#include <minwindef.h>
#include <ks.h>

#include <strmini.h>
#include <initguid.h>
#include <usbcamdi.h>
#include <devpkey.h>

using namespace usbip;
using namespace libdrv;

namespace
{

using QueryInterface = decltype(_IO_STACK_LOCATION::Parameters.QueryInterface);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto contains(_In_ const DEVICE_RELATIONS &r, _In_ const DEVICE_OBJECT *obj)
{
        PAGED_CODE();
        NT_ASSERT(obj);

        for (ULONG i = 0; i < r.Count; ++i) {
                if (r.Objects[i] == obj) {
                        return true;
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_filterable_child(_In_ const filter_ext &fltr, _In_ const DEVICE_OBJECT *pdo)
{
        PAGED_CODE();
        NT_ASSERT(pdo);
        return fltr.is_hub() || is_filterable_child_driver(pdo->DriverObject);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool has_filterable_children(_In_ const filter_ext &fltr, _In_ const DEVICE_RELATIONS &r)
{
        PAGED_CODE();

        for (ULONG i = 0; i < r.Count; ++i) {
                if (is_filterable_child(fltr, r.Objects[i])) {
                        return true;
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_already_attached(_In_ const filter_ext &fltr, _In_ DEVICE_OBJECT *pdo)
{
        PAGED_CODE();
        return fltr.previous && contains(*fltr.previous, pdo) &&
               get_attach_state(fltr.self->DriverObject, pdo) == attach_state::attached;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_unisolated_parent(_Inout_ filter_ext &fltr)
{
        PAGED_CODE();
        return !fltr.is_hub() && get_isolation(fltr).mode == vhci::isolation::none;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool try_attach_child(_Inout_ filter_ext &fltr, _In_ DEVICE_OBJECT *pdo, _In_ bool hide_on_failure)
{
        PAGED_CODE();
        NT_ASSERT(is_filterable_child(fltr, pdo));

        switch (get_attach_state(fltr.self->DriverObject, pdo)) {
        case attach_state::attached:
                return true;
        case attach_state::other_attached:
                if (!hide_on_failure) {
                        Trace(TRACE_LEVEL_WARNING, "PDO %04x already has an unfiltered stack attached (isolation=none)", ptr04x(pdo));
                        return true;
                }
                Trace(TRACE_LEVEL_ERROR, "PDO %04x already has an unfiltered stack attached, hiding PDO", ptr04x(pdo));
                return false;
        case attach_state::bare:
                break;
        }

        TraceDbg("Creating a FiDO for PDO %04x", ptr04x(pdo));

        auto st = do_add_device(fltr.self->DriverObject, pdo, &fltr);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "Failed to add a FiDO for PDO %04x, %!STATUS!", ptr04x(pdo), st);
                return false;
        }
        return true;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void remove_unattached_children(_In_ const filter_ext &fltr, _Inout_ DEVICE_RELATIONS &r)
{
        PAGED_CODE();
        ULONG cnt{};

        for (ULONG i = 0; i < r.Count; ++i) {
                if (auto pdo = r.Objects[i];
                    !is_filterable_child(fltr, pdo) || is_already_attached(fltr, pdo)) {
                        r.Objects[cnt++] = pdo;
                } else {
                        ObDereferenceObject(pdo);
                }
        }

        r.Count = cnt;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED ULONG attach_children(
        _Inout_ filter_ext &fltr, _Inout_ DEVICE_RELATIONS &r, _Inout_ DEVICE_RELATIONS &next, _In_ bool hide_on_failure)
{
        PAGED_CODE();

        ULONG prev_cnt{};
        ULONG rel_cnt{};

        for (ULONG i = 0; i < r.Count; ++i) {
                auto pdo = next.Objects[i];

                if (!is_filterable_child(fltr, pdo)) {
                        ObDereferenceObject(pdo); // drop next's ref
                        r.Objects[rel_cnt++] = pdo;
                } else if (try_attach_child(fltr, pdo, hide_on_failure)) {
                        next.Objects[prev_cnt++] = pdo;
                        r.Objects[rel_cnt++] = pdo;
                } else {
                        ObDereferenceObject(pdo); // drop next's ref
                        if (hide_on_failure) {
                                ObDereferenceObject(pdo); // drop r's ref (fail-closed)
                        } else {
                                r.Objects[rel_cnt++] = pdo;
                        }
                }
        }

        r.Count = rel_cnt;
        return prev_cnt;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void query_bus_relations(_Inout_ filter_ext &fltr, _Inout_ DEVICE_RELATIONS &r)
{
        PAGED_CODE();
        auto &previous = fltr.previous;

        if (!has_filterable_children(fltr, r)) {
                destroy_relations(previous);
                return;
        }

        auto hide_on_failure = !is_unisolated_parent(fltr);

        auto next = clone_relations_retry(r);
        if (!next) {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, failed to allocate relations buffer for %lu PDOs, skipping FiDO attachment",
                                          ptr04x(fltr.self), r.Count);
                if (hide_on_failure) {
                        remove_unattached_children(fltr, r);
                }
                return;
        }

        auto prev_cnt = attach_children(fltr, r, *next, hide_on_failure);
        destroy_relations(previous);

        if (prev_cnt) {
                next->Count = prev_cnt;
                previous = next;
        } else {
                unique_ptr{next};
        }
}

/*
 * After forwarding IRP_MN_QUERY_DEVICE_RELATIONS(BusRelations), inspect the reported
 * child PDOs and attach FiDOs to all new filterable children across the root hub (is_hub()),
 * USB device (is_device()), and function (is_function()) tiers.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto query_bus_relations(_Inout_ filter_ext &fltr, _In_ IRP *irp)
{
        PAGED_CODE();
        auto st = ForwardIrpSynchronously(fltr, irp);

        if (!NT_SUCCESS(st)) {
                //
        } else if (auto r = reinterpret_cast<DEVICE_RELATIONS*>(irp->IoStatus.Information)) {
                query_bus_relations(fltr, *r);
        } else {
                destroy_relations(fltr.previous);
        }

        CompleteRequest(irp);
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto remove_device(_Inout_ filter_ext &fltr, _In_ IRP *irp, _In_ remove_lock_guard &lock)
{
        PAGED_CODE();
        Trace(TRACE_LEVEL_INFORMATION, "%04x", ptr04x(fltr.self));

        lock.release_and_wait(); // all allocated URBs are freed after this, USBD_HANDLE can be closed

        if (fltr.is_hub()) {
                register_hub_filter(fltr, false);
        } else {
                if (auto &h = fltr.device.usbd_handle) {
                        USBD_CloseHandle(h); // must be called before sending the IRP down the USB driver stack
                        h = nullptr;
                }
        }

        irp->IoStatus.Status = STATUS_SUCCESS;
        auto st = ForwardIrp(fltr, irp); // drivers must not fail this IRP
        destroy(fltr);
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED const char* get_guid_name(_In_ const GUID &guid)
{
        PAGED_CODE();

        static const struct {
                const GUID &guid;
                const char *name;
        } v[] = {
                {GUID_D3COLD_SUPPORT_INTERFACE, "D3COLD_SUPPORT"},
                {GUID_PNP_EXTENDED_ADDRESS_INTERFACE, "PNP_EXTENDED_ADDRESS"},
                {GUID_PNP_LOCATION_INTERFACE, "PNP_LOCATION"},
                {GUID_IOMMU_BUS_INTERFACE, "IOMMU_BUS"},
                {GUID_BUS_INTERFACE_STANDARD, "BUS_INTERFACE_STANDARD"},
                {GUID_USBCAMD_INTERFACE, "USBCAMD"},
                {USB_BUS_INTERFACE_USBC_CONFIGURATION_GUID, "USB_BUS_INTERFACE_USBC_CONFIGURATION"},
                {KSMEDIUMSETID_Standard, "KSMEDIUMSETID_Standard"},
        };

        for (auto &i: v) {
                if (guid == i.guid) {
                        return i.name;
                }
        }

        return nullptr;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void log_query_interface(
        _In_ const filter_ext &fltr, _In_ const QueryInterface &qi, _In_ NTSTATUS st)
{
        PAGED_CODE();
        auto name = get_guid_name(*qi.InterfaceType);

        if (!NT_SUCCESS(st)) {
                if (name) {
                        TraceDbg("dev %04x, %s, Size %d, Version %d, %!STATUS!",
                                 ptr04x(fltr.self), name, qi.Size, qi.Version, st);
                } else {
                        TraceDbg("dev %04x, %!GUID!, Size %d, Version %d, %!STATUS!",
                                 ptr04x(fltr.self), qi.InterfaceType, qi.Size, qi.Version, st);
                }
                return;
        }

        if (qi.Size < sizeof(*qi.Interface)) {
                if (name) {
                        TraceDbg("dev %04x, %s, Size %d, Version %d",
                                 ptr04x(fltr.self), name, qi.Size, qi.Version);
                } else {
                        TraceDbg("dev %04x, %!GUID!, Size %d, Version %d",
                                 ptr04x(fltr.self), qi.InterfaceType, qi.Size, qi.Version);
                }
                return;
        }

        if (auto &i = *qi.Interface; name) {
                TraceDbg("dev %04x, %s, Size %d, Version %d -> Size %d, Version %d",
                         ptr04x(fltr.self), name, qi.Size, qi.Version, i.Size, i.Version);
        } else {
                TraceDbg("dev %04x, %!GUID!, Size %d, Version %d -> Size %d, Version %d",
                         ptr04x(fltr.self), qi.InterfaceType, qi.Size, qi.Version, i.Size, i.Version);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto query_interface(_Inout_ filter_ext &fltr, _In_ IRP *irp, _In_ const QueryInterface &qi)
{
        PAGED_CODE();

        if (!(qi.InterfaceType && qi.Interface)) {
                return ForwardIrp(fltr, irp);
        }

        auto st = ForwardIrpSynchronously(fltr, irp);

        if (NT_SUCCESS(st) && *qi.InterfaceType == USB_BUS_INTERFACE_USBDI_GUID) {
                if (qi.Size >= sizeof(*qi.Interface)) {
                        TraceDbg("dev %04x, USB_BUS_INTERFACE_USBDI_GUID, Size %d, Version %d -> Size %d, Version %d",
                                 ptr04x(fltr.self), qi.Size, qi.Version, qi.Interface->Size, qi.Interface->Version);
                }

                usbip::query_interface(*qi.Interface, qi.Size);
        } else {
                log_query_interface(fltr, qi, st);
        }

        return CompleteRequest(irp, st);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_port_number(_In_ DEVICE_OBJECT *pdo, _Out_ ULONG &port)
{
        PAGED_CODE();
        port = 0;

        ULONG req_sz;
        DEVPROPTYPE type;
        auto st = IoGetDevicePropertyData(pdo, &DEVPKEY_Device_Address,
                        LOCALE_NEUTRAL, 0, sizeof(port), &port, &req_sz, &type);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoGetDevicePropertyData(Device_Address) %!STATUS!", st);
                return st;
        }

        NT_ASSERT(req_sz == sizeof(port));
        NT_ASSERT(type == DEVPROP_TYPE_UINT32);

        if (!port) {
                Trace(TRACE_LEVEL_ERROR, "IoGetDevicePropertyData(Device_Address) port 0");
                return STATUS_DEVICE_CONFIGURATION_ERROR;
        }

        return STATUS_SUCCESS;
}

/*
 * Only stamp DEVPKEY_Device_SessionId for session-isolated devices in interactive sessions.
 * User-isolated devices must not be bound to a specific session ID so that their ownership
 * persists across RDS session reconnects and Fast User Switching.
 * session::system is excluded because it is a non-interactive service session.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto stamp_session_id(
        _In_ DEVICE_OBJECT *pdo, _In_ ULONG port, _In_ const vhci::isolation_data &iso)
{
        PAGED_CODE();
        NT_ASSERT(iso.mode == vhci::isolation::session);

        auto &owner = iso.owner;
        auto session_id = owner.session_id;

        if (!owner.has_session()) {
                Trace(TRACE_LEVEL_ERROR, "PDO %04x, port %lu, session-isolated device without a valid session (%lu)",
                                          ptr04x(pdo), port, session_id);

                return STATUS_DEVICE_CONFIGURATION_ERROR;
        }

        auto st = IoSetDevicePropertyData(pdo, &DEVPKEY_Device_SessionId, LOCALE_NEUTRAL, 0,
                                          DEVPROP_TYPE_UINT32, sizeof(session_id), &session_id);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoSetDevicePropertyData(SessionId=%lu) %!STATUS!", session_id, st);
        } else {
                Trace(TRACE_LEVEL_INFORMATION, "PDO %04x, port %lu, session %lu", ptr04x(pdo), port, session_id);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto clear_session_id(_In_ DEVICE_OBJECT *pdo, _In_ ULONG port)
{
        PAGED_CODE();

        auto st = IoSetDevicePropertyData(pdo, &DEVPKEY_Device_SessionId, LOCALE_NEUTRAL, 0,
                                          DEVPROP_TYPE_EMPTY, 0, nullptr);

        if (st == STATUS_OBJECT_NAME_NOT_FOUND) {
                return STATUS_SUCCESS;
        }

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "PDO %04x, port %lu, IoSetDevicePropertyData(SessionId, EMPTY) %!STATUS!",
                                          ptr04x(pdo), port, st);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto harden_device_dacl(
        _In_ DEVICE_OBJECT *pdo, _In_ ULONG port, _In_ const vhci::isolation_data &iso)
{
        PAGED_CODE();

        if (!iso.owner.has_sid()) {
                Trace(TRACE_LEVEL_ERROR, "PDO %04x, port %lu, missing owner SID for DACL hardening",
                                          ptr04x(pdo), port);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
        }

        auto st = set_device_dacl(pdo, iso.owner.sid);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "PDO %04x, port %lu, set_device_dacl %!STATUS!",
                                          ptr04x(pdo), port, st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto init_isolation_data(
        _Inout_ filter_ext &fltr, _Out_ ULONG &port, _Out_ vhci::isolation_data &iso, _Out_ UINT64 &filter_token)
{
        PAGED_CODE();
        NT_ASSERT(!fltr.is_hub());

        port = 0;
        iso = { .mode = isolation_invalid };
        filter_token = 0;

        if (fltr.is_function()) {
                get_device_isolation(*fltr.parent, port, iso);
                return STATUS_SUCCESS;
        }

        NT_ASSERT(fltr.is_device());

        auto st = get_port_number(fltr.pdo, port);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        st = query_port_isolation(*fltr.parent, static_cast<int>(port), fltr.pdo, iso, filter_token);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "query_port_isolation(port=%lu) %!STATUS!", port, st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto do_apply_isolation(_Inout_ filter_ext &fltr)
{
        PAGED_CODE();

        ULONG port{};
        vhci::isolation_data iso{ .mode = isolation_invalid };
        UINT64 filter_token{};

        auto st = init_isolation_data(fltr, port, iso, filter_token);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        switch (iso.mode) {
        using vhci::isolation;
        case isolation::none:
                st = clear_session_id(fltr.pdo, port);
                break;
        case isolation::session:
                st = stamp_session_id(fltr.pdo, port, iso);
                if (NT_SUCCESS(st)) {
                        st = harden_device_dacl(fltr.pdo, port, iso);
                }
                break;
        case isolation::user:
                if (!is_user_sid(iso.owner.sid)) {
                        Trace(TRACE_LEVEL_ERROR, "PDO %04x, port %lu, user-isolated device without a valid owner SID",
                                                  ptr04x(fltr.pdo), port);

                        return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                st = clear_session_id(fltr.pdo, port);
                if (NT_SUCCESS(st)) {
                        st = harden_device_dacl(fltr.pdo, port, iso);
                }
                break;
        default:
                Trace(TRACE_LEVEL_ERROR, "PDO %04x, port %lu, invalid isolation mode %d",
                                          ptr04x(fltr.pdo), port, static_cast<int>(iso.mode));
                return STATUS_DEVICE_CONFIGURATION_ERROR;
        }

        if (NT_SUCCESS(st)) {
                set_device_isolation(fltr, port, iso);
                if (fltr.is_device()) {
                        set_filter_token(fltr, filter_token);
                }
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto apply_isolation(_Inout_ filter_ext &fltr)
{
        PAGED_CODE();

        auto st = do_apply_isolation(fltr);
        if (!NT_SUCCESS(st)) {
                set_device_isolation(fltr, 0, { .mode = isolation_invalid });
                if (fltr.is_device()) {
                        set_filter_token(fltr, 0);
                }
        }
        return st;
}

} // namespace


/*
 * The remove-lock exists here to solve one problem:
 * prevent `fltr` (and the device stack it points to) from being torn down
 * by `IRP_MN_REMOVE_DEVICE` while this driver is still in the middle of using it:
 *
 *  - IoAcquireRemoveLock marks "I'm actively touching `fltr` right now
 *  - IRP_MN_REMOVE_DEVICE's handler calls IoReleaseRemoveLockAndWait, which blocks until
 *    every outstanding acquirer has released — guaranteeing no thread is still reading/writing `fltr`
 *    when `destroy(fltr)` runs and frees the device object.
 *  - Without it, a PnP-triggered removal could free `fltr`/`fltr.self` while another thread
 *    (e.g. an in-flight dispatch or completion routine) is still dereferencing it — a use-after-free.
 *
 * So each dispatch routine acquires the lock before touching `fltr`, and releases it (directly,
 * or by handing it off to a completion routine via `adopt_lock`) as soon as it's done touching `fltr`
 * for that IRP — which is exactly why the fall-through case in `pnp()` is safe releasing early:
 * its last touch of `fltr` is the `IoCallDriver` call itself.
 */
_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
_Function_class_(DRIVER_DISPATCH)
_Dispatch_type_(IRP_MJ_PNP)
PAGED NTSTATUS usbip::pnp(_In_ DEVICE_OBJECT *devobj, _In_ IRP *irp)
{
        PAGED_CODE();
        auto &fltr = *get_filter_ext(devobj);

        remove_lock_guard lck(fltr.remove_lock, irp);
        if (!lck) {
                auto st = lck.status();
                Trace(TRACE_LEVEL_ERROR, "Acquire remove lock %!STATUS!", st);
                return CompleteRequest(irp, st);
        }

        switch (auto &stack = *IoGetCurrentIrpStackLocation(irp); stack.MinorFunction) {
        case IRP_MN_START_DEVICE: { // must be started after lower device objects
                auto st = ForwardIrpSynchronously(fltr, irp);
                if (NT_SUCCESS(st)) {
                        if (fltr.is_hub()) {
                                register_hub_filter(fltr, true);
                        } else {
                                st = apply_isolation(fltr);
                        }
                }
                return CompleteRequest(irp, st);
        }
        case IRP_MN_REMOVE_DEVICE:
                return remove_device(fltr, irp, lck);
        case IRP_MN_QUERY_DEVICE_RELATIONS:
                if (stack.Parameters.QueryDeviceRelations.Type == BusRelations) {
                        return query_bus_relations(fltr, irp);
                }
                break;
        case IRP_MN_QUERY_INTERFACE:
                if (fltr.is_device()) {
                        return ::query_interface(fltr, irp, stack.Parameters.QueryInterface);
                }
                break;
        }

        return ForwardIrp(fltr, irp);
}
