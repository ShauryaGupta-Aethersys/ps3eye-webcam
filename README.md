# ps3eye-webcam â€” PS3 Eye as a real Windows 11 webcam

A user-mode driver that makes the PlayStation Eye (USB `1415:2000`, OV534 bridge + OV7720 sensor)
show up as **"PS3 Eye Camera"** in every Windows camera app: Camera, Teams, Zoom, Discord, OBS, and
browsers. It works through Media Foundation, WinRT and DirectShow.

## How it works

```
app â”€â”€â–º Windows Frame Server (svchost) â”€â”€â–º ps3eyecam_source.dll â”€â”€WinUSBâ”€â”€â–º PS3 Eye
         (registered with MFCreateVirtualCamera)   (IMFMediaSourceEx)
```

* **No kernel driver and no test-signing.** The camera is a Windows 11 *virtual camera*
  (`MFCreateVirtualCamera`, system-wide, all users). Frame Server loads our media source DLL.
* The DLL talks to the camera directly through **WinUSB**, using the binding that Zadig/libwdi
  installed. It needs no libusb.
* The PS3 Eye is a composite USB device: interface 0 is the camera and interfaces 1â€“2 are its
  4-microphone array. Only interface 0 (`MI_00`) is bound to WinUSB, so the microphone stays on
  Windows' own USB audio driver. It shows up as *Microphone (USB Camera-B4.09.24.1)* and works while
  the camera streams.
* `src/ps3eye_device.cpp` implements the OV534/OV7720 protocol:
  * vendor control request `0x01` for bridge registers
  * SCCB to the sensor through bridge registers `0xF1`â€“`0xF6`
  * bulk-IN frames in 2048-byte UVC-style payloads, made up of a 12-byte header and raw GRBG Bayer data
* `src/convert.cpp` demosaics Bayer to NV12 (BT.601), at under 1 ms per VGA frame.
* The camera is opened only while an app streams, so the LED goes off and the USB device is free otherwise.

Formats: 640Ã—480 at 30/60/15 fps and 320Ã—240 at 30/60/100 fps, all NV12.

## Install (new machine)

1. Download **`ps3eye-webcam-<version>.zip`** from the [Releases](https://github.com/ShauryaGupta-Aethersys/ps3eye-webcam/releases/latest) page and
   extract it anywhere.
2. Plug in the PS3 Eye.
3. Double-click **`install.cmd`** and accept the admin prompt.

That's all you need: no Zadig, no Visual Studio. `install.ps1` does the following:

1. **Binds the camera's video interface to WinUSB** if it isn't already, using `bin\wdi-simple.exe`.
   If an older whole-device binding is present (the old PS3 Eye driver, Zadig run on the whole device,
   libusbK...), it is removed first, because it hides the microphone. `wdi-simple.exe` is libwdi, the
   engine inside Zadig. It generates a fresh self-signed certificate on this machine, signs the driver
   package, trusts the certificate (Root + TrustedPublisher), then deletes the private key, so the
   certificate can't sign anything else.
2. Unregisters the old "PS3 Eye Universal" DirectShow filter, if it's installed.
3. Restarts Frame Server and registers "PS3 Eye Camera".

It's safe to run again: after uninstalling or reinstalling other camera software, re-running it repairs
the setup. A log is written to `install.log`.

To remove the camera, double-click `uninstall.cmd` (or run `ps3eyecam uninstall` elevated). That
leaves the WinUSB binding in place. To hand the video interface back to Windows, run
`pnputil /enum-devices /deviceid "USB\VID_1415&PID_2000&MI_00" /drivers`, then
`pnputil /delete-driver <oemNN.inf> /uninstall`. The microphone doesn't depend on it either way.

If you had the old "PS3 Eye Universal Driver" installed, its MSI may still remove a WinUSB package
when it's uninstalled. If the camera stops working afterwards, run `install.cmd` again.

## Settings (no admin needed, applied live while streaming)

`ps3eyecam.exe` is installed to `C:\Program Files\PS3EyeCam` (run it from there, or from the
extracted zip's `bin` folder).

```powershell
ps3eyecam get
ps3eyecam set AutoGain 0 Exposure 200 Gain 10
ps3eyecam set AutoWhiteBalance 0 RedBalance 140 BlueBalance 120
ps3eyecam set FlipH 1
ps3eyecam reset
```

The settings are stored in `HKLM\SOFTWARE\PS3EyeCam`. The installer makes that key writable by Users.

## Testing / diagnostics

```powershell
ps3eyecam list                    # PS3 Eyes on WinUSB
ps3eyecam test 640 480 60 5       # straight from USB, saves ps3eye_test.png
ps3eyecam dlltest 640 480 30 5    # loads the source DLL in-process (no install needed)
ps3eyecam mftest 640 480 30 5     # through the installed camera, as apps see it
```

The source logs its lifecycle to `%ProgramData%\PS3EyeCam\source.log`. Frame Server's own events are in
Event Viewer â†’ *Microsoft-Windows-MF-FrameServer/Camera_FrameServer*.

## Build

`build.bat` (VS 2022 C++ tools and Windows SDK 10.0.22000 or later). Output goes to `bin\`.

Binaries aren't committed. In a fresh clone, run both builds before `install.cmd`:

```powershell
.\build.bat
powershell -ExecutionPolicy Bypass -File third_party\libwdi\build-wdi-simple.ps1
```

`bin\wdi-simple.exe` is rebuilt from pinned libwdi source by `third_party\libwdi\build-wdi-simple.ps1`.
It's built for x64 WinUSB only, with Microsoft's signed WDK 8 co-installers, which are hash-checked.

## Limitations

* Windows 11 only: virtual cameras need build 22000 or later.
* Uses the first PS3 Eye found; multiple cameras aren't handled.
* Camera controls don't appear in Windows Settings â†’ Cameras (`IKsControl` isn't implemented). Use `ps3eyecam set` instead.
* Starting a stream takes about 1 s while the bridge and sensor initialise.

## License

GPL-2.0-or-later. The register tables and protocol come from the Linux `gspca/ov534` driver
(USB protocol reverse engineered by Jim Paris, Antonio Ospite, Jean-FranÃ§ois Moine and others).
`bin\wdi-simple.exe` is libwdi by Pete Batard, LGPL-3.0 (`third_party\libwdi\COPYING-LGPL`).
