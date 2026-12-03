// Lifecycle log for the camera source: %ProgramData%\PS3EyeCam\source.log (the installer makes that
// folder writable by the Frame Server service). Silently does nothing if the file can't be opened.
#pragma once
#include <windows.h>

#include <cstdarg>
#include <cstdio>

namespace ps3eye {

inline void Log(const char* fmt, ...) {
    static SRWLOCK lock = SRWLOCK_INIT;
    char path[MAX_PATH];
    if (!ExpandEnvironmentStringsA("%ProgramData%\\PS3EyeCam\\source.log", path, MAX_PATH)) return;

    char line[1024];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d:%02d.%03d [%lu:%lu] ", t.wYear, t.wMonth, t.wDay,
                     t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - n - 2, fmt, ap);
    va_end(ap);
    if (n > static_cast<int>(sizeof(line)) - 3) n = sizeof(line) - 3;
    line[n++] = '\r';
    line[n++] = '\n';

    AcquireSRWLockExclusive(&lock);
    HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        if (GetFileSizeEx(f, &size) && size.QuadPart > 4 * 1024 * 1024) {  // keep it bounded
            SetFilePointer(f, 0, nullptr, FILE_BEGIN);
            SetEndOfFile(f);
        }
        DWORD written;
        WriteFile(f, line, n, &written, nullptr);
        CloseHandle(f);
    }
    ReleaseSRWLockExclusive(&lock);
}

inline const char* IidText(REFIID iid, char (&buf)[40]) {
    snprintf(buf, sizeof(buf), "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", iid.Data1, iid.Data2, iid.Data3,
             iid.Data4[0], iid.Data4[1], iid.Data4[2], iid.Data4[3], iid.Data4[4], iid.Data4[5], iid.Data4[6],
             iid.Data4[7]);
    return buf;
}

}  // namespace ps3eye
