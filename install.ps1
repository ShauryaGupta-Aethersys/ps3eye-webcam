# One-step installer for the PS3 Eye virtual camera. Double-click install.cmd, or run:
#   powershell -ExecutionPolicy Bypass -File install.ps1
#
# 1. Binds the PS3 Eye to WinUSB if it isn't already (what Zadig does), using libwdi's wdi-simple.
#    That creates a fresh self-signed certificate on this machine, signs the driver package with it,
#    trusts it, and deletes the private key.
# 2. Unregisters the old "PS3 Eye Universal" DirectShow filter if present, so it stops competing
#    for the camera.
# 3. Restarts Frame Server (so an updated DLL loads) and registers "PS3 Eye Camera".
param([switch]$NoPause)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path

# Re-launch elevated if needed.
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    $p = Start-Process powershell.exe -Verb RunAs -Wait -PassThru -ArgumentList @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$($MyInvocation.MyCommand.Path)`"")
    exit $p.ExitCode
}

Start-Transcript -Path (Join-Path $here 'install.log') -Force | Out-Null
$exit = 0
try {
    # Files extracted from a downloaded zip carry a "from the internet" mark; clear it on our own files.
    Get-ChildItem $here -Recurse -File | Unblock-File -ErrorAction SilentlyContinue

    if ([Environment]::OSVersion.Version.Build -lt 22000) {
        throw 'Windows 11 is required (virtual cameras need build 22000 or later).'
    }

    # --- 1. WinUSB binding ------------------------------------------------------------------------
    # The PS3 Eye is a composite device: interface 0 is video (vendor class), interfaces 1-2 are its
    # 4-microphone array (USB Audio). Bind WinUSB to the video interface only (MI_00) and leave the
    # composite parent on Windows' usbccgp, so the microphone keeps working through usbaudio.
    # A whole-device binding (old PS3 Eye driver, Zadig on the whole device, libusbK...) hides the
    # microphone, so its driver package is removed first.
    $service = { param($id) (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_Service).Data }
    $infOf = { param($id) (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_DriverInfPath).Data }
    # NB: callers wrap results in @(): a single CimInstance has no usable .Count.
    $find = { param($pattern) @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
                                Where-Object { $_.InstanceId -like $pattern }) }
    $waitFor = {
        param([scriptblock]$cond, [int]$seconds = 20)
        $deadline = (Get-Date).AddSeconds($seconds)
        while (-not (& $cond) -and (Get-Date) -lt $deadline) { Start-Sleep -Milliseconds 500 }
        & $cond
    }
    $wdi = {
        param([string[]]$extra)
        $pkgDir = Join-Path $env:TEMP "ps3eye-winusb-$([guid]::NewGuid().ToString('N'))"
        & (Join-Path $here 'bin\wdi-simple.exe') --vid 0x1415 --pid 0x2000 --type 0 @extra `
            --name 'PS3 Eye Camera (WinUSB)' --manufacturer 'OmniVision' --inf ps3eye_winusb.inf `
            --dest $pkgDir --timeout 60000 --log 2
        $code = $LASTEXITCODE
        Remove-Item $pkgDir -Recurse -Force -ErrorAction SilentlyContinue
        $code
    }

    $parents = @(& $find 'USB\VID_1415&PID_2000\*')
    if ($parents.Count -eq 0) {
        throw 'No PS3 Eye found. Plug it in (directly, or into a powered hub) and run this again.'
    }
    if ($parents.Count -gt 1) { Write-Host 'Note: more than one PS3 Eye is attached; the camera uses the first.' }

    foreach ($parent in $parents) {
        $pid_ = $parent.InstanceId
        $svc = & $service $pid_
        if ($svc -ne 'usbccgp') {
            $inf = & $infOf $pid_
            if ($inf -like 'oem*.inf') {
                Write-Host "Removing the whole-device driver ($svc, $inf) so the microphone can use Windows' audio driver..."
                pnputil /delete-driver $inf /uninstall | Out-Null
                [void](& $waitFor { (& $service $pid_) -eq 'usbccgp' })
            }
        }

        if ((& $service $pid_) -eq 'usbccgp') {
            $video = { & $find 'USB\VID_1415&PID_2000&MI_00\*' }
            if (-not (& $waitFor { @(& $video).Count -gt 0 })) { throw 'The camera''s video interface did not appear.' }
            $vid = @(& $video)[0].InstanceId
            if ((& $service $vid) -eq 'WinUSB') {
                Write-Host 'Video interface already uses WinUSB.'
            } else {
                Write-Host "Binding the video interface to WinUSB (current driver: $(& $service $vid))..."
                $code = & $wdi @('--iid', '0')
                if (-not (& $waitFor { (& $service $vid) -eq 'WinUSB' })) {
                    throw "Binding WinUSB failed (wdi-simple exit $code, driver now: '$(& $service $vid)')."
                }
                Write-Host 'Video interface is now on WinUSB; the microphone stays on Windows'' audio driver.'
            }
        } elseif ((& $service $pid_) -ne 'WinUSB') {
            # Windows didn't fall back to the composite driver: bind the whole device instead (no microphone).
            Write-Host "Binding the whole device to WinUSB (current driver: $(& $service $pid_))..."
            $code = & $wdi @()
            if (-not (& $waitFor { (& $service $pid_) -eq 'WinUSB' })) {
                throw "Binding WinUSB failed (wdi-simple exit $code, driver now: '$(& $service $pid_)')."
            }
            Write-Host 'PS3 Eye is on WinUSB (whole device; its microphone is not available).'
        }
    }

    # --- 2. Old DirectShow filter -----------------------------------------------------------------
    $filters = @(
        @{ Dll = "$env:ProgramFiles\PS3 Eye Universal Driver\PS3EyeSourceFilter64.dll"; RegSvr = "$env:SystemRoot\System32\regsvr32.exe"; Hive = 'HKLM:\SOFTWARE\Classes' },
        @{ Dll = "${env:ProgramFiles(x86)}\PS3 Eye Universal Driver\PS3EyeSourceFilter.dll"; RegSvr = "$env:SystemRoot\SysWOW64\regsvr32.exe"; Hive = 'HKLM:\SOFTWARE\WOW6432Node\Classes' }
    )
    $removedOld = $false
    foreach ($f in $filters) {
        if (Test-Path $f.Dll) {
            Start-Process -FilePath $f.RegSvr -ArgumentList '/u', '/s', "`"$($f.Dll)`"" -Wait
        }
        foreach ($k in "$($f.Hive)\CLSID\{860BB310-5D01-11D0-BD3B-00A0C911CE86}\Instance\PS3 Eye Universal",
                       "$($f.Hive)\CLSID\{860BB310-5D01-11D0-BD3B-00A0C911CE86}\Instance\{B9ACDAE7-CEE5-4394-B10D-38EDB00CDB54}",
                       "$($f.Hive)\CLSID\{B9ACDAE7-CEE5-4394-B10D-38EDB00CDB54}") {
            if (Test-Path -LiteralPath $k) { Remove-Item -LiteralPath $k -Recurse -Force; $removedOld = $true }
        }
    }
    if ($removedOld) { Write-Host 'Unregistered the old "PS3 Eye Universal" DirectShow filter.' }

    # --- 3. Virtual camera ------------------------------------------------------------------------
    # Frame Server keeps the camera source DLL loaded; restart it so an update takes effect.
    # (This briefly interrupts any app that is using a camera right now.)
    Restart-Service -Name FrameServer -Force -ErrorAction SilentlyContinue

    $tool = Join-Path $here 'bin\ps3eyecam.exe'
    & $tool install
    if ($LASTEXITCODE -ne 0) { throw "ps3eyecam install failed ($LASTEXITCODE)" }
    & $tool list
    Write-Host "`nDone. Pick ""PS3 Eye Camera"" in any camera app."
}
catch {
    Write-Host "`nINSTALL FAILED: $($_.Exception.Message)" -ForegroundColor Red
    $exit = 1
}
finally {
    Stop-Transcript | Out-Null
}
if (-not $NoPause) { Read-Host 'Press Enter to close' | Out-Null }
exit $exit
