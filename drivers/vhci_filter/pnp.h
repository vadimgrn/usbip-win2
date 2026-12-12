/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/codeseg.h>
#include <wdm.h>

namespace usbip
{

_Function_class_(DRIVER_DISPATCH)
_Dispatch_type_(IRP_MJ_PNP)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS pnp(_In_ DEVICE_OBJECT *devobj, _Inout_ IRP *irp);

} // namespace usbip
