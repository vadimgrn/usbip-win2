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

namespace
{

enum class notif_kind { volume, disk, cdrom };
enum class volume_match { none, partial, all };

struct volume_workitem_ctx
{
        notif_kind kind;
        WCHAR link_buf[512];
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(volume_workitem_ctx, get_volume_workitem_ctx)

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
constexpr auto is_valid_volume_number(_In_ LONG64 vol_num)
{
        return vol_num > 0 && vol_num <= MAXLONG;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto parse_harddisk_volume_number(_In_ const UNICODE_STRING &nt_device, _Out_ LONG &vol_num)
{
        PAGED_CODE();
        vol_num = 0;

        DECLARE_CONST_UNICODE_STRING(prefix, L"\\Device\\HarddiskVolume");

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

                if (num = 10*num + (ch - L'0'); !is_valid_volume_number(num)) {
                        return false;
                }
        }

        NT_ASSERT(is_valid_volume_number(num));
        vol_num = static_cast<LONG>(num);

        return true;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void save_volume_letter(_Inout_ device_attributes &attr, _In_ LONG vol_num, _In_ wchar_t letter)
{
        letter = ascii_toupper(letter);

        if (is_drive_letter(letter) && is_valid_volume_number(vol_num)) {
                auto idx = letter - L'A';
                InterlockedExchange(&attr.volume_letters[idx], vol_num);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto lookup_volume_letter(_In_ const device_attributes &attr, _In_ LONG vol_num)
{
        if (!is_valid_volume_number(vol_num)) {
                return L'\0';
        }

        for (int i = 0; i < ARRAYSIZE(attr.volume_letters); ++i) {
                auto cur = InterlockedCompareExchange(const_cast<LONG*>(&attr.volume_letters[i]), 0, 0);
                if (cur == vol_num) {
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
PAGED auto open_for_dacl(_Out_ zw_handle &handle, _In_ const UNICODE_STRING &path)
{
        PAGED_CODE();

        OBJECT_ATTRIBUTES attr;
        InitializeObjectAttributes(&attr, const_cast<UNICODE_STRING*>(&path),
                                   OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);

        HANDLE h{};
        IO_STATUS_BLOCK iost;

        auto st = ZwOpenFile(&h, READ_CONTROL | WRITE_DAC | SYNCHRONIZE, &attr, &iost,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);

        handle.reset(h);
        return st;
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

        if (st != STATUS_BUFFER_TOO_SMALL || req_sz < sizeof(wchar_t) || req_sz > 64*1024) {
                return false;
        }

        unique_ptr buf(PagedPool, req_sz + sizeof(wchar_t)); // extra zeroed wchar guarantees termination
        if (!buf) {
                return false;
        }

        st = IoGetDevicePropertyData(usb_pdo, &DEVPKEY_Device_Children, LOCALE_NEUTRAL, 0,
                                     req_sz, buf.get(), &req_sz, &prop_type);

        if (!(NT_SUCCESS(st) && prop_type == DEVPROP_TYPE_STRING_LIST)) {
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
PAGED bool wait_stop_or_timeout(_Inout_ vhci_ctx &vhci, _In_ LONG msec)
{
        PAGED_CODE();
        auto interval = wdm::make_timeout(msec * wdm::msec, wdm::period::relative);
        return KeWaitForSingleObject(&vhci.volume_stop_event, Executive, KernelMode, false, &interval) == STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void copy_pdo_props(
        _Inout_ device_attributes &attr,
        _Out_writes_(max_device_id_len) wchar_t (&expected_buf)[max_device_id_len],
        _Out_ wdm::object_reference &usb_pdo,
        _Out_ UNICODE_STRING &expected_id)
{
        PAGED_CODE();

        expected_id = {};
        usb_pdo.reset();

        ExAcquireFastMutex(&attr.pdo_props_lock);
        RtlCopyMemory(expected_buf, attr.pdo_instance_id, sizeof(expected_buf));
        if (attr.usb_pdo) {
                usb_pdo.reset(attr.usb_pdo);
        }
        ExReleaseFastMutex(&attr.pdo_props_lock);

        expected_buf[max_device_id_len - 1] = L'\0';
        if (*expected_buf) {
                if (!NT_SUCCESS(RtlUnicodeStringInit(&expected_id, expected_buf))) {
                        expected_id = {};
                }
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto is_disk_pdo_on_device(
        _In_ DEVICE_OBJECT *disk_pdo, _In_ const UNICODE_STRING &expected_id, _In_opt_ DEVICE_OBJECT *usb_pdo)
{
        PAGED_CODE();

        wchar_t parent_buf[max_device_id_len]{}; // must be zeroed
        ULONG req_sz;
        DEVPROPTYPE prop_type;

        auto st = IoGetDevicePropertyData(disk_pdo, &DEVPKEY_Device_Parent, LOCALE_NEUTRAL, 0,
                        sizeof(parent_buf) - sizeof(*parent_buf), parent_buf, &req_sz, &prop_type);

        UNICODE_STRING parent;
        if (!(NT_SUCCESS(st) && NT_SUCCESS(RtlUnicodeStringInit(&parent, parent_buf)))) {
                return false;
        }

        NT_ASSERT(prop_type == DEVPROP_TYPE_STRING);

        if (!empty(expected_id) && RtlEqualUnicodeString(&parent, &expected_id, true)) {
                return true;
        }

        if (!usb_pdo) {
                return false;
        }

        if (empty(expected_id)) {
                wchar_t usb_id_buf[max_device_id_len]{};
                st = IoGetDevicePropertyData(usb_pdo, &DEVPKEY_Device_InstanceId, LOCALE_NEUTRAL, 0,
                                sizeof(usb_id_buf) - sizeof(*usb_id_buf), usb_id_buf, &req_sz, &prop_type);
                UNICODE_STRING usb_id;
                if (NT_SUCCESS(st) && NT_SUCCESS(RtlUnicodeStringInit(&usb_id, usb_id_buf)) &&
                    RtlEqualUnicodeString(&parent, &usb_id, true)) {
                        return true;
                }
        }

        DECLARE_CONST_UNICODE_STRING(usb_prefix, L"USB\\");
        if (!RtlPrefixUnicodeString(&usb_prefix, &parent, true)) {
                return false;
        }

        return is_usb_pdo_child(usb_pdo, parent);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto match_disk_link(
        _In_ const UNICODE_STRING &link,
        _In_ ULONG disk_number,
        _In_ const UNICODE_STRING &expected_id,
        _In_opt_ DEVICE_OBJECT *usb_pdo,
        _Out_ bool &on_device)
{
        PAGED_CODE();
        on_device = false;

        FILE_OBJECT *file_obj;
        DEVICE_OBJECT *dev_obj;

        auto st = IoGetDeviceObjectPointer(const_cast<UNICODE_STRING*>(&link), FILE_ANY_ACCESS, &file_obj, &dev_obj);
        if (!NT_SUCCESS(st)) {
                return false;
        }
        wdm::object_reference del(file_obj, false);

        ULONG num;
        st = get_storage_device_number(dev_obj, num);
        if (!(NT_SUCCESS(st) && num == disk_number)) {
                return false;
        }

        wdm::object_reference disk_pdo(IoGetDeviceAttachmentBaseRef(dev_obj), false);
        on_device = is_disk_pdo_on_device(disk_pdo.get<DEVICE_OBJECT>(), expected_id, usb_pdo);
        return true;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS harden_disk_dacl(
        _In_ const UNICODE_STRING &link, _In_ const sid_blob &user_sid, _In_ const sid_blob &logon_sid)
{
        PAGED_CODE();

        zw_handle h;
        auto st = open_for_dacl(h, link);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_WARNING, "open_for_dacl(disk '%!USTR!') %!STATUS!", &link, st);
                return st;
        }

        st = libdrv::set_volume_dacl(h.get(), user_sid, logon_sid);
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
        _In_ const UNICODE_STRING &expected_id,
        _In_opt_ DEVICE_OBJECT *usb_pdo,
        _Out_ UNICODE_STRING &matched_link)
{
        PAGED_CODE();
        matched_link = {};

        for (auto p = list.get(); *p; ) {

                UNICODE_STRING link;
                auto st = RtlUnicodeStringInit(&link, p);
                if (!NT_SUCCESS(st)) {
                        break;
                }

                p += length_cch(link) + 1;

                if (bool on_device;
                    match_disk_link(link, disk_number, expected_id, usb_pdo, on_device)) {
                        if (on_device) {
                                matched_link = link;
                        }
                        return on_device;
                }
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
        _Inout_ device_attributes &attr,
        _In_ const sid_blob &user_sid,
        _In_ const sid_blob &logon_sid,
        _Out_ NTSTATUS &harden_st)
{
        PAGED_CODE();
        harden_st = STATUS_SUCCESS;

        wchar_t expected_buf[max_device_id_len]{};
        wdm::object_reference usb_pdo;
        UNICODE_STRING expected_id;
        copy_pdo_props(attr, expected_buf, usb_pdo, expected_id);

        if (empty(expected_id) && !usb_pdo) {
                return volume_match::none;
        }

        device_interfaces_ptr list;
        auto st = get_device_interfaces(list, GUID_DEVINTERFACE_DISK);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "IoGetDeviceInterfaces(DISK) %!STATUS!", st);
                return volume_match::none;
        }

        ULONG matched = 0;
        for (ULONG i = 0; i < extents.NumberOfDiskExtents; ++i) {
                UNICODE_STRING dummy;
                if (find_disk_link(list, extents.Extents[i].DiskNumber, expected_id, usb_pdo.get<DEVICE_OBJECT>(), dummy)) {
                        ++matched;
                }
        }

        if (!matched) {
                return volume_match::none;
        }

        for (ULONG i = 0; i < extents.NumberOfDiskExtents; ++i) {
                UNICODE_STRING link;
                if (find_disk_link(list, extents.Extents[i].DiskNumber, expected_id, usb_pdo.get<DEVICE_OBJECT>(), link)) {
                        auto dst_st = harden_disk_dacl(link, user_sid, logon_sid);
                        if (!NT_SUCCESS(dst_st) && NT_SUCCESS(harden_st)) {
                                harden_st = dst_st;
                        }
                }
        }

        return matched == extents.NumberOfDiskExtents ? volume_match::all : volume_match::partial;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED volume_match verify_multi_extent_volume(
        _In_ HANDLE vol_handle,
        _In_ ULONG cnt,
        _Inout_ device_attributes &attr,
        _In_ const sid_blob &user_sid,
        _In_ const sid_blob &logon_sid,
        _Out_ NTSTATUS &harden_st)
{
        PAGED_CODE();
        harden_st = STATUS_SUCCESS;

        const auto sz = sizeof_anysize_struct(VOLUME_DISK_EXTENTS, Extents, cnt);

        unique_ptr buf(PagedPool, sz);
        if (!buf) {
                return volume_match::none;
        }
        auto extents = buf.get<VOLUME_DISK_EXTENTS>();

        IO_STATUS_BLOCK iost;
        auto st = ZwDeviceIoControlFile(vol_handle, nullptr, nullptr, nullptr, &iost,
                        IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, extents, static_cast<ULONG>(sz));

        if (!(st == STATUS_SUCCESS && iost.Information >= sizeof(*extents) &&
              extents->NumberOfDiskExtents && extents->NumberOfDiskExtents <= cnt &&
              iost.Information >= sizeof_anysize_struct(VOLUME_DISK_EXTENTS, Extents, extents->NumberOfDiskExtents))) {
                return volume_match::none;
        }

        return check_and_harden_extents(*extents, attr, user_sid, logon_sid, harden_st);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED volume_match verify_volume_on_device(
        _In_ HANDLE vol_handle,
        _Inout_ device_attributes &attr,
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
                        return check_and_harden_extents(single, attr, user_sid, logon_sid, harden_st);
                }
                return volume_match::none;
        case STATUS_BUFFER_OVERFLOW:
                static_assert(!offsetof(VOLUME_DISK_EXTENTS, NumberOfDiskExtents));
                if (iost.Information >= sizeof(single.NumberOfDiskExtents) && // only first member NumberOfDiskExtents is filled
                    single.NumberOfDiskExtents > 1 && single.NumberOfDiskExtents <= 64) { // upper limit is arbitrary
                        return verify_multi_extent_volume(vol_handle, single.NumberOfDiskExtents,
                                                          attr, user_sid, logon_sid, harden_st);
                }
                return volume_match::none;
        case STATUS_DEVICE_NOT_READY:
        case STATUS_NO_MEDIA_IN_DEVICE:
        case STATUS_INVALID_DEVICE_STATE:
                transient_error = true;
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

        for (int port = 1; port <= vhci.devices_cnt; ++port) {

                if (get_flag(vhci.removing)) {
                        break;
                }

                auto device = vhci::get_device(vhci_dev, port);
                if (!device) {
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                if (!dev.is_isolated()) {
                        continue;
                }

                auto &attr = dev.attributes();
                if (!libdrv::is_valid(attr.caller_user_sid)) {
                        continue;
                }

                bool port_transient = false;
                auto res = verify_volume_on_device(vol_handle, attr, attr.caller_user_sid, attr.caller_logon_sid,
                                                   harden_st, port_transient);
                transient_error |= port_transient;

                if (res != volume_match::none) {
                        match_kind = res;
                        return device;
                }
        }

        return {};
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void remove_nt_device_global_drive_letter(
        _Inout_ vhci_ctx &vhci, _Inout_ device_ctx &dev,
        _In_ const UNICODE_STRING &nt_device, _In_ LONG vol_num)
{
        PAGED_CODE();
        auto &attr = dev.attributes();

        // Poll up to 10s: fast 50ms for first 1s (MountMgr typical), then 250ms for 9s (slow boot/WAN).
        for (int attempt = 0; attempt < 56; ++attempt) {

                if (get_flag(vhci.removing) || get_flag(dev.unplugged)) {
                        break;
                }

                if (vol_num > 0 && lookup_volume_letter(attr, vol_num)) {
                        break;
                }

                wchar_t letter;
                auto st = libdrv::remove_global_drive_letter(nt_device, letter);
                if (NT_SUCCESS(st)) {
                        if (vol_num > 0) {
                                save_volume_letter(attr, vol_num, letter);
                        }
                        Trace(TRACE_LEVEL_INFORMATION, "PnP removed global drive '%wc:' for port %d ('%!USTR!')",
                                                        letter, dev.port, &nt_device);
                        break;
                }

                if (wait_stop_or_timeout(vhci, attempt < 20 ? 50 : 250)) {
                        break;
                }
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void remove_volume_global_drive_letter(
        _Inout_ vhci_ctx &vhci, _Inout_ device_ctx &dev, _In_ const UNICODE_STRING &vol_link)
{
        PAGED_CODE();

        wchar_t nt_buf[MAX_PATH];
        UNICODE_STRING nt_device {
                .MaximumLength = sizeof(nt_buf),
                .Buffer = nt_buf
        };

        auto st = query_symbolic_link_target(vol_link, nt_device);
        if (!NT_SUCCESS(st)) {
                nt_device = vol_link;
        }

        LONG vol_num;
        if (!parse_harddisk_volume_number(nt_device, vol_num)) {
                return;
        }

        remove_nt_device_global_drive_letter(vhci, dev, nt_device, vol_num);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void handle_volume_arrival(_In_ WDFDEVICE vhci_dev, _Inout_ vhci_ctx &vhci, _In_ const UNICODE_STRING &vol_link)
{
        PAGED_CODE();

        for (int attempt = 0; attempt < 5; ++attempt) {

                if (get_flag(vhci.removing)) {
                        return;
                }

                zw_handle h;
                auto st = open_for_dacl(h, vol_link);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_VERBOSE, "ZwOpenFile('%!USTR!') %!STATUS!", &vol_link, st);
                        if (wait_stop_or_timeout(vhci, 100)) {
                                return;
                        }
                        continue;
                }

                volume_match match_kind{};
                NTSTATUS harden_st{};
                bool transient{};
                auto device = find_volume_device(vhci_dev, vhci, h.get(), match_kind, harden_st, transient);

                if (!device) {
                        if (!transient || attempt == 4 || wait_stop_or_timeout(vhci, 100)) {
                                return;
                        }
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                auto &attr = dev.attributes();

                if (match_kind != volume_match::all || !NT_SUCCESS(harden_st)) {
                        Trace(TRACE_LEVEL_ERROR,
                              "Fail-closed: volume '%!USTR!' match=%d disk_harden=%!STATUS!, detaching port %d",
                              &vol_link, static_cast<int>(match_kind), harden_st, dev.port);
                        usbip::device::async_detach_and_delete(device.get<UDECXUSBDEVICE>(), false);
                        return;
                }

                st = libdrv::set_volume_dacl(h.get(), attr.caller_user_sid, attr.caller_logon_sid);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR,
                              "Fail-closed: set_volume_dacl port %d ('%!USTR!') %!STATUS!, detaching",
                              dev.port, &vol_link, st);
                        usbip::device::async_detach_and_delete(device.get<UDECXUSBDEVICE>(), false);
                        return;
                }

                Trace(TRACE_LEVEL_INFORMATION, "PnP volume DACL hardening port %d ('%!USTR!') %!STATUS!",
                                                dev.port, &vol_link, st);

                h.reset();
                remove_volume_global_drive_letter(vhci, dev, vol_link);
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

        FILE_OBJECT *file_obj;
        DEVICE_OBJECT *dev_obj;
        auto st = IoGetDeviceObjectPointer(const_cast<UNICODE_STRING*>(&link), FILE_ANY_ACCESS, &file_obj, &dev_obj);
        if (!NT_SUCCESS(st)) {
                return st;
        }
        wdm::object_reference del(file_obj, false);
        wdm::object_reference child_pdo(IoGetDeviceAttachmentBaseRef(dev_obj), false);

        if (storage_dev_num) {
                ULONG num{};
                if (NT_SUCCESS(get_storage_device_number(dev_obj, num))) {
                        *storage_dev_num = num;
                }
        }

        for (int port = 1; port <= vhci.devices_cnt; ++port) {

                if (get_flag(vhci.removing)) {
                        break;
                }

                auto device = vhci::get_device(vhci_dev, port);
                if (!device) {
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                if (!dev.is_isolated()) {
                        continue;
                }

                auto &attr = dev.attributes();
                if (!libdrv::is_valid(attr.caller_user_sid)) {
                        continue;
                }

                wchar_t expected_buf[max_device_id_len]{};
                wdm::object_reference usb_pdo;
                UNICODE_STRING expected_id;
                copy_pdo_props(attr, expected_buf, usb_pdo, expected_id);

                if (is_disk_pdo_on_device(child_pdo.get<DEVICE_OBJECT>(), expected_id, usb_pdo.get<DEVICE_OBJECT>())) {
                        matched_dev = static_cast<wdf::ObjectRef&&>(device);
                        return STATUS_SUCCESS;
                }
        }

        return STATUS_NOT_FOUND;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void handle_disk_or_cdrom_arrival(
        _In_ WDFDEVICE vhci_dev, _Inout_ vhci_ctx &vhci,
        _In_ const UNICODE_STRING &link, _In_ bool is_cdrom)
{
        PAGED_CODE();

        for (int attempt = 0; attempt < 5; ++attempt) {

                if (get_flag(vhci.removing)) {
                        return;
                }

                wdf::ObjectRef device;
                ULONG dev_num = MAXULONG;
                auto st = find_device_by_pdo_link(vhci_dev, vhci, link, device, is_cdrom ? &dev_num : nullptr);
                if (st == STATUS_NOT_FOUND) {
                        return;
                }

                if (!NT_SUCCESS(st)) {
                        if (attempt == 4 || wait_stop_or_timeout(vhci, 100)) {
                                return;
                        }
                        continue;
                }

                auto &dev = *get_device_ctx(device.get());
                auto &attr = dev.attributes();

                st = harden_disk_dacl(link, attr.caller_user_sid, attr.caller_logon_sid);
                if (!NT_SUCCESS(st)) {
                        if (attempt < 4 && !wait_stop_or_timeout(vhci, 100)) {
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
                        if (dev_num != MAXULONG &&
                            NT_SUCCESS(RtlUnicodeStringPrintf(&nt_device, L"\\Device\\CdRom%lu", dev_num))) {
                                auto cd_st = harden_disk_dacl(nt_device, attr.caller_user_sid, attr.caller_logon_sid);
                                if (!NT_SUCCESS(cd_st)) {
                                        Trace(TRACE_LEVEL_ERROR,
                                              "Fail-closed: cdrom FDO DACL hardening port %d ('%!USTR!') %!STATUS!, detaching",
                                              dev.port, &nt_device, cd_st);
                                        usbip::device::async_detach_and_delete(device.get<UDECXUSBDEVICE>(), false);
                                        return;
                                }
                                remove_nt_device_global_drive_letter(vhci, dev, nt_device, 0);
                        } else {
                                auto qst = query_symbolic_link_target(link, nt_device);
                                if (NT_SUCCESS(qst) && !empty(nt_device)) {
                                        remove_nt_device_global_drive_letter(vhci, dev, nt_device, 0);
                                }
                        }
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

        rundown_guard guard(vhci.volume_rundown, adopt_rundown); // release after deleting wi
        wdf::object_delete del(wi);

        if (get_flag(vhci.removing)) {
                return;
        }

        UNICODE_STRING link;
        auto st = RtlUnicodeStringInit(&link, ctx.link_buf);
        if (!NT_SUCCESS(st) || empty(link)) {
                return;
        }

        switch (ctx.kind) {
        case notif_kind::volume:
                handle_volume_arrival(vhci_dev, vhci, link);
                break;
        case notif_kind::disk:
                handle_disk_or_cdrom_arrival(vhci_dev, vhci, link, false);
                break;
        case notif_kind::cdrom:
                handle_disk_or_cdrom_arrival(vhci_dev, vhci, link, true);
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
              note->SymbolicLinkName && !empty(*note->SymbolicLinkName))) {
                return STATUS_SUCCESS;
        }

        auto &vhci = *get_vhci_ctx(vhci_dev);
        if (get_flag(vhci.removing)) {
                return STATUS_SUCCESS;
        }

        rundown_guard guard(vhci.volume_rundown);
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

        if (vhci::has_isolated_device(vhci_dev)) {
                Trace(TRACE_LEVEL_CRITICAL, "Fail-closed: unable to enqueue interface arrival work item; detaching isolated devices");
                async_detach_and_delete_all(vhci_dev, nullptr, false, true);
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
        const auto &attr = dev.attributes();

        user_sid = attr.caller_user_sid;
        logon_sid = attr.caller_logon_sid; // optional

        if (!libdrv::is_valid(user_sid)) {
                if (dev.is_user_isolated()) {
                        user_sid = dev.owner().sid;
                        NT_ASSERT(libdrv::is_valid(user_sid));
                } else {
                        auto st = libdrv::get_requestor_sid(irp, user_sid);
                        if (!NT_SUCCESS(st)) {
                                return STATUS_NO_TOKEN;
                        }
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
        _Inout_ device_attributes &attr,
        _In_ LONG vol_num,
        _In_ const UNICODE_STRING &nt_device,
        _Inout_ wchar_t &drive_letter)
{
        PAGED_CODE();

        if (is_drive_letter(drive_letter)) {
                auto st = libdrv::remove_global_drive_letter(drive_letter, nt_device);
                if (NT_SUCCESS(st)) {
                        save_volume_letter(attr, vol_num, drive_letter);
                } else if (st != STATUS_OBJECT_NAME_NOT_FOUND) {
                        Trace(TRACE_LEVEL_WARNING, "remove_global_drive_letter('%wc:', '%!USTR!') %!STATUS!",
                                                    drive_letter, &nt_device, st);
                }
                return;
        }

        drive_letter = lookup_volume_letter(attr, vol_num);
        if (drive_letter) {
                return;
        }

        wchar_t removed;
        auto st = libdrv::remove_global_drive_letter(nt_device, removed);
        if (NT_SUCCESS(st)) {
                drive_letter = removed;
                save_volume_letter(attr, vol_num, removed);
        }
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::session::save_pdo_properties(
        _Inout_ device_attributes &attr, _In_opt_ DEVICE_OBJECT *pdo)
{
        PAGED_CODE();

        wchar_t inst_buf[max_device_id_len]{};

        if (pdo) {
                ULONG req_sz;
                DEVPROPTYPE type;
                auto st = IoGetDevicePropertyData(pdo, &DEVPKEY_Device_InstanceId, LOCALE_NEUTRAL, 0,
                                        sizeof(inst_buf) - sizeof(*inst_buf),
                                        inst_buf, &req_sz, &type);

                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_WARNING, "IoGetDevicePropertyData(InstanceId) %!STATUS!", st);
                        *inst_buf = L'\0';
                } else {
                        NT_ASSERT(type == DEVPROP_TYPE_STRING);
                }

                ObReferenceObject(pdo);
        }

        ExAcquireFastMutex(&attr.pdo_props_lock);
        RtlCopyMemory(attr.pdo_instance_id, inst_buf, sizeof(attr.pdo_instance_id));
        auto old_pdo = attr.usb_pdo;
        attr.usb_pdo = pdo;
        ExReleaseFastMutex(&attr.pdo_props_lock);

        if (old_pdo) {
                ObDereferenceObjectDeferDelete(old_pdo);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::session::clear_pdo_properties(_Inout_ device_attributes &attr)
{
        PAGED_CODE();

        ExAcquireFastMutex(&attr.pdo_props_lock);
        *attr.pdo_instance_id = L'\0';
        auto old_pdo = attr.usb_pdo;
        attr.usb_pdo = nullptr;
        ExReleaseFastMutex(&attr.pdo_props_lock);

        if (old_pdo) {
                ObDereferenceObjectDeferDelete(old_pdo);
        }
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
 * 3. Falls back to the IOCTL caller's token when caller_user_sid/caller_logon_sid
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

        LONG vol_num;
        if (!parse_harddisk_volume_number(nt_device, vol_num)) {
                return STATUS_INVALID_PARAMETER;
        }

        zw_handle h;
        auto st = open_for_dacl(h, nt_device);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "ZwOpenFile('%!USTR!') %!STATUS!", &nt_device, st);
                return st;
        }

        sid_blob user_sid;
        sid_blob logon_sid;

        st = resolve_volume_sids(request, dev, user_sid, logon_sid);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        volume_match match_kind{};
        NTSTATUS harden_st{};
        bool transient{};
        match_kind = verify_volume_on_device(h.get(), dev.attributes(), user_sid, logon_sid, harden_st, transient);
        if (match_kind != volume_match::all) {
                Trace(TRACE_LEVEL_ERROR, "Volume '%!USTR!' does not belong to port %d (match=%d)",
                                          &nt_device, dev.port, static_cast<int>(match_kind));
                return STATUS_ACCESS_DENIED;
        }

        if (!NT_SUCCESS(harden_st)) {
                Trace(TRACE_LEVEL_ERROR, "harden_disk_dacl('%!USTR!') %!STATUS!", &nt_device, harden_st);
                return harden_st;
        }

        remove_or_lookup_drive_letter(dev.attributes(), vol_num, nt_device, drive_letter);

        st = libdrv::set_volume_dacl(h.get(), user_sid, logon_sid);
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
        auto &ctx = *get_vhci_ctx(vhci);

        auto drv = WdfDeviceGetDriver(vhci);
        auto drvobj = WdfDriverWdmGetDriverObject(drv);

        const struct {
                const GUID *guid;
                void **slot;
                const char *name;
        } items[] = {
                { &GUID_DEVINTERFACE_VOLUME, &ctx.volume_notification, "VOLUME" },
                { &GUID_DEVINTERFACE_DISK,   &ctx.disk_notification,   "DISK"   },
                { &GUID_DEVINTERFACE_CDROM,  &ctx.cdrom_notification,  "CDROM"  },
        };

        for (auto &[guid, slot, name]: items) {
                auto st = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, 0,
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
PAGED void usbip::session::unregister_volume_notification(_In_ WDFDEVICE vhci)
{
        PAGED_CODE();
        auto &ctx = *get_vhci_ctx(vhci);

        KeSetEvent(&ctx.volume_stop_event, IO_NO_INCREMENT, false);

        void **slots[] {
                &ctx.volume_notification,
                &ctx.disk_notification,
                &ctx.cdrom_notification,
        };

        bool any{};
        for (auto slot: slots) {
                if (auto h = InterlockedExchangePointer(slot, nullptr)) {
                        NT_VERIFY(NT_SUCCESS(IoUnregisterPlugPlayNotificationEx(h)));
                        any = true;
                }
        }

        if (any) {
                ExWaitForRundownProtectionRelease(&ctx.volume_rundown);
        }
}
