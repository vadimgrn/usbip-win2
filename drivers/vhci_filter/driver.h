/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/codeseg.h>
#include <libdrv/unique_ptr.h>

namespace usbip
{

using unique_ptr = libdrv::unique_ptr_t<'FHCV'>;

enum class fido_role { vhci, hub_pdo };

struct filter_ext
{
        DEVICE_OBJECT *self;
        DEVICE_OBJECT *target;
        IO_REMOVE_LOCK remove_lock;
        fido_role role;
};

inline auto get_filter_ext(_In_ DEVICE_OBJECT *devobj)
{
        NT_ASSERT(devobj);
        return static_cast<filter_ext*>(devobj->DeviceExtension);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS create_fido(_In_ DRIVER_OBJECT *drvobj, _In_ DEVICE_OBJECT *pdo, _In_ fido_role role);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void destroy_fido(_Inout_ filter_ext &fltr);

} // namespace usbip
