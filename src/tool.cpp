// ps3eyecam.exe: install/remove the PS3 Eye virtual camera, test capture, and change settings.
#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mfvirtualcamera.h>
#include <sddl.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "config.h"
#include "convert.h"
#include "ps3eye_device.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mfsensorgroup.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

using Microsoft::WRL::ComPtr;
using namespace ps3eye;

namespace {

constexpr wchar_t kDllName[] = L"ps3eyecam_source.dll";
constexpr wchar_t kExeName[] = L"ps3eyecam.exe";

std::wstring ErrorText(HRESULT hr) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, hr, 0, reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    std::wstring s = msg ? msg : L"";
    LocalFree(msg);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r')) s.pop_back();
    wchar_t code[16];
    swprintf_s(code, L"0x%08X", static_cast<unsigned>(hr));
    return s.empty() ? code : s + L" (" + code + L")";
}

int Fail(const wchar_t* what, HRESULT hr) {
    fwprintf(stderr, L"%s failed: %s\n", what, ErrorText(hr).c_str());
    return 1;
}

std::wstring ExeDir() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s = path;
    return s.substr(0, s.find_last_of(L'\\'));
}

std::wstring InstallDir() {
    wchar_t* pf = nullptr;
    SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &pf);
    std::wstring s = std::wstring(pf) + L"\\PS3EyeCam";
    CoTaskMemFree(pf);
    return s;
}

bool IsElevated() {
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof(sid);
    BOOL member = FALSE;
    CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid, &size);
    CheckTokenMembership(nullptr, sid, &member);
    return member != FALSE;
}

HRESULT SavePng(const wchar_t* path, const uint8_t* bgra, uint32_t w, uint32_t h) {
    ComPtr<IWICImagingFactory> f;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (SUCCEEDED(hr)) hr = f->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path, GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr)) hr = frame->WritePixels(h, w * 4, w * h * 4, const_cast<BYTE*>(bgra));
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    return hr;
}

void NV12ToBGRA(const uint8_t* y, int yPitch, const uint8_t* uv, int uvPitch, uint32_t w, uint32_t h, uint8_t* out) {
    auto clamp = [](int v) { return static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v); };
    for (uint32_t j = 0; j < h; j++)
        for (uint32_t i = 0; i < w; i++) {
            int Y = (y[j * yPitch + i] - 16) * 298;
            int U = uv[(j / 2) * uvPitch + (i & ~1u)] - 128;
            int V = uv[(j / 2) * uvPitch + (i & ~1u) + 1] - 128;
            uint8_t* d = out + (static_cast<size_t>(j) * w + i) * 4;
            d[0] = clamp((Y + 516 * U + 128) >> 8);
            d[1] = clamp((Y - 100 * U - 208 * V + 128) >> 8);
            d[2] = clamp((Y + 409 * V + 128) >> 8);
            d[3] = 255;
        }
}

// ---- commands ----------------------------------------------------------------------------------

int CmdList() {
    auto devices = Device::Enumerate();
    wprintf(L"%zu PS3 Eye camera(s) on WinUSB\n", devices.size());
    for (auto& d : devices) wprintf(L"  %s\n", d.c_str());
    return 0;
}

int CmdTest(uint32_t w, uint32_t h, uint32_t fps, int seconds) {
    Device dev;
    HRESULT hr = dev.OpenFirst();
    if (FAILED(hr)) {
        if (hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) || hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION))
            fwprintf(stderr, L"The camera is in use by another app.\n");
        return Fail(L"Opening the camera", hr);
    }

    BayerConverter conv;
    std::vector<uint8_t> last(static_cast<size_t>(w) * h);
    std::vector<uint8_t> nv12(static_cast<size_t>(w) * h * 3 / 2);
    double convMs = 0;
    uint64_t converted = 0;
    SRWLOCK lock = SRWLOCK_INIT;

    hr = dev.Start(w, h, fps, LoadControls(), [&](const uint8_t* bayer, uint32_t fw, uint32_t fh) {
        auto t0 = std::chrono::steady_clock::now();
        conv.ToNV12(bayer, fw, fh, nv12.data(), fw, nv12.data() + fw * fh, fw);
        convMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        converted++;
        AcquireSRWLockExclusive(&lock);
        memcpy(last.data(), bayer, last.size());
        ReleaseSRWLockExclusive(&lock);
    });
    if (FAILED(hr)) return Fail(L"Starting the stream", hr);
    wprintf(L"Sensor ID 0x%04X, streaming %ux%u at %u fps for %d s...\n", dev.SensorId(), w, h, dev.Fps(), seconds);

    // Skip the first second (auto exposure settling), then measure.
    Sleep(1000);
    uint64_t f0 = dev.FramesCompleted(), d0 = dev.FramesDiscarded();
    auto t0 = std::chrono::steady_clock::now();
    Sleep(seconds * 1000);
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    uint64_t frames = dev.FramesCompleted() - f0, dropped = dev.FramesDiscarded() - d0;
    bool failed = dev.HasFailed();
    dev.Stop();

    wprintf(L"Frames: %llu good, %llu discarded -> %.1f fps; NV12 conversion %.2f ms/frame\n", frames, dropped,
            frames / secs, converted ? convMs / converted : 0.0);
    if (failed) fwprintf(stderr, L"The USB stream reported errors.\n");
    if (!frames) return 1;

    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
    conv.ToBGRA(last.data(), w, h, bgra.data(), w * 4);
    std::wstring png = L"ps3eye_test.png";
    hr = SavePng(png.c_str(), bgra.data(), w, h);
    if (FAILED(hr)) return Fail(L"Saving the snapshot", hr);
    wprintf(L"Saved %s\n", png.c_str());
    return 0;
}

HRESULT FindVirtualCamera(IMFActivate** out, std::wstring* symlink) {
    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 1);
    if (FAILED(hr)) return hr;
    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    hr = MFEnumDeviceSources(attrs.Get(), &devices, &count);
    if (FAILED(hr)) return hr;
    hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    for (UINT32 i = 0; i < count; i++) {
        wchar_t* name = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len))) {
            // Windows shows it as "PS3 Eye Camera (Windows Virtual Camera)".
            if (hr != S_OK && wcsncmp(name, kCameraName, wcslen(kCameraName)) == 0) {
                *out = devices[i];
                (*out)->AddRef();
                wchar_t* link = nullptr;
                if (symlink && SUCCEEDED(devices[i]->GetAllocatedString(
                                   MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len))) {
                    *symlink = link;
                    CoTaskMemFree(link);
                }
                hr = S_OK;
            }
            CoTaskMemFree(name);
        }
        devices[i]->Release();
    }
    CoTaskMemFree(devices);
    return hr;
}

int ReadFromSource(IMFActivate* act, uint32_t w, uint32_t h, uint32_t fps, int seconds, const wchar_t* png);

int CmdMfTest(uint32_t w, uint32_t h, uint32_t fps, int seconds) {
    ComPtr<IMFActivate> act;
    std::wstring link;
    HRESULT hr = FindVirtualCamera(&act, &link);
    if (FAILED(hr)) return Fail(L"Finding \"PS3 Eye Camera\" in Media Foundation", hr);
    wprintf(L"Found %s\n  %s\n", kCameraName, link.c_str());
    return ReadFromSource(act.Get(), w, h, fps, seconds, L"ps3eye_mftest.png");
}

// Loads the camera source DLL next to this exe in-process, without Frame Server or registration.
int CmdDllTest(uint32_t w, uint32_t h, uint32_t fps, int seconds) {
    std::wstring dll = ExeDir() + L"\\" + kDllName;
    HMODULE m = LoadLibraryW(dll.c_str());
    if (!m) return Fail(L"Loading the camera source DLL", HRESULT_FROM_WIN32(GetLastError()));
    auto getClass = reinterpret_cast<HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*)>(
        GetProcAddress(m, "DllGetClassObject"));
    ComPtr<IClassFactory> factory;
    HRESULT hr = getClass(CLSID_PS3EyeCamSource, IID_PPV_ARGS(&factory));
    ComPtr<IMFActivate> act;
    if (SUCCEEDED(hr)) hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&act));
    if (FAILED(hr)) return Fail(L"Creating the camera source", hr);
    int rc = ReadFromSource(act.Get(), w, h, fps, seconds, L"ps3eye_dlltest.png");
    act->ShutdownObject();
    return rc;
}

int ReadFromSource(IMFActivate* act, uint32_t w, uint32_t h, uint32_t fps, int seconds, const wchar_t* png) {
    ComPtr<IMFMediaSource> source;
    HRESULT hr = act->ActivateObject(IID_PPV_ARGS(&source));
    if (FAILED(hr)) return Fail(L"Activating the camera", hr);

    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromMediaSource(source.Get(), nullptr, &reader);
    if (FAILED(hr)) return Fail(L"Creating a source reader", hr);

    ComPtr<IMFMediaType> chosen;
    wprintf(L"Formats:\n");
    for (DWORD i = 0;; i++) {
        ComPtr<IMFMediaType> mt;
        if (FAILED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &mt))) break;
        UINT32 tw, th, num, den;
        MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &tw, &th);
        MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &num, &den);
        GUID sub{};
        mt->GetGUID(MF_MT_SUBTYPE, &sub);
        wprintf(L"  %ux%u @ %u fps %s\n", tw, th, num / den, sub == MFVideoFormat_NV12 ? L"NV12" : L"?");
        if (tw == w && th == h && num / den == fps) chosen = mt;
    }
    if (!chosen) {
        fwprintf(stderr, L"%ux%u @ %u fps is not offered.\n", w, h, fps);
        return 1;
    }
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, chosen.Get());
    if (FAILED(hr)) return Fail(L"Selecting the format", hr);

    wprintf(L"Reading %ux%u @ %u fps for %d s...\n", w, h, fps, seconds);
    ComPtr<IMFSample> lastSample;
    uint64_t frames = 0;
    LONGLONG firstTs = -1, lastTs = 0;
    auto start = std::chrono::steady_clock::now();
    auto measureFrom = start + std::chrono::seconds(1);
    uint64_t measured = 0;
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(seconds + 1)) {
        DWORD stream, flags;
        LONGLONG ts;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &stream, &flags, &ts, &sample);
        if (FAILED(hr)) return Fail(L"Reading a frame", hr);
        if (flags & MF_SOURCE_READERF_ERROR) return Fail(L"Reading a frame", E_FAIL);
        if (!sample) continue;
        frames++;
        if (std::chrono::steady_clock::now() >= measureFrom) {
            if (firstTs < 0) firstTs = ts;
            lastTs = ts;
            measured++;
        }
        lastSample = sample;
    }
    double span = (lastTs - firstTs) / 1e7;
    wprintf(L"Frames: %llu total; %.1f fps by sample timestamps\n", frames,
            measured > 1 && span > 0 ? (measured - 1) / span : 0.0);
    source->Shutdown();
    if (!lastSample) return 1;

    ComPtr<IMFMediaBuffer> buf;
    lastSample->ConvertToContiguousBuffer(&buf);
    BYTE* data = nullptr;
    DWORD len = 0;
    buf->Lock(&data, nullptr, &len);
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
    if (len >= w * h * 3 / 2) NV12ToBGRA(data, w, data + w * h, w, w, h, bgra.data());
    buf->Unlock();
    hr = SavePng(png, bgra.data(), w, h);
    if (FAILED(hr)) return Fail(L"Saving the snapshot", hr);
    wprintf(L"Saved %s\n", png);
    return 0;
}

HRESULT CallDll(const std::wstring& dll, const char* fn) {
    HMODULE m = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) return HRESULT_FROM_WIN32(GetLastError());
    auto f = reinterpret_cast<HRESULT(STDAPICALLTYPE*)()>(GetProcAddress(m, fn));
    HRESULT hr = f ? f() : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    FreeLibrary(m);
    return hr;
}

// Replace a file that may be loaded by the Frame Server service: move the old one aside first.
HRESULT InstallFile(const std::wstring& from, const std::wstring& to) {
    if (GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring old = to + L"." + std::to_wstring(GetTickCount64()) + L".old";
        if (!DeleteFileW(to.c_str())) {
            if (!MoveFileExW(to.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING))
                return HRESULT_FROM_WIN32(GetLastError());
            MoveFileExW(old.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
    }
    return CopyFileW(from.c_str(), to.c_str(), FALSE) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

HRESULT CreateVirtualCamera(IMFVirtualCamera** cam) {
    return MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_System,
                                 MFVirtualCameraAccess_AllUsers, kCameraName, kClsidString, nullptr, 0, cam);
}

int CmdInstall() {
    if (!IsElevated()) {
        fwprintf(stderr, L"Run this from an elevated (Administrator) prompt.\n");
        return 1;
    }
    std::wstring dir = InstallDir();
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring dll = dir + L"\\" + kDllName;
    HRESULT hr = InstallFile(ExeDir() + L"\\" + kDllName, dll);
    if (FAILED(hr)) return Fail(L"Copying the camera source DLL", hr);
    hr = InstallFile(ExeDir() + L"\\" + kExeName, dir + L"\\" + kExeName);
    if (FAILED(hr)) return Fail(L"Copying ps3eyecam.exe", hr);
    wprintf(L"Installed files to %s\n", dir.c_str());

    hr = CallDll(dll, "DllRegisterServer");
    if (FAILED(hr)) return Fail(L"Registering the camera source", hr);

    // Settings key: Frame Server (LOCAL SERVICE) reads it, ordinary users may change it.
    HKEY key;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kConfigKey, 0, nullptr, 0, WRITE_DAC | KEY_WOW64_64KEY, nullptr, &key,
                        nullptr) == ERROR_SUCCESS) {
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;CI;KA;;;SY)(A;CI;KA;;;BA)(A;CI;KR;;;WD)(A;CI;KRKW;;;BU)", SDDL_REVISION_1, &sd, nullptr)) {
            RegSetKeySecurity(key, DACL_SECURITY_INFORMATION, sd);
            LocalFree(sd);
        }
        RegCloseKey(key);
    }

    // Log folder for the camera source (%ProgramData%\PS3EyeCam), writable by Frame Server and users.
    {
        wchar_t logDir[MAX_PATH];
        ExpandEnvironmentStringsW(L"%ProgramData%\\PS3EyeCam", logDir, MAX_PATH);
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1301bf;;;LS)(A;OICI;0x1301bf;;;BU)", SDDL_REVISION_1,
                &sd, nullptr)) {
            SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
            if (!CreateDirectoryW(logDir, &sa)) SetFileSecurityW(logDir, DACL_SECURITY_INFORMATION, sd);
            LocalFree(sd);
        }
    }

    ComPtr<IMFVirtualCamera> cam;
    hr = CreateVirtualCamera(&cam);
    if (FAILED(hr)) return Fail(L"Creating the virtual camera", hr);
    hr = cam->Start(nullptr);
    if (FAILED(hr)) return Fail(L"Starting the virtual camera", hr);
    wprintf(L"\"%s\" is installed. It stays registered across reboots until you run `ps3eyecam uninstall`.\n",
            kCameraName);
    return 0;
}

int CmdUninstall() {
    if (!IsElevated()) {
        fwprintf(stderr, L"Run this from an elevated (Administrator) prompt.\n");
        return 1;
    }
    ComPtr<IMFVirtualCamera> cam;
    HRESULT hr = CreateVirtualCamera(&cam);
    if (SUCCEEDED(hr)) hr = cam->Remove();
    if (FAILED(hr)) Fail(L"Removing the virtual camera", hr);
    else wprintf(L"Removed \"%s\".\n", kCameraName);

    std::wstring dir = InstallDir();
    std::wstring dll = dir + L"\\" + kDllName;
    CallDll(dll, "DllUnregisterServer");
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, kConfigKey, KEY_WOW64_64KEY, 0);
    for (const wchar_t* f : {kDllName, kExeName}) {
        std::wstring p = dir + L"\\" + f;
        if (!DeleteFileW(p.c_str())) MoveFileExW(p.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    }
    if (!RemoveDirectoryW(dir.c_str())) MoveFileExW(dir.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    wprintf(L"Removed %s\n", dir.c_str());
    return 0;
}

int CmdGet() {
    Controls c = LoadControls();
    for (size_t i = 0; i < kControlCount; i++) {
        int v = 0;
        GetControl(c, kControlInfo[i].name, &v);
        wprintf(L"  %-17s %4d   (%d..%d) %s\n", kControlInfo[i].name, v, kControlInfo[i].min, kControlInfo[i].max,
                kControlInfo[i].help);
    }
    return 0;
}

int CmdSet(int argc, wchar_t** argv) {
    if (argc < 2 || argc % 2) {
        fwprintf(stderr, L"usage: ps3eyecam set <name> <value> [<name> <value> ...]\n");
        return 1;
    }
    for (int i = 0; i < argc; i += 2) {
        LSTATUS st = SaveControl(argv[i], _wtoi(argv[i + 1]));
        if (st == ERROR_INVALID_PARAMETER) {
            fwprintf(stderr, L"Unknown setting or value out of range: %s %s (see `ps3eyecam get`)\n", argv[i],
                     argv[i + 1]);
            return 1;
        }
        if (st != ERROR_SUCCESS) return Fail(L"Saving the setting", HRESULT_FROM_WIN32(st));
    }
    wprintf(L"Saved. A running stream picks this up within a second.\n");
    return 0;
}

void Usage() {
    wprintf(
        L"ps3eyecam - PS3 Eye as a Windows webcam (Media Foundation virtual camera)\n\n"
        L"  ps3eyecam install                 register \"PS3 Eye Camera\" (admin)\n"
        L"  ps3eyecam uninstall               remove it (admin)\n"
        L"  ps3eyecam get                     show settings\n"
        L"  ps3eyecam set <name> <value> ...  change settings, e.g. `set AutoGain 0 Exposure 200`\n"
        L"  ps3eyecam reset                   restore default settings\n"
        L"  ps3eyecam list                    list attached PS3 Eye cameras\n"
        L"  ps3eyecam test [w h fps] [secs]   capture straight from USB, save ps3eye_test.png\n"
        L"  ps3eyecam mftest [w h fps] [secs] capture through the installed camera, save ps3eye_mftest.png\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        Usage();
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    std::wstring cmd = argv[1];
    uint32_t w = 640, h = 480, fps = 30;
    int secs = 5;
    if (argc >= 5) {
        w = _wtoi(argv[2]);
        h = _wtoi(argv[3]);
        fps = _wtoi(argv[4]);
    }
    if (argc == 6) secs = _wtoi(argv[5]);
    if (argc == 3) secs = _wtoi(argv[2]);

    int rc;
    if (cmd == L"list") rc = CmdList();
    else if (cmd == L"test") rc = CmdTest(w, h, fps, secs);
    else if (cmd == L"mftest") rc = CmdMfTest(w, h, fps, secs);
    else if (cmd == L"dlltest") rc = CmdDllTest(w, h, fps, secs);
    else if (cmd == L"install") rc = CmdInstall();
    else if (cmd == L"uninstall") rc = CmdUninstall();
    else if (cmd == L"get") rc = CmdGet();
    else if (cmd == L"set") rc = CmdSet(argc - 2, argv + 2);
    else if (cmd == L"reset") {
        LSTATUS st = ResetControls();
        rc = st == ERROR_SUCCESS ? (wprintf(L"Settings reset.\n"), 0) : Fail(L"Reset", HRESULT_FROM_WIN32(st));
    } else {
        Usage();
        rc = 1;
    }

    MFShutdown();
    CoUninitialize();
    return rc;
}
