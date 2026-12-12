/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "driver.h"
#include "trace.h"
#include "driver.tmh"

#include "pnp.h"

#include <libdrv/irp.h>
#include <libdrv/dbgcommon.h>
#include <libdrv/remove_lock.h>

using namespace usbip;
using namespace libdrv;

namespace
{

_Function_class_(DRIVER_UNLOAD)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void driver_unload(_In_ DRIVER_OBJECT *drvobj)
{
        PAGED_CODE();
        Trace(TRACE_LEVEL_INFORMATION, "%04x", ptr04x(drvobj));
        WPP_CLEANUP(drvobj);
}

/*
 * Forward all non-PnP IRPs without attaching a completion routine.
 * usbip2_ude holds IRP_MJ_READ and async PLUGIN_HARDWARE pending indefinitely,
 * so holding remove_lock in a completion routine would deadlock
 * IoReleaseRemoveLockAndWait during IRP_MN_REMOVE_DEVICE.
 */
_Function_class_(DRIVER_DISPATCH)
_Dispatch_type_(IRP_MJ_OTHER)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS dispatch_passthrough(_In_ DEVICE_OBJECT *devobj, _Inout_ IRP *irp)
{
        auto &fltr = *get_filter_ext(devobj);

        remove_lock_guard lck(fltr.remove_lock, irp);
        if (!lck) {
                auto st = lck.status();
                Trace(TRACE_LEVEL_ERROR, "Acquire remove lock %!STATUS!", st);
                return CompleteRequest(irp, st);
        }

        return ForwardIrp(fltr.target, irp);
}

_Function_class_(DRIVER_ADD_DEVICE)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS add_device(_In_ DRIVER_OBJECT *drvobj, _In_ DEVICE_OBJECT *pdo)
{
        PAGED_CODE();
        Trace(TRACE_LEVEL_INFORMATION, "drv %04x, pdo %04x", ptr04x(drvobj), ptr04x(pdo));
        return create_fido(drvobj, pdo, fido_role::vhci);
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::create_fido(_In_ DRIVER_OBJECT *drvobj, _In_ DEVICE_OBJECT *pdo, _In_ fido_role role)
{
        PAGED_CODE();

        filter_ext *fltr{};
        DEVICE_OBJECT *fido{};

        auto st = IoCreateDevice(drvobj, sizeof(*fltr), nullptr, FILE_DEVICE_UNKNOWN, 0, false, &fido);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoCreateDevice %!STATUS!", st);
                return st;
        }

        fltr = get_filter_ext(fido); // zeroed by IoCreateDevice

        fltr->self = fido;
        fltr->role = role;
        IoInitializeRemoveLock(&fltr->remove_lock, unique_ptr::pooltag, 0, 0);

        auto &target = fltr->target;

        target = IoAttachDeviceToDeviceStack(fido, pdo);
        if (!target) {
                Trace(TRACE_LEVEL_ERROR, "IoAttachDeviceToDeviceStack failed for pdo %04x", ptr04x(pdo));
                IoDeleteDevice(fido);
                return STATUS_NO_SUCH_DEVICE;
        }

        fido->DeviceType = target->DeviceType;
        fido->Characteristics = target->Characteristics;
        fido->Flags |= target->Flags & (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE | DO_POWER_INRUSH);

        Trace(TRACE_LEVEL_INFORMATION, "FiDO %04x, role %d, pdo %04x, target %04x",
                ptr04x(fido), static_cast<int>(role), ptr04x(pdo), ptr04x(target));

        fido->Flags &= ~DO_DEVICE_INITIALIZING;
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::destroy_fido(_Inout_ filter_ext &fltr)
{
        PAGED_CODE();
        Trace(TRACE_LEVEL_INFORMATION, "%04x, role %d", ptr04x(fltr.self), static_cast<int>(fltr.role));

        if (auto &target = fltr.target) {
                IoDetachDevice(target);
                target = nullptr;
        }

        IoDeleteDevice(fltr.self);
}

_Function_class_(DRIVER_INITIALIZE)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
CS_INIT EXTERN_C NTSTATUS DriverEntry(_In_ DRIVER_OBJECT *drvobj, _In_ UNICODE_STRING *RegistryPath)
{
        ExInitializeDriverRuntime(0); // @see ExAllocatePool2

        WPP_INIT_TRACING(drvobj, RegistryPath);
        Trace(TRACE_LEVEL_INFORMATION, "%04x, '%!USTR!'", ptr04x(drvobj), RegistryPath);

        drvobj->DriverUnload = driver_unload;
        drvobj->DriverExtension->AddDevice = add_device;

        for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i) {
                drvobj->MajorFunction[i] = dispatch_passthrough;
        }

        drvobj->MajorFunction[IRP_MJ_PNP] = pnp;
        return STATUS_SUCCESS;
}
