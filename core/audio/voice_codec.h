#pragma once

// The viewer's voice (3.11): 48 kHz, one channel, 20 ms a frame, coded and
// decoded by the system's own Opus (macOS: AudioToolbox's AudioConverter,
// platform/mac/voice_codec.mm). The packets are ordinary Opus: measured next
// to libopus at 32 kbps, it is as close to the original, with less delay
// (4 ms), and each side reads the other's packets.
//
// Not for real-time threads: Apple promises that only for conversions
// between uncompressed formats.

#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "audio/frame_decoder.h"

namespace rdacore::audio {

inline constexpr int kVoiceFrame = 960;  // samples: 20 ms
inline constexpr int kVoiceBitrate = 32'000;

class VoiceEncoder {
 public:
  virtual ~VoiceEncoder() = default;
  // One frame of kVoiceFrame samples into `out`; how many bytes (0: none).
  virtual size_t Encode(const float* mono, std::span<uint8_t> out) = 0;
  // From the next frame.
  virtual void SetBitrate(int bps) = 0;
  // Forgets what came before.
  virtual void Reset() = 0;
};

// Null with `error` where the system has none.
std::unique_ptr<VoiceEncoder> CreateVoiceEncoder(std::string* error);
// Takes 20 ms packets only, of one channel; gives them on both.
std::unique_ptr<FrameDecoder> CreateVoiceDecoder(std::string* error);

}  // namespace rdacore::audio
