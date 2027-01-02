/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/codeseg.h>
#include <libdrv/dbgcommon.h>
#include <libdrv/ch9.h>
#include <libdrv/wdm_cpp.h>
#include <libdrv/wdf_cpp.h>

#include <usbip/proto.h>

#include <wdfusb.h>
#include <UdeCx.h>

#include <initguid.h>
#include <usbip/vhci.h>
#include "ioctl.h"

/*
 * Macro WDF_TYPE_NAME_TO_TYPE_INFO (see WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE)
 * makes impossible to declare context type with the same name in different namespaces.
 */

namespace wsk
{
        struct SOCKET;
}

namespace usbip
{

/*
 * Context space for WDFDEVICE, Virtual Host Controller Interface.
 * The parent is WDFDRIVER.
 */
struct vhci_ctx
{
        struct {
                int max_per_user; // constant, per-user non-admin port limit
                int usb2; // constant
                int total; // constant, usb2 + usb3 ports

                int pending_attaches_cnt;
                UDECXUSBDEVICE *devices; // do not access directly, functions must be used
                LIST_ENTRY pending_attaches; // device_ctx_ext::attach.entry
                KSPIN_LOCK lock; // embedded; protects pending_attaches_cnt, devices, pending_attaches
        } ports;

        struct {
                LIST_ENTRY fileobjects; // @see fileobject_ctx::entry
                WDFQUEUE reads; // IRP_MJ_READ
                WDFWAITLOCK lock;
                int subscribers; // SUM(fileobject_ctx::process_events)
        } events;

        struct {
                unsigned int max_attempts; // constant
                unsigned int first_delay; // constant
                unsigned int max_delay; // constant
                LIST_ENTRY requests; // attach_ctx::entry, protected by lock
                ULONG requests_cnt; // protected by lock
                ULONG active_cnt; // live attach_request objects, protected by lock
                KSPIN_LOCK lock; // embedded so callbacks remain valid during teardown
                KEVENT drained_event; // signaled when active_cnt == 0
        } reattach;

        WDFWAITLOCK ude_lock; // serializes device create/plug-in against plugout_hardware
        WDFIOTARGET target_self;

        struct {
                WDFDEVICE device; // handles WdfDeviceShutdown
                EX_RUNDOWN_REF rundown;
        } shutdown;

        LONG source_id_counter; // monotonic generator for non-zero device_attributes::source_id
        LONG removing; // use set_flag/get_flag
        KEVENT removing_event; // signaled while removing is set
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(vhci_ctx, get_vhci_ctx)

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto get_handle(_In_ vhci_ctx *ctx)
{
        NT_ASSERT(ctx);
        return static_cast<WDFDEVICE>(WdfObjectContextGetObject(ctx));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool is_valid_port(_In_ const vhci_ctx &ctx, _In_ int port);

struct device_ctx;
struct device_isolation_ctx;
struct ring_buffer_data;

/*
 * source_id:
 * - Unique non-zero per-attach instance ID allocated from vhci_ctx::source_id_counter.
 *   Emitted in vhci::device_state::source_id so userspace can distinguish overlapping
 *   attach/reconnect attempts for the same device/port, and passed in self-sent async
 *   detach requests (plugout_hardware_ex::source_id) to ignore stale detaches after
 *   a port is reused by a newer device.
 */
struct device_attributes
{
        // from ioctl::plugin_hardware, .Buffer-s are allocated in NonPagedPoolNx
        UNICODE_STRING node_name;
        UNICODE_STRING service_name;
        UNICODE_STRING busid;
        ULONG location_hash; // hash(node_name,service_name,busid)
        ULONG source_id;
        //
        vhci::imported_device_hardware hw;
        vhci::imported_device_params params; // for ioctl::get_imported_devices

        caller_security caller;
};

/*
 * Context extention for device_ctx.
 *
 * TCP/IP connection must be established before creation of UDECXUSBDEVICE because UdecxUsbDeviceInitSetSpeed
 * must be called prior UdecxUsbDeviceCreate. So, these data can't be stored in device_ctx.
 * The server's response on command OP_REQ_IMPORT contains required usbip_usb_device.speed.
 *
 * device_ctx_ext can't be embedded into device_ctx because SocketContext must be passed to WskSocket().
 * Pointer to instance of device_ctx_ext will be passed.
 *
 * Alternative is to claim portnum in vhci_ctx.devices and pass it as SocketContext.
 */
struct device_ctx_ext
{
        WDFMEMORY self;
        device_ctx *ctx;
        wsk::SOCKET *sock;
        device_attributes attr;

        struct {
                LIST_ENTRY entry; // vhci_ctx::ports.pending_attaches, protected by vhci_ctx::ports.lock
                IRP *wsk_irp; // active async WskGetAddressInfo/WskConnect IRP, protected by vhci_ctx::ports.lock
                ULONG wsk_irp_refs; // 1 (owner) + active IoCancelIrp callers, protected by vhci_ctx::ports.lock
                bool irp_canceled; // protected by vhci_ctx::ports.lock
                KEVENT abort_event; // signaled on attach abort/cancel
                KEVENT cancel_done; // signaled once EvtRequestCancel finishes accessing WDFREQUEST
                LONG aborted; // set on cancel, session logoff, or driver removal; use set_flag/get_flag
        } attach;
};

/*
 * @param mem must contain device_ctx_ext
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto& get_device_ctx_ext(_In_ WDFMEMORY mem)
{
        return *static_cast<device_ctx_ext*>(WdfMemoryGetBuffer(mem, nullptr));
}

/*
 * Atomic 64-bit state correlating UDE DeviceConfigurationChange with
 * usbip2_filter's post-URB select_configuration notification.
 * Trivial / zero-init compatible for embedding in WDF-allocated device_ctx.
 */
class ude_config_state
{
public:
        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        UINT64 seq();

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        void clear_unclaimed();

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        void record_success(_In_ UCHAR config_value);

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        bool claim(_In_ UCHAR config_value, _In_ bool has_before_seq, _In_ UINT64 before_seq);

private:
        enum : UINT64 {
                unclaimed_bit = 1ULL << 8,
                seq_shift = 9,
                value_mask = 0xFFULL,
        };

        LONG64 m_raw; // packed [63:9]=seq, [8]=unclaimed, [7:0]=bConfigurationValue
};
static_assert(sizeof(ude_config_state) == sizeof(LONG64));
static_assert(alignof(ude_config_state) == alignof(LONG64));

/*
 * Context space for UDECXUSBDEVICE - emulated USB device.
 */
struct device_ctx
{
        WDFMEMORY ctx_ext;
        auto& ext() const { return get_device_ctx_ext(ctx_ext); }

        auto sock() const { return ext().sock; }
        auto& attributes() const { return ext().attr; }

        auto speed() const { return attributes().hw.speed; }
        auto wsk_events() const { return attributes().params.wsk_events; }
        auto&& owner(this auto&& self) { return self.attributes().params.iso.owner; }

        bool is_session_isolated() const;
        bool is_user_isolated() const;
        bool is_isolated() const { return iso; }

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        UCHAR storage_flags() const;

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        bool is_non_storage() const;

        WDFDEVICE vhci; // parent, virtual (emulated) host controller interface
        device_isolation_ctx *iso; // non-null if isolated, WDF context on UDECXUSBDEVICE

        UINT64 id; // monotonic non-zero per-device id for ude_filter -> vhci requests
        int port; // vhci_ctx::ports.devices[port - 1]
        seqnum_t seqnum; // @see next_seqnum
        USHORT bcdUSB; // USB_DEVICE_DESCRIPTOR.bcdUSB

        struct {
                LIST_ENTRY list; // head for endpoint_ctx::entry, protected by lock
                KSPIN_LOCK lock; // embedded so it stays valid while a WdfObjectReference keeps device alive
                EX_RUNDOWN_REF rundown;
                LONG configured; // UdecxUsbEndpointCreate succeeded or endpoints_configure ran, use set_flag/get_flag
                ude_config_state config_state;
        } endpoints;

        struct {
                LIST_ENTRY sent; // requests waiting for USBIP_RET_SUBMIT from a server, protected by lock
                LIST_ENTRY completions; // requests ready for completion_dpc, protected by lock
                KSPIN_LOCK lock; // embedded so it stays valid while a WdfObjectReference keeps device alive

                WDFTIMER timeout_timer;
                ULONGLONG next_timeout; // earliest armed deadline in 100ns units, protected by lock

                WDFDPC completion_dpc;
                ULONG active_sent; // protected by lock
                KEVENT drained_event; // signaled when active_sent == 0

                UINT64 cancelable_cnt; // statistics: marked as cancelable
        } requests;

        struct {
                SLIST_HEADER pending;
                EX_RUNDOWN_REF rundown;
                LONG64 sent_cnt; // statistics: requests sent successfully
                LONG active;
        } sends;

        struct {
                _KTHREAD *thread; // IRP mode
                ring_buffer_data *buf; // WSK events mode
                LONG aborted; // WSK events mode: fatal receive/disconnect latch, use set_flag/get_flag
        } recv;

        WDFWAITLOCK state_lock; // serializes plug-in/receive startup against detach
        LONG unplugged; // initiated detach that may still be ongoing, use set_flag/get_flag
        bool plugged; // protected by state_lock
        bool plugged_notified; // protected by vhci_ctx::events.lock
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(device_ctx, get_device_ctx)

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto get_handle(_In_ device_ctx *ctx)
{
        NT_ASSERT(ctx);
        return static_cast<UDECXUSBDEVICE>(WdfObjectContextGetObject(ctx));
}

/*
 * Context space for UDECXUSBENDPOINT.
 */
struct endpoint_ctx
{
        UDECXUSBDEVICE device; // parent
        WDFQUEUE queue; // child

        union { // some descriptors have extra bytes beyond sizeof(USB_ENDPOINT_DESCRIPTOR)
                libdrv::USB_ENDPOINT_DESCRIPTOR_AUDIO descriptor;
                UCHAR descriptor_raw[MAXUCHAR];
                static_assert(sizeof(USB_COMMON_DESCRIPTOR::bLength) == sizeof(UCHAR));
        };

        USBD_PIPE_HANDLE PipeHandle;
        LIST_ENTRY entry; // head is device_ctx::endpoints.list, protected by device_ctx::endpoints.lock
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(endpoint_ctx, get_endpoint_ctx)

WDF_DECLARE_CONTEXT_TYPE(UDECXUSBENDPOINT); // WdfObjectGet_UDECXUSBENDPOINT

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto& get_endpoint(_In_ WDFQUEUE queue)
{
        return *WdfObjectGet_UDECXUSBENDPOINT(queue);
}


/*
 * Context space for WDFREQUEST.
 */
struct request_ctx
{
        LIST_ENTRY entry; // head is device_ctx::requests.sent
        LIST_ENTRY completion_entry; // head is device_ctx::requests.completions

        UDECXUSBDEVICE device; // owns one WdfObjectReference until popped for completion
        seqnum_t seqnum;
        seqnum_t unlink_seqnum; // CMD_UNLINK seqnum while unlinking, 0 otherwise
        ULONG timeout_ms; // request timeout in milliseconds (e.g. CONTROL_TRANSFER_EX, reset_port), 0 = none
        ULONGLONG timeout_due; // KeQueryUnbiasedInterruptTime() deadline in 100ns units, 0 = none

        NTSTATUS completion_status;
        bool cancelable;
        bool cancel_callback_pending; // WdfRequestUnmarkCancelable returned STATUS_CANCELLED; wait for EvtRequestCancel
        bool unlinking; // CMD_UNLINK initiated; still in device_ctx::requests.sent awaiting RET_SUBMIT or RET_UNLINK
        bool send_completion_pending;
        bool response_in_progress;
        bool terminal;
        bool counted_in_sent;
        bool ignore_stall;
        bool record_ude_config;
        UCHAR ude_config_value; // valid when record_ude_config is true
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(request_ctx, get_request_ctx)

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto get_handle(_In_ request_ctx *ctx)
{
        NT_ASSERT(ctx);
        return static_cast<WDFREQUEST>(WdfObjectContextGetObject(ctx));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto get_vhci(_In_ WDFREQUEST request)
{
        auto queue = WdfRequestGetIoQueue(request);
        return WdfIoQueueGetDevice(queue);
}


/*
 * Context space for WDFFILEOBJECT.
 * @see WdfFileObjectGetDevice
 */
struct fileobject_ctx
{
        LIST_ENTRY entry; // head is vhci_ctx::events.fileobjects
        WDFCOLLECTION events; // WDFMEMORY(device_state_ex) that are waiting for IRP_MJ_READ
        bool process_events; // if IRP_MJ_READ was issued, see vhci_ctx::events.subscribers
        vhci::device_owner owner; // Terminal Server session and user SID of the subscriber, set on the first IRP_MJ_READ
        bool is_admin; // whether subscriber has administrative privileges
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(fileobject_ctx, get_fileobject_ctx)

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto get_handle(_In_ fileobject_ctx *ctx)
{
        NT_ASSERT(ctx);
        return static_cast<WDFFILEOBJECT>(WdfObjectContextGetObject(ctx));
}


_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
seqnum_t next_seqnum(_Inout_ device_ctx &dev, _In_ bool dir_in);

constexpr auto extract_num(seqnum_t seqnum) { return seqnum >> 1; }
constexpr auto extract_dir(seqnum_t seqnum) { return direction(seqnum & 1); }
constexpr bool is_valid_seqnum(seqnum_t seqnum) { return extract_num(seqnum); }

constexpr UINT32 make_devid(UINT16 busnum, UINT16 devnum)
{
        return (static_cast<UINT32>(busnum) << 16) | devnum;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS create_device_ctx_ext(_Inout_ WDFMEMORY &ctx_ext, _In_ WDFDEVICE vhci, _In_ const vhci::ioctl::plugin_hardware &r);

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS init_device_attributes(_Out_ device_attributes &attr, _In_ const vhci::imported_device_location &loc);

/*
 * Not PAGED: called by destroy_device_ctx_ext at DISPATCH_LEVEL.
 * @see init_device_attributes
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void free(_Inout_ device_attributes &r);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void add_storage_flags(_Inout_ vhci::imported_device_hardware &hw, _In_ UCHAR flags)
{
        _InterlockedOr8(reinterpret_cast<volatile char*>(&hw.storage_flags), static_cast<char>(flags));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void add_storage_flags(_Inout_ device_ctx &dev, _In_ UCHAR flags)
{
        add_storage_flags(dev.attributes().hw, flags);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline UCHAR get_storage_flags(_In_ const vhci::imported_device_hardware &hw)
{
        return ReadUCharAcquire(&hw.storage_flags);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline UCHAR device_ctx::storage_flags() const
{
        return get_storage_flags(attributes().hw);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool device_ctx::is_non_storage() const
{
        return vhci::imported_device_hardware::is_non_storage(storage_flags());
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool set_flag(_Inout_ LONG &target)
{
        return InterlockedExchange(&target, true);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline bool get_flag(_Inout_ LONG &target)
{
        return InterlockedCompareExchange(&target, false, false);
}

} // namespace usbip
