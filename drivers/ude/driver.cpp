/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "driver.h"
#include "vhci.h"
#include "trace.h"
#include "driver.tmh"

#include "context.h"
#include "wsk_context.h"

#include <libdrv/wsk_cpp.h>

namespace
{

using namespace usbip;
using namespace libdrv;

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void cleanup(_In_ DRIVER_OBJECT *drvobj)
{
        PAGED_CODE();

        wsk::shutdown();
        delete_wsk_context_list();
        WPP_CLEANUP(drvobj);
}

_Function_class_(EVT_WDF_OBJECT_CONTEXT_CLEANUP)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void driver_cleanup(_In_ WDFOBJECT Object)
{
        PAGED_CODE();

        auto drv = static_cast<WDFDRIVER>(Object);
        Trace(TRACE_LEVEL_INFORMATION, "%04x", ptr04x(drv));

        cleanup(WdfDriverWdmGetDriverObject(drv));
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
CS_INIT auto driver_create(_In_ DRIVER_OBJECT *DriverObject, _In_ UNICODE_STRING *RegistryPath)
{
        PAGED_CODE();

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.EvtCleanupCallback = driver_cleanup;

        WDF_DRIVER_CONFIG cfg;
        WDF_DRIVER_CONFIG_INIT(&cfg, DeviceAdd);
        cfg.DriverPoolTag = unique_ptr::pooltag;

        return WdfDriverCreate(DriverObject, RegistryPath, &attr, &cfg, nullptr);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
CS_INIT auto init()
{
        PAGED_CODE();

        auto st = init_wsk_context_list();
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_CRITICAL, "ExInitializeLookasideListEx %!STATUS!", st);
                return st;
        }

        st = wsk::initialize();
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_CRITICAL, "WskRegister %!STATUS!", st);
                delete_wsk_context_list();
        }
        return st;
}

} // namespace


_Function_class_(DRIVER_INITIALIZE)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
CS_INIT EXTERN_C NTSTATUS DriverEntry(_In_ DRIVER_OBJECT *DriverObject, _In_ UNICODE_STRING *RegistryPath)
{
        ExInitializeDriverRuntime(0); // @see ExAllocatePool2

        WPP_INIT_TRACING(DriverObject, RegistryPath);
        Trace(TRACE_LEVEL_INFORMATION, "RegistryPath '%!USTR!'", RegistryPath);

        auto st = init();
        if (!NT_SUCCESS(st)) {
                WPP_CLEANUP(DriverObject);
                return st;
        }

        st = driver_create(DriverObject, RegistryPath);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_CRITICAL, "WdfDriverCreate %!STATUS!", st);
                cleanup(DriverObject);
                return st;
        }

        return STATUS_SUCCESS;
}
