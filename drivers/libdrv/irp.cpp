/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "irp.h"

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS libdrv::ForwardIrp(_In_ DEVICE_OBJECT *devobj, _In_ IRP *irp)
{
        NT_ASSERT(devobj);
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(devobj, irp);
}

/*
 * A caller must complete the IRP after this call.
 *
 * IoForwardIrpSynchronously only returns FALSE if no next stack location is available in the IRP.
 * This means your driver is at the bottom of the device stack, or the IRP was poorly constructed
 * by the sender. Because the function failed, the IRP was never passed down, and you are
 * responsible for handling its failure lifecycle.
 */
_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS libdrv::ForwardIrpSynchronously(_In_ DEVICE_OBJECT *devobj, _In_ IRP *irp)
{
        PAGED_CODE();
        NT_ASSERT(devobj);

        auto &status = irp->IoStatus.Status;

        if (!IoForwardIrpSynchronously(devobj, irp)) {
                status = STATUS_INVALID_DEVICE_REQUEST;
                irp->IoStatus.Information = 0;
        }

        return status;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS libdrv::CompleteRequest(_In_ IRP *irp, _In_ NTSTATUS status)
{
        irp->IoStatus.Status = status;
        CompleteRequest(irp);
        return status;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS libdrv::sync_irp::ctor(_In_ CCHAR StackSize, _In_ bool ChargeQuota)
{
        if (*this) {
                return STATUS_ALREADY_INITIALIZED;
        }

        if (StackSize < 1) {
                return STATUS_INVALID_PARAMETER;
        }

        m_irp = IoAllocateIrp(StackSize, ChargeQuota);
        if (!m_irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        KeInitializeEvent(&m_event, SynchronizationEvent, false);
        set_completion_routine();

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void libdrv::sync_irp::dtor()
{
        if (auto &irp = m_irp) {
                IoFreeIrp(irp);
                irp = nullptr;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void libdrv::sync_irp::reset()
{
        if (*this) {
                IoReuseIrp(m_irp, STATUS_SUCCESS);
                KeClearEvent(&m_event);
                set_completion_routine();
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS libdrv::sync_irp::completion(_In_ DEVICE_OBJECT*, _In_ IRP*, _In_ void *context)
{
        auto &self = *static_cast<sync_irp*>(context);
        KeSetEvent(&self.m_event, IO_NO_INCREMENT, false);
        return StopCompletion;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS libdrv::sync_irp::wait_for_completion(_Inout_ NTSTATUS &status)
{
        PAGED_CODE();
        return wait_for_completion(status, 0, nullptr, nullptr);
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS libdrv::sync_irp::wait_for_completion(
        _Inout_ NTSTATUS &status,
        _In_ ULONG abort_cnt,
        _In_reads_opt_(abort_cnt) KEVENT* const *abort_events,
        _In_opt_ LARGE_INTEGER *timeout)
{
        PAGED_CODE();

        if (!*this) {
                return status = STATUS_INVALID_DEVICE_STATE;
        }

        if (status != STATUS_PENDING) {
                return status;
        }

        PVOID objects[3] { &m_event };
        ULONG count = 1;

        NT_ASSERT(abort_cnt <= ARRAYSIZE(objects) - 1);
        for (ULONG i = 0; i < abort_cnt && count < ARRAYSIZE(objects); ++i) {
                if (abort_events && abort_events[i]) {
                        objects[count++] = abort_events[i];
                }
        }

        NTSTATUS st;
        if (count == 1 && !timeout) {
                st = KeWaitForSingleObject(&m_event, Executive, KernelMode, false, nullptr);
        } else {
                st = KeWaitForMultipleObjects(count, objects, WaitAny, Executive, KernelMode, false, timeout, nullptr);
        }

        if (st == STATUS_WAIT_0) {
                status = m_irp->IoStatus.Status;
                return status;
        }

        // Cancel and wait unconditionally for m_event so callers' stack MDLs remain valid until completion.
        IoCancelIrp(m_irp);
        NT_VERIFY(KeWaitForSingleObject(&m_event, Executive, KernelMode, false, nullptr) == STATUS_SUCCESS);

        status = st == STATUS_TIMEOUT ? STATUS_IO_TIMEOUT :
                 (st >= STATUS_WAIT_1 && st < static_cast<NTSTATUS>(STATUS_WAIT_0 + count)) ? STATUS_CANCELLED : st;
        return status;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS libdrv::device_io_control(
        _In_ DEVICE_OBJECT *devobj, _In_ ULONG ioctl_code,
        _In_reads_bytes_opt_(in_len) void *in_buf, _In_ ULONG in_len,
        _Out_writes_bytes_opt_(out_len) void *out_buf, _In_ ULONG out_len,
        _In_ bool internal)
{
        PAGED_CODE();
        NT_ASSERT(devobj);

        KEVENT event;
        KeInitializeEvent(&event, NotificationEvent, false);

        IO_STATUS_BLOCK iost{};

        auto irp = IoBuildDeviceIoControlRequest(ioctl_code, devobj,
                        in_buf, in_len, out_buf, out_len, internal, &event, &iost);

        if (!irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        auto st = IoCallDriver(devobj, irp);

        if (st == STATUS_PENDING) {
                NT_VERIFY(KeWaitForSingleObject(&event, Executive, KernelMode, false, nullptr) == STATUS_SUCCESS);
                st = iost.Status;
        }

        if (NT_SUCCESS(st) && iost.Information != out_len) {
                st = STATUS_INFO_LENGTH_MISMATCH;
        }

        return st;
}
