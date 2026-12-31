#pragma once

// This computer's microphone, for the viewer's voice (3.11): open for exactly
// as long as the object lives, closed the moment it goes.
//
// On macOS (platform/mac/microphone.mm) the default input device is opened
// twice over: as it is, which takes a moment, and through the system's voice
// processing, which takes the sound this computer plays out of what the
// microphone hears, but needs seconds to start. The first is what is heard
// until the second has something to give (MicrophoneMix).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rdacore::audio {

// 48 kHz, one channel; time_us: when the first sample was captured
// (capture::MonotonicMicros' clock). On the microphone's own thread, one call
// at a time; never on a real-time thread.
using MicrophoneFn = std::function<void(const float* mono, size_t frames, uint64_t time_us)>;

enum class MicrophoneState : int32_t {
  kStarting = 1,
  kRunning = 2,   // sound comes
  kNoDevice = 3,  // this computer has none now; it goes on when there is one
  kFailed = 4,    // see message; tried again every 2 s
};

struct MicrophoneStatus {
  MicrophoneState state = MicrophoneState::kStarting;
  bool cancels_echo = false;     // what is heard comes through the voice processing
  int32_t start_ms = -1;         // from opening it to the first sound; -1 = not yet
  int32_t cancel_start_ms = -1;  // ... to the voice processing taking over
  float first_level_db = -120;   // the mean level of the first 5 seconds, dBFS
  float level_db = -120;         // ... and of all after them
  std::string message;
};

struct MicrophoneConfig {
  bool cancel_echo = true;
};

class Microphone {
 public:
  // Closes it. No call of the MicrophoneFn runs after this returns.
  virtual ~Microphone() = default;
  virtual MicrophoneStatus status() const = 0;
};

// The default input device; follows it when it changes. Always gives one:
// what goes wrong is in its status. The application sees to the permission
// (without it macOS gives silence).
std::unique_ptr<Microphone> OpenDefaultMicrophone(const MicrophoneConfig& config, MicrophoneFn sound);
// A computed signal (test_signal.h) in real time; opens no device.
std::unique_ptr<Microphone> OpenTestMicrophone(MicrophoneFn sound);
// The environment forces the test signal (RDACCEL_AUDIO_NULL_INPUT=1):
// nothing a test does can open a real microphone.
bool NullInputForced();

// Which of the two is heard, and what the status says of it. Give() from one
// thread; the rest from any.
class MicrophoneMix {
 public:
  enum class From { kPlain, kProcessed };

  MicrophoneMix(MicrophoneFn out, uint64_t opened_us) : out_(std::move(out)), opened_us_(opened_us) {}

  void Give(From from, const float* mono, size_t frames, uint64_t time_us);
  // The devices are being opened anew: the plain one is heard again.
  void StartOver();
  // The voice processing is what is heard: the plain one can be closed.
  bool processed() const;
  // It has given nothing but silence during 3 s in which the plain one heard
  // something as loud as a voice: it does not work here. (Silence in a quiet
  // room is no fault: it takes noise out too.)
  bool processing_is_deaf() const;
  // state and message are the owner's to fill in.
  MicrophoneStatus status() const;

 private:
  MicrophoneFn out_;
  const uint64_t opened_us_;
  mutable std::mutex mu_;
  bool processed_ = false;
  uint64_t heard_until_ = 0;  // the time up to which sound went out
  uint64_t skip_until_ = 0;   // where one takes over from the other: heard already up to here
  bool processing_ = false;   // the processed input gives something, silence so far
  uint64_t missed_us_ = 0;    // how long a voice was heard without it
  bool deaf_ = false;
  int32_t start_ms_ = -1, cancel_start_ms_ = -1;
  double first_sum_ = 0, sum_ = 0;
  uint64_t first_count_ = 0, count_ = 0;
};

}  // namespace rdacore::audio
