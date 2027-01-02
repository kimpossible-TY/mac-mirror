#pragma once
#ifdef _WIN32
#include <windows.h>
#include <string>
#include <cstdint>
#include <cstdlib>
#include <vector>
#include <cstring>

namespace mac_mirror {
// One latest BGRA surface. Named objects are random and local to the logon session.
// The sender only publishes a complete picture while holding the mutex.
class VideoSurface {
    static constexpr size_t bytes = 1920u * 1080u * 4;
    HANDLE ready = nullptr;
    HANDLE connected = nullptr;
    HANDLE mapping = nullptr;
    HANDLE mutex = nullptr;
    const uint8_t* view = nullptr;
    uint64_t consumed = 0;
public:
    std::vector<uint8_t> next;
    explicit VideoSurface(bool supported) {
        if (!supported) return;
        const wchar_t* name = _wgetenv(L"MAC_MIRROR_SURFACE");
        if (!name || !*name) return;
        mapping = OpenFileMappingW(FILE_MAP_READ,FALSE,name);
        if (!mapping) return;
        std::wstring guardName = std::wstring(name) + L"_mutex";
        mutex = OpenMutexW(SYNCHRONIZE|MUTEX_MODIFY_STATE,FALSE,guardName.c_str());
        if (mutex) view = static_cast<const uint8_t*>(
            MapViewOfFile(mapping,FILE_MAP_READ,0,0,bytes+64));
        if (view) {
            const auto readyName = std::wstring(name)+L"_ready";
            ready = OpenEventW(SYNCHRONIZE,FALSE,readyName.c_str());
            const auto eventName = std::wstring(name)+L"_connected";
            connected = OpenEventW(EVENT_MODIFY_STATE,FALSE,eventName.c_str());
            if (connected) SetEvent(connected);
        }
    }
    VideoSurface(const VideoSurface&) = delete;
    ~VideoSurface() {
        if(ready) CloseHandle(ready);
        if(connected) { ResetEvent(connected); CloseHandle(connected); }
        if(view) UnmapViewOfFile(view);
        if(mutex) CloseHandle(mutex);
        if(mapping) CloseHandle(mapping);
    }
    bool waitForFrame(DWORD timeout) const {
        if (!ready) return false;
        WaitForSingleObject(ready,timeout);
        return true;
    }
    bool enabled() const {return view != nullptr;}
    bool read(bool& fresh, uint64_t& sequence) {
        fresh = false;
        if(!view) return false;
        DWORD result = WaitForSingleObject(mutex, 1);
        if(result == WAIT_ABANDONED) { ReleaseMutex(mutex); return false; }
        if(result != WAIT_OBJECT_0) return consumed != 0;
        uint64_t header[2];
        std::memcpy(header,view,sizeof(header));
        const auto now = GetTickCount64();
        bool valid = header[0] && now >= header[1] && now-header[1]<1800;
        if(valid && consumed!=header[0]) {
            next.resize(bytes);
            std::memcpy(next.data(),view+64,bytes);
            consumed=header[0];
            sequence=consumed;
            fresh=true;
        }
        if(!valid) consumed=0;
        ReleaseMutex(mutex);
        return valid;
    }
};
}

#else
#include <cstdint>
#include <vector>
namespace mac_mirror {
struct VideoSurface {
    std::vector<uint8_t> next;
    explicit VideoSurface(bool) {}
    bool enabled() const { return false; }
    bool waitForFrame(unsigned) const { return false; }
    bool read(bool&, uint64_t&) const { return false; }
};
}
#endif
