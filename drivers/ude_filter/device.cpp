/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include <ntifs.h>
#include <initguid.h>
#include <usb.h>
#include <usbbusif.h>

#include "device.h"
#include "trace.h"
#include "device.tmh"

#include "driver.h"

#include <libdrv/handle_ptr.h>
#include <libdrv/irp.h>
#include <libdrv/timeout.h>
#include <libdrv/strconv.h>
#include <libdrv/dbgcommon.h>
#include <libdrv/wdm_cpp.h>
#include <usbip/offsetof_ex.h>
#include <resources/messages.h>

#include <devpkey.h>
#include <ntstrsafe.h>

using namespace usbip;
using namespace libdrv;

namespace
{

_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED auto init(_Inout_ filter_ext &f, _In_opt_ filter_ext *parent)
{
        PAGED_CODE();

        IoInitializeRemoveLock(&f.remove_lock, unique_ptr::pooltag, 0, 0);
        ExInitializeFastMutex(&f.children_lock);
        InitializeListHead(&f.children);

        if (!parent) {
                return STATUS_SUCCESS;
        }

        auto st = IoAcquireRemoveLock(&parent->remove_lock, f.self);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoAcquireRemoveLock %!STATUS!", st);
                return st;
        }

        f.parent = parent;
        auto &d = f.device;

        ExInitializeFastMutex(&d.iso_lock);
        InitializeListHead(&d.sibling_entry);

        d.iso.mode = isolation_invalid;
        d.bus_present = 1;

        return STATUS_SUCCESS;
}

/*
 * filter_ext must be zero-initialized, IoCreateDevice guarantees that.
 */
_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED void do_destroy(_Inout_ filter_ext &f)
{
        PAGED_CODE();

        destroy_relations(f.previous);
        NT_ASSERT(IsListEmpty(&f.children));

        if (!f.is_hub()) {
                {
                        wdm::fast_mutex lck(f.parent->children_lock);
                        if (auto e = &f.device.sibling_entry; !IsListEmpty(e)) {
                                RemoveEntryList(e);
                                InitializeListHead(e);
                        }
                }
                IoReleaseRemoveLock(&f.parent->remove_lock, f.self);
        } else if (auto &obj = f.hub.vhci) {
                ObDereferenceObject(obj); // see get_vhci_device
                obj = nullptr;
        }
}

/*
 * Do not check that HardwareID is "USB\ROOT_HUB30" because above usbip2_ude can be nothing else.
 *
 * Although usbip2_vhci_flt prepends USB\ROOT_HUB30&USBIP_WIN2 only to usbip2_ude's virtual root hub
 * and usbip2_filter.inf matches only that HWID, this check is retained as defense-in-depth against:
 * - stale USB\ROOT_HUB30 filter bindings left from pre-usbip2_vhci_flt installs/upgrades (e.g. manual
 *   pnputil updates, leftover oem*.inf, or deferred CR_REMOVE_VETOED hub restarts),
 * - manual UpperFilters misconfiguration or another driver exposing USB\ROOT_HUB30&USBIP_WIN2.
 * Without it, attaching to a physical root hub would attach child FiDOs to every physical USB device
 * and fail their IRP_MN_START_DEVICE (fail-closed) when apply_isolation() -> get_vhci_device()
 * returns STATUS_NOT_FOUND.
 *
 * for (auto cur = IoGetAttachedDeviceReference(pdo); cur; ) { // @see IoGetDeviceAttachmentBaseRef
 *         auto lower = IoGetLowerDeviceObject(cur);
 *         ObDereferenceObject(cur);
 *         cur = lower;
 * }
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_above_vhci(_In_ DRIVER_OBJECT *driver)
{
        PAGED_CODE();

        if (!(driver && has_text(driver->DriverName))) {
                return false;
        }

        TraceDbg("'%!USTR!'", &driver->DriverName);

        DECLARE_CONST_UNICODE_STRING(prefix, L"\\Driver\\");

        UNICODE_STRING fname;
        RtlUnicodeStringInit(&fname, driver_filename);

        DECLARE_UNICODE_STRING_SIZE(driver_name, 64);
        NT_VERIFY(NT_SUCCESS(RtlUnicodeStringCopy(&driver_name, &prefix)));
        NT_VERIFY(NT_SUCCESS(RtlUnicodeStringCat(&driver_name, &fname)));

        return RtlEqualUnicodeString(&driver->DriverName, &driver_name, true);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_device_property_string(
        _In_ DEVICE_OBJECT *pdo,
        _In_ const DEVPROPKEY &key,
        _Out_writes_(cch) wchar_t *buf,
        _In_ ULONG cch,
        _Out_ UNICODE_STRING &str)
{
        PAGED_CODE();
        NT_ASSERT(cch);

        str = {};
        *buf = L'\0';

        ULONG req_sz{};
        DEVPROPTYPE type{};
        auto st = IoGetDevicePropertyData(pdo, &key, LOCALE_NEUTRAL, 0,
                        (cch - 1)*sizeof(*buf), buf, &req_sz, &type);

        if (!NT_SUCCESS(st)) {
                return st;
        }

        if (type != DEVPROP_TYPE_STRING || (req_sz % sizeof(*buf))) {
                return STATUS_OBJECT_TYPE_MISMATCH;
        }

        auto written_cch = req_sz/sizeof(*buf);
        buf[min(written_cch, cch - 1)] = L'\0';

        return RtlUnicodeStringInit(&str, buf);
}

/*
 * IoGetDeviceObjectPointer adds a reference to the FILE_OBJECT.
 * We take an extra reference on DEVICE_OBJECT and immediately dereference
 * the FILE_OBJECT. ObDereferenceObject on the returned device must be called
 * when no longer needed.
 * @see do_destroy
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED DEVICE_OBJECT* open_matching_vhci(
        _In_ UNICODE_STRING &link, _In_ const UNICODE_STRING &expected_parent)
{
        PAGED_CODE();

        FILE_OBJECT *file;
        DEVICE_OBJECT *dev;
        auto st = IoGetDeviceObjectPointer(&link, FILE_READ_DATA, &file, &dev);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_WARNING, "IoGetDeviceObjectPointer('%!USTR!') %!STATUS!", &link, st);
                return nullptr;
        }
        wdm::object_reference file_ref(file, false);

        wdm::object_reference vhci_pdo(IoGetDeviceAttachmentBaseRef(dev), false);

        wchar_t inst_buf[max_device_id_len];
        UNICODE_STRING inst_id;
        st = get_device_property_string(vhci_pdo.get<DEVICE_OBJECT>(), DEVPKEY_Device_InstanceId,
                                        inst_buf, ARRAYSIZE(inst_buf), inst_id);

        if (NT_SUCCESS(st) && RtlEqualUnicodeString(&inst_id, &expected_parent, true)) {
                ObReferenceObject(dev); // keep dev alive after file_ref drops its FILE_OBJECT reference
                return dev;
        }

        return nullptr;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_vhci_device(_Inout_ filter_ext &fltr, _Out_ DEVICE_OBJECT* &vhci)
{
        PAGED_CODE();
        NT_ASSERT(fltr.is_hub());

        if (auto d = get_hub_vhci(fltr)) {
                vhci = d;
                return STATUS_SUCCESS;
        }

        vhci = nullptr;

        wchar_t parent_buf[max_device_id_len];
        UNICODE_STRING expected_parent;
        auto st = get_device_property_string(fltr.pdo, DEVPKEY_Device_Parent,
                                             parent_buf, ARRAYSIZE(parent_buf), expected_parent);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoGetDevicePropertyData(Device_Parent) %!STATUS!", st);
                return st;
        }

        device_interfaces_ptr list;
        st = get_device_interfaces(list, vhci::GUID_DEVINTERFACE_USBIP_VHCI);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoGetDeviceInterfaces %!STATUS!", st);
                return st;
        }

        for (auto p = list.get(); *p; ) {

                UNICODE_STRING link;
                if (!NT_SUCCESS(RtlUnicodeStringInit(&link, p))) {
                        break;
                }
                p += length_cch(link) + 1;

                auto dev = open_matching_vhci(link, expected_parent);
                if (!dev) {
                        continue;
                }

                auto target = reinterpret_cast<PVOID*>(&fltr.hub.vhci);
                if (auto prev = static_cast<DEVICE_OBJECT*>(InterlockedCompareExchangePointer(target, dev, nullptr))) {
                        ObDereferenceObject(dev);
                        dev = prev;
                }

                vhci = dev;
                return STATUS_SUCCESS;
        }

        return STATUS_NOT_FOUND;
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED DEVICE_RELATIONS* usbip::clone_relations(_In_ const DEVICE_RELATIONS &src)
{
        PAGED_CODE();

        if (constexpr auto max_extra = (MAXULONG - sizeof(src))/sizeof(*src.Objects);
            src.Count > 1 && (src.Count - 1) > max_extra) {
                Trace(TRACE_LEVEL_ERROR, "Relations count overflow: %lu", src.Count);
                return nullptr;
        }

        auto sz = sizeof_anysize_struct(DEVICE_RELATIONS, Objects, src.Count);

        unique_ptr ptr(uninitialized, PagedPool, sz);
        if (!ptr) {
                Trace(TRACE_LEVEL_ERROR, "Can't allocate %Iu bytes", sz);
                return nullptr;
        }
        auto dst = ptr.get<DEVICE_RELATIONS>();

        if (src.Count) {
                static_assert(sizeof(src) == offset_plus_size(DEVICE_RELATIONS, Objects));
                RtlCopyMemory(dst, &src, sz);
                for (ULONG i = 0; i < src.Count; ++i) {
                        NT_ASSERT(src.Objects[i]);
                        ObReferenceObject(src.Objects[i]);
                }
        } else {
                *dst = {};
        }

        return ptr.release<DEVICE_RELATIONS>();
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED DEVICE_RELATIONS* usbip::clone_relations_retry(
        _In_ const DEVICE_RELATIONS &src, _In_ ULONG max_attempts, _In_ LONGLONG delay_ms)
{
        PAGED_CODE();

        if (!max_attempts) {
                return nullptr;
        }

        for (ULONG i = 1; ; ++i) {
                if (auto r = clone_relations(src)) {
                        return r;
                }

                if (i >= max_attempts) {
                        Trace(TRACE_LEVEL_ERROR, "clone_relations failed after %lu attempts (%lu relations)", i, src.Count);
                        return nullptr;
                }

                auto interval = wdm::make_timeout(delay_ms*wdm::msec, wdm::period::relative);
                KeDelayExecutionThread(KernelMode, false, &interval);
        }
}

_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED void usbip::destroy_relations(_Inout_ DEVICE_RELATIONS* &relations)
{
        PAGED_CODE();

        if (!relations) {
                return;
        }

        for (ULONG i = 0; i < relations->Count; ++i) {
                NT_ASSERT(relations->Objects[i]);
                ObDereferenceObject(relations->Objects[i]);
        }

        unique_ptr{relations};
        relations = nullptr;
}

_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED void usbip::destroy(_Inout_ filter_ext &f)
{
        PAGED_CODE();
        Trace(TRACE_LEVEL_INFORMATION, "%04x", ptr04x(f.self));

        if (auto &target = f.target) {
                IoDetachDevice(target);
                target = nullptr;
        }

        do_destroy(f);
        IoDeleteDevice(f.self);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED attach_state usbip::get_attach_state(_In_ const DRIVER_OBJECT *drvobj, _In_ DEVICE_OBJECT *pdo)
{
        PAGED_CODE();

        NT_ASSERT(drvobj);
        NT_ASSERT(pdo);

        auto top = IoGetAttachedDeviceReference(pdo);
        if (top == pdo) {
                ObDereferenceObject(top);
                return attach_state::bare;
        }

        for (auto cur = top; cur; ) {

                auto found = cur->DriverObject == drvobj;
                auto lower = found ? nullptr : IoGetLowerDeviceObject(cur);

                ObDereferenceObject(cur);

                if (found) {
                        return attach_state::attached;
                }

                cur = lower;
        }

        return attach_state::other_attached;
}

/*
 * Checks whether a child/grandchild PDO created below a USB device (or composite
 * function) should have an is_function() FiDO attached during BusRelations filtering:
 * - \Driver\usbccgp: composite function PDOs (USB\VID_...&MI_xx)
 * - \Driver\HidUsb: HID child/grandchild collection PDOs (HID\...)
 * Attaching FiDOs to these PDOs propagates DEVPKEY_Device_SessionId, stack-wide
 * device DACLs (set_device_dacl), and IRP_MJ_CREATE isolation down to individual
 * interfaces/collections, while unrelated child PDOs (e.g. USBSTOR disk PDOs) are excluded
 * (USB storage PDOs are denied directly in isolated modes during IRP_MN_START_DEVICE).
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::is_filterable_child_driver(_In_opt_ const DRIVER_OBJECT *driver)
{
        PAGED_CODE();

        if (!(driver && has_text(driver->DriverName))) {
                return false;
        }

        const UNICODE_STRING names[] {
                RTL_CONSTANT_STRING(L"\\Driver\\usbccgp"),
                RTL_CONSTANT_STRING(L"\\Driver\\HidUsb"),
        };

        for (auto &name: names) {
                if (RtlEqualUnicodeString(&driver->DriverName, &name, true)) {
                        return true;
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::query_port_isolation(
        _Inout_ filter_ext &hub, _In_ int port, _In_opt_ DEVICE_OBJECT *pdo,
        _Out_ vhci::isolation_data &data, _Out_opt_ UINT64 *device_id)
{
        PAGED_CODE();

        NT_ASSERT(hub.is_hub());
        data = { .mode = isolation_invalid };
        if (device_id) {
                *device_id = 0;
        }

        if (!(port > 0 && port <= MAX_HUB_PORTS)) {
                Trace(TRACE_LEVEL_ERROR, "invalid port %d", port);
                return STATUS_INVALID_PARAMETER;
        }

        DEVICE_OBJECT *vhci;
        auto st = get_vhci_device(hub, vhci);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        vhci::ioctl::get_port_isolation req { .port = port, .pdo = pdo };
        req.size = sizeof(req);

        st = device_io_control(vhci, vhci::ioctl::INTERNAL_GET_PORT_ISOLATION,
                               &req, sizeof(req), &req, sizeof(req), true);

        if (!NT_SUCCESS(st)) {
                //
        } else if (req.size != sizeof(req)) {
                st = USBIP_ERROR_ABI;
        } else if (req.port != port || !req.device_id) {
                st = USBIP_ERROR_DRIVER_RESPONSE;
        } else {
                data = req.data;
                if (device_id) {
                        *device_id = req.device_id;
                }
        }

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "port %d, %!STATUS!", port, st);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::register_hub_filter(_Inout_ filter_ext &hub, _In_ bool attach)
{
        PAGED_CODE();
        NT_ASSERT(hub.is_hub());

        DEVICE_OBJECT *vhci;
        auto st = get_vhci_device(hub, vhci);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "get_vhci_device %!STATUS!", st);
                return st;
        }

        vhci::ioctl::get_port_isolation req{ .pdo = attach ? hub.pdo : nullptr };
        req.size = sizeof(req);

        st = device_io_control(vhci, vhci::ioctl::INTERNAL_GET_PORT_ISOLATION,
                               &req, sizeof(req), &req, sizeof(req), true);

        if (NT_SUCCESS(st) && req.size != sizeof(req)) {
                st = USBIP_ERROR_ABI;
        }

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "attach %!bool!, %!STATUS!", attach, st);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::get_hub_port_isolation(
        _Inout_ filter_ext &hub, _In_ ULONG port, _Out_ vhci::isolation_data &iso)
{
        PAGED_CODE();
        NT_ASSERT(hub.is_hub());

        iso = { .mode = vhci::isolation::none };
        if (!port) {
                return false;
        }

        wdm::fast_mutex lck(hub.children_lock);

        for (auto e = hub.children.Flink; e != &hub.children; e = e->Flink) {
                auto child = CONTAINING_RECORD(e, filter_ext, device.sibling_entry);
                if (!is_device_present(*child)) {
                        continue;
                }

                ULONG child_port;
                vhci::isolation_data child_iso;
                get_device_isolation(*child, child_port, child_iso);

                if (child_port == port) {
                        iso = child_iso;
                        return true;
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED vhci::isolation_data usbip::get_isolation(_Inout_ filter_ext &fltr)
{
        PAGED_CODE();
        NT_ASSERT(!fltr.is_hub());

        wdm::fast_mutex lck(fltr.device.iso_lock);
        return fltr.device.iso;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED void usbip::get_device_isolation(
        _Inout_ filter_ext &fltr, _Out_ ULONG &port, _Out_ vhci::isolation_data &iso)
{
        PAGED_CODE();
        NT_ASSERT(!fltr.is_hub());

        wdm::fast_mutex lck(fltr.device.iso_lock);
        port = fltr.device.port;
        iso = fltr.device.iso;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED void usbip::set_device_isolation(
        _Inout_ filter_ext &fltr, _In_ ULONG port, _In_ const vhci::isolation_data &iso)
{
        PAGED_CODE();
        NT_ASSERT(!fltr.is_hub());

        wdm::fast_mutex lck(fltr.device.iso_lock);
        InterlockedExchange(reinterpret_cast<LONG*>(&fltr.device.port), static_cast<LONG>(port));
        fltr.device.iso = iso;
}

/*
 * We propagate a few Flags bits, DeviceType, and Characteristics from the device object next beneath us.
 * We need to make these copies because the I/O Manager bases some of its decisions (such as MDL vs.
 * system buffer for read/write requests) on what it sees in the topmost device object.
 *
 * We don't need to copy the SectorSize or AlignmentRequirement members of the lower device object,
 * IoAttachDeviceToDeviceStack will do that automatically.
 *
 * There's ordinarily no need for a filter device object (FiDO) to have its own name. If the function
 * driver names its device object and creates a symbolic link, or registers a device interface for it,
 * an application will be able to open a handle for the device. Every IRP sent to the device gets sent
 * first to the topmost FiDO driver, whether or not that FiDO has its own name.
 *
 * FILE_DEVICE_SECURE_OPEN:
 * We explicitly enforce FILE_DEVICE_SECURE_OPEN on the FiDO. When set, the I/O Manager applies the
 * device object's security descriptor to all open requests—including relative opens and opens with
 * trailing path/file names across the device's namespace. Because ude_filter serves as the security gate
 * for session and user isolation in create (IRP_MJ_CREATE), setting this characteristic ensures
 * that the I/O Manager performs security checks across the entire namespace and dispatches every open
 * request to this driver, preventing unprivileged callers from bypassing access checks via relative or
 * namespace opens even if the underlying PDO or FDO did not set this flag.
 */
_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED NTSTATUS usbip::do_add_device(
        _In_ DRIVER_OBJECT *drvobj,
        _In_ DEVICE_OBJECT *pdo,
        _In_opt_ filter_ext *parent,
        _Out_opt_ filter_ext **out_fltr)
{
        PAGED_CODE();

        filter_ext *fltr{};
        DEVICE_OBJECT *fido{}; // Filter Device Object

        auto st = IoCreateDevice(drvobj, sizeof(*fltr), nullptr, FILE_DEVICE_UNKNOWN, 0, false, &fido);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoCreateDevice %!STATUS!", st);
                return st;
        }
        fltr = get_filter_ext(fido); // zeroed by IoCreateDevice

        fltr->self = fido;
        fltr->pdo = pdo;

        st = init(*fltr, parent);
        if (!NT_SUCCESS(st)) {
                destroy(*fltr);
                return st;
        }

        auto &target = fltr->target; // FDO or another FiDO

        target = IoAttachDeviceToDeviceStack(fido, pdo); // object to which fido was attached
        if (!target) {
                st = STATUS_NO_SUCH_DEVICE;
                Trace(TRACE_LEVEL_ERROR, "IoAttachDeviceToDeviceStack %!STATUS!", st);
                destroy(*fltr);
                return st;
        }

        fido->DeviceType = target->DeviceType;
        fltr->orig_secure_open = (target->Characteristics & FILE_DEVICE_SECURE_OPEN) != 0;
        fido->Characteristics = target->Characteristics | FILE_DEVICE_SECURE_OPEN;
        fido->Flags |= target->Flags & (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE | DO_POWER_INRUSH);

        Trace(TRACE_LEVEL_INFORMATION, "FiDO %04x, pdo %04x (DeviceType %#lx), target %04x (DeviceType %#lx)",
                ptr04x(fido), ptr04x(pdo), pdo->DeviceType, ptr04x(target), target->DeviceType);

        if (!fltr->is_hub()) {
                wdm::fast_mutex lck(fltr->parent->children_lock);
                InsertTailList(&fltr->parent->children, &fltr->device.sibling_entry);
        }

        if (out_fltr) {
                *out_fltr = fltr;
        }

        fido->Flags &= ~DO_DEVICE_INITIALIZING;
        return STATUS_SUCCESS;
}

/*
 * Registered as an upper filter for USB\ROOT_HUB30&USBIP_WIN2 (virtual root hubs
 * whose HardwareID is prepended by usbip2_vhci_flt), with is_above_vhci kept as
 * defense-in-depth so non-usbip hubs are skipped with STATUS_SUCCESS.
 * For usbip2_ude's virtual root hub (is_above_vhci), return any do_add_device()
 * failure to PnP (fail-closed) so the emulated hub cannot start without
 * usbip2_filter's isolation and URB handling attached.
 */
_Function_class_(DRIVER_ADD_DEVICE)
_IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_
PAGED NTSTATUS usbip::add_device(_In_ DRIVER_OBJECT *drvobj, _In_ DEVICE_OBJECT *hub_or_hci_pdo)
{
        PAGED_CODE();
        Trace(TRACE_LEVEL_INFORMATION, "drv %04x, pdo %04x", ptr04x(drvobj), ptr04x(hub_or_hci_pdo));

        if (!is_above_vhci(hub_or_hci_pdo->DriverObject)) {
                TraceDbg("Skip this device");
                return STATUS_SUCCESS;
        }

        auto st = do_add_device(drvobj, hub_or_hci_pdo, nullptr);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_CRITICAL, "Failed to add a device");
        }
        return st;
}
