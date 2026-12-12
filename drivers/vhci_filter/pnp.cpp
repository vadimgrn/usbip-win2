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
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void query_bus_relations(_In_ DRIVER_OBJECT *drvobj, _Inout_ DEVICE_RELATIONS &r)
{
        PAGED_CODE();
        ULONG out_cnt{};

        for (ULONG i = 0; i < r.Count; ++i) {
                auto pdo = r.Objects[i];

                switch (NTSTATUS st; get_attach_state(drvobj, pdo)) {
                case attach_state::bare:
                        st = create_fido(drvobj, pdo, fido_role::hub_pdo);
                        if (!NT_SUCCESS(st)) {
                                Trace(TRACE_LEVEL_ERROR, "PDO %04x, create_fido(hub_pdo) %!STATUS!", ptr04x(pdo), st);
                                ObDereferenceObject(pdo);
                        } else {
                                r.Objects[out_cnt++] = pdo;
                        }
                        break;
                case attach_state::attached:
                case attach_state::other_attached:
                        r.Objects[out_cnt++] = pdo;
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
                if (auto r = reinterpret_cast<DEVICE_RELATIONS*>(irp->IoStatus.Information)) {
                        query_bus_relations(fltr.self->DriverObject, *r);
                }
        }

        CompleteRequest(irp);
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool should_prepend_hwid(
        _In_z_ const wchar_t *orig, _In_ const UNICODE_STRING &custom_us, _Out_ size_t &orig_cch)
{
        PAGED_CODE();

        orig_cch = 0;
        bool has_roothub{};

        constexpr size_t max_multi_sz_cch = 4096;
        DECLARE_CONST_UNICODE_STRING(roothub_us, L"USB\\ROOT_HUB30");

        for (auto p = orig; *p; ) {

                size_t cch{};
                auto st = RtlStringCchLengthW(p, max_multi_sz_cch - orig_cch, &cch);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "Malformed BusQueryHardwareIDs REG_MULTI_SZ %!STATUS!", st);
                        return false;
                }
                auto cb = static_cast<USHORT>(cch*sizeof(*p));

                UNICODE_STRING cur {
                        .Length = cb,
                        .MaximumLength = cb,
                        .Buffer = const_cast<wchar_t*>(p)
                };

                if (RtlEqualUnicodeString(&cur, &custom_us, true)) {
                        return false;
                } else if (RtlEqualUnicodeString(&cur, &roothub_us, true)) {
                        has_roothub = true;
                }

                auto step = cch + 1;
                orig_cch += step;

                if (orig_cch >= max_multi_sz_cch) {
                        Trace(TRACE_LEVEL_ERROR, "BusQueryHardwareIDs exceeds %Iu chars without terminator", max_multi_sz_cch);
                        return false;
                }

                p += step;
        }

        ++orig_cch; // final extra L'\0' terminator of REG_MULTI_SZ
        return has_roothub;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS prepend_hardware_id(_Inout_ IRP &irp)
{
        PAGED_CODE();

        auto orig = reinterpret_cast<const wchar_t*>(irp.IoStatus.Information);
        if (!(orig && *orig)) {
                return STATUS_SUCCESS;
        }

        DECLARE_CONST_UNICODE_STRING(custom_us, L"USB\\ROOT_HUB30&USBIP_WIN2");

        size_t orig_cch{};
        if (!should_prepend_hwid(orig, custom_us, orig_cch)) {
                return STATUS_SUCCESS;
        }

        pool_ptr<wchar_t> old_buf(const_cast<wchar_t*>(orig)); // free it anyway

        auto custom_cb = custom_us.Length + sizeof(*custom_us.Buffer);
        auto orig_cb = orig_cch*sizeof(*orig);

        unique_ptr buf(PagedPool, custom_cb + orig_cb);
        if (!buf) {
                Trace(TRACE_LEVEL_ERROR, "Cannot allocate %Iu bytes for BusQueryHardwareIDs", custom_cb + orig_cb);
                auto st = STATUS_INSUFFICIENT_RESOURCES;
                irp.IoStatus.Information = 0;
                irp.IoStatus.Status = st;
                return st;
        }

        auto dst = buf.get<char>();
        RtlCopyMemory(dst, custom_us.Buffer, custom_cb);
        RtlCopyMemory(dst + custom_cb, orig, orig_cb);

        irp.IoStatus.Information = reinterpret_cast<ULONG_PTR>(buf.release());
        Trace(TRACE_LEVEL_INFORMATION, "Prepended '%!USTR!' to virtual root hub HardwareIDs", &custom_us);

        return STATUS_SUCCESS;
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

        CompleteRequest(irp);
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto remove_device(_Inout_ filter_ext &fltr, _Inout_ IRP *irp, _Inout_ remove_lock_guard &lck)
{
        PAGED_CODE();
        Trace(TRACE_LEVEL_INFORMATION, "%04x, role %d", ptr04x(fltr.self), static_cast<int>(fltr.role));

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
        case IRP_MN_REMOVE_DEVICE:
                return remove_device(fltr, irp, lck);
        case IRP_MN_QUERY_DEVICE_RELATIONS:
                if (fltr.role == fido_role::vhci && params.QueryDeviceRelations.Type == BusRelations) {
                        return query_bus_relations(fltr, irp);
                }
                break;
        case IRP_MN_QUERY_ID:
                if (fltr.role == fido_role::hub_pdo && params.QueryId.IdType == BusQueryHardwareIDs) {
                        return query_hardware_ids(fltr, irp);
                }
                break;
        }

        return ForwardIrp(fltr.target, irp);
}
