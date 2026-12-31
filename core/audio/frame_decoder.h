#pragma once

// What turns the Opus data of one sound packet back into samples, for the
// jitter buffer (receiver.h). Two kinds: libopus for the host's sound, and
// the system's own Opus for the viewer's voice (voice_codec.h). Both sides
// of a connection may use either: the data is the same format.
//
// 48 kHz, stereo, interleaved float, whatever was coded. One caller at a
// time.

#include <cstdint>
#include <memory>
#include <span>

namespace rdacore::audio {

class FrameDecoder {
 public:
  virtual ~FrameDecoder() = default;
  // How many frames (samples per channel) the packet holds; 0 or less: it is
  // nothing this decoder takes.
  virtual int Samples(std::span<const uint8_t> packet) const = 0;
  // Decodes into `pcm`, which has room for `room` frames. How many came out;
  // 0 or less: nothing (it is treated as lost).
  virtual int Decode(std::span<const uint8_t> packet, float* pcm, int room) = 0;
  // Something in the place of `frames` that did not come. How many came out.
  virtual int Conceal(float* pcm, int frames) = 0;
  // Brings what was decoded into the range -1..1, without a click where one
  // block meets the next.
  virtual void Limit(float* pcm, int frames) = 0;
  // Forgets what came before.
  virtual void Reset() = 0;
};

// libopus. Throws std::runtime_error if it cannot be created.
std::unique_ptr<FrameDecoder> CreateLibopusDecoder();

}  // namespace rdacore::audio
