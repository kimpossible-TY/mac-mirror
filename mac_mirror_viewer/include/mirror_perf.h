#pragma once
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <cstdint>

namespace mirror_perf {
using Clock = std::chrono::steady_clock;
inline double ms(Clock::time_point t) {
    return std::chrono::duration<double,std::milli>(Clock::now()-t).count();
}
// No payload data. Enable per process with MAC_MIRROR_TRACE.
inline void record(const char* kind, uint64_t gen=0, double a=0, double b=0,
                   double c=0, double d=0, double e=0) {
    static std::mutex lock;
    static FILE* out=[]()->FILE* {
        #ifdef _WIN32
        const auto path = _wgetenv(L"MAC_MIRROR_TRACE");
        if (!path || !*path) return nullptr;
        FILE* f = _wfopen(path,L"wb");
        #else
        const auto path = std::getenv("MAC_MIRROR_TRACE");
        if (!path || !*path) return nullptr;
        FILE* f = std::fopen(path,"wb");
        #endif
        if(f) std::fputs("ms,event,generation,a,b,c,d,e\n",f);
        return f;
    }();
    if (!out) return;
    const auto now=Clock::now();
    std::lock_guard<std::mutex> guard(lock);
    static auto last=now;
    std::fprintf(out,"%.4f,%s,%llu,%.4f,%.4f,%.4f,%.4f,%.4f\n",
        std::chrono::duration<double,std::milli>(now.time_since_epoch()).count(),
        kind,static_cast<unsigned long long>(gen),a,b,c,d,e);
    if(now-last>std::chrono::milliseconds(200)) {std::fflush(out); last=now;}
}
}
