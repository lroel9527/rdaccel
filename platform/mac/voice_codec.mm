// The voice's codec (audio/voice_codec.h) on macOS: the Opus that comes with
// the system, through AudioToolbox's AudioConverter.

#include <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "audio/audio_packet.h"
#include "audio/audio_source.h"
#include "audio/voice_codec.h"

namespace rdacore::audio {
namespace {

// What the input procedures answer when they have given everything: the
// converter keeps what it has and goes on with the next call.
constexpr OSStatus kNoMoreNow = 'none';

const AudioStreamBasicDescription kPcm = {
    kSampleRate, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked, sizeof(float), 1, sizeof(float), 1, 32, 0};

AudioStreamBasicDescription Opus() {
  AudioStreamBasicDescription f{};
  f.mSampleRate = kSampleRate;
  f.mFormatID = kAudioFormatOpus;
  f.mFramesPerPacket = kVoiceFrame;
  f.mChannelsPerFrame = 1;
  return f;
}

std::string Failed(const char* what, OSStatus st) {
  return std::string("the system's Opus ") + what + " is not available (" + std::to_string(st) + ")";
}

class Encoder final : public VoiceEncoder {
 public:
  explicit Encoder(AudioConverterRef c) : c_(c) { SetBitrate(kVoiceBitrate); }
  ~Encoder() override { AudioConverterDispose(c_); }

  size_t Encode(const float* mono, std::span<uint8_t> out) override {
    Samples in{mono, kVoiceFrame};
    AudioBufferList list{1, {{1, static_cast<UInt32>(out.size()), out.data()}}};
    AudioStreamPacketDescription d{};
    UInt32 packets = 1;
    AudioConverterFillComplexBuffer(c_, &Give, &in, &packets, &list, &d);
    return packets == 1 ? d.mDataByteSize : 0;
  }
  void SetBitrate(int bps) override {
    const auto v = static_cast<UInt32>(bps);
    AudioConverterSetProperty(c_, kAudioConverterEncodeBitRate, sizeof(v), &v);
  }
  void Reset() override { AudioConverterReset(c_); }

 private:
  struct Samples {
    const float* p;
    UInt32 left;
  };
  static OSStatus Give(AudioConverterRef, UInt32* n, AudioBufferList* data, AudioStreamPacketDescription**, void* user) {
    auto* in = static_cast<Samples*>(user);
    if (in->left == 0) {
      *n = 0;
      return kNoMoreNow;
    }
    *n = std::min(*n, in->left);
    data->mBuffers[0] = {1, *n * static_cast<UInt32>(sizeof(float)), const_cast<float*>(in->p)};
    in->p += *n;
    in->left -= *n;
    return noErr;
  }

  AudioConverterRef c_;
};

class Decoder final : public FrameDecoder {
 public:
  explicit Decoder(AudioConverterRef c) : c_(c), mono_(kVoiceFrame) { last_.reserve(kMaxOpusFrame); }
  ~Decoder() override { AudioConverterDispose(c_); }

  // The converter was made for 20 ms packets of one frame: RFC 6716, 3.1.
  int Samples(std::span<const uint8_t> p) const override {
    if (p.empty() || (p[0] & 3) != 0 || (p[0] & 4) != 0) return 0;  // several frames; two channels
    const int config = p[0] >> 3;
    const bool ms20 = config < 12 ? config % 4 == 1 : config < 16 ? config % 2 == 1 : config % 4 == 3;
    return ms20 ? kVoiceFrame : 0;
  }

  int Decode(std::span<const uint8_t> p, float* pcm, int room) override {
    if (Samples(p) == 0) return 0;
    last_.assign(p.begin(), p.end());
    gain_ = 1;
    return One(pcm, room);
  }

  // There is no concealment to ask the system for: the last packet once
  // more, half as loud each time.
  int Conceal(float* pcm, int frames) override {
    frames = std::min(frames, kVoiceFrame);
    gain_ *= 0.5f;
    if (last_.empty() || One(pcm, frames) <= 0) std::fill_n(pcm, static_cast<size_t>(frames) * kChannels, 0.0f);
    return frames;
  }

  void Limit(float* pcm, int frames) override {
    for (int i = 0; i < frames * kChannels; ++i) pcm[i] = std::clamp(pcm[i], -1.0f, 1.0f);
  }

  void Reset() override {
    AudioConverterReset(c_);
    last_.clear();
    gain_ = 1;
  }

 private:
  struct Packet {
    const std::vector<uint8_t>* bytes;
    AudioStreamPacketDescription d;
    bool given;
  };
  static OSStatus Give(AudioConverterRef, UInt32* n, AudioBufferList* data, AudioStreamPacketDescription** d, void* user) {
    auto* in = static_cast<Packet*>(user);
    if (in->given) {
      *n = 0;
      return kNoMoreNow;
    }
    in->given = true;
    *n = 1;
    const auto size = static_cast<UInt32>(in->bytes->size());
    data->mBuffers[0] = {1, size, const_cast<uint8_t*>(in->bytes->data())};
    in->d = {0, 0, size};
    if (d) *d = &in->d;
    return noErr;
  }

  // last_, times gain_, on both channels.
  int One(float* pcm, int room) {
    Packet in{&last_, {}, false};
    AudioBufferList list{1, {{1, static_cast<UInt32>(mono_.size() * sizeof(float)), mono_.data()}}};
    UInt32 n = kVoiceFrame;
    AudioConverterFillComplexBuffer(c_, &Give, &in, &n, &list, nullptr);
    if (n == 0) return 0;
    // The first packet may come out short, by the encoder's delay: that part
    // is missing at its beginning.
    const int missing = kVoiceFrame - static_cast<int>(n);
    const int frames = std::min(room, kVoiceFrame);
    for (int i = 0; i < frames; ++i) {
      const float v = i < missing ? 0.0f : mono_[static_cast<size_t>(i - missing)] * gain_;
      for (int c = 0; c < kChannels; ++c) pcm[i * kChannels + c] = v;
    }
    return frames;
  }

  AudioConverterRef c_;
  std::vector<float> mono_;
  std::vector<uint8_t> last_;
  float gain_ = 1;
};

}  // namespace

std::unique_ptr<VoiceEncoder> CreateVoiceEncoder(std::string* error) {
  const AudioStreamBasicDescription opus = Opus();
  AudioConverterRef c = nullptr;
  if (const OSStatus st = AudioConverterNew(&kPcm, &opus, &c); st != noErr) {
    if (error) *error = Failed("encoder", st);
    return nullptr;
  }
  return std::make_unique<Encoder>(c);
}

std::unique_ptr<FrameDecoder> CreateVoiceDecoder(std::string* error) {
  const AudioStreamBasicDescription opus = Opus();
  AudioConverterRef c = nullptr;
  if (const OSStatus st = AudioConverterNew(&opus, &kPcm, &c); st != noErr) {
    if (error) *error = Failed("decoder", st);
    return nullptr;
  }
  return std::make_unique<Decoder>(c);
}

}  // namespace rdacore::audio
