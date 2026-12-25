/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include <ntifs.h>

#include "pnp.h"
#include "trace.h"
#include "pnp.tmh"

#include "driver.h"

#include <libdrv/irp.h>
#include <libdrv/dbgcommon.h>
#include <libdrv/handle_ptr.h>
#include <libdrv/remove_lock.h>
#include <libdrv/wdm_cpp.h>

#include <ntstrsafe.h>

using namespace usbip;
using namespace libdrv;

namespace
{

enum class attach_state { bare, attached, other_attached };

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED attach_state get_attach_state(_In_ const DRIVER_OBJECT *drvobj, _In_ DEVICE_OBJECT *pdo)
{
        PAGED_CODE();

        NT_ASSERT(drvobj);
        NT_ASSERT(pdo);

        auto top = IoGetAttachedDeviceReference(pdo);
        if (top == pdo) {
                ObDereferenceObject(top);
                return attach_state::bare;
        }

        for (auto cur = top; cur; ) {

                auto found = cur->DriverObject == drvobj;
                auto lower = found ? nullptr : IoGetLowerDeviceObject(cur);

                ObDereferenceObject(cur);

                if (found) {
                        return attach_state::attached;
                }

                cur = lower;
        }

        return attach_state::other_attached;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED bool contains(_In_ const DEVICE_RELATIONS &r, _In_ const DEVICE_OBJECT *obj)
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
PAGED void update_children_bus_presence(_Inout_ filter_ext &fltr, _In_opt_ const DEVICE_RELATIONS *r)
{
        PAGED_CODE();
        wdm::fast_mutex lck(fltr.children_lock);

        for (auto e = fltr.children.Flink; e != &fltr.children; e = e->Flink) {
                auto child = CONTAINING_RECORD(e, filter_ext, sibling_entry);
                set_bus_present(*child, r && contains(*r, child->pdo));
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void query_bus_relations(_Inout_ filter_ext &fltr, _Inout_ DEVICE_RELATIONS &r)
{
        PAGED_CODE();
        auto drvobj = fltr.self->DriverObject;
        ULONG out_cnt{};

        for (ULONG i = 0; i < r.Count; ++i) {
                auto pdo = r.Objects[i];

                switch (NTSTATUS st; get_attach_state(drvobj, pdo)) {
                case attach_state::bare:
                        st = create_fido(drvobj, pdo, fido_role::hub_pdo, &fltr);
                        if (!NT_SUCCESS(st)) {
                                Trace(TRACE_LEVEL_ERROR, "PDO %04x, create_fido(hub_pdo) %!STATUS!", ptr04x(pdo), st);
                                ObDereferenceObject(pdo);
                        } else {
                                r.Objects[out_cnt++] = pdo;
                        }
                        break;
                case attach_state::attached:
                        r.Objects[out_cnt++] = pdo;
                        break;
                case attach_state::other_attached:
                        Trace(TRACE_LEVEL_ERROR, "PDO %04x already has an unfiltered stack attached, hiding PDO",
                              ptr04x(pdo));
                        ObDereferenceObject(pdo);
                        break;
                }
        }

        r.Count = out_cnt;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto query_bus_relations(_Inout_ filter_ext &fltr, _Inout_ IRP *irp)
{
        PAGED_CODE();

        auto st = ForwardIrpSynchronously(fltr.target, irp);
        if (NT_SUCCESS(st)) {
                auto r = reinterpret_cast<DEVICE_RELATIONS*>(irp->IoStatus.Information);
                update_children_bus_presence(fltr, r);
                if (r) {
                        query_bus_relations(fltr, *r);
                }
        }

        return CompleteRequest(irp, st);
}

enum class hwid_action { skip, prepend, malformed };

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED hwid_action should_prepend_hwid(
        _In_z_ const wchar_t *orig, _In_ const UNICODE_STRING &custom_us, _Out_ size_t &orig_cch)
{
        PAGED_CODE();

        orig_cch = 0;
        size_t total{};
        bool has_roothub{};

        constexpr size_t max_multi_sz_cch = 4096;
        static_assert(max_multi_sz_cch * sizeof(wchar_t) <= MAXUSHORT);
        DECLARE_CONST_UNICODE_STRING(roothub_us, L"USB\\ROOT_HUB30");

        for (auto p = orig; *p; ) {

                size_t cch{};
                auto st = RtlStringCchLengthW(p, max_multi_sz_cch - total, &cch);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "Malformed BusQueryHardwareIDs REG_MULTI_SZ %!STATUS!", st);
                        return hwid_action::malformed;
                }
                auto cb = static_cast<USHORT>(cch*sizeof(*p));

                UNICODE_STRING cur {
                        .Length = cb,
                        .MaximumLength = cb,
                        .Buffer = const_cast<wchar_t*>(p)
                };

                if (RtlEqualUnicodeString(&cur, &custom_us, true)) {
                        return hwid_action::skip;
                } else if (RtlEqualUnicodeString(&cur, &roothub_us, true)) {
                        has_roothub = true;
                }

                auto step = cch + 1;
                total += step;

                if (total >= max_multi_sz_cch) {
                        Trace(TRACE_LEVEL_ERROR, "BusQueryHardwareIDs exceeds %Iu chars without terminator", max_multi_sz_cch);
                        return hwid_action::malformed;
                }

                p += step;
        }

        if (!has_roothub) {
                return hwid_action::skip;
        }

        orig_cch = total + 1; // final extra L'\0' terminator of REG_MULTI_SZ
        return hwid_action::prepend;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS prepend_hardware_id(_Inout_ IRP &irp)
{
        PAGED_CODE();

        auto orig = reinterpret_cast<const wchar_t*>(irp.IoStatus.Information);
        if (!(orig && *orig)) {
                return irp.IoStatus.Status;
        }

        DECLARE_CONST_UNICODE_STRING(custom_us, L"USB\\ROOT_HUB30&USBIP_WIN2");

        size_t orig_cch{};
        switch (should_prepend_hwid(orig, custom_us, orig_cch)) {
        case hwid_action::skip:
                return irp.IoStatus.Status;
        case hwid_action::malformed:
                pool_ptr<wchar_t>{const_cast<wchar_t*>(orig)};
                irp.IoStatus.Information = 0;
                return irp.IoStatus.Status = STATUS_DATA_ERROR;
        case hwid_action::prepend:
                break;
        }

        pool_ptr<wchar_t> old_buf(const_cast<wchar_t*>(orig)); // free it anyway

        auto custom_cb = custom_us.Length + sizeof(*custom_us.Buffer);
        auto orig_cb = orig_cch*sizeof(*orig);

        unique_ptr buf(PagedPool, custom_cb + orig_cb);
        if (!buf) {
                Trace(TRACE_LEVEL_ERROR, "Cannot allocate %Iu bytes for BusQueryHardwareIDs", custom_cb + orig_cb);
                irp.IoStatus.Information = 0;
                return irp.IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        }

        auto dst = buf.get<char>();
        RtlCopyMemory(dst, custom_us.Buffer, custom_cb);
        RtlCopyMemory(dst + custom_cb, orig, orig_cb);

        irp.IoStatus.Information = reinterpret_cast<ULONG_PTR>(buf.release());
        Trace(TRACE_LEVEL_INFORMATION, "Prepended '%!USTR!' to virtual root hub HardwareIDs", &custom_us);

        return irp.IoStatus.Status;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto query_hardware_ids(_Inout_ filter_ext &fltr, _Inout_ IRP *irp)
{
        PAGED_CODE();

        auto st = ForwardIrpSynchronously(fltr.target, irp);
        if (NT_SUCCESS(st)) {
                st = prepend_hardware_id(*irp);
        }

        return CompleteRequest(irp, st);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_hard_remove(_In_ const filter_ext &fltr)
{
        PAGED_CODE();

        if (fltr.is_vhci() || !is_bus_present(fltr) || is_surprise_removed(fltr)) {
                return true;
        }

        NT_ASSERT(fltr.parent);
        return is_removing(*fltr.parent);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto remove_device(_Inout_ filter_ext &fltr, _Inout_ IRP *irp, _Inout_ remove_lock_guard &lck)
{
        PAGED_CODE();
        auto hard = is_hard_remove(fltr);
        Trace(TRACE_LEVEL_INFORMATION, "%04x, role %d, hard %!bool!",
              ptr04x(fltr.self), static_cast<int>(fltr.role), hard);

        if (!hard) {
                NT_ASSERT(fltr.is_hub_pdo());
                set_removing(fltr, false);
                irp->IoStatus.Status = STATUS_SUCCESS;
                return ForwardIrp(fltr.target, irp);
        }

        lck.release_and_wait();

        irp->IoStatus.Status = STATUS_SUCCESS;
        auto st = ForwardIrp(fltr.target, irp);
        destroy_fido(fltr);
        return st;
}

} // namespace


_Function_class_(DRIVER_DISPATCH)
_Dispatch_type_(IRP_MJ_PNP)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::pnp(_In_ DEVICE_OBJECT *devobj, _Inout_ IRP *irp)
{
        PAGED_CODE();
        auto &fltr = *get_filter_ext(devobj);

        remove_lock_guard lck(fltr.remove_lock, irp);
        if (!lck) {
                auto st = lck.status();
                Trace(TRACE_LEVEL_ERROR, "Acquire remove lock %!STATUS!", st);
                return CompleteRequest(irp, st);
        }

        const auto &stack = *IoGetCurrentIrpStackLocation(irp);
        auto &params = stack.Parameters;

        switch (stack.MinorFunction) {
        case IRP_MN_START_DEVICE:
                set_removing(fltr, false);
                break;
        case IRP_MN_QUERY_REMOVE_DEVICE: {
                irp->IoStatus.Status = STATUS_SUCCESS;
                auto st = ForwardIrpSynchronously(fltr.target, irp);
                if (NT_SUCCESS(st)) {
                        set_removing(fltr, true);
                }
                return CompleteRequest(irp, st);
        }
        case IRP_MN_CANCEL_REMOVE_DEVICE:
                set_removing(fltr, false);
                irp->IoStatus.Status = STATUS_SUCCESS;
                break;
        case IRP_MN_SURPRISE_REMOVAL:
                set_removing(fltr, true);
                set_surprise_removed(fltr, true);
                irp->IoStatus.Status = STATUS_SUCCESS;
                break;
        case IRP_MN_REMOVE_DEVICE:
                return remove_device(fltr, irp, lck);
        case IRP_MN_QUERY_DEVICE_RELATIONS:
                if (fltr.is_vhci() && params.QueryDeviceRelations.Type == BusRelations) {
                        return query_bus_relations(fltr, irp);
                }
                break;
        case IRP_MN_QUERY_ID:
                if (fltr.is_hub_pdo() && params.QueryId.IdType == BusQueryHardwareIDs) {
                        return query_hardware_ids(fltr, irp);
                }
                break;
        }

        return ForwardIrp(fltr.target, irp);
}
