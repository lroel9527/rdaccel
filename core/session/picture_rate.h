#pragma once

// How many pictures a second an encoder really gets, for
// IHevcEncoder::SetFrameRate (HostOptions::text_min_fps says why).

#include <cstdint>
#include <deque>

namespace rdacore::session {

class PictureRate {
 public:
  // A picture captured at `now_us` is about to be coded. Returns how many
  // there were in the second that ends with it, itself included.
  int Count(uint64_t now_us) {
    if (!at_.empty() && now_us < at_.back()) at_.clear();  // another clock
    at_.push_back(now_us);
    while (at_.front() + kWindowUs <= now_us) at_.pop_front();
    return static_cast<int>(at_.size());
  }

 private:
  static constexpr uint64_t kWindowUs = 1'000'000;
  std::deque<uint64_t> at_;
};

}  // namespace rdacore::session
