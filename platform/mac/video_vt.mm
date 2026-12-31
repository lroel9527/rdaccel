#include "mac/video_vt.h"

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>
#include <optional>
#include <utility>

#include "log/log.h"

namespace rdacore::platform {
namespace {

std::string OsStatusText(const char* what, OSStatus st) {
  return std::string(what) + " failed (OSStatus " + std::to_string(st) + ")";
}

void SetProp(VTSessionRef s, CFStringRef key, CFTypeRef value) {
  // Unsupported properties are not fatal; the encoder just ignores them.
  VTSessionSetProperty(s, key, value);
}

void SetIntProp(VTSessionRef s, CFStringRef key, int64_t v) {
  CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &v);
  SetProp(s, key, n);
  CFRelease(n);
}

// The target rate. Only AverageBitRate: a DataRateLimits cap made the
// encoder drop pictures that did not fit (a keyframe at 1.5 Mbps never did,
// so no first picture for seconds). Overshoot is corrected by the host's
// rate controller from what the encoder really produces.
void SetRate(VTSessionRef s, int64_t bps) { SetIntProp(s, kVTCompressionPropertyKey_AverageBitRate, bps); }

// ---------------------------------------------------------------------------
// Encoder
// ---------------------------------------------------------------------------

// No periodic keyframes: the host asks for one when it needs it.
constexpr int64_t kKeyFrameInterval = 1 << 30;

// A low-latency encoder has worked in this process, and none has failed
// since: the next one is taken without a probe (see CreateVtEncoder).
std::atomic<bool> low_latency_works{false};

// ... which says nothing about pictures longer than 8:1. HEVC's levels bound
// a picture's sides by the square root of 8 times its area; the low-latency
// encoder chooses the level by the area alone, and then fails some of them
// (1408 x 128 at 30 fps, 2112 x 128 at 60).
bool IsStrip(const codec::EncoderConfig& c) { return std::max(c.width, c.height) > 8 * std::min(c.width, c.height); }

class VtHevcEncoder final : public codec::IHevcEncoder {
 public:
  ~VtHevcEncoder() override {
    if (session_) {
      VTCompressionSessionCompleteFrames(session_, kCMTimeInvalid);
      VTCompressionSessionInvalidate(session_);
      CFRelease(session_);
    }
  }

  // Session flavours, best first. kAny lets VideoToolbox pick any encoder,
  // including a software one where the OS has it.
  enum class Mode { kLowLatencyHardware, kHardware, kAny };

  bool Init(const codec::EncoderConfig& cfg, Mode mode, std::string* error) {
    cfg_ = cfg;
    NSDictionary* source_attrs = @{
      (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
      (id)kCVPixelBufferWidthKey : @(cfg.width),
      (id)kCVPixelBufferHeightKey : @(cfg.height),
      (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    NSMutableDictionary* spec = [NSMutableDictionary dictionary];
    if (mode != Mode::kAny) {
      spec[(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder] = @YES;
    }
    if (mode == Mode::kLowLatencyHardware) {
      spec[(id)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
    }
    const OSStatus st = VTCompressionSessionCreate(
        kCFAllocatorDefault, cfg.width, cfg.height, kCMVideoCodecType_HEVC,
        (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)source_attrs, kCFAllocatorDefault,
        &VtHevcEncoder::OnOutput, this, &session_);
    if (st != noErr) {
      session_ = nullptr;
      if (error) *error = OsStatusText("VTCompressionSessionCreate(HEVC)", st);
      return false;
    }
    low_latency_ = mode == Mode::kLowLatencyHardware;
    CFBooleanRef hw = nullptr;
    if (VTSessionCopyProperty(session_, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                              kCFAllocatorDefault, &hw) == noErr &&
        hw) {
      hardware_ = CFBooleanGetValue(hw);
      CFRelease(hw);
    } else {
      hardware_ = mode != Mode::kAny;
    }

    SetProp(session_, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    SetProp(session_, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    SetProp(session_, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_HEVC_Main_AutoLevel);
    SetIntProp(session_, kVTCompressionPropertyKey_MaxKeyFrameInterval, kKeyFrameInterval);
    SetIntProp(session_, kVTCompressionPropertyKey_ExpectedFrameRate, cfg.fps);
    fps_now_ = cfg.fps;
    SetRate(session_, cfg.bitrate_bps);
    SetProp(session_, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2);
    SetProp(session_, kVTCompressionPropertyKey_TransferFunction,
            kCVImageBufferTransferFunction_ITU_R_709_2);
    SetProp(session_, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    if (cfg.min_qp > 0) SetIntProp(session_, kVTCompressionPropertyKey_MinAllowedFrameQP, cfg.min_qp);
    min_qp_now_ = cfg.min_qp;
    VTCompressionSessionPrepareToEncodeFrames(session_);
    return true;
  }

  std::string name() const override {
    const std::string base = "VideoToolbox HEVC";
    if (!hardware_) return base + " (software)";
    return low_latency_ ? base + " (low-latency)" : base;
  }

  // Encodes one gray keyframe. Some machines (e.g. virtual Macs) create a
  // session but then fail every frame with kVTVideoEncoderNotAvailableNowErr,
  // so a flavour is only trusted after this succeeds.
  bool Probe(std::string* error) {
    std::vector<uint8_t> gray(static_cast<size_t>(cfg_.width) * cfg_.height * 4, 0x80);
    if (Encode({gray.data(), cfg_.width, cfg_.height, cfg_.width * 4}, 0, true)) return true;
    if (error) *error = error_.empty() ? "encoder produced no output" : error_;
    return false;
  }
  const std::string& last_error() const override { return error_; }

  void SetBitrate(int64_t bps) override { SetRate(session_, bps); }

  // (0.01 to 0.03 ms, and a picture takes as long to code whatever is said
  // here: 5 ms at 1408 x 880, 12 at 2816 x 1760, on an M6.)
  void SetFrameRate(int fps) override {
    if (fps <= 0 || fps == fps_now_) return;
    SetIntProp(session_, kVTCompressionPropertyKey_ExpectedFrameRate, fps);
    fps_now_ = fps;
  }

  void SetMinQp(int qp) override {
    // Without a floor of its own (min_qp 0) there is nothing to lower.
    if (cfg_.min_qp <= 0) return;
    const int want = qp > 0 && qp < cfg_.min_qp ? qp : cfg_.min_qp;
    if (want == min_qp_now_) return;
    SetIntProp(session_, kVTCompressionPropertyKey_MinAllowedFrameQP, want);
    min_qp_now_ = want;
  }

  std::optional<codec::HevcAccessUnit> Encode(const tile::ImageView& img, uint64_t pts_us,
                                              bool force_keyframe) override {
    error_.clear();
    if (img.width != cfg_.width || img.height != cfg_.height) {
      error_ = "frame size changed; recreate the encoder";
      return std::nullopt;
    }
    CVPixelBufferRef pb = nullptr;
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session_);
    if (!pool || CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) != kCVReturnSuccess) {
      return Fail("could not get a pixel buffer from the encoder pool");
    }
    CVPixelBufferLockBaseAddress(pb, 0);
    auto* dst = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(pb));
    const size_t dst_stride = CVPixelBufferGetBytesPerRow(pb);
    const size_t row = static_cast<size_t>(img.width) * 4;
    for (int32_t y = 0; y < img.height; ++y) {
      std::memcpy(dst + y * dst_stride, img.data + static_cast<size_t>(y) * img.stride, row);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);

    NSDictionary* props = force_keyframe ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES} : nil;
    {
      std::lock_guard<std::mutex> lock(mu_);
      pending_.reset();
      callback_error_.clear();
    }
    const CMTime pts = CMTimeMake(static_cast<int64_t>(pts_us), 1'000'000);
    OSStatus st = VTCompressionSessionEncodeFrame(session_, pb, pts, kCMTimeInvalid,
                                                  (__bridge CFDictionaryRef)props, nullptr, nullptr);
    CVPixelBufferRelease(pb);
    if (st != noErr) return Fail(OsStatusText("VTCompressionSessionEncodeFrame", st));
    // Wait for this frame's output: Encode() is synchronous. With
    // low-latency mode this costs nothing extra.
    st = VTCompressionSessionCompleteFrames(session_, kCMTimeInvalid);
    if (st != noErr) return Fail(OsStatusText("VTCompressionSessionCompleteFrames", st));
    std::optional<codec::HevcAccessUnit> out;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (!callback_error_.empty()) return Fail(callback_error_);
      out = std::exchange(pending_, std::nullopt);
    }
    if (out && out->keyframe && !SettingsKept()) return Fail("the process that encodes was replaced, the settings are lost");
    return out;
  }

 private:
  std::nullopt_t Fail(const std::string& why) {
    error_ = why;
    if (low_latency_ && !IsStrip(cfg_)) low_latency_works = false;
    return std::nullopt;
  }

  // When the process that encodes dies, VideoToolbox starts another and goes
  // on with a keyframe, without an error, but also without what Init set: no
  // QP floor, periodic keyframes, and 1.4 Mbps where 500 kbps were asked for
  // (macOS 27.3). Such a session is of no use, and nothing tells of it, so
  // one of the settings is read back with every keyframe (0.1 to 0.6 ms).
  // Only where it did read back as set before.
  bool SettingsKept() {
    CFNumberRef n = nullptr;
    if (VTSessionCopyProperty(session_, kVTCompressionPropertyKey_MaxKeyFrameInterval, kCFAllocatorDefault, &n) != noErr || !n) {
      return true;
    }
    int64_t interval = 0;
    CFNumberGetValue(n, kCFNumberSInt64Type, &interval);
    CFRelease(n);
    const bool kept = interval == kKeyFrameInterval;
    settings_seen_ = settings_seen_ || kept;
    return kept || !settings_seen_;
  }

  static void OnOutput(void* refcon, void*, OSStatus status, VTEncodeInfoFlags flags,
                       CMSampleBufferRef sample) {
    static_cast<VtHevcEncoder*>(refcon)->HandleOutput(status, flags, sample);
  }

  void HandleOutput(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    std::lock_guard<std::mutex> lock(mu_);
    if (status != noErr) {
      callback_error_ = OsStatusText("encoder callback", status);
      return;
    }
    if ((flags & kVTEncodeInfo_FrameDropped) || !sample) return;

    codec::HevcAccessUnit au;
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sample);
    int nal_len_size = 4;
    size_t ps_count = 0;
    if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, nullptr, nullptr, &ps_count, &nal_len_size) != noErr) {
      callback_error_ = "could not read the encoder's format description";
      return;
    }

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    const size_t total = CMBlockBufferGetDataLength(block);
    std::vector<uint8_t> raw(total);
    if (CMBlockBufferCopyDataBytes(block, 0, total, raw.data()) != kCMBlockBufferNoErr) {
      callback_error_ = "could not copy encoded data";
      return;
    }

    // Re-frame with 4-byte lengths (the wire format) and look at the NAL
    // types directly. The NotSync attachment is not reliable across encoders
    // (the software HEVC encoder does not mark its first frame), but an IRAP
    // NAL unit always means a keyframe. Parameter sets that an encoder puts
    // in-band are moved out, as the wire format carries them separately.
    size_t i = 0;
    while (i + static_cast<size_t>(nal_len_size) <= raw.size()) {
      size_t len = 0;
      for (int b = 0; b < nal_len_size; ++b) len = (len << 8) | raw[i + b];
      i += static_cast<size_t>(nal_len_size);
      if (len == 0 || len > raw.size() - i) break;
      const std::span<const uint8_t> nal(raw.data() + i, len);
      i += len;
      const uint8_t type = codec::HevcNalTypeOf(nal);
      if (codec::IsHevcParameterSet(type)) {
        au.parameter_sets.emplace_back(nal.begin(), nal.end());
        continue;
      }
      if (type == codec::kNalAud) continue;
      if (codec::IsHevcIrap(type)) au.keyframe = true;
      codec::AppendLengthPrefixed(nal, au.nal_data);
    }
    if (au.nal_data.empty()) {
      callback_error_ = "encoder output had no picture data";
      return;
    }
    if (!au.keyframe) {
      au.parameter_sets.clear();
    } else if (au.parameter_sets.empty()) {
      for (size_t k = 0; k < ps_count; ++k) {
        const uint8_t* ps = nullptr;
        size_t ps_size = 0;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, k, &ps, &ps_size, nullptr, nullptr) == noErr) {
          au.parameter_sets.emplace_back(ps, ps + ps_size);
        }
      }
    }
    pending_ = std::move(au);
  }

  codec::EncoderConfig cfg_;
  VTCompressionSessionRef session_ = nullptr;
  bool hardware_ = true;
  bool low_latency_ = false;
  int min_qp_now_ = 0;  // the floor in effect (SetMinQp); cfg_.min_qp at first
  int fps_now_ = 0;     // the rate it was told last (SetFrameRate); cfg_.fps at first
  bool settings_seen_ = false;  // see SettingsKept()
  std::mutex mu_;
  std::optional<codec::HevcAccessUnit> pending_;
  std::string callback_error_;
  std::string error_;
};

// ---------------------------------------------------------------------------
// Decoder
// ---------------------------------------------------------------------------

class VtHevcDecoder final : public codec::IHevcDecoder {
 public:
  ~VtHevcDecoder() override { Reset(); }

  std::string name() const override { return "VideoToolbox HEVC"; }
  const std::string& last_error() const override { return error_; }

  bool Decode(const std::vector<std::vector<uint8_t>>& parameter_sets,
              const std::vector<uint8_t>& nal_data, uint64_t pts_us,
              const codec::DecodedFrameFn& on_frame) override {
    if (!parameter_sets.empty() && !UpdateFormat(parameter_sets)) return false;
    if (!session_) {
      error_ = "no keyframe received yet";
      return false;
    }

    CMBlockBufferRef block = nullptr;
    // The block points at nal_data without copying; decoding is synchronous
    // so the data outlives its use.
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, const_cast<uint8_t*>(nal_data.data()), nal_data.size(), kCFAllocatorNull,
        nullptr, 0, nal_data.size(), 0, &block);
    if (st != kCMBlockBufferNoErr) {
      error_ = OsStatusText("CMBlockBufferCreateWithMemoryBlock", st);
      return false;
    }
    CMSampleBufferRef sample = nullptr;
    const size_t size = nal_data.size();
    CMSampleTimingInfo timing = {kCMTimeInvalid, CMTimeMake(static_cast<int64_t>(pts_us), 1'000'000),
                                 kCMTimeInvalid};
    st = CMSampleBufferCreateReady(kCFAllocatorDefault, block, format_, 1, 1, &timing, 1, &size,
                                   &sample);
    CFRelease(block);
    if (st != noErr) {
      error_ = OsStatusText("CMSampleBufferCreateReady", st);
      return false;
    }

    decoded_ = nullptr;
    decode_status_ = noErr;
    VTDecodeInfoFlags info = 0;
    st = VTDecompressionSessionDecodeFrame(session_, sample, 0, nullptr, &info);
    CFRelease(sample);
    VTDecompressionSessionWaitForAsynchronousFrames(session_);
    if (st != noErr || decode_status_ != noErr) {
      error_ = OsStatusText("VTDecompressionSessionDecodeFrame", st != noErr ? st : decode_status_);
      if (decoded_) CVPixelBufferRelease(decoded_);
      decoded_ = nullptr;
      return false;
    }
    if (decoded_) {
      CVPixelBufferLockBaseAddress(decoded_, kCVPixelBufferLock_ReadOnly);
      tile::ImageView view{static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(decoded_)),
                           static_cast<int32_t>(CVPixelBufferGetWidth(decoded_)),
                           static_cast<int32_t>(CVPixelBufferGetHeight(decoded_)),
                           static_cast<int32_t>(CVPixelBufferGetBytesPerRow(decoded_))};
      on_frame(view, pts_us);
      CVPixelBufferUnlockBaseAddress(decoded_, kCVPixelBufferLock_ReadOnly);
      CVPixelBufferRelease(decoded_);
      decoded_ = nullptr;
    }
    return true;
  }

 private:
  static void OnDecoded(void* refcon, void*, OSStatus status, VTDecodeInfoFlags,
                        CVImageBufferRef image, CMTime, CMTime) {
    auto* self = static_cast<VtHevcDecoder*>(refcon);
    self->decode_status_ = status;
    if (status == noErr && image) self->decoded_ = CVPixelBufferRetain(image);
  }

  bool UpdateFormat(const std::vector<std::vector<uint8_t>>& ps) {
    std::vector<const uint8_t*> ptrs;
    std::vector<size_t> sizes;
    for (const auto& p : ps) {
      ptrs.push_back(p.data());
      sizes.push_back(p.size());
    }
    CMFormatDescriptionRef fmt = nullptr;
    OSStatus st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, ptrs.size(), ptrs.data(),
                                                                      sizes.data(), 4, nullptr, &fmt);
    if (st != noErr) {
      error_ = OsStatusText("CMVideoFormatDescriptionCreateFromHEVCParameterSets", st);
      return false;
    }
    if (session_ && VTDecompressionSessionCanAcceptFormatDescription(session_, fmt)) {
      CFRelease(format_);
      format_ = fmt;
      return true;
    }
    Reset();
    format_ = fmt;
    NSDictionary* dest = @{
      (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
      (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    VTDecompressionOutputCallbackRecord cb = {&VtHevcDecoder::OnDecoded, this};
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, format_, nullptr,
                                      (__bridge CFDictionaryRef)dest, &cb, &session_);
    if (st != noErr) {
      session_ = nullptr;
      error_ = OsStatusText("VTDecompressionSessionCreate", st);
      return false;
    }
    SetProp(session_, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
    return true;
  }

  void Reset() {
    if (session_) {
      VTDecompressionSessionWaitForAsynchronousFrames(session_);
      VTDecompressionSessionInvalidate(session_);
      CFRelease(session_);
      session_ = nullptr;
    }
    if (format_) {
      CFRelease(format_);
      format_ = nullptr;
    }
  }

  VTDecompressionSessionRef session_ = nullptr;
  CMFormatDescriptionRef format_ = nullptr;
  CVPixelBufferRef decoded_ = nullptr;
  OSStatus decode_status_ = noErr;
  std::string error_;
};

}  // namespace

std::unique_ptr<codec::IHevcEncoder> CreateVtEncoder(const codec::EncoderConfig& cfg, std::string* error) {
  using Mode = VtHevcEncoder::Mode;
  // A probe takes a session and a picture, on the way of the frame that opens
  // a video area: the best flavour, once known to work, is taken without one.
  // (A lesser one that a probe settled for is not remembered: every encoder
  // after it would get that one too.)
  if (low_latency_works && !IsStrip(cfg)) {
    auto enc = std::make_unique<VtHevcEncoder>();
    if (enc->Init(cfg, Mode::kLowLatencyHardware, nullptr)) return enc;
  }
  static const char* kNames[] = {"low-latency hardware", "hardware", "any"};
  std::string errors;
  for (Mode mode : {Mode::kLowLatencyHardware, Mode::kHardware, Mode::kAny}) {
    std::string err;
    log::Debug("video encoder: trying " + std::string(kNames[static_cast<int>(mode)]) + " at " + std::to_string(cfg.width) +
               "x" + std::to_string(cfg.height));
    auto probe = std::make_unique<VtHevcEncoder>();
    if (probe->Init(cfg, mode, &err) && probe->Probe(&err)) {
      // Fresh session for the real stream, so it starts at frame 0.
      probe.reset();
      auto enc = std::make_unique<VtHevcEncoder>();
      if (enc->Init(cfg, mode, &err)) {
        if (mode == Mode::kLowLatencyHardware) low_latency_works = true;
        return enc;
      }
    }
    if (!errors.empty()) errors += "; ";
    errors += std::string(kNames[static_cast<int>(mode)]) + ": " + err;
  }
  if (error) {
    *error = "no usable VideoToolbox HEVC encoder (" + errors + ")";
  }
  return nullptr;
}

std::unique_ptr<codec::IHevcDecoder> CreateVtDecoder(std::string*) {
  return std::make_unique<VtHevcDecoder>();
}

}  // namespace rdacore::platform
