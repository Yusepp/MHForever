#include "base/thread_name.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#else
#include <pthread.h>
#endif

namespace mhf {

void set_thread_name(const char *name) {
#if defined(_WIN32)
    std::wstring wide;
    while (*name) wide += static_cast<wchar_t>(*name++);
    SetThreadDescription(GetCurrentThread(), wide.c_str());
#elif defined(__APPLE__)
    pthread_setname_np(name);
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

} // namespace mhf
