/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/codeseg.h>

namespace usbip
{

struct filter_ext;

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
CS_INIT void query_interface_init();

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void query_interface_cleanup();

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void query_interface(_Inout_ filter_ext &fltr, _Inout_ INTERFACE &iface, _In_ USHORT size);

} // namespace usbip
