/*
 * Copyright (c) 2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include <ntifs.h>

#include "volume_isolation.h"
#include "trace.h"
#include "volume_isolation.tmh"

#include "driver.h"
#include "vhci.h"
#include "device.h"

#include <libdrv/strconv.h>
#include <libdrv/security.h>
#include <libdrv/handle_ptr.h>
#include <libdrv/irp.h>
#include <libdrv/rundown.h>
#include <libdrv/timeout.h>

#include <ntddstor.h>
#include <ntddvol.h>
#include <wdmguid.h>
#include <devpkey.h>
#include <ntstrsafe.h>

using namespace usbip;
using namespace libdrv;

namespace usbip
{

struct device_isolation_ctx
{
        LONG volume_letters['Z' - 'A' + 1]; // HarddiskVolume number indexed by drive letter 'A'..'Z'

        struct {
                FAST_MUTEX lock;
                DEVICE_OBJECT *usb_pdo; // referenced USB PDO, protected by lock
                LIST_ENTRY child_pdos; // child_pdo_entry list for \Driver\usbccgp MI_xx PDOs, protected by lock
                wchar_t instance_id[max_device_id_len]; // DEVPKEY_Device_InstanceId of USB PDO
        } pdo;

        LONG filter_verified; // ude_filter verified port & PDO via INTERNAL_GET_PORT_ISOLATION
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(device_isolation_ctx, get_device_isolation_ctx)

} // namespace usbip

namespace
{

enum class notif_kind { volume, disk, cdrom };
enum class volume_match { none, partial, all };

struct vhci_volume_ctx
{
        void *volume_notification; // IoRegisterPlugPlayNotification(GUID_DEVINTERFACE_VOLUME)
        void *disk_notification;   // IoRegisterPlugPlayNotification(GUID_DEVINTERFACE_DISK)
        void *cdrom_notification;  // IoRegisterPlugPlayNotification(GUID_DEVINTERFACE_CDROM)
        EX_RUNDOWN_REF rundown;
        KEVENT stop_event;

        struct {
                KEVENT lock; // embedded SynchronizationEvent so cleanup works after KMDF disposes children
                LIST_ENTRY list; // pending_letter_sweep list, protected by lock
                WDFTIMER timer;
        } sweep;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(vhci_volume_ctx, get_vhci_volume_ctx)

struct sweep_timer_ctx
{
        vhci_volume_ctx *vol;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(sweep_timer_ctx, get_sweep_timer_ctx)

struct pending_letter_sweep
{
        LIST_ENTRY entry;
        UDECXUSBDEVICE device; // owns one WdfObjectReference
        ULONGLONG deadline;    // KeQueryUnbiasedInterruptTime() deadline in 100ns units
        LONG vol_id;
        USHORT attempts;
        WCHAR nt_buf[MAX_PATH];
};

struct volume_workitem_ctx
{
        notif_kind kind;
        WCHAR link_buf[512];
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(volume_workitem_ctx, get_volume_workitem_ctx)

struct child_pdo_entry
{
        LIST_ENTRY entry;
        DEVICE_OBJECT *pdo; // referenced
};

struct pdo_props_snapshot
{
        enum { max_child_pdos = 32 };

        wchar_t expected_buf[max_device_id_len]{};
        UNICODE_STRING expected_id{};
        wdm::object_reference usb_pdo;
        wdm::object_reference child_pdos[max_child_pdos];
        ULONG child_pdo_cnt{};
};

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void splice_list(_Inout_ LIST_ENTRY &src, _Out_ LIST_ENTRY &dst)
{
        InitializeListHead(&dst);
        if (!IsListEmpty(&src)) {
                dst.Flink = src.Flink;
                dst.Blink = src.Blink;
                dst.Flink->Blink = &dst;
                dst.Blink->Flink = &dst;
                InitializeListHead(&src);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void free_child_pdos(_Inout_ LIST_ENTRY &head)
{
        while (!IsListEmpty(&head)) {
                auto entry = RemoveHeadList(&head);
                auto item = CONTAINING_RECORD(entry, child_pdo_entry, entry);
                if (item->pdo) {
                        ObDereferenceObjectDeferDelete(item->pdo);
                }
                unique_ptr{item};
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_usbccgp_pdo(_In_ DEVICE_OBJECT *pdo)
{
        PAGED_CODE();

        auto driver = pdo->DriverObject;
        if (!(driver && has_text(driver->DriverName))) {
                return false;
        }

        DECLARE_CONST_UNICODE_STRING(name, L"\\Driver\\usbccgp");
        return RtlEqualUnicodeString(&driver->DriverName, &name, true);
}

/*
 * Opens a storage device interface or NT device link and resolves the underlying
 * storage stack base PDO (and optionally topmost attached device object) from
 * file_obj->DeviceObject rather than IoGetDeviceObjectPointer's related device
 * object, which traverses Vpb->DeviceObject onto mounted filesystem VDOs
 * (e.g., CDFS/UDFS/RAW on CD-ROM or superfloppy disks).
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS open_storage_stack(
        _In_ const UNICODE_STRING &link,
        _Out_ wdm::object_reference &file_ref,
        _Out_ wdm::object_reference &base_pdo,
        _Out_opt_ wdm::object_reference *top_dev = nullptr)
{
        PAGED_CODE();
        file_ref.reset();
        base_pdo.reset();
        if (top_dev) {
                top_dev->reset();
        }

        FILE_OBJECT *file_obj{};
        DEVICE_OBJECT *related_dev{};
        auto st = IoGetDeviceObjectPointer(
                        const_cast<UNICODE_STRING*>(&link), FILE_READ_ATTRIBUTES, &file_obj, &related_dev);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        file_ref.reset(file_obj, false);

        if (!file_obj->DeviceObject) {
                file_ref.reset();
                return STATUS_NO_SUCH_DEVICE;
        }

        base_pdo.reset(IoGetDeviceAttachmentBaseRef(file_obj->DeviceObject), false);
        if (top_dev) {
                top_dev->reset(IoGetAttachedDeviceReference(file_obj->DeviceObject), false);
        }

        return STATUS_SUCCESS;
}

/*
 * Not PAGED: EvtDestroyCallback on a UDECXUSBDEVICE can be invoked at DISPATCH_LEVEL.
 */
_Function_class_(EVT_WDF_OBJECT_CONTEXT_DESTROY)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void destroy_device_isolation(_In_ WDFOBJECT object)
{
        auto iso = get_device_isolation_ctx(object);
        if (!iso) {
                return;
        }

        if (auto &pdo = iso->pdo.usb_pdo) {
                ObDereferenceObjectDeferDelete(pdo);
                pdo = nullptr;
        }

        free_child_pdos(iso->pdo.child_pdos);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool parse_number_suffix(
        _In_ const UNICODE_STRING &nt_device, _In_ const UNICODE_STRING &prefix,
        _In_ LONG64 min_val, _In_ LONG64 max_val, _Out_ LONG64 &val)
{
        PAGED_CODE();
        val = 0;

        if (!(NT_SUCCESS(RtlUnicodeStringValidate(&nt_device)) &&
              RtlPrefixUnicodeString(&prefix, &nt_device, true))) {
                return false;
        }

        const auto prefix_cch = length_cch(prefix);
        const auto total_cch = length_cch(nt_device);
        if (total_cch <= prefix_cch) {
                return false;
        }

        LONG64 num{};
        for (USHORT i = prefix_cch; i < total_cch; ++i) {
                auto ch = nt_device.Buffer[i];
                if (!isdigit(ch)) {
                        return false;
                }

                if (num = 10*num + (ch - L'0'); num > max_val) {
                        return false;
                }
        }

        if (num < min_val) {
                return false;
        }

        val = num;
        return true;
}

/*
 * Encodes volume and CD-ROM NT device names into a non-zero LONG for volume_letters[]:
 * - \Device\HarddiskVolume<N> (N >= 1) -> +N
 * - \Device\CdRom<N>          (N >= 0) -> -(N + 1)
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool parse_volume_or_cdrom_id(
        _In_ const UNICODE_STRING &nt_device, _Out_ LONG &vol_id, _Out_ bool &is_cdrom)
{
        PAGED_CODE();
        vol_id = 0;
        is_cdrom = false;

        DECLARE_CONST_UNICODE_STRING(vol_prefix, L"\\Device\\HarddiskVolume");
        DECLARE_CONST_UNICODE_STRING(cdrom_prefix, L"\\Device\\CdRom");

        LONG64 num{};
        if (parse_number_suffix(nt_device, vol_prefix, 1, MAXLONG, num)) {
                vol_id = static_cast<LONG>(num);
                return true;
        }

        if (parse_number_suffix(nt_device, cdrom_prefix, 0, MAXLONG - 1, num)) {
                vol_id = -static_cast<LONG>(num + 1);
                is_cdrom = true;
                return true;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void save_volume_letter(_Inout_ device_isolation_ctx &iso, _In_ LONG vol_id, _In_ wchar_t letter)
{
        letter = ascii_toupper(letter);

        if (is_drive_letter(letter) && vol_id) {
                auto idx = letter - L'A';
                InterlockedExchange(&iso.volume_letters[idx], vol_id);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto lookup_volume_letter(_In_ const device_isolation_ctx &iso, _In_ LONG vol_id)
{
        if (!vol_id) {
                return L'\0';
        }

        for (int i = 0; i < ARRAYSIZE(iso.volume_letters); ++i) {
                auto cur = InterlockedCompareExchange(const_cast<LONG*>(&iso.volume_letters[i]), 0, 0);
                if (cur == vol_id) {
                        return static_cast<wchar_t>(L'A' + i);
                }
        }

        return L'\0';
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto query_symbolic_link_target(
        _In_ const UNICODE_STRING &link_name, _Inout_ UNICODE_STRING &target)
{
        PAGED_CODE();

        OBJECT_ATTRIBUTES attr;
        InitializeObjectAttributes(&attr, const_cast<UNICODE_STRING*>(&link_name),
                                   OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);

        HANDLE h;
        auto st = ZwOpenSymbolicLinkObject(&h, SYMBOLIC_LINK_QUERY, &attr);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        zw_handle del(h);

        return ZwQuerySymbolicLinkObject(h, &target, nullptr);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto open_for_query(_Out_ zw_handle &handle, _In_ const UNICODE_STRING &path)
{
        PAGED_CODE();

        OBJECT_ATTRIBUTES attr;
        InitializeObjectAttributes(&attr, const_cast<UNICODE_STRING*>(&path),
                                   OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);

        HANDLE h{};
        IO_STATUS_BLOCK iost;

        auto st = ZwOpenFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attr, &iost,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);

        handle.reset(h);
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto query_object_name(_In_ DEVICE_OBJECT *devobj, _Inout_ UNICODE_STRING &name)
{
        PAGED_CODE();

        alignas(OBJECT_NAME_INFORMATION) UCHAR buf[sizeof(OBJECT_NAME_INFORMATION) + MAX_PATH*sizeof(wchar_t)]{};
        auto info = reinterpret_cast<OBJECT_NAME_INFORMATION*>(buf);

        ULONG actual_sz{};
        auto st = ObQueryNameString(devobj, info, sizeof(buf), &actual_sz);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        return RtlUnicodeStringCopy(&name, &info->Name);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto query_device_object_name(_In_ HANDLE file_handle, _Inout_ UNICODE_STRING &name)
{
        PAGED_CODE();

        FILE_OBJECT *fobj{};
        auto st = ObReferenceObjectByHandle(file_handle, 0, *IoFileObjectType, KernelMode,
                                            reinterpret_cast<PVOID*>(&fobj), nullptr);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        wdm::object_reference fref(fobj, false);

        if (!fobj->DeviceObject) {
                return STATUS_NO_SUCH_DEVICE;
        }

        return query_object_name(fobj->DeviceObject, name);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool query_cdrom_nt_device(
        _In_ const UNICODE_STRING &link, _Inout_ UNICODE_STRING &nt_device, _Out_ LONG &vol_id)
{
        PAGED_CODE();
        vol_id = 0;

        wdm::object_reference file_ref;
        wdm::object_reference base_pdo;
        wdm::object_reference top_dev;

        auto st = open_storage_stack(link, file_ref, base_pdo, &top_dev);
        if (!NT_SUCCESS(st)) {
                return false;
        }

        for (auto cur = static_cast<DEVICE_OBJECT*>(top_dev.release()); cur; ) {
                wdm::object_reference cur_ref(cur, false);
                auto lower = IoGetLowerDeviceObject(cur);

                nt_device.Length = 0;
                bool is_cd{};
                if (NT_SUCCESS(query_object_name(cur, nt_device)) &&
                    parse_volume_or_cdrom_id(nt_device, vol_id, is_cd) && is_cd) {
                        if (lower) {
                                ObDereferenceObject(lower);
                        }
                        return true;
                }

                cur = lower;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto harden_handle_device_dacl(
        _In_ HANDLE file_handle, _In_ const sid_blob &user_sid, _In_ const sid_blob &logon_sid)
{
        PAGED_CODE();

        FILE_OBJECT *fobj{};
        auto st = ObReferenceObjectByHandle(file_handle, 0, *IoFileObjectType, KernelMode,
                                            reinterpret_cast<PVOID*>(&fobj), nullptr);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        wdm::object_reference fref(fobj, false);

        if (!fobj->DeviceObject) {
                return STATUS_NO_SUCH_DEVICE;
        }

        wdm::object_reference base(IoGetDeviceAttachmentBaseRef(fobj->DeviceObject), false);
        return libdrv::set_volume_dacl(base.get<DEVICE_OBJECT>(), user_sid, logon_sid);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_storage_device_number(_In_ DEVICE_OBJECT *devobj, _Out_ ULONG &disk_number)
{
        PAGED_CODE();

        STORAGE_DEVICE_NUMBER sdn;
        auto st = device_io_control(devobj, IOCTL_STORAGE_GET_DEVICE_NUMBER,
                                    nullptr, 0, &sdn, sizeof(sdn));

        disk_number = NT_SUCCESS(st) ? sdn.DeviceNumber : 0;
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto is_usb_pdo_child(_In_ DEVICE_OBJECT *usb_pdo, _In_ const UNICODE_STRING &child_id)
{
        PAGED_CODE();

        ULONG req_sz{};
        DEVPROPTYPE prop_type{};
        auto st = IoGetDevicePropertyData(usb_pdo, &DEVPKEY_Device_Children, LOCALE_NEUTRAL, 0,
                                          0, nullptr, &req_sz, &prop_type);

        if (st != STATUS_BUFFER_TOO_SMALL || req_sz < sizeof(wchar_t) ||
            req_sz > 64*1024 || (req_sz % sizeof(wchar_t))) {
                return false;
        }

        const auto buf_sz = req_sz;
        unique_ptr buf(PagedPool, buf_sz + sizeof(wchar_t)); // extra zeroed wchar guarantees termination
        if (!buf) {
                return false;
        }

        st = IoGetDevicePropertyData(usb_pdo, &DEVPKEY_Device_Children, LOCALE_NEUTRAL, 0,
                                     buf_sz, buf.get(), &req_sz, &prop_type);

        if (!(NT_SUCCESS(st) && prop_type == DEVPROP_TYPE_STRING_LIST &&
              req_sz >= sizeof(wchar_t) && req_sz <= buf_sz && !(req_sz % sizeof(wchar_t)))) {
                return false;
        }

        auto p = buf.get<wchar_t>();
        auto end = p + req_sz/sizeof(wchar_t);

        while (p < end && *p) {
                UNICODE_STRING cur;
                st = RtlUnicodeStringInit(&cur, p);
                if (!NT_SUCCESS(st)) {
                        break;
                }

                if (RtlEqualUnicodeString(&cur, &child_id, true)) {
                        return true;
                }

                p += length_cch(cur) + 1;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool wait_stop_or_timeout(_Inout_ vhci_volume_ctx &vol, _In_ LONG msec)
{
        PAGED_CODE();
        auto interval = wdm::make_timeout(msec * wdm::msec, wdm::period::relative);
        return KeWaitForSingleObject(&vol.stop_event, Executive, KernelMode, false, &interval) == STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void copy_pdo_props(_Inout_ device_isolation_ctx &iso, _Out_ pdo_props_snapshot &snap)
{
        PAGED_CODE();

        snap = {};

        {
                wdm::fast_mutex lck(iso.pdo.lock);
                RtlCopyMemory(snap.expected_buf, iso.pdo.instance_id, sizeof(snap.expected_buf));
                if (iso.pdo.usb_pdo) {
                        snap.usb_pdo.reset(iso.pdo.usb_pdo);
                }

                for (auto e = iso.pdo.child_pdos.Flink;
                     e != &iso.pdo.child_pdos && snap.child_pdo_cnt < pdo_props_snapshot::max_child_pdos;
                     e = e->Flink) {
                        auto item = CONTAINING_RECORD(e, child_pdo_entry, entry);
                        if (item->pdo) {
                                snap.child_pdos[snap.child_pdo_cnt++].reset(item->pdo);
                        }
                }
        }

        snap.expected_buf[max_device_id_len - 1] = L'\0';
        if (*snap.expected_buf) {
                auto st = RtlUnicodeStringInit(&snap.expected_id, snap.expected_buf);
                if (!NT_SUCCESS(st)) {
                        snap.expected_id = {};
                }
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto is_disk_pdo_on_device(_In_ DEVICE_OBJECT *disk_pdo, _In_ const pdo_props_snapshot &snap)
{
        PAGED_CODE();

        wchar_t parent_buf[max_device_id_len]{}; // must be zeroed
        ULONG req_sz;
        DEVPROPTYPE prop_type;

        auto st = IoGetDevicePropertyData(disk_pdo, &DEVPKEY_Device_Parent, LOCALE_NEUTRAL, 0,
                        sizeof(parent_buf) - sizeof(*parent_buf), parent_buf, &req_sz, &prop_type);

        UNICODE_STRING parent;
        if (!(NT_SUCCESS(st) && prop_type == DEVPROP_TYPE_STRING &&
              NT_SUCCESS(RtlUnicodeStringInit(&parent, parent_buf)))) {
                return false;
        }

        if (has_text(snap.expected_id) && RtlEqualUnicodeString(&parent, &snap.expected_id, true)) {
                return true;
        }

        auto usb_pdo = snap.usb_pdo.get<DEVICE_OBJECT>();
        if (usb_pdo && !has_text(snap.expected_id)) {
                wchar_t usb_id_buf[max_device_id_len]{};
                st = IoGetDevicePropertyData(usb_pdo, &DEVPKEY_Device_InstanceId, LOCALE_NEUTRAL, 0,
                                sizeof(usb_id_buf) - sizeof(*usb_id_buf), usb_id_buf, &req_sz, &prop_type);
                UNICODE_STRING usb_id;
                if (NT_SUCCESS(st) && prop_type == DEVPROP_TYPE_STRING &&
                    NT_SUCCESS(RtlUnicodeStringInit(&usb_id, usb_id_buf)) &&
                    RtlEqualUnicodeString(&parent, &usb_id, true)) {
                        return true;
                }
        }

        if (usb_pdo && is_usb_pdo_child(usb_pdo, parent)) {
                return true;
        }

        for (ULONG i = 0; i < snap.child_pdo_cnt; ++i) {
                if (is_usb_pdo_child(snap.child_pdos[i].get<DEVICE_OBJECT>(), parent)) {
                        return true;
                }
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool is_missing_device_status(_In_ NTSTATUS st)
{
        PAGED_CODE();

        switch (st) {
        case STATUS_OBJECT_NAME_NOT_FOUND:
        case STATUS_OBJECT_PATH_NOT_FOUND:
        case STATUS_NO_SUCH_DEVICE:
        case STATUS_DEVICE_DOES_NOT_EXIST:
        case STATUS_DEVICE_REMOVED:
        case STATUS_PLUGPLAY_NO_DEVICE:
        case STATUS_DELETE_PENDING:
                return true;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto match_disk_link(
        _In_ const UNICODE_STRING &link,
        _In_ ULONG disk_number,
        _In_ const pdo_props_snapshot &snap,
        _Out_ bool &on_device,
        _Out_ bool &had_error)
{
        PAGED_CODE();
        on_device = false;
        had_error = false;

        wdm::object_reference file_ref;
        wdm::object_reference disk_pdo;
        wdm::object_reference top_dev;

        auto st = open_storage_stack(link, file_ref, disk_pdo, &top_dev);
        if (!NT_SUCCESS(st)) {
                had_error = !is_missing_device_status(st);
                return false;
        }

        ULONG num;
        st = get_storage_device_number(top_dev.get<DEVICE_OBJECT>(), num);
        if (!NT_SUCCESS(st)) {
                had_error = !is_missing_device_status(st);
                return false;
        }
        if (num != disk_number) {
                return false;
        }

        on_device = is_disk_pdo_on_device(disk_pdo.get<DEVICE_OBJECT>(), snap);
        return true;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS harden_disk_dacl(
        _In_ const UNICODE_STRING &link, _In_ const sid_blob &user_sid, _In_ const sid_blob &logon_sid)
{
        PAGED_CODE();

        wdm::object_reference file_ref;
        wdm::object_reference base;
        auto st = open_storage_stack(link, file_ref, base);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_WARNING, "open_storage_stack(disk '%!USTR!') %!STATUS!", &link, st);
                return st;
        }

        st = libdrv::set_volume_dacl(base.get<DEVICE_OBJECT>(), user_sid, logon_sid);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_WARNING, "set_volume_dacl(disk '%!USTR!') %!STATUS!", &link, st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool find_disk_link(
        _In_ const device_interfaces_ptr &list,
        _In_ ULONG disk_number,
        _In_ const pdo_props_snapshot &snap,
        _Out_ UNICODE_STRING &matched_link,
        _Out_ bool &had_error)
{
        PAGED_CODE();
        matched_link = {};
        had_error = false;

        for (auto p = list.get(); *p; ) {

                UNICODE_STRING link;
                auto st = RtlUnicodeStringInit(&link, p);
                if (!NT_SUCCESS(st)) {
                        break;
                }

                p += length_cch(link) + 1;

                bool on_device{};
                bool link_err{};
                if (match_disk_link(link, disk_number, snap, on_device, link_err)) {
                        had_error = false;
                        if (on_device) {
                                matched_link = link;
                        }
                        return on_device;
                }
                had_error |= link_err;
        }

        return false;
}

/*
 * Two-phase verification: first inspect every extent without mutating any DACL,
 * then harden matched disks. If a volume spans an isolated USB disk and a foreign disk
 * (volume_match::partial), still harden the isolated USB disk(s) so caller can fail closed.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED volume_match check_and_harden_extents(
        _In_ const VOLUME_DISK_EXTENTS &extents,
        _Inout_ device_isolation_ctx &iso,
        _In_ const sid_blob &user_sid,
        _In_ const sid_blob &logon_sid,
        _Out_ NTSTATUS &harden_st,
        _Out_ bool &transient_error)
{
        PAGED_CODE();
        harden_st = STATUS_SUCCESS;
        transient_error = false;

        pdo_props_snapshot snap;
        copy_pdo_props(iso, snap);

        if (!(has_text(snap.expected_id) || snap.usb_pdo || snap.child_pdo_cnt)) {
                return volume_match::none;
        }

        device_interfaces_ptr list;
        auto st = get_device_interfaces(list, GUID_DEVINTERFACE_DISK);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoGetDeviceInterfaces(DISK) %!STATUS!", st);
                transient_error = true;
                return volume_match::none;
        }

        ULONG matched = 0;
        bool had_error = false;
        for (ULONG i = 0; i < extents.NumberOfDiskExtents; ++i) {
                UNICODE_STRING dummy;
                bool err{};
                if (find_disk_link(list, extents.Extents[i].DiskNumber, snap, dummy, err)) {
                        ++matched;
                }
                had_error |= err;
        }

        if (!matched) {
                transient_error = had_error;
                return volume_match::none;
        }

        for (ULONG i = 0; i < extents.NumberOfDiskExtents; ++i) {
                UNICODE_STRING link;
                bool err{};
                if (find_disk_link(list, extents.Extents[i].DiskNumber, snap, link, err)) {
                        auto dst_st = harden_disk_dacl(link, user_sid, logon_sid);
                        if (!NT_SUCCESS(dst_st) && NT_SUCCESS(harden_st)) {
                                harden_st = dst_st;
                        }
                } else if (err && NT_SUCCESS(harden_st)) {
                        harden_st = STATUS_DEVICE_NOT_READY;
                }
        }

        return matched == extents.NumberOfDiskExtents ? volume_match::all : volume_match::partial;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED volume_match verify_multi_extent_volume(
        _In_ HANDLE vol_handle,
        _In_ ULONG cnt,
        _Inout_ device_isolation_ctx &iso,
        _In_ const sid_blob &user_sid,
        _In_ const sid_blob &logon_sid,
        _Out_ NTSTATUS &harden_st,
        _Out_ bool &transient_error)
{
        PAGED_CODE();
        harden_st = STATUS_SUCCESS;
        transient_error = false;

        const auto sz = sizeof_anysize_struct(VOLUME_DISK_EXTENTS, Extents, cnt);

        unique_ptr buf(PagedPool, sz);
        if (!buf) {
                transient_error = true;
                return volume_match::none;
        }
        auto extents = buf.get<VOLUME_DISK_EXTENTS>();

        IO_STATUS_BLOCK iost;
        auto st = ZwDeviceIoControlFile(vol_handle, nullptr, nullptr, nullptr, &iost,
                        IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, extents, static_cast<ULONG>(sz));

        if (!(st == STATUS_SUCCESS && iost.Information >= sizeof(*extents) &&
              extents->NumberOfDiskExtents && extents->NumberOfDiskExtents <= cnt &&
              iost.Information >= sizeof_anysize_struct(VOLUME_DISK_EXTENTS, Extents, extents->NumberOfDiskExtents))) {
                transient_error = !is_missing_device_status(st);
                return volume_match::none;
        }

        return check_and_harden_extents(*extents, iso, user_sid, logon_sid, harden_st, transient_error);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED volume_match verify_volume_on_device(
        _In_ HANDLE vol_handle,
        _Inout_ device_isolation_ctx &iso,
        _In_ const sid_blob &user_sid,
        _In_ const sid_blob &logon_sid,
        _Out_ NTSTATUS &harden_st,
        _Out_ bool &transient_error)
{
        PAGED_CODE();
        harden_st = STATUS_SUCCESS;
        transient_error = false;

        VOLUME_DISK_EXTENTS single;
        IO_STATUS_BLOCK iost;

        auto st = ZwDeviceIoControlFile(vol_handle, nullptr, nullptr, nullptr, &iost,
                        IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, &single, sizeof(single));

        switch (st) {
        case STATUS_SUCCESS:
                static_assert(NT_SUCCESS(STATUS_PENDING)); // why it is not used
                if (iost.Information == sizeof(single) && single.NumberOfDiskExtents == 1) {
                        return check_and_harden_extents(single, iso, user_sid, logon_sid, harden_st, transient_error);
                }
                return volume_match::none;
        case STATUS_BUFFER_OVERFLOW:
                static_assert(!offsetof(VOLUME_DISK_EXTENTS, NumberOfDiskExtents));
                if (iost.Information >= sizeof(single.NumberOfDiskExtents) && // only first member NumberOfDiskExtents is filled
                    single.NumberOfDiskExtents > 1 && single.NumberOfDiskExtents <= 64) { // upper limit is arbitrary
                        return verify_multi_extent_volume(vol_handle, single.NumberOfDiskExtents,
                                                          iso, user_sid, logon_sid, harden_st, transient_error);
                }
                Trace(TRACE_LEVEL_WARNING,
                      "IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS overflow: info %Iu, extents %lu",
                      iost.Information, single.NumberOfDiskExtents);
                transient_error = true;
                return volume_match::none;
        case STATUS_DEVICE_NOT_READY:
        case STATUS_NO_MEDIA_IN_DEVICE:
        case STATUS_INVALID_DEVICE_STATE: {
                STORAGE_DEVICE_NUMBER sdn;
                st = ZwDeviceIoControlFile(vol_handle, nullptr, nullptr, nullptr, &iost,
                                IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &sdn, sizeof(sdn));
                if (st == STATUS_SUCCESS && iost.Information >= sizeof(sdn)) {
                        VOLUME_DISK_EXTENTS synth{};
                        synth.NumberOfDiskExtents = 1;
                        synth.Extents[0].DiskNumber = sdn.DeviceNumber;
                        return check_and_harden_extents(synth, iso, user_sid, logon_sid, harden_st, transient_error);
                }
                if (!(is_missing_device_status(st) ||
                      st == STATUS_INVALID_DEVICE_REQUEST ||
                      st == STATUS_NOT_SUPPORTED ||
                      st == STATUS_NO_MEDIA_IN_DEVICE)) {
                        transient_error = true;
                }
                break;
        }
        default:
                if (!(is_missing_device_status(st) ||
                      st == STATUS_INVALID_DEVICE_REQUEST ||
                      st == STATUS_NOT_SUPPORTED ||
                      st == STATUS_NOT_IMPLEMENTED)) {
                        Trace(TRACE_LEVEL_WARNING, "IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS %!STATUS!", st);
                        transient_error = true;
                }
                break;
        }

        return volume_match::none;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED wdf::ObjectRef find_volume_device(
        _In_ WDFDEVICE vhci_dev, _Inout_ vhci_ctx &vhci, _In_ HANDLE vol_handle,
        _Out_ volume_match &match_kind, _Out_ NTSTATUS &harden_st, _Out_ bool &transient_error)
{
        PAGED_CODE();
        match_kind = volume_match::none;
        harden_st = STATUS_SUCCESS;
        transient_error = false;

        for (int port = 1; port <= vhci.ports.total; ++port) {

                if (get_flag(vhci.removing)) {
                        break;
                }

                auto device = vhci::get_device(vhci_dev, port);
                if (!device) {
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                if (!dev.iso) {
                        continue;
                }

                auto &caller = dev.attributes().caller;
                if (!libdrv::is_valid(caller.user_sid)) {
                        continue;
                }

                bool port_transient = false;
                auto res = verify_volume_on_device(vol_handle, *dev.iso, caller.user_sid, caller.logon_sid,
                                                   harden_st, port_transient);
                transient_error |= port_transient;

                if (res != volume_match::none) {
                        add_storage_flags(dev,
                                          vhci::imported_device_hardware::flag_maybe_storage);
                        match_kind = res;
                        return device;
                }
        }

        return {};
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void free_letter_sweeps(_Inout_ LIST_ENTRY &head)
{
        PAGED_CODE();

        while (!IsListEmpty(&head)) {
                auto entry = RemoveHeadList(&head);
                auto item = CONTAINING_RECORD(entry, pending_letter_sweep, entry);
                WdfObjectDereference(item->device);
                unique_ptr{item};
        }
}

class event_lock
{
public:
        _IRQL_requires_same_
        _IRQL_requires_(PASSIVE_LEVEL)
        [[nodiscard]] explicit event_lock(_Inout_ KEVENT &event) : m_event(event)
        {
                auto st = KeWaitForSingleObject(&m_event, Executive, KernelMode, false, nullptr);
                NT_VERIFY(st == STATUS_SUCCESS);
        }

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        ~event_lock()
        {
                KeSetEvent(&m_event, IO_NO_INCREMENT, false);
        }

        event_lock(_In_ const event_lock&) = delete;
        event_lock& operator =(_In_ const event_lock&) = delete;

private:
        KEVENT &m_event;
};

_Function_class_(EVT_WDF_OBJECT_CONTEXT_CLEANUP)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void cleanup_letter_sweep_timer(_In_ WDFOBJECT timer)
{
        if (auto tc = get_sweep_timer_ctx(timer); tc && tc->vol) {
                InterlockedCompareExchangePointer(
                        reinterpret_cast<void* volatile*>(&tc->vol->sweep.timer), nullptr, timer);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void drain_letter_sweeps(_Inout_ vhci_volume_ctx &vol)
{
        PAGED_CODE();

        LIST_ENTRY doomed;
        {
                event_lock lck(vol.sweep.lock);
                splice_list(vol.sweep.list, doomed);
        }

        free_letter_sweeps(doomed);
}

_Function_class_(EVT_WDF_TIMER)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void NTAPI on_letter_sweep_timer(_In_ WDFTIMER timer)
{
        PAGED_CODE();

        auto vhci_dev = static_cast<WDFDEVICE>(WdfTimerGetParentObject(timer));
        auto &vhci = *get_vhci_ctx(vhci_dev);
        auto &vol = *get_vhci_volume_ctx(vhci_dev);

        rundown_guard guard(vol.rundown);
        if (!guard || get_flag(vhci.removing) || KeReadStateEvent(&vol.stop_event)) {
                drain_letter_sweeps(vol);
                return;
        }

        LIST_ENTRY doomed;
        InitializeListHead(&doomed);

        auto now = KeQueryUnbiasedInterruptTime();
        ULONG next_delay_ms = 250;
        bool has_remaining{};

        {
                event_lock lck(vol.sweep.lock);

                for (auto e = vol.sweep.list.Flink; e != &vol.sweep.list; ) {
                        auto next = e->Flink;
                        auto item = CONTAINING_RECORD(e, pending_letter_sweep, entry);
                        auto &dev = *get_device_ctx(item->device);

                        bool done{};

                        if (get_flag(dev.unplugged) || !dev.iso ||
                            (item->vol_id && lookup_volume_letter(*dev.iso, item->vol_id))) {
                                done = true;
                        } else {
                                UNICODE_STRING nt_device;
                                auto st = RtlUnicodeStringInit(&nt_device, item->nt_buf);
                                if (!(NT_SUCCESS(st) && has_text(nt_device))) {
                                        done = true;
                                } else {
                                        wchar_t letter;
                                        st = libdrv::remove_global_drive_letter(nt_device, letter);
                                        if (NT_SUCCESS(st)) {
                                                if (item->vol_id) {
                                                        save_volume_letter(*dev.iso, item->vol_id, letter);
                                                }
                                                Trace(TRACE_LEVEL_INFORMATION,
                                                      "PnP removed global drive '%wc:' for port %d ('%!USTR!')",
                                                      letter, dev.port, &nt_device);
                                                done = true;
                                        } else if (now >= item->deadline) {
                                                done = true;
                                        } else {
                                                ++item->attempts;
                                                auto delay = item->attempts < 20 ? 50UL : 250UL;
                                                next_delay_ms = min(next_delay_ms, delay);
                                                has_remaining = true;
                                        }
                                }
                        }

                        if (done) {
                                RemoveEntryList(&item->entry);
                                InsertTailList(&doomed, &item->entry);
                        }

                        e = next;
                }

                auto sweep_timer = static_cast<WDFTIMER>(InterlockedCompareExchangePointer(
                        reinterpret_cast<void* volatile*>(&vol.sweep.timer), nullptr, nullptr));

                if (has_remaining && sweep_timer && !get_flag(vhci.removing) && !KeReadStateEvent(&vol.stop_event)) {
                        WdfTimerStart(sweep_timer, WDF_REL_TIMEOUT_IN_MS(next_delay_ms));
                } else if (!IsListEmpty(&vol.sweep.list)) {
                        LIST_ENTRY rest;
                        splice_list(vol.sweep.list, rest);
                        while (!IsListEmpty(&rest)) {
                                InsertTailList(&doomed, RemoveHeadList(&rest));
                        }
                }
        }

        free_letter_sweeps(doomed);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void remove_nt_device_global_drive_letter(
        _Inout_ vhci_ctx &vhci, _Inout_ vhci_volume_ctx &vol, _Inout_ device_ctx &dev,
        _In_ const UNICODE_STRING &nt_device, _In_ LONG vol_id)
{
        PAGED_CODE();
        NT_ASSERT(dev.iso);
        auto &iso = *dev.iso;

        if (get_flag(vhci.removing) || get_flag(dev.unplugged) || KeReadStateEvent(&vol.stop_event)) {
                return;
        }

        if (vol_id && lookup_volume_letter(iso, vol_id)) {
                return;
        }

        wchar_t letter;
        auto st = libdrv::remove_global_drive_letter(nt_device, letter);
        if (NT_SUCCESS(st)) {
                if (vol_id) {
                        save_volume_letter(iso, vol_id, letter);
                }
                Trace(TRACE_LEVEL_INFORMATION, "PnP removed global drive '%wc:' for port %d ('%!USTR!')",
                                                letter, dev.port, &nt_device);
                return;
        }

        auto hdev = get_handle(&dev);
        auto deadline = KeQueryUnbiasedInterruptTime() + 10ULL * wdm::second;

        unique_ptr mem(NonPagedPoolNx, sizeof(pending_letter_sweep));
        if (!mem) {
                Trace(TRACE_LEVEL_WARNING, "Cannot allocate pending_letter_sweep for port %d", dev.port);
                return;
        }

        auto candidate = mem.get<pending_letter_sweep>();
        *candidate = {};
        candidate->deadline = deadline;
        candidate->vol_id = vol_id;

        st = RtlStringCbCopyNW(candidate->nt_buf, sizeof(candidate->nt_buf),
                               nt_device.Buffer, nt_device.Length);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_WARNING, "RtlStringCbCopyNW('%!USTR!') %!STATUS!", &nt_device, st);
                return;
        }

        event_lock lck(vol.sweep.lock);

        auto sweep_timer = static_cast<WDFTIMER>(InterlockedCompareExchangePointer(
                reinterpret_cast<void* volatile*>(&vol.sweep.timer), nullptr, nullptr));

        if (!sweep_timer || get_flag(vhci.removing) || get_flag(dev.unplugged) || KeReadStateEvent(&vol.stop_event)) {
                return;
        }

        bool found{};
        for (auto e = vol.sweep.list.Flink; e != &vol.sweep.list; e = e->Flink) {
                auto item = CONTAINING_RECORD(e, pending_letter_sweep, entry);
                UNICODE_STRING existing;
                if (item->device == hdev &&
                    NT_SUCCESS(RtlUnicodeStringInit(&existing, item->nt_buf)) &&
                    RtlEqualUnicodeString(&existing, &nt_device, true)) {
                        item->deadline = deadline;
                        item->attempts = 0;
                        item->vol_id = vol_id;
                        found = true;
                        break;
                }
        }

        if (!found) {
                auto item = mem.release<pending_letter_sweep>();
                WdfObjectReference(hdev);
                item->device = hdev;
                InsertTailList(&vol.sweep.list, &item->entry);
        }

        WdfTimerStart(sweep_timer, WDF_REL_TIMEOUT_IN_MS(50));
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void remove_volume_global_drive_letter(
        _Inout_ vhci_ctx &vhci, _Inout_ vhci_volume_ctx &vol, _Inout_ device_ctx &dev,
        _In_ HANDLE vol_handle, _In_ const UNICODE_STRING &vol_link)
{
        PAGED_CODE();

        wchar_t nt_buf[MAX_PATH];
        UNICODE_STRING nt_device {
                .MaximumLength = sizeof(nt_buf),
                .Buffer = nt_buf
        };

        auto st = query_symbolic_link_target(vol_link, nt_device);
        if (!(NT_SUCCESS(st) && has_text(nt_device))) {
                nt_device.Length = 0;
                st = query_device_object_name(vol_handle, nt_device);
                if (!(NT_SUCCESS(st) && has_text(nt_device))) {
                        Trace(TRACE_LEVEL_WARNING, "Unable to resolve NT device name for volume '%!USTR!' (%!STATUS!)",
                                                   &vol_link, st);
                        return;
                }
        }

        LONG vol_id{};
        bool is_cdrom{};
        if (!parse_volume_or_cdrom_id(nt_device, vol_id, is_cdrom)) {
                vol_id = 0;
        }

        remove_nt_device_global_drive_letter(vhci, vol, dev, nt_device, vol_id);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void handle_volume_arrival(
        _In_ WDFDEVICE vhci_dev, _Inout_ vhci_ctx &vhci, _Inout_ vhci_volume_ctx &vol,
        _In_ const UNICODE_STRING &vol_link)
{
        PAGED_CODE();

        enum { MAX_ATTEMPTS = 20, RETRY_DELAY_MS = 150 };

        for (int attempt = 0; attempt < MAX_ATTEMPTS; ++attempt) {

                if (get_flag(vhci.removing) || !vhci::has_isolated_storage_device(vhci_dev)) {
                        return;
                }

                zw_handle h;
                auto st = open_for_query(h, vol_link);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_VERBOSE, "ZwOpenFile('%!USTR!') %!STATUS!", &vol_link, st);
                        if (is_missing_device_status(st)) {
                                return;
                        }
                        if (attempt == MAX_ATTEMPTS - 1) {
                                if (!get_flag(vhci.removing) && vhci::has_isolated_storage_device(vhci_dev)) {
                                        Trace(TRACE_LEVEL_ERROR,
                                              "Fail-closed: unable to open arriving volume '%!USTR!' (%!STATUS!); detaching isolated storage devices",
                                              &vol_link, st);
                                        vhci::detach_isolated_storage_devices(vhci_dev);
                                }
                                return;
                        }
                        if (wait_stop_or_timeout(vol, RETRY_DELAY_MS)) {
                                return;
                        }
                        continue;
                }

                volume_match match_kind{};
                NTSTATUS harden_st{};
                bool transient{};
                auto device = find_volume_device(vhci_dev, vhci, h.get(), match_kind, harden_st, transient);

                if (!device) {
                        if (!transient) {
                                return;
                        }
                        if (attempt == MAX_ATTEMPTS - 1) {
                                if (!get_flag(vhci.removing) && vhci::has_isolated_storage_device(vhci_dev)) {
                                        Trace(TRACE_LEVEL_ERROR,
                                              "Fail-closed: transient volume verification timeout for '%!USTR!'; detaching isolated storage devices",
                                              &vol_link);
                                        vhci::detach_isolated_storage_devices(vhci_dev);
                                }
                                return;
                        }
                        if (wait_stop_or_timeout(vol, RETRY_DELAY_MS)) {
                                return;
                        }
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                auto &caller = dev.attributes().caller;

                if (match_kind != volume_match::all || !NT_SUCCESS(harden_st)) {
                        Trace(TRACE_LEVEL_ERROR,
                              "Fail-closed: volume '%!USTR!' match=%d disk_harden=%!STATUS!, detaching port %d",
                              &vol_link, static_cast<int>(match_kind), harden_st, dev.port);
                        usbip::device::async_detach_and_delete(device.get<UDECXUSBDEVICE>(), false);
                        return;
                }

                st = harden_handle_device_dacl(h.get(), caller.user_sid, caller.logon_sid);
                if (!NT_SUCCESS(st)) {
                        if (is_missing_device_status(st)) {
                                return;
                        }
                        Trace(TRACE_LEVEL_ERROR,
                              "Fail-closed: set_volume_dacl port %d ('%!USTR!') %!STATUS!, detaching",
                              dev.port, &vol_link, st);
                        usbip::device::async_detach_and_delete(device.get<UDECXUSBDEVICE>(), false);
                        return;
                }

                Trace(TRACE_LEVEL_INFORMATION, "PnP volume DACL hardening port %d ('%!USTR!') %!STATUS!",
                                                dev.port, &vol_link, st);

                remove_volume_global_drive_letter(vhci, vol, dev, h.get(), vol_link);
                return;
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS find_device_by_pdo_link(
        _In_ WDFDEVICE vhci_dev, _Inout_ vhci_ctx &vhci,
        _In_ const UNICODE_STRING &link, _Out_ wdf::ObjectRef &matched_dev,
        _Out_opt_ ULONG *storage_dev_num = nullptr)
{
        PAGED_CODE();
        matched_dev.reset();
        if (storage_dev_num) {
                *storage_dev_num = MAXULONG;
        }

        wdm::object_reference file_ref;
        wdm::object_reference child_pdo;
        wdm::object_reference top_dev;

        auto st = open_storage_stack(link, file_ref, child_pdo, storage_dev_num ? &top_dev : nullptr);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        if (storage_dev_num) {
                ULONG num{};
                if (NT_SUCCESS(get_storage_device_number(top_dev.get<DEVICE_OBJECT>(), num))) {
                        *storage_dev_num = num;
                }
        }

        for (int port = 1; port <= vhci.ports.total; ++port) {

                if (get_flag(vhci.removing)) {
                        break;
                }

                auto device = vhci::get_device(vhci_dev, port);
                if (!device) {
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                if (!dev.iso) {
                        continue;
                }

                auto &caller = dev.attributes().caller;
                if (!libdrv::is_valid(caller.user_sid)) {
                        continue;
                }

                pdo_props_snapshot snap;
                copy_pdo_props(*dev.iso, snap);

                if (is_disk_pdo_on_device(child_pdo.get<DEVICE_OBJECT>(), snap)) {
                        add_storage_flags(dev,
                                          vhci::imported_device_hardware::flag_maybe_storage);
                        matched_dev = static_cast<wdf::ObjectRef&&>(device);
                        return STATUS_SUCCESS;
                }
        }

        return STATUS_NOT_FOUND;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void handle_disk_or_cdrom_arrival(
        _In_ WDFDEVICE vhci_dev, _Inout_ vhci_ctx &vhci, _Inout_ vhci_volume_ctx &vol,
        _In_ const UNICODE_STRING &link, _In_ bool is_cdrom)
{
        PAGED_CODE();

        enum { MAX_ATTEMPTS = 20, RETRY_DELAY_MS = 150 };

        for (int attempt = 0; attempt < MAX_ATTEMPTS; ++attempt) {

                if (get_flag(vhci.removing) || !vhci::has_isolated_storage_device(vhci_dev)) {
                        return;
                }

                wdf::ObjectRef device;
                ULONG dev_num = MAXULONG;
                auto st = find_device_by_pdo_link(vhci_dev, vhci, link, device, is_cdrom ? &dev_num : nullptr);
                if (st == STATUS_NOT_FOUND || is_missing_device_status(st)) {
                        return;
                }

                if (!NT_SUCCESS(st)) {
                        if (attempt == MAX_ATTEMPTS - 1) {
                                if (!get_flag(vhci.removing) && vhci::has_isolated_storage_device(vhci_dev)) {
                                        Trace(TRACE_LEVEL_ERROR,
                                              "Fail-closed: unable to verify %s '%!USTR!' (%!STATUS!); detaching isolated storage devices",
                                              is_cdrom ? "cdrom" : "disk", &link, st);
                                        vhci::detach_isolated_storage_devices(vhci_dev);
                                }
                                return;
                        }
                        if (wait_stop_or_timeout(vol, RETRY_DELAY_MS)) {
                                return;
                        }
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                auto &caller = dev.attributes().caller;

                st = harden_disk_dacl(link, caller.user_sid, caller.logon_sid);
                if (!NT_SUCCESS(st)) {
                        if (is_missing_device_status(st)) {
                                return;
                        }
                        if (attempt < MAX_ATTEMPTS - 1 && !wait_stop_or_timeout(vol, RETRY_DELAY_MS)) {
                                continue;
                        }
                        Trace(TRACE_LEVEL_ERROR,
                              "Fail-closed: %s DACL hardening port %d ('%!USTR!') %!STATUS!, detaching",
                              is_cdrom ? "cdrom" : "disk", dev.port, &link, st);
                        usbip::device::async_detach_and_delete(device.get<UDECXUSBDEVICE>(), false);
                        return;
                }

                Trace(TRACE_LEVEL_INFORMATION, "PnP %s DACL hardening port %d ('%!USTR!') %!STATUS!",
                                                is_cdrom ? "cdrom" : "disk", dev.port, &link, st);

                if (is_cdrom) {
                        wchar_t nt_buf[MAX_PATH];
                        UNICODE_STRING nt_device {
                                .MaximumLength = sizeof(nt_buf),
                                .Buffer = nt_buf
                        };
                        LONG vol_id{};
                        bool ok = false;

                        if (dev_num != MAXULONG &&
                            NT_SUCCESS(RtlUnicodeStringPrintf(&nt_device, L"\\Device\\CdRom%lu", dev_num))) {
                                vol_id = dev_num < MAXLONG ? -static_cast<LONG>(dev_num + 1) : 0;
                                ok = true;
                        } else {
                                ok = query_cdrom_nt_device(link, nt_device, vol_id);
                        }

                        if (!ok) {
                                if (attempt < MAX_ATTEMPTS - 1 && !wait_stop_or_timeout(vol, RETRY_DELAY_MS)) {
                                        continue;
                                }
                                Trace(TRACE_LEVEL_ERROR,
                                      "Fail-closed: unable to resolve cdrom NT device for port %d ('%!USTR!'), detaching",
                                      dev.port, &link);
                                usbip::device::async_detach_and_delete(device.get<UDECXUSBDEVICE>(), false);
                                return;
                        }

                        auto cd_st = harden_disk_dacl(nt_device, caller.user_sid, caller.logon_sid);
                        if (!NT_SUCCESS(cd_st)) {
                                if (is_missing_device_status(cd_st)) {
                                        return;
                                }
                                Trace(TRACE_LEVEL_ERROR,
                                      "Fail-closed: cdrom FDO DACL hardening port %d ('%!USTR!') %!STATUS!, detaching",
                                      dev.port, &nt_device, cd_st);
                                usbip::device::async_detach_and_delete(device.get<UDECXUSBDEVICE>(), false);
                                return;
                        }
                        remove_nt_device_global_drive_letter(vhci, vol, dev, nt_device, vol_id);
                }
                return;
        }
}

/**
 * @see interface_arrival_cb
 */
_Function_class_(EVT_WDF_WORKITEM)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void NTAPI on_interface_arrival(_In_ WDFWORKITEM wi)
{
        PAGED_CODE();
        auto &ctx = *get_volume_workitem_ctx(wi);

        auto vhci_dev = static_cast<WDFDEVICE>(WdfWorkItemGetParentObject(wi));
        auto &vhci = *get_vhci_ctx(vhci_dev);
        auto &vol = *get_vhci_volume_ctx(vhci_dev);

        rundown_guard guard(vol.rundown, adopt_rundown); // release after deleting wi
        wdf::object_delete del(wi);

        if (get_flag(vhci.removing)) {
                return;
        }

        UNICODE_STRING link;
        auto st = RtlUnicodeStringInit(&link, ctx.link_buf);
        if (!(NT_SUCCESS(st) && has_text(link))) {
                return;
        }

        switch (ctx.kind) {
        case notif_kind::volume:
                handle_volume_arrival(vhci_dev, vhci, vol, link);
                break;
        case notif_kind::disk:
                handle_disk_or_cdrom_arrival(vhci_dev, vhci, vol, link, false);
                break;
        case notif_kind::cdrom:
                handle_disk_or_cdrom_arrival(vhci_dev, vhci, vol, link, true);
                break;
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED wdf::object_delete create_workitem(_In_ WDFOBJECT parent)
{
        PAGED_CODE();

        WDF_WORKITEM_CONFIG cfg;
        WDF_WORKITEM_CONFIG_INIT(&cfg, on_interface_arrival);
        cfg.AutomaticSerialization = false;

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, volume_workitem_ctx);
        attr.ParentObject = parent;

        WDFWORKITEM wi;
        auto st = WdfWorkItemCreate(&cfg, &attr, &wi);
        if (!NT_SUCCESS(st)) {
                return {};
        }
        return wdf::object_delete(wi);
}

/**
 * Device-interface change notifications are informational broadcasts (no veto).
 * Offload open/I/O/PnP queries to a work item instead of running them inline:
 * the callback runs on a PnP thread holding PnP locks, where synchronous I/O
 * or device queries can deadlock or stall PnP dispatch.
 * Fails closed by detaching isolated devices if work item queueing fails.
 *
 * @see on_interface_arrival
 */
_Function_class_(DRIVER_NOTIFICATION_CALLBACK_ROUTINE)
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS NTAPI interface_arrival_cb(_In_ void *notif_struct, _Inout_opt_ void *context)
{
        PAGED_CODE();
        auto note = static_cast<const DEVICE_INTERFACE_CHANGE_NOTIFICATION*>(notif_struct);

        auto vhci_dev = static_cast<WDFDEVICE>(context);
        NT_ASSERT(vhci_dev);

        if (!(note->Event == GUID_DEVICE_INTERFACE_ARRIVAL &&
              note->SymbolicLinkName && has_text(*note->SymbolicLinkName))) {
                return STATUS_SUCCESS;
        }

        auto &vhci = *get_vhci_ctx(vhci_dev);
        auto vol = get_vhci_volume_ctx(vhci_dev);
        if (!vol || get_flag(vhci.removing)) {
                return STATUS_SUCCESS;
        }

        rundown_guard guard(vol->rundown);
        if (!guard) {
                return STATUS_SUCCESS;
        }

        notif_kind kind;
        if (note->InterfaceClassGuid == GUID_DEVINTERFACE_VOLUME) {
                kind = notif_kind::volume;
        } else if (note->InterfaceClassGuid == GUID_DEVINTERFACE_DISK) {
                kind = notif_kind::disk;
        } else if (note->InterfaceClassGuid == GUID_DEVINTERFACE_CDROM) {
                kind = notif_kind::cdrom;
        } else {
                return STATUS_SUCCESS;
        }

        if (!vhci::has_isolated_storage_device(vhci_dev)) {
                return STATUS_SUCCESS;
        }

        auto wi = create_workitem(vhci_dev);
        if (wi) {
                auto &ctx = *get_volume_workitem_ctx(wi.get());
                ctx.kind = kind;

                auto st = RtlStringCbCopyNW(ctx.link_buf, sizeof(ctx.link_buf),
                                note->SymbolicLinkName->Buffer, note->SymbolicLinkName->Length);

                if (NT_SUCCESS(st)) { // ownership transferred to on_interface_arrival
                        WdfWorkItemEnqueue(wi.release<WDFWORKITEM>());
                        guard.release();
                        return STATUS_SUCCESS;
                }
        }

        if (vhci::has_isolated_storage_device(vhci_dev)) {
                Trace(TRACE_LEVEL_CRITICAL, "Fail-closed: unable to enqueue interface arrival work item; detaching isolated storage devices");
                vhci::detach_isolated_storage_devices(vhci_dev);
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto resolve_volume_sids(
        _In_ WDFREQUEST request, _In_ const device_ctx &dev,
        _Out_ sid_blob &user_sid, _Out_ sid_blob &logon_sid)
{
        PAGED_CODE();

        auto irp = WdfRequestWdmGetIrp(request);
        const auto &caller = dev.attributes().caller;

        user_sid = caller.user_sid;
        logon_sid = caller.logon_sid; // optional

        if (!libdrv::is_valid(user_sid)) {
                if (dev.is_user_isolated()) {
                        user_sid = dev.owner().sid;
                        NT_ASSERT(libdrv::is_valid(user_sid));
                } else {
                        Trace(TRACE_LEVEL_ERROR, "port %d session-isolated device missing caller_user_sid", dev.port);
                        return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
        }

        if (!libdrv::is_valid(logon_sid) &&
            WdfRequestGetRequestorMode(request) != KernelMode &&
            libdrv::is_caller_sid(irp, user_sid)) {
                libdrv::get_requestor_logon_sid(irp, logon_sid); // on error it stays empty and set_volume_dacl skips it
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void remove_or_lookup_drive_letter(
        _Inout_ device_isolation_ctx &iso,
        _In_ LONG vol_num,
        _In_ const UNICODE_STRING &nt_device,
        _Inout_ wchar_t &drive_letter)
{
        PAGED_CODE();

        if (is_drive_letter(drive_letter)) {
                auto st = libdrv::remove_global_drive_letter(drive_letter, nt_device);
                if (NT_SUCCESS(st)) {
                        save_volume_letter(iso, vol_num, drive_letter);
                } else if (st != STATUS_OBJECT_NAME_NOT_FOUND) {
                        Trace(TRACE_LEVEL_WARNING, "remove_global_drive_letter('%wc:', '%!USTR!') %!STATUS!",
                                                    drive_letter, &nt_device, st);
                }
                return;
        }

        drive_letter = lookup_volume_letter(iso, vol_num);
        if (drive_letter) {
                return;
        }

        wchar_t removed;
        auto st = libdrv::remove_global_drive_letter(nt_device, removed);
        if (NT_SUCCESS(st)) {
                drive_letter = removed;
                save_volume_letter(iso, vol_num, removed);
        }
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::session::init_device_isolation(_In_ UDECXUSBDEVICE device)
{
        PAGED_CODE();

        auto &dev = *get_device_ctx(device);
        NT_ASSERT(!dev.iso);

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, device_isolation_ctx);
        attr.EvtDestroyCallback = destroy_device_isolation;

        device_isolation_ctx *iso{};
        auto st = WdfObjectAllocateContext(device, &attr, reinterpret_cast<PVOID*>(&iso));
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfObjectAllocateContext %!STATUS!", st);
                return st;
        }

        ExInitializeFastMutex(&iso->pdo.lock);
        InitializeListHead(&iso->pdo.child_pdos);
        dev.iso = iso;
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool usbip::session::save_pdo_properties(
        _Inout_ device_ctx &dev, _In_opt_ DEVICE_OBJECT *pdo)
{
        PAGED_CODE();

        auto iso = dev.iso;
        if (!iso) {
                return false;
        }

        if (pdo && is_usbccgp_pdo(pdo)) {
                unique_ptr mem(NonPagedPoolNx, sizeof(child_pdo_entry));
                if (!mem) {
                        Trace(TRACE_LEVEL_WARNING, "Cannot allocate child_pdo_entry for port %d", dev.port);
                        return false;
                }

                bool added{};
                {
                        wdm::fast_mutex lck(iso->pdo.lock);
                        bool exists{};
                        for (auto e = iso->pdo.child_pdos.Flink; e != &iso->pdo.child_pdos; e = e->Flink) {
                                if (CONTAINING_RECORD(e, child_pdo_entry, entry)->pdo == pdo) {
                                        exists = true;
                                        break;
                                }
                        }

                        if (!exists) {
                                auto item = mem.release<child_pdo_entry>();
                                ObReferenceObject(pdo);
                                item->pdo = pdo;
                                InsertTailList(&iso->pdo.child_pdos, &item->entry);
                                added = true;
                        }
                }

                TraceDbg("port %d %s usbccgp child PDO %04x",
                         dev.port, added ? "recorded" : "already tracked", ptr04x(pdo));
                return false;
        }

        wchar_t inst_buf[max_device_id_len]{};

        if (pdo) {
                ULONG req_sz;
                DEVPROPTYPE type;
                auto st = IoGetDevicePropertyData(pdo, &DEVPKEY_Device_InstanceId, LOCALE_NEUTRAL, 0,
                                        sizeof(inst_buf) - sizeof(*inst_buf),
                                        inst_buf, &req_sz, &type);

                if (!(NT_SUCCESS(st) && type == DEVPROP_TYPE_STRING)) {
                        Trace(TRACE_LEVEL_WARNING, "IoGetDevicePropertyData(InstanceId) %!STATUS!, type %lu", st, type);
                        *inst_buf = L'\0';
                }

                ObReferenceObject(pdo);
        }

        DEVICE_OBJECT *old_pdo;
        LIST_ENTRY old_children;
        {
                wdm::fast_mutex lck(iso->pdo.lock);
                RtlCopyMemory(iso->pdo.instance_id, inst_buf, sizeof(iso->pdo.instance_id));
                old_pdo = iso->pdo.usb_pdo;
                iso->pdo.usb_pdo = pdo;
                splice_list(iso->pdo.child_pdos, old_children);
        }

        if (old_pdo) {
                ObDereferenceObjectDeferDelete(old_pdo);
        }
        free_child_pdos(old_children);

        return pdo != nullptr;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::session::clear_pdo_properties(_Inout_ device_ctx &dev)
{
        PAGED_CODE();

        auto iso = dev.iso;
        if (!iso) {
                return;
        }

        DEVICE_OBJECT *old_pdo;
        LIST_ENTRY old_children;
        {
                wdm::fast_mutex lck(iso->pdo.lock);
                *iso->pdo.instance_id = L'\0';
                old_pdo = iso->pdo.usb_pdo;
                iso->pdo.usb_pdo = nullptr;
                splice_list(iso->pdo.child_pdos, old_children);
        }

        if (old_pdo) {
                ObDereferenceObjectDeferDelete(old_pdo);
        }
        free_child_pdos(old_children);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::session::set_filter_verified(_Inout_ device_ctx &dev)
{
        if (dev.iso) {
                set_flag(dev.iso->filter_verified);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::session::is_filter_unverified(_In_ const device_ctx &dev)
{
        return dev.is_isolated() && !(dev.iso && get_flag(dev.iso->filter_verified));
}

/*
 * Complements PnP volume arrival hardening (on_volume_arrival):
 * 1. Deletes \GLOBAL??\<drive_letter>: in kernel mode after MountMgr assigns it
 *    (standard users get ERROR_ACCESS_DENIED in userspace) so libusbip can
 *    re-create the drive letter in the caller's session DosDevices, or returns
 *    the drive letter already removed by on_volume_arrival.
 * 2. Hardens the raw volume (\Device\HarddiskVolumeN) and its underlying disk
 *    device stack (GUID_DEVINTERFACE_DISK / \Device\HarddiskN\DR0) DACLs without
 *    modifying persistent on-disk filesystem ACLs.
 * 3. Falls back to the IOCTL caller's token when caller.user_sid/caller.logon_sid
 *    were not captured at attach time (e.g. persistent devices).
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::session::isolate_device_volume(
        _In_ WDFREQUEST request,
        _Inout_ device_ctx &dev,
        _In_ const UNICODE_STRING &nt_device,
        _Inout_ wchar_t &drive_letter)
{
        PAGED_CODE();

        auto iso = dev.iso;
        if (!iso) {
                return STATUS_INVALID_DEVICE_REQUEST;
        }

        LONG vol_id{};
        bool is_cdrom{};
        if (!parse_volume_or_cdrom_id(nt_device, vol_id, is_cdrom)) {
                return STATUS_INVALID_PARAMETER;
        }

        sid_blob user_sid;
        sid_blob logon_sid;

        auto st = resolve_volume_sids(request, dev, user_sid, logon_sid);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        if (is_cdrom) {
                wdm::object_reference file_ref;
                wdm::object_reference base_pdo;
                st = open_storage_stack(nt_device, file_ref, base_pdo);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "open_storage_stack('%!USTR!') %!STATUS!", &nt_device, st);
                        return st;
                }

                pdo_props_snapshot snap;
                copy_pdo_props(*iso, snap);

                if (!is_disk_pdo_on_device(base_pdo.get<DEVICE_OBJECT>(), snap)) {
                        Trace(TRACE_LEVEL_ERROR, "CD-ROM '%!USTR!' does not belong to port %d", &nt_device, dev.port);
                        return STATUS_ACCESS_DENIED;
                }

                add_storage_flags(dev,
                                  vhci::imported_device_hardware::flag_maybe_storage);

                remove_or_lookup_drive_letter(*iso, vol_id, nt_device, drive_letter);

                st = libdrv::set_volume_dacl(base_pdo.get<DEVICE_OBJECT>(), user_sid, logon_sid);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "set_volume_dacl('%!USTR!') %!STATUS!", &nt_device, st);
                }
                return st;
        }

        zw_handle h;
        st = open_for_query(h, nt_device);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "ZwOpenFile('%!USTR!') %!STATUS!", &nt_device, st);
                return st;
        }

        volume_match match_kind{};
        NTSTATUS harden_st{};
        bool transient{};
        match_kind = verify_volume_on_device(h.get(), *iso, user_sid, logon_sid, harden_st, transient);
        if (match_kind != volume_match::all) {
                if (match_kind == volume_match::none && transient) {
                        Trace(TRACE_LEVEL_WARNING, "Volume '%!USTR!' verification transient error for port %d",
                                                   &nt_device, dev.port);
                        return STATUS_DEVICE_NOT_READY;
                }
                Trace(TRACE_LEVEL_ERROR, "Volume '%!USTR!' does not belong to port %d (match=%d)",
                                          &nt_device, dev.port, static_cast<int>(match_kind));
                return STATUS_ACCESS_DENIED;
        }

        if (!NT_SUCCESS(harden_st)) {
                Trace(TRACE_LEVEL_ERROR, "harden_disk_dacl('%!USTR!') %!STATUS!", &nt_device, harden_st);
                return harden_st;
        }

        add_storage_flags(dev,
                          vhci::imported_device_hardware::flag_maybe_storage);

        remove_or_lookup_drive_letter(*iso, vol_id, nt_device, drive_letter);

        st = harden_handle_device_dacl(h.get(), user_sid, logon_sid);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "set_volume_dacl('%!USTR!') %!STATUS!", &nt_device, st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::session::register_volume_notification(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, vhci_volume_ctx);

        vhci_volume_ctx *ctx{};
        auto st = WdfObjectAllocateContext(vhci, &attr, reinterpret_cast<PVOID*>(&ctx));
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfObjectAllocateContext %!STATUS!", st);
                return st;
        }

        ExInitializeRundownProtection(&ctx->rundown);
        KeInitializeEvent(&ctx->stop_event, NotificationEvent, false);
        KeInitializeEvent(&ctx->sweep.lock, SynchronizationEvent, true);
        InitializeListHead(&ctx->sweep.list);
        WDF_TIMER_CONFIG tcfg;
        WDF_TIMER_CONFIG_INIT(&tcfg, on_letter_sweep_timer);
        tcfg.TolerableDelay = TolerableDelayUnlimited;
        tcfg.AutomaticSerialization = false;

        WDF_OBJECT_ATTRIBUTES tattr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&tattr, sweep_timer_ctx);
        tattr.ParentObject = vhci;
        tattr.ExecutionLevel = WdfExecutionLevelPassive;
        tattr.EvtCleanupCallback = cleanup_letter_sweep_timer;

        st = WdfTimerCreate(&tcfg, &tattr, &ctx->sweep.timer);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfTimerCreate(sweep.timer) %!STATUS!", st);
                return st;
        }
        get_sweep_timer_ctx(ctx->sweep.timer)->vol = ctx;

        auto drv = WdfDeviceGetDriver(vhci);
        auto drvobj = WdfDriverWdmGetDriverObject(drv);

        const struct {
                const GUID *guid;
                void **slot;
                const char *name;
        } items[] = {
                { &GUID_DEVINTERFACE_VOLUME, &ctx->volume_notification, "VOLUME" },
                { &GUID_DEVINTERFACE_DISK,   &ctx->disk_notification,   "DISK"   },
                { &GUID_DEVINTERFACE_CDROM,  &ctx->cdrom_notification,  "CDROM"  },
        };

        for (auto &[guid, slot, name]: items) {
                st = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, 0,
                                        const_cast<GUID*>(guid), drvobj,
                                        interface_arrival_cb, vhci, slot);

                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "IoRegisterPlugPlayNotification(%s) %!STATUS!", name, st);
                        unregister_volume_notification(vhci);
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::session::stop_volume_notification(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        if (auto ctx = get_vhci_volume_ctx(vhci)) {
                KeSetEvent(&ctx->stop_event, IO_NO_INCREMENT, false);
                if (rundown_guard guard(ctx->rundown); guard) {
                        if (auto timer = static_cast<WDFTIMER>(InterlockedCompareExchangePointer(
                                        reinterpret_cast<void* volatile*>(&ctx->sweep.timer), nullptr, nullptr))) {
                                WdfTimerStop(timer, true);
                        }
                }
                drain_letter_sweeps(*ctx);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::session::resume_volume_notification(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        if (auto ctx = get_vhci_volume_ctx(vhci)) {
                KeClearEvent(&ctx->stop_event);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::session::unregister_volume_notification(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();

        auto ctx = get_vhci_volume_ctx(vhci);
        if (!ctx) {
                return;
        }

        KeSetEvent(&ctx->stop_event, IO_NO_INCREMENT, false);

        void **slots[] {
                &ctx->volume_notification,
                &ctx->disk_notification,
                &ctx->cdrom_notification,
        };

        bool any{};
        for (auto slot: slots) {
                if (auto &s = *slot) {
                        NT_VERIFY(NT_SUCCESS(IoUnregisterPlugPlayNotificationEx(s)));
                        s = nullptr;
                        any = true;
                }
        }

        if (any) {
                ExWaitForRundownProtectionRelease(&ctx->rundown);
        }

        if (auto timer = static_cast<WDFTIMER>(InterlockedExchangePointer(
                        reinterpret_cast<void* volatile*>(&ctx->sweep.timer), nullptr))) {
                WdfTimerStop(timer, true);
                WdfObjectDelete(timer);
        }

        drain_letter_sweeps(*ctx);
}
