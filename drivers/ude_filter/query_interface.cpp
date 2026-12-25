/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "query_interface.h"
#include "trace.h"
#include "query_interface.tmh"

#include "device.h"
#include "driver.h"

#include <libdrv/dbgcommon.h>
#include <libdrv/remove_lock.h>
#include <libdrv/wdm_cpp.h>
#include <usbip/offsetof_ex.h>

#include <usb.h>
#include <usbbusif.h>

using namespace usbip;
using namespace libdrv;

namespace
{

struct hook_entry
{
        LIST_ENTRY list_entry;
        void *bus_ctx;
        PINTERFACE_REFERENCE orig_ref;
        PINTERFACE_DEREFERENCE orig_deref;
        filter_ext *fltr;
        ULONG ref_count;
        ULONG in_flight;
};

/*
 * InterfaceReference/InterfaceDereference receive only the lower bus driver's
 * opaque BusContext (no DEVICE_OBJECT/filter_ext). BusContext cannot be replaced
 * with our own pointer because all unhooked USB_BUS_INTERFACE_USBDI callbacks
 * (GetUSBDIVersion, IsDeviceHighSpeed, etc.) share it and expect the lower
 * driver's original context. Track active hooks in a driver-global list keyed
 * by BusContext so the wrappers can recover orig_ref, orig_deref, and
 * fltr->remove_lock.
 */
KSPIN_LOCK g_lock;
LIST_ENTRY g_entries;

_IRQL_requires_same_
_IRQL_requires_(DISPATCH_LEVEL)
_Requires_lock_held_(g_lock)
hook_entry* find_entry_locked(_In_opt_ void *bus_ctx)
{
        for (auto e = g_entries.Flink; e != &g_entries; e = e->Flink) {
                auto entry = CONTAINING_RECORD(e, hook_entry, list_entry);
                if (entry->bus_ctx == bus_ctx) {
                        return entry;
                }
        }

        return nullptr;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void interface_reference(_In_opt_ void *bus_ctx)
{
        PINTERFACE_REFERENCE orig_ref{};

        {
                wdm::spin_lock lck(g_lock);
                if (auto e = find_entry_locked(bus_ctx)) {
                        NT_ASSERT(e->ref_count && e->ref_count < MAXULONG);
                        ++e->ref_count;
                        orig_ref = e->orig_ref;
                }
        }

        if (orig_ref) {
                orig_ref(bus_ctx);
        } else {
                NT_ASSERT(!"interface_reference for unknown bus_ctx");
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void interface_dereference(_In_opt_ void *bus_ctx)
{
        PINTERFACE_DEREFERENCE orig_deref{};
        hook_entry *entry{};

        {
                wdm::spin_lock lck(g_lock);
                if (auto e = find_entry_locked(bus_ctx)) {
                        orig_deref = e->orig_deref;
                        entry = e;
                        NT_ASSERT(e->ref_count);
                        NT_ASSERT(e->in_flight < MAXULONG);
                        ++e->in_flight;
                        if (!--e->ref_count) {
                                RemoveEntryList(&e->list_entry);
                        }
                }
        }

        if (!orig_deref) {
                NT_ASSERT(!"interface_dereference for unknown bus_ctx");
                return;
        }

        orig_deref(bus_ctx);

        bool last{};
        {
                wdm::spin_lock lck(g_lock);
                NT_ASSERT(entry->in_flight);
                last = !--entry->in_flight && !entry->ref_count;
        }

        if (last) {
                auto &lock = entry->fltr->remove_lock;
                void *tag = entry;
                unique_ptr{entry};
                remove_lock_guard{lock, adopt_lock, tag};
        }
}

/*
 * Non-paged because it acquires g_lock (KSPIN_LOCK).
 * noinline prevents inlining into PAGED callers (code_seg("PAGE")).
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
__declspec(noinline) NTSTATUS insert_or_ref_entry(
        _Inout_ filter_ext &fltr, _In_ const INTERFACE &iface,
        _Inout_ unique_ptr &mem, _Inout_ remove_lock_guard &rmlck)
{
        wdm::spin_lock lck(g_lock);

        if (auto e = find_entry_locked(iface.Context)) {
                if (!(e->fltr == &fltr &&
                      e->orig_ref == iface.InterfaceReference &&
                      e->orig_deref == iface.InterfaceDereference)) {
                        return STATUS_OBJECT_NAME_COLLISION;
                }
                if (e->ref_count == MAXULONG) {
                        return STATUS_INTEGER_OVERFLOW;
                }
                ++e->ref_count;
                return STATUS_SUCCESS;
        }

        auto candidate = mem.get<hook_entry>();
        *candidate = {
                .bus_ctx = iface.Context,
                .orig_ref = iface.InterfaceReference,
                .orig_deref = iface.InterfaceDereference,
                .fltr = &fltr,
                .ref_count = 1,
        };

        InsertTailList(&g_entries, &candidate->list_entry);
        mem.release();
        rmlck.clear();

        return STATUS_SUCCESS;
}

/*
 * Pin the FiDO (and thus the driver image) via remove_lock for as long as a client
 * holds a hooked USB_BUS_INTERFACE_USBDI interface reference.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool acquire_interface_hook(_Inout_ filter_ext &fltr, _Inout_ INTERFACE &iface)
{
        PAGED_CODE();

        if (!(iface.InterfaceReference && iface.InterfaceDereference)) {
                Trace(TRACE_LEVEL_WARNING, "dev %04x, missing InterfaceReference/InterfaceDereference",
                      ptr04x(fltr.self));
                return false;
        }

        NT_ASSERT(iface.InterfaceReference != interface_reference);
        NT_ASSERT(iface.InterfaceDereference != interface_dereference);

        unique_ptr mem(NonPagedPoolNx, sizeof(hook_entry));
        if (!mem) {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, can't allocate hook_entry", ptr04x(fltr.self));
                return false;
        }

        remove_lock_guard rmlck(fltr.remove_lock, mem.get());
        if (!rmlck) {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, IoAcquireRemoveLock %!STATUS!", ptr04x(fltr.self), rmlck.status());
                return false;
        }

        auto st = insert_or_ref_entry(fltr, iface, mem, rmlck);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, hook_entry for bus_ctx %04x %!STATUS!",
                      ptr04x(fltr.self), ptr04x(iface.Context), st);
                return false;
        }

        iface.InterfaceReference = interface_reference;
        iface.InterfaceDereference = interface_dereference;
        return true;
}

/*
 * In standard USB/WDK architecture, QueryBusTime returns the current 32-bit USB frame
 * number (1 frame = 1 ms) from the host controller's hardware Start-of-Frame (SOF) counter.
 *
 * Isochronous class drivers (such as usbaudio.sys) use this value to calculate current stream
 * position and packet latency:
 *     latency = CurrentUsbFrame - URB.StartFrame
 *
 * In USB/IP, URB.StartFrame is populated from the remote server's
 * usbip_header_ret_submit.start_frame (@see isoch_transfer in drivers/ude/wsk_receive.cpp).
 * Servers like usbipd-win (WinUSB/UsbDk backend) do not track hardware frame numbers and
 * always report start_frame = 0, while Linux servers use their own host controller's epoch.
 *
 * If this function calculates a real-time clock from client uptime (e.g. KeQueryInterruptTime() / 10'000),
 * the calculated latency becomes the client uptime (days / billions of ms) instead of a few ms.
 * This huge offset causes usbaudio.sys to treat the stream position as out-of-bounds, failing
 * capture (e.g. Sound Recorder producing 0-second recordings).
 *
 * Therefore, we calculate and return a monotonic counter rather than a real-time clock.
 * This keeps the epoch aligned near URB.StartFrame and allows audio capture to function properly.
 *
 * @return the current 32-bit USB frame number
 */
_Function_class_(PUSB_BUSIFFN_QUERY_BUS_TIME)
_IRQL_requires_same_
_IRQL_requires_max_(HIGH_LEVEL)
_Must_inspect_result_ NTSTATUS USB_BUSIFFN QueryBusTime(
        _In_opt_ void*, // BusContext
        _Out_opt_ ULONG *CurrentUsbFrame)
{
        if (!CurrentUsbFrame) { // like usbport.sys and Microsoft/ReactOS ucx01000.sys do
                return STATUS_INVALID_PARAMETER;
        }

        static LONG frame;
        *CurrentUsbFrame = InterlockedIncrement(&frame);

        return STATUS_SUCCESS;
}

/*
 * In standard USB/WDK architecture, QueryBusTimeEx returns the current USB frame and micro-frame
 * number (1 micro-frame = 125 us, 8 micro-frames per 1 ms frame).
 * The lowest 3 bits contain the current 125 us micro-frame (0..7), while the upper 29 bits
 * contain the current 1 ms USB frame number.
 *
 * Since we return a synthesized counter for QueryBusTime, micro-frame bits (0..2) are kept 0
 * and the upper 29 bits are shifted from the QueryBusTime counter (*HighSpeedFrameCounter <<= 3).
 *
 * @return the current USB 2.0 frame/micro-frame counter
 */
_Function_class_(PUSB_BUSIFFN_QUERY_BUS_TIME_EX)
_IRQL_requires_same_
_IRQL_requires_max_(HIGH_LEVEL)
_Must_inspect_result_ NTSTATUS USB_BUSIFFN QueryBusTimeEx(
        _In_opt_ void *BusContext,
        _Out_opt_ ULONG *HighSpeedFrameCounter)
{
        if (!HighSpeedFrameCounter) {
                return STATUS_INVALID_PARAMETER;
        }

        ULONG frame;
        auto st = QueryBusTime(BusContext, &frame);
        if (NT_SUCCESS(st)) {
                *HighSpeedFrameCounter = frame << 3; // 8 micro-frames per 1ms frame
        }
        return st;
}

template <typename Fn>
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool needs_substitute(
        _In_opt_ Fn *fn, _In_opt_ void *bus_ctx, _In_z_ const char *name)
{
        PAGED_CODE();

        if (!fn) {
                TraceDbg("%s is NULL, will substitute", name);
                return true;
        }

        ULONG dummy;
        auto st = fn(bus_ctx, &dummy);
        if (!NT_SUCCESS(st)) {
                TraceDbg("%s -> %!STATUS!, will substitute", name, st);
                return true;
        }

        return false;
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
CS_INIT void usbip::query_interface_init()
{
        KeInitializeSpinLock(&g_lock);
        InitializeListHead(&g_entries);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::query_interface_cleanup()
{
        PAGED_CODE();
        NT_ASSERT(IsListEmpty(&g_entries));
}

/*
 * Audio devices do not work if QueryBusTime returns an error.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::query_interface(_Inout_ filter_ext &fltr, _Inout_ INTERFACE &iface, _In_ USHORT size)
{
        PAGED_CODE();

        constexpr auto end = offset_plus_size(_USB_BUS_INTERFACE_USBDI_V3, QueryBusTime);
        constexpr auto ex_end = offset_plus_size(_USB_BUS_INTERFACE_USBDI_V3, QueryBusTimeEx);

        if (size < end) {
                Trace(TRACE_LEVEL_WARNING, "buffer size %hu < %Iu", size, end);
                return;
        }

        auto cb = min(iface.Size, size);
        if (cb < end) {
                Trace(TRACE_LEVEL_WARNING, "Size %hu (buffer %hu) < %Iu", iface.Size, size, end);
                return;
        }

        if (iface.InterfaceReference == interface_reference ||
            iface.InterfaceDereference == interface_dereference) {
                return;
        }

        auto &r = reinterpret_cast<_USB_BUS_INTERFACE_USBDI_V3&>(iface);
        auto sub_qbt = needs_substitute(r.QueryBusTime, r.BusContext, "QueryBusTime");

        if (r.Version > USB_BUSIF_USBDI_VERSION_3) {
                Trace(TRACE_LEVEL_WARNING, "Unexpected USB_BUSIF_USBDI_VERSION_%hu", r.Version);
        }

        bool sub_qbtex{};
        if (r.Version >= USB_BUSIF_USBDI_VERSION_3) {
                if (cb >= ex_end) {
                        sub_qbtex = needs_substitute(r.QueryBusTimeEx, r.BusContext, "QueryBusTimeEx");
                } else {
                        Trace(TRACE_LEVEL_WARNING, "V%hu Size %hu (buffer %hu) < %Iu",
                                                   r.Version, iface.Size, size, ex_end);
                }
        }

        if (!(sub_qbt || sub_qbtex)) {
                return;
        }

        if (!acquire_interface_hook(fltr, iface)) {
                return;
        }

        if (sub_qbt) {
                r.QueryBusTime = QueryBusTime;
        }
        if (sub_qbtex) {
                r.QueryBusTimeEx = QueryBusTimeEx;
        }
}
