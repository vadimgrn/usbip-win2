/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "query_interface.h"
#include "trace.h"
#include "query_interface.tmh"

#include <usbip/offsetof_ex.h>

#include <usb.h>
#include <usbbusif.h>

namespace
{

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
PAGED void substitute_if_failed(
        _Inout_ Fn* &fn, _In_opt_ void *bus_ctx, _In_ Fn *replacement, _In_z_ const char *name)
{
        PAGED_CODE();

        if (!fn) {
                TraceDbg("%s is NULL, substituted", name);
                fn = replacement;
                return;
        }

        ULONG dummy;
        auto st = fn(bus_ctx, &dummy);
        if (!NT_SUCCESS(st)) {
                TraceDbg("%s -> %!STATUS!, substituted", name, st);
                fn = replacement;
        }
}

} // namespace


/*
 * Audio devices do not work if QueryBusTime returns an error.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::query_interface(_Inout_ INTERFACE &iface, _In_ USHORT size)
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

        auto &r = reinterpret_cast<_USB_BUS_INTERFACE_USBDI_V3&>(iface);
        substitute_if_failed(r.QueryBusTime, r.BusContext, QueryBusTime, "QueryBusTime");

        if (r.Version > USB_BUSIF_USBDI_VERSION_3) {
                Trace(TRACE_LEVEL_WARNING, "Unexpected USB_BUSIF_USBDI_VERSION_%hu", r.Version);
        }

        if (r.Version >= USB_BUSIF_USBDI_VERSION_3) {
                if (cb >= ex_end) {
                        substitute_if_failed(r.QueryBusTimeEx, r.BusContext, QueryBusTimeEx, "QueryBusTimeEx");
                } else {
                        Trace(TRACE_LEVEL_WARNING, "V%hu Size %hu (buffer %hu) < %Iu",
                                                   r.Version, iface.Size, size, ex_end);
                }
        }
}
