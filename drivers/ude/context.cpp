/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include <ntifs.h>

#include "context.h"
#include "trace.h"
#include "context.tmh"

#include "driver.h"
#include "persistent.h"

#include <libdrv/strconv.h>
#include <libdrv/wsk_cpp.h>

#include <ntstrsafe.h>

using namespace usbip;
using namespace libdrv;

namespace
{

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto save_device_location(_Inout_ device_attributes &attr, _In_ const vhci::imported_device_location &r)
{
        PAGED_CODE();

        struct {
                const char *name;
                UNICODE_STRING *dst;
                const char *src;
                USHORT maxlen;
        } const v[] = {
                { "host", &attr.node_name, r.host, sizeof(r.host) },
                { "service", &attr.service_name, r.service, sizeof(r.service) },
                { "busid", &attr.busid, r.busid, sizeof(r.busid) },
        };

        for (auto& [name, dst, src, maxlen]: v) {
                if (!*src) {
                        continue; // RtlInitUnicodeString(&dst, nullptr); // the same as zeroed memory
                }

                auto st = utf8_to_unicode(*dst, src, maxlen, NonPagedPoolNx, unique_ptr::pooltag);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "utf8_to_unicode(%s) %!STATUS!", name, st);
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

/*
 * Not PAGED: EvtDestroyCallback on a WDFMEMORY object can be invoked at
 * DISPATCH_LEVEL if the object's reference count drops to zero at DISPATCH_LEVEL.
 */
_Function_class_(EVT_WDF_OBJECT_CONTEXT_DESTROY)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void destroy_device_ctx_ext(_In_ WDFOBJECT object)
{
        auto mem = static_cast<WDFMEMORY>(object);
        auto &ext = get_device_ctx_ext(mem);

        Trace(TRACE_LEVEL_INFORMATION, "%!USTR!:%!USTR!/%!USTR!",
                                        &ext.attr.node_name, &ext.attr.service_name, &ext.attr.busid);

        NT_ASSERT(IsListEmpty(&ext.attach.entry));
        NT_ASSERT(!ext.attach.wsk_irp);
        NT_ASSERT(!ext.attach.wsk_irp_refs);

        free(ext.sock);
        free(ext.attr);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto alloc_device_ctx_ext(_Out_ WDFMEMORY &result, _In_ WDFOBJECT parent)
{
        PAGED_CODE();

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = parent;
        attr.EvtDestroyCallback = destroy_device_ctx_ext;

        device_ctx_ext *ext;
        auto st = WdfMemoryCreate(&attr, NonPagedPoolNx, 0, sizeof(*ext), &result, reinterpret_cast<PVOID*>(&ext));

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfMemoryCreate %!STATUS!", st);
                result = WDF_NO_HANDLE;
        } else {
                *ext = {};
                ext->self = result;
                InitializeListHead(&ext->attach.entry);
                KeInitializeEvent(&ext->attach.abort_event, NotificationEvent, false);
                KeInitializeEvent(&ext->attach.cancel_done, NotificationEvent, false);
        }

        return st;
}

} // namespace


 /*
  * First bit is reserved for direction of transfer (USBIP_DIR_OUT|USBIP_DIR_IN).
  * @see is_valid_seqnum
  */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto usbip::next_seqnum(_Inout_ device_ctx &dev, _In_ bool dir_in) -> seqnum_t
{
        static_assert(!direction::out);
        static_assert(direction::in);

        auto &seqnum = dev.seqnum;
        static_assert(sizeof(seqnum) == sizeof(LONG));

        while (true) {
                if (seqnum_t num = InterlockedIncrement(reinterpret_cast<LONG*>(&seqnum)) << 1) {
                        return num |= seqnum_t(dir_in);
                }
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::create_device_ctx_ext(
        _Inout_ WDFMEMORY &ctx_ext, _In_ WDFDEVICE vhci, _In_ const vhci::ioctl::plugin_hardware &r)
{
        PAGED_CODE();
        ctx_ext = WDF_NO_HANDLE;

        WDFMEMORY mem;
        auto st = alloc_device_ctx_ext(mem, vhci);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        wdf::object_delete mem_ptr(mem);

        auto &ext = get_device_ctx_ext(mem);
        auto &cfg = r.config;

        st = init_device_attributes(ext.attr, cfg.location);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        auto &counter = get_vhci_ctx(vhci)->source_id_counter;
        ULONG id;
        while (!(id = static_cast<ULONG>(InterlockedIncrement(&counter))));
        ext.attr.source_id = id;

        ext.attr.params = cfg.params;

        st = RtlStringCbCopyNExA(ext.attr.params.serial, sizeof(ext.attr.params.serial),
                                 cfg.params.serial, sizeof(cfg.params.serial),
                                 nullptr, nullptr, STRSAFE_FILL_BEHIND_NULL);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "RtlStringCbCopyNExA(serial) %!STATUS!", st);
                return st;
        }

        ctx_ext = mem_ptr.release<WDFMEMORY>();
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::is_valid_port(_In_ const vhci_ctx &ctx, _In_ int port)
{
        return port > 0 && port <= ctx.ports.total;
}

/**
 * @see free
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::init_device_attributes(
        _Out_ device_attributes &attr, _In_ const vhci::imported_device_location &loc)
{
        PAGED_CODE();
        attr = {};

        auto st = save_device_location(attr, loc);
        if (NT_SUCCESS(st)) {
                st = hash_location(attr.location_hash, attr);
        }

        if (!NT_SUCCESS(st)) {
                free(attr);
        }

        return st;
}

/*
 * Not PAGED: called by destroy_device_ctx_ext, which can be invoked at
 * DISPATCH_LEVEL if the WDFMEMORY object's reference count drops to zero at DISPATCH_LEVEL.
 * Freeing pool memory via FreeUnicodeString is safe up to DISPATCH_LEVEL.
 *
 * @see init_device_attributes, destroy_device_ctx_ext
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::free(_Inout_ device_attributes &r)
{
        FreeUnicodeString(r.node_name, unique_ptr::pooltag); // @see RtlFreeUnicodeString
        FreeUnicodeString(r.service_name, unique_ptr::pooltag);
        FreeUnicodeString(r.busid, unique_ptr::pooltag);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::device_ctx::is_session_isolated() const
{
        auto &data = attributes().params.iso;
        return data.mode == vhci::isolation::session && data.owner.has_session();
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::device_ctx::is_user_isolated() const
{
        auto &data = attributes().params.iso;
        return data.mode == vhci::isolation::user && data.owner.has_sid();
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
UINT64 usbip::ude_config_state::seq()
{
        auto cur = static_cast<UINT64>(InterlockedCompareExchange64(&m_raw, 0, 0));
        return cur >> seq_shift;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::ude_config_state::clear_unclaimed()
{
        InterlockedAnd64(&m_raw, ~static_cast<LONG64>(unclaimed_bit));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::ude_config_state::record_success(_In_ UCHAR config_value)
{
        for (;;) {
                auto old_val = InterlockedCompareExchange64(&m_raw, 0, 0);
                auto next_seq = (static_cast<UINT64>(old_val) >> seq_shift) + 1;
                auto new_val = static_cast<LONG64>((next_seq << seq_shift) | unclaimed_bit | config_value);

                if (InterlockedCompareExchange64(&m_raw, new_val, old_val) == old_val) {
                        break;
                }
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::ude_config_state::claim(_In_ UCHAR config_value, _In_ bool has_before_seq, _In_ UINT64 before_seq)
{
        for (;;) {
                auto old_val = InterlockedCompareExchange64(&m_raw, 0, 0);
                auto u = static_cast<UINT64>(old_val);
                auto cur_seq = u >> seq_shift;
                auto unclaimed = (u & unclaimed_bit) != 0;
                auto cur_cfg = static_cast<UCHAR>(u & value_mask);
                auto seq_ok = !has_before_seq || cur_seq > before_seq;

                if (!(unclaimed && cur_cfg == config_value && seq_ok)) {
                        return false;
                }

                auto new_val = static_cast<LONG64>(u & ~unclaimed_bit);
                if (InterlockedCompareExchange64(&m_raw, new_val, old_val) == old_val) {
                        return true;
                }
        }
}
