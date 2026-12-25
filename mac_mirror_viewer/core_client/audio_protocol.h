#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace mac_mirror {

// ============================================================================
// Mac Mirror Audio v1 (MMA1) Binary TCP Stream Protocol
// ============================================================================
// Canonical stream formats:
//   - Microphone (Windows -> Mac): 48000 Hz, 1ch Mono,   PCM16 / 4:1 IMA ADPCM
//   - Speaker    (Mac -> Windows): 48000 Hz, 2ch Stereo, PCM16 / 4:1 IMA ADPCM

namespace audio_proto {

static constexpr uint16_t kDefaultAudioPort = 5902;
static constexpr uint32_t kSampleRate = 48000;
static constexpr uint8_t kMicChannels = 1;
static constexpr uint8_t kSpeakerChannels = 2;
static constexpr size_t kFrameChunk20Ms = 960;  // 20 ms at 48 kHz
static constexpr size_t kHandshakeSize = 8;
static constexpr size_t kPacketHeaderSize = 8;
static constexpr uint16_t kMaxPayloadBytes = 16384;

static constexpr uint8_t kMagic[4] = {'M', 'M', 'A', '1'};

// Handshake & control flags
static constexpr uint8_t kFlagSpeaker = 0x01;
static constexpr uint8_t kFlagMic     = 0x02;
static constexpr uint8_t kFlagAdpcm   = 0x04;
// Server -> Client control flags (in kPktControl payload byte 0)
static constexpr uint8_t kServerFlagMicDemand    = 0x01;  // A Mac app is actively recording from Mac Mirror Microphone
static constexpr uint8_t kServerFlagSpkActive    = 0x02;  // A Mac app is playing to Mac Mirror Speaker
static constexpr uint8_t kServerFlagMicDrvReady  = 0x04;  // Mac Mirror Microphone driver installed
static constexpr uint8_t kServerFlagSpkDrvReady  = 0x08;  // Mac Mirror Speaker driver installed

enum class PacketType : uint8_t {
    SpeakerPcm16 = 0x01,
    MicPcm16     = 0x02,
    SpeakerAdpcm = 0x03,
    MicAdpcm     = 0x04,
    Control      = 0x05,
    Keepalive    = 0x06,
};

struct Handshake {
    uint8_t flags = 0;
    uint8_t mic_channels = kMicChannels;
    uint8_t spk_channels = kSpeakerChannels;
    uint8_t reserved = 0;
};

struct PacketHeader {
    PacketType type = PacketType::Keepalive;
    uint8_t flags = 0;
    uint16_t payload_len = 0;
    uint32_t seq = 0;
};

void EncodeHandshake(const Handshake& hs, uint8_t out[kHandshakeSize]) noexcept;
bool DecodeHandshake(const uint8_t in[kHandshakeSize], Handshake* out) noexcept;

void EncodePacketHeader(const PacketHeader& hdr, uint8_t out[kPacketHeaderSize]) noexcept;
bool DecodePacketHeader(const uint8_t in[kPacketHeaderSize], PacketHeader* out) noexcept;

// ============================================================================
// Self-Contained 4:1 IMA ADPCM Codec (Exact Parity with Swift AudioBridge)
// ============================================================================

struct ImaAdpcmState {
    int32_t step_index[2] = {0, 0};

    void Reset() noexcept {
        step_index[0] = 0;
        step_index[1] = 0;
    }
};

// Encodes `frame_count` interleaved PCM16 frames (`channels` in {1, 2}) into a self-contained
// ADPCM packet payload:
//   [0..1]       uint16_t frame_count (LE)
//   [2..2+4*C-1] per-channel { int16_t first_sample (LE), uint8_t step_index, uint8_t reserved }
//   [2+4*C..]    packed 4-bit nibbles for frames 1..frame_count-1 (low nibble first)
bool EncodeImaAdpcm(const int16_t* pcm,
                    size_t frame_count,
                    uint8_t channels,
                    ImaAdpcmState* state,
                    std::vector<uint8_t>* out_bytes);

bool DecodeImaAdpcm(const uint8_t* data,
                    size_t data_len,
                    uint8_t channels,
                    std::vector<int16_t>* out_pcm);

// Returns true if all samples in `pcm` are at or below `threshold` amplitude (silence/VAD helper).
bool IsSilentPcm16(const int16_t* pcm, size_t sample_count, int16_t threshold = 16) noexcept;

// ============================================================================
// Lightweight Linear Resampler + Channel/Format Converter
// ============================================================================

// Converts arbitrary interleaved float32 (or int16) input to 48 kHz Mono PCM16 (for Windows mic capture).
void ConvertFloatToMono48kPcm16(const float* src,
                                size_t src_frames,
                                uint32_t src_rate,
                                uint16_t src_channels,
                                std::vector<int16_t>* out_mono);

void ConvertPcm16ToMono48kPcm16(const int16_t* src,
                                size_t src_frames,
                                uint32_t src_rate,
                                uint16_t src_channels,
                                std::vector<int16_t>* out_mono);

// Converts 48 kHz Stereo PCM16 to arbitrary interleaved float32 output (for Windows speaker render).
void ConvertStereo48kPcm16ToFloat(const int16_t* src_stereo,
                                  size_t src_frames,
                                  uint32_t dst_rate,
                                  uint16_t dst_channels,
                                  std::vector<float>* out_float);

// ============================================================================
// Bounded Audio Jitter Ring Buffer (Thread-Safe, Drift Catch-Up & Fade-Out)
// ============================================================================

class AudioJitterBuffer {
public:
    AudioJitterBuffer(uint8_t channels,
                      size_t capacity_frames = 14400,      // 300 ms at 48 kHz
                      size_t max_latency_frames = 5760,    // 120 ms catch-up trigger
                      size_t target_latency_frames = 1920  // 40 ms target playout depth
    );

    void Clear();
    void Push(const int16_t* interleaved_pcm, size_t frame_count);

    // Pops up to `frame_count` frames into `out_pcm`. On underrun, smoothly fades the last sample
    // to silence over 32 frames so speaker playback never clicks or pops.
    // Returns the number of real frames popped from the buffer (remainder is faded/zeroed).
    size_t Pop(int16_t* out_pcm, size_t frame_count);

    size_t QueuedFrames() const;
    uint8_t channels() const noexcept { return channels_; }

private:
    uint8_t channels_ = 2;
    size_t capacity_frames_ = 0;
    size_t max_latency_frames_ = 0;
    size_t target_latency_frames_ = 0;
    mutable std::mutex mutex_;
    std::vector<int16_t> buf_;
    size_t read_pos_ = 0;
    size_t write_pos_ = 0;
    size_t count_ = 0;
    bool primed_ = false;
    std::array<int16_t, 2> last_sample_{0, 0};
};

}  // namespace audio_proto
}  // namespace mac_mirror
