/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "request.h"

/*
 * UDECXUSBDEVICE never receives USB_REQUEST_SET_CONFIGURATION and USB_REQUEST_SET_INTERFACE
 * in URB_FUNCTION_CONTROL_TRANSFER because UDE handles them itself. Therefore these requests
 * are passed as USB_REQUEST_GET_FIRMWARE_STATUS stamped with a per-device random token.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::filter::pack_request(
        _Out_ _URB_CONTROL_TRANSFER_EX &r, _In_ request_header *hdr, _In_ UINT64 token)
{
        NT_ASSERT(hdr);
        NT_ASSERT(token & token_high_bit);
        NT_ASSERT(hdr->token == token);
        NT_ASSERT(is_request_function(hdr->function));

        r.Hdr.Length = sizeof(r);
        r.Hdr.Function = URB_FUNCTION_CONTROL_TRANSFER_EX;

        r.TransferBuffer = hdr;
        r.TransferBufferLength = 0;
        r.TransferBufferMDL = nullptr;

        r.TransferFlags = USBD_DEFAULT_PIPE_TRANSFER | USBD_TRANSFER_DIRECTION_IN;
        r.Timeout = static_cast<ULONG>(token >> 32);

        get_setup_packet(r) = USB_DEFAULT_PIPE_SETUP_PACKET {
                .bmRequestType{.B = static_cast<UCHAR>(USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE)},
                .bRequest = USB_REQUEST_GET_FIRMWARE_STATUS,
                .wValue{.W = static_cast<USHORT>(token)},
                .wIndex{.W = static_cast<USHORT>(token >> 16)},
        };

        NT_ASSERT(is_request(token, r));
}
