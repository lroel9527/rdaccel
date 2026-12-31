#include "audio/voice_sender.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "audio/audio_source.h"
#include "audio/sender.h"

namespace rdacore::audio {
namespace {

constexpr int kTailMs = 200;  // of silence, before nothing is sent any more
// More than this without samples is a gap: the microphone was opened anew,
// or missed a turn.
constexpr uint64_t kGapUs = 40'000;
constexpr double kRedOn = 0.01, kRedOff = 0.003;
constexpr uint64_t kRedOffAfterUs = 30'000'000;

bool Silent(const std::vector<float>& p) {
  return std::all_of(p.begin(), p.end(), [](float v) { return std::fabs(v) < kSilenceThreshold; });
}

}  // namespace

VoiceSender::VoiceSender(SendFn send, std::unique_ptr<VoiceEncoder> encoder)
    : send_(std::move(send)), encoder_(std::move(encoder)), frame_(kVoiceFrame, 0.0f), coded_(kMaxOpusFrame) {}

VoiceSenderStats VoiceSender::stats() const { return {packets_, bytes_, frames_gated_, red_bytes_}; }

void VoiceSender::Push(const float* mono, size_t frames, uint64_t time_us) {
  if (frames == 0) return;
  if (origin_ == 0) origin_ = std::max<uint64_t>(time_us, 1);
  if (next_time_ != 0 && time_us > next_time_ + kGapUs) End();
  next_time_ = time_us + frames * 1'000'000 / kSampleRate;
  for (size_t done = 0; done < frames;) {
    if (fill_ == 0) frame_time_ = time_us + done * 1'000'000 / kSampleRate;
    const size_t n = std::min(frames - done, frame_.size() - fill_);
    std::memcpy(frame_.data() + fill_, mono + done, n * sizeof(float));
    fill_ += n;
    done += n;
    if (fill_ == frame_.size()) Frame(/*last=*/false);
  }
}

void VoiceSender::End() {
  next_time_ = 0;
  if (sending_) {
    // What is there, and silence behind it: the packet with END on it.
    std::fill(frame_.begin() + static_cast<std::ptrdiff_t>(fill_), frame_.end(), 0.0f);
    Frame(/*last=*/true);
  }
  fill_ = 0;
}

void VoiceSender::ConsiderRed(uint64_t now) {
  const double loss = loss_;
  if (loss >= kRedOn) {
    red_on_ = true;
    low_loss_since_ = 0;
  } else if (loss >= kRedOff) {
    low_loss_since_ = 0;
  } else if (red_on_) {
    if (low_loss_since_ == 0) low_loss_since_ = now;
    if (now - low_loss_since_ >= kRedOffAfterUs) red_on_ = false;
  }
}

void VoiceSender::Frame(bool last) {
  fill_ = 0;
  const bool silent = Silent(frame_);
  if (!sending_) {
    if (silent) {
      ++frames_gated_;
      return;
    }
    // Where this is on the sender's time line; never before what was sent.
    const auto at = static_cast<uint32_t>((frame_time_ - std::min(frame_time_, origin_)) * kSampleRate / 1'000'000);
    if (spurt_ == 0 || static_cast<int32_t>(at - ts_) > 0) ts_ = at;
    sending_ = true;
    ++spurt_;
    silent_ms_ = 0;
    before_.clear();
    encoder_->Reset();
  }
  silent_ms_ = silent ? silent_ms_ + kVoiceFrame / 48 : 0;
  if (const int want = bitrate_; want != applied_bitrate_) {
    encoder_->SetBitrate(want);
    applied_bitrate_ = want;
  }
  ConsiderRed(frame_time_);

  const uint32_t ts = ts_;
  ts_ += kVoiceFrame;
  const bool end = last || silent_ms_ >= kTailMs;
  const size_t n = encoder_->Encode(frame_.data(), coded_);
  if (end) sending_ = false;
  if (n == 0) {
    before_.clear();
    return;
  }
  Packet p;
  const bool red = red_on_ && !before_.empty();
  p.flags = static_cast<uint8_t>((red ? kFlagRed : 0) | (end ? kFlagEnd : 0));
  p.spurt = spurt_;
  p.seq = seq_++;
  p.ts = ts;
  if (red) p.red = before_;
  p.main = std::span<const uint8_t>(coded_.data(), n);
  if (EncodePacket(p, packet_)) {
    send_(packet_);
    ++packets_;
    bytes_ += packet_.size();
    if (red) red_bytes_ += 2 + before_.size();
  }
  before_.assign(coded_.begin(), coded_.begin() + static_cast<std::ptrdiff_t>(n));
}

}  // namespace rdacore::audio
