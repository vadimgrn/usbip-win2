/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include <ntifs.h>

#include "security.h"
#include "handle_ptr.h"
#include "strconv.h"

#include <usbip/hex.h>
#include <usbip/vhci.h>

#include <libusbip/generic_handle_ex.h>

using namespace usbip;

namespace
{

/*
 * Both local/AD domain user SIDs (S-1-5-21-<d1>-<d2>-<d3>-<RID>) and
 * Azure AD / Entra ID user SIDs (S-1-12-1-<u1>-<u2>-<u3>-<u4>) have 5 subauthorities:
 * - SubAuthority[0]: base/type RID (SECURITY_NT_NON_UNIQUE = 21, or 1 for Azure AD)
 * - SubAuthority[1..3] (+ [4] for Azure AD): 96-bit domain ID or 128-bit Entra Object ID
 * - SubAuthority[4]: user RID for local/AD domain SIDs
 */
enum {
        security_azure_ad_base_rid = 1,
        user_sid_rid_index = 1 + SECURITY_NT_NON_UNIQUE_SUB_AUTH_COUNT,
        user_sid_subauthority_cnt,
};
static_assert(user_sid_rid_index == 4);
static_assert(user_sid_subauthority_cnt == 5);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr ULONG length_sid(_In_ const SID &s)
{
        return static_cast<ULONG>(offsetof(SID, SubAuthority) + s.SubAuthorityCount*sizeof(*s.SubAuthority));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto operator==(_In_ const SID_IDENTIFIER_AUTHORITY &a, _In_ const SID_IDENTIFIER_AUTHORITY &b)
{
        return RtlCompareMemory(&a, &b, sizeof(a)) == sizeof(a);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto is_nt_authority_single_rid(_In_ const sid_blob &sid, _Out_ ULONG &rid)
{
        rid = 0;

        if (!libdrv::is_valid(sid)) {
                return false;
        }

        const auto &s = *reinterpret_cast<const SID*>(sid.data);
        constexpr SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;

        if (!(s.SubAuthorityCount == 1 && s.IdentifierAuthority == nt_auth)) {
                return false;
        }

        rid = s.SubAuthority[0];
        return true;
}

/*
 * Accepts custom user RIDs (> DOMAIN_USER_RID_MAX, i.e., >= 1000) and built-in user accounts
 * (Administrator = 500, Guest = 501, DefaultAccount = 503, WDAGUtilityAccount = 504),
 * rejecting well-known domain groups (512..999, e.g. Domain Admins/Users) and krbtgt (502).
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr auto is_user_rid(_In_ ULONG rid)
{
        static_assert(DOMAIN_USER_RID_MAX == 999);
        if (rid > DOMAIN_USER_RID_MAX) {
                return true;
        }

        switch (rid) {
        case DOMAIN_USER_RID_ADMIN:
        case DOMAIN_USER_RID_GUEST:
        case DOMAIN_USER_RID_DEFAULT_ACCOUNT:
        case DOMAIN_USER_RID_WDAG_ACCOUNT:
                return true;
        }

        return false;
}

/*
 * Validates locally (without LSASS/LookupAccountSid) that s matches a user account format:
 * - Local / AD domain user: S-1-5-21-<d1>-<d2>-<d3>-<RID> (SECURITY_NT_AUTHORITY)
 * - Azure AD / Entra ID user: S-1-12-1-<u1>-<u2>-<u3>-<u4> (azure_auth),
 *   (S-1-12, not defined in WDK ntifs.h) and base subauthority (S-1-12-1-<object-id>).
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto is_user_sid(_In_ const SID &s)
{
        if (s.SubAuthorityCount != user_sid_subauthority_cnt) {
                return false;
        }

        if (constexpr SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
            s.IdentifierAuthority == nt_auth) {
                return s.SubAuthority[0] == SECURITY_NT_NON_UNIQUE &&
                       is_user_rid(s.SubAuthority[user_sid_rid_index]);
        }

        if (constexpr SID_IDENTIFIER_AUTHORITY azure_auth {0, 0, 0, 0, 0, 12};
            s.IdentifierAuthority == azure_auth) {
                return s.SubAuthority[0] == security_azure_ad_base_rid;
        }

        return false;
}

/*
 * @see libusbip/src/sid.cpp
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr auto check_sid_length_range(_In_ ULONG bytes)
{
        static_assert(sizeof(sid_blob::data) == SECURITY_MAX_SID_SIZE);

        return  bytes >= offsetof(SID, SubAuthority) &&
                bytes <= sizeof(sid_blob::data);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr auto max_acl_size(_In_ ULONG ace_cnt)
{
        constexpr auto max_ace_size = offsetof(ACCESS_ALLOWED_ACE, SidStart) + SECURITY_MAX_SID_SIZE;
        return sizeof(ACL) + ace_cnt*max_ace_size;
}

struct token_traits
{
        static PACCESS_TOKEN invalid() { return nullptr; }
};

/*
 * While ObDereferenceObject in general accepts IRQL <= DISPATCH_LEVEL, an ACCESS_TOKEN
 * is an Executive Object allocated from PagedPool. Dropping the token's reference count
 * to zero synchronously invokes its deletion procedure (SepTokenDeleteMethod), which
 * accesses and frees paged memory and therefore requires PASSIVE_LEVEL.
 *
 * ObDereferenceObject works identically for both primary and impersonation tokens
 * (as explicitly documented by Microsoft for PsReferenceImpersonationToken), avoiding
 * the need to query token types with reserved routines like SeTokenType.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED inline void close_handle(_In_ PACCESS_TOKEN token, _In_ token_traits)
{
        PAGED_CODE();
        ObDereferenceObject(token);
}

using token_handle = generic_handle<token_traits>;

/*
 * Extracts the borrowed access token from an IRP_MJ_CREATE request's SubjectSecurityContext.
 * The returned token is valid for the lifetime of the IRP; callers that need an owning
 * reference must call ObReferenceObject().
 *
 * @return STATUS_SUCCESS if a valid ClientToken or PrimaryToken was found;
 *         STATUS_BAD_IMPERSONATION_LEVEL if ClientToken has ImpersonationLevel < SecurityImpersonation
 *         (caller must fail closed and not fall back to PrimaryToken or thread/process tokens);
 *         STATUS_NOT_FOUND if the IRP is not IRP_MJ_CREATE or has no SubjectSecurityContext token.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS get_create_subject_token(_In_ IRP *irp, _Out_ PACCESS_TOKEN &token)
{
        PAGED_CODE();

        NT_ASSERT(irp);
        token = nullptr;

        auto &stack = *IoGetCurrentIrpStackLocation(irp);

        if (stack.MajorFunction != IRP_MJ_CREATE) {
                return STATUS_NOT_FOUND;
        }

        if (auto sc = stack.Parameters.Create.SecurityContext; sc && sc->AccessState) {

                auto &subj = sc->AccessState->SubjectSecurityContext;

                if (subj.ClientToken) {
                        if (subj.ImpersonationLevel < SecurityImpersonation) {
                                return STATUS_BAD_IMPERSONATION_LEVEL;
                        }
                        token = subj.ClientToken;
                        return STATUS_SUCCESS;
                }

                if (subj.PrimaryToken) {
                        token = subj.PrimaryToken;
                        return STATUS_SUCCESS;
                }
        }

        return STATUS_NOT_FOUND;
}

/*
 * References the caller's effective access token.
 *
 * For IRP_MJ_CREATE, checks Parameters.Create.SecurityContext->AccessState->SubjectSecurityContext
 * first (capturing the creator's security context, and failing closed if ClientToken has
 * ImpersonationLevel < SecurityImpersonation).
 *
 * Otherwise (or when SubjectSecurityContext has no token), checks the thread's impersonation
 * token via PsReferenceImpersonationToken (also failing closed below SecurityImpersonation).
 * In Windows, a thread only holds an impersonation token if it is actively impersonating another
 * security principal (e.g., via RPC or named pipe impersonation); for standard,
 * non-impersonating callers, PsReferenceImpersonationToken returns NULL by design.
 *
 * When a thread is not impersonating, its effective security context is the process's primary
 * token. We obtain the originating process via IoGetRequestorProcess (which properly resolves
 * process attachments and file-object creators) and reference its primary token.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED token_handle reference_caller_token(_In_ IRP *irp)
{
        PAGED_CODE();
        NT_ASSERT(irp);

        PACCESS_TOKEN create_token;
        auto st = get_create_subject_token(irp, create_token);

        if (NT_SUCCESS(st)) {
                ObReferenceObject(create_token);
                return token_handle(create_token);
        } else if (st == STATUS_BAD_IMPERSONATION_LEVEL) {
                return {};
        }

        if (auto thread = irp->Tail.Overlay.Thread) {
                BOOLEAN copy_on_open;
                BOOLEAN effective_only;
                SECURITY_IMPERSONATION_LEVEL level;
                if (auto token = PsReferenceImpersonationToken(thread, &copy_on_open, &effective_only, &level)) {
                        token_handle h(token);
                        if (level < SecurityImpersonation) {
                                h.reset();
                        }
                        return static_cast<token_handle&&>(h); // std::move
                }
        }

        if (auto process = IoGetRequestorProcess(irp)) {
                if (auto token = PsReferencePrimaryToken(process)) {
                        return token_handle(token);
                }
        }

        return {};
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED inline auto add_ace(_Inout_ ACL *acl, _In_ PSID sid)
{
        PAGED_CODE();
        return RtlAddAccessAllowedAceEx(acl, ACL_REVISION,
                OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE, GENERIC_ALL, sid);
}

template<auto ace_cnt>
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto init_volume_acl(
        _Out_writes_bytes_(acl_size) ACL *acl, _In_ ULONG acl_size,
        _In_ const sid_blob &user_sid, _In_ const sid_blob &logon_sid)
{
        PAGED_CODE();

        auto st = RtlCreateAcl(acl, acl_size, ACL_REVISION);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        static_assert(ace_cnt == 3); // SYSTEM, user_sid, logon_sid

        st = add_ace(acl, SeExports->SeLocalSystemSid);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        if (NT_ASSERT(libdrv::is_valid(user_sid)); // already validated by set_volume_dacl
            !libdrv::is_system_sid(user_sid)) {

                st = add_ace(acl, const_cast<UCHAR*>(user_sid.data));
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        if (libdrv::is_valid(logon_sid) && logon_sid != user_sid && // logon_sid is optional
            !libdrv::is_system_sid(logon_sid)) {

                st = add_ace(acl, const_cast<UCHAR*>(logon_sid.data));
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

template<auto ace_cnt>
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto init_device_acl(
        _Out_writes_bytes_(acl_size) ACL *acl, _In_ ULONG acl_size, _In_ const sid_blob &user_sid)
{
        PAGED_CODE();

        auto st = RtlCreateAcl(acl, acl_size, ACL_REVISION);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        const PSID service_sids[] {
                SeExports->SeLocalSystemSid,
                SeExports->SeLocalServiceSid,
                SeExports->SeNetworkServiceSid,
        };
        static_assert(ARRAYSIZE(service_sids) + 1 == ace_cnt); // plus user_sid

        for (auto sid: service_sids) {
                st = add_ace(acl, sid);
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        if (NT_ASSERT(libdrv::is_valid(user_sid)); // already validated by set_device_dacl
            !libdrv::is_service_sid(user_sid)) {

                st = add_ace(acl, const_cast<UCHAR*>(user_sid.data));
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto set_dacl(_In_ HANDLE h, _In_ ACL *acl)
{
        PAGED_CODE();

        SECURITY_DESCRIPTOR sd;
        auto st = RtlCreateSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        st = RtlSetDaclSecurityDescriptor(&sd, true, acl, false);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        sd.Control |= SE_DACL_PROTECTED;
        return ZwSetSecurityObject(h, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, &sd);
}

/*
 * RtlCopySid and RtlLengthSid do not validate SID structure:
 * Revision == SID_REVISION, SubAuthorityCount <= SID_MAX_SUB_AUTHORITIES.
 *
 * @param sid must be a non-null, valid SID
 * @param dst must be zeroed to prevent data leaks from kernel memory
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto assign_sid(_Inout_ sid_blob &dst, _In_ PSID sid)
{
        PAGED_CODE();

        NT_ASSERT(sid);
        NT_ASSERT(RtlValidSid(sid));

        auto st = RtlCopySid(sizeof(dst.data), dst.data, sid);
        if (NT_SUCCESS(st)) {
                dst.length = RtlLengthSid(dst.data);
                NT_ASSERT(libdrv::is_valid(dst));
        }
        return st;
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS libdrv::get_requestor_sid(_In_ IRP *irp, _Out_ sid_blob &result)
{
        PAGED_CODE();
        result = {};

        auto token = reference_caller_token(irp);
        if (!token) {
                return STATUS_NO_TOKEN;
        }

        TOKEN_USER *tu{};
        auto st = SeQueryInformationToken(token.get(), TokenUser, reinterpret_cast<PVOID*>(&tu));
        if (!NT_SUCCESS(st)) {
                return st;
        }
        libdrv::pool_ptr<TOKEN_USER> del(tu);

        return assign_sid(result, tu->User.Sid);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS libdrv::get_requestor_logon_sid(_In_ IRP *irp, _Out_ sid_blob &result)
{
        PAGED_CODE();
        result = {};

        auto token = reference_caller_token(irp);
        if (!token) {
                return STATUS_NO_TOKEN;
        }

        TOKEN_GROUPS *tg{};
        auto st = SeQueryInformationToken(token.get(), TokenGroups, reinterpret_cast<PVOID*>(&tg));
        if (!NT_SUCCESS(st)) {
                return st;
        }
        libdrv::pool_ptr<TOKEN_GROUPS> del(tg);

        for (ULONG i = 0; i < tg->GroupCount; ++i) {
                if (const auto &g = tg->Groups[i];
                    (g.Attributes & se_group_logon_id) == se_group_logon_id) {
                        return assign_sid(result, g.Sid);
                }
        }

        return STATUS_NOT_FOUND;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool libdrv::is_caller_sid(_In_ IRP *irp, _In_ const sid_blob &expected_sid)
{
        PAGED_CODE();
        NT_ASSERT(irp);

        if (irp->RequestorMode == KernelMode) {
                return true;
        }

        sid_blob caller_sid;

        return NT_SUCCESS(get_requestor_sid(irp, caller_sid)) &&
               caller_sid == expected_sid;
}

/*
 * Validates sid_blob directly in nonpaged code rather than calling RtlValidSid/RtlLengthSid:
 * both RTL routines are paged (<= APC_LEVEL, see ReactOS sdk/lib/rtl/sid.c).
 * @see libusbip/src/sid.cpp, is_valid
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool libdrv::is_valid(_In_ const sid_blob &sid)
{
        static_assert(alignof(sid_blob) >= alignof(SID));
        static_assert(offsetof(sid_blob, data) % alignof(SID) == 0);

        if (!check_sid_length_range(sid.length)) {
                return false;
        }

        const auto &s = *reinterpret_cast<const SID*>(sid.data);

        return  s.Revision == SID_REVISION &&
                s.SubAuthorityCount <= SID_MAX_SUB_AUTHORITIES &&
                sid.length == length_sid(s);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool libdrv::is_user_sid(_In_ const sid_blob &sid)
{
        return is_valid(sid) &&
               ::is_user_sid(*reinterpret_cast<const SID*>(sid.data));
}

/*
 * Compares directly against SECURITY_NT_AUTHORITY and SECURITY_LOCAL_SYSTEM_RID instead of
 * SeExports->SeLocalSystemSid because well-known SIDs in SeExports are allocated from PagedPool
 * (see ReactOS ntoskrnl/se/sid.c) and cannot be dereferenced at DISPATCH_LEVEL.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool libdrv::is_system_sid(_In_ const sid_blob &sid)
{
        ULONG rid;
        return is_nt_authority_single_rid(sid, rid) && rid == SECURITY_LOCAL_SYSTEM_RID;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool libdrv::is_service_sid(_In_ const sid_blob &sid)
{
        ULONG rid;
        if (!is_nt_authority_single_rid(sid, rid)) {
                return false;
        }

        switch (rid) {
        case SECURITY_LOCAL_SYSTEM_RID:
        case SECURITY_LOCAL_SERVICE_RID:
        case SECURITY_NETWORK_SERVICE_RID:
                return true;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool libdrv::is_system_request(_In_ IRP *irp)
{
        PAGED_CODE();
        NT_ASSERT(irp);

        if (irp->RequestorMode == KernelMode) {
                return true;
        }

        sid_blob caller_sid;

        return NT_SUCCESS(get_requestor_sid(irp, caller_sid)) &&
               is_system_sid(caller_sid);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool libdrv::is_admin_request(_In_ IRP *irp)
{
        PAGED_CODE();
        NT_ASSERT(irp);

        if (irp->RequestorMode == KernelMode) {
                return true;
        }

        auto token = reference_caller_token(irp);
        return token && SeTokenIsAdmin(token.get());
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::operator==(_In_ const sid_blob &a, _In_ const sid_blob &b)
{
        // RtlEqualSid is paged (<= APC_LEVEL, calls RtlLengthSid; see ReactOS sdk/lib/rtl/sid.c).
        return a.length == b.length &&
               libdrv::is_valid(a) &&
               libdrv::is_valid(b) &&
               RtlEqualMemory(a.data, b.data, a.length);
}

/*
 * The Terminal Server session that issued the request, or session::invalid if it cannot be
 * determined (e.g. a kernel-mode request), which denies ownership by design.
 *
 * ReactOS sources:
 * NTSTATUS NTAPI IoGetRequestorSessionId(IN PIRP Irp, OUT PULONG pSessionId)
 * {
 *         PEPROCESS Process;
 *
 *         if (Irp->Tail.Overlay.Thread)
 *         {
 *                 Process = Irp->Tail.Overlay.Thread->ThreadsProcess;
 *                 *pSessionId = MmGetSessionId(Process);
 *                 return STATUS_SUCCESS;
 *         }
 *
 *         *pSessionId = (ULONG)-1;
 *         return STATUS_UNSUCCESSFUL;
 * }
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED ULONG libdrv::get_requestor_session_id(_In_ IRP *irp)
{
        PAGED_CODE();
        NT_ASSERT(irp);

        if (auto thread = irp->Tail.Overlay.Thread) {
                BOOLEAN copy_on_open;
                BOOLEAN effective_only;
                SECURITY_IMPERSONATION_LEVEL level;
                if (auto token = PsReferenceImpersonationToken(thread, &copy_on_open, &effective_only, &level)) {
                        token_handle h(token);
                        if (level < SecurityImpersonation) {
                                return session::invalid;
                        }
                        ULONG id;
                        auto st = SeQuerySessionIdToken(h.get(), &id);
                        return NT_SUCCESS(st) ? id : session::invalid;
                }
        }

        ULONG id;
        auto st = IoGetRequestorSessionId(irp, &id);
        return NT_SUCCESS(st) ? id : session::invalid;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED ULONG libdrv::get_create_requestor_session_id(_In_ IRP *irp)
{
        PAGED_CODE();
        NT_ASSERT(irp);

        PACCESS_TOKEN token;
        auto st = get_create_subject_token(irp, token);

        if (NT_SUCCESS(st)) {
                ULONG id;
                st = SeQuerySessionIdToken(token, &id);
                return NT_SUCCESS(st) ? id : session::invalid;
        } else if (st == STATUS_BAD_IMPERSONATION_LEVEL) {
                return session::invalid;
        }

        return get_requestor_session_id(irp);
}

/*
 * @see libusbip, parse_sid_hex
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS libdrv::sid_from_hex(_Out_ sid_blob &sid, _In_ const UNICODE_STRING &hex)
{
        PAGED_CODE();
        sid = {};

        if (!has_text(hex)) {
                return STATUS_INVALID_PARAMETER;
        }

        USHORT cch = length_cch(hex);
        if (cch % 2) {
                return STATUS_INVALID_PARAMETER;
        }

        USHORT cb = cch/2;
        if (!check_sid_length_range(cb)) {
                return STATUS_INVALID_PARAMETER;
        }

        for (USHORT i = 0; i < cb; ++i) {
                auto hi = from_hex(hex.Buffer[2*i]);
                auto lo = from_hex(hex.Buffer[2*i + 1]);
                if (hi < 0 || lo < 0) {
                        sid = {};
                        return STATUS_INVALID_PARAMETER;
                }
                sid.data[i] = static_cast<UCHAR>((hi << 4) | lo);
        }

        sid.length = cb;

        if (!is_valid(sid)) {
                sid = {};
                return STATUS_INVALID_SID;
        }

        return STATUS_SUCCESS;
}

/*
 * ACL itself has alignof(ACL) == 2 (USHORT fields only), but RtlCreateAcl and
 * ACCESS_ALLOWED_ACE require 4-byte (ULONG) alignment.
 *
 * Zero-initialize acl_buf: RtlCreateAcl sets AclSize = sizeof(acl_buf) without
 * clearing the buffer, and ZwSetSecurityObject copies all AclSize bytes (including
 * unused trailing slack space when SIDs are shorter than SECURITY_MAX_SID_SIZE),
 * which would otherwise leak uninitialized kernel stack memory.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS libdrv::set_volume_dacl(
        _In_ DEVICE_OBJECT *devobj, _In_ const sid_blob &user_sid, _In_ const sid_blob &logon_sid)
{
        PAGED_CODE();

        if (!(devobj && is_valid(user_sid))) {
                return STATUS_INVALID_PARAMETER;
        }

        constexpr auto ace_cnt = 3; // SYSTEM, user_sid, logon_sid
        alignas(ULONG) UCHAR acl_buf[max_acl_size(ace_cnt)] {};
        auto acl = reinterpret_cast<ACL*>(acl_buf);

        auto st = init_volume_acl<ace_cnt>(acl, sizeof(acl_buf), user_sid, logon_sid);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        HANDLE h;
        st = ObOpenObjectByPointer(devobj, OBJ_KERNEL_HANDLE, nullptr,
                                   READ_CONTROL | WRITE_DAC, nullptr, KernelMode, &h);

        if (!NT_SUCCESS(st)) {
                return st;
        }

        libdrv::zw_handle del(h);
        return set_dacl(h, acl);
}

/*
 * Opening a DEVICE_OBJECT directly via ObOpenObjectByPointer produces a kernel handle
 * with FileObject == NULL. Calling ZwSetSecurityObject on that handle invokes
 * ntoskrnl!IopGetSetSecurityObject -> IopSetDeviceSecurityDescriptors, which walks
 * CurrentDO->AttachedDevice from the PDO through the top FDO and replaces the in-memory
 * SecurityDescriptor across the entire device stack without sending any IRP_MJ_CREATE
 * or IRP_MJ_SET_SECURITY down the stack.
 *
 * SeLocalServiceSid (S-1-5-19) and SeNetworkServiceSid (S-1-5-20) are included alongside
 * SeLocalSystemSid and user_sid so Session 0 system services and UMDF hosts
 * (WUDFHost.exe, Audiosrv, FrameServer, SCardSvr) can open the device stack,
 * matching is_service_sid() in ude_filter.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS libdrv::set_device_dacl(_In_ DEVICE_OBJECT *devobj, _In_ const sid_blob &user_sid)
{
        PAGED_CODE();

        if (!(devobj && is_valid(user_sid))) {
                return STATUS_INVALID_PARAMETER;
        }

        constexpr auto ace_cnt = 4; // SYSTEM, LOCAL SERVICE, NETWORK SERVICE, user_sid
        alignas(ULONG) UCHAR acl_buf[max_acl_size(ace_cnt)] {};
        auto acl = reinterpret_cast<ACL*>(acl_buf);

        auto st = init_device_acl<ace_cnt>(acl, sizeof(acl_buf), user_sid);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        HANDLE h;
        st = ObOpenObjectByPointer(devobj, OBJ_KERNEL_HANDLE, nullptr,
                                   READ_CONTROL | WRITE_DAC, nullptr, KernelMode, &h);

        if (!NT_SUCCESS(st)) {
                return st;
        }

        libdrv::zw_handle del(h);
        return set_dacl(h, acl);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS libdrv::remove_global_drive_letter(
        _In_ wchar_t drive_letter, _In_ const UNICODE_STRING &expected_nt_device)
{
        PAGED_CODE();

        if (!(is_drive_letter(drive_letter) && has_text(expected_nt_device))) {
                return STATUS_INVALID_PARAMETER;
        }

        wchar_t link_buf[] { L'\\', L'G', L'L', L'O', L'B', L'A', L'L', L'?', L'?', L'\\', drive_letter, L':' };
        UNICODE_STRING link_name {
                .Length = sizeof(link_buf),
                .MaximumLength = sizeof(link_buf),
                .Buffer = link_buf
        };

        OBJECT_ATTRIBUTES attr;
        InitializeObjectAttributes(&attr, &link_name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);

        HANDLE hlink;
        auto st = ZwOpenSymbolicLinkObject(&hlink, SYMBOLIC_LINK_QUERY | DELETE, &attr);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        libdrv::zw_handle del(hlink);

        wchar_t target_buf[MAX_PATH];
        UNICODE_STRING target {
                .MaximumLength = sizeof(target_buf),
                .Buffer = target_buf
        };

        st = ZwQuerySymbolicLinkObject(hlink, &target, nullptr);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        if (!RtlEqualUnicodeString(&target, &expected_nt_device, true)) {
                return STATUS_OBJECT_NAME_NOT_FOUND;
        }

        return ZwMakeTemporaryObject(hlink);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS libdrv::remove_global_drive_letter(
        _In_ const UNICODE_STRING &expected_nt_device, _Out_ wchar_t &drive_letter)
{
        PAGED_CODE();
        drive_letter = L'\0';

        if (!has_text(expected_nt_device)) {
                return STATUS_INVALID_PARAMETER;
        }

        for (wchar_t ch = L'A'; ch <= L'Z'; ++ch) {
                auto st = remove_global_drive_letter(ch, expected_nt_device);
                if (NT_SUCCESS(st)) {
                        drive_letter = ch;
                        return st;
                }
        }

        return STATUS_OBJECT_NAME_NOT_FOUND;
}
