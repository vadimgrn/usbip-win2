;// Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
;//
;#pragma once
;
;#include <sal.h>
;
;using USBIP_STATUS = unsigned long; // DWORD
;#define USBIP_ERROR_SUCCESS              ((USBIP_STATUS)0x00000000L)
;
;#if defined(_KERNEL_MODE) && defined(_NTSTATUS_)
;
;namespace usbip
;{
;
;static_assert(sizeof(USBIP_STATUS) == sizeof(NTSTATUS));
;static_assert(USBIP_ERROR_SUCCESS == STATUS_SUCCESS);
;
;constexpr auto as_ntstatus(_In_ USBIP_STATUS status) noexcept
;{
;        return static_cast<NTSTATUS>(status);
;}
;
;constexpr auto as_usbip_status(_In_ NTSTATUS status) noexcept
;{
;        return static_cast<USBIP_STATUS>(status);
;}
;
;} // namespace usbip
;
;#endif // #if defined(_KERNEL_MODE) && defined(_NTSTATUS_)
;

MessageIdTypedef=USBIP_STATUS

FacilityNames=(
Driver=0x100:FACILITY_DRIVER
Library=0x101:FACILITY_LIBRARY
Device=0x102:FACILITY_DEVICE)

LanguageNames=(English=0x409:MSG00409)

MessageId=0x0001
Severity=Error
Facility=Driver
SymbolicName=USBIP_ERROR_GENERAL
Language=English
Driver command completed unsuccessfully.
.

MessageId=0x0002
Severity=Error
Facility=Driver
SymbolicName=USBIP_ERROR_VERSION
Language=English
Incompatible USB/IP protocol version.
.

MessageId=0x0003
Severity=Error
Facility=Driver
SymbolicName=USBIP_ERROR_PROTOCOL
Language=English
USB/IP protocol violation.
.

MessageId=0x0004
Severity=Error
Facility=Driver
SymbolicName=USBIP_ERROR_PORTFULL
Language=English
No free port on USB/IP hub.
.

MessageId=0x0005
Severity=Error
Facility=Driver
SymbolicName=USBIP_ERROR_ABI
Language=English
ABI mismatch, unexpected size of the input structure.
.

MessageId=0x0001
Severity=Error
Facility=Device
SymbolicName=USBIP_ERROR_ST_NA
Language=English
Device not available.
.

MessageId=0x0002
Severity=Error
Facility=Device
SymbolicName=USBIP_ERROR_ST_DEV_BUSY
Language=English
Device busy (already exported).
.

MessageId=0x0003
Severity=Error
Facility=Device
SymbolicName=USBIP_ERROR_ST_DEV_ERR
Language=English
Device in error state.
.

MessageId=0x0004
Severity=Error
Facility=Device
SymbolicName=USBIP_ERROR_ST_NODEV
Language=English
Device not found by bus id.
.

MessageId=0x0005
Severity=Error
Facility=Device
SymbolicName=USBIP_ERROR_ST_ERROR
Language=English
Device unexpected response.
.

MessageId=0x0001
Severity=Error
Facility=Library
SymbolicName=USBIP_ERROR_VHCI_NOT_FOUND
Language=English
VHCI device not found, driver not loaded?
.

MessageId=0x0002
Severity=Error
Facility=Library
SymbolicName=USBIP_ERROR_DEVICE_INTERFACE_LIST
Language=English
Multiple instances of VHCI device interface found.
.

MessageId=0x0003
Severity=Error
Facility=Library
SymbolicName=USBIP_ERROR_DRIVER_RESPONSE
Language=English
Unexpected response from the driver (length, content, etc.).
.

MessageId=0x0006
Severity=Error
Facility=Driver
SymbolicName=USBIP_ERROR_SERIAL_NUMBER
Language=English
USB device serial number must contain no more than 15 alphanumeric ASCII characters.
.
