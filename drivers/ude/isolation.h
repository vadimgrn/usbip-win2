/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/wdf_cpp.h>

namespace usbip
{
        struct device_ctx;
        struct device_ctx_ext;
        struct fileobject_ctx;
        struct device_attributes;
}

namespace usbip::vhci
{
        struct device_owner;
        struct isolation_data;
}

namespace usbip::session
{

/*
 * Checks whether the requestor has administrative privileges (or is kernel mode).
 * Safely inspects the caller thread's impersonation token, falling back to the process primary token.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_admin_request(_In_ WDFREQUEST request);

/*
 * Validates and initializes device isolation ownership from the attach request.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS init_requestor_isolation(_In_ WDFREQUEST request, _Inout_ vhci::isolation_data &iso);

/*
 * Validates and initializes device isolation ownership and captures caller user/logon SIDs
 * for volume DACL hardening.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS init_requestor_isolation(_In_ WDFREQUEST request, _Inout_ device_attributes &attr);

/*
 * Registers session state notification to stop attach attempts and detach
 * session-isolated devices when an interactive session logs off or terminates.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS register_session_notification(_In_ WDFDEVICE vhci);

/*
 * Unregisters the session state notification.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void unregister_session_notification(_In_ WDFDEVICE vhci);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool is_filter_attached(_In_ WDFDEVICE vhci);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void start_isolated_persistent_devices(_In_ WDFDEVICE vhci);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void on_filter_state_changed(_In_ WDFDEVICE vhci, _In_ bool attached);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void register_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void unregister_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool set_pending_attach_abort_event(
        _In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext, _In_opt_ KEVENT *event);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int abort_pending_attaches(_In_ WDFDEVICE vhci, _In_ ULONG session_id);

/*
 * Resolves caller ownership and privilege.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS get_caller_owner(
        _In_ WDFREQUEST request, _Out_ bool &is_admin, _Out_ vhci::device_owner &owner);

/*
 * Checks whether the owner owns the device under its active isolation mode.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_owner(_In_ const device_ctx &dev, _In_ const vhci::device_owner &owner);

/*
 * Checks whether the device is session-isolated and belongs to the given session ID
 * (used for session logoff cleanup without touching isolation::none or isolation::user).
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_session_owner(_In_ const device_ctx &dev, _In_ const vhci::device_owner &owner);

/*
 * Checks whether the requestor is denied access to the device based on session and user isolation.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_access_denied(_In_ const device_ctx &dev, _In_ const vhci::device_owner &owner);

/*
 * Checks whether the subscriber is denied access to the device based on session and user isolation.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_access_denied(_In_ const device_ctx &dev, _In_ const fileobject_ctx &fobj);

/*
 * Checks whether the subscriber is denied access to events from the device.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_access_denied(
        _In_ const device_attributes &attr, _In_ const fileobject_ctx &fobj);

/*
 * Checks whether the requestor is denied access to read from the file object.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_access_denied(_In_ const fileobject_ctx &fobj, _In_ WDFREQUEST request);

} // namespace usbip::session

