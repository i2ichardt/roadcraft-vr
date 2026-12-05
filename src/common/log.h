// Minimal thread-safe logger: writes to a file and (optionally) the console / debugger.
#pragma once
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace rcvr {

class Log {
public:
    static Log& Get() { static Log l; return l; }

    void Open(const wchar_t* path, bool console) {
        std::lock_guard<std::mutex> g(m_);
        if (f_) fclose(f_);
        _wfopen_s(&f_, path, L"w");
        console_ = console;
    }

    void Write(const char* level, const char* fmt, ...) {
        char msg[2048];
        va_list ap; va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        SYSTEMTIME st; GetLocalTime(&st);
        char line[2200];
        snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d [%s] %s\n",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, level, msg);
        std::lock_guard<std::mutex> g(m_);
        if (f_) { fputs(line, f_); fflush(f_); }
        if (console_) fputs(line, stdout);
        OutputDebugStringA(line);
    }

    ~Log() { if (f_) fclose(f_); }

private:
    FILE* f_ = nullptr;
    bool console_ = false;
    std::mutex m_;
};

} // namespace rcvr

#define LOGI(...) ::rcvr::Log::Get().Write("INFO", __VA_ARGS__)
#define LOGW(...) ::rcvr::Log::Get().Write("WARN", __VA_ARGS__)
#define LOGE(...) ::rcvr::Log::Get().Write("ERROR", __VA_ARGS__)
