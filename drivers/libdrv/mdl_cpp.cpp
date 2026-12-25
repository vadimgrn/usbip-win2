/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "mdl_cpp.h"
#include "utils.h"

/*
 * @see reactos\ntoskrnl\io\iomgr\iomdl.c
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
libdrv::Mdl::Mdl(_In_opt_ __drv_aliasesMem void *VirtualAddress, _In_ ULONG Length) :
        m_mdl(IoAllocateMdl(VirtualAddress, Length, false, false, nullptr)),
        m_tail(m_mdl) {}

/*
 * Builds a partial MDL (or chain of partial MDLs, one per element) covering [Offset, Offset + Length)
 * from SourceMdl, which may be a single MDL or a chain.
 * IoBuildPartialMdl only operates on a single SourceMdl element and ignores SourceMdl->Next.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
libdrv::Mdl::Mdl(_In_ MDL *SourceMdl, _In_ ULONG Offset, _In_ ULONG Length)
{
        if (!SourceMdl) {
                NT_ASSERT(!"SourceMdl is NULL");
                return;
        }

        if (!Length) {
                NT_ASSERT(!"Length is zero");
                return;
        }

        if (static_cast<ULONG64>(Offset) + Length > libdrv::size(SourceMdl)) {
                NT_ASSERT(!"Offset/Length exceed SourceMdl size");
                return;
        }

        for (auto cur = SourceMdl; cur && Length; cur = cur->Next) {

                auto byte_cnt = MmGetMdlByteCount(cur);
                if (Offset >= byte_cnt) { // skips preceding and zero-length elements
                        Offset -= byte_cnt;
                        continue;
                }

                auto len = min(byte_cnt - Offset, Length);
                auto addr = reinterpret_cast<char*>(MmGetMdlVirtualAddress(cur)) + Offset;

                auto part = IoAllocateMdl(addr, len, false, false, nullptr);
                if (!part) {
                        reset();
                        return;
                }

                IoBuildPartialMdl(cur, part, addr, len);

                if (m_tail) {
                        m_tail->Next = part;
                } else {
                        m_mdl = part;
                }
                m_tail = part;

                Length -= len;
                Offset = 0;
        }

        NT_ASSERT(!Length);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
libdrv::Mdl::Mdl(_Inout_ Mdl&& m) :
        m_mdl(m.m_mdl),
        m_tail(m.m_tail),
        m_mapped(m.m_mapped)
{
        m.m_mdl = nullptr;
        m.m_tail = nullptr;
        m.m_mapped = false;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto libdrv::Mdl::operator =(_Inout_ Mdl&& m) -> Mdl&
{
        Mdl(static_cast<Mdl&&>(m)).swap(*this);
        return *this;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void libdrv::Mdl::swap(_Inout_ Mdl &other)
{
        ::swap(m_mdl, other.m_mdl);
        ::swap(m_tail, other.m_tail);
        ::swap(m_mapped, other.m_mapped);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void libdrv::Mdl::reset()
{
        if (!m_mdl) {
                NT_ASSERT(!m_tail);
                NT_ASSERT(!m_mapped);
                return;
        }

        NT_ASSERT(m_tail);
        unprepare();

        for (auto m = m_mdl; m; ) {
                auto next = m->Next;
                auto end = m == m_tail;
                IoFreeMdl(m); // calls MmPrepareMdlForReuse
                if (end) {
                        break;
                }
                m = next;
        }

        m_mdl = nullptr;
        m_tail = nullptr;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
ULONG libdrv::Mdl::size() const
{
        if (!m_mdl) {
                return 0;
        }

        if (m_mdl == m_tail) {
                return MmGetMdlByteCount(m_mdl);
        }

        ULONG total = 0;

        for (auto m = m_mdl; m; m = m->Next) {
                total += MmGetMdlByteCount(m);
                if (m == m_tail) {
                        break;
                }
        }

        return total;
}

/*
 * MmProbeAndLockPages requires a freshly allocated MDL whose PFN array has not been built yet:
 * - partial(): built by IoBuildPartialMdl from an already-prepared SourceMdl (and may be a chain);
 *   re-locking would violate SourceMdl ownership and leak locks because unprepare() never unlocks partial MDLs.
 * - nonpaged(): already built by MmBuildMdlForNonPagedPool; its pages are permanently resident and
 *   calling MmProbeAndLockPages/MmUnlockPages on it is invalid (triggers Driver Verifier bugchecks).
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS libdrv::Mdl::lock(_In_ LOCK_OPERATION Operation)
{
        NT_ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL); // nonpageable buffers may be locked at DISPATCH_LEVEL
        NT_ASSERT(m_mdl);

        if (partial() || nonpaged()) {
                return STATUS_INVALID_PARAMETER;
        }

        NT_ASSERT(m_mdl == m_tail);

        if (locked()) {
                return STATUS_ALREADY_COMPLETE;
        }

        __try {
                MmProbeAndLockPages(m_mdl, KernelMode, Operation);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
                return static_cast<NTSTATUS>(GetExceptionCode());
        }

        NT_ASSERT(locked());
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool libdrv::Mdl::contains(_In_opt_ const MDL *m) const
{
        if (!m) {
                return false;
        }

        for (auto cur = m_mdl; cur; cur = cur->Next) {
                if (cur == m) {
                        return true;
                }
                if (cur == m_tail) {
                        break;
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void libdrv::Mdl::next(_In_opt_ MDL *m)
{
        if (m_tail) {
                NT_ASSERT(!contains(m));
                m_tail->Next = m;
        }
}

/*
 * MmBuildMdlForNonPagedPool requires a freshly allocated MDL for nonpaged pool whose PFN array has not been built yet:
 * - partial(): built by IoBuildPartialMdl from an already-prepared SourceMdl (which may be a chain or backed by
 *   paged/locked memory); rebuilding it would corrupt the partial MDL's flags/PFN array and violate SourceMdl ownership.
 * - locked(): already locked via MmProbeAndLockPages and must be unlocked via MmUnlockPages in unprepare();
 *   calling MmBuildMdlForNonPagedPool on a locked MDL is invalid (triggers Driver Verifier bugchecks).
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS libdrv::Mdl::prepare_nonpaged()
{
        if (!m_mdl) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (partial() || locked()) {
                return STATUS_INVALID_PARAMETER;
        }

        NT_ASSERT(m_mdl == m_tail);

        if (nonpaged()) {
                return STATUS_ALREADY_COMPLETE;
        }

        MmBuildMdlForNonPagedPool(m_mdl);
        NT_ASSERT(nonpaged());

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS libdrv::Mdl::prepare_paged(_In_ LOCK_OPERATION Operation)
{
        return m_mdl ? lock(Operation) : STATUS_INSUFFICIENT_RESOURCES;
}

/*
 * nonpaged() and partial() can be set both.
 *
 * When a partial MDL is constructed using IoBuildPartialMdl, the partial MDL inherits MDL_PAGES_LOCKED from SourceMdl.
 * Per Microsoft WDK documentation on IoBuildPartialMdl:
 * "A driver must not call MmUnlockPages on a partial MDL created by IoBuildPartialMdl.
 * The pages are unlocked when the source MDL is unlocked."
 * Calling MmUnlockPages on a partial MDL decrements the underlying physical page lock counts prematurely.
 * When the owner of the source MDL subsequently calls MmUnlockPages, it results in lock count underflow
 * and Driver Verifier bugchecks (0xC4/PFN_SHARE_COUNT).
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void libdrv::Mdl::unprepare()
{
        if (!m_mdl) {
                return;
        }

        if (m_mapped) {
                NT_ASSERT(mapped());
                MmUnmapLockedPages(m_mdl->MappedSystemVa, m_mdl);
                m_mapped = false;
                NT_ASSERT(!mapped());
        }

        if (locked() && !partial()) { // see comments
                NT_ASSERT(!nonpaged());
                MmUnlockPages(m_mdl);
                NT_ASSERT(!locked());
        }
}

/*
 * Take ownership of unmapping if the system flag
 * flipped from false to true strictly during this call.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void* libdrv::Mdl::sysaddr(_In_ ULONG Priority)
{
        if (!m_mdl) {
                return nullptr;
        }

        if (m_mdl != m_tail) {
                NT_ASSERT(!"Cannot map chained MDL into contiguous system VA");
                return nullptr;
        }

        NT_ASSERT(locked() || nonpaged());

        if (m_mapped) { // skip flag checks, we already did it
                return MmGetSystemAddressForMdlSafe(m_mdl, Priority);
        }

        auto was_mapped_by_system = mapped();
        auto addr = MmGetSystemAddressForMdlSafe(m_mdl, Priority);

        if (addr && !was_mapped_by_system && mapped()) {
                m_mapped = true;
        }

        return addr;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
size_t libdrv::size(_In_opt_ const MDL *mdl)
{
        size_t total = 0;

        for ( ; mdl; mdl = mdl->Next) {
                total += MmGetMdlByteCount(const_cast<MDL*>(mdl));
        }

        return total;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
MDL *libdrv::tail(_In_opt_ MDL *mdl)
{
        for ( ; mdl && mdl->Next; mdl = mdl->Next);
        return mdl;
}
