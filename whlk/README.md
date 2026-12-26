The goal is to certify drivers for Windows 10 Build 1903 and later.
The following steps should be performed for each of these platforms (Windows 11 24H2 is used as an example):
  - Windows 10, Build 1903, 2004
  - Windows 11, Version 21H2, 22H2, 24H2
    - Certifying 23H2 is [optional](https://techcommunity.microsoft.com/blog/windowshardwarecertification/windows-hardware-compatibility-program-guidance-for-windows-11-version-23h2/3938433)
    - HLK for 23H2 detects a 23H2 test system as 22H2; simply skip this version

- **Set up a VHLK test server**
  - See [VHLK Getting Started Guide](https://learn.microsoft.com/en-us/windows-hardware/test/hlk/getstarted/getstarted-vhlk)
  - Install [Virtual HLK (VHLK) for Windows 11, version 24H2](https://go.microsoft.com/fwlink/p/?linkid=2196270&clcid=0x409&culture=en-us&country=us)
  - Update [Windows Hardware Lab Kit Filters](https://learn.microsoft.com/en-us/windows-hardware/test/hlk/user/windows-hardware-lab-kit-filters)
  - If network file copying between the controller and client is slow, apply these settings:
    - ![hyperv-network-adapter](jpg/hyperv-network-adapter.jpg)
    - ![vm_settings](jpg/vm_settings.png)
    - ![wifi](jpg/wifi.jpg)
  - See also [Poor Network Performance on Hyper-V VMs in Windows Server 2019](https://woshub.com/poor-network-performance-hyper-windows-server/)
  - How to enable Hyper-V on Windows Home:
    - [Hyper-V.bat](Hyper-V.bat)

- **Set up a dedicated Windows PC as a test system**
  - [Windows HLK Prerequisites](https://learn.microsoft.com/en-us/windows-hardware/test/hlk/getstarted/windows-hlk-prerequisites)
  - Install [Windows 11, version 24H2](https://my.visualstudio.com/downloads) on a dedicated physical machine (the test system)
  - Enable **test signing mode**:
    - Run as Administrator: `bcdedit /set testsigning on`
    - Reboot the PC
  - Install the **Release** build
  - Disconnect all drives except the system drive (`C:\`) to reduce virus scanning time during the "Detect Malicious Software" test

- **Continue from** [Step 2 Install Client on the test system(s)](https://learn.microsoft.com/en-us/windows-hardware/test/hlk/getstarted/step-2--install-client-on-the-test-system-s-)
  - See also [VHLK Connecting Desktop Clients](https://learn.microsoft.com/en-us/windows-hardware/test/hlk/getstarted/vhlk-desktop-devices)
- [Select target to test](https://learn.microsoft.com/en-us/windows-hardware/test/hlk/getstarted/step-5--select-target-to-test) - select **"USBip 3.X Emulated Host Controller"** in Device Manager
- Load the Windows Hardware Compatibility playlist:
  - Download the [playlist](https://learn.microsoft.com/en-us/windows-hardware/test/hlk/#download-windows-hardware-compatibility-playlist) and extract it on the test controller
  - In HLK Studio, select the "Tests" tab and click "Load playlist"
  - Select "HLK Version 24H2 CompatPlaylist x64 ARM64.xml"
- Prepare data for the **"Static Tools Logo Test"**:
  - Read the instructions in [codeql.txt](codeql.txt)
  - When you are ready to test your drivers using the Windows Hardware Lab Kit, copy all three driver verification logs (`drivers\ude\usbip2_ude.DVL.XML`, `drivers\ude_filter\usbip2_filter.DVL.XML`, and `drivers\vhci_filter\usbip2_vhci_flt.DVL.XML`) to the `%systemdrive%\DVL` directory on the test computer. Delete the contents of that directory on the test computer before copying the new driver verification logs.
  - See also [CodeQL and the Static Tools Logo Test](https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/static-tools-and-codeql)
  - See also [How to Create a Driver Verification Log](https://learn.microsoft.com/en-us/windows-hardware/drivers/develop/creating-a-driver-verification-log)
- Run all tests and [create a submission package](https://learn.microsoft.com/en-us/windows-hardware/test/hlk/getstarted/step-8-create-a-submission-package) for the tested platform


**Windows 11 24H2** (test controller and client) has a known issue: **"Network path not found, error 0x80070035"** when trying to access network shares on other computers. To fix this (or run [fix_shares.bat](fix_shares.bat)):
- **Allow Insecure Guest Logins in Registry**
```
reg add HKLM\SYSTEM\CurrentControlSet\Services\LanmanWorkstation\Parameters\ /f /v RequireSecuritySignature /t REG_DWORD /d 0
reg add HKLM\SOFTWARE\Policies\Microsoft\Windows\LanmanWorkstation /f /v AllowInsecureGuestAuth /t REG_DWORD /d 1
reg add HKLM\SOFTWARE\WOW6432Node\Policies\Microsoft\Windows\LanmanWorkstation /f /v AllowInsecureGuestAuth /t REG_DWORD /d 1
```
- See [FIX: Windows 11 24H2 Cannot Access Network Shares (0x80070035)](https://www.wintips.org/fix-windows-11-24h2-cannot-access-network-shares-0x80070035/)


If credentials are required to access the test controller, enter username `HLKADMINUSER` and default password `Testpassword,1`.
