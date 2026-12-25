/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "endpoint_list.h"
#include "trace.h"
#include "endpoint_list.tmh"

namespace
{

using namespace usbip;

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto matches(_In_ const endpoint_ctx &endp, _In_ const endpoint_search &crit)
{
        switch (crit.what) {
        case endpoint_search::what_t::handle:
                return crit.handle == endp.PipeHandle;
        case endpoint_search::what_t::address:
                return crit.address == endp.descriptor.bEndpointAddress;
        }

        Trace(TRACE_LEVEL_ERROR, "Invalid union's member selector %d", static_cast<int>(crit.what));
        return false;
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::insert_endpoint_list(_In_ endpoint_ctx &endp)
{
        NT_ASSERT(IsListEmpty(&endp.entry));

        if (auto dev = get_device_ctx(endp.device)) {
                wdf::spinlock lck(dev->endpoint_list_lock);
                InsertHeadList(&dev->endpoints, &endp.entry); // outdated, but still not removed endpoints will be at end
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::remove_endpoint_list(_In_ endpoint_ctx &endp)
{
        auto e = &endp.entry;

        if (auto dev = get_device_ctx(endp.device)) {
                wdf::spinlock lck(dev->endpoint_list_lock);
                RemoveEntryList(e); // works if entry was just InitializeListHead-ed
                InitializeListHead(e);
        } else {
                InitializeListHead(e);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
wdf::ObjectRef usbip::find_endpoint(_In_ device_ctx &dev, _In_ const endpoint_search &crit)
{
        wdf::ObjectRef ref;
        auto head = &dev.endpoints;

        wdf::spinlock lck(dev.endpoint_list_lock);

        for (auto entry = head->Flink; entry != head; entry = entry->Flink) {
                auto endp = CONTAINING_RECORD(entry, endpoint_ctx, entry);
                if (matches(*endp, crit)) {
                        auto endpoint = static_cast<UDECXUSBENDPOINT>(WdfObjectContextGetObject(endp));
                        ref.reset(endpoint);
                        break;
                }
        }

        return ref;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void usbip::set_endpoint_pipe_handle(_In_ device_ctx &dev, _Inout_ endpoint_ctx &endp, _In_ USBD_PIPE_HANDLE handle)
{
        if (ReadPointerNoFence(&endp.PipeHandle) != handle) {
                wdf::spinlock lck(dev.endpoint_list_lock);
                endp.PipeHandle = handle;
        }
}
