Do code review for session/user based device isolation.
Pay attention to persistent devices that attach during driver loading.
Check how it behaves during automatic reattaches (f.e. when tcp/ip connection is lost).
In all cases the device/volumes isolation must be preserved. If this is not possible, an access to device/volumes must be denied.
Check if isolation=none, there are no any restrictions to device/volumes access (default behavior prior isolation implementation).
See https://github.com/vadimgrn/usbip-win2/wiki/How-automatic-reattachment-works
