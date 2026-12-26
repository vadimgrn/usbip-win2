/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "network.h"
#include "trace.h"
#include "network.tmh"

#include "urbtransfer.h"

#include <usbip/proto.h>
#include <usbip/proto_op.h>

#include <libdrv/dbgcommon.h>
#include <libdrv/timeout.h>
#include <libdrv/usbd_helper.h>

#include <libusbip/src/op_common.h>

namespace
{

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS make_wait_options(
        _In_ const usbip::io_abort &abort,
        _Out_ LARGE_INTEGER &rel_timeout,
        _Out_ wsk::wait_options &opt)
{
        PAGED_CODE();
        rel_timeout = {};
        opt = {
                .abort_events = abort.events,
                .abort_cnt = abort.events_cnt,
        };

        if (abort.deadline) {
                auto now = KeQueryUnbiasedInterruptTime();
                if (now >= abort.deadline) {
                        return STATUS_IO_TIMEOUT;
                }
                rel_timeout = wdm::make_timeout(static_cast<LONGLONG>(abort.deadline - now), wdm::period::relative);
                opt.timeout = &rel_timeout;
        }

        return STATUS_SUCCESS;
}

} // namespace

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::send(
        _In_ SOCKET *sock, _In_ memory pool, _In_ void *data, _In_ ULONG len, _In_ const io_abort &abort)
{
        PAGED_CODE();
        Mdl mdl(data, len);

        auto st = pool == memory::nonpaged ? mdl.prepare_nonpaged() : mdl.prepare_paged(IoReadAccess);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        LARGE_INTEGER rel_timeout;
        wsk::wait_options opt;
        st = make_wait_options(abort, rel_timeout, opt);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        WSK_BUF buf{ .Mdl = mdl.get(), .Length = len };
        return send(sock, &buf, WSK_FLAG_NODELAY, opt);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::recv(
        _In_ SOCKET *sock, _In_ memory pool, _Inout_ void *data, _In_ ULONG len, _In_ const io_abort &abort)
{
        PAGED_CODE();
        Mdl mdl(data, len);

        auto st = pool == memory::nonpaged ? mdl.prepare_nonpaged() : mdl.prepare_paged(IoWriteAccess);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        LARGE_INTEGER rel_timeout;
        wsk::wait_options opt;
        st = make_wait_options(abort, rel_timeout, opt);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        WSK_BUF buf{ .Mdl = mdl.get(), .Length = len };
        return receive(sock, &buf, 0, nullptr, opt);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED USBIP_STATUS usbip::recv_op_common(
        _In_ SOCKET *sock, _In_ UINT16 expected_code, _In_ const io_abort &abort)
{
        PAGED_CODE();

        op_common r{};
        auto st = recv(sock, memory::stack, &r, sizeof(r), abort);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "Receive %!STATUS!", st);
                return st;
        }
        byteswap(r);

        if (r.version != USBIP_VERSION) {
                Trace(TRACE_LEVEL_ERROR, "version(%#x) != expected(%#x)", r.version, USBIP_VERSION);
                return USBIP_ERROR_VERSION;
        }

        if (r.code != expected_code) {
                Trace(TRACE_LEVEL_ERROR, "code(%#x) != expected(%#x)", r.code, expected_code);
                return USBIP_ERROR_PROTOCOL;
        }

        auto op_st = static_cast<op_status_t>(r.status);
        if (op_st) {
                Trace(TRACE_LEVEL_ERROR, "code %#x, %!op_status_t!", r.code, op_st);
        }
        return op_status_error(op_st);
}

/*
 * Prepares an MDL for the URB transfer buffer.
 *
 * An URB may supply TransferBufferMDL, TransferBuffer, or both pointing to the same buffer.
 * When TransferBufferMDL is present, it is preferred since its pages are already locked down;
 * a partial MDL is constructed to reference the locked pages without taking ownership of or
 * modifying the caller-owned MDL.
 *
 * For bare TransferBuffer, MmProbeAndLockPages is used to construct a locked MDL (using
 * MmBuildMdlForNonPagedPool triggers Driver Verifier bugcheck 0xC4 / 0x140). Because URB transfer
 * buffers are contractually resident (nonpageable), calling MmProbeAndLockPages at DISPATCH_LEVEL
 * is valid and compliant with WDK rules.
 *
 * A chained TransferBufferMDL (Windows may pass it even when the URB function is not
 * *_USING_CHAINED_MDL because GUID_USB_CAPABILITY_CHAINED_MDLS is reported) is described
 * by a chain of partial MDLs, one per source element, without mapping into linear system VA.
 *
 * @param mdl output Mdl wrapper
 * @param mdl_size pass URB_BUF_LEN to use TransferBufferLength, real value must not exceed TransferBufferLength
 * @param operation IoReadAccess (OUT transfer) or IoWriteAccess (IN transfer)
 * @param urb the URB containing the transfer buffer
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::make_transfer_buffer_mdl(
        _Inout_ Mdl &mdl, _In_ ULONG mdl_size, _In_ LOCK_OPERATION operation, _In_ const URB &urb)
{
        NT_ASSERT(!mdl);
        auto &r = AsUrbTransfer(urb);

        if (mdl_size == URB_BUF_LEN) {
                mdl_size = r.TransferBufferLength;
        } else if (mdl_size > r.TransferBufferLength) {
                return STATUS_INVALID_PARAMETER;
        }

        if (!mdl_size) {
                return STATUS_SUCCESS;
        }

        if (auto head = r.TransferBufferMDL) { // preferable case because it is locked-down, can be a chain

                auto total_len = libdrv::size(head);
                auto len = static_cast<ULONG>(min(total_len, MAXULONG));

                if (!len || (len < mdl_size && operation == IoReadAccess)) {
                        Trace(TRACE_LEVEL_ERROR, "MDL size %lu < mdl_size(%lu)", len, mdl_size);
                        return STATUS_BUFFER_TOO_SMALL;
                }

                // The caller may have asked for more than this MDL (chain) covers (e.g. Mm partial-final-cluster
                // paging IO where cdrom.sys rounded URB.TransferBufferLength up to a sector). Build partial MDL(s)
                // on what is actually locked down; the caller is responsible for chaining a gap MDL.
                mdl = Mdl(head, 0, min(len, mdl_size));

                // partial MDLs inherit the parent's locked layout and require no secondary pool updates
                return mdl ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
        }

        if (!r.TransferBuffer) {
                Trace(TRACE_LEVEL_ERROR, "TransferBuffer and TransferBufferMDL are NULL");
                return STATUS_INVALID_PARAMETER;
        }

        // TransferBuffer is contractually resident/nonpageable memory, so MmProbeAndLockPages can be called at DISPATCH_LEVEL
        mdl = Mdl(r.TransferBuffer, mdl_size);

        auto st = mdl.prepare_paged(operation); // calls MmProbeAndLockPages
        if (!NT_SUCCESS(st)) {
                mdl.reset();
        }
        return st;
}

/*
 * wsk::close() does not free SOCKET and wsk::free() is not called here.
 * Retaining SOCKET alive solves the issue with possible send/receive calls after closing.
 * Now such calls return an error and are thread-safe (send/receive/.../close can be executed concurrently).
 *
 * Pass abortive = true (WSK_FLAG_ABORTIVE) on system shutdown so WskDisconnect sends TCP RST
 * and completes immediately without waiting for a peer ACK or draining outbound data.
 * A graceful FIN disconnect (flags = 0) waits synchronously without a timeout and could stall
 * IRP_MJ_SHUTDOWN if the server or network is unreachable. Because the USB/IP protocol has no
 * wire-level detach PDU, TCP RST triggers the same server-side connection teardown and device
 * release as FIN.
 *
 * Can be called several times.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::close_socket(_In_ SOCKET *sock, _In_ bool abortive)
{
        PAGED_CODE();

        if (!sock) {
                return false;
        }

        auto st = disconnect(sock, nullptr, abortive ? WSK_FLAG_ABORTIVE : 0);
        if (!NT_SUCCESS(st)) { // close must be called anyway
                Trace(TRACE_LEVEL_ERROR, "disconnect %!STATUS!", st);
        }

        st = close(sock);
        if (!NT_SUCCESS(st)) { // further calls must return STATUS_NOT_SUPPORTED
                Trace(TRACE_LEVEL_ERROR, "close %!STATUS!", st);
                return false;
        }

        NT_ASSERT(send(sock, static_cast<WSK_BUF*>(nullptr), 0, static_cast<IRP*>(nullptr)) == STATUS_NOT_SUPPORTED);
        NT_ASSERT(receive(sock, static_cast<WSK_BUF*>(nullptr), 0, static_cast<IRP*>(nullptr)) == STATUS_NOT_SUPPORTED);
        NT_ASSERT(disconnect(sock, static_cast<WSK_BUF*>(nullptr), 0) == STATUS_NOT_SUPPORTED);
        NT_ASSERT(close(sock) == STATUS_NOT_SUPPORTED);

        return true;
}

/**
 * Advanced network drivers sometimes set SO_RCVBUF to exactly 0.
 * Purpose: This bypasses the intermediate Ancillary Function Driver (AFD.sys) kernel copying buffers entirely.
 * Requirement: You should only do this if your WSK driver is actively utilizing standard,
 * asynchronous WskReceive IRP pipelines instead of event callbacks. By bypassing the internal kernel buffer,
 * the network card will directly copy incoming packet payloads into the explicit MDL (Memory Descriptor List)
 * memory buffers provided by your pending IRPs.
 *
 * The Problem:
 * When SO_RCVBUF is 0, TCP cannot slide its window or acknowledge packets unless an explicit WSK
 * receive IRP is actively pending. During the precise fraction of a millisecond where your driver
 * is executing step 2 (processing the header and parsing the URB), there is no pending receive IRP.
 * Because AFD.sys has no buffer to absorb incoming stream data during that window, the local TCP stack
 * will freeze its advertised window size to 0, choking the network sender and stalling the connection
 * pipeline.
 *
 * @param size pass zero to bypasses AFD.sys copying completely
 */
_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS usbip::set_recvbuf_size(_In_ SOCKET *sock, _In_ ULONG size)
{
        PAGED_CODE();
        return control(sock, WskSetOption, SO_RCVBUF, SOL_SOCKET,
                       sizeof(size), &size, 0, nullptr, nullptr, true, nullptr);
}
