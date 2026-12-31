// This Mac's microphone (audio/microphone.h), open while the object lives.
//
//   Plain input: an IOProc on the default input device. It is there within a
//   fraction of a second.
//   Voice processing: Apple's kAudioUnitSubType_VoiceProcessingIO, which
//   takes what this Mac plays out of what the microphone hears. Making the
//   first one takes seconds (over 3 s in Firefox's experience), so it
//   starts behind the plain input and takes over once it gives sound
//   (MicrophoneMix); then the plain input is closed.
//
// The unit only listens: its output side is switched off, and what this
// computer plays goes on through the players it has. (Played through the
// unit, sound comes out in mono and thin.) It lowers other sound while it
// runs; that is set to the least there is.
//
// Threads: the real-time callbacks copy into a ring and signal. The sound
// thread brings what they left to 48 kHz and hands it to MicrophoneMix. The
// builder opens, watches and closes the devices, one step at a time; it alone
// may be stuck for seconds in the making of the unit, so closing does not
// wait for it: the plain input stops at once, no more sound is handed on, and
// the builder puts away the rest when it comes back.
//
// Opened anew when the default input or output changes, when the sound
// service has restarted, when a device stops giving anything for 2 s, and when
// the unit says that its device is no more what it was (a Bluetooth headset
// on its way into its call mode).

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <Foundation/Foundation.h>
#include <mach/mach.h>
#include <mach/semaphore.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/audio_source.h"
#include "audio/microphone.h"
#include "capture/capturer.h"
#include "log/log.h"
#include "mac/audio_tap.h"

namespace rdacore::audio {
namespace {

using capture::MonotonicMicros;

constexpr uint64_t kNothingForUs = 2'000'000;  // a device that gives nothing this long is opened anew
constexpr uint64_t kRetryUs = 2'000'000;
constexpr uint64_t kSettleUs = 300'000;  // several changes at once count once
constexpr AudioUnitElement kInputBus = 1, kOutputBus = 0;

AudioObjectPropertyAddress Addr(AudioObjectPropertySelector sel, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  return {sel, scope, kAudioObjectPropertyElementMain};
}

AudioObjectID DefaultDevice(AudioObjectPropertySelector which) {
  const auto a = Addr(which);
  AudioObjectID id = kAudioObjectUnknown;
  UInt32 size = sizeof(id);
  return AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, &id) == noErr ? id : kAudioObjectUnknown;
}

std::string Code(OSStatus st) { return std::to_string(st); }

// One channel of samples on their way from a real-time callback (the only
// writer) to the sound thread (the only reader), with the time of each block.
class Intake {
 public:
  explicit Intake(double rate) : rate_(rate), samples_(static_cast<size_t>(rate) + 1), blocks_(1024) {
    if (rate == kSampleRate) return;
    const AudioStreamBasicDescription in = Mono(rate), out = Mono(kSampleRate);
    if (AudioConverterNew(&in, &out, &converter_) != noErr) converter_ = nullptr;
    const UInt32 quality = kAudioConverterQuality_High;
    if (converter_) AudioConverterSetProperty(converter_, kAudioConverterSampleRateConverterQuality, sizeof(quality), &quality);
  }
  ~Intake() {
    if (converter_) AudioConverterDispose(converter_);
  }
  Intake(const Intake&) = delete;
  Intake& operator=(const Intake&) = delete;

  static AudioStreamBasicDescription Mono(double rate) {
    return {rate, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked, sizeof(float), 1, sizeof(float), 1, 32, 0};
  }

  // Real-time thread: the first of `stride` interleaved channels. What there
  // is no room for is lost.
  void Put(const float* p, size_t stride, uint32_t frames, uint64_t host_time) {
    const size_t w = w_.load(std::memory_order_relaxed), bw = bw_.load(std::memory_order_relaxed);
    if (samples_.size() - (w - r_.load(std::memory_order_acquire)) < frames) return;
    if (blocks_.size() - (bw - br_.load(std::memory_order_acquire)) == 0) return;
    for (uint32_t i = 0; i < frames; ++i) samples_[(w + i) % samples_.size()] = p ? p[i * stride] : 0.0f;
    blocks_[bw % blocks_.size()] = {host_time, frames};
    w_.store(w + frames, std::memory_order_release);
    bw_.store(bw + 1, std::memory_order_release);
    last_us_.store(platform::HostTimeToMicros(host_time), std::memory_order_relaxed);
  }

  // Sound thread: the next block, at 48 kHz. False when there is none.
  bool Take(std::vector<float>& out, uint64_t& time_us) {
    const size_t br = br_.load(std::memory_order_relaxed);
    if (br == bw_.load(std::memory_order_acquire)) return false;
    const Block b = blocks_[br % blocks_.size()];
    const size_t r = r_.load(std::memory_order_relaxed);
    raw_.resize(b.frames);
    for (uint32_t i = 0; i < b.frames; ++i) raw_[i] = samples_[(r + i) % samples_.size()];
    r_.store(r + b.frames, std::memory_order_release);
    br_.store(br + 1, std::memory_order_release);
    time_us = platform::HostTimeToMicros(b.host_time);
    if (rate_ == kSampleRate) {
      out.swap(raw_);
      return true;
    }
    out.clear();
    if (!converter_) return true;
    Raw in{raw_.data(), b.frames};
    out.resize(static_cast<size_t>(b.frames * kSampleRate / rate_) + 256);
    AudioBufferList list{1, {{1, static_cast<UInt32>(out.size() * sizeof(float)), out.data()}}};
    auto n = static_cast<UInt32>(out.size());
    AudioConverterFillComplexBuffer(converter_, &Give, &in, &n, &list, nullptr);
    out.resize(n);
    return true;
  }

  uint64_t last_us() const { return last_us_.load(std::memory_order_relaxed); }

 private:
  struct Block {
    uint64_t host_time;
    uint32_t frames;
  };
  struct Raw {
    const float* p;
    UInt32 left;
  };
  static OSStatus Give(AudioConverterRef, UInt32* n, AudioBufferList* data, AudioStreamPacketDescription**, void* user) {
    auto* in = static_cast<Raw*>(user);
    if (in->left == 0) {
      *n = 0;
      return 'none';  // no more for now
    }
    *n = std::min(*n, in->left);
    data->mBuffers[0] = {1, *n * static_cast<UInt32>(sizeof(float)), const_cast<float*>(in->p)};
    in->p += *n;
    in->left -= *n;
    return noErr;
  }

  const double rate_;
  std::vector<float> samples_, raw_;
  std::vector<Block> blocks_;
  std::atomic<size_t> w_{0}, r_{0}, bw_{0}, br_{0};
  std::atomic<uint64_t> last_us_{0};
  AudioConverterRef converter_ = nullptr;
};

// The devices and their threads. Shared by the Microphone, the builder
// thread (which may outlive it by some seconds) and the listeners.
class Core : public std::enable_shared_from_this<Core> {
 public:
  Core(const MicrophoneConfig& config, MicrophoneFn sound)
      : config_(config),
        mix_([this, sound = std::move(sound)](const float* p, size_t n, uint64_t t) {
          std::lock_guard<std::mutex> l(out_mu_);
          if (!closed_) sound(p, n, t);
        }, MonotonicMicros()) {
    semaphore_create(mach_task_self(), &wake_, SYNC_POLICY_FIFO, 0);
    queue_ = dispatch_queue_create("org.rdaccel.microphone", DISPATCH_QUEUE_SERIAL);
  }
  ~Core() { semaphore_destroy(mach_task_self(), wake_); }

  void Open() {
    std::thread([self = shared_from_this()] { self->Build(); }).detach();
    sound_thread_ = std::thread([this] { Sound(); });
  }

  // From the Microphone's destructor.
  void Close() {
    {
      std::lock_guard<std::mutex> l(out_mu_);  // a call under way finishes
      closed_ = true;
    }
    StopPlain();  // the builder may be busy for seconds: not left to it
    {
      std::lock_guard<std::mutex> l(mu_);
      stop_ = true;
    }
    cv_.notify_all();
    semaphore_signal(wake_);
    sound_thread_.join();
  }

  MicrophoneStatus status() const {
    MicrophoneStatus s = mix_.status();
    std::lock_guard<std::mutex> l(mu_);
    s.state = state_ == MicrophoneState::kStarting && s.start_ms >= 0 ? MicrophoneState::kRunning : state_;
    s.message = message_;
    return s;
  }

 private:
  // ---- the plain input --------------------------------------------------------

  bool StartPlain(AudioObjectID device, std::string* why) {
    AudioStreamBasicDescription f{};
    UInt32 size = sizeof(f);
    const auto a = Addr(kAudioDevicePropertyStreamFormat, kAudioObjectPropertyScopeInput);
    OSStatus st = AudioObjectGetPropertyData(device, &a, 0, nullptr, &size, &f);
    if (st != noErr || f.mFormatID != kAudioFormatLinearPCM || !(f.mFormatFlags & kAudioFormatFlagIsFloat) ||
        f.mBitsPerChannel != 32 || f.mChannelsPerFrame < 1 || f.mSampleRate < 8000 || f.mSampleRate > 192000) {
      *why = "the input has a format this cannot read";
      return false;
    }
    std::lock_guard<std::mutex> l(plain_mu_);
    if (closed_) return true;  // closed meanwhile: nothing more is opened
    plain_ = std::make_shared<Intake>(f.mSampleRate);
    plain_device_ = device;
    st = AudioDeviceCreateIOProcID(device, &Plain, this, &plain_proc_);
    if (st == noErr) st = AudioDeviceStart(device, plain_proc_);
    if (st != noErr) {
      if (plain_proc_) AudioDeviceDestroyIOProcID(device, plain_proc_);
      plain_proc_ = nullptr;
      *why = "the input does not start (" + Code(st) + ")";
      return false;
    }
    return true;
  }

  void StopPlain() {
    std::lock_guard<std::mutex> l(plain_mu_);
    if (!plain_proc_) return;
    AudioDeviceStop(plain_device_, plain_proc_);
    AudioDeviceDestroyIOProcID(plain_device_, plain_proc_);
    plain_proc_ = nullptr;
  }

  // Real time.
  static OSStatus Plain(AudioObjectID, const AudioTimeStamp*, const AudioBufferList* in, const AudioTimeStamp* when,
                        AudioBufferList*, const AudioTimeStamp*, void* user) {
    auto* c = static_cast<Core*>(user);
    if (!in || in->mNumberBuffers < 1 || in->mBuffers[0].mNumberChannels < 1) return noErr;
    const AudioBuffer& b = in->mBuffers[0];
    c->plain_->Put(static_cast<const float*>(b.mData), b.mNumberChannels,
                   b.mDataByteSize / static_cast<UInt32>(sizeof(float)) / b.mNumberChannels, when->mHostTime);
    semaphore_signal(c->wake_);
    return noErr;
  }

  // ---- the voice processing (the builder's thread only, but for its callback) ---

  bool StartUnit(AudioObjectID device, std::string* why) {
    AudioComponentDescription d{};
    d.componentType = kAudioUnitType_Output;
    d.componentSubType = kAudioUnitSubType_VoiceProcessingIO;
    d.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent c = AudioComponentFindNext(nullptr, &d);
    OSStatus st = c ? AudioComponentInstanceNew(c, &unit_) : static_cast<OSStatus>(kAudioUnitErr_FailedInitialization);
    if (st != noErr) {
      unit_ = nullptr;
      *why = "macOS has no voice processing here (" + Code(st) + ")";
      return false;
    }
    auto set = [&](AudioUnitPropertyID what, AudioUnitScope scope, AudioUnitElement bus, const void* v, UInt32 n) {
      return AudioUnitSetProperty(unit_, what, scope, bus, v, n);
    };
    // Least of all lowered, and only while somebody speaks here.
    const AUVoiceIOOtherAudioDuckingConfiguration least = {true, kAUVoiceIOOtherAudioDuckingLevelMin};
    set(kAUVoiceIOProperty_OtherAudioDuckingConfiguration, kAudioUnitScope_Global, kOutputBus, &least, sizeof(least));
    // It listens and plays nothing.
    const UInt32 on = 1, off = 0;
    set(kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, kInputBus, &device, sizeof(device));  // (the default anyway)
    st = set(kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, kInputBus, &on, sizeof(on));
    if (st == noErr && set(kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, kOutputBus, &off, sizeof(off)) != noErr) {
      const AURenderCallbackStruct silence{&Silence, nullptr};
      st = set(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, kOutputBus, &silence, sizeof(silence));
    }
    // At its own rate: it cannot be asked for another.
    AudioStreamBasicDescription f{};
    UInt32 size = sizeof(f);
    if (st == noErr) st = AudioUnitGetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, kInputBus, &f, &size);
    if (st == noErr && (f.mSampleRate < 8000 || f.mSampleRate > 192000)) st = kAudioUnitErr_FormatNotSupported;
    if (st == noErr) {
      f = Intake::Mono(f.mSampleRate);
      st = set(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, kInputBus, &f, sizeof(f));
    }
    if (st == noErr) {
      auto intake = std::make_shared<Intake>(f.mSampleRate);
      std::lock_guard<std::mutex> l(mu_);
      processed_ = intake;
    }
    const AURenderCallbackStruct cb{&Processed, this};
    if (st == noErr) st = set(kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, kOutputBus, &cb, sizeof(cb));
    if (closed_) {  // while the unit was made: nothing is opened any more
      StopUnit();
      return true;
    }
    if (st == noErr) st = AudioUnitInitialize(unit_);
    if (st == noErr) st = AudioOutputUnitStart(unit_);
    if (st != noErr) {
      *why = "macOS's voice processing does not start (" + Code(st) + ")";
      StopUnit();
      return false;
    }
    return true;
  }

  void StopUnit() {
    if (!unit_) return;
    AudioOutputUnitStop(unit_);
    AudioUnitUninitialize(unit_);
    AudioComponentInstanceDispose(unit_);
    unit_ = nullptr;
  }

  // Real time. What the unit plays, where its output cannot be switched off.
  static OSStatus Silence(void*, AudioUnitRenderActionFlags* flags, const AudioTimeStamp*, UInt32, UInt32, AudioBufferList* out) {
    for (UInt32 i = 0; out && i < out->mNumberBuffers; ++i) std::memset(out->mBuffers[i].mData, 0, out->mBuffers[i].mDataByteSize);
    *flags |= kAudioUnitRenderAction_OutputIsSilence;
    return noErr;
  }

  // Real time. The unit has memory of its own for what it gives.
  static OSStatus Processed(void* user, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* when, UInt32, UInt32 frames,
                            AudioBufferList*) {
    auto* c = static_cast<Core*>(user);
    AudioBufferList list{1, {{1, frames * static_cast<UInt32>(sizeof(float)), nullptr}}};
    const OSStatus st = AudioUnitRender(c->unit_, flags, when, kInputBus, frames, &list);
    if (st == noErr) {
      c->processed_->Put(static_cast<const float*>(list.mBuffers[0].mData), 1, frames, when->mHostTime);
      semaphore_signal(c->wake_);
    } else if (st == kAudioUnitErr_CannotDoInCurrentContext) {
      c->unit_lost_ = true;  // the builder looks every quarter of a second
    }
    return noErr;
  }

  // ---- the sound thread -----------------------------------------------------------

  void Sound() {
    std::vector<float> block;
    uint64_t at = 0;
    for (;;) {
      semaphore_wait(wake_);
      std::lock_guard<std::mutex> turn(turn_mu_);
      std::shared_ptr<Intake> plain, processed;
      {
        std::lock_guard<std::mutex> l(mu_);
        if (stop_) return;
        processed = processed_;
      }
      {
        std::lock_guard<std::mutex> l(plain_mu_);
        plain = plain_;
      }
      // The processed one first: where both have something it is to be heard.
      while (processed && processed->Take(block, at)) mix_.Give(MicrophoneMix::From::kProcessed, block.data(), block.size(), at);
      while (plain && plain->Take(block, at)) mix_.Give(MicrophoneMix::From::kPlain, block.data(), block.size(), at);
    }
  }

  // ---- the builder --------------------------------------------------------------

  // The devices are closed: what they left is not taken for the next ones'.
  void StartOver() {
    std::lock_guard<std::mutex> turn(turn_mu_);
    {
      std::lock_guard<std::mutex> l(mu_);
      processed_ = nullptr;
    }
    {
      std::lock_guard<std::mutex> l(plain_mu_);
      plain_ = nullptr;
    }
    mix_.StartOver();
  }

  void Say(MicrophoneState state, const std::string& message) {
    std::lock_guard<std::mutex> l(mu_);
    if (state_ == state && message_ == message) return;
    state_ = state;
    message_ = message;
    if (!message.empty()) log::Info("microphone: " + message);
  }

  // The listeners hold no more than a weak reference: after Close() they find
  // nobody, or a builder on its way out.
  void Listen(bool on) {
    constexpr AudioObjectPropertySelector kWhat[] = {kAudioHardwarePropertyDefaultInputDevice,
                                                     kAudioHardwarePropertyDefaultOutputDevice,
                                                     kAudioHardwarePropertyServiceRestarted};
    if (on) {
      std::weak_ptr<Core> weak = weak_from_this();
      changed_ = ^(UInt32 n, const AudioObjectPropertyAddress* a) {
        auto self = weak.lock();
        if (!self) return;
        std::lock_guard<std::mutex> l(self->mu_);
        self->changed_us_ = MonotonicMicros();
        for (UInt32 i = 0; i < n; ++i) self->service_restarted_ |= a[i].mSelector == kAudioHardwarePropertyServiceRestarted;
        self->cv_.notify_all();
      };
    }
    for (auto what : kWhat) {
      const auto a = Addr(what);
      if (on) AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &a, queue_, changed_);
      else AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &a, queue_, changed_);
    }
  }

  void Build() {
    @autoreleasepool {
      Listen(true);
      AudioObjectID input = kAudioObjectUnknown, output = kAudioObjectUnknown;
      bool open = false, want_unit = false;
      uint64_t opened = 0, retry = 0;
      for (;;) @autoreleasepool {
        bool restarted = false, changed = false;
        {
          std::unique_lock<std::mutex> l(mu_);
          if (open && !want_unit) cv_.wait_for(l, std::chrono::milliseconds(250), [&] { return stop_; });
          else if (!open && retry > MonotonicMicros()) cv_.wait_for(l, std::chrono::milliseconds(100), [&] { return stop_; });
          if (stop_) break;
          if (changed_us_ != 0 && MonotonicMicros() - changed_us_ >= kSettleUs) {
            changed_us_ = 0;
            changed = true;
            restarted = std::exchange(service_restarted_, false);
          }
        }
        const uint64_t now = MonotonicMicros();
        if (open) {
          bool anew = unit_lost_.exchange(false) || restarted;
          // A headset that changes its mode is announced too: the same
          // devices as before are left alone.
          if (changed) {
            anew |= input != DefaultDevice(kAudioHardwarePropertyDefaultInputDevice) ||
                    output != DefaultDevice(kAudioHardwarePropertyDefaultOutputDevice);
          }
          const uint64_t last = std::max(opened, mix_.processed() ? Last(processed_) : Last(PlainIntake()));  // (processed_ is this thread's to change)
          if (now - std::min(now, last) >= kNothingForUs) anew = true;
          if (anew) {
            StopUnit();
            StopPlain();
            StartOver();
            open = false;
          } else if (unit_ && mix_.processed()) {
            StopPlain();  // once; after that there is nothing to stop
          } else if (unit_ && mix_.processing_is_deaf()) {
            StopUnit();
            Say(MicrophoneState::kStarting, "macOS's voice processing gives nothing but silence here: without it");
          }
        }
        if (!open && now >= retry) {
          input = DefaultDevice(kAudioHardwarePropertyDefaultInputDevice);
          output = DefaultDevice(kAudioHardwarePropertyDefaultOutputDevice);
          std::string why;
          if (input == kAudioObjectUnknown) {
            Say(MicrophoneState::kNoDevice, "this Mac has no microphone now");
            retry = now + kRetryUs;
          } else if (!StartPlain(input, &why)) {
            StopPlain();
            Say(MicrophoneState::kFailed, why);
            retry = now + kRetryUs;
          } else {
            Say(MicrophoneState::kStarting, "");
            open = true;
            want_unit = config_.cancel_echo;
            opened = MonotonicMicros();
            continue;  // the plain one gives sound while the unit is made
          }
        }
        if (open && want_unit) {
          want_unit = false;
          std::string why;
          if (!StartUnit(input, &why)) Say(MicrophoneState::kStarting, why + ": without it");
          opened = MonotonicMicros();  // that took a while
        }
      }
      Listen(false);
      StopUnit();
      StopPlain();
    }
  }

  static uint64_t Last(const std::shared_ptr<Intake>& i) { return i ? i->last_us() : 0; }
  std::shared_ptr<Intake> PlainIntake() {
    std::lock_guard<std::mutex> l(plain_mu_);
    return plain_;
  }

  const MicrophoneConfig config_;
  MicrophoneMix mix_;
  semaphore_t wake_ = 0;
  dispatch_queue_t queue_;
  AudioObjectPropertyListenerBlock changed_ = nil;

  std::mutex turn_mu_;  // the sound thread hands on what came, or the builder starts over
  std::mutex out_mu_;   // held while the application has a call
  std::atomic<bool> closed_{false};

  std::mutex plain_mu_;  // the plain input's state: the builder's and Close()'s
  std::shared_ptr<Intake> plain_;
  AudioObjectID plain_device_ = kAudioObjectUnknown;
  AudioDeviceIOProcID plain_proc_ = nullptr;

  mutable std::mutex mu_;  // guards the fields below
  std::condition_variable cv_;
  bool stop_ = false;
  uint64_t changed_us_ = 0;
  bool service_restarted_ = false;
  std::shared_ptr<Intake> processed_;  // set while the unit does not run
  MicrophoneState state_ = MicrophoneState::kStarting;
  std::string message_;

  AudioUnit unit_ = nullptr;
  std::atomic<bool> unit_lost_{false};
  std::thread sound_thread_;
};

class DefaultMicrophone final : public Microphone {
 public:
  DefaultMicrophone(const MicrophoneConfig& config, MicrophoneFn sound)
      : core_(std::make_shared<Core>(config, std::move(sound))) {
    core_->Open();
  }
  ~DefaultMicrophone() override { core_->Close(); }
  MicrophoneStatus status() const override { return core_->status(); }

 private:
  std::shared_ptr<Core> core_;
};

}  // namespace

std::unique_ptr<Microphone> OpenDefaultMicrophone(const MicrophoneConfig& config, MicrophoneFn sound) {
  return std::make_unique<DefaultMicrophone>(config, std::move(sound));
}

}  // namespace rdacore::audio
