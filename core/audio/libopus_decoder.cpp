#include <opus.h>

#include <stdexcept>

#include "audio/audio_source.h"
#include "audio/frame_decoder.h"

namespace rdacore::audio {
namespace {

class LibopusDecoder final : public FrameDecoder {
 public:
  LibopusDecoder() {
    int err = 0;
    dec_ = opus_decoder_create(kSampleRate, kChannels, &err);
    if (!dec_ || err != OPUS_OK) throw std::runtime_error("cannot create the Opus decoder");
  }
  ~LibopusDecoder() override { opus_decoder_destroy(dec_); }

  int Samples(std::span<const uint8_t> p) const override {
    return opus_packet_get_nb_samples(p.data(), static_cast<opus_int32>(p.size()), kSampleRate);
  }
  int Decode(std::span<const uint8_t> p, float* pcm, int room) override {
    return opus_decode_float(dec_, p.data(), static_cast<opus_int32>(p.size()), pcm, room, 0);
  }
  int Conceal(float* pcm, int frames) override { return opus_decode_float(dec_, nullptr, 0, pcm, frames, 0); }
  void Limit(float* pcm, int frames) override { opus_pcm_soft_clip(pcm, frames, kChannels, softclip_); }
  void Reset() override {
    opus_decoder_ctl(dec_, OPUS_RESET_STATE);
    softclip_[0] = softclip_[1] = 0;
  }

 private:
  OpusDecoder* dec_ = nullptr;
  float softclip_[2] = {};
};

}  // namespace

std::unique_ptr<FrameDecoder> CreateLibopusDecoder() { return std::make_unique<LibopusDecoder>(); }

}  // namespace rdacore::audio
