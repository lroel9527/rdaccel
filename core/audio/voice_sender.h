#pragma once

// The viewer's voice, from the microphone's samples to packets
// (audio_packet.h), one transport datagram each (3.11):
//
//   48 kHz mono float -> 20 ms frames -> the system's Opus (voice_codec.h)
//   -> packet -> SendFn
//
//   * Everything the microphone gives is sent, a quiet room too: what tells
//     a voice from a room reliably has yet to be measured on real
//     microphones, and a word cut off is worse than the traffic
//     (rdmachine's docs/microphone.md, appendix B). Only real silence is
//     not: after 200 ms below the smallest step of 16-bit sound (as the
//     host's sound, sender.h) nothing goes until there is sound again.
//   * A new spurt when sound comes back, when the microphone was opened, or
//     after a gap in what it gives: positions follow the time of capture
//     there, so the receiver sees how long nothing came.
//   * End(): the microphone was closed. The last packet carries END and the
//     receiver stops without taking it for a loss.
//   * RED (the frame before once more) on every packet while the path loses
//     1% or more; off again after 30 s below 0.3%.
//
// Push and End: one at a time. SetBitrate, SetLoss and stats: any thread.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "audio/audio_packet.h"
#include "audio/voice_codec.h"

namespace rdacore::audio {

struct VoiceSenderStats {  // cumulative
  uint64_t packets = 0, bytes = 0;  // sent; bytes = whole packets, header included
  uint64_t frames_gated = 0;        // not sent: silence
  uint64_t red_bytes = 0;           // of `bytes`, copies of the frame before
};

class VoiceSender {
 public:
  using SendFn = std::function<bool(std::span<const uint8_t>)>;
  VoiceSender(SendFn send, std::unique_ptr<VoiceEncoder> encoder);

  // time_us: when the first sample was captured.
  void Push(const float* mono, size_t frames, uint64_t time_us);
  void End();

  void SetBitrate(int bps) { bitrate_ = bps; }  // from the next frame
  // About once a second: the real loss over the last 5 seconds.
  void SetLoss(double fraction) { loss_ = fraction; }
  VoiceSenderStats stats() const;

 private:
  void Frame(bool last);
  void ConsiderRed(uint64_t now);

  SendFn send_;
  std::unique_ptr<VoiceEncoder> encoder_;
  std::vector<float> frame_;
  size_t fill_ = 0;
  uint64_t frame_time_ = 0;  // of frame_'s first sample
  uint64_t next_time_ = 0;   // when the next pushed sample is due; 0 = none yet
  uint64_t origin_ = 0;      // the time position 0 stands for
  uint32_t ts_ = 0;          // the next frame's position, within a spurt
  bool sending_ = false;     // within a spurt
  int silent_ms_ = 0;
  uint8_t spurt_ = 0;
  uint16_t seq_ = 0;
  int applied_bitrate_ = kVoiceBitrate;
  bool red_on_ = false;
  uint64_t low_loss_since_ = 0;
  std::vector<uint8_t> before_;  // the frame before, coded; empty = none to copy
  std::vector<uint8_t> coded_, packet_;

  std::atomic<int> bitrate_{kVoiceBitrate};
  std::atomic<double> loss_{0};
  std::atomic<uint64_t> packets_{0}, bytes_{0}, frames_gated_{0}, red_bytes_{0};
};

}  // namespace rdacore::audio
