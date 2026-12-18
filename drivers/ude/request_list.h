/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <usbip/proto.h>
#include <libdrv/wdf_cpp.h>

#include <usb.h>
#include <wdfusb.h>
#include <UdeCx.h>

namespace usbip
{
        struct device_ctx;
        struct wsk_context;
}

namespace usbip::device
{

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS create_request_completion_dpc(_In_ UDECXUSBDEVICE device, _Inout_ device_ctx &dev);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS init_request_ctx(_In_ WDFREQUEST request, _In_ UDECXUSBENDPOINT endpoint);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void add_request_to_sent_list(_Inout_ device_ctx &dev, _In_ WDFREQUEST request, _In_ seqnum_t seqnum);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS on_send_complete(
        _Inout_ device_ctx &dev, _In_ WDFREQUEST request, _In_ seqnum_t seqnum, _In_ NTSTATUS send_status);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
WDFREQUEST find_sent_request(_Inout_ device_ctx &dev, _In_ seqnum_t seqnum);

/*
 * Claim a known request that is waiting for USBIP_RET_SUBMIT, the same way
 * find_sent_request claims a request by seqnum. Used by the control transfer
 * timeout DPC; the caller must complete the returned request with the status
 * it wants the URB to have. @return true if the request has been claimed.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool claim_sent_request(_Inout_ device_ctx &dev, _In_ WDFREQUEST request);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void enqueue_for_completion(_In_ WDFREQUEST request, _In_ NTSTATUS status);

} // namespace usbip::device
