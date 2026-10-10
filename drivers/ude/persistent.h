/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/codeseg.h>
#include <libdrv/wdf_cpp.h>

#include <usbip/consts.h>

namespace usbip
{

using wdf::registry;
using wdf::object_delete;

struct vhci_ctx;
struct sid_blob;
struct device_attributes;

namespace vhci
{
        struct device_owner;
        struct isolation_data;
        struct imported_device_location;
}

enum class cancel_scope { all, user_access, session_logoff, exact_mode };
enum class persistent_filter { all, non_isolated_only, isolated_only };

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS open(_Inout_ registry &key, _In_ DRIVER_REGKEY_TYPE type, _In_ ACCESS_MASK access = KEY_QUERY_VALUE);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS fill_location(_Inout_ vhci::imported_device_location &r, _In_ const device_attributes &attr);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS validate_persistent_devices(
        _In_reads_bytes_opt_(bytes) const wchar_t *buf, _In_ size_t bytes, _In_ ULONG max_devices);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS hash_location(_Inout_ ULONG &hash, _In_ const device_attributes &r);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
object_delete create_request(_In_ WDFIOTARGET target, _In_ WDF_OBJECT_ATTRIBUTES &attr);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void plugin_persistent_devices(_In_ WDFDEVICE vhci, _In_ persistent_filter filter = persistent_filter::all);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void start_attach_attempts(
        _In_ WDFDEVICE vhci, _Inout_ vhci_ctx &vctx, _In_ const device_attributes &attr, _In_ bool delayed = false);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int stop_attach_attempts(
        _Inout_ vhci_ctx &vhci, _In_ ULONG location_hash,
        _In_opt_ const vhci::isolation_data *filter = nullptr,
        _In_ cancel_scope scope = cancel_scope::all);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int stop_attach_attempts(
        _Inout_ vhci_ctx &vhci, _In_ ULONG location_hash,
        _In_opt_ const vhci::device_owner *owner,
        _In_ cancel_scope scope = cancel_scope::user_access);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS filter_persistent_devices(
        _In_reads_bytes_opt_(in_bytes) const wchar_t *in_buf, _In_ size_t in_bytes,
        _In_ const sid_blob &caller_sid,
        _Out_writes_bytes_to_(out_bytes, *written) wchar_t *out_buf, _In_ size_t out_bytes,
        _Out_ size_t *written);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool can_reattach(_In_ WDFDEVICE vhci, _In_ ULONG location_hash, _In_ NTSTATUS status);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS validate_serial_number(_In_ const char (&serial)[SERIAL_BUFSZ]);

constexpr auto get_next_delay(unsigned int delay, unsigned int max_delay)
{
        NT_ASSERT(delay && delay <= max_delay);

        if (delay != max_delay) {
                auto next = 3ULL*delay/2;
                delay = next < max_delay ? static_cast<unsigned int>(next) : max_delay;
        }

        return delay;
}

} // namespace usbip
