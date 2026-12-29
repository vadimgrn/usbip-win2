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
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS create_request_timeout_timer(_In_ UDECXUSBDEVICE device, _Inout_ device_ctx &dev);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void stop_request_timeout_timer(_Inout_ device_ctx &dev);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void flush_request_completions(_Inout_ device_ctx &dev);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS init_request_ctx(_In_ WDFREQUEST request, _In_ UDECXUSBDEVICE device);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void add_request_to_sent_list(
        _Inout_ device_ctx &dev, _In_ WDFREQUEST request, _In_ seqnum_t seqnum, _In_ ULONG timeout_ms = 0);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
seqnum_t on_send_complete(
        _Inout_ device_ctx &dev, _In_ WDFREQUEST request, _In_ seqnum_t seqnum, _In_ NTSTATUS send_status);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
WDFREQUEST find_sent_request(_Inout_ device_ctx &dev, _In_ seqnum_t seqnum);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
WDFREQUEST complete_unlinked_request(
        _Inout_ device_ctx &dev, _In_ seqnum_t unlink_seqnum, _In_ NTSTATUS status = STATUS_CANCELLED);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void enqueue_for_completion(_In_ WDFREQUEST request, _In_ NTSTATUS status);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void cancel_all_sent_requests(_Inout_ device_ctx &dev, _In_ NTSTATUS status = STATUS_DEVICE_NOT_CONNECTED);

} // namespace usbip::device
