/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/ch9.h>
#include <libdrv/usbd_helper.h>

namespace usbip::filter
{

using namespace libdrv;

inline constexpr UINT64 token_high_bit = 1ULL << 63;

struct alignas(void*) request_header
{
        UINT64 token;
        ULONG payload_size;
        USHORT function;
        USHORT reserved;

        constexpr void* payload() noexcept { return this + 1; }
        constexpr const void* payload() const noexcept { return this + 1; }
};
static_assert(sizeof(request_header) == 16);
static_assert(sizeof(request_header) % alignof(URB) == 0);


constexpr bool is_request_function(USHORT function)
{
        switch (function) {
        case URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL:
        case URB_FUNCTION_SYNC_RESET_PIPE:
        case URB_FUNCTION_SYNC_CLEAR_STALL:
        case URB_FUNCTION_SELECT_INTERFACE:
        case URB_FUNCTION_SELECT_CONFIGURATION:
                return true;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool is_request(_In_ UINT64 token, _In_ const _URB_CONTROL_TRANSFER_EX &r)
{
        if (!(token & token_high_bit)) {
                return false;
        }

        auto &pkt = get_setup_packet(r);

        return r.Hdr.Function == URB_FUNCTION_CONTROL_TRANSFER_EX &&
               r.Hdr.Length == sizeof(r) &&
               r.TransferBuffer &&
               !r.TransferBufferLength &&
               !r.TransferBufferMDL &&
               r.TransferFlags == ULONG(USBD_DEFAULT_PIPE_TRANSFER | USBD_TRANSFER_DIRECTION_IN) &&
               r.Timeout == static_cast<ULONG>(token >> 32) &&
               pkt.bmRequestType.B == static_cast<UCHAR>(USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE) &&
               pkt.bRequest == USB_REQUEST_GET_FIRMWARE_STATUS &&
               pkt.wValue.W == static_cast<USHORT>(token) &&
               pkt.wIndex.W == static_cast<USHORT>(token >> 16) &&
               !pkt.wLength;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void pack_request(_Out_ _URB_CONTROL_TRANSFER_EX &r, _In_ request_header *hdr, _In_ UINT64 token);

} // namespace usbip::filter
