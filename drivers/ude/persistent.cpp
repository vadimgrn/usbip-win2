/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "persistent.h"
#include "trace.h"
#include "persistent.tmh"

#include "driver.h"
#include "context.h"
#include "ioctl.h"
#include "vhci.h"

#include <libdrv/strconv.h>
#include <libdrv/security.h>
#include <resources/messages.h>

#include <ntstrsafe.h>

namespace
{

using namespace usbip;
using namespace libdrv;

/*
 * Context space for WDFREQUEST which is used for attach attempts.
 *
 * iso.owner.sid is populated only for isolation::user (owner.has_sid() distinguishes
 * isolation::user from isolation::session), so caller_user_sid is stored
 * separately to scope session-isolated retry cancellation per user (e.g. runas)
 * while still allowing session logoff cleanup (cancel_scope::session_logoff) to match.
 * canceled is set under reattach.lock when removed/canceled so WdfRequestReuse()
 * clearing WDF's internal cancellation state cannot resurrect a stopped retry.
 */
enum class send_state : UCHAR { idle, sending, sent };

struct attach_ctx
{
        LIST_ENTRY entry; // head is vhci_ctx::reattach.requests, protected by reattach.lock

        WDFDEVICE vhci;
        WDFTIMER timer;

        WDFMEMORY inbuf;
        WDFMEMORY outbuf;

        unsigned int retry_cnt;
        unsigned int delay;

        ULONG location_hash; // hash(host,port,busid)
        LONG canceled; // use set_flag/get_flag

        send_state state; // protected by reattach.lock
        bool delete_pending; // protected by reattach.lock
        bool active_counted; // tracked in vhci_ctx::reattach.active_cnt
        ULONG send_gen; // protected by reattach.lock
        ULONG cancel_refs; // protected by reattach.lock

        vhci::isolation_data iso; // isolation mode and owner of the device being (re)attached
        sid_blob caller_user_sid; // attaching user SID; iso.owner.sid is empty in isolation::session
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(attach_ctx, get_attach_ctx);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline auto get_handle(_In_ attach_ctx *r)
{
        NT_ASSERT(r);
        return static_cast<WDFREQUEST>(WdfObjectContextGetObject(r));
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void reattach_req_remove_locked(_Inout_ vhci_ctx &vhci, _Inout_ attach_ctx &r)
{
        if (!IsListEmpty(&r.entry)) {
                RemoveEntryList(&r.entry);
                InitializeListHead(&r.entry);
                NT_ASSERT(vhci.reattach.requests_cnt);
                --vhci.reattach.requests_cnt;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void delete_attach_request(_In_ WDFREQUEST request)
{
        auto &r = *get_attach_ctx(request);
        auto &vhci = *get_vhci_ctx(r.vhci);
        bool do_delete{};

        {
                wdm::spin_lock lck(vhci.reattach.lock);
                NT_ASSERT(r.state == send_state::idle);
                NT_ASSERT(!r.delete_pending);

                reattach_req_remove_locked(vhci, r);

                if (r.cancel_refs) {
                        r.delete_pending = true;
                } else {
                        do_delete = true;
                }
        }

        if (do_delete) {
                WdfObjectDelete(request);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void finish_cancel_ref(_In_ WDFREQUEST request)
{
        auto &r = *get_attach_ctx(request);
        auto &vhci = *get_vhci_ctx(r.vhci);
        bool do_delete{};

        {
                wdm::spin_lock lck(vhci.reattach.lock);
                NT_ASSERT(r.cancel_refs);

                if (--r.cancel_refs == 0 && r.delete_pending) {
                        do_delete = true;
                }
        }

        if (do_delete) {
                WdfObjectDelete(request);
        }
}

class attach_request_ptr
{
public:
        attach_request_ptr() = default;
        explicit attach_request_ptr(_In_opt_ WDFREQUEST req) : m_req(req) {}
        ~attach_request_ptr() { reset(); }

        attach_request_ptr(const attach_request_ptr&) = delete;
        attach_request_ptr& operator=(const attach_request_ptr&) = delete;

        attach_request_ptr(attach_request_ptr&& other) : m_req(other.release()) {}
        attach_request_ptr& operator=(attach_request_ptr&& other)
        {
                if (this != &other) {
                        reset(other.release());
                }
                return *this;
        }

        constexpr explicit operator bool() const { return m_req; }
        constexpr WDFREQUEST get() const { return m_req; }

        WDFREQUEST release()
        {
                auto tmp = m_req;
                m_req = WDF_NO_HANDLE;
                return tmp;
        }

        void reset(_In_opt_ WDFREQUEST req = WDF_NO_HANDLE)
        {
                if (m_req) {
                        delete_attach_request(m_req);
                }
                m_req = req;
        }

private:
        WDFREQUEST m_req = WDF_NO_HANDLE;
};

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto reattach_req_count(_Inout_ vhci_ctx &vhci)
{
        wdm::spin_lock lck(vhci.reattach.lock);
        return vhci.reattach.requests_cnt;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto reattach_req_count_user(_Inout_ vhci_ctx &vhci, _In_ const sid_blob &user_sid)
{
        ULONG cnt = 0;

        wdm::spin_lock lck(vhci.reattach.lock);

        for (auto e = vhci.reattach.requests.Flink; e != &vhci.reattach.requests; e = e->Flink) {
                auto &r = *CONTAINING_RECORD(e, attach_ctx, entry);
                if (is_valid(r.caller_user_sid) && r.caller_user_sid == user_sid) {
                        ++cnt;
                }
        }

        return cnt;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto reattach_req_add(_Inout_ vhci_ctx &vhci, _Inout_ attach_ctx &r)
{
        wdm::spin_lock lck(vhci.reattach.lock);

        if (get_flag(vhci.removing)) {
                return false;
        }

        NT_ASSERT(IsListEmpty(&r.entry));
        NT_ASSERT(!r.active_counted);

        InsertTailList(&vhci.reattach.requests, &r.entry);
        ++vhci.reattach.requests_cnt;

        r.active_counted = true;
        if (++vhci.reattach.active_cnt == 1) {
                KeClearEvent(&vhci.reattach.drained_event);
        }

        return true;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void reattach_req_remove(_Inout_ vhci_ctx &vhci, _Inout_ attach_ctx &r)
{
        wdm::spin_lock lck(vhci.reattach.lock);
        reattach_req_remove_locked(vhci, r);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
const vhci::device_owner *get_owner(_In_ const stop_attach_options &opt)
{
        switch (opt.scope) {
        case cancel_scope::session_logoff:
        case cancel_scope::user_access:
                return opt.owner;
        case cancel_scope::exact_mode:
                return opt.iso ? &opt.iso->owner : nullptr;
        case cancel_scope::all:
                break;
        }
        return nullptr;
}

/*
 * Matches an attach_ctx entry against a cancellation filter and scope.
 * - all: matches unconditionally.
 * - session_logoff: matches ONLY isolation::session with matching session_id.
 * - user_access: non-admin user cancellation; matches isolation::none OR owned session/user.
 * - exact_mode: restart/update deduplication; matches only entries with the same isolation mode and owner.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto is_match(_In_ const attach_ctx &r, _In_ const stop_attach_options &opt)
{
        auto matches_session = [&r] (const vhci::device_owner &owner)
        {
                if (!(r.iso.owner.has_session() && owner.has_session() &&
                      r.iso.owner.session_id == owner.session_id)) {
                        return false;
                }

                return owner.has_sid() && is_valid(r.caller_user_sid) ?
                       owner.sid == r.caller_user_sid : true;
        };

        switch (opt.scope) {
        case cancel_scope::all:
                return true;
        case cancel_scope::session_logoff:
                return opt.owner &&
                       r.iso.mode == vhci::isolation::session &&
                       r.iso.owner.has_session() && opt.owner->has_session() &&
                       r.iso.owner.session_id == opt.owner->session_id;
        case cancel_scope::user_access:
                if (!opt.owner) {
                        return false;
                }
                switch (r.iso.mode) {
                case vhci::isolation::none:
                        return true;
                case vhci::isolation::session:
                        return matches_session(*opt.owner);
                case vhci::isolation::user:
                        return opt.owner->has_sid() && opt.owner->sid == r.iso.owner.sid;
                }
                return false;
        case cancel_scope::exact_mode:
                if (!opt.iso || r.iso.mode != opt.iso->mode) {
                        return false;
                }
                switch (opt.iso->mode) {
                case vhci::isolation::none:
                        return true;
                case vhci::isolation::session:
                        return matches_session(opt.iso->owner);
                case vhci::isolation::user:
                        return opt.iso->owner.has_sid() && opt.iso->owner.sid == r.iso.owner.sid;
                }
                return false;
        }

        return false;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto reattach_req_remove(
        _Inout_ vhci_ctx &vhci, _In_ const stop_attach_options &opt,
        _Out_ bool &timer_stopped, _Out_ bool &cancel_sent)
{
        wdf::ObjectRef ref;
        timer_stopped = false;
        cancel_sent = false;

        wdm::spin_lock lck(vhci.reattach.lock);

        for (auto e = vhci.reattach.requests.Flink; e != &vhci.reattach.requests; e = e->Flink) {

                auto &r = *CONTAINING_RECORD(e, attach_ctx, entry);

                if (opt.location_hash && opt.location_hash != r.location_hash) {
                        continue;
                }

                if (!is_match(r, opt)) {
                        continue;
                }

                set_flag(r.canceled);
                timer_stopped = WdfTimerStop(r.timer, false);
                NT_ASSERT(!(timer_stopped && r.state != send_state::idle));
                cancel_sent = !timer_stopped && r.state == send_state::sent;
                if (cancel_sent) {
                        ++r.cancel_refs;
                }
                ref.reset(get_handle(&r));
                reattach_req_remove_locked(vhci, r);
                break;
        }

        return ref;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_persistent_devices(_In_ WDFKEY key)
{
        PAGED_CODE();
        object_delete col;

        WDFCOLLECTION h;
        auto st = WdfCollectionCreate(WDF_NO_OBJECT_ATTRIBUTES, &h);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfCollectionCreate %!STATUS!", st);
                return col;
        } else {
                col.reset(h);
        }

        WDF_OBJECT_ATTRIBUTES str_attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&str_attr);
        str_attr.ParentObject = col.get();

        UNICODE_STRING value_name;
        RtlUnicodeStringInit(&value_name, persistent_devices_value_name);

        st = WdfRegistryQueryMultiString(key, &value_name, &str_attr, col.get<WDFCOLLECTION>());
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_VERBOSE, "WdfRegistryQueryMultiString('%!USTR!') %!STATUS!", &value_name, st);
                col.reset();
        }

        return col;
}

/*
 * @see set_persistent/get_persistent
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto get_persistent_devices(_Inout_ ULONG &cnt, _In_ ULONG max_cnt)
{
        PAGED_CODE();
        object_delete col;

        registry key;
        auto st = open(key, DriverRegKeyPersistentState);
        if (NT_SUCCESS(st)) {
                col = get_persistent_devices(key.get());
        }

        cnt = col ? min(WdfCollectionGetCount(col.get<WDFCOLLECTION>()), max_cnt) : 0;
        return col;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto validate(_In_ const device_attributes &r)
{
        PAGED_CODE();

        if (!(has_text(r.node_name) && has_text(r.service_name) && has_text(r.busid))) {
                Trace(TRACE_LEVEL_ERROR, "missing required location attributes");
                return STATUS_INVALID_PARAMETER;
        }

        auto st = validate_serial_number(r.params.serial);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "bad serial '%s'", r.params.serial);
                return st;
        }

        if (auto &iso = r.params.iso; iso.mode == vhci::isolation::user) {
                if (!is_user_sid(iso.owner.sid)) {
                        Trace(TRACE_LEVEL_ERROR, "valid user SID is required for user isolation");
                        return STATUS_INVALID_SID;
                }
        } else if (iso.owner.has_sid()) {
                Trace(TRACE_LEVEL_ERROR, "SID specified without user isolation");
                return STATUS_INVALID_PARAMETER;
        }

        if (!r.params.reconnect) {
                Trace(TRACE_LEVEL_ERROR, "reconnect must be enabled for persistent devices");
                return STATUS_INVALID_PARAMETER;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto parse_serial(_Out_ char (&serial)[SERIAL_BUFSZ], _In_ const UNICODE_STRING &val)
{
        PAGED_CODE();

        auto st = unicode_to_utf8(serial, sizeof(serial), val);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "unicode_to_utf8('%!USTR!') %!STATUS!", &val, st);
                return st;
        }

        st = validate_serial_number(serial);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "bad serial '%!USTR!'", &val);
                return st;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto parse_recv_mode(_Inout_ bool &wsk_events, _In_ const UNICODE_STRING &val)
{
        PAGED_CODE();

        if (equal(val, L"low-latency", true)) {
                wsk_events = true;
                return STATUS_SUCCESS;
        }

        if (equal(val, L"zero-copy", true)) {
                wsk_events = false;
                return STATUS_SUCCESS;
        }

        Trace(TRACE_LEVEL_ERROR, "invalid receive mode '%!USTR!'", &val);
        return STATUS_INVALID_PARAMETER;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto parse_isolation_mode(_Inout_ vhci::isolation &mode, _In_ const UNICODE_STRING &val)
{
        PAGED_CODE();

        if (equal(val, L"none", true)) {
                mode = vhci::isolation::none;
                return STATUS_SUCCESS;
        }

        if (equal(val, L"user", true)) {
                mode = vhci::isolation::user;
                return STATUS_SUCCESS;
        }

        if (equal(val, L"session", true)) {
                Trace(TRACE_LEVEL_ERROR, "session isolation is not supported for persistent devices");
                return STATUS_INVALID_PARAMETER;
        }

        Trace(TRACE_LEVEL_ERROR, "invalid or unsupported isolation '%!USTR!'", &val);
        return STATUS_INVALID_PARAMETER;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto parse_sid(_Out_ sid_blob &sid, _In_ const UNICODE_STRING &val)
{
        PAGED_CODE();

        auto st = sid_from_hex(sid, val);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "'%!USTR!', %!STATUS!", &val, st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto parse_token(_Inout_ device_attributes &r, _In_ const UNICODE_STRING &token)
{
        PAGED_CODE();

        UNICODE_STRING key, val;
        split(key, val, token, L'=');

        if (!(has_text(key) && has_text(val))) {
                Trace(TRACE_LEVEL_ERROR, "malformed key-value token in '%!USTR!'", &token);
                return STATUS_INVALID_PARAMETER;
        }

        if (equal(key, L"host", true)) {
                r.node_name = val;
        } else if (equal(key, L"port", true)) {
                r.service_name = val;
        } else if (equal(key, L"busid", true)) {
                r.busid = val;
        } else if (equal(key, L"serial", true)) {
                return parse_serial(r.params.serial, val);
        } else if (equal(key, L"recv_mode", true)) {
                return parse_recv_mode(r.params.wsk_events, val);
        } else if (equal(key, L"isolate", true)) {
                return parse_isolation_mode(r.params.iso.mode, val);
        } else if (equal(key, L"user_sid", true)) {
                return parse_sid(r.params.iso.owner.sid, val);
        }

        return STATUS_SUCCESS; // unknown keys are ignored for forward compatibility
}

/*
 * @param device_str host=<val>;port=<val>;busid=<val>[;serial=<val>][;recv_mode=<val>][;isolate=<val>][;user_sid=<val>]
 * @see validate, hash_location
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto parse_device_str(_Out_ device_attributes &r, _In_ const UNICODE_STRING &device_str)
{
        PAGED_CODE();
        r = {
                .params{ .reconnect = true }
        };

        if (!has_text(device_str)) {
                return STATUS_INVALID_PARAMETER;
        }

        for (auto tail = device_str; has_text(tail); ) {

                UNICODE_STRING token;
                split(token, tail, tail, L';');

                if (!has_text(token)) {
                        continue;
                }

                auto st = parse_token(r, token);
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        auto st = validate(r);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        return hash_location(r.location_hash, r);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool create_inbuf(
        _Inout_ WDFMEMORY &result, _Inout_ vhci::ioctl::plugin_hardware_ex* &req, _Inout_ WDF_OBJECT_ATTRIBUTES &attr)
{
        PAGED_CODE();
        NT_ASSERT(!result);

        auto st = WdfMemoryCreate(&attr, NonPagedPoolNx, 0, sizeof(*req), &result, reinterpret_cast<PVOID*>(&req));
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfMemoryCreate %!STATUS!", st);
                req = nullptr;
        }

        return req;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool create_outbuf(
        _Inout_ WDFMEMORY &result, _In_ vhci::ioctl::plugin_hardware *req, _Inout_ WDF_OBJECT_ATTRIBUTES &attr)
{
        PAGED_CODE();
        NT_ASSERT(!result);

        auto st = WdfMemoryCreatePreallocated(&attr, req, req->output_size(), &result);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfMemoryCreatePreallocated %!STATUS!", st);
        }

        return result;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
const char *cancel_reason(_Inout_ attach_ctx &req, _Inout_ vhci_ctx &vhci)
{
        return get_flag(vhci.removing) ? "vhci is being removed" :
               get_flag(req.canceled) ? "canceled" :
               nullptr;
}

_Function_class_(EVT_WDF_REQUEST_COMPLETION_ROUTINE)
_IRQL_requires_same_
void on_plugin_hardware(
        _In_ WDFREQUEST request, _In_ WDFIOTARGET, _In_ WDF_REQUEST_COMPLETION_PARAMS*, _In_ WDFCONTEXT)
{
        attach_request_ptr ptr(request);

        auto &req = *get_attach_ctx(request);
        auto &vhci = *get_vhci_ctx(req.vhci);

        {
                wdm::spin_lock lck(vhci.reattach.lock);
                NT_ASSERT(req.state == send_state::sending || req.state == send_state::sent);
                req.state = send_state::idle;
        }

        auto retry_cnt = req.retry_cnt++; // from zero

        auto st = WdfRequestGetStatus(request);
        if (NT_SUCCESS(st)) {
                TraceDbg("req %04x, %!STATUS!", ptr04x(request), st);
                return;
        }

        auto retry = retry_cnt < vhci.reattach.max_attempts &&
                     can_reattach(req.vhci, req.location_hash, st);

        if (auto reason = !retry ? "cannot retry" : cancel_reason(req, vhci)) {
                TraceDbg("req %04x, %!STATUS!, %s", ptr04x(request), st, reason);
                return;
        }

        WDF_REQUEST_REUSE_PARAMS params;
        WDF_REQUEST_REUSE_PARAMS_INIT(&params, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);

        auto reuse_st = WdfRequestReuse(request, &params);
        if (!NT_SUCCESS(reuse_st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfRequestReuse(%04x) %!STATUS!", ptr04x(request), reuse_st);
                return;
        }

        {
                wdm::spin_lock lck(vhci.reattach.lock);

                if (auto reason = cancel_reason(req, vhci)) {
                        TraceDbg("req %04x, %s before timer arm", ptr04x(request), reason);
                        return;
                }

                auto delay = req.delay;
                req.delay = get_next_delay(delay, vhci.reattach.max_delay);

                TraceDbg("req %04x, %!STATUS!, retry #%u in %u secs.", ptr04x(request), st, retry_cnt, delay);
                NT_VERIFY(!WdfTimerStart(req.timer, WDF_REL_TIMEOUT_IN_SEC(delay))); // @see on_attach_timer
        }

        ptr.release();
}

/*
 * WDF_REQUEST_SEND_OPTIONS opts;
 * WDF_REQUEST_SEND_OPTIONS_INIT(&opts, 0);
 * WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_SEC(60));
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void send_plugin_hardware(
        _In_ WDFIOTARGET target, _In_ WDFMEMORY inbuf, _In_ WDFMEMORY outbuf, _Inout_ attach_request_ptr &req)
{
        auto request = req.get();
        TraceDbg("req %04x", ptr04x(request));

        auto st = WdfIoTargetFormatRequestForIoctl(target, request, vhci::ioctl::PLUGIN_HARDWARE_ONCE,
                                                   inbuf, nullptr, outbuf, nullptr);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfIoTargetFormatRequestForIoctl %!STATUS!", st);
                return;
        }

        WdfRequestSetCompletionRoutine(request, on_plugin_hardware, WDF_NO_CONTEXT);

        auto &r = *get_attach_ctx(request);
        auto &vhci = *get_vhci_ctx(r.vhci);

        ULONG send_gen{};
        {
                wdm::spin_lock lck(vhci.reattach.lock);
                if (auto reason = cancel_reason(r, vhci)) {
                        TraceDbg("req %04x, %s before send", ptr04x(request), reason);
                        return;
                }
                NT_ASSERT(r.state == send_state::idle);
                r.state = send_state::sending;
                send_gen = ++r.send_gen;
                ++r.cancel_refs; // keep request and context alive across WdfRequestSend
        }

        req.release();

        if (!WdfRequestSend(request, target, WDF_NO_SEND_OPTIONS)) {
                auto err = WdfRequestGetStatus(request);
                Trace(TRACE_LEVEL_ERROR, "WdfRequestSend %!STATUS!", err);

                {
                        wdm::spin_lock lck(vhci.reattach.lock);
                        NT_ASSERT(r.state == send_state::sending && r.send_gen == send_gen);
                        r.state = send_state::idle;
                }
                delete_attach_request(request);
                finish_cancel_ref(request);
                return;
        }

        bool cancel_now{};
        {
                wdm::spin_lock lck(vhci.reattach.lock);
                if (r.state == send_state::sending && r.send_gen == send_gen) {
                        r.state = send_state::sent;
                        if (cancel_reason(r, vhci)) {
                                cancel_now = true;
                        }
                }
        }

        if (cancel_now) {
                auto delivered = WdfRequestCancelSentRequest(request);
                TraceDbg("req %04x, canceled after send, cancel delivered %!BOOLEAN!",
                         ptr04x(request), delivered);
        }

        finish_cancel_ref(request);
}

/*
 * If an EvtTimerFunc callback function running at PASSIVE_LEVEL calls WdfObjectDelete,
 * this results in deadlock. Request is a parent of a timer, the timer will be
 * implicitly deleted when the request is deleted.
 */
_Function_class_(EVT_WDF_TIMER)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void on_attach_timer(_In_ WDFTIMER timer)
{
        attach_request_ptr req(static_cast<WDFREQUEST>(WdfTimerGetParentObject(timer)));

        auto &r = *get_attach_ctx(req.get());
        auto &vhci = *get_vhci_ctx(r.vhci);

        if (auto reason = cancel_reason(r, vhci)) {
                TraceDbg("req %04x, %s", ptr04x(req.get()), reason);
        } else {
                send_plugin_hardware(vhci.target_self, r.inbuf, r.outbuf, req);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool create_timer(_Inout_ WDFTIMER &result, _Inout_ WDF_OBJECT_ATTRIBUTES &attr)
{
        PAGED_CODE();
        NT_ASSERT(!result);

        WDF_TIMER_CONFIG cfg;
        WDF_TIMER_CONFIG_INIT(&cfg, on_attach_timer);
        cfg.TolerableDelay = TolerableDelayUnlimited;

        auto st = WdfTimerCreate(&cfg, &attr, &result);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfTimerCreate %!STATUS!", st);
        }

        return result;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED bool init_attach_ctx(_Inout_ vhci_ctx &vhci, _Inout_ attach_ctx &r, _In_ const device_attributes &attr)
{
        PAGED_CODE();

        r.location_hash = attr.location_hash;
        NT_ASSERT(r.location_hash);

        r.delay = vhci.reattach.first_delay;

        size_t len;
        auto &req = *static_cast<vhci::ioctl::plugin_hardware_ex*>(WdfMemoryGetBuffer(r.inbuf, &len));
        NT_ASSERT(len == sizeof(req));

        req = {};
        req.size = sizeof(req);
        req.config.params = attr.params;
        req.caller = attr.caller;

        return NT_SUCCESS(fill_location(req.config.location, attr));
}

_Function_class_(EVT_WDF_OBJECT_CONTEXT_CLEANUP)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void cleanup_attach_request(_In_ WDFOBJECT obj)
{
        TraceDbg("%04x", ptr04x(obj));

        auto r = get_attach_ctx(obj);
        auto vhci = get_vhci_ctx(r->vhci);

        reattach_req_remove(*vhci, *r);
}

/*
 * Not PAGED: EvtDestroyCallback on a WDFREQUEST can run at DISPATCH_LEVEL.
 */
_Function_class_(EVT_WDF_OBJECT_CONTEXT_DESTROY)
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void destroy_attach_request(_In_ WDFOBJECT obj)
{
        auto &r = *get_attach_ctx(obj);
        if (!r.active_counted) {
                return;
        }

        auto &vhci = *get_vhci_ctx(r.vhci);
        wdm::spin_lock lck(vhci.reattach.lock);

        r.active_counted = false;
        NT_ASSERT(vhci.reattach.active_cnt);
        if (--vhci.reattach.active_cnt == 0) {
                KeSetEvent(&vhci.reattach.drained_event, IO_NO_INCREMENT, false);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto create_attach_request(_In_ WDFDEVICE vhci, _In_ vhci_ctx &ctx, _In_ const device_attributes &dev)
{
        PAGED_CODE();

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, attach_ctx);
        attr.EvtCleanupCallback = cleanup_attach_request;
        attr.EvtDestroyCallback = destroy_attach_request;
        attr.ParentObject = vhci;

        auto req = create_request(ctx.target_self, attr);
        if (!req) {
                return attach_request_ptr{};
        }

        Trace(TRACE_LEVEL_INFORMATION, "%04x, %!USTR!:%!USTR!/%!USTR!, hash %lx, session %lu",
                                        ptr04x(req.get()), &dev.node_name, &dev.service_name,
                                        &dev.busid, dev.location_hash, dev.params.iso.owner.session_id);

        auto &r = *get_attach_ctx(req.get());
        InitializeListHead(&r.entry);
        r.vhci = vhci;
        r.iso = dev.params.iso; // preserve isolation mode and owner across (re)attach
        r.caller_user_sid = dev.caller.user_sid;

        vhci::ioctl::plugin_hardware_ex *buf{};

        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = req.get();

        auto ok = create_inbuf(r.inbuf, buf, attr) &&
                  create_outbuf(r.outbuf, buf, attr) &&
                  create_timer(r.timer, attr) &&
                  init_attach_ctx(ctx, r, dev) &&
                  reattach_req_add(ctx, r);

        if (!ok) {
                req.reset();
        }

        return attach_request_ptr(req.release<WDFREQUEST>());
}

/*
 * WDF does not have a function for DriverRegKeySharedPersistentState yet.
 *
 * To debug persistent devices, add this line to .inf and make function to always return WdfDriverOpenParametersRegistryKey.
 * HKR, Parameters, PersistentDevices, 0x00010000, "pc,3240,3-3", "pc,3240,3-2","google.com,3240,3-1","microsoft.com,3240,3-4"
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED decltype(WdfDriverOpenParametersRegistryKey) *get_function(_In_ DRIVER_REGKEY_TYPE type)
{
        PAGED_CODE();

        switch (type) {
        case DriverRegKeyParameters:
                return WdfDriverOpenParametersRegistryKey;
        case DriverRegKeyPersistentState:
                return WdfDriverOpenPersistentStateRegistryKey;
//      case DriverRegKeySharedPersistentState: // since NTDDI_WIN10_FE
        default:
                return nullptr;
        }
}

/*
 * Zero length buffer is OK.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto validate_persistent_devices_buffer(
        _In_reads_bytes_opt_(bytes) const wchar_t *buf, _In_ size_t bytes)
{
        PAGED_CODE();

        if (bytes && !buf) {
                return STATUS_INVALID_PARAMETER;
        }

        if (bytes % sizeof(*buf)) {
                return STATUS_INVALID_PARAMETER;
        }

        if (constexpr auto n = vhci::ioctl::persistent_max_bytes; bytes > n) {
                Trace(TRACE_LEVEL_ERROR, "bytes %Iu exceeds max %Iu", bytes, n);
                return STATUS_INVALID_PARAMETER;
        }

        if (!bytes) {
                return STATUS_SUCCESS;
        }

        if (buf[bytes/sizeof(*buf) - 1] != L'\0') {
                return STATUS_INVALID_PARAMETER;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto next_string(_Out_ UNICODE_STRING &str, _Inout_ const wchar_t* &p, _In_ const wchar_t *end)
{
        PAGED_CODE();

        auto start = p;
        while (p < end && *p) {
                ++p;
        }

        if (p >= end) {
                return STATUS_INVALID_PARAMETER;
        }

        auto cch = p - start;
        auto len = cch*sizeof(*p);

        if (!(cch && len <= UNICODE_STRING_MAX_BYTES)) {
                return STATUS_INVALID_PARAMETER;
        }

        str = {
                .Length = static_cast<USHORT>(len),
                .MaximumLength = static_cast<USHORT>(len),
                .Buffer = const_cast<wchar_t*>(start)
        };

        ++p; // skip the null terminator
        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto validate_device_entry(_In_ const UNICODE_STRING &device_str)
{
        PAGED_CODE();

        device_attributes attr;
        auto st = parse_device_str(attr, device_str);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "invalid device '%!USTR!', %!STATUS!", &device_str, st);
                return st;
        }

        vhci::imported_device_location loc{};
        st = fill_location(loc, attr);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "fill_location '%!USTR!', %!STATUS!", &device_str, st);
                return st;
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED auto validate_trailing_nulls(_In_ const wchar_t *p, _In_ const wchar_t *end, _In_ ULONG count)
{
        PAGED_CODE();

        if (p == end && count) {
                return STATUS_INVALID_PARAMETER;
        }

        while (p < end) {
                if (*p) {
                        return STATUS_INVALID_PARAMETER;
                }
                ++p;
        }

        return STATUS_SUCCESS;
}

} // namespace


/*
 * There can be many reattach requests that are canceled but its timer callback has not been called yet.
 * Because of that the limit of active requests is 4x higher than the number of hub ports.
 * @see stop_attach_attempts
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::start_attach_attempts(
        _In_ WDFDEVICE vhci, _Inout_ vhci_ctx &ctx, _In_ const device_attributes &attr, _In_ bool delayed)
{
        PAGED_CODE();

        if (get_flag(ctx.removing)) {
                TraceDbg("vhci is being removing");
        } else if (delayed && !(attr.params.reconnect && ctx.reattach.max_attempts)) {
                TraceDbg("reattach disabled (reconnect %!bool!, max_attempts %u)",
                         attr.params.reconnect, ctx.reattach.max_attempts);
        } else if (!attr.caller.is_admin && !libdrv::is_valid(attr.caller.user_sid)) {
                Trace(TRACE_LEVEL_ERROR, "non-admin reattach missing caller SID");
        } else if (!attr.caller.is_admin &&
                   reattach_req_count_user(ctx, attr.caller.user_sid) >= 4*static_cast<ULONG>(ctx.ports.max_per_user)) {
                Trace(TRACE_LEVEL_WARNING, "too many active user attach requests");
        } else if (auto cnt = reattach_req_count(ctx); cnt >= 4*static_cast<ULONG>(ctx.ports.total)) {
                Trace(TRACE_LEVEL_WARNING, "too many active attach requests, %lu", cnt);
        } else if (auto req = create_attach_request(vhci, ctx, attr); !req) {
                //
        } else if (auto &r = *get_attach_ctx(req.get()); !delayed) {
                send_plugin_hardware(ctx.target_self, r.inbuf, r.outbuf, req);
        } else {
                ++r.retry_cnt;

                {
                        wdm::spin_lock lck(ctx.reattach.lock);
                        if (auto reason = cancel_reason(r, ctx)) {
                                TraceDbg("req %04x, %s before timer arm", ptr04x(req.get()), reason);
                                return;
                        }

                        auto delay = r.delay;
                        r.delay = get_next_delay(delay, ctx.reattach.max_delay);

                        NT_VERIFY(!WdfTimerStart(r.timer, WDF_REL_TIMEOUT_IN_SEC(delay)));
                        TraceDbg("req %04x, delayed for %u secs.", ptr04x(req.get()), delay);
                }

                req.release();
        }
}

/*
 * You cannot access request's context space here even when an extra reference is acquired.
 * The request can be in undefined state (completing/completed), a BSOD can occur.
 *
 * Because WdfRequestReuse() clears WDF's internal cancellation flag, attach_ctx::canceled is
 * also set under reattach.lock in reattach_req_remove() and checked by on_plugin_hardware(),
 * on_attach_timer(), start_attach_attempts(), and send_plugin_hardware().
 *
 * If WdfTimerStop() dequeues the pending timer before its callback runs, the canceled request
 * is deleted immediately instead of waiting for the timer delay (up to ReattachMaxDelay).
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
int usbip::stop_attach_attempts(_Inout_ vhci_ctx &vhci, _In_ const stop_attach_options &opt)
{
        auto owner = get_owner(opt);
        auto session_id = owner ? owner->session_id : session::invalid;
        int cnt = 0;
        bool timer_stopped{};
        bool cancel_sent{};

        while (auto req = reattach_req_remove(vhci, opt, timer_stopped, cancel_sent)) {

                ++cnt;

                if (timer_stopped) {
                        TraceDbg("hash %lx, session %lu -> req %04x, timer stopped, deleting",
                                  opt.location_hash, session_id, ptr04x(req.get()));
                        delete_attach_request(req.get<WDFREQUEST>());
                } else if (cancel_sent) {
                        auto delivered = WdfRequestCancelSentRequest(req.get<WDFREQUEST>());

                        TraceDbg("hash %lx, session %lu -> req %04x, cancel request was delivered %!BOOLEAN!",
                                  opt.location_hash, session_id, ptr04x(req.get()), delivered);
                        finish_cancel_ref(req.get<WDFREQUEST>());
                } else {
                        TraceDbg("hash %lx, session %lu -> req %04x, marked canceled for active callback",
                                  opt.location_hash, session_id, ptr04x(req.get()));
                }
        }

        return cnt;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::wait_reattach_requests_drained(_Inout_ vhci_ctx &vhci)
{
        PAGED_CODE();
        auto st = KeWaitForSingleObject(&vhci.reattach.drained_event, Executive, KernelMode, false, nullptr);
        NT_VERIFY(st == STATUS_SUCCESS);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void usbip::plugin_persistent_devices(_In_ WDFDEVICE vhci, _In_ persistent_filter filter)
{
        PAGED_CODE();
        auto &ctx = *get_vhci_ctx(vhci);

        ULONG cnt{};
        auto col = get_persistent_devices(cnt, ctx.ports.total);

        for (ULONG i = 0; i < cnt; ++i) {

                auto str = (WDFSTRING)WdfCollectionGetItem(col.get<WDFCOLLECTION>(), i);

                UNICODE_STRING device_str;
                WdfStringGetUnicodeString(str, &device_str);

                device_attributes attr;
                auto st = parse_device_str(attr, device_str);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "parse_device_str(%!USTR!) %!STATUS!", &device_str, st);
                        continue;
                }

                auto isolated = attr.params.iso.mode != vhci::isolation::none;

                if ((filter == persistent_filter::non_isolated_only && isolated) ||
                    (filter == persistent_filter::isolated_only && !isolated)) {
                        continue;
                }

                if (attr.params.iso.mode == vhci::isolation::user) {
                        attr.caller.user_sid = attr.params.iso.owner.sid;
                }

                attr.caller.is_admin = true;
                start_attach_attempts(vhci, ctx, attr);
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::fill_location(
        _Inout_ vhci::imported_device_location &r, _In_ const device_attributes &attr)
{
        PAGED_CODE();

        struct {
                char *dst;
                USHORT dst_sz;
                const UNICODE_STRING &src;
        } const v[] = {
                { r.host, sizeof(r.host), attr.node_name },
                { r.service, sizeof(r.service), attr.service_name },
                { r.busid, sizeof(r.busid), attr.busid },
        };

        for (auto &[dst, dst_sz, src]: v) {
                auto st = unicode_to_utf8(dst, dst_sz, src);
                if (!NT_SUCCESS(st)) {
                        Trace(TRACE_LEVEL_ERROR, "unicode_to_utf8('%!USTR!') %!STATUS!", &src, st);
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

/*
 * Validate persistent devices multi-string buffer before writing to the registry.
 * - Enforces wide-character alignment and a maximum buffer size.
 * - Validates proper null / double-null termination of the REG_MULTI_SZ structure.
 * - Parses every entry via parse_device_str() and fill_location() to verify syntax,
 *   serial number format, attach flags, and location hash.
 * - Ensures total device count does not exceed max_devices (controller port count).
 * - Zero length buffer is OK.
 *
 * @see set_persistent
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::validate_persistent_devices(
        _In_reads_bytes_opt_(bytes) const wchar_t *buf, _In_ size_t bytes, _In_ ULONG max_devices)
{
        PAGED_CODE();

        auto st = validate_persistent_devices_buffer(buf, bytes);
        if (!(NT_SUCCESS(st) && bytes)) { // zero length is OK
                return st;
        }

        auto p = buf;
        auto end = p + bytes/sizeof(*buf);
        ULONG count = 0;

        while (p < end && *p) {

                UNICODE_STRING device_str;
                st = next_string(device_str, p, end);
                if (!NT_SUCCESS(st)) {
                        return st;
                }

                st = validate_device_entry(device_str);
                if (!NT_SUCCESS(st)) {
                        return st;
                }

                if (++count > max_devices) {
                        Trace(TRACE_LEVEL_ERROR, "count %u exceeds max %u", count, max_devices);
                        return STATUS_INVALID_PARAMETER;
                }
        }

        return validate_trailing_nulls(p, end, count);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::filter_persistent_devices(
        _In_reads_bytes_opt_(in_bytes) const wchar_t *in_buf, _In_ size_t in_bytes,
        _In_ const sid_blob &caller_sid,
        _Out_writes_bytes_to_(out_bytes, *written) wchar_t *out_buf, _In_ size_t out_bytes,
        _Out_ size_t *written)
{
        PAGED_CODE();
        *written = 0;

        auto st = validate_persistent_devices_buffer(in_buf, in_bytes);
        if (!(NT_SUCCESS(st) && in_bytes)) {
                return st;
        }

        auto p = in_buf;
        auto end = p + in_bytes/sizeof(*in_buf);

        auto dst = out_buf;
        size_t offset{};
        ULONG kept{};
        bool overflow{};

        while (p < end && *p) {

                UNICODE_STRING device_str;
                st = next_string(device_str, p, end);
                if (!NT_SUCCESS(st)) {
                        return st;
                }

                device_attributes attr;
                st = parse_device_str(attr, device_str);
                if (!NT_SUCCESS(st)) {
                        continue;
                }

                auto &iso = attr.params.iso;
                auto visible = iso.mode == vhci::isolation::none ||
                               (iso.mode == vhci::isolation::user && iso.owner.sid == caller_sid);

                if (!visible) {
                        continue;
                }

                auto str_cb = device_str.Length + sizeof(*device_str.Buffer);

                if (!overflow && out_buf && out_bytes >= offset + str_cb + sizeof(*device_str.Buffer)) {
                        RtlCopyMemory(dst, device_str.Buffer, device_str.Length);
                        auto cch = length_cch(device_str);
                        dst[cch] = L'\0';
                        dst += cch + 1;
                } else {
                        overflow = true;
                }

                offset += str_cb;
                ++kept;
        }

        if (!kept) {
                return STATUS_SUCCESS;
        }

        offset += sizeof(*dst);
        if (overflow) {
                return STATUS_BUFFER_OVERFLOW;
        }

        *dst = L'\0';
        *written = offset;

        return STATUS_SUCCESS;
}

/*
 * WdfDriverOpenParametersRegistryKey should not be used for write,
 * use WdfDriverOpenPersistentStateRegistryKey instead.
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::open(_Inout_ registry &key, _In_ DRIVER_REGKEY_TYPE type, _In_ ACCESS_MASK access)
{
        PAGED_CODE();
        WDFKEY h{};

        auto f = get_function(type);
        auto st = f ? f(WdfGetDriver(), access, WDF_NO_OBJECT_ATTRIBUTES, &h) : STATUS_INVALID_PARAMETER;

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "%!DRIVER_REGKEY_TYPE!, access %#lx, %!STATUS!", type, access, st);
        }

        key.reset(h);
        return st;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
object_delete usbip::create_request(_In_ WDFIOTARGET target, _In_ WDF_OBJECT_ATTRIBUTES &attr)
{
        object_delete ptr;

        WDFREQUEST req;
        auto st = WdfRequestCreate(&attr, target, &req);

        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "WdfRequestCreate %!STATUS!", st);
        } else {
                ptr.reset(req);
        }

        return ptr;
}

/*
 * WskGetAddressInfo() can return STATUS_INTERNAL_ERROR(0xC00000E5), but after some delay it will succeed.
 * This can happen after reboot if dnscache(?) service is not ready yet.
 *
 * USBIP_ERROR_ST_DEV_BUSY is here because you call attach, it can fail and start attach attempts.
 * You call attach again, it can succeed, but background attach attempts will not be stopped.
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
bool usbip::can_reattach(_In_ WDFDEVICE vhci, _In_ ULONG location_hash, _In_ NTSTATUS status)
{
        NT_ASSERT(!NT_SUCCESS(status));

        switch (as_usbip_status(status)) {
        case USBIP_ERROR_ABI:
        case USBIP_ERROR_VERSION:
        case USBIP_ERROR_PROTOCOL:
                return false; // unrecoverable errors
        case USBIP_ERROR_ST_DEV_BUSY:
                return !vhci::has_device(vhci, location_hash);
        }

        switch (status) {
        case STATUS_CANCELLED:
        case STATUS_QUOTA_EXCEEDED:
        case STATUS_ACCESS_DENIED:
        case STATUS_INVALID_PARAMETER:
        case STATUS_INVALID_SID:
        case STATUS_DEVICE_CONFIGURATION_ERROR:
                return false;
        }

        return true;
}

 /*
 * @see parse_device_str
 */
_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS usbip::hash_location(_Inout_ ULONG &hash, _In_ const device_attributes &r)
{
        PAGED_CODE();
        hash = 0;

        if (!(has_text(r.node_name) && has_text(r.service_name) && has_text(r.busid))) {
                return STATUS_INVALID_PARAMETER;
        }

        static_assert(sizeof(L",,") == 3*sizeof(wchar_t)); // must have space for null terminator

        auto cb64 = sizeof(L",,") + r.node_name.Length + r.service_name.Length + r.busid.Length; // see format string
        if (cb64 > UNICODE_STRING_MAX_BYTES) {
                Trace(TRACE_LEVEL_ERROR, "Location string is too long (%Iu bytes)", cb64);
                return STATUS_INVALID_PARAMETER;
        }
        auto cb = static_cast<USHORT>(cb64);

        wchar_t stack_buf[96];
        unique_ptr buf;
        wchar_t *pbuf = stack_buf;

        if (cb > sizeof(stack_buf)) {
                buf = unique_ptr(uninitialized, PagedPool, cb);
                if (!buf) {
                        Trace(TRACE_LEVEL_ERROR, "Cannot allocate %u bytes", cb);
                        return STATUS_INSUFFICIENT_RESOURCES;
                }
                pbuf = buf.get<wchar_t>();
        }

        UNICODE_STRING str {
                .MaximumLength = cb,
                .Buffer = pbuf
        };

        auto st = RtlUnicodeStringPrintf(&str, L"%wZ,%wZ,%wZ", &r.node_name, &r.service_name, &r.busid);
        if (!NT_SUCCESS(st)) {
                static_assert(!NT_ERROR(STATUS_BUFFER_OVERFLOW)); // is a warning
                Trace(TRACE_LEVEL_ERROR, "RtlUnicodeStringPrintf %!STATUS!", st);
                return st;
        }

        st = RtlHashUnicodeString(&str, true, HASH_STRING_ALGORITHM_DEFAULT, &hash);
        if (!NT_SUCCESS(st)) {
                Trace(TRACE_LEVEL_ERROR, "RtlHashUnicodeString('%!USTR!') %!STATUS!", &str, st);
        }
        return st;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS usbip::validate_serial_number(_In_ const char (&serial)[SERIAL_BUFSZ])
{
        auto len = is_ascii_alnum(serial, SERIAL_BUFSZ);
        return len >= 0 && len < SERIAL_BUFSZ ? USBIP_ERROR_SUCCESS : USBIP_ERROR_SERIAL_NUMBER;
}
