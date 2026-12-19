/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/ioctl.h>
#include <usbip/vhci.h>

namespace usbip
{

/*
 * Caller security context captured at attach time for volume DACL hardening
 * (libdrv::set_volume_dacl), session-isolation checks, and per-user port quotas.
 *
 * - user_sid: User Account SID (TokenUser, S-1-5-21-...).
 *   In isolation::user mode this equals config.iso.owner.sid.
 *   In isolation::session mode config.iso.owner.sid must remain empty
 *   (owner.has_sid() == false), so the attaching caller's User SID is stored here.
 *   Also recorded for user-mode isolation::none attaches for per-user port quota accounting.
 * - logon_sid: Logon Session SID (TokenGroups SE_GROUP_LOGON_ID, S-1-5-5-X-Y)
 *   of the attaching user-mode caller (in isolation::user, set only when the
 *   caller matches user_sid).
 * - is_admin: true if the attaching caller had administrative privileges (or KernelMode).
 */
struct caller_security
{
        sid_blob user_sid;
        sid_blob logon_sid;
        bool is_admin;
};

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto has_urb(_In_ WDFREQUEST request)
{
        auto irp = WdfRequestWdmGetIrp(request);
        return libdrv::has_urb(irp);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto try_get_urb(_In_ WDFREQUEST request)
{
        auto irp = WdfRequestWdmGetIrp(request);
        return libdrv::has_urb(irp) ? libdrv::urb_from_irp(irp) : nullptr;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto& get_urb(_In_ WDFREQUEST request)
{
        auto irp = WdfRequestWdmGetIrp(request);
        NT_ASSERT(libdrv::has_urb(irp));
        return *libdrv::urb_from_irp(irp);
}

} // namespace usbip


namespace usbip::vhci::ioctl
{

/*
 * Kernel-only extension for self-sent reattach requests (target_self, KernelMode).
 * Preserves the original attaching caller's SIDs across reconnects when the
 * IOCTL arrives in KernelMode with no user-mode token (needed for session
 * isolation and per-user quota/DACL tracking, where config.iso.owner.sid is empty).
 */
struct plugin_hardware_ex : plugin_hardware
{
        caller_security caller;
};

/*
 * Kernel-only extension for self-sent async detach requests (target_self, KernelMode).
 * When has_owner is true (e.g. session logoff cleanup), scopes detach to devices
 * matching owner; when false, detaches with administrative scope.
 */
struct plugout_hardware_ex : plugout_hardware
{
        device_owner owner;
        ULONG source_id;
        bool has_owner;
        bool session_logoff;
        bool isolated_only;
};

} // namespace usbip::vhci::ioctl

