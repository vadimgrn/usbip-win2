/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include "context.h"

namespace usbip
{

struct endpoint_search
{
        enum class what_t : UINT8 { handle, address };

        endpoint_search(USBD_PIPE_HANDLE h) : handle(h), what(what_t::handle) { NT_ASSERT(handle); }

        endpoint_search(UINT8 addr) :
                handle(reinterpret_cast<USBD_PIPE_HANDLE>(static_cast<uintptr_t>(addr))), // for operator bool correctness
                what(what_t::address) { NT_ASSERT(address == addr); }

        explicit operator bool() const { return handle; } // largest in union

        union {
                USBD_PIPE_HANDLE handle;
                UINT8 address;
        };

        what_t what; // union's member selector
};

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void insert_endpoint_list(_In_ endpoint_ctx &endp);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void remove_endpoint_list(_In_ endpoint_ctx &endp);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
wdf::ObjectRef find_endpoint(_In_ device_ctx &dev, _In_ const endpoint_search &crit);

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void set_endpoint_pipe_handle(_In_ device_ctx &dev, _Inout_ endpoint_ctx &endp, _In_ USBD_PIPE_HANDLE handle);

} // namespace usbip
