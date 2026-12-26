/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "wsk_receive_events.h"
#include "trace.h"
#include "wsk_receive_events.tmh"

#include "context.h"
#include "network.h"
#include "device.h"
#include "ring_buffer.h"
#include "wsk_context.h"
#include "wsk_receive.h"
#include "request_list.h"

#include <libdrv/pdu.h>

namespace
{

using namespace usbip;
using namespace libdrv;

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool process_pdu(
        _In_ UDECXUSBDEVICE device, _Inout_ device_ctx &dev, _Inout_ ring_buffer &rb,
        _In_ const header &hdr, _In_ size_t pdu_size)
{
        auto request = ret_command(hdr, dev);
        if (!request) {
                rb.skip(pdu_size);
                return true;
        }

        auto expected = rb.size() - pdu_size;
        rb.skip(sizeof(hdr));

        wsk_context ctx {
                .dev = &dev,
                .request = request,
                .hdr = hdr
        };

        auto st = ret_submit(ctx); // must consume payload

        auto ok = rb.size() == expected;
        if (!ok) [[unlikely]] {
                Trace(TRACE_LEVEL_ERROR, "dev %04x, ring buffer size %Iu != %Iu",
                                          ptr04x(device), rb.size(), expected);
                if (NT_SUCCESS(st)) {
                        st = STATUS_INVALID_BUFFER_SIZE;
                }
        }

        device::enqueue_for_completion(request, st);
        return ok;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto received(_In_ UDECXUSBDEVICE device, _Inout_ device_ctx &dev, _In_ const char *data, _In_ size_t len)
{
        NT_ASSERT(len);

        header hdr;
        ring_buffer rb(dev.recv_buf);
        NT_ASSERT(rb.capacity() >= sizeof(hdr));

        for (auto has_hdr = rb.peek(hdr); len || has_hdr; has_hdr = rb.peek(hdr)) {

                if (auto n = rb.write(data, len)) {
                        data += n;
                        len -= n;
                        if (!has_hdr) {
                                has_hdr = rb.peek(hdr);
                        }
                }

                if (!has_hdr) {
                        break;
                }

                if (!validate(hdr)) [[unlikely]] {
                        return false;
                }

                size_t pdu_size;
                if (!get_total_size(pdu_size, hdr)) [[unlikely]] {
                        Trace(TRACE_LEVEL_ERROR, "dev %04x, invalid PDU", ptr04x(device));
                        return false;
                }

                if (rb.capacity() < pdu_size) [[unlikely]] {

                        auto st = realloc(dev.recv_buf, pdu_size);
                        if (!NT_SUCCESS(st)) {
                                return false;
                        }

                        rb = ring_buffer(dev.recv_buf);
                        TraceDbg("dev %04x, ring buffer capacity %Iu", ptr04x(device), rb.capacity());

                        if (auto n = rb.write(data, len)) {
                                data += n;
                                len -= n;
                        }
                }

                if (rb.size() < pdu_size) {
                        break;
                }

                if (!process_pdu(device, dev, rb, hdr, pdu_size)) [[unlikely]] {
                        return false;
                }
        }

        return !len;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void schedule_async_reattach(_In_ UDECXUSBDEVICE device, _Inout_ device_ctx &dev)
{
        if (!set_flag(dev.recv_aborted) && !get_flag(dev.unplugged)) {
                TraceDbg("dev %04x, detaching", ptr04x(device));
                device::async_detach_and_delete(device, true);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
_Must_inspect_result_
auto wsk_receive(
        _In_opt_ void *SocketContext, _In_ ULONG Flags,
        _In_opt_ _WSK_DATA_INDICATION *DataIndication,
        _In_ SIZE_T BytesIndicated, _Inout_ SIZE_T *BytesAccepted)
{
        *BytesAccepted = 0;

        auto ext = static_cast<device_ctx_ext*>(SocketContext);
        auto &dev = *ext->ctx;
        auto device = get_handle(&dev);

        if (WPP_LEVEL_FLAGS_ENABLED(TRACE_LEVEL_VERBOSE, FLAG_WSK)) {
                char buf[wsk::RECEIVE_EVENT_FLAGS_BUFSZ];
                TraceWSK("dev %04x, BytesIndicated %Iu, Flags[%s]", ptr04x(device),
                          BytesIndicated, wsk::ReceiveEventFlags(buf, sizeof(buf), Flags));
        }

        if (get_flag(dev.unplugged) || get_flag(dev.recv_aborted)) {
                *BytesAccepted = BytesIndicated;
                return STATUS_SUCCESS;
        }

        if (!DataIndication) [[unlikely]] { // the socket must be closed ASAP, WSK_EVENT_DISCONNECT will not be called
                schedule_async_reattach(device, dev);
                return STATUS_SUCCESS;
        }

        for (auto di = DataIndication; di; di = di->Next) {

                auto &buf = di->Buffer;

                auto offset = buf.Offset; // only for the first MDL block
                auto length = buf.Length;

                for (auto mdl = buf.Mdl; mdl && length; mdl = mdl->Next) {

                        auto mdl_len = MmGetMdlByteCount(mdl);
                        if (offset >= mdl_len) {
                                offset -= mdl_len;
                                continue;
                        }

                        const ULONG priority = NormalPagePriority | MdlMappingNoExecute;

                        auto addr = (const char*)MmGetSystemAddressForMdlSafe(mdl, priority);
                        if (!addr) [[unlikely]] {
                                Trace(TRACE_LEVEL_ERROR, "MmGetSystemAddressForMdlSafe error");
                                schedule_async_reattach(device, dev);
                                *BytesAccepted = BytesIndicated;
                                return STATUS_SUCCESS;
                        }

                        SIZE_T len = mdl_len - offset;
                        len = min(len, length);

                        if (!received(device, dev, addr + offset, len)) [[unlikely]] {
                                schedule_async_reattach(device, dev);
                                *BytesAccepted = BytesIndicated;
                                return STATUS_SUCCESS;
                        }

                        *BytesAccepted += len;
                        length -= len;
                        offset = 0;
                }
        }

        NT_ASSERT(*BytesAccepted == BytesIndicated);
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
_Must_inspect_result_
auto wsk_disconnect(_In_opt_ void *SocketContext, _In_ ULONG Flags)
{
        auto ext = static_cast<device_ctx_ext*>(SocketContext);
        auto &dev = *ext->ctx;
        auto device = get_handle(&dev);

        {
                char buf[wsk::DISCONNECT_EVENT_FLAGS_BUFSZ];
                TraceDbg("dev %04x, Flags[%s]", ptr04x(device), wsk::DisconnectEventFlags(buf, sizeof(buf), Flags));
        }

        schedule_async_reattach(device, dev);
        return STATUS_SUCCESS;
}

constexpr ULONG wsk_events[] {WSK_EVENT_RECEIVE, WSK_EVENT_DISCONNECT};
constexpr ULONG wsk_event_mask = WSK_EVENT_RECEIVE | WSK_EVENT_DISCONNECT;

const WSK_CLIENT_CONNECTION_DISPATCH g_dispatch
{
        .WskReceiveEvent = wsk_receive,
        .WskDisconnectEvent = wsk_disconnect
};

} // namespace


const void *usbip::events::wsk_dispatch = &g_dispatch;

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::events::start_receive_data(_In_ UDECXUSBDEVICE device)
{
        PAGED_CODE();
        auto &dev = *get_device_ctx(device);

        auto st = realloc(dev.recv_buf, 1); // single page, for the beginning
        if (!NT_SUCCESS(st)) {
                return st;
        }

        st = wsk::event_callback_control(dev.sock(), wsk_event_mask, false);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "event_callback_control %!STATUS!", st);
                free(dev.recv_buf);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED wdm::object_reference usbip::events::stop_receive_data(
        _In_ UDECXUSBDEVICE device, _Inout_ bool &socket_closed, _In_ bool abortive)
{
        PAGED_CODE();
        auto &dev = *get_device_ctx(device);

        if (auto sock = dev.sock()) {
                for (auto evt: wsk_events) {
                        auto st = wsk::event_callback_control(sock, WSK_EVENT_DISABLE | evt, true);
                        if (!NT_SUCCESS(st)) {
                                Trace(TRACE_LEVEL_ERROR, "event_callback_control(%#x) %!STATUS!", evt, st);
                        }
                }
        }

        socket_closed = close_socket(dev.sock(), abortive);

        if (auto &buf = dev.recv_buf) {
                TraceDbg("ring buffer capacity %Iu", buf->capacity);
                free(buf);
        }

        return wdm::object_reference();
}
