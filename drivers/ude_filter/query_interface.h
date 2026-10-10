/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <libdrv/codeseg.h>

namespace usbip
{

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void query_interface(_Inout_ INTERFACE &iface, _In_ USHORT size);

} // namespace usbip
