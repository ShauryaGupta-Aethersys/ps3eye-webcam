// Camera settings stored in HKLM\SOFTWARE\PS3EyeCam (the camera source runs inside the Windows
// Frame Server service, which cannot see per-user settings). The installer makes this key writable
// by ordinary users so `ps3eyecam set ...` works without elevation.
#pragma once
#include <windows.h>

#include <initguid.h>

#include "ps3eye_device.h"

// {7E97FCE4-0F92-4D49-89FC-6DDCA7901111}
DEFINE_GUID(CLSID_PS3EyeCamSource, 0x7e97fce4, 0x0f92, 0x4d49, 0x89, 0xfc, 0x6d, 0xdc, 0xa7, 0x90, 0x11, 0x11);

namespace ps3eye {

constexpr wchar_t kConfigKey[] = L"SOFTWARE\\PS3EyeCam";
constexpr wchar_t kCameraName[] = L"PS3 Eye Camera";
constexpr wchar_t kClsidString[] = L"{7E97FCE4-0F92-4D49-89FC-6DDCA7901111}";

struct ControlInfo {
    const wchar_t* name;
    int min, max;
    const wchar_t* help;
};
extern const ControlInfo kControlInfo[];
extern const size_t kControlCount;

Controls LoadControls();
bool GetControl(const Controls& c, const wchar_t* name, int* value);
bool SetControl(Controls& c, const wchar_t* name, int value);
LSTATUS SaveControl(const wchar_t* name, int value);
LSTATUS ResetControls();

}  // namespace ps3eye
