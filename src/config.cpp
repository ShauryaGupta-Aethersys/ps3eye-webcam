#include "config.h"

#pragma comment(lib, "advapi32.lib")

namespace ps3eye {

const ControlInfo kControlInfo[] = {
    {L"AutoGain", 0, 1, L"automatic gain + exposure"},
    {L"AutoWhiteBalance", 0, 1, L"automatic white balance"},
    {L"Gain", 0, 63, L"manual gain (AutoGain=0)"},
    {L"Exposure", 0, 255, L"manual exposure (AutoGain=0)"},
    {L"Brightness", 0, 255, L""},
    {L"Contrast", 0, 255, L""},
    {L"Hue", 0, 255, L""},
    {L"Sharpness", 0, 63, L""},
    {L"RedBalance", 0, 255, L"manual (AutoWhiteBalance=0)"},
    {L"GreenBalance", 0, 255, L"manual (AutoWhiteBalance=0)"},
    {L"BlueBalance", 0, 255, L"manual (AutoWhiteBalance=0)"},
    {L"FlipH", 0, 1, L"mirror horizontally"},
    {L"FlipV", 0, 1, L"flip vertically"},
};
const size_t kControlCount = std::size(kControlInfo);

namespace {
template <typename F>
bool Visit(Controls& c, const wchar_t* name, F&& f) {
    auto b = [&](bool& v) { int i = v; f(i); v = i != 0; };
    auto u = [&](uint8_t& v) { int i = v; f(i); v = static_cast<uint8_t>(i); };
    if (!_wcsicmp(name, L"AutoGain")) b(c.autoGain);
    else if (!_wcsicmp(name, L"AutoWhiteBalance")) b(c.autoWhiteBalance);
    else if (!_wcsicmp(name, L"Gain")) u(c.gain);
    else if (!_wcsicmp(name, L"Exposure")) u(c.exposure);
    else if (!_wcsicmp(name, L"Brightness")) u(c.brightness);
    else if (!_wcsicmp(name, L"Contrast")) u(c.contrast);
    else if (!_wcsicmp(name, L"Hue")) u(c.hue);
    else if (!_wcsicmp(name, L"Sharpness")) u(c.sharpness);
    else if (!_wcsicmp(name, L"RedBalance")) u(c.redBalance);
    else if (!_wcsicmp(name, L"GreenBalance")) u(c.greenBalance);
    else if (!_wcsicmp(name, L"BlueBalance")) u(c.blueBalance);
    else if (!_wcsicmp(name, L"FlipH")) b(c.flipH);
    else if (!_wcsicmp(name, L"FlipV")) b(c.flipV);
    else return false;
    return true;
}

const ControlInfo* Find(const wchar_t* name) {
    for (const auto& i : kControlInfo)
        if (!_wcsicmp(i.name, name)) return &i;
    return nullptr;
}
}  // namespace

bool GetControl(const Controls& c, const wchar_t* name, int* value) {
    Controls copy = c;
    return Visit(copy, name, [&](int& v) { *value = v; });
}

bool SetControl(Controls& c, const wchar_t* name, int value) {
    const ControlInfo* info = Find(name);
    if (!info || value < info->min || value > info->max) return false;
    return Visit(c, name, [&](int& v) { v = value; });
}

Controls LoadControls() {
    Controls c;
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kConfigKey, 0, KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) return c;
    for (const auto& info : kControlInfo) {
        DWORD v = 0, size = sizeof(v), type = 0;
        if (RegQueryValueExW(key, info.name, nullptr, &type, reinterpret_cast<BYTE*>(&v), &size) == ERROR_SUCCESS &&
            type == REG_DWORD)
            SetControl(c, info.name, static_cast<int>(v));
    }
    RegCloseKey(key);
    return c;
}

LSTATUS SaveControl(const wchar_t* name, int value) {
    const ControlInfo* info = Find(name);
    if (!info || value < info->min || value > info->max) return ERROR_INVALID_PARAMETER;
    HKEY key;
    LSTATUS st = RegCreateKeyExW(HKEY_LOCAL_MACHINE, kConfigKey, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr,
                                 &key, nullptr);
    if (st != ERROR_SUCCESS) return st;
    DWORD v = static_cast<DWORD>(value);
    st = RegSetValueExW(key, info->name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    RegCloseKey(key);
    return st;
}

LSTATUS ResetControls() {
    HKEY key;
    LSTATUS st = RegOpenKeyExW(HKEY_LOCAL_MACHINE, kConfigKey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key);
    if (st == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    if (st != ERROR_SUCCESS) return st;
    for (const auto& info : kControlInfo) RegDeleteValueW(key, info.name);
    RegCloseKey(key);
    return ERROR_SUCCESS;
}

}  // namespace ps3eye
