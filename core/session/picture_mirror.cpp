#include "session/picture_mirror.h"

#include "log/log.h"

namespace rdacore::session {

bool PictureMirror::Decode(const codec::HevcAccessUnit& au, uint64_t pts_us,
                           const std::function<void(const ImageView&)>& on_picture) {
  if (!in_step_ && !au.keyframe) return false;
  const bool followed = in_step_;
  in_step_ = DecodeOnce(au, pts_us, on_picture);
  // (As the viewer does: a decoder whose process died fails for good.)
  if (!in_step_ && au.keyframe) {
    decoder_ = factory_();
    in_step_ = DecodeOnce(au, pts_us, on_picture);
  }
  wants_keyframe_ = !in_step_ && !au.keyframe;
  if (followed && !in_step_) {
    log::Warn("the host cannot decode its own pictures: what it sends as video goes unchecked for now");
    told_ = true;
  } else if (told_ && in_step_) {
    log::Info("the host checks the video it sends again");
    told_ = false;
  }
  return in_step_;
}

bool PictureMirror::DecodeOnce(const codec::HevcAccessUnit& au, uint64_t pts_us,
                               const std::function<void(const ImageView&)>& on_picture) {
  // A low-latency stream has no reordering: each picture comes out at once.
  // One that does not (or fails) leaves the mirror behind the viewer.
  bool got = false;
  const bool ok = decoder_ && decoder_->Decode(au.parameter_sets, au.nal_data, pts_us, [&](const ImageView& picture, uint64_t) {
    got = true;
    on_picture(picture);
  });
  return ok && got;
}

}  // namespace rdacore::session
