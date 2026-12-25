# usbip2_vhci_flt

WDM bus filter driver (`usbip2_vhci_flt.sys`) that tags the emulated USB 3.0 root hub PDO created by `usbip2_ude.sys` with `USB\ROOT_HUB30&USBIP_WIN2` so `usbip2_filter.sys` binds only to USBip's virtual root hub and leaves physical USB root hubs untouched.

## Purpose

Previously, `usbip2_filter.inf` matched the generic hardware ID `USB\ROOT_HUB30`, causing PnP to attach `usbip2_filter` to every USB 3.0 root hub on the system and restart all USB hubs during driver installation/uninstallation. On USB-booted Windows / Windows To Go, `usbip2_filter` (`StartType = 3`, `ErrorControl = 2`, no `BootFlags`) could not be loaded before the boot volume mounted, resulting in `INACCESSIBLE_BOOT_DEVICE` (`0x7B`) on reboot (issue `#201`).

`usbip2_vhci_flt` eliminates that global hub binding by attaching solely to the `ROOT\USBIP_WIN2\UDE` host controller stack and prepending a custom hardware ID (`USB\ROOT_HUB30&USBIP_WIN2`) to its child virtual root hub PDO:

- `usbip2_filter.inf` matches only `USB\ROOT_HUB30&USBIP_WIN2`.
- Physical `USB\ROOT_HUB30` root hubs never match `usbip2_filter.inf`, are never modified or restarted, and remain unaffected even if `usbip2_filter` or `usbip2_vhci_flt` fails to load (e.g., if test signing is disabled).

## Installation & Packaging

- **Host package:** Packaged inside `drivers/ude/usbip2_ude.inf` alongside `usbip2_ude.sys` using driver package isolation (`DefaultDestDir = 13`).
- **OS target:** `NT$ARCH$.10.0...18362` (Windows 10 version 1903+, required for declarative `AddFilter`).
- **Filter registration:** `[ude_Device.NT.Filters]` adds `AddFilter = usbip2_vhci_flt,,usbip2_vhci_flt_Filter_Inst` (`FilterPosition = Upper`) on `ROOT\USBIP_WIN2\UDE`.
- **Service settings:** `ServiceType = 1` (`SERVICE_KERNEL_DRIVER`), `StartType = 3` (`SERVICE_DEMAND_START`), `ErrorControl = 1` (`SERVICE_ERROR_NORMAL`).
- **Downstream matching:** `drivers/ude_filter/usbip2_filter.inf` targets `USB\ROOT_HUB30&USBIP_WIN2` as an Extension INF extending inbox `usbhub3.inf` (`ErrorControl = 1`).

## Architecture & Device Stacks

The driver creates two FiDO roles (`enum class fido_role { vhci, hub_pdo }`) stored in `filter_ext`:

### 1. Host Controller Stack (`fido_role::vhci`)

PnP invokes `add_device()` on `ROOT\USBIP_WIN2\UDE`, attaching a `vhci` upper FiDO above the WDF/UDE FDO:

```text
  \Driver\usbip2_vhci_flt   (upper FiDO, role = fido_role::vhci)
  \Driver\usbip2_ude        (FDO + UCX01000 / UDECX)
  \Driver\PnpManager        (PDO: ROOT\USBIP_WIN2\UDE)
```

When `IRP_MJ_PNP` / `IRP_MN_QUERY_DEVICE_RELATIONS` (`BusRelations`) completes synchronously down the stack:

1. `query_bus_relations` inspects each child PDO returned by `ucx01000` via `get_attach_state()`.
2. If the PDO stack is `attach_state::bare`, `create_fido(drvobj, pdo, fido_role::hub_pdo)` attaches a `hub_pdo` lower FiDO above the raw PDO.
3. If `create_fido` fails, the PDO reference is dropped (`ObDereferenceObject(pdo)`) and omitted from `r.Objects` (`r.Count` compacted) so an unfiltered virtual root hub PDO cannot bypass `usbip2_filter` policy (fail-closed).
4. `attach_state::attached` PDOs are kept as-is; `attach_state::other_attached` PDOs are logged and omitted fail-closed so an unfiltered stack cannot expose an unbranded `USB\ROOT_HUB30` PDO.

### 2. Virtual Root Hub Stack (`fido_role::hub_pdo`)

Because `create_fido` attaches during `BusRelations` before PnP queries the child PDO's hardware IDs, the `hub_pdo` FiDO sits below `USBHUB3` and `usbip2_filter`:

```text
  \Driver\usbip2_filter     (upper FiDO, matched on USB\ROOT_HUB30&USBIP_WIN2)
  \Driver\USBHUB3           (FDO for virtual root hub)
  \Driver\usbip2_vhci_flt   (lower FiDO, role = fido_role::hub_pdo)
  \Driver\usbip2_ude        (virtual root hub PDO created by ucx01000)
```

When `IRP_MJ_PNP` / `IRP_MN_QUERY_ID` (`BusQueryHardwareIDs`) succeeds down the stack:

1. `prepend_hardware_id` checks the returned `REG_MULTI_SZ` buffer via `should_prepend_hwid` (single bounded pass capped at `4096` `wchar_t`, verifying null termination with `RtlStringCchLengthW`):
   - Returns `false` immediately if `USB\ROOT_HUB30&USBIP_WIN2` is already present.
   - Otherwise requires `USB\ROOT_HUB30` to be present and returns `orig_cch`.
2. Allocates a new `PagedPool` buffer containing `USB\ROOT_HUB30&USBIP_WIN2\0` followed by the original `REG_MULTI_SZ` list, frees the original buffer via `pool_ptr<wchar_t>`, and updates `irp.IoStatus.Information`.
3. On malformed/unterminated `BusQueryHardwareIDs` (`STATUS_DATA_ERROR`) or allocation failure (`STATUS_INSUFFICIENT_RESOURCES`), frees the original buffer and fails the IRP (`IoStatus.Information = 0`) rather than exposing the unbranded `USB\ROOT_HUB30` ID.

## Key Design Decisions

- **WDM instead of KMDF:** KMDF does not support bus filter drivers—there is no WDF API to attach a KMDF FiDO onto bare child PDOs reported in `BusRelations`, nor can raw WDM FiDOs share a KMDF `DRIVER_OBJECT`. Additionally, an INF-configured upper filter on the root hub PDO would already attach after `BusQueryHardwareIDs` has been queried.
- **Separate tiny driver vs. folding into `usbip2_filter.sys`:** Keeps `usbip2_ude.inf` (the OOB base driver package for `ROOT\USBIP_WIN2\UDE`) self-contained without pulling all of `usbip2_filter` into its HLK / DVL / CodeQL surface, and keeps `usbip2_filter.inf` as a pure Extension INF for the virtual root hub.
- **Pass-through IRPs without completion routines:** `dispatch_passthrough` acquires `IO_REMOVE_LOCK` (`remove_lock_guard`) and forwards non-PnP IRPs via `libdrv::ForwardIrp` with no completion routine. `usbip2_ude` holds long-lived `IRP_MJ_READ` and async `PLUGIN_HARDWARE` requests pending indefinitely; holding `remove_lock` across a completion routine would deadlock `IoReleaseRemoveLockAndWait` during `IRP_MN_REMOVE_DEVICE`.
- **Clean removal & failure isolation:** `hub_pdo` acquires its parent `vhci` FiDO's `remove_lock` and links into `parent->children`. On every successful `BusRelations` query (including null/empty results), `bus_present` is updated for all tracked children. On `IRP_MN_REMOVE_DEVICE`, `hub_pdo` performs a soft remove (clearing `removing`, keeping `remove_lock` live and the FiDO attached) while its PDO remains present on the bus and the parent is not removing; on hard remove (`vhci`, missing PDO, surprise removal, or parent removing), `remove_device` calls `lck.release_and_wait()`, forwards the IRP, and calls `destroy_fido` (`IoDetachDevice` + unlink + release parent `remove_lock` + `IoDeleteDevice`). Because the service uses `ErrorControl = 1` on `ROOT\USBIP_WIN2\UDE` only, a load failure only affects the virtual VHCI stack while keeping physical USB hubs and USB boot disks operational.
