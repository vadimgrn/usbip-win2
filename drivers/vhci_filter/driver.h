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
        DEVICE_OBJECT *pdo;
        IO_REMOVE_LOCK remove_lock;
        filter_ext *parent; // nullptr for vhci, vhci for hub_pdo
        FAST_MUTEX children_lock;
        LIST_ENTRY children; // hub_pdo FiDOs linked via sibling_entry
        LIST_ENTRY sibling_entry; // linked into parent->children for hub_pdo
        LONG removing; // non-zero after IRP_MN_QUERY_REMOVE_DEVICE succeeds or IRP_MN_SURPRISE_REMOVAL
        LONG surprise_removed; // non-zero after IRP_MN_SURPRISE_REMOVAL
        LONG bus_present; // non-zero while hub_pdo PDO is reported in parent->BusRelations
        fido_role role;

        constexpr bool is_vhci() const { return role == fido_role::vhci; }
        constexpr bool is_hub_pdo() const { return role == fido_role::hub_pdo; }
};

inline auto get_filter_ext(_In_ DEVICE_OBJECT *devobj)
{
        NT_ASSERT(devobj);
        return static_cast<filter_ext*>(devobj->DeviceExtension);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool is_removing(_In_ const filter_ext &fltr)
{
        return InterlockedCompareExchange(const_cast<LONG*>(&fltr.removing), 0, 0) != 0;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void set_removing(_Inout_ filter_ext &fltr, _In_ bool removing)
{
        InterlockedExchange(&fltr.removing, removing ? 1 : 0);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool is_surprise_removed(_In_ const filter_ext &fltr)
{
        return InterlockedCompareExchange(const_cast<LONG*>(&fltr.surprise_removed), 0, 0) != 0;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void set_surprise_removed(_Inout_ filter_ext &fltr, _In_ bool surprise_removed)
{
        InterlockedExchange(&fltr.surprise_removed, surprise_removed ? 1 : 0);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool is_bus_present(_In_ const filter_ext &fltr)
{
        NT_ASSERT(fltr.is_hub_pdo());
        return InterlockedCompareExchange(const_cast<LONG*>(&fltr.bus_present), 0, 0) != 0;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void set_bus_present(_Inout_ filter_ext &fltr, _In_ bool present)
{
        NT_ASSERT(fltr.is_hub_pdo());
        InterlockedExchange(&fltr.bus_present, present ? 1 : 0);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS create_fido(
        _In_ DRIVER_OBJECT *drvobj,
        _In_ DEVICE_OBJECT *pdo,
        _In_ fido_role role,
        _In_opt_ filter_ext *parent = nullptr);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void destroy_fido(_Inout_ filter_ext &fltr);

} // namespace usbip
