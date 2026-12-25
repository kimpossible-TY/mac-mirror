/*
 * MacMirrorAudio.c
 *
 * Self-contained, sandbox-safe macOS CoreAudio AudioServerPlugIn (.driver) for mac-mirror.
 *
 * Exposes two native virtual CoreAudio devices inside coreaudiod:
 *   1. "Mac Mirror Microphone" (Input,  48 kHz, 1ch Mono   Float32)
 *   2. "Mac Mirror Speaker"    (Output, 48 kHz, 2ch Stereo Float32)
 *
 * IPC with mac-mirror-helper uses official CoreAudio custom properties
 * (kAudioObjectPropertyCustomPropertyInfoList / CFPropertyListRef), requiring:
 *   - zero filesystem access from coreaudiod (100% sandbox-safe)
 *   - zero Microphone TCC prompt for mac-mirror-helper
 *   - strictly lock-free, allocation-free real-time DoIOOperation
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* ============================================================================
 * Constants & Identifiers
 * ============================================================================ */

#define kPlugInFactoryUUID "8C4E9B21-6F3A-4D7E-9A15-2B6E8C4D1F09"

#define kSampleRate 48000.0
#define kSampleRateU32 48000u
#define kRingFrames 16384u
#define kRingMask (kRingFrames - 1u)
#define kZeroTimeStampPeriod 16384u
#define kMaxJitterFrames 5760u     /* 120 ms max queued latency before drift catch-up */
#define kTargetJitterFrames 1920u  /* 40 ms target after catch-up */
#define kMaxSpkReadFrames 1920u    /* 40 ms max per MMSR pull */

#define kMicChannels 1u
#define kSpkChannels 2u

#define kVolumeMinDb (-96.0f)
#define kVolumeMaxDb (0.0f)

/* Custom CoreAudio property selectors (FourCC) */
enum {
    kPropMicWritePcm16 = 'MMMW', /* Settable CFDataRef: int16 mono 48kHz samples (empty = flush) */
    kPropMicStatus     = 'MMMS', /* Readable CFNumberRef(SInt32): bit0=ioRunning, bits8..23=queuedMs */
    kPropSpkReadPcm16  = 'MMSR', /* Readable CFDataRef: int16 stereo 48kHz samples (drains ring) */
    kPropSpkStatus     = 'MMSS'  /* Readable CFNumberRef(SInt32): bit0=ioRunning, bits8..23=queuedMs */
};

/* CoreAudio Object IDs */
enum {
    kObjPlugIn    = kAudioObjectPlugInObject, /* 1 */
    kObjMicDevice = 2,
    kObjMicStream = 3,
    kObjMicVolume = 4,
    kObjMicMute   = 5,
    kObjSpkDevice = 6,
    kObjSpkStream = 7,
    kObjSpkVolume = 8,
    kObjSpkMute   = 9
};

/* ============================================================================
 * Driver State
 * ============================================================================ */

typedef struct {
    AudioServerPlugInHostRef host;
    pthread_mutex_t state_mutex;
    pthread_mutex_t mic_ipc_mutex;
    pthread_mutex_t spk_ipc_mutex;

    double host_ticks_per_frame;

    /* Microphone device (Windows -> Mac apps) */
    uint32_t mic_io_clients;
    _Atomic uint32_t mic_io_running;
    uint64_t mic_anchor_host_time;
    _Atomic uint32_t mic_volume_raw; /* float bits [0.0..1.0] */
    _Atomic uint32_t mic_muted;      /* 0 or 1 */
    _Atomic uint64_t mic_write_pos;
    _Atomic uint64_t mic_read_pos;
    int16_t mic_ring[kRingFrames];
    float mic_last_sample;

    /* Speaker device (Mac apps -> Windows) */
    uint32_t spk_io_clients;
    _Atomic uint32_t spk_io_running;
    uint64_t spk_anchor_host_time;
    _Atomic uint32_t spk_volume_raw; /* float bits [0.0..1.0] */
    _Atomic uint32_t spk_muted;      /* 0 or 1 */
    _Atomic uint64_t spk_write_pos;
    _Atomic uint64_t spk_read_pos;
    int16_t spk_ring[kRingFrames * kSpkChannels];
} MacMirrorAudioState;

static MacMirrorAudioState g_state;
static _Atomic uint32_t g_ref_count = 0;

/* ============================================================================
 * Helpers
 * ============================================================================ */

static inline uint32_t FloatToBits(float v) {
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static inline float BitsToFloat(uint32_t bits) {
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

static inline float ClampFloat(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float ScalarToDb(float scalar) {
    scalar = ClampFloat(scalar, 0.0f, 1.0f);
    if (scalar <= 0.0001f) return kVolumeMinDb;
    float db = 20.0f * log10f(scalar);
    return ClampFloat(db, kVolumeMinDb, kVolumeMaxDb);
}

static inline float DbToScalar(float db) {
    db = ClampFloat(db, kVolumeMinDb, kVolumeMaxDb);
    if (db <= kVolumeMinDb + 0.01f) return 0.0f;
    return ClampFloat(powf(10.0f, db / 20.0f), 0.0f, 1.0f);
}

static inline int16_t FloatToInt16(float s) {
    if (s >= 1.0f) return 32767;
    if (s <= -1.0f) return -32768;
    float scaled = s * 32767.0f;
    return (int16_t)(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
}

static AudioStreamBasicDescription MakeStreamFormat(uint32_t channels) {
    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate       = kSampleRate;
    asbd.mFormatID         = kAudioFormatLinearPCM;
    asbd.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    asbd.mBytesPerPacket   = sizeof(float) * channels;
    asbd.mFramesPerPacket  = 1;
    asbd.mBytesPerFrame    = sizeof(float) * channels;
    asbd.mChannelsPerFrame = channels;
    asbd.mBitsPerChannel   = 32;
    return asbd;
}

static void NotifyPropertyChanged(AudioObjectID obj_id, AudioObjectPropertySelector selector, AudioObjectPropertyScope scope) {
    AudioServerPlugInHostRef host = g_state.host;
    if (!host || !host->PropertiesChanged) return;
    AudioObjectPropertyAddress addr = {selector, scope, kAudioObjectPropertyElementMain};
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        host->PropertiesChanged(host, obj_id, 1, &addr);
    });
}

/* ============================================================================
 * Custom Property Ring Buffer Operations (Non-RT IPC side)
 * ============================================================================ */

static void PushMicPcm16(const int16_t* samples, uint32_t count) {
    pthread_mutex_lock(&g_state.mic_ipc_mutex);
    if (count == 0) {
        /* Flush request: advance write_pos? No, only clear if IO not running. */
        if (atomic_load_explicit(&g_state.mic_io_running, memory_order_acquire) == 0) {
            uint64_t r = atomic_load_explicit(&g_state.mic_read_pos, memory_order_acquire);
            atomic_store_explicit(&g_state.mic_write_pos, r, memory_order_release);
        }
        pthread_mutex_unlock(&g_state.mic_ipc_mutex);
        return;
    }

    uint64_t w = atomic_load_explicit(&g_state.mic_write_pos, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&g_state.mic_read_pos, memory_order_acquire);
    uint64_t used = (w >= r) ? (w - r) : 0;
    if (used >= kRingFrames - 1u) {
        /* Ring full (e.g. consumer paused); drop incoming surplus safely without overwriting unread samples. */
        pthread_mutex_unlock(&g_state.mic_ipc_mutex);
        return;
    }
    uint64_t free_space = (kRingFrames - 1u) - used;
    uint32_t to_write = (count <= free_space) ? count : (uint32_t)free_space;
    /* Keep most recent samples if truncated. */
    const int16_t* src = samples + (count - to_write);

    uint32_t idx = (uint32_t)(w & kRingMask);
    uint32_t first = kRingFrames - idx;
    if (first > to_write) first = to_write;
    memcpy(&g_state.mic_ring[idx], src, first * sizeof(int16_t));
    if (to_write > first) {
        memcpy(&g_state.mic_ring[0], src + first, (to_write - first) * sizeof(int16_t));
    }
    atomic_store_explicit(&g_state.mic_write_pos, w + to_write, memory_order_release);
    pthread_mutex_unlock(&g_state.mic_ipc_mutex);
}

static CFDataRef PopSpkPcm16(void) {
    pthread_mutex_lock(&g_state.spk_ipc_mutex);
    uint64_t w = atomic_load_explicit(&g_state.spk_write_pos, memory_order_acquire);
    uint64_t r = atomic_load_explicit(&g_state.spk_read_pos, memory_order_relaxed);
    uint64_t avail = (w >= r) ? (w - r) : 0;

    if (avail > kMaxJitterFrames) {
        /* Keep bounded latency if reader fell behind. */
        r = w - kTargetJitterFrames;
        avail = kTargetJitterFrames;
    }

    uint32_t to_read = (avail > kMaxSpkReadFrames) ? kMaxSpkReadFrames : (uint32_t)avail;
    if (to_read == 0) {
        atomic_store_explicit(&g_state.spk_read_pos, r, memory_order_release);
        pthread_mutex_unlock(&g_state.spk_ipc_mutex);
        return CFDataCreate(kCFAllocatorDefault, NULL, 0);
    }

    int16_t tmp[kMaxSpkReadFrames * kSpkChannels];
    uint32_t idx = (uint32_t)(r & kRingMask);
    uint32_t first = kRingFrames - idx;
    if (first > to_read) first = to_read;
    memcpy(tmp, &g_state.spk_ring[idx * kSpkChannels], first * kSpkChannels * sizeof(int16_t));
    if (to_read > first) {
        memcpy(&tmp[first * kSpkChannels], &g_state.spk_ring[0], (to_read - first) * kSpkChannels * sizeof(int16_t));
    }
    atomic_store_explicit(&g_state.spk_read_pos, r + to_read, memory_order_release);
    pthread_mutex_unlock(&g_state.spk_ipc_mutex);

    return CFDataCreate(kCFAllocatorDefault, (const UInt8*)tmp, (CFIndex)(to_read * kSpkChannels * sizeof(int16_t)));
}

static CFNumberRef BuildDeviceStatusNumber(bool is_mic) {
    uint32_t running = is_mic
        ? atomic_load_explicit(&g_state.mic_io_running, memory_order_acquire)
        : atomic_load_explicit(&g_state.spk_io_running, memory_order_acquire);
    uint64_t w = is_mic
        ? atomic_load_explicit(&g_state.mic_write_pos, memory_order_acquire)
        : atomic_load_explicit(&g_state.spk_write_pos, memory_order_acquire);
    uint64_t r = is_mic
        ? atomic_load_explicit(&g_state.mic_read_pos, memory_order_acquire)
        : atomic_load_explicit(&g_state.spk_read_pos, memory_order_acquire);
    uint64_t avail = (w >= r) ? (w - r) : 0;
    uint32_t queued_ms = (uint32_t)((avail * 1000u) / kSampleRateU32);
    if (queued_ms > 0xFFFFu) queued_ms = 0xFFFFu;
    int32_t packed = (int32_t)((running ? 1u : 0u) | (queued_ms << 8));
    return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &packed);
}

/* ============================================================================
 * AudioServerPlugIn COM Interface Forward Declarations
 * ============================================================================ */

static HRESULT  Driver_QueryInterface(void* inDriver, REFIID inUUID, LPVOID* outInterface);
static ULONG    Driver_AddRef(void* inDriver);
static ULONG    Driver_Release(void* inDriver);
static OSStatus Driver_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus Driver_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo* inClientInfo, AudioObjectID* outDeviceObjectID);
static OSStatus Driver_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus Driver_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo);
static OSStatus Driver_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo);
static OSStatus Driver_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo);
static OSStatus Driver_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo);
static Boolean  Driver_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress);
static OSStatus Driver_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable);
static OSStatus Driver_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize);
static OSStatus Driver_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, UInt32* outDataSize, void* outData);
static OSStatus Driver_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, const void* inData);
static OSStatus Driver_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Driver_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Driver_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed);
static OSStatus Driver_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean* outWillDo, Boolean* outWillDoInPlace);
static OSStatus Driver_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo);
static OSStatus Driver_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo, void* ioMainBuffer, void* ioSecondaryBuffer);
static OSStatus Driver_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo);

static AudioServerPlugInDriverInterface g_driver_interface = {
    NULL,
    Driver_QueryInterface,
    Driver_AddRef,
    Driver_Release,
    Driver_Initialize,
    Driver_CreateDevice,
    Driver_DestroyDevice,
    Driver_AddDeviceClient,
    Driver_RemoveDeviceClient,
    Driver_PerformDeviceConfigurationChange,
    Driver_AbortDeviceConfigurationChange,
    Driver_HasProperty,
    Driver_IsPropertySettable,
    Driver_GetPropertyDataSize,
    Driver_GetPropertyData,
    Driver_SetPropertyData,
    Driver_StartIO,
    Driver_StopIO,
    Driver_GetZeroTimeStamp,
    Driver_WillDoIOOperation,
    Driver_BeginIOOperation,
    Driver_DoIOOperation,
    Driver_EndIOOperation
};

static AudioServerPlugInDriverInterface* g_driver_interface_ptr = &g_driver_interface;
static AudioServerPlugInDriverRef g_driver_ref = &g_driver_interface_ptr;

/* ============================================================================
 * Factory Entry Point
 * ============================================================================ */

__attribute__((visibility("default")))
void* MacMirrorAudio_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        return g_driver_ref;
    }
    return NULL;
}

/* ============================================================================
 * IUnknown & Lifecycle
 * ============================================================================ */

static HRESULT Driver_QueryInterface(void* inDriver, REFIID inUUID, LPVOID* outInterface) {
    if (!outInterface) return E_POINTER;
    *outInterface = NULL;
    if (inDriver != g_driver_ref) return E_NOINTERFACE;

    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (!req) return E_NOINTERFACE;

    bool match = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(req);

    if (match) {
        Driver_AddRef(inDriver);
        *outInterface = g_driver_ref;
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG Driver_AddRef(void* inDriver) {
    (void)inDriver;
    return atomic_fetch_add_explicit(&g_ref_count, 1u, memory_order_relaxed) + 1u;
}

static ULONG Driver_Release(void* inDriver) {
    (void)inDriver;
    uint32_t prev = atomic_load_explicit(&g_ref_count, memory_order_relaxed);
    while (prev > 0 && !atomic_compare_exchange_weak_explicit(&g_ref_count, &prev, prev - 1u, memory_order_relaxed, memory_order_relaxed)) {
    }
    return (prev > 0) ? (prev - 1u) : 0u;
}

static OSStatus Driver_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    memset(&g_state, 0, sizeof(g_state));
    g_state.host = inHost;
    pthread_mutex_init(&g_state.state_mutex, NULL);
    pthread_mutex_init(&g_state.mic_ipc_mutex, NULL);
    pthread_mutex_init(&g_state.spk_ipc_mutex, NULL);

    struct mach_timebase_info tb;
    mach_timebase_info(&tb);
    double ticks_per_sec = ((double)tb.denom / (double)tb.numer) * 1e9;
    g_state.host_ticks_per_frame = ticks_per_sec / kSampleRate;

    atomic_store_explicit(&g_state.mic_volume_raw, FloatToBits(1.0f), memory_order_relaxed);
    atomic_store_explicit(&g_state.mic_muted, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_state.spk_volume_raw, FloatToBits(1.0f), memory_order_relaxed);
    atomic_store_explicit(&g_state.spk_muted, 0u, memory_order_relaxed);
    return kAudioHardwareNoError;
}

static OSStatus Driver_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo* inClientInfo, AudioObjectID* outDeviceObjectID) {
    (void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Driver_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
    (void)inDriver; (void)inDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Driver_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus Driver_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus Driver_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return kAudioHardwareNoError;
}

static OSStatus Driver_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return kAudioHardwareNoError;
}

/* ============================================================================
 * Property Metadata Tables
 * ============================================================================ */

static const AudioServerPlugInCustomPropertyInfo kMicCustomProps[] = {
    {kPropMicWritePcm16, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone},
    {kPropMicStatus,     kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone}
};

static const AudioServerPlugInCustomPropertyInfo kSpkCustomProps[] = {
    {kPropSpkReadPcm16,  kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone},
    {kPropSpkStatus,     kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone}
};

/* ============================================================================
 * HasProperty / IsPropertySettable
 * ============================================================================ */

static Boolean HasPlugInProperty(const AudioObjectPropertyAddress* addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        default:
            return false;
    }
}

static Boolean HasDeviceProperty(AudioObjectID obj_id, const AudioObjectPropertyAddress* addr) {
    bool is_mic = (obj_id == kObjMicDevice);
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioObjectPropertyCustomPropertyInfoList:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyClockAlgorithm:
        case kAudioDevicePropertyClockIsStable:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyPreferredChannelLayout:
            return true;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            return !is_mic && (addr->mScope == kAudioObjectPropertyScopeOutput || addr->mScope == kAudioObjectPropertyScopeGlobal);
        case kPropMicWritePcm16:
        case kPropMicStatus:
            return is_mic;
        case kPropSpkReadPcm16:
        case kPropSpkStatus:
            return !is_mic;
        default:
            return false;
    }
}

static Boolean HasStreamProperty(const AudioObjectPropertyAddress* addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        default:
            return false;
    }
}

static Boolean HasVolumeProperty(const AudioObjectPropertyAddress* addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyDecibelRange:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            return true;
        default:
            return false;
    }
}

static Boolean HasMuteProperty(const AudioObjectPropertyAddress* addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        default:
            return false;
    }
}

static Boolean Driver_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress) {
    (void)inDriver; (void)inClientProcessID;
    if (!inAddress) return false;
    switch (inObjectID) {
        case kObjPlugIn:    return HasPlugInProperty(inAddress);
        case kObjMicDevice:
        case kObjSpkDevice: return HasDeviceProperty(inObjectID, inAddress);
        case kObjMicStream:
        case kObjSpkStream: return HasStreamProperty(inAddress);
        case kObjMicVolume:
        case kObjSpkVolume: return HasVolumeProperty(inAddress);
        case kObjMicMute:
        case kObjSpkMute:   return HasMuteProperty(inAddress);
        default:            return false;
    }
}

static OSStatus Driver_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable) {
    (void)inDriver; (void)inClientProcessID;
    if (!inAddress || !outIsSettable) return kAudioHardwareIllegalOperationError;
    *outIsSettable = false;

    if ((inObjectID == kObjMicDevice) && (inAddress->mSelector == kPropMicWritePcm16)) {
        *outIsSettable = true;
        return kAudioHardwareNoError;
    }
    if ((inObjectID == kObjMicVolume || inObjectID == kObjSpkVolume) &&
        (inAddress->mSelector == kAudioLevelControlPropertyScalarValue ||
         inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)) {
        *outIsSettable = true;
        return kAudioHardwareNoError;
    }
    if ((inObjectID == kObjMicMute || inObjectID == kObjSpkMute) &&
        inAddress->mSelector == kAudioBooleanControlPropertyValue) {
        *outIsSettable = true;
        return kAudioHardwareNoError;
    }
    if ((inObjectID == kObjMicStream || inObjectID == kObjSpkStream) &&
        (inAddress->mSelector == kAudioStreamPropertyVirtualFormat ||
         inAddress->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        *outIsSettable = true;
        return kAudioHardwareNoError;
    }
    if ((inObjectID == kObjMicDevice || inObjectID == kObjSpkDevice) &&
        inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        *outIsSettable = true;
        return kAudioHardwareNoError;
    }
    return kAudioHardwareNoError;
}

/* ============================================================================
 * GetPropertyDataSize
 * ============================================================================ */

static OSStatus Driver_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    if (!inAddress || !outDataSize) return kAudioHardwareIllegalOperationError;
    *outDataSize = 0;

    if (inObjectID == kObjPlugIn) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
                *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
            case kAudioPlugInPropertyTranslateUIDToDevice:
                *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
            case kAudioPlugInPropertyResourceBundle:
                *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:
                *outDataSize = 2 * sizeof(AudioObjectID); return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjMicDevice || inObjectID == kObjSpkDevice) {
        bool is_mic = (inObjectID == kObjMicDevice);
        AudioObjectPropertyScope active_scope = is_mic ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
        bool scope_matches = (inAddress->mScope == kAudioObjectPropertyScopeGlobal || inAddress->mScope == active_scope);

        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
                *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
            case kAudioDevicePropertyRelatedDevices:
                *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyName:
            case kAudioObjectPropertyManufacturer:
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:
                *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = scope_matches ? (3 * sizeof(AudioObjectID)) : 0; return kAudioHardwareNoError;
            case kAudioObjectPropertyControlList:
                *outDataSize = scope_matches ? (2 * sizeof(AudioObjectID)) : 0; return kAudioHardwareNoError;
            case kAudioObjectPropertyCustomPropertyInfoList:
                *outDataSize = is_mic ? sizeof(kMicCustomProps) : sizeof(kSpkCustomProps);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyClockAlgorithm:
            case kAudioDevicePropertyClockIsStable:
            case kAudioDevicePropertyDeviceIsAlive:
            case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertySafetyOffset:
            case kAudioDevicePropertyIsHidden:
            case kAudioDevicePropertyZeroTimeStampPeriod:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyStreams:
                *outDataSize = scope_matches ? sizeof(AudioObjectID) : 0; return kAudioHardwareNoError;
            case kAudioDevicePropertyNominalSampleRate:
                *outDataSize = sizeof(Float64); return kAudioHardwareNoError;
            case kAudioDevicePropertyAvailableNominalSampleRates:
                *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
            case kAudioDevicePropertyPreferredChannelsForStereo:
                *outDataSize = 2 * sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioDevicePropertyPreferredChannelLayout:
                *outDataSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                    (is_mic ? kMicChannels : kSpkChannels) * sizeof(AudioChannelDescription));
                return kAudioHardwareNoError;
            case kPropMicWritePcm16:
            case kPropMicStatus:
            case kPropSpkReadPcm16:
            case kPropSpkStatus:
                *outDataSize = sizeof(CFPropertyListRef); return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjMicStream || inObjectID == kObjSpkStream) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
                *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 0; return kAudioHardwareNoError;
            case kAudioStreamPropertyIsActive:
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyTerminalType:
            case kAudioStreamPropertyStartingChannel:
            case kAudioStreamPropertyLatency:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
                *outDataSize = sizeof(AudioStreamBasicDescription); return kAudioHardwareNoError;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats:
                *outDataSize = sizeof(AudioStreamRangedDescription); return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjMicVolume || inObjectID == kObjSpkVolume) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
                *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 0; return kAudioHardwareNoError;
            case kAudioControlPropertyScope:
            case kAudioControlPropertyElement:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            case kAudioLevelControlPropertyScalarValue:
            case kAudioLevelControlPropertyDecibelValue:
            case kAudioLevelControlPropertyConvertScalarToDecibels:
            case kAudioLevelControlPropertyConvertDecibelsToScalar:
                *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
            case kAudioLevelControlPropertyDecibelRange:
                *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjMicMute || inObjectID == kObjSpkMute) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
                *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 0; return kAudioHardwareNoError;
            case kAudioControlPropertyScope:
            case kAudioControlPropertyElement:
            case kAudioBooleanControlPropertyValue:
                *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

/* ============================================================================
 * GetPropertyData
 * ============================================================================ */

static OSStatus Driver_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, UInt32* outDataSize, void* outData) {
    (void)inDriver; (void)inClientProcessID;
    if (!inAddress || !outDataSize || !outData) return kAudioHardwareIllegalOperationError;

    /* --- PlugIn --- */
    if (inObjectID == kObjPlugIn) {
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioObjectClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioPlugInClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                *(AudioObjectID*)outData = kAudioObjectUnknown;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
                if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                *(CFStringRef*)outData = CFSTR("mac-mirror");
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioPlugInPropertyResourceBundle:
                if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                *(CFStringRef*)outData = CFSTR("");
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList: {
                UInt32 count = inDataSize / sizeof(AudioObjectID);
                if (count > 2) count = 2;
                AudioObjectID ids[2] = {kObjMicDevice, kObjSpkDevice};
                memcpy(outData, ids, count * sizeof(AudioObjectID));
                *outDataSize = count * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                if (inQualifierDataSize < sizeof(CFStringRef) || !inQualifierData) return kAudioHardwareBadPropertySizeError;
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                CFStringRef uid = *(const CFStringRef*)inQualifierData;
                AudioObjectID found = kAudioObjectUnknown;
                if (uid) {
                    if (CFEqual(uid, CFSTR("com.taeyoung.mac-mirror.audio.mic"))) {
                        found = kObjMicDevice;
                    } else if (CFEqual(uid, CFSTR("com.taeyoung.mac-mirror.audio.speaker"))) {
                        found = kObjSpkDevice;
                    }
                }
                *(AudioObjectID*)outData = found;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    /* --- Devices (Mic & Speaker) --- */
    if (inObjectID == kObjMicDevice || inObjectID == kObjSpkDevice) {
        bool is_mic = (inObjectID == kObjMicDevice);
        AudioObjectPropertyScope active_scope = is_mic ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
        bool scope_matches = (inAddress->mScope == kAudioObjectPropertyScopeGlobal || inAddress->mScope == active_scope);

        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioObjectClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioDeviceClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                *(AudioObjectID*)outData = kObjPlugIn;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyName:
                if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                *(CFStringRef*)outData = is_mic ? CFSTR("Mac Mirror Microphone") : CFSTR("Mac Mirror Speaker");
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
                if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                *(CFStringRef*)outData = CFSTR("mac-mirror");
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceUID:
                if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                *(CFStringRef*)outData = is_mic ? CFSTR("com.taeyoung.mac-mirror.audio.mic") : CFSTR("com.taeyoung.mac-mirror.audio.speaker");
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyModelUID:
                if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                *(CFStringRef*)outData = is_mic ? CFSTR("com.taeyoung.mac-mirror.audio.mic.model") : CFSTR("com.taeyoung.mac-mirror.audio.speaker.model");
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects: {
                if (!scope_matches) { *outDataSize = 0; return kAudioHardwareNoError; }
                AudioObjectID ids[3] = {
                    is_mic ? kObjMicStream : kObjSpkStream,
                    is_mic ? kObjMicVolume : kObjSpkVolume,
                    is_mic ? kObjMicMute   : kObjSpkMute
                };
                UInt32 count = inDataSize / sizeof(AudioObjectID);
                if (count > 3) count = 3;
                memcpy(outData, ids, count * sizeof(AudioObjectID));
                *outDataSize = count * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            case kAudioObjectPropertyControlList: {
                if (!scope_matches) { *outDataSize = 0; return kAudioHardwareNoError; }
                AudioObjectID ids[2] = {
                    is_mic ? kObjMicVolume : kObjSpkVolume,
                    is_mic ? kObjMicMute   : kObjSpkMute
                };
                UInt32 count = inDataSize / sizeof(AudioObjectID);
                if (count > 2) count = 2;
                memcpy(outData, ids, count * sizeof(AudioObjectID));
                *outDataSize = count * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            case kAudioObjectPropertyCustomPropertyInfoList: {
                const AudioServerPlugInCustomPropertyInfo* src = is_mic ? kMicCustomProps : kSpkCustomProps;
                UInt32 sz = is_mic ? sizeof(kMicCustomProps) : sizeof(kSpkCustomProps);
                if (inDataSize < sz) sz = (inDataSize / sizeof(AudioServerPlugInCustomPropertyInfo)) * sizeof(AudioServerPlugInCustomPropertyInfo);
                memcpy(outData, src, sz);
                *outDataSize = sz;
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyTransportType:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = kAudioDeviceTransportTypeVirtual;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyRelatedDevices:
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                *(AudioObjectID*)outData = inObjectID;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyClockDomain:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyClockAlgorithm:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = kAudioDeviceClockAlgorithmSimpleIIR;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyClockIsStable:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = 1;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceIsAlive:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = 1;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceIsRunning:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = is_mic
                    ? atomic_load_explicit(&g_state.mic_io_running, memory_order_acquire)
                    : atomic_load_explicit(&g_state.spk_io_running, memory_order_acquire);
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = (inAddress->mScope == active_scope || inAddress->mScope == kAudioObjectPropertyScopeGlobal) ? 1u : 0u;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = (!is_mic && (inAddress->mScope == kAudioObjectPropertyScopeOutput || inAddress->mScope == kAudioObjectPropertyScopeGlobal)) ? 1u : 0u;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyLatency:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertySafetyOffset:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = 64;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyIsHidden:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyZeroTimeStampPeriod:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = kZeroTimeStampPeriod;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyStreams:
                if (!scope_matches) { *outDataSize = 0; return kAudioHardwareNoError; }
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                *(AudioObjectID*)outData = is_mic ? kObjMicStream : kObjSpkStream;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyNominalSampleRate:
                if (inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
                *(Float64*)outData = kSampleRate;
                *outDataSize = sizeof(Float64);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyAvailableNominalSampleRates: {
                if (inDataSize < sizeof(AudioValueRange)) return kAudioHardwareBadPropertySizeError;
                AudioValueRange* r = (AudioValueRange*)outData;
                r->mMinimum = kSampleRate;
                r->mMaximum = kSampleRate;
                *outDataSize = sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                if (inDataSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                UInt32* ch = (UInt32*)outData;
                ch[0] = 1;
                ch[1] = 2;
                *outDataSize = 2 * sizeof(UInt32);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyPreferredChannelLayout: {
                UInt32 nch = is_mic ? kMicChannels : kSpkChannels;
                UInt32 need = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + nch * sizeof(AudioChannelDescription));
                if (inDataSize < need) return kAudioHardwareBadPropertySizeError;
                AudioChannelLayout* layout = (AudioChannelLayout*)outData;
                memset(layout, 0, need);
                layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
                layout->mNumberChannelDescriptions = nch;
                if (is_mic) {
                    layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
                } else {
                    layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
                    layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
                }
                *outDataSize = need;
                return kAudioHardwareNoError;
            }
            case kPropMicWritePcm16:
                if (!is_mic) return kAudioHardwareUnknownPropertyError;
                if (inDataSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                *(CFPropertyListRef*)outData = CFDataCreate(kCFAllocatorDefault, NULL, 0);
                *outDataSize = sizeof(CFPropertyListRef);
                return kAudioHardwareNoError;
            case kPropMicStatus:
                if (!is_mic) return kAudioHardwareUnknownPropertyError;
                if (inDataSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                *(CFPropertyListRef*)outData = BuildDeviceStatusNumber(true);
                *outDataSize = sizeof(CFPropertyListRef);
                return kAudioHardwareNoError;
            case kPropSpkReadPcm16:
                if (is_mic) return kAudioHardwareUnknownPropertyError;
                if (inDataSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                *(CFPropertyListRef*)outData = PopSpkPcm16();
                *outDataSize = sizeof(CFPropertyListRef);
                return kAudioHardwareNoError;
            case kPropSpkStatus:
                if (is_mic) return kAudioHardwareUnknownPropertyError;
                if (inDataSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                *(CFPropertyListRef*)outData = BuildDeviceStatusNumber(false);
                *outDataSize = sizeof(CFPropertyListRef);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    /* --- Streams --- */
    if (inObjectID == kObjMicStream || inObjectID == kObjSpkStream) {
        bool is_mic = (inObjectID == kObjMicStream);
        uint32_t nch = is_mic ? kMicChannels : kSpkChannels;
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioObjectClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioStreamClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                *(AudioObjectID*)outData = is_mic ? kObjMicDevice : kObjSpkDevice;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 0;
                return kAudioHardwareNoError;
            case kAudioStreamPropertyIsActive:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = 1;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyDirection:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = is_mic ? 1u : 0u; /* 1 = input, 0 = output */
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyTerminalType:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = is_mic ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyStartingChannel:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = 1;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyLatency:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
                if (inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
                *(AudioStreamBasicDescription*)outData = MakeStreamFormat(nch);
                *outDataSize = sizeof(AudioStreamBasicDescription);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats: {
                if (inDataSize < sizeof(AudioStreamRangedDescription)) return kAudioHardwareBadPropertySizeError;
                AudioStreamRangedDescription* d = (AudioStreamRangedDescription*)outData;
                d->mFormat = MakeStreamFormat(nch);
                d->mSampleRateRange.mMinimum = kSampleRate;
                d->mSampleRateRange.mMaximum = kSampleRate;
                *outDataSize = sizeof(AudioStreamRangedDescription);
                return kAudioHardwareNoError;
            }
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    /* --- Volume Controls --- */
    if (inObjectID == kObjMicVolume || inObjectID == kObjSpkVolume) {
        bool is_mic = (inObjectID == kObjMicVolume);
        float scalar = BitsToFloat(atomic_load_explicit(is_mic ? &g_state.mic_volume_raw : &g_state.spk_volume_raw, memory_order_relaxed));
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioLevelControlClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioVolumeControlClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                *(AudioObjectID*)outData = is_mic ? kObjMicDevice : kObjSpkDevice;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 0;
                return kAudioHardwareNoError;
            case kAudioControlPropertyScope:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = is_mic ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioControlPropertyElement:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = kAudioObjectPropertyElementMain;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyScalarValue:
                if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
                *(Float32*)outData = scalar;
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyDecibelValue:
                if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
                *(Float32*)outData = ScalarToDb(scalar);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyDecibelRange: {
                if (inDataSize < sizeof(AudioValueRange)) return kAudioHardwareBadPropertySizeError;
                AudioValueRange* r = (AudioValueRange*)outData;
                r->mMinimum = kVolumeMinDb;
                r->mMaximum = kVolumeMaxDb;
                *outDataSize = sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            }
            case kAudioLevelControlPropertyConvertScalarToDecibels:
                if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
                *(Float32*)outData = ScalarToDb(*(Float32*)outData);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyConvertDecibelsToScalar:
                if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
                *(Float32*)outData = DbToScalar(*(Float32*)outData);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    /* --- Mute Controls --- */
    if (inObjectID == kObjMicMute || inObjectID == kObjSpkMute) {
        bool is_mic = (inObjectID == kObjMicMute);
        switch (inAddress->mSelector) {
            case kAudioObjectPropertyBaseClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioBooleanControlClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                *(AudioClassID*)outData = kAudioMuteControlClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                *(AudioObjectID*)outData = is_mic ? kObjMicDevice : kObjSpkDevice;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                *outDataSize = 0;
                return kAudioHardwareNoError;
            case kAudioControlPropertyScope:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = is_mic ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioControlPropertyElement:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = kAudioObjectPropertyElementMain;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioBooleanControlPropertyValue:
                if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                *(UInt32*)outData = atomic_load_explicit(is_mic ? &g_state.mic_muted : &g_state.spk_muted, memory_order_relaxed);
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

/* ============================================================================
 * SetPropertyData
 * ============================================================================ */

static OSStatus Driver_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, const void* inData) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    if (!inAddress || !inData) return kAudioHardwareIllegalOperationError;

    /* Custom mic write property */
    if (inObjectID == kObjMicDevice && inAddress->mSelector == kPropMicWritePcm16) {
        if (inDataSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
        CFPropertyListRef plist = *(const CFPropertyListRef*)inData;
        if (!plist || CFGetTypeID(plist) != CFDataGetTypeID()) {
            return kAudioHardwareIllegalOperationError;
        }
        CFDataRef data = (CFDataRef)plist;
        CFIndex len = CFDataGetLength(data);
        if (len < 0 || (len % (CFIndex)sizeof(int16_t)) != 0) {
            return kAudioHardwareIllegalOperationError;
        }
        uint32_t sample_count = (uint32_t)(len / (CFIndex)sizeof(int16_t));
        const int16_t* ptr = (sample_count > 0) ? (const int16_t*)CFDataGetBytePtr(data) : NULL;
        PushMicPcm16(ptr, sample_count);
        return kAudioHardwareNoError;
    }

    /* Nominal sample rate (fixed 48kHz) */
    if ((inObjectID == kObjMicDevice || inObjectID == kObjSpkDevice) &&
        inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        Float64 req = *(const Float64*)inData;
        return (fabs(req - kSampleRate) < 1.0) ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
    }

    /* Stream format (fixed 48kHz float32) */
    if ((inObjectID == kObjMicStream || inObjectID == kObjSpkStream) &&
        (inAddress->mSelector == kAudioStreamPropertyVirtualFormat ||
         inAddress->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const AudioStreamBasicDescription* req = (const AudioStreamBasicDescription*)inData;
        uint32_t expected_ch = (inObjectID == kObjMicStream) ? kMicChannels : kSpkChannels;
        if (fabs(req->mSampleRate - kSampleRate) < 1.0 &&
            req->mFormatID == kAudioFormatLinearPCM &&
            req->mChannelsPerFrame == expected_ch) {
            return kAudioHardwareNoError;
        }
        return kAudioDeviceUnsupportedFormatError;
    }

    /* Volume controls */
    if (inObjectID == kObjMicVolume || inObjectID == kObjSpkVolume) {
        if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        bool is_mic = (inObjectID == kObjMicVolume);
        float scalar = 1.0f;
        if (inAddress->mSelector == kAudioLevelControlPropertyScalarValue) {
            scalar = ClampFloat(*(const Float32*)inData, 0.0f, 1.0f);
        } else if (inAddress->mSelector == kAudioLevelControlPropertyDecibelValue) {
            scalar = DbToScalar(*(const Float32*)inData);
        } else {
            return kAudioHardwareUnknownPropertyError;
        }
        atomic_store_explicit(is_mic ? &g_state.mic_volume_raw : &g_state.spk_volume_raw, FloatToBits(scalar), memory_order_relaxed);
        NotifyPropertyChanged(inObjectID, kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal);
        NotifyPropertyChanged(inObjectID, kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal);
        return kAudioHardwareNoError;
    }

    /* Mute controls */
    if ((inObjectID == kObjMicMute || inObjectID == kObjSpkMute) &&
        inAddress->mSelector == kAudioBooleanControlPropertyValue) {
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        bool is_mic = (inObjectID == kObjMicMute);
        uint32_t muted = (*(const UInt32*)inData != 0) ? 1u : 0u;
        atomic_store_explicit(is_mic ? &g_state.mic_muted : &g_state.spk_muted, muted, memory_order_relaxed);
        NotifyPropertyChanged(inObjectID, kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal);
        return kAudioHardwareNoError;
    }

    return kAudioHardwareUnsupportedOperationError;
}

/* ============================================================================
 * Real-Time Audio IO Lifecycle & Operations
 * ============================================================================ */

static OSStatus Driver_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inClientID;
    pthread_mutex_lock(&g_state.state_mutex);
    if (inDeviceObjectID == kObjMicDevice) {
        if (g_state.mic_io_clients == 0) {
            g_state.mic_anchor_host_time = mach_absolute_time();
            g_state.mic_last_sample = 0.0f;
            /* Start reading near latest written data so newly opened apps get fresh audio. */
            uint64_t w = atomic_load_explicit(&g_state.mic_write_pos, memory_order_acquire);
            uint64_t target_r = (w > kTargetJitterFrames) ? (w - kTargetJitterFrames) : 0;
            atomic_store_explicit(&g_state.mic_read_pos, target_r, memory_order_release);
            atomic_store_explicit(&g_state.mic_io_running, 1u, memory_order_release);
        }
        g_state.mic_io_clients++;
        pthread_mutex_unlock(&g_state.state_mutex);
        return kAudioHardwareNoError;
    }
    if (inDeviceObjectID == kObjSpkDevice) {
        if (g_state.spk_io_clients == 0) {
            g_state.spk_anchor_host_time = mach_absolute_time();
            atomic_store_explicit(&g_state.spk_io_running, 1u, memory_order_release);
        }
        g_state.spk_io_clients++;
        pthread_mutex_unlock(&g_state.state_mutex);
        return kAudioHardwareNoError;
    }
    pthread_mutex_unlock(&g_state.state_mutex);
    return kAudioHardwareBadObjectError;
}

static OSStatus Driver_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inClientID;
    pthread_mutex_lock(&g_state.state_mutex);
    if (inDeviceObjectID == kObjMicDevice) {
        if (g_state.mic_io_clients > 0) {
            g_state.mic_io_clients--;
            if (g_state.mic_io_clients == 0) {
                atomic_store_explicit(&g_state.mic_io_running, 0u, memory_order_release);
            }
        }
        pthread_mutex_unlock(&g_state.state_mutex);
        return kAudioHardwareNoError;
    }
    if (inDeviceObjectID == kObjSpkDevice) {
        if (g_state.spk_io_clients > 0) {
            g_state.spk_io_clients--;
            if (g_state.spk_io_clients == 0) {
                atomic_store_explicit(&g_state.spk_io_running, 0u, memory_order_release);
            }
        }
        pthread_mutex_unlock(&g_state.state_mutex);
        return kAudioHardwareNoError;
    }
    pthread_mutex_unlock(&g_state.state_mutex);
    return kAudioHardwareBadObjectError;
}

static OSStatus Driver_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed) {
    (void)inDriver; (void)inClientID;
    if (!outSampleTime || !outHostTime || !outSeed) return kAudioHardwareIllegalOperationError;

    uint64_t anchor = 0;
    if (inDeviceObjectID == kObjMicDevice) {
        anchor = g_state.mic_anchor_host_time;
    } else if (inDeviceObjectID == kObjSpkDevice) {
        anchor = g_state.spk_anchor_host_time;
    } else {
        return kAudioHardwareBadObjectError;
    }

    uint64_t now = mach_absolute_time();
    double ticks_per_cycle = g_state.host_ticks_per_frame * (double)kZeroTimeStampPeriod;
    uint64_t elapsed = (now >= anchor) ? (now - anchor) : 0;
    uint64_t cycles = (ticks_per_cycle > 0.0) ? (uint64_t)((double)elapsed / ticks_per_cycle) : 0;

    *outSampleTime = (Float64)(cycles * (uint64_t)kZeroTimeStampPeriod);
    *outHostTime   = anchor + (uint64_t)((double)cycles * ticks_per_cycle);
    *outSeed       = 1;
    return kAudioHardwareNoError;
}

static OSStatus Driver_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean* outWillDo, Boolean* outWillDoInPlace) {
    (void)inDriver; (void)inClientID;
    if (!outWillDo || !outWillDoInPlace) return kAudioHardwareIllegalOperationError;
    *outWillDo = false;
    *outWillDoInPlace = true;

    if (inDeviceObjectID == kObjMicDevice && inOperationID == kAudioServerPlugInIOOperationReadInput) {
        *outWillDo = true;
    } else if (inDeviceObjectID == kObjSpkDevice && inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        *outWillDo = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus Driver_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}

static OSStatus Driver_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo, void* ioMainBuffer, void* ioSecondaryBuffer) {
    (void)inDriver; (void)inStreamObjectID; (void)inClientID; (void)inIOCycleInfo; (void)ioSecondaryBuffer;
    if (!ioMainBuffer || inIOBufferFrameSize == 0) return kAudioHardwareNoError;

    /* Real-time path: strictly lock-free, allocation-free! */
    if (inDeviceObjectID == kObjMicDevice && inOperationID == kAudioServerPlugInIOOperationReadInput) {
        float* out = (float*)ioMainBuffer;
        uint32_t muted = atomic_load_explicit(&g_state.mic_muted, memory_order_relaxed);
        float gain = muted ? 0.0f : BitsToFloat(atomic_load_explicit(&g_state.mic_volume_raw, memory_order_relaxed));

        uint64_t w = atomic_load_explicit(&g_state.mic_write_pos, memory_order_acquire);
        uint64_t r = atomic_load_explicit(&g_state.mic_read_pos, memory_order_relaxed);
        uint64_t avail = (w >= r) ? (w - r) : 0;

        /* Bounded jitter catch-up so TCP bursts never accumulate permanent latency. */
        if (avail > kMaxJitterFrames) {
            r = w - kTargetJitterFrames;
            avail = kTargetJitterFrames;
        }

        uint32_t from_ring = (avail < (uint64_t)inIOBufferFrameSize) ? (uint32_t)avail : inIOBufferFrameSize;
        float last = g_state.mic_last_sample;

        for (uint32_t i = 0; i < from_ring; ++i) {
            int16_t s = g_state.mic_ring[(r + i) & kRingMask];
            last = ((float)s * (1.0f / 32768.0f)) * gain;
            out[i] = last;
        }
        atomic_store_explicit(&g_state.mic_read_pos, r + from_ring, memory_order_release);

        /* Smooth fade-out on underrun to avoid clicks/pops. */
        uint32_t rem = inIOBufferFrameSize - from_ring;
        if (rem > 0) {
            uint32_t fade = (rem < 32u) ? rem : 32u;
            for (uint32_t i = 0; i < fade; ++i) {
                float factor = 1.0f - ((float)(i + 1u) / (float)(fade + 1u));
                out[from_ring + i] = last * factor;
            }
            if (rem > fade) {
                memset(&out[from_ring + fade], 0, (rem - fade) * sizeof(float));
            }
            last = (fade == 32u) ? 0.0f : (last * (1.0f - ((float)fade / 33.0f)));
        }
        g_state.mic_last_sample = last;
        return kAudioHardwareNoError;
    }

    if (inDeviceObjectID == kObjSpkDevice && inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        const float* in = (const float*)ioMainBuffer;
        uint32_t muted = atomic_load_explicit(&g_state.spk_muted, memory_order_relaxed);
        float gain = muted ? 0.0f : BitsToFloat(atomic_load_explicit(&g_state.spk_volume_raw, memory_order_relaxed));

        uint64_t w = atomic_load_explicit(&g_state.spk_write_pos, memory_order_relaxed);
        uint64_t r = atomic_load_explicit(&g_state.spk_read_pos, memory_order_acquire);
        uint64_t used = (w >= r) ? (w - r) : 0;
        uint64_t free_space = (used < kRingFrames - 1u) ? ((kRingFrames - 1u) - used) : 0;
        uint32_t to_write = (inIOBufferFrameSize <= free_space) ? inIOBufferFrameSize : (uint32_t)free_space;

        for (uint32_t i = 0; i < to_write; ++i) {
            uint32_t dst_idx = (uint32_t)((w + i) & kRingMask) * kSpkChannels;
            g_state.spk_ring[dst_idx + 0] = FloatToInt16(in[i * kSpkChannels + 0] * gain);
            g_state.spk_ring[dst_idx + 1] = FloatToInt16(in[i * kSpkChannels + 1] * gain);
        }
        if (to_write > 0) {
            atomic_store_explicit(&g_state.spk_write_pos, w + to_write, memory_order_release);
        }
        return kAudioHardwareNoError;
    }

    return kAudioHardwareNoError;
}

static OSStatus Driver_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}
