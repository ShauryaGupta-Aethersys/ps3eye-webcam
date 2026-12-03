# Rebuilds bin\wdi-simple.exe: libwdi's command-line WinUSB installer (the engine behind Zadig).
# install.ps1 uses it to bind the PS3 Eye to WinUSB on machines where that hasn't been done yet.
#
# libwdi is LGPL-3.0 (see COPYING-LGPL): https://github.com/pbatard/libwdi
# Built for x64 + WinUSB only. libwdi's x64 WinUSB package needs Microsoft's two redistributable
# co-installers from the Windows 8 WDK; they are taken from the PS3EyeDirectShow repo and checked
# against the hashes of the Microsoft-signed originals below.
#
# Needs: git, Visual Studio 2022 with C++ (v143) tools. Run from any folder.
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$work = Join-Path ([IO.Path]::GetTempPath()) "ps3eye-libwdi-build"
$libwdiCommit = '30df0c0'
$coinstallers = @{
    'WdfCoInstaller01011.dll' = 'F6FB39A8578F19616570D5A3DC7212C84A9DA232B30A03376BBF08F4264FEDF2'
    'winusbcoinstaller2.dll'  = '981A17EFFDDBC20377512DDAEC9F22C2B7067E17A3E2A8CCF82BB7BB7B2420B6'
}

if (Test-Path $work) { Remove-Item $work -Recurse -Force }
New-Item -ItemType Directory $work | Out-Null
git clone -q https://github.com/pbatard/libwdi.git "$work\libwdi"
git -C "$work\libwdi" checkout -q $libwdiCommit
git clone -q --depth 1 https://github.com/jkevin/PS3EyeDirectShow.git "$work\ps3eyeds"

# Stage the co-installers in the WDK layout libwdi expects: <WDK_DIR>\redist\wdf\x64\
$stage = "$work\wdk\redist\wdf\x64"
New-Item -ItemType Directory -Force $stage | Out-Null
foreach ($f in $coinstallers.Keys) {
    $src = "$work\ps3eyeds\PS3EyeInstaller\usb_driver\amd64\$f"
    if ((Get-FileHash $src).Hash -ne $coinstallers[$f]) { throw "$f does not match the Microsoft-signed original" }
    if ((Get-AuthenticodeSignature $src).Status -ne 'Valid') { throw "$f is not validly signed" }
    Copy-Item $src $stage
}

# x64 + WinUSB only
$cfg = "$work\libwdi\msvc\config.h"
$wdk = ("$work\wdk" -replace '\\', '/')
(Get-Content $cfg -Raw) `
    -replace '#define WDK_DIR "[^"]*"', "#define WDK_DIR `"$wdk`"" `
    -replace '#define LIBUSB0_DIR "[^"]*"', '// libusb0 not needed' `
    -replace '#define LIBUSBK_DIR "[^"]*"', '// libusbK not needed' `
    -replace '#define OPT_M32', '// x86 off' `
    -replace '#define OPT_ARM', '// arm64 off' | Set-Content $cfg

# libwdi's projects use the v143 toolset, i.e. VS 2022.
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -version '[17.0,18.0)' -products * `
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
if (-not $vs) { throw 'Visual Studio 2022 with C++ tools (v143) is required.' }
$msb = "$vs\MSBuild\Current\Bin\MSBuild.exe"
$root = "$work\libwdi"
Remove-Item Env:NoDefaultCurrentDirectoryInExePath -ErrorAction SilentlyContinue  # libwdi's pre-build runs a bare `embedder`
$common = '/p:Configuration=Release', "/p:SolutionDir=$root\", '/v:minimal', '/nologo'
& $msb "$root\libwdi\.msvc\installer_x64.vcxproj" /p:Platform=x64 @common
& $msb "$root\libwdi\.msvc\embedder.vcxproj" /p:Platform=Win32 @common
& $msb "$root\examples\getopt\.msvc\getopt.vcxproj" /p:Platform=x64 @common
# Generates libwdi\embedded.h (the project's later reference errors for x86/arm64 don't matter).
& $msb "$root\libwdi\.msvc\libwdi_static.vcxproj" /p:Platform=x64 /p:BuildProjectReferences=false @common
if (-not (Test-Path "$root\libwdi\embedded.h")) { throw 'embedded.h was not generated' }

$srcs = 'libwdi\libwdi.c', 'libwdi\libwdi_dlg.c', 'libwdi\logging.c', 'libwdi\pki.c', 'libwdi\tokenizer.c',
        'libwdi\vid_data.c', 'examples\wdi-simple.c' | ForEach-Object { "`"$root\$_`"" }
$cl = "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && cd /d `"$work`" && cl /nologo /O2 /MT /W1 /D_WIN32 /D_WIN64 " +
      "/DWIN32 /DNDEBUG /D_CONSOLE /D_CRT_SECURE_NO_WARNINGS /I`"$root\msvc`" /I`"$root\libwdi`" " +
      "/I`"$root\examples\getopt`" $($srcs -join ' ') /Fe:wdi-simple.exe /link `"$root\x64\Release\lib\getopt.lib`" " +
      "setupapi.lib newdev.lib ntdll.lib ole32.lib advapi32.lib shell32.lib user32.lib gdi32.lib crypt32.lib comctl32.lib"
cmd /c $cl
if ($LASTEXITCODE -ne 0) { throw 'compiling wdi-simple failed' }
Copy-Item "$work\wdi-simple.exe" (Join-Path $here '..\..\bin\wdi-simple.exe') -Force
Write-Host 'bin\wdi-simple.exe rebuilt.'
