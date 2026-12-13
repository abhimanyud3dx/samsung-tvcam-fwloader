# Samsung VG-STC TV cameras on Windows

The VG-STC2000/3000/4000/5000 Skype TV cameras contain only a
bootloader. Firmware lives in RAM and must be uploaded on every
plug-in; after that the camera re-enumerates as a normal UVC webcam
(plus microphone) and Windows' built-in camera driver takes over.

This port makes that automatic: install once, and firmware loads on
every plug-in and at boot. No manual loader runs.

## One-time setup

### 1. Bind the bootloader to WinUSB (once per camera model)

Windows has no driver for the bootloader device, so libusb cannot
talk to it until it is bound to WinUSB:

1. Plug the camera in.
2. Run [Zadig](https://zadig.akeo.ie/), enable **Options → List All
   Devices**.
3. Select **only** the bootloader device for your model:

   | Camera | Bootloader ID (bind this) | Loaded UVC ID (never bind) |
   |---|---|---|
   | VG-STC2000 | `04e8:2059` | `04e8:205a` |
   | VG-STC3000 | `04e8:205c` | unknown, check after load |
   | VG-STC4000 | `04e8:2061` | `04e8:2062` |
   | VG-STC5000 | `04e8:2065` | `04e8:2066` |

4. Choose **WinUSB** as the target driver and click
   **Install/Replace Driver**.

Do **not** replace drivers for other `04e8` devices (phones, or the
loaded UVC camera above) - that breaks them. If you already did,
uninstall that device in Device Manager with "delete driver" and
replug.

> Why Zadig instead of a signed driver package? A real driver
> package (see the `WinVgStc` UMDF driver in the VG-STC-Driver repo)
> cannot be installed on stock Windows 10/11 without Microsoft
> attestation signing. Zadig's WinUSB binding + the auto-load
> service below gives the same plug-and-play result today.

### 2. Install the auto-load service (once)

From an **Administrator** PowerShell in the release folder:

```powershell
.\install.ps1
```

This copies the loader to `C:\Program Files\VG-STC-FWLoader` and
installs the `VGSTCFWLoader` auto-start service. Uninstall with
`.\install.ps1 -Uninstall`.

Manual equivalent, from wherever you keep the files:

```bat
firmwareloader.exe --install-service
```

Keep the exe and its `firmware\` folder in place afterwards - the
service runs from that path.

## Use

Plug the camera in. Within a few seconds it should appear in
Windows Camera / Zoom / Teams as a webcam with microphone. Log:
`%ProgramData%\VG-STC-FWLoader\loader.log`.

Other modes:

```bat
firmwareloader.exe            :: load once, exit code 0=loaded 2=none found 1=failed
firmwareloader.exe --watch    :: auto-load on plug-in, foreground (Ctrl+C stops)
```

## Build from source

MSYS2 (MINGW64 shell):

```bash
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-libusb
./build-msys2.sh
```

Protocol unit tests (no camera needed, any OS):

```bash
cc -Wall -Wextra tests/test_tvcam_core.c -o test && ./test
```

## Troubleshooting

- **"cannot open … Is the bootloader bound to WinUSB?"** - step 1
  above, for the exact bootloader PID of your model.
- **Camera worked, then stopped after replug** - firmware is RAM
  only; the service reloads it. Check the log / service is running
  (`Get-Service VGSTCFWLoader`).
- **Loaded camera has no driver / Zadig was run on the loaded
  PID** - Device Manager → uninstall that device, tick "attempt to
  remove the driver", replug; Windows should bind its UVC driver.
- **VG-STC3000** - its loaded PID is not documented upstream; if
  yours enumerates under a new ID after loading, please report it
  so verification can be enabled for it.

Firmware blobs are Samsung's, extracted from TV software by the
upstream project; loader code is GPL-3.0 (see LICENSE).
