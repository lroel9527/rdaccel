#include "audio/microphone.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "audio/audio_source.h"
#include "audio/sender.h"
#include "capture/capturer.h"

namespace rdacore::audio {
namespace {

constexpr uint64_t kDeafAfterUs = 3'000'000;
constexpr float kVoiceDb = -55;  // the mean level of a block that may be a voice, far off or quiet
constexpr uint64_t kFirstLevelUs = 5'000'000;

float Db(double sum, uint64_t count) {
  return count == 0 ? -120.0f : static_cast<float>(std::max(-120.0, 10 * std::log10(sum / static_cast<double>(count) + 1e-20)));
}

// The test loop's left channel.
class TestMicrophone final : public Microphone {
 public:
  explicit TestMicrophone(MicrophoneFn sound) : mix_(std::move(sound), capture::MonotonicMicros()), source_(CreateTestSource()) {
    source_->Start({}, [this](const float* both, size_t frames, uint64_t t) {
      mono_.resize(frames);
      for (size_t i = 0; i < frames; ++i) mono_[i] = both[2 * i];
      mix_.Give(MicrophoneMix::From::kPlain, mono_.data(), frames, t);
    }, nullptr);
  }
  ~TestMicrophone() override { source_->Stop(); }
  MicrophoneStatus status() const override {
    MicrophoneStatus s = mix_.status();
    s.state = MicrophoneState::kRunning;
    s.message = "test signal";
    return s;
  }

 private:
  MicrophoneMix mix_;
  std::vector<float> mono_;
  std::unique_ptr<Source> source_;
};

}  // namespace

std::unique_ptr<Microphone> OpenTestMicrophone(MicrophoneFn sound) {
  return std::make_unique<TestMicrophone>(std::move(sound));
}

bool NullInputForced() {
  const char* v = std::getenv("RDACCEL_AUDIO_NULL_INPUT");
  return v && v[0] != '\0' && std::strcmp(v, "0") != 0;
}

void MicrophoneMix::Give(From from, const float* mono, size_t frames, uint64_t time_us) {
  if (frames == 0) return;
  const bool sound = std::any_of(mono, mono + frames, [](float v) { return std::fabs(v) >= kSilenceThreshold; });
  const uint64_t end = time_us + frames * 1'000'000 / kSampleRate;
  {
    std::lock_guard<std::mutex> l(mu_);
    if (from == From::kProcessed && !processed_) {
      processing_ = true;
      if (!sound) return;
      processed_ = true;
      skip_until_ = heard_until_;
      cancel_start_ms_ = static_cast<int32_t>((end - std::min(end, opened_us_)) / 1000);
    }
    if (from == From::kPlain) {
      if (processed_) return;
      if (processing_) {
        double sum = 0;
        for (size_t i = 0; i < frames; ++i) sum += static_cast<double>(mono[i]) * mono[i];
        if (Db(sum, frames) >= kVoiceDb) missed_us_ += end - time_us;
        deaf_ = missed_us_ >= kDeafAfterUs;
      }
    }
    // The two overlap where one takes over: nothing goes out twice. (Only
    // there: the times of one input's blocks are not exact to the sample.)
    if (time_us < skip_until_) {
      const size_t again = std::min<size_t>(frames, (skip_until_ - time_us) * kSampleRate / 1'000'000);
      mono += again;
      frames -= again;
      time_us += again * 1'000'000 / kSampleRate;
      if (frames == 0) return;
    } else {
      skip_until_ = 0;
    }
    heard_until_ = end;
    if (sound && start_ms_ < 0) start_ms_ = static_cast<int32_t>((end - std::min(end, opened_us_)) / 1000);
    if (start_ms_ >= 0) {  // (all zeros until then: a device on its way, or no permission)
      double sum = 0;
      for (size_t i = 0; i < frames; ++i) sum += static_cast<double>(mono[i]) * mono[i];
      const bool early = end - std::min(end, opened_us_) < static_cast<uint64_t>(start_ms_) * 1000 + kFirstLevelUs;
      (early ? first_sum_ : sum_) += sum;
      (early ? first_count_ : count_) += frames;
    }
  }
  out_(mono, frames, time_us);
}

void MicrophoneMix::StartOver() {
  std::lock_guard<std::mutex> l(mu_);
  processed_ = processing_ = deaf_ = false;
  missed_us_ = skip_until_ = 0;
}

bool MicrophoneMix::processed() const {
  std::lock_guard<std::mutex> l(mu_);
  return processed_;
}

bool MicrophoneMix::processing_is_deaf() const {
  std::lock_guard<std::mutex> l(mu_);
  return deaf_;
}

MicrophoneStatus MicrophoneMix::status() const {
  std::lock_guard<std::mutex> l(mu_);
  MicrophoneStatus s;
  s.cancels_echo = processed_;
  s.start_ms = start_ms_;
  s.cancel_start_ms = cancel_start_ms_;
  s.first_level_db = Db(first_sum_, first_count_);
  s.level_db = Db(sum_, count_);
  return s;
}

}  // namespace rdacore::audio
