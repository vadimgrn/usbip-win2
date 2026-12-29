/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "wsk_receive.h"
#include "trace.h"
#include "wsk_receive.tmh"

#include "ioctl.h"
#include "context.h"
#include "ring_buffer.h"
#include "wsk_context.h"
#include "urbtransfer.h"
#include "request_list.h"

#include <libdrv/ch9.h>
#include <libdrv/usbd_helper.h>
#include <libdrv/dbgcommon.h>
#include <libdrv/usbdsc.h>
#include <libdrv/pdu.h>

namespace
{

using namespace usbip;
using namespace libdrv;

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void log(_In_ const USB_DEVICE_DESCRIPTOR &d)
{
        TraceUrb("DEV: bLength %d, bcdUSB %#x, bDeviceClass %#x, bDeviceSubClass %#x, bDeviceProtocol %#x, "
                "bMaxPacketSize0 %d, idVendor %#x, idProduct %#x, bcdDevice %#x, "
                "iManufacturer %d, iProduct %d, iSerialNumber %d, bNumConfigurations %d",
                d.bLength, d.bcdUSB, d.bDeviceClass, d.bDeviceSubClass, d.bDeviceProtocol,
                d.bMaxPacketSize0, d.idVendor, d.idProduct, d.bcdDevice,
                d.iManufacturer, d.iProduct, d.iSerialNumber, d.bNumConfigurations);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void log(_In_ const USB_CONFIGURATION_DESCRIPTOR &d)
{
        TraceUrb("CFG: bLength %d, wTotalLength %hu(%#x), bNumInterfaces %d, "
                 "bConfigurationValue %d, iConfiguration %d, bmAttributes %#x, MaxPower %d",
                  d.bLength, d.wTotalLength, d.wTotalLength, d.bNumInterfaces,
                  d.bConfigurationValue, d.iConfiguration, d.bmAttributes, d.MaxPower);
}

enum : UCHAR { HS_MIN_INTVL = 1, HS_MAX_INTVL = 16 }; // USB_ENDPOINT_DESCRIPTOR.bInterval

/*
 * For LS/FS interrupt endpoint only.
 * @param bInterval milliseconds
 * @return 1-16, for HS interrupt endpoint
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr UCHAR to_high_speed_interval(_In_ UCHAR bInterval)
{
        if (!bInterval) [[unlikely]] {
                return HS_MIN_INTVL;
        }

        auto microframes = 8*bInterval;

        for (UCHAR i = HS_MIN_INTVL; i <= HS_MAX_INTVL; ++i) {
                if ((1 << (i - 1)) >= microframes) {
                        return i;
                }
        }

        return HS_MAX_INTVL;
}

/*
 * UDECX virtual USB 2.0 root ports unconditionally report PORT_HIGH_SPEED (0x0400)
 * in EvtRootHubGetPortStatus (udecx.sys) for any connected device. Consequently,
 * USBHUB3.sys (HUBDSM_SettingSpeedFlagFor20Devices / HUBUCX_CreateDeviceInUCX) marks
 * every device on a USB 2.0 port as High-Speed (Speed = 2).
 *
 * During device enumeration, USBHUB3.sys (HUBDESC_InternalValidateEndpointDescriptor)
 * validates the Configuration Descriptor against strict High-Speed USB constraints:
 *
 * 1. Bulk Endpoints (USB 2.0 Spec 5.8.3):
 *    High-Speed bulk endpoints MUST have wMaxPacketSize == 512. If a Full-Speed device
 *    reports wMaxPacketSize <= 64, USBHUB3 fails validation with error 0x3C
 *    (DescriptorValidationErrorBulkEndpointPacketSizeInvalidAtHighSpeed), returning
 *    STATUS_USB_INVALID_CONFIGURATION_DESCRIPTOR and causing enumeration failure
 *    (Code 43, USB\CONFIGURATION_DESCRIPTOR_VALIDATION_FAILURE). See Issue #151.
 *    However, USBHUB3!HUBDESC_InternalValidateEndpointDescriptor gates fatal enforcement
 *    on HUBDESC_ShouldEnforceWin8ValidationMutable: error 0x3C is fatal only when
 *    bcdUSB > 0x0200 (0x0201..0x0210, 0x0300..0x0310, e.g. Issue #151), and is
 *    non-fatal by default for bcdUSB <= 0x0200.
 *    Rewriting bulk wMaxPacketSize = 512 unconditionally breaks function drivers that
 *    size Bulk IN URBs from USBD_PIPE_INFORMATION.MaximumPacketSize (e.g. Issue #199):
 *    a 512-byte read hangs when the real Full-Speed device sends a 64-byte-aligned
 *    response without a trailing ZLP. Therefore, bulk wMaxPacketSize = 512 patching
 *    is gated on bcdUSB > bcdUSB20.
 *
 * 2. Interrupt Endpoints (USB 2.0 Spec 5.7.4):
 *    High-Speed interrupt endpoints must specify bInterval in the range 1-16 (representing
 *    2**(bInterval - 1) microframes of 125µs). Full-Speed devices specify bInterval in
 *    milliseconds (1-255 ms). If bInterval > 16, USBHUB3 fails validation with error 0x6D
 *    (DescriptorValidationErrorInterruptEndpointInvalidBInterval). Converting milliseconds
 *    to microframe exponents (1-16) preserves proper polling periods and passes validation.
 *
 * 3. Isochronous Endpoints (USB 2.0 Spec 5.6.4 / ucx01000):
 *    High-Speed isochronous endpoints specify bInterval in microframes (1-16). Full-Speed
 *    devices specify bInterval in 1ms frames (2**(bInterval - 1) frames). Under High-Speed
 *    root hub emulation, ucx01000 treats bInterval as microframes. Adding 3 converts 1ms
 *    frames (8 microframes = 2^3) to microframes, maintaining the intended bus access period.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void patch_ls_fs_config(_In_opt_ USB_CONFIGURATION_DESCRIPTOR *cd, _In_ int bcdUSB)
{
        for (USB_ENDPOINT_DESCRIPTOR *cur{};
             (cur = find_next<USB_ENDPOINT_DESCRIPTOR>(cd, cur)); ) {

                auto &e = *cur;
                auto old_pkt = e.wMaxPacketSize; // max payload size for this endpoint
                auto old_intvl = e.bInterval; // polling interval, frames

                switch (usb_endpoint_type(e)) {
                case UsbdPipeTypeBulk:
                        if (bcdUSB > bcdUSB20) {
                                e.wMaxPacketSize = 512; // fixed value for HS
                        }
                        break;
                case UsbdPipeTypeIsochronous: // 2**(bInterval - 1) frames
                        if (!(e.bInterval >= HS_MIN_INTVL && e.bInterval <= HS_MAX_INTVL)) [[unlikely]] {
                                Trace(TRACE_LEVEL_WARNING, "Isochronous interval %d out of spec bounds", e.bInterval);
                                e.bInterval = min(max(e.bInterval, HS_MIN_INTVL), HS_MAX_INTVL);
                        }
                        e.bInterval = min(static_cast<UCHAR>(e.bInterval + 3), HS_MAX_INTVL); // 2**(bInterval-1) microframes
                        break;
                case UsbdPipeTypeInterrupt: // 1-255 ms
                        e.bInterval = to_high_speed_interval(e.bInterval); // 2**(bInterval-1) microframes
                        break;
                }

                if (auto eq = e.wMaxPacketSize == old_pkt && e.bInterval == old_intvl; !eq) {
                        TraceDbg("bLength %d, %!usb_descriptor_type!, bEndpointAddress %#x, "
                                 "bmAttributes %#x, wMaxPacketSize %d (was %d), bInterval %d (was %d)",
                                  e.bLength, e.bDescriptorType, e.bEndpointAddress, e.bmAttributes,
                                  e.wMaxPacketSize, old_pkt, e.bInterval, old_intvl);
                }
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto validate(_In_ const iso_packet_descriptor &sd, _In_ ULONG64 dd_offset, _In_ ULONG TransferBufferLength)
{
        if (sd.actual_length > sd.length) [[unlikely]] {
                Trace(TRACE_LEVEL_ERROR, "actual_length %u > length %u", sd.actual_length, sd.length);
                return false;
        }

        if (sd.offset != dd_offset) [[unlikely]] { // buffer is compacted, but offsets are intact
                Trace(TRACE_LEVEL_ERROR, "offset %u != Offset %I64u", sd.offset, dd_offset);
                return false;
        }

        if (dd_offset + sd.actual_length > TransferBufferLength) [[unlikely]] {
                Trace(TRACE_LEVEL_ERROR, "offset %u + actual_length %u > TransferBufferLength %lu",
                                          sd.offset, sd.actual_length, TransferBufferLength);
                return false;
        }

        return true;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto read_into_mdl(_Inout_ ring_buffer &rb, _In_ MDL *head, _In_ ULONG offset, _In_ ULONG length)
{
        for (auto m = head; m && length; m = m->Next) {

                auto mdl_len = MmGetMdlByteCount(m);
                if (offset >= mdl_len) {
                        offset -= mdl_len;
                        continue;
                }

                auto addr = static_cast<char*>(MmGetSystemAddressForMdlSafe(m, NormalPagePriority | MdlMappingNoExecute));
                if (!addr) {
                        Trace(TRACE_LEVEL_ERROR, "MmGetSystemAddressForMdlSafe error");
                        return STATUS_INSUFFICIENT_RESOURCES;
                }

                auto chunk = min(mdl_len - offset, length);

                if (auto n = rb.read(addr + offset, chunk); n != chunk) {
                        Trace(TRACE_LEVEL_ERROR, "read %Iu != chunk %lu", n, chunk);
                        return STATUS_INVALID_BUFFER_SIZE;
                }

                length -= chunk;
                offset = 0;
        }

        if (length) {
                Trace(TRACE_LEVEL_ERROR, "MDL chain shorter by %lu byte(s)", length);
                return STATUS_INVALID_BUFFER_SIZE;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto read_into_urb_buffer(
        _Inout_ ring_buffer &rb, _In_opt_ MDL *mdl, _In_opt_ void *buf, _In_ ULONG offset, _In_ ULONG length)
{
        if (mdl) {
                return read_into_mdl(rb, mdl, offset, length);
        }

        NT_ASSERT(buf);

        if (auto n = rb.read(static_cast<UCHAR*>(buf) + offset, length); n != length) {
                Trace(TRACE_LEVEL_ERROR, "read %Iu != length %lu", n, length);
                return STATUS_INVALID_BUFFER_SIZE;
        }

        return STATUS_SUCCESS;
}

/*
 * Finds the MDL element in the chain starting at 'head' that contains the 0-based byte offset 'pos'.
 * Zero-length MDL elements are skipped because 'pos < 0' is always false for unsigned 'pos'.
 * On success, returns the matching MDL and sets 'offset_in_mdl' to the byte offset within it.
 * @return nullptr (and zeroes 'offset_in_mdl') if 'pos' is past the end of the chain.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
MDL *find_mdl_at(_In_ MDL *head, _In_ ULONG pos, _Out_ ULONG &offset_in_mdl)
{
        for (auto m = head; m; m = m->Next) {
                auto mdl_len = MmGetMdlByteCount(m);
                if (pos < mdl_len) {
                        offset_in_mdl = pos;
                        return m;
                }
                pos -= mdl_len;
        }

        offset_in_mdl = 0;
        return nullptr;
}

/*
 * Moves 'length' bytes within the same MDL chain 'head' from [src_off, src_off + length)
 * to [dst_off, dst_off + length), where dst_off > src_off.
 *
 * Used to unpack compacted isochronous IN packet payloads in place into their final
 * IsoPacket[i].Offset positions. Because source and destination ranges may overlap and
 * span multiple MDLs, bytes are copied backward (from highest offset down to lowest) one
 * contiguous chunk at a time, bounded by the start of the current source and destination
 * MDL elements. RtlMoveMemory safely handles intra-MDL overlap when dst_mdl == src_mdl.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto move_mdl_backward(_In_ MDL *head, _In_ ULONG dst_off, _In_ ULONG src_off, _In_ ULONG length)
{
        NT_ASSERT(dst_off > src_off);

        while (length) {
                ULONG dst_pos_in_mdl;
                auto dst_mdl = find_mdl_at(head, dst_off + length - 1, dst_pos_in_mdl);

                ULONG src_pos_in_mdl;
                auto src_mdl = find_mdl_at(head, src_off + length - 1, src_pos_in_mdl);

                if (!(dst_mdl && src_mdl)) {
                        Trace(TRACE_LEVEL_ERROR, "offset out of MDL range");
                        return STATUS_INVALID_PARAMETER;
                }

                constexpr ULONG priority = NormalPagePriority | MdlMappingNoExecute;

                auto dst_addr = static_cast<char*>(MmGetSystemAddressForMdlSafe(dst_mdl, priority));
                auto src_addr = static_cast<char*>(MmGetSystemAddressForMdlSafe(src_mdl, priority));

                if (!(dst_addr && src_addr)) {
                        Trace(TRACE_LEVEL_ERROR, "MmGetSystemAddressForMdlSafe error");
                        return STATUS_INSUFFICIENT_RESOURCES;
                }

                auto dst_avail = dst_pos_in_mdl + 1;
                auto src_avail = src_pos_in_mdl + 1;
                auto chunk = min(length, min(dst_avail, src_avail));

                RtlMoveMemory(dst_addr + (dst_avail - chunk), src_addr + (src_avail - chunk), chunk);
                length -= chunk;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void *get_contiguous_buffer(_In_opt_ MDL *mdl, _In_opt_ void *buf, _In_ ULONG length)
{
        if (!mdl) {
                return buf;
        }

        if (MmGetMdlByteCount(mdl) < length) {
                Trace(TRACE_LEVEL_WARNING, "head MDL size %lu < %lu", MmGetMdlByteCount(mdl), length);
                return nullptr;
        }

        return MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
}

/*
 * Buffer from the server has no gaps (compacted), SUM(src->actual_length) == actual_length,
 * src->offset is ignored for that reason.
 *
 * For isochronous packets: actual length is the sum of
 * the actual length of the individual, packets, but as
 * the packet offsets are not changed there will be
 * padding between the packets. To optimally use the
 * bandwidth the padding is not transmitted.
 *
 * See:
 * <linux>/drivers/usb/usbip/stub_tx.c, stub_send_ret_submit
 * <linux>/drivers/usb/usbip/usbip_common.c, usbip_pad_iso
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto fill_isoc_data(
        _Inout_ _URB_ISOCH_TRANSFER &r, _In_ bool dir_in, _In_opt_ MDL *mdl, _In_opt_ UCHAR *buffer,
        _In_ ULONG buf_len, _In_ ULONG actual_length, _In_ const iso_packet_descriptor *src)
{
        for (auto i = static_cast<LONG64>(r.NumberOfPackets) - 1; i >= 0; --i) { // set dd.Status and dd.Length
                auto &sd = src[i];

                auto &dd = r.IsoPacket[i];
                dd.Status = sd.status ? to_windows_status_isoch(sd.status) : USBD_STATUS_SUCCESS;

                if (dir_in) {
                        dd.Length = sd.actual_length;
                }

                if (!(dir_in && sd.actual_length)) { // dd->Length is not used for OUT transfers
                        continue;
                }

                if (!validate(sd, dd.Offset, buf_len)) [[unlikely]] {
                        return STATUS_INVALID_PARAMETER;
                }

                if (actual_length < sd.actual_length) [[unlikely]] {
                        Trace(TRACE_LEVEL_ERROR, "actual_length %lu < [].actual_length %lu", actual_length, sd.actual_length);
                        return STATUS_INVALID_PARAMETER;
                }

                actual_length -= sd.actual_length;

                if (auto src_offset = actual_length; dd.Offset < src_offset) [[unlikely]] { // buffer has no gaps
                        Trace(TRACE_LEVEL_ERROR, "Offset %lu < src_offset %lu", dd.Offset, src_offset);
                        return STATUS_INVALID_PARAMETER;
                } else if (dd.Offset > src_offset) {
                        if (mdl) {
                                auto st = move_mdl_backward(mdl, dd.Offset, src_offset, sd.actual_length);
                                if (!NT_SUCCESS(st)) {
                                        return st;
                                }
                        } else {
                                RtlMoveMemory(buffer + dd.Offset, buffer + src_offset, sd.actual_length);
                        }
                }
        }

        if (dir_in && actual_length) {
                Trace(TRACE_LEVEL_ERROR, "SUM([].actual_length) != actual_length, delta is %lu", actual_length);
                return STATUS_INVALID_PARAMETER;
        }

        return STATUS_SUCCESS;
}

/**
 * @see libdrv::get_payload_size
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto fill_isoc_data(
        _Inout_ _URB_ISOCH_TRANSFER &r, _In_ bool dir_in, _In_opt_ MDL *mdl, _In_opt_ UCHAR *buffer,
        _In_ ULONG buf_len, _In_ size_t actual_length, _In_ ring_buffer_data *data)
{
        auto iso_len = r.NumberOfPackets*sizeof(iso_packet_descriptor);

        ring_buffer rb(data);
        if (auto payload = (dir_in ? actual_length : 0) + iso_len; rb.size() < payload) {
                Trace(TRACE_LEVEL_ERROR, "buffer size %Iu < %Iu", rb.size(), payload);
                return STATUS_BUFFER_TOO_SMALL;
        }

        auto iso_data = *data; // shares the same buffer with rb
        ring_buffer iso(&iso_data); // usbip_iso_packet_descriptor[]
        if (dir_in) {
                iso.skip(actual_length);
        }

        for (ULONG i = 0; i < r.NumberOfPackets; ++i) { // set dd.Status and dd.Length

                iso_packet_descriptor sd;
                iso.read(sd);
                byteswap(&sd, 1);

                auto &dd = r.IsoPacket[i];
                dd.Status = sd.status ? to_windows_status_isoch(sd.status) : USBD_STATUS_SUCCESS;

                if (dir_in) {
                        dd.Length = sd.actual_length;
                }

                if (!(dir_in && sd.actual_length)) { // dd->Length is not used for OUT transfers
                        continue;
                }

                if (!validate(sd, dd.Offset, buf_len)) [[unlikely]] {
                        return STATUS_INVALID_PARAMETER;
                }

                if (actual_length < sd.actual_length) [[unlikely]] {
                        Trace(TRACE_LEVEL_ERROR, "actual_length %Iu < [].actual_length %u", actual_length, sd.actual_length);
                        return STATUS_INVALID_PARAMETER;
                }

                actual_length -= sd.actual_length;

                auto st = read_into_urb_buffer(rb, mdl, buffer, dd.Offset, sd.actual_length);
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        if (dir_in && actual_length) {
                Trace(TRACE_LEVEL_ERROR, "SUM([].actual_length) != actual_length, delta is %Iu", actual_length);
                return STATUS_INVALID_PARAMETER;
        }

        if (rb.skip(iso_len); rb.size() != iso.size()) {
                Trace(TRACE_LEVEL_ERROR, "ring buffer size %Iu != iso[] size %Iu", rb.size(), iso.size());
                return STATUS_INVALID_BUFFER_SIZE;
        }

        return STATUS_SUCCESS;
}

/*
 * Layout: transfer buffer(IN only), usbip_iso_packet_descriptor[].
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto isoch_transfer(_In_ wsk_context &ctx, _In_ bool wsk_events, _In_ const header_ret_submit &ret, _Inout_ URB &urb)
{
        auto cnt = ret.number_of_packets;
        auto &r = urb.UrbIsochronousTransfer;

        if (!(cnt >= 0 && static_cast<ULONG>(cnt) == r.NumberOfPackets)) {
                Trace(TRACE_LEVEL_ERROR, "number_of_packets %d != NumberOfPackets %lu", cnt, r.NumberOfPackets);
                return STATUS_INVALID_PARAMETER;
        }

        if (!(ret.error_count >= 0 && ret.error_count <= cnt)) {
                Trace(TRACE_LEVEL_ERROR, "error_count %d out of range [0..%d]", ret.error_count, cnt);
                return STATUS_INVALID_PARAMETER;
        }

        r.ErrorCount = ret.error_count;

        if (cnt && cnt == ret.error_count) {
                r.Hdr.Status = USBD_STATUS_ISOCH_REQUEST_FAILED;
        }

        if (r.TransferFlags & USBD_START_ISO_TRANSFER_ASAP) {
                r.StartFrame = ret.start_frame;
        }

        MDL *mdl{};
        UCHAR *buf{};
        auto buf_len = r.TransferBufferLength;

        auto dir_in = is_transfer_dir_in(ctx.hdr); // TransferFlags can have wrong direction

        if (!dir_in) {
                //
        } else if (r.TransferBufferMDL) {
                mdl = r.TransferBufferMDL;
                if (auto mdl_len = libdrv::size(mdl); mdl_len < buf_len) {
                        buf_len = static_cast<ULONG>(mdl_len);
                }
        } else if (r.TransferBuffer) {
                buf = static_cast<UCHAR*>(r.TransferBuffer);
        } else if (ret.actual_length) {
                Trace(TRACE_LEVEL_ERROR, "TransferBuffer and TransferBufferMDL are NULL");
                return STATUS_INVALID_PARAMETER;
        }

        if (!(ret.actual_length >= 0 && static_cast<ULONG>(ret.actual_length) <= buf_len)) { // compacted
                Trace(TRACE_LEVEL_ERROR, "actual_length(%d) out of range [0..%lu]", ret.actual_length, buf_len);
                return STATUS_INVALID_PARAMETER;
        }

        if (wsk_events) {
                return fill_isoc_data(r, dir_in, mdl, buf, buf_len, ret.actual_length, ctx.dev->recv.buf);
        }

        NT_ASSERT(r.NumberOfPackets == number_of_packets(ctx));
        byteswap(ctx.isoc, cnt);

        return fill_isoc_data(r, dir_in, mdl, buf, buf_len, ret.actual_length, ctx.isoc);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr auto is_maybe_storage_class(_In_ UCHAR cls)
{
        return cls == USB_DEVICE_CLASS_STORAGE ||
               cls == USB_DEVICE_CLASS_VENDOR_SPECIFIC;
}

/*
 * Inspects every interface descriptor in a full configuration descriptor and
 * latches flag_config_seen (plus flag_maybe_storage if any interface
 * uses Mass Storage or Vendor-Specific class).
 * Vendor-Specific (0xFF) is treated conservatively to avoid false positives on
 * proprietary USB card readers (e.g. Realtek RtsUer).
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void update_storage_flags(_Inout_ UCHAR &storage_flags, _In_ const USB_CONFIGURATION_DESCRIPTOR &cd)
{
        if (!is_valid(cd)) {
                add_storage_flags(storage_flags, vhci::imported_device_hardware::flag_maybe_storage);
                return;
        }

        UCHAR flags = vhci::imported_device_hardware::flag_config_seen;
        bool has_iface{};

        auto base = reinterpret_cast<const char*>(&cd);
        auto end_bytes = base + cd.wTotalLength;

        for (auto cur = reinterpret_cast<const USB_COMMON_DESCRIPTOR*>(base + cd.bLength);
             reinterpret_cast<const char*>(cur) < end_bytes; cur = next(cur)) {

                auto remaining = static_cast<size_t>(end_bytes - reinterpret_cast<const char*>(cur));
                if (remaining < sizeof(*cur) || !is_valid(*cur) || cur->bLength > remaining) [[unlikely]] {
                        add_storage_flags(storage_flags, vhci::imported_device_hardware::flag_maybe_storage);
                        return;
                }

                if (cur->bDescriptorType == USB_INTERFACE_DESCRIPTOR_TYPE) {
                        if (cur->bLength != sizeof(USB_INTERFACE_DESCRIPTOR)) [[unlikely]] {
                                add_storage_flags(storage_flags, vhci::imported_device_hardware::flag_maybe_storage);
                                return;
                        }
                        has_iface = true;
                        auto iface = reinterpret_cast<const USB_INTERFACE_DESCRIPTOR*>(cur);
                        if (!iface->bInterfaceClass || is_maybe_storage_class(iface->bInterfaceClass)) {
                                flags |= vhci::imported_device_hardware::flag_maybe_storage;
                        }
                }
        }

        if (has_iface) {
                add_storage_flags(storage_flags, flags);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void post_process(_Inout_ device_ctx &dev, _Inout_ USB_DEVICE_DESCRIPTOR &d)
{
        NT_ASSERT(is_valid(d));
        log(d);

        dev.bcdUSB = d.bcdUSB; // see patch_ls_fs_config
        auto &attr = dev.attributes();

        if (d.bNumConfigurations != 1 || is_maybe_storage_class(d.bDeviceClass)) {
                add_storage_flags(attr.hw.storage_flags, vhci::imported_device_hardware::flag_maybe_storage);
        }

        if (*attr.config.serial) {
                if (!d.iSerialNumber) {
                        d.iSerialNumber = MAXUCHAR; // max possible
                }
                attr.hw.iserial = d.iSerialNumber;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void post_process(_In_ const device_ctx &dev, _Inout_ USB_CONFIGURATION_DESCRIPTOR &d)
{
        NT_ASSERT(is_valid(d));
        log(d);

        update_storage_flags(dev.attributes().hw.storage_flags, d);

        if (dev.speed() < USB_SPEED_HIGH) {
                patch_ls_fs_config(&d, dev.bcdUSB);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void post_control_transfer(_Inout_ device_ctx &dev, _In_ const _URB_CONTROL_TRANSFER &r, _In_ ULONG buf_len)
{
        NT_ASSERT(is_transfer_dir_in(r));

        USB_COMMON_DESCRIPTOR *dsc;
        auto dsc_len = min(r.TransferBufferLength, buf_len);
        auto &pkt = get_setup_packet(r);

        auto ok = pkt.bmRequestType.B == (USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE) &&
                  pkt.bRequest == USB_REQUEST_GET_DESCRIPTOR &&
                  dsc_len >= sizeof(*dsc);

        if (!ok) {
                return;
        }

        dsc = static_cast<USB_COMMON_DESCRIPTOR*>(
                get_contiguous_buffer(r.TransferBufferMDL, r.TransferBuffer, dsc_len));

        if (!dsc) {
                if (pkt.wValue.HiByte == USB_DEVICE_DESCRIPTOR_TYPE ||
                    pkt.wValue.HiByte == USB_CONFIGURATION_DESCRIPTOR_TYPE) {
                        add_storage_flags(dev.attributes().hw.storage_flags,
                                          vhci::imported_device_hardware::flag_maybe_storage);
                }
                return;
        }

        TraceUrb("bLength %d, %!usb_descriptor_type!%!BIN!",
                 dsc->bLength, dsc->bDescriptorType,
                 WppBinary(dsc, static_cast<USHORT>(min(dsc_len, static_cast<ULONG>(MAXUSHORT)))));

        if (dsc->bDescriptorType != pkt.wValue.HiByte) {
                return;
        }

        switch (dsc->bDescriptorType) {
        case USB_DEVICE_DESCRIPTOR_TYPE:
                if (auto &d = reinterpret_cast<USB_DEVICE_DESCRIPTOR&>(*dsc);
                    dsc_len >= sizeof(d) && d.bLength == sizeof(d)) {
                        post_process(dev, d);
                }
                break;
        case USB_CONFIGURATION_DESCRIPTOR_TYPE:
                if (auto &d = reinterpret_cast<USB_CONFIGURATION_DESCRIPTOR&>(*dsc);
                    dsc_len >= sizeof(d) && d.bLength == sizeof(d) &&
                    d.wTotalLength > sizeof(d) && d.wTotalLength <= dsc_len) {
                        post_process(dev, d);
                }
                break;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void post_process_transfer_buffer(_Inout_ device_ctx &dev, _In_ const URB &urb, _In_ ULONG buf_len)
{
        switch (urb.UrbHeader.Function) {
        case URB_FUNCTION_CONTROL_TRANSFER_EX:
        case URB_FUNCTION_CONTROL_TRANSFER: // structures are binary compatible, see urbtransfer.cpp
                static_assert(sizeof(urb.UrbControlTransfer) == sizeof(urb.UrbControlTransferEx));
                post_control_transfer(dev, urb.UrbControlTransfer, buf_len);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto read_transfer_buffer(
        _Inout_ ring_buffer_data *data, _In_ const UrbTransfer &r, _In_ ULONG length, _In_ ULONG gap)
{
        ring_buffer rb(data);

        if (length) {
                auto st = read_into_urb_buffer(rb, r.TransferBufferMDL, r.TransferBuffer, 0, length);
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        if (gap && rb.skip(gap) != gap) {
                Trace(TRACE_LEVEL_ERROR, "skip %lu failed", gap);
                return STATUS_INVALID_BUFFER_SIZE;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto ret_submit_urb(_Inout_ wsk_context &ctx, _In_ const header_ret_submit &ret, _Inout_ URB &urb)
{
        auto &dev = *ctx.dev;
        auto wsk_events = dev.wsk_events();

        urb.UrbHeader.Status = ret.status ? to_windows_status(ret.status) : USBD_STATUS_SUCCESS;

        if (is_isoch(urb)) {
                return isoch_transfer(ctx, wsk_events, ret, urb);
        }

        if (ret.number_of_packets) {
                Trace(TRACE_LEVEL_ERROR, "non-isoch URB with number_of_packets %d", ret.number_of_packets);
                return STATUS_INVALID_PARAMETER;
        }

        if (!has_transfer_buffer(urb)) {
                return STATUS_SUCCESS;
        }

        auto &urb_xfer = AsUrbTransfer(urb);
        auto TransferBufferLength = urb_xfer.TransferBufferLength;

        auto st = assign(TransferBufferLength, ret.actual_length); // DIR_OUT or !actual_length
        if (!NT_SUCCESS(st)) {
                return st;
        }
        UdecxUrbSetBytesCompleted(ctx.request, TransferBufferLength);

        if (!(TransferBufferLength && is_transfer_dir_in(ctx.hdr))) { // TransferFlags can have wrong direction
                return STATUS_SUCCESS;
        }

        auto mdl = urb_xfer.TransferBufferMDL;
        auto copy_len = TransferBufferLength;

        if (mdl) {
                if (auto mdl_len = libdrv::size(mdl); mdl_len < copy_len) {
                        copy_len = static_cast<ULONG>(mdl_len);
                }
        } else if (!urb_xfer.TransferBuffer) {
                Trace(TRACE_LEVEL_ERROR, "TransferBuffer and TransferBufferMDL are NULL");
                return STATUS_INVALID_PARAMETER;
        }

        if (wsk_events) {
                auto gap = TransferBufferLength - copy_len;
                st = read_transfer_buffer(dev.recv.buf, urb_xfer, copy_len, gap);
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        if (copy_len) {
                post_process_transfer_buffer(dev, urb, copy_len);
        }

        return STATUS_SUCCESS;
}

} // namespace


/*
 * For RET_SUBMIT, claims the matching request (including one waiting for RET_UNLINK
 * so an already-in-flight reply preserves its payload).
 * For RET_UNLINK, completes the unlinking request with STATUS_CANCELLED if RET_SUBMIT
 * did not already claim it, and returns WDF_NO_HANDLE because RET_UNLINK has no payload.
 *
 * USBIP_RET_UNLINK
 * 1) if UNLINK is successful, status is -ECONNRESET
 * 2) if USBIP_CMD_UNLINK is after USBIP_RET_SUBMIT status is 0
 * See: <kernel>/Documentation/usb/usbip_protocol.rst
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
WDFREQUEST usbip::ret_command(_In_ const header &hdr, _Inout_ device_ctx &dev)
{
        WDFREQUEST request = WDF_NO_HANDLE;
        WDFREQUEST traced = WDF_NO_HANDLE;

        switch (hdr.command) {
        case RET_SUBMIT:
                request = device::find_sent_request(dev, hdr.seqnum);
                traced = request;
                break;
        case RET_UNLINK:
                traced = device::complete_unlinked_request(dev, hdr.seqnum, STATUS_CANCELLED);
                break;
        default:
                NT_ASSERT(!"unexpected USB/IP reply command");
        }

        if (WPP_LEVEL_FLAGS_ENABLED(TRACE_LEVEL_VERBOSE, FLAG_USBIP)) {
                size_t len;
                get_total_size(len, hdr);

                char buf[DBG_USBIP_HDR_BUFSZ];
                TraceEvents(TRACE_LEVEL_VERBOSE, FLAG_USBIP, "req %04x <- %Iu%s", ptr04x(traced),
                                                 len, dbg_usbip_hdr(buf, sizeof(buf), &hdr, false));
        }

        return request;
}

/*
 * Pre-6.10 Linux stub_rx.c (before commit 8b6b386f9aa9) and non-Linux/vudc servers
 * return -EPIPE for USB_PORT_FEAT_RESET even when the reset succeeded or is unsupported.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS ret_submit_non_urb(_Inout_ device_ctx &dev, _In_ WDFREQUEST request, _In_ const header_ret_submit &ret)
{
        auto usbd_status = ret.status ? to_windows_status(ret.status) : USBD_STATUS_SUCCESS;
        auto st = ret.status ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
        auto req = usbip::get_request_ctx(request);

        if (usbd_status == libdrv::EndpointStalled) {
                if (req && req->ignore_stall) {
                        Trace(TRACE_LEVEL_WARNING, "req %04x, status %d (EPIPE), completing as STATUS_SUCCESS",
                              ptr04x(request), ret.status);
                        st = STATUS_SUCCESS;
                }
        }

        if (NT_SUCCESS(st) && req && req->record_ude_config) {
                dev.endpoints.config_state.record_success(req->ude_config_value);
        }

        auto irp = WdfRequestWdmGetIrp(request);
        auto stack = IoGetCurrentIrpStackLocation(irp);

        if (stack->MajorFunction == IRP_MJ_INTERNAL_DEVICE_CONTROL &&
            DeviceIoControlCode(stack) == vhci::ioctl::INTERNAL_FILTER_USB_REQUEST) {

                vhci::ioctl::filter_usb_request *out{};
                constexpr auto out_sz = out->output_size();

                auto res = wdf::retrieve_output_buffer(request, out, out_sz);
                if (NT_SUCCESS(res)) {
                        out->size = out_sz;
                        out->usbd_status = usbd_status;
                        WdfRequestSetInformation(request, out_sz);
                }
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::ret_submit(_Inout_ wsk_context &ctx)
{
        auto &ret = get_ret_submit(ctx.hdr);
        auto urb = try_get_urb(ctx.request); // IOCTL_INTERNAL_USB_SUBMIT_URB

        return urb ? ret_submit_urb(ctx, ret, *urb) : ret_submit_non_urb(*ctx.dev, ctx.request, ret);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::validate(_Inout_ header &hdr)
{
        byteswap_header(hdr, swap_dir::net2host);

        auto cmd = static_cast<request_type>(hdr.command);

        switch (cmd) {
        case RET_SUBMIT: {
                auto &ret = hdr.ret_submit;
                if (ret.actual_length < 0) {
                        Trace(TRACE_LEVEL_ERROR, "actual_length(%d) is out of range", ret.actual_length);
                        return false;
                } else if (ret.number_of_packets == number_of_packets_non_isoch) {
                        ret.number_of_packets = 0;
                } else if (!is_valid_number_of_packets(ret.number_of_packets)) {
                        Trace(TRACE_LEVEL_ERROR, "number_of_packets(%d) is out of range", ret.number_of_packets);
                        return false;
                }
        }       break;
        case RET_UNLINK:
                break;
        default:
                Trace(TRACE_LEVEL_ERROR, "USBIP_RET_* expected, got %!usbip_request_type!", cmd);
                return false;
        }

        auto ok = is_valid_seqnum(hdr.seqnum);

        if (ok) {
                hdr.direction = extract_dir(hdr.seqnum); // always zero in server response
        } else {
                Trace(TRACE_LEVEL_ERROR, "Invalid seqnum %u", hdr.seqnum);
        }

        return ok;
}
