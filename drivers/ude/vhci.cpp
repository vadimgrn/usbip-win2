/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "vhci.h"
#include "trace.h"
#include "vhci.tmh"

#include "driver.h"
#include "device.h"
#include "vhci_ioctl.h"
#include "persistent.h"
#include "isolation.h"
#include "volume_isolation.h"

#include <libdrv/irp.h>
#include <libdrv/rundown.h>
#include <libdrv/wdm_cpp.h>
#include <libdrv/utils.h>
#include <libdrv/security.h>

#include <resources/messages.h>
#include <ntstrsafe.h>
#include <usbiodef.h>

extern "C" {
  #include <usbdlib.h>
}

namespace
{

using namespace usbip;
using namespace libdrv;

struct shutdown_ctx
{
        WDFDEVICE vhci;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(shutdown_ctx, get_shutdown_ctx)

/*
 * Not PAGED: EvtDestroyCallback on a WDFDEVICE can run at DISPATCH_LEVEL.
 */
_Function_class_(EVT_WDF_OBJECT_CONTEXT_DESTROY)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void shutdown_device_destroy(_In_ WDFOBJECT object)
{
        auto &sctx = *get_shutdown_ctx(object);
        if (auto &vhci = sctx.vhci) {
                WdfObjectDereference(vhci);
                vhci = WDF_NO_HANDLE;
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void delete_shutdown_device(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();
        auto &ctx = *get_vhci_ctx(vhci);

        if (auto dev = static_cast<WDFDEVICE>(InterlockedExchangePointer(
                        reinterpret_cast<void* volatile*>(&ctx.shutdown.device), nullptr))) {
                WdfObjectDelete(dev);
                ExWaitForRundownProtectionRelease(&ctx.shutdown.rundown);
        }
}

/*
 * WDF calls the callback at PASSIVE_LEVEL if object's handle type is WDFDEVICE.
 */
_Function_class_(EVT_WDF_DEVICE_CONTEXT_CLEANUP)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void vhci_cleanup(_In_ WDFOBJECT object)
{
        PAGED_CODE();
        TraceDbg("%04x", ptr04x(object));

        auto vhci = static_cast<WDFDEVICE>(object);
        auto &ctx = *get_vhci_ctx(vhci);

        set_flag(ctx.removing); // used to set earlier
        KeSetEvent(&ctx.removing_event, IO_NO_INCREMENT, false);

        delete_shutdown_device(vhci);

        session::unregister_volume_notification(vhci); // stop_volume_notification is redundant
        session::unregister_session_notification(vhci);

        NT_ASSERT(IsListEmpty(&ctx.reattach.requests));
        NT_ASSERT(!ctx.reattach.active_cnt);

        unique_ptr{ctx.ports.devices}; // destroy
        ctx.ports.devices = nullptr;

        ctx.ports.max_per_user = 0;
        ctx.ports.usb2 = 0;
        ctx.ports.total = 0;
}

_Function_class_(EVT_WDF_IO_QUEUE_IO_CANCELED_ON_QUEUE)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void NTAPI canceled_on_queue(_In_ WDFQUEUE, _In_ WDFREQUEST request)
{
        TraceDbg("read request %04x", ptr04x(request));
        WdfRequestComplete(request, STATUS_CANCELLED);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_read_queue(_Out_ WDFQUEUE &queue, _In_ WDF_OBJECT_ATTRIBUTES &attr, _In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        WDF_IO_QUEUE_CONFIG cfg;
        WDF_IO_QUEUE_CONFIG_INIT(&cfg, WdfIoQueueDispatchManual);
        cfg.PowerManaged = WdfFalse;
        cfg.EvtIoCanceledOnQueue = canceled_on_queue;

        auto st = WdfIoQueueCreate(vhci, &cfg, &attr, &queue);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfIoQueueCreate %!STATUS!", st);
        } else {
                TraceDbg("vhci %04x, queue %04x", ptr04x(vhci), ptr04x(queue));
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_usb_ports_cnt(_In_ int def_cnt, _In_opt_ WDFKEY key)
{
        PAGED_CODE();

        struct {
                enum { usb3, usb2 };
                int cnt[2];
        } v {def_cnt, def_cnt};

        if (!key) {
                return v;
        }

        struct {
                UNICODE_STRING name;
                int &value;
        } const params[] = {
                { RTL_CONSTANT_STRING(L"NumberOfUsb20Ports"), v.cnt[v.usb2] },
                { RTL_CONSTANT_STRING(L"NumberOfUsb30Ports"), v.cnt[v.usb3] },
        };

        for (auto& [name, value]: params) {
                ULONG val;
                auto st = WdfRegistryQueryULong(key, &name, &val);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_VERBOSE, "WdfRegistryQueryULong(%!USTR!) %!STATUS!", &name, st);
                } else {
                        value = val <= MAXINT ? static_cast<int>(val) : MAXINT;
                }
        }

        return v;
}

/*
 * Ports number cannot be zero and total ports number cannot exceed MAX_HUB_PORTS.
 * @see include/usbip/consts.h, MAX_HUB_PORTS
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void set_usb_ports_cnt(_Inout_ int &usb2_ports, _Inout_ int &usb3_ports, _In_opt_ WDFKEY key)
{
        PAGED_CODE();

        enum { MIN_PORTS = 1, DEF_PORTS = 30, MAX_PORTS = MAX_HUB_PORTS - 1, MAX_TOTAL_PORTS = MAX_HUB_PORTS };
        auto v = get_usb_ports_cnt(DEF_PORTS, key);

        for (int total = 0; auto &n: v.cnt) {

                n = min(MAX_PORTS, max(MIN_PORTS, n));

                if (total + n > MAX_TOTAL_PORTS) {
                        n = MAX_TOTAL_PORTS - total;
                }

                NT_ASSERT(n >= MIN_PORTS);
                NT_ASSERT(n <= MAX_PORTS);

                total += n;
                NT_ASSERT(total <= MAX_TOTAL_PORTS);
        }

        usb2_ports = v.cnt[v.usb2];
        usb3_ports = v.cnt[v.usb3];
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED int get_max_user_ports(_In_ int devices_cnt, _In_opt_ WDFKEY key)
{
        PAGED_CODE();
        NT_ASSERT(devices_cnt > 0);

        enum { DEF_MAX = 8 };
        ULONG cnt = DEF_MAX;

        if (key) {
                DECLARE_CONST_UNICODE_STRING(name, L"MaxPortsPerUser");
                ULONG val;
                auto st = WdfRegistryQueryULong(key, &name, &val);
                if (NT_SUCCESS(st) && val) {
                        cnt = val;
                }
        }

        return static_cast<int>(min(cnt, static_cast<ULONG>(devices_cnt)));
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto alloc_devices(_Inout_ vhci_ctx &vhci, _In_opt_ WDFKEY key)
{
        PAGED_CODE();

        int usb2_ports{};
        int usb3_ports{};
        set_usb_ports_cnt(usb2_ports, usb3_ports, key);

        auto n = usb2_ports + usb3_ports;
        NT_ASSERT(n > 0);

        unique_ptr ptr(NonPagedPoolNx, n*sizeof(*vhci.ports.devices));
        if (!ptr) {
                Trace(TRACE_LEVEL_ERROR, "Cannot allocate array UDECXUSBDEVICE[%d]", n);
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        vhci.ports.max_per_user = get_max_user_ports(n, key);
        vhci.ports.usb2 = usb2_ports;
        vhci.ports.total = n;
        vhci.ports.devices = ptr.release<UDECXUSBDEVICE>();

        Trace(TRACE_LEVEL_INFORMATION, "usb2 ports %d, UDECXUSBDEVICE[%d], max_user_ports %d",
                                        vhci.ports.usb2, vhci.ports.total, vhci.ports.max_per_user);

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_target_self(_Out_ WDFIOTARGET &target, _In_ WDF_OBJECT_ATTRIBUTES &attr, _In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        auto st = WdfIoTargetCreate(vhci, &attr, &target);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfIoTargetCreate %!STATUS!", st);
                return st;
        }

        auto fdo = WdfDeviceWdmGetDeviceObject(vhci);

        WDF_IO_TARGET_OPEN_PARAMS params;
        WDF_IO_TARGET_OPEN_PARAMS_INIT_EXISTING_DEVICE(&params, fdo);

        st = WdfIoTargetOpen(target, &params);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfIoTargetOpen %!STATUS!", st);
        }
        return st;
}

/*
total = 0
max_total = 2*60*60 # two hours

delay = 30 # ReattachFirstDelay
max_delay = 8*60 # ReattachMaxDelay

for i in range(1000): # ReattachMaxAttempts
        total = total + delay
        if total > max_total:
            break

        hours = int(total/(60*60))

        mins = int((total - 60*60*hours)/60)
        assert mins < 60

        secs = total - 60*60*hours - 60*mins
        assert secs < 60

        print(f"{i}, delay={delay}s, total={total}s -> {hours}h, {mins}m, {secs}s")

        if delay != max_delay:
                delay = int(3*delay/2) # get_delay()
                if delay > max_delay:
                        delay = max_delay
 */
constexpr auto get_max_attach_attempts(
        unsigned int first_delay, unsigned int max_delay, unsigned int max_total_delay)
{
        auto cnt = 0U;

        for (auto delay = first_delay, total = 0U; ; ++cnt) {

                if (total += delay; total <= max_total_delay) {
                        delay = get_next_delay(delay, max_delay);
                } else {
                        break;
                }
        }

        return cnt;
}

/*
 * @see .inf, ReattachMaxAttempts, ReattachFirstDelay, ReattachMaxDelay
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void init_constants(_Inout_ vhci_ctx &vhci, _In_opt_ WDFKEY key)
{
        PAGED_CODE();

        auto &max_attempts = vhci.reattach.max_attempts;
        auto &first_delay = vhci.reattach.first_delay;
        auto &max_delay = vhci.reattach.max_delay;

        enum { // seconds
                HOUR = 60*60,
                DEF_FIRST_DELAY = 30, DEF_MAX_DELAY = 8*60, // see .inf
                DEF_MAX_ATTEMPTS = get_max_attach_attempts(DEF_FIRST_DELAY, DEF_MAX_DELAY, 2*HOUR),
                MIN_DELAY = 1, MAX_DELAY = HOUR, MAX_TOTAL_DELAY = 72*HOUR
        };
        static_assert(DEF_MAX_ATTEMPTS == 20); // see.inf

        max_attempts = DEF_MAX_ATTEMPTS;
        first_delay = DEF_FIRST_DELAY;
        max_delay = DEF_MAX_DELAY;

        if (!key) {
                return;
        }

        struct {
                UNICODE_STRING name;
                unsigned int &val;
        } const v[] {
                { RTL_CONSTANT_STRING(L"ReattachMaxAttempts"), max_attempts },
                { RTL_CONSTANT_STRING(L"ReattachFirstDelay"), first_delay },
                { RTL_CONSTANT_STRING(L"ReattachMaxDelay"), max_delay },
        };

        for (auto& [name, value]: v) {
                ULONG val;
                auto st = WdfRegistryQueryULong(key, &name, &val);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_VERBOSE, "WdfRegistryQueryULong('%!USTR!') %!STATUS!", &name, st);
                } else {
                        value = static_cast<unsigned int>(val);
                }
        }

        auto in_range = [] (auto val) { return max(MIN_DELAY, min(val, MAX_DELAY)); };

        first_delay = first_delay ? in_range(first_delay) : DEF_FIRST_DELAY;
        max_delay = max_delay ? in_range(max_delay) : DEF_MAX_DELAY;

        if (first_delay > max_delay) {
                swap(first_delay, max_delay);
        }

        if (auto n = get_max_attach_attempts(first_delay, max_delay, MAX_TOTAL_DELAY); max_attempts > n) {
                max_attempts = n;
        }

        TraceDbg("%!USTR!=%u, %!USTR!=%u, %!USTR!=%u", &v[0].name, max_attempts, &v[1].name, first_delay, &v[2].name, max_delay);

        NT_ASSERT(first_delay >= MIN_DELAY);
        NT_ASSERT(first_delay <= max_delay);
        NT_ASSERT(max_delay <= MAX_DELAY);
}

using init_func_t = NTSTATUS(WDFDEVICE);

_Function_class_(init_func_t)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto init_context(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();
        auto &ctx = *get_vhci_ctx(vhci);

        registry key;
        open(key, DriverRegKeyParameters); // optional, defaults apply on failure

        auto st = alloc_devices(ctx, key.get<WDFKEY>());
        if (!NT_SUCCESS(st)) {
                return st;
        }

        InitializeListHead(&ctx.events.fileobjects);
        InitializeListHead(&ctx.ports.pending_attaches);
        KeInitializeSpinLock(&ctx.ports.lock);
        InitializeListHead(&ctx.reattach.requests);
        KeInitializeSpinLock(&ctx.reattach.lock);
        KeInitializeEvent(&ctx.reattach.drained_event, NotificationEvent, true);
        KeInitializeEvent(&ctx.removing_event, NotificationEvent, false);
        ExInitializeRundownProtection(&ctx.shutdown.rundown);

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = vhci;

        for (WDFWAITLOCK* v[] { &ctx.events.lock, &ctx.ude_lock }; auto lck: v) {
                st = WdfWaitLockCreate(&attr, lck);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "WdfWaitLockCreate %!STATUS!", st);
                        return st;
                }
        }

        st = create_target_self(ctx.target_self, attr, vhci);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        st = create_read_queue(ctx.events.reads, attr, vhci);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        init_constants(ctx, key.get<WDFKEY>());
        return STATUS_SUCCESS;
}

_Function_class_(init_func_t)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_interfaces(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        const GUID* v[] = {
                &GUID_DEVINTERFACE_USB_HOST_CONTROLLER,
                &vhci::GUID_DEVINTERFACE_USBIP_VHCI
        };

        for (auto guid: v) {
                auto st = WdfDeviceCreateDeviceInterface(vhci, guid, nullptr);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "WdfDeviceCreateDeviceInterface(%!GUID!) %!STATUS!", guid, st);
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

_Function_class_(EVT_UDECX_WDF_DEVICE_QUERY_USB_CAPABILITY)
_IRQL_requires_same_
NTSTATUS query_usb_capability(
        _In_ WDFDEVICE /*UdecxWdfDevice*/,
        _In_ GUID *CapabilityType,
        _In_ ULONG /*OutputBufferLength*/,
        _Out_writes_to_opt_(OutputBufferLength, *ResultLength) PVOID /*OutputBuffer*/,
        _Out_ ULONG *ResultLength)
{
        const GUID* supported[] = {
                &GUID_USB_CAPABILITY_CHAINED_MDLS,
                &GUID_USB_CAPABILITY_SELECTIVE_SUSPEND, // class extension reports it as supported without invoking the callback
//              &GUID_USB_CAPABILITY_FUNCTION_SUSPEND,
                &GUID_USB_CAPABILITY_DEVICE_CONNECTION_HIGH_SPEED_COMPATIBLE,
                &GUID_USB_CAPABILITY_DEVICE_CONNECTION_SUPER_SPEED_COMPATIBLE
        };

        auto st = STATUS_NOT_SUPPORTED;

        for (auto i: supported) {
                if (*i == *CapabilityType) {
                        st = STATUS_SUCCESS;
                        break;
                }
        }

        *ResultLength = 0;
        return st;
}

/*
 * If TargetState is WdfPowerDeviceD3Final, you should assume that the system is being turned off,
 * the device is about to be removed, or a resource rebalance is in progress.
 *
 * Cannot be used for actions that are done in EVT_WDF_DEVICE_QUERY_REMOVE
 * because if the device is in D1-3 state, this callback will not be called again.
 * The second reason is that if something (app, driver) holds a reference to WDFDEVICE,
 * EVT_WDF_DEVICE_D0_EXIT(WdfPowerDeviceD3Final) will not be called.
 */
_Function_class_(EVT_WDF_DEVICE_D0_EXIT)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS NTAPI vhci_d0_exit(_In_ WDFDEVICE, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
        PAGED_CODE();
        TraceDbg("TargetState %!WDF_POWER_DEVICE_STATE!", TargetState);
        return STATUS_SUCCESS;
}

/*
 * You should not make this callback function pageable (WDK, EVT_WDF_DEVICE_D0_ENTRY):
 * although it runs at PASSIVE_LEVEL, it executes on the power-up / system resume path
 * when the paging device and storage stack may not yet be powered on and ready to
 * service page faults. Taking a page fault here can stall resume, deadlock, or bugcheck
 * (especially if DO_POWER_PAGABLE is not set on the device stack).
 */
_Function_class_(EVT_WDF_DEVICE_D0_ENTRY)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
/*PAGED*/ NTSTATUS NTAPI vhci_d0_entry(_In_ WDFDEVICE, _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
        TraceDbg("PreviousState %!WDF_POWER_DEVICE_STATE!", PreviousState);
        return STATUS_SUCCESS;
}

/*
 * Do not call WdfIoQueuePurgeSynchronously from the following queue object event callback functions,
 * regardless of the queue with which the event callback function is associated:
 * EvtIoDefault, EvtIoDeviceControl, EvtIoInternalDeviceControl, EvtIoRead, EvtIoWrite.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void purge_read_queue(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        auto &ctx = *get_vhci_ctx(vhci);
        TraceDbg("%04x", ptr04x(ctx.events.reads));

        wdf::waitlock lck(ctx.events.lock);
        WdfIoQueuePurgeSynchronously(ctx.events.reads);
}

/*
 * Windows does not call the EvtDeviceQueryRemove callback
 * during a standard system reboot or shutdown.
 *
 * This callback determines whether a specified device can be stopped and removed.
 * The framework does not synchronize the EvtDeviceQueryRemove callback function
 * with other PnP and power management callback functions.
 *
 * VHCI device will not be removed until all FILEOBJECT-s will be closed.
 * The uninstaller will block on the command that removes VHCI device node.
 * Cancelling read requests forces apps to close handle of VHCI device.
 *
 * FIXME: can be called several times (if IRP_MN_CANCEL_REMOVE_DEVICE was issued?).
 */
_Function_class_(EVT_WDF_DEVICE_QUERY_REMOVE)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS vhci_query_remove(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();
        TraceDbg("%04x", ptr04x(vhci));

        auto &ctx = *get_vhci_ctx(vhci);
        set_flag(ctx.removing);
        KeSetEvent(&ctx.removing_event, IO_NO_INCREMENT, false);

        session::stop_volume_notification(vhci);
        vhci::abort_pending_attaches(vhci);
        stop_attach_attempts(ctx);

        async_detach_and_delete_all(vhci);
        purge_read_queue(vhci); // detach notifications may not be received

        return STATUS_SUCCESS;
}

_Function_class_(EVT_WDF_DEVICE_PNP_STATE_CHANGE_NOTIFICATION)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void vhci_cancel_remove(
        _In_ WDFDEVICE vhci, _In_ const WDF_DEVICE_PNP_NOTIFICATION_DATA*)
{
        PAGED_CODE();
        TraceDbg("%04x", ptr04x(vhci));

        auto &ctx = *get_vhci_ctx(vhci);
        InterlockedExchange(&ctx.removing, false);
        KeClearEvent(&ctx.removing_event);

        session::resume_volume_notification(vhci);

        wdf::waitlock lck(ctx.events.lock);
        WdfIoQueueStart(ctx.events.reads);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void close_all_devices(_In_ WDFDEVICE vhci, _In_ bool abortive)
{
        PAGED_CODE();
        auto &ctx = *get_vhci_ctx(vhci);
        wdf::waitlock ude_lck(ctx.ude_lock);

        for (int port = 1; port <= ctx.ports.total; ++port) {

                if (auto dev = vhci::get_device(vhci, port)) {
                        device::detach(dev.get<UDECXUSBDEVICE>(), false, false, abortive);
                }
        }
}

/*
 * Close all device sockets abortively (WSK_FLAG_ABORTIVE / TCP RST) so the
 * USB/IP server releases exported devices immediately without risking a
 * synchronous graceful-disconnect hang during system shutdown/reboot.
 */
_Function_class_(EVT_WDF_DEVICE_SHUTDOWN_NOTIFICATION)
_IRQL_requires_same_
_IRQL_requires_max_(PASSIVE_LEVEL)
PAGED void vhci_shutdown(_In_ WDFDEVICE control_device)
{
        PAGED_CODE();

        auto vhci = get_shutdown_ctx(control_device)->vhci;
        auto &ctx = *get_vhci_ctx(vhci);

        rundown_guard guard(ctx.shutdown.rundown);
        if (!guard) {
                return;
        }

        Trace(TRACE_LEVEL_INFORMATION, "vhci %04x", ptr04x(vhci));

        set_flag(ctx.removing);
        KeSetEvent(&ctx.removing_event, IO_NO_INCREMENT, false);

        session::stop_volume_notification(vhci);
        vhci::abort_pending_attaches(vhci);
        stop_attach_attempts(ctx);

        auto def_queue = WdfDeviceGetDefaultQueue(vhci);
        WdfIoQueuePurge(def_queue, WDF_NO_EVENT_CALLBACK, WDF_NO_CONTEXT);

        close_all_devices(vhci, true);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_shutdown_device(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();
        auto driver = WdfDeviceGetDriver(vhci);

        auto init = WdfControlDeviceInitAllocate(driver, &SDDL_DEVOBJ_KERNEL_ONLY);
        if (!init) {
                Trace(TRACE_LEVEL_ERROR, "WdfControlDeviceInitAllocate failed");
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        WdfControlDeviceInitSetShutdownNotification(init, vhci_shutdown, WdfDeviceShutdown);

        WDF_OBJECT_ATTRIBUTES attr; // parent must remain NULL (WDFDRIVER) for control devices
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, shutdown_ctx);
        attr.EvtDestroyCallback = shutdown_device_destroy;

        WDFDEVICE dev{};
        auto st = WdfDeviceCreate(&init, &attr, &dev);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfDeviceCreate(control) %!STATUS!", st);
                if (init) {
                        WdfDeviceInitFree(init);
                }
                return st;
        }

        WdfObjectReference(vhci);
        get_shutdown_ctx(dev)->vhci = vhci;
        get_vhci_ctx(vhci)->shutdown.device = dev;

        WdfControlFinishInitializing(dev);

        TraceDbg("vhci %04x, shutdown_device %04x", ptr04x(vhci), ptr04x(dev));
        return STATUS_SUCCESS;
}

_Function_class_(EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS vhci_self_managed_io_init(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();
        TraceDbg("%04x", ptr04x(vhci));

        auto st = create_shutdown_device(vhci);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        plugin_persistent_devices(vhci, persistent_filter::non_isolated_only);
        session::start_isolated_persistent_devices(vhci);

        return STATUS_SUCCESS;
}

_Function_class_(EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void vhci_self_managed_io_cleanup(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();
        TraceDbg("%04x", ptr04x(vhci));

        auto &ctx = *get_vhci_ctx(vhci);
        set_flag(ctx.removing);
        KeSetEvent(&ctx.removing_event, IO_NO_INCREMENT, false);

        delete_shutdown_device(vhci);
        session::unregister_volume_notification(vhci);
        session::unregister_session_notification(vhci);
        vhci::abort_pending_attaches(vhci);
        stop_attach_attempts(ctx);

        close_all_devices(vhci, false);

        if (auto t = ctx.target_self) {
                WdfIoTargetClose(t);
        }
        wait_reattach_requests_drained(ctx);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_collection(_Out_ WDFCOLLECTION &result, _In_ WDFOBJECT parent)
{
        PAGED_CODE();

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = parent;

        return WdfCollectionCreate(&attr, &result);
}

_Function_class_(EVT_WDF_DEVICE_FILE_CREATE)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void device_file_create(_In_ WDFDEVICE vhci, _In_ WDFREQUEST request, _In_ WDFFILEOBJECT fileobj)
{
        PAGED_CODE();
        TraceDbg("vhci %04x, fobj %04x", ptr04x(vhci), ptr04x(fileobj));

        auto &fobj = *get_fileobject_ctx(fileobj);
        InitializeListHead(&fobj.entry);

        auto st = create_collection(fobj.events, fileobj);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfCollectionCreate %!STATUS!", st);
        } else if (auto v = get_vhci_ctx(vhci)) {
                wdf::waitlock lck(v->events.lock);
                InsertTailList(&v->events.fileobjects, &fobj.entry);
        }

        WdfRequestComplete(request, st);
}

_Function_class_(EVT_WDF_FILE_CLEANUP)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void file_cleanup(_In_ WDFFILEOBJECT fileobj)
{
        PAGED_CODE();
        TraceDbg("fobj %04x", ptr04x(fileobj));

        auto &fobj = *get_fileobject_ctx(fileobj);
        auto vhci = WdfFileObjectGetDevice(fileobj);
        auto &ctx = *get_vhci_ctx(vhci);

        wdf::waitlock lck(ctx.events.lock);

        RemoveEntryList(&fobj.entry);
        InitializeListHead(&fobj.entry);

        if (fobj.process_events) {
                --ctx.events.subscribers;
        }
}

/*
 * World RW is intentional so unprivileged users can attach/detach devices
 * without UAC elevation; per-IOCTL privilege and session/SID checks are
 * enforced in vhci_ioctl.cpp.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto initialize(_Inout_ WDFDEVICE_INIT *init)
{
        PAGED_CODE();

        {
                WDF_PNPPOWER_EVENT_CALLBACKS cb;
                WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&cb);

                cb.EvtDeviceD0Exit = vhci_d0_exit;
                cb.EvtDeviceD0Entry = vhci_d0_entry;
                cb.EvtDeviceQueryRemove = vhci_query_remove;
                cb.EvtDeviceSelfManagedIoInit = vhci_self_managed_io_init;
                cb.EvtDeviceSelfManagedIoCleanup = vhci_self_managed_io_cleanup;

                WdfDeviceInitSetPnpPowerEventCallbacks(init, &cb);
        }

        {
                auto st = WdfDeviceInitRegisterPnpStateChangeCallback(
                                init, WdfDevStatePnpStartedCancelRemove,
                                vhci_cancel_remove, StateNotificationEnterState);

                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "WdfDeviceInitRegisterPnpStateChangeCallback %!STATUS!", st);
                        return st;
                }
        }

        {
                WDF_REMOVE_LOCK_OPTIONS opts;
                WDF_REMOVE_LOCK_OPTIONS_INIT(&opts, WDF_REMOVE_LOCK_OPTION_ACQUIRE_FOR_IO);
                WdfDeviceInitSetRemoveLockOptions(init, &opts);
        }

        {
                WDF_OBJECT_ATTRIBUTES attr;
                WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, request_ctx);
                WdfDeviceInitSetRequestAttributes(init, &attr);
        }

        {
                WDF_FILEOBJECT_CONFIG cfg;
                WDF_FILEOBJECT_CONFIG_INIT(&cfg, device_file_create, WDF_NO_EVENT_CALLBACK, file_cleanup);
                cfg.FileObjectClass = WdfFileObjectWdfCanUseFsContext;

                WDF_OBJECT_ATTRIBUTES attr;
                WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, fileobject_ctx);

                WdfDeviceInitSetFileObjectConfig(init, &cfg, &attr);
        }

        WdfDeviceInitSetCharacteristics(init, FILE_AUTOGENERATED_DEVICE_NAME, true); // required for SDDL without an explicit name

        auto st = WdfDeviceInitAssignSDDLString(init, &SDDL_DEVOBJ_SYS_ALL_ADM_RWX_WORLD_RW_RES_R);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfDeviceInitAssignSDDLString %!STATUS!", st);
                return st;
        }

        st = UdecxInitializeWdfDeviceInit(init);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "UdecxInitializeWdfDeviceInit %!STATUS!", st);
        }
        return st;
}

_Function_class_(init_func_t)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto add_usbdevice_emulation(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();
        auto &ctx = *get_vhci_ctx(vhci);

        UDECX_WDF_DEVICE_CONFIG cfg;
        UDECX_WDF_DEVICE_CONFIG_INIT(&cfg, query_usb_capability);

        cfg.NumberOfUsb20Ports = static_cast<USHORT>(ctx.ports.usb2);
        cfg.NumberOfUsb30Ports = static_cast<USHORT>(ctx.ports.total - ctx.ports.usb2);

        NT_ASSERT(cfg.NumberOfUsb20Ports + cfg.NumberOfUsb30Ports == ctx.ports.total);

        auto st = UdecxWdfDeviceAddUsbDeviceEmulation(vhci, &cfg);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "UdecxWdfDeviceAddUsbDeviceEmulation %!STATUS!", st);
        } else {
                Trace(TRACE_LEVEL_INFORMATION, "NumberOfUsb20Ports %d, NumberOfUsb30Ports %d",
                                                cfg.NumberOfUsb20Ports, cfg.NumberOfUsb30Ports);
        }

        return st;
}

/*
 * Drivers for USB devices must not specify IdleCanWakeFromS0.
 */
_Function_class_(init_func_t)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto configure(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        {
                WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idle_settings;
                WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idle_settings, IdleCannotWakeFromS0);

                auto st = WdfDeviceAssignS0IdleSettings(vhci, &idle_settings);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "WdfDeviceAssignS0IdleSettings %!STATUS!", st);
                        return st;
                }
        }

/*
        {
                WDF_DEVICE_POWER_POLICY_WAKE_SETTINGS wake;
                WDF_DEVICE_POWER_POLICY_WAKE_SETTINGS_INIT(&wake);
                wake.

                if (auto err = WdfDeviceAssignSxWakeSettings(vhci, &wake)) {
                        Trace(TRACE_LEVEL_ERROR, "WdfDeviceAssignSxWakeSettings %!STATUS!", err);
                        return err;
                }
        }

        {
                WDF_DEVICE_POWER_CAPABILITIES caps;
                WDF_DEVICE_POWER_CAPABILITIES_INIT(&caps);
                WdfDeviceSetPowerCapabilities(vhci, &caps);
        }

        {
                WDF_DEVICE_PNP_CAPABILITIES caps;
                WDF_DEVICE_PNP_CAPABILITIES_INIT(&caps);
                WdfDeviceSetPnpCapabilities(vhci, &caps);
        }
*/
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_vhci(_Out_ WDFDEVICE &vhci, _In_ WDFDEVICE_INIT *init)
{
        PAGED_CODE();
        vhci = WDF_NO_HANDLE;

        WDF_OBJECT_ATTRIBUTES attr; // default parent (WDFDRIVER) is OK
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, vhci_ctx);
        attr.EvtCleanupCallback = vhci_cleanup;

        auto st = WdfDeviceCreate(&init, &attr, &vhci);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfDeviceCreate %!STATUS!", st);
                return st;
        }

        init_func_t* const functions[] {
                init_context, configure, create_interfaces,
                add_usbdevice_emulation, vhci::create_queues,
                session::register_volume_notification,
                session::register_session_notification,
        };

        for (auto f: functions) {
                st = f(vhci);
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto get_port_range(_In_ const vhci_ctx &vhci, _In_ usb_device_speed speed)
{
        struct{ int begin;  int end; } r;

        if (speed < USB_SPEED_SUPER) {
                r.begin = 0;
                r.end = vhci.ports.usb2;
        } else {
                r.begin = vhci.ports.usb2;
                r.end = vhci.ports.total;
        }

        return r;
}

_Function_class_(EVT_WDF_OBJECT_CONTEXT_DESTROY)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void device_state_destroy(_In_ WDFOBJECT obj)
{
        TraceDbg("%04x", ptr04x(obj));
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto make_device_state(
        _In_ WDFOBJECT parent, _In_ const device_attributes &dev, _In_ int port, _In_ vhci::state state)
{
        PAGED_CODE();

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.EvtDestroyCallback = device_state_destroy; // for debugging of device_state lifetime
        attr.ParentObject = parent;

        WDFMEMORY mem{};
        vhci::device_state *r{};
        wdf::object_delete result;

        auto st = WdfMemoryCreate(&attr, PagedPool, 0, sizeof(*r), &mem, reinterpret_cast<PVOID*>(&r));
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfMemoryCreate %!STATUS!", st);
                return result;
        }
        result.reset(mem);

        *r = {};
        r->size = sizeof(*r);
        r->state = state;
        r->source_id = dev.source_id;

        st = fill(r->device, dev, port);

        if (NT_SUCCESS(st)) {
                TraceDbg("%04x", ptr04x(mem));
        } else {
                result.reset();
        }

        return result;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED const auto& get_device_state(_In_ WDFMEMORY mem)
{
        PAGED_CODE();
        NT_ASSERT(mem);

        size_t size;
        auto state = static_cast<const vhci::device_state*>(WdfMemoryGetBuffer(mem, &size));

        NT_ASSERT(size == sizeof(*state));
        return *state;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void sweep_redundant_events(_Inout_ fileobject_ctx &fobj, _In_ WDFMEMORY new_evt, _In_ ULONG count)
{
        PAGED_CODE();
        NT_ASSERT(count);

        auto fileobj = get_handle(&fobj);
        auto events = fobj.events;

        auto &new_st = get_device_state(new_evt);
        NT_ASSERT(new_st.device.location_hash);

        for (auto i = count; i--; ) {
                auto mem_i = static_cast<WDFMEMORY>(WdfCollectionGetItem(events, i));
                auto &st_i = get_device_state(mem_i);

                NT_ASSERT(st_i.device.location_hash);
                auto is_redundant = st_i.device.location_hash == new_st.device.location_hash;

                if (!is_redundant) {
                        for (auto cnt = WdfCollectionGetCount(events), j = i + 1; j < cnt; ++j) {
                                auto mem_j = static_cast<WDFMEMORY>(WdfCollectionGetItem(events, j));
                                if (st_i.device.location_hash == get_device_state(mem_j).device.location_hash) {
                                        is_redundant = true;
                                        break;
                                }
                        }
                }

                if (is_redundant) {
                        WdfCollectionRemoveItem(events, i);
                        TraceDbg("fobj %04x, drop %04x[%lu]", ptr04x(fileobj), ptr04x(mem_i), i);
                }
        }
}

constexpr ULONG get_max_events(_In_ int devices_cnt)
{
        enum { MIN_EVENTS = 64 };
        return max(MIN_EVENTS, 4*devices_cnt);
}

/*
 * vhci_ctx::events.lock must be acquired.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void enqueue_event(_Inout_ fileobject_ctx &fobj, _In_ WDFMEMORY evt, _In_ ULONG max_events)
{
        PAGED_CODE();

        if (auto cnt = WdfCollectionGetCount(fobj.events); cnt >= max_events) {
                sweep_redundant_events(fobj, evt, cnt);
        }

        auto st = WdfCollectionAdd(fobj.events, evt); // append and increment reference count
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfCollectionAdd %!STATUS!", st);
                return;
        }

        auto fileobj = get_handle(&fobj);

        if (auto cnt = WdfCollectionGetCount(fobj.events); cnt > max_events) {
                auto head = WdfCollectionGetFirstItem(fobj.events);
                WdfCollectionRemoveItem(fobj.events, 0); // is a head, decrements reference count

                TraceDbg("fobj %04x, drop %04x[0], add %04x[%lu]",
                          ptr04x(fileobj), ptr04x(head), ptr04x(evt), --cnt - 1);
        } else {
                TraceDbg("fobj %04x, add %04x[%lu]", ptr04x(fileobj), ptr04x(evt), cnt - 1);
        }
}

/*
 * vhci_ctx::events.lock must be acquired.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void process_event(
        _In_ WDFQUEUE queue, _Inout_ fileobject_ctx &fobj, _In_ WDFMEMORY evt, _In_ ULONG max_events,
        _In_ const device_attributes &attr)
{
        PAGED_CODE();

        if (!fobj.is_admin && session::is_access_denied(attr, fobj)) {
                return; // a subscriber only sees state changes of devices its own session/user attached
        }

        auto fileobj = get_handle(&fobj);

        switch (WDFREQUEST request;
                auto st = WdfIoQueueRetrieveRequestByFileObject(queue, fileobj, &request)) {
        case STATUS_SUCCESS:
                NT_ASSERT(!WdfCollectionGetCount(fobj.events));
                vhci::complete_read(request, evt);
                break;
        case STATUS_NO_MORE_ENTRIES:
                enqueue_event(fobj, evt, max_events);
                break;
        default:
                Trace(TRACE_LEVEL_ERROR, "WdfIoQueueRetrieveRequestByFileObject %!STATUS!", st);
        }
}

/*
 * vhci_ctx::events.lock must be acquired.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void broadcast_event_locked(_In_ vhci_ctx &vhci, _In_ WDFMEMORY evt, _In_ const device_attributes &attr)
{
        PAGED_CODE();

        auto max_events = get_max_events(vhci.ports.total);
        int cnt = 0;

        for (auto head = &vhci.events.fileobjects, entry = head->Flink; entry != head; entry = entry->Flink) {
                auto &fobj = *CONTAINING_RECORD(entry, fileobject_ctx, entry);
                if (fobj.process_events) {
                        process_event(vhci.events.reads, fobj, evt, max_events, attr);
                        ++cnt;
                }
        }

        NT_ASSERT(cnt == vhci.events.subscribers);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void broadcast_event(_In_ vhci_ctx &vhci, _In_ WDFMEMORY evt, _In_ const device_attributes &attr)
{
        PAGED_CODE();

        wdf::waitlock lck(vhci.events.lock);
        broadcast_event_locked(vhci, evt, attr);
}

/*
 * ports.lock must be held.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int count_user_devices_locked(_In_ const vhci_ctx &vhci, _In_ const sid_blob &user_sid)
{
        int cnt = 0;

        for (int i = 0; i < vhci.ports.total; ++i) {
                if (auto hdev = vhci.ports.devices[i];
                    hdev && get_device_ctx(hdev)->attributes().caller.user_sid == user_sid) {
                        ++cnt;
                }
        }

        return cnt;
}

/*
 * ports.lock must be held.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int count_user_pending_attaches_locked(_In_ const vhci_ctx &vhci, _In_ const sid_blob &user_sid)
{
        int cnt = 0;

        for (auto e = vhci.ports.pending_attaches.Flink; e != &vhci.ports.pending_attaches; e = e->Flink) {
                auto &ext = *CONTAINING_RECORD(e, device_ctx_ext, attach.entry);
                if (!get_flag(ext.attach.aborted) && ext.attr.caller.user_sid == user_sid) {
                        ++cnt;
                }
        }

        return cnt;
}

/*
 * ports.lock must be held.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void unregister_pending_attach_locked(_Inout_ vhci_ctx &ctx, _Inout_ device_ctx_ext &ext)
{
        if (!IsListEmpty(&ext.attach.entry)) {
                RemoveEntryList(&ext.attach.entry);
                InitializeListHead(&ext.attach.entry);
                NT_ASSERT(ctx.ports.pending_attaches_cnt > 0);
                --ctx.ports.pending_attaches_cnt;
        }
}

struct pending_irp_cancel
{
        WDFMEMORY ext_mem;
        IRP *irp;
};

/*
 * ports.lock must be held.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
pending_irp_cancel mark_attach_aborted_locked(_Inout_ device_ctx_ext &ext)
{
        set_flag(ext.attach.aborted);
        KeSetEvent(&ext.attach.abort_event, IO_NO_INCREMENT, false);

        if (ext.attach.wsk_irp && !ext.attach.irp_canceled) {
                ext.attach.irp_canceled = true;
                ++ext.attach.wsk_irp_refs;
                WdfObjectReference(ext.self);
                return { .ext_mem = ext.self, .irp = ext.attach.wsk_irp };
        }

        return {};
}

/*
 * Must be called with ports.lock NOT held.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void execute_irp_cancel(_Inout_ vhci_ctx &ctx, _In_ const pending_irp_cancel &item)
{
        if (!item.irp) {
                return;
        }

        IoCancelIrp(item.irp);

        bool free_irp{};
        {
                wdm::spin_lock lck(ctx.ports.lock);
                auto &ext = get_device_ctx_ext(item.ext_mem);
                NT_ASSERT(ext.attach.wsk_irp_refs);
                free_irp = --ext.attach.wsk_irp_refs == 0;
        }

        if (free_irp) {
                IoFreeIrp(item.irp);
        }

        WdfObjectDereference(item.ext_mem);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool is_isolated_storage_device(_Inout_ device_ctx &dev)
{
        return !get_flag(dev.unplugged) && dev.is_isolated() && !dev.is_non_storage();
}

} // namespace


/*
 * usb2.0 devices don't work in usb3.x ports, and visa versa, tested.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::vhci::claim_roothub_port(_In_ UDECXUSBDEVICE device, _Out_ int &port)
{
        auto &dev = *get_device_ctx(device);
        auto &vhci = *get_vhci_ctx(dev.vhci);

        NT_ASSERT(!dev.port);
        port = 0;

        auto [begin, end] = get_port_range(vhci, dev.speed());

        wdm::spin_lock lck(vhci.ports.lock); // function must be resident, do not use PAGED

        if (get_flag(vhci.removing)) {
                return STATUS_CANCELLED;
        }

        if (auto &caller = dev.attributes().caller; !caller.is_admin) {
                if (!libdrv::is_valid(caller.user_sid)) {
                        return STATUS_ACCESS_DENIED;
                }
                if (count_user_devices_locked(vhci, caller.user_sid) >= vhci.ports.max_per_user) {
                        return STATUS_QUOTA_EXCEEDED;
                }
        }

        for (auto i = begin; i < end; ++i) {
                NT_ASSERT(i < vhci.ports.total);

                if (auto &handle = vhci.ports.devices[i]; !handle) {
                        unregister_pending_attach_locked(vhci, dev.ext());
                        WdfObjectReference(handle = device);

                        port = i + 1;
                        NT_ASSERT(is_valid_port(vhci, port));
                        dev.port = port;
                        return STATUS_SUCCESS;
                }
        }

        return as_ntstatus(USBIP_ERROR_PORTFULL);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int usbip::vhci::reclaim_roothub_port(_In_ UDECXUSBDEVICE device)
{
        auto &dev = *get_device_ctx(device);
        auto &vhci = *get_vhci_ctx(dev.vhci);

        int portnum = 0;
        {
                wdm::spin_lock lck(vhci.ports.lock);

                if (auto &port = dev.port) {
                        NT_ASSERT(is_valid_port(vhci, port));
                        portnum = port;

                        auto &handle = vhci.ports.devices[port - 1];
                        NT_ASSERT(handle == device);

                        handle = WDF_NO_HANDLE;
                        port = 0;
                }
        }

        if (portnum) {
                WdfObjectDereference(device);
        }

        return portnum;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::vhci::has_device(_In_ WDFDEVICE vhci, _In_ ULONG location_hash)
{
        NT_ASSERT(location_hash);

        auto &ctx = *get_vhci_ctx(vhci);
        wdm::spin_lock lck(ctx.ports.lock);

        for (int i = 0; i < ctx.ports.total; ++i) {

                if (auto device = ctx.ports.devices[i]) {
                        auto dev = get_device_ctx(device);

                        if (!get_flag(dev->unplugged) && dev->attributes().location_hash == location_hash) {
                                return true;
                        }
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::vhci::has_device(_In_ WDFDEVICE vhci, _In_ const device_attributes &attr)
{
        PAGED_CODE();
        NT_ASSERT(attr.location_hash);

        auto &ctx = *get_vhci_ctx(vhci);

        for (int port = 1; port <= ctx.ports.total; ++port) {

                auto device = get_device(vhci, port);
                if (!device) {
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                if (get_flag(dev.unplugged)) {
                        continue;
                }

                auto &cur = dev.attributes();
                if (cur.location_hash == attr.location_hash &&
                    RtlEqualUnicodeString(&cur.node_name, &attr.node_name, true) &&
                    RtlEqualUnicodeString(&cur.service_name, &attr.service_name, true) &&
                    RtlEqualUnicodeString(&cur.busid, &attr.busid, true)) {
                        return true;
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::vhci::register_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext)
{
        auto &ctx = *get_vhci_ctx(vhci);
        wdm::spin_lock lck(ctx.ports.lock);

        if (get_flag(ctx.removing)) {
                return STATUS_CANCELLED;
        }

        if (auto &caller = ext.attr.caller; !caller.is_admin) {
                if (!libdrv::is_valid(caller.user_sid)) {
                        return STATUS_ACCESS_DENIED;
                }
                if (count_user_devices_locked(ctx, caller.user_sid) +
                    count_user_pending_attaches_locked(ctx, caller.user_sid) >= ctx.ports.max_per_user) {
                        return STATUS_QUOTA_EXCEEDED;
                }
        }

        if (ctx.ports.pending_attaches_cnt >= 2*ctx.ports.total) {
                return as_ntstatus(USBIP_ERROR_PORTFULL);
        }

        NT_ASSERT(IsListEmpty(&ext.attach.entry));
        InsertTailList(&ctx.ports.pending_attaches, &ext.attach.entry);
        ++ctx.ports.pending_attaches_cnt;

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::vhci::unregister_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext)
{
        auto &ctx = *get_vhci_ctx(vhci);
        wdm::spin_lock lck(ctx.ports.lock);
        unregister_pending_attach_locked(ctx, ext);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::vhci::arm_wsk_irp(
        _In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext, _Inout_ libdrv::irp_ptr &irp)
{
        auto &ctx = *get_vhci_ctx(vhci);
        wdm::spin_lock lck(ctx.ports.lock);

        if (get_flag(ctx.removing) || get_flag(ext.attach.aborted)) {
                return STATUS_CANCELLED;
        }

        NT_ASSERT(!ext.attach.wsk_irp);
        NT_ASSERT(!ext.attach.wsk_irp_refs);

        ext.attach.wsk_irp = irp.release();
        ext.attach.wsk_irp_refs = 1;
        ext.attach.irp_canceled = false;

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::vhci::consume_wsk_irp(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext)
{
        auto &ctx = *get_vhci_ctx(vhci);
        IRP *irp{};
        NTSTATUS st;
        bool free_irp{};

        {
                wdm::spin_lock lck(ctx.ports.lock);
                NT_ASSERT(ext.attach.wsk_irp);
                NT_ASSERT(ext.attach.wsk_irp_refs);

                irp = ext.attach.wsk_irp;
                st = irp->IoStatus.Status;

                ext.attach.wsk_irp = nullptr;
                ext.attach.irp_canceled = false;
                free_irp = --ext.attach.wsk_irp_refs == 0;
        }

        if (free_irp) {
                IoFreeIrp(irp);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::vhci::abort_pending_attach(_In_ WDFDEVICE vhci, _Inout_ device_ctx_ext &ext)
{
        auto &ctx = *get_vhci_ctx(vhci);
        pending_irp_cancel item;

        {
                wdm::spin_lock lck(ctx.ports.lock);
                item = mark_attach_aborted_locked(ext);
        }

        execute_irp_cancel(ctx, item);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int usbip::vhci::abort_pending_attaches(_In_ WDFDEVICE vhci, _In_ ULONG session_id)
{
        auto &ctx = *get_vhci_ctx(vhci);
        int cnt = 0;

        while (true) {
                pending_irp_cancel item{};
                bool found{};

                {
                        wdm::spin_lock lck(ctx.ports.lock);

                        for (auto e = ctx.ports.pending_attaches.Flink; e != &ctx.ports.pending_attaches; e = e->Flink) {
                                auto &ext = *CONTAINING_RECORD(e, device_ctx_ext, attach.entry);
                                if (get_flag(ext.attach.aborted)) {
                                        continue;
                                }

                                auto &iso = ext.attr.params.iso;
                                auto match = session_id == session::invalid ||
                                             (iso.mode == vhci::isolation::session &&
                                              iso.owner.has_session() &&
                                              iso.owner.session_id == session_id);

                                if (match) {
                                        item = mark_attach_aborted_locked(ext);
                                        found = true;
                                        break;
                                }
                        }
                }

                if (!found) {
                        break;
                }

                ++cnt;
                execute_irp_cancel(ctx, item);
        }

        return cnt;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::vhci::has_isolated_device(_In_ WDFDEVICE vhci)
{
        auto &ctx = *get_vhci_ctx(vhci);
        wdm::spin_lock lck(ctx.ports.lock);

        for (int i = 0; i < ctx.ports.total; ++i) {
                if (auto device = ctx.ports.devices[i]) {
                        if (get_device_ctx(device)->is_isolated()) {
                                return true;
                        }
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::vhci::has_isolated_storage_device(_In_ WDFDEVICE vhci)
{
        auto &ctx = *get_vhci_ctx(vhci);
        wdm::spin_lock lck(ctx.ports.lock);

        for (int i = 0; i < ctx.ports.total; ++i) {

                if (auto device = ctx.ports.devices[i]) {
                        auto &dev = *get_device_ctx(device);

                        if (is_isolated_storage_device(dev)) {
                                return true;
                        }
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::vhci::detach_isolated_storage_devices(_In_ WDFDEVICE vhci)
{
        auto &ctx = *get_vhci_ctx(vhci);

        for (int port = 1; port <= ctx.ports.total; ++port) {

                if (auto device = get_device(vhci, port)) {
                        auto &dev = *get_device_ctx(device.get());

                        if (is_isolated_storage_device(dev)) {
                                device::async_detach_and_delete(device.get<UDECXUSBDEVICE>(), false);
                        }
                }
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::vhci::get_device(_In_ WDFDEVICE vhci, _In_ int port, _Out_ wdf::ObjectRef &device)
{
        device.reset();

        auto &ctx = *get_vhci_ctx(vhci);
        if (!is_valid_port(ctx, port)) {
                return STATUS_INVALID_PARAMETER;
        }

        wdm::spin_lock lck(ctx.ports.lock);

        if (auto hdev = ctx.ports.devices[port - 1]) {
                NT_ASSERT(get_device_ctx(hdev)->port == port);
                device.reset(hdev); // adds reference
                return STATUS_SUCCESS;
        }

        return STATUS_DEVICE_NOT_CONNECTED;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::vhci::detach_all_devices(
        _In_ WDFDEVICE vhci, _In_ const detach_all_options &opt)
{
        PAGED_CODE();

        TraceDbg("%04x, owner %04x, logoff %!bool!, isolated_only %!bool!",
                  ptr04x(vhci), ptr04x(opt.owner), opt.session_logoff, opt.isolated_only);

        auto &ctx = *get_vhci_ctx(vhci);

        for (int port = 1; port <= ctx.ports.total; ++port) {

                auto device = get_device(vhci, port);
                if (!device) {
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                bool match;

                if (!opt.owner) {
                        match = !opt.isolated_only || dev.is_isolated();
                } else if (opt.session_logoff) {
                        match = session::is_session_owner(dev, *opt.owner);
                } else {
                        match = !session::is_access_denied(dev, *opt.owner);
                }

                if (match) {
                        device::detach_and_delete(device.get<UDECXUSBDEVICE>());
                }
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::vhci::fill(_Out_ imported_device &dev, _In_ const device_attributes &r, _In_ int port)
{
        PAGED_CODE();

        dev = {};
        dev.port = port;
        dev.location_hash = r.location_hash;
        dev.config.params = r.params;
        dev.hw = r.hw;
        dev.hw.storage_flags = get_storage_flags(r.hw);

        return fill_location(dev.config.location, r);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::vhci::complete_read(_In_ WDFREQUEST request, _In_ WDFMEMORY evt)
{
        PAGED_CODE();

        device_state *dst;
        auto st = wdf::retrieve_output_buffer(request, dst);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "retrieve_output_buffer %!STATUS!", st);
        } else {
                *dst = get_device_state(evt);
        }

        TraceDbg("fobj %04x, req %04x, device_state %04x, %!STATUS!",
                  ptr04x(WdfRequestGetFileObject(request)),
                  ptr04x(request), ptr04x(evt), st);

        WdfRequestCompleteWithInformation(request, st, NT_SUCCESS(st) ? sizeof(*dst) : 0);
}

/*
 * vhci_ctx::events.lock must be acquired.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::vhci::replay_plugged_devices(_In_ WDFDEVICE vhci, _Inout_ fileobject_ctx &fobj)
{
        PAGED_CODE();
        auto &ctx = *get_vhci_ctx(vhci);

        for (int port = 1; port <= ctx.ports.total; ++port) {

                if (auto device = get_device(vhci, port)) {
                        auto &dev = *get_device_ctx(device.get());

                        if (!dev.plugged_notified || get_flag(dev.unplugged)) {
                                continue;
                        }

                        if (!fobj.is_admin && session::is_access_denied(dev, fobj)) {
                                continue;
                        }

                        if (auto evt = make_device_state(vhci, dev.attributes(), port, state::plugged)) {

                                auto st = WdfCollectionAdd(fobj.events, evt.get<WDFMEMORY>());
                                if (!NT_SUCCESS(st)) {
                                        Trace(TRACE_LEVEL_ERROR, "WdfCollectionAdd %!STATUS!", st);
                                }
                        }
                }
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::vhci::device_plugged(_Inout_ device_ctx &dev)
{
        PAGED_CODE();

        auto &ctx = *get_vhci_ctx(dev.vhci);
        auto &attr = dev.attributes();

        wdf::waitlock lck(ctx.events.lock);
        dev.plugged_notified = true;

        if (!ctx.events.subscribers) {
                return;
        }

        TraceDbg("%!USTR!:%!USTR!/%!USTR!, port %d, %!vhci_state!, session %lu, subscribers %d",
                  &attr.node_name, &attr.service_name, &attr.busid, dev.port, int(state::plugged),
                  attr.params.iso.owner.session_id, ctx.events.subscribers);

        if (auto evt = make_device_state(dev.vhci, attr, dev.port, state::plugged)) {
                broadcast_event_locked(ctx, evt.get<WDFMEMORY>(), attr);
        } else {
                Trace(TRACE_LEVEL_ERROR, "Failed to create state '%!vhci_state!'", int(state::plugged));
        }
}

/*
 * Each WDFMEMORY object is shared between FILEOBJECT-s, thus parent is set to WDFDEVICE.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::vhci::device_state_changed(
        _In_ WDFDEVICE vhci, _In_ const device_attributes &attr, _In_ int port, _In_ state state)
{
        PAGED_CODE();
        auto &ctx = *get_vhci_ctx(vhci);

        auto subscribers = ctx.events.subscribers; // lock-free check, reading 32-bit aligned int is atomic
        if (!subscribers) {
                return;
        }

        TraceDbg("%!USTR!:%!USTR!/%!USTR!, port %d, %!vhci_state!, session %lu, subscribers %d",
                  &attr.node_name, &attr.service_name, &attr.busid, port, int(state),
                  attr.params.iso.owner.session_id, subscribers);

        if (auto evt = make_device_state(vhci, attr, port, state)) {
                broadcast_event(ctx, evt.get<WDFMEMORY>(), attr);
        } else {
                Trace(TRACE_LEVEL_ERROR, "Failed to create state '%!vhci_state!'", int(state));
        }
}

/*
 * Drivers cannot call WdfObjectDelete to delete WDFDEVICE.
 * WdfObjectDelete: Attempt to Delete an Object Which does not allow WdfDeleteObject, STATUS_CANNOT_DELETE.
 */
_Function_class_(EVT_WDF_DRIVER_DEVICE_ADD)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::DeviceAdd(_In_ WDFDRIVER, _Inout_ WDFDEVICE_INIT *init)
{
        PAGED_CODE();

        auto st = initialize(init);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        WDFDEVICE vhci;
        st = create_vhci(vhci, init);
        if (NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_INFORMATION, "vhci %04x", ptr04x(vhci));
        }

        return st;
}
