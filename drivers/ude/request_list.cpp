/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "request_list.h"
#include "trace.h"
#include "request_list.tmh"

#include "context.h"
#include "ioctl.h"
#include "wsk_context.h"
#include "device_ioctl.h"
#include "urbtransfer.h"
#include "wsk_receive.h"

#include <libdrv/ioctl.h>
#include <libdrv/lists.h>
#include <libdrv/timeout.h>
#include <libdrv/dbgcommon.h>
#include <libdrv/wdm_cpp.h>

namespace
{

using namespace usbip;
using namespace libdrv;

constexpr auto in_sent_list(_In_ const request_ctx &req)
{
        return !is_zeroed(req.entry);
}

constexpr auto in_completion_queue(_In_ const request_ctx &req)
{
        return !is_zeroed(req.completion_entry);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto& from_sent_entry(_In_ LIST_ENTRY *entry)
{
        NT_ASSERT(entry);
        return *CONTAINING_RECORD(entry, request_ctx, entry);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto& from_completion_entry(_In_ LIST_ENTRY *entry)
{
        NT_ASSERT(entry);
        return *CONTAINING_RECORD(entry, request_ctx, completion_entry);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void check_request_locked(_In_ [[maybe_unused]] const request_ctx &req)
{
        NT_ASSERT(req.device);

//      a request can only be marked cancelable after WskSend has completed and while still waiting in the sent list
        NT_ASSERT(!req.cancelable || (in_sent_list(req) && !req.send_completion_pending));

//      a timeout deadline can only be armed while the request is waiting in the sent list after WskSend completed
        NT_ASSERT(!req.timeout_due || (in_sent_list(req) && !req.send_completion_pending));

//      once a response PDU claims the request, it is removed from the sent list and unmarked cancelable
        NT_ASSERT(!req.response_in_progress || (!in_sent_list(req) && !req.cancelable));

//      terminal state is mutually exclusive with active list membership or in-flight I/O
        NT_ASSERT(!req.terminal || (!in_sent_list(req) && !req.cancelable && !req.response_in_progress));

//      if a request is currently in the completion queue, it must be terminal and have no asynchronous I/O in flight
        NT_ASSERT(!in_completion_queue(req) ||
                  (req.terminal && !req.send_completion_pending && !req.response_in_progress));
}

/*
 * requests_lock must be held.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void remove_from_sent_list_locked(_Inout_ request_ctx &req)
{
        if (in_sent_list(req)) {
                RemoveEntryList(&req.entry);
                req.entry = {};
        }
        req.timeout_due = 0;
}

/*
 * requests_lock must be held.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void arm_timeout_timer_locked(_Inout_ device_ctx &dev, _In_ ULONGLONG deadline, _In_ ULONGLONG now)
{
        NT_ASSERT(deadline);

        if (get_flag(dev.unplugged)) {
                return;
        }

        if (!dev.next_timeout || deadline < dev.next_timeout) {
                dev.next_timeout = deadline;
                auto delta = deadline > now ? deadline - now : 1ULL;
                auto due = wdm::make_timeout(static_cast<LONGLONG>(delta), wdm::period::relative);
                WdfTimerStart(dev.request_timeout_timer, due.QuadPart);
        }
}

/*
 * requests_lock must be held.
 * @return false if EvtRequestCancel already claimed the request (STATUS_CANCELLED)
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool unmark_cancelable_locked(_Inout_ device_ctx &dev, _Inout_ request_ctx &req)
{
        if (!req.cancelable) {
                return true;
        }

        auto request = get_handle(&req);
        auto st = WdfRequestUnmarkCancelable(request);

        req.cancelable = false;
        --dev.cancelable_requests;

        if (st == STATUS_CANCELLED) {
                return false;
        }

        NT_ASSERT(st == STATUS_SUCCESS);
        return true;
}

/*
 * requests_lock must be held.
 * @return true if the caller must enqueue device_ctx::request_completion_dpc.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto add_to_completion_queue_locked(_Inout_ device_ctx &dev, _Inout_ request_ctx &req)
{
        if (!req.terminal || req.cancelable || req.send_completion_pending ||
             req.response_in_progress || in_sent_list(req) || in_completion_queue(req)) {
                // a terminal request must be unlisted and not cancelable; refuse to complete otherwise
                NT_ASSERT(!req.terminal || (!in_sent_list(req) && !req.cancelable));
                return false;
        }

        bool was_empty = IsListEmpty(&dev.request_completions);
        InsertTailList(&dev.request_completions, &req.completion_entry);
        return was_empty;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void complete(_In_ WDFREQUEST request, _In_ NTSTATUS status)
{
        auto irp = WdfRequestWdmGetIrp(request);

        auto info = irp->IoStatus.Information;
        NT_ASSERT(info == WdfRequestGetInformation(request));

        auto &req = *get_request_ctx(request);

        if (!has_urb(irp)) {
                if (!NT_SUCCESS(status)) {
                        TraceUrb("seqnum %u, %!STATUS!, Information %#Ix", req.seqnum, status, info);
                }
                WdfRequestComplete(request, status);
                return;
        }

        if (!NT_SUCCESS(status)) {
                TraceUrb("seqnum %u, %!STATUS!, Information %#Ix", req.seqnum, status, info);
                UdecxUrbCompleteWithNtStatus(request, status);
                return;
        }

        auto &st = urb_from_irp(irp)->UrbHeader.Status;

        if (st == USBD_STATUS_PENDING) {
                st = USBD_STATUS_SUCCESS;
        }

        if (st) {
                TraceUrb("seqnum %u, USBD_%s, %!STATUS!, Information %#Ix",
                          req.seqnum, get_usbd_status(st), status, info);
        }

        UdecxUrbComplete(request, st);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void drain_request_completions(_Inout_ device_ctx &dev)
{
        wdf::ObjectRef dev_guard(get_handle(&dev));

        for (auto head = &dev.request_completions; ; ) {

                WDFREQUEST request;
                NTSTATUS status;
                wdf::ObjectRef req_dev_ref;
                bool counted{};

                {
                        wdm::spin_lock lck(dev.requests_lock);

                        if (IsListEmpty(head)) {
                                break;
                        }

                        auto entry = RemoveHeadList(head);
                        *entry = {};

                        auto &req = from_completion_entry(entry);
                        NT_ASSERT(!in_sent_list(req));
                        check_request_locked(req);

                        req_dev_ref.reset(req.device, false); // adopt ref
                        req.device = WDF_NO_HANDLE;

                        counted = req.counted_in_sent;
                        req.counted_in_sent = false;

                        request = get_handle(&req);
                        status = req.completion_status;
                }

                complete(request, status); // do not touch request or its context after this call

                if (counted) {
                        wdm::spin_lock lck(dev.requests_lock);
                        NT_ASSERT(dev.active_sent_requests);
                        if (--dev.active_sent_requests == 0) {
                                KeSetEvent(&dev.sent_requests_drained, IO_NO_INCREMENT, false);
                        }
                }
        }
}

_Function_class_(EVT_WDF_DPC)
_IRQL_requires_same_
_IRQL_requires_(DISPATCH_LEVEL)
void request_completion_dpc(_In_ WDFDPC dpc)
{
        auto device = static_cast<UDECXUSBDEVICE>(WdfDpcGetParentObject(dpc));
        auto &dev = *get_device_ctx(device);
        drain_request_completions(dev);
}

_Function_class_(EVT_WDF_REQUEST_CANCEL)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void cancel(_In_ WDFREQUEST request)
{
        auto &req = *get_request_ctx(request);
        auto device = req.device;
        auto dev = get_device_ctx(device);

        {
                wdm::spin_lock lck(dev->requests_lock);

                remove_from_sent_list_locked(req);
                if (req.cancelable) {
                        req.cancelable = false;
                        --dev->cancelable_requests;
                }
                check_request_locked(req);
        }

        device::send_cmd_unlink_and_cancel(device, request);
}

/*
 * requests_lock must be held.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS mark_cancelable_locked(_Inout_ device_ctx &dev, _In_ WDFREQUEST request, _Inout_ request_ctx &req)
{
        auto st = WdfRequestMarkCancelableEx(request, cancel);
        if (!NT_SUCCESS(st)) {
                remove_from_sent_list_locked(req);
                return st; // STATUS_CANCELLED if the queue is being purged
        }

        req.cancelable = true;
        ++dev.cancelable_requests;

        if (req.timeout_ms && !get_flag(dev.unplugged)) {
                auto now = KeQueryUnbiasedInterruptTime();
                auto dur = req.timeout_ms*static_cast<ULONGLONG>(wdm::msec);
                req.timeout_due = now + dur;
                arm_timeout_timer_locked(dev, req.timeout_due, now);
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
WDFREQUEST pop_expired_request(_Inout_ device_ctx &dev)
{
        auto now = KeQueryUnbiasedInterruptTime();
        ULONGLONG earliest{};

        wdm::spin_lock lck(dev.requests_lock);

        for (auto head = &dev.requests, entry = head->Flink; entry != head; ) {

                auto next = entry->Flink;

                if (auto &req = from_sent_entry(entry); !req.timeout_due) {
                        // no timeout
                } else if (req.timeout_due <= now) {
                        remove_from_sent_list_locked(req);

                        NT_ASSERT(!req.send_completion_pending);
                        NT_ASSERT(!in_completion_queue(req));

                        auto claimed = unmark_cancelable_locked(dev, req);
                        check_request_locked(req);
                        if (claimed) {
                                return get_handle(&req);
                        }
                } else if (!earliest || req.timeout_due < earliest) {
                        earliest = req.timeout_due;
                }

                entry = next;
        }

        dev.next_timeout = 0;
        if (earliest) {
                arm_timeout_timer_locked(dev, earliest, now);
        }

        return WDF_NO_HANDLE;
}

/*
 * Enforces _URB_CONTROL_TRANSFER_EX::Timeout locally. USB/IP carries no URB
 * timeout on the wire and Linux stub_rx.c submits asynchronous URBs via
 * usb_submit_urb() without a timeout, so a device that neither replies nor
 * stalls a control transfer (e.g. GET_DESCRIPTOR for MS OS String 0xEE) would
 * hang enumeration or I/O indefinitely.
 */
_Function_class_(EVT_WDF_TIMER)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void request_timeout_timer(_In_ WDFTIMER timer)
{
        auto device = static_cast<UDECXUSBDEVICE>(WdfTimerGetParentObject(timer));
        auto &dev = *get_device_ctx(device);

        while (auto request = pop_expired_request(dev)) {
                auto &req = *get_request_ctx(request);

                Trace(TRACE_LEVEL_WARNING, "dev %04x, req %04x, seqnum %u, timeout %lu ms expired",
                        ptr04x(device), ptr04x(request), req.seqnum, req.timeout_ms);

                auto st = STATUS_IO_TIMEOUT;

                if (auto urb = try_get_urb(request)) {
                        urb->UrbHeader.Status = USBD_STATUS_TIMEOUT;
                        if (has_transfer_buffer(*urb)) {
                                AsUrbTransfer(*urb).TransferBufferLength = 0;
                                UdecxUrbSetBytesCompleted(request, 0);
                        }
                        st = STATUS_SUCCESS;
                }

                device::send_cmd_unlink_and_complete(device, request, st);
        }
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::device::create_request_completion_dpc(_In_ UDECXUSBDEVICE device, _Inout_ device_ctx &dev)
{
        PAGED_CODE();

        WDF_DPC_CONFIG cfg;
        WDF_DPC_CONFIG_INIT(&cfg, request_completion_dpc);
        cfg.AutomaticSerialization = false;

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = device;

        auto st = WdfDpcCreate(&cfg, &attr, &dev.request_completion_dpc);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfDpcCreate %!STATUS!", st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::device::create_request_timeout_timer(_In_ UDECXUSBDEVICE device, _Inout_ device_ctx &dev)
{
        PAGED_CODE();

        WDF_TIMER_CONFIG cfg;
        WDF_TIMER_CONFIG_INIT(&cfg, request_timeout_timer);
        cfg.AutomaticSerialization = false;

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = device;

        auto st = WdfTimerCreate(&cfg, &attr, &dev.request_timeout_timer);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfTimerCreate %!STATUS!", st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::device::stop_request_timeout_timer(_Inout_ device_ctx &dev)
{
        PAGED_CODE();

        if (dev.request_timeout_timer) {
                WdfTimerStop(dev.request_timeout_timer, true);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::device::flush_request_completions(_Inout_ device_ctx &dev)
{
        PAGED_CODE();

        drain_request_completions(dev);
        NT_VERIFY(KeWaitForSingleObject(&dev.sent_requests_drained, Executive, KernelMode, false, nullptr) == STATUS_SUCCESS);

        if (dev.request_completion_dpc) {
                WdfDpcCancel(dev.request_completion_dpc, true);
        }
        drain_request_completions(dev);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::device::init_request_ctx(_In_ WDFREQUEST request, _In_ UDECXUSBDEVICE device)
{
        if (!(request && device)) {
                Trace(TRACE_LEVEL_ERROR, "request %04x, dev %04x", ptr04x(request), ptr04x(device));
                return STATUS_INVALID_PARAMETER;
        }

        auto req = get_request_ctx(request);
        if (!req) {
                WDF_OBJECT_ATTRIBUTES attr;
                WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, request_ctx);

                auto st = WdfObjectAllocateContext(request, &attr, reinterpret_cast<PVOID*>(&req));
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "WdfObjectAllocateContext %!STATUS!", st);
                        return st;
                }
        }

        // request can be reused, its context is not zeroed between transfers

        NT_ASSERT(!in_sent_list(*req));
        NT_ASSERT(!in_completion_queue(*req));
        NT_ASSERT(!req->send_completion_pending);
        NT_ASSERT(!req->response_in_progress);
        NT_ASSERT(!req->timeout_due);
        NT_ASSERT(!req->counted_in_sent);

        if (req->device != device) {
                WdfObjectReference(device);
                if (req->device) {
                        WdfObjectDereference(req->device);
                }
        }

        *req = request_ctx {
                .device = device,
                .completion_status = STATUS_PENDING
        };

        check_request_locked(*req);
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::device::add_request_to_sent_list(
        _Inout_ device_ctx &dev, _In_ WDFREQUEST request, _In_ seqnum_t seqnum, _In_ ULONG timeout_ms)
{
        auto &req = *get_request_ctx(request);

        NT_ASSERT(!in_sent_list(req));
        NT_ASSERT(!in_completion_queue(req));
        NT_ASSERT(req.device == get_handle(&dev));
        NT_ASSERT(!req.terminal);

        NT_ASSERT(is_valid_seqnum(seqnum));
        req.seqnum = seqnum;
        req.timeout_ms = timeout_ms;

        NT_ASSERT(!req.send_completion_pending);
        req.send_completion_pending = true;

        check_request_locked(req);

        {
                wdm::spin_lock lck(dev.requests_lock);
                NT_ASSERT(!req.counted_in_sent);
                req.counted_in_sent = true;
                if (++dev.active_sent_requests == 1) {
                        KeClearEvent(&dev.sent_requests_drained);
                }
                InsertTailList(&dev.requests, &req.entry);
        }
}

/*
 * The WDFREQUEST cannot be completed until this function clears send_completion_pending.
 * That keeps the upper URB TransferBufferMDL valid for the entire WskSend.
 *
 * @return a WdfRequestMarkCancelableEx error. The caller must issue UNLINK and
 *         finish the request for that error.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::device::on_send_complete(
        _Inout_ device_ctx &dev,
        _In_ WDFREQUEST request,
        _In_ seqnum_t seqnum,
        _In_ NTSTATUS send_status)
{
        auto &req = *get_request_ctx(request);

        auto mark_status = STATUS_SUCCESS;
        bool enqueue{};

        {
                wdm::spin_lock lck(dev.requests_lock);

                NT_ASSERT(req.seqnum == seqnum);
                NT_ASSERT(req.send_completion_pending);

                if (req.seqnum != seqnum || !req.send_completion_pending) {
                        return STATUS_SUCCESS;
                }

                req.send_completion_pending = false;

                if (!NT_SUCCESS(send_status)) {
                        remove_from_sent_list_locked(req);
                        // a response or cancellation that already owns the request has status precedence
                        if (!(req.terminal || req.response_in_progress)) {
                                req.completion_status = send_status;
                                req.terminal = true;
                        }
                } else if (req.terminal || req.response_in_progress) {
                        // RET_SUBMIT or cancellation won the race with WskSend completion
                } else if (!in_sent_list(req)) {
                        NT_ASSERT(!"!in_sent_list");
                        mark_status = STATUS_INVALID_DEVICE_STATE;
                } else {
                        mark_status = mark_cancelable_locked(dev, request, req);
                }

                enqueue = add_to_completion_queue_locked(dev, req);
                check_request_locked(req);
        }

        if (enqueue) {
                WdfDpcEnqueue(dev.request_completion_dpc);
        }

        return mark_status;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
WDFREQUEST usbip::device::find_sent_request(_Inout_ device_ctx &dev, _In_ seqnum_t seqnum)
{
        NT_ASSERT(is_valid_seqnum(seqnum));
        WDFREQUEST request = WDF_NO_HANDLE;

        wdm::spin_lock lck(dev.requests_lock);

        for (auto head = &dev.requests, entry = head->Flink; entry != head; entry = entry->Flink) {

                auto &req = from_sent_entry(entry);
                if (req.seqnum != seqnum) {
                        continue;
                }

                remove_from_sent_list_locked(req);

                NT_ASSERT(!in_completion_queue(req));

                if (unmark_cancelable_locked(dev, req)) {
                        NT_ASSERT(!req.response_in_progress);
                        req.response_in_progress = true;
                        request = get_handle(&req);
                }

                check_request_locked(req);
                break;
        }

        return request;
}

/*
 * Publish a terminal request/response state. The device completion DPC performs
 * the actual UDE completion after both response processing and WskSend are done.
 * @see Write a UDE client driver
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::device::enqueue_for_completion(_In_ WDFREQUEST request, _In_ NTSTATUS status)
{
        auto &req = *get_request_ctx(request);
        auto &dev = *get_device_ctx(req.device);

        bool enqueue{};

        {
                wdm::spin_lock lck(dev.requests_lock);

                if (req.response_in_progress) {
                        req.response_in_progress = false;
                        NT_ASSERT(!req.terminal);
                }

                if (!req.terminal) { // preserve an earlier terminal owner
                        req.completion_status = status; // the claimed response supplies the completion status
                        req.terminal = true;
                }

                enqueue = add_to_completion_queue_locked(dev, req);
                check_request_locked(req);
        }

        if (enqueue) {
                WdfDpcEnqueue(dev.request_completion_dpc);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::device::cancel_all_sent_requests(_Inout_ device_ctx &dev, _In_ NTSTATUS status)
{
        bool enqueue{};

        {
                wdm::spin_lock lck(dev.requests_lock);

                for (auto head = &dev.requests; !IsListEmpty(head); ) {

                        auto entry = RemoveHeadList(head);
                        *entry = {};

                        auto &req = from_sent_entry(entry);
                        req.timeout_due = 0;

                        if (unmark_cancelable_locked(dev, req)) {
                                if (!req.terminal) {
                                        req.completion_status = status;
                                        req.terminal = true;
                                }
                                if (add_to_completion_queue_locked(dev, req)) {
                                        enqueue = true;
                                }
                        }

                        check_request_locked(req);
                }

                dev.next_timeout = 0;
        }

        if (enqueue) {
                WdfDpcEnqueue(dev.request_completion_dpc);
        }
}
