#include "codec/hevc_bitstream.h"

namespace rdacore::codec {

void AppendLengthPrefixed(std::span<const uint8_t> nal, std::vector<uint8_t>& out) {
  const auto len = static_cast<uint32_t>(nal.size());
  out.push_back(static_cast<uint8_t>(len >> 24));
  out.push_back(static_cast<uint8_t>(len >> 16));
  out.push_back(static_cast<uint8_t>(len >> 8));
  out.push_back(static_cast<uint8_t>(len));
  out.insert(out.end(), nal.begin(), nal.end());
}

}  // namespace rdacore::codec
