#pragma once

// One HEVC picture as it goes over the wire: NAL units each preceded by its
// size as a 4-byte big-endian integer ("HVCC", what VideoToolbox produces and
// consumes), with the parameter sets (VPS/SPS/PPS) split out.

#include <cstdint>
#include <span>
#include <vector>

namespace rdacore::codec {

enum HevcNalType : uint8_t {
  kNalIdrWRadl = 19,
  kNalVps = 32,
  kNalSps = 33,
  kNalPps = 34,
  kNalAud = 35,
};

inline uint8_t HevcNalTypeOf(std::span<const uint8_t> nal) {
  return nal.empty() ? 0xff : static_cast<uint8_t>((nal[0] >> 1) & 0x3f);
}

inline bool IsHevcIrap(uint8_t type) { return type >= 16 && type <= 23; }

inline bool IsHevcParameterSet(uint8_t type) {
  return type == kNalVps || type == kNalSps || type == kNalPps;
}

void AppendLengthPrefixed(std::span<const uint8_t> nal, std::vector<uint8_t>& out);

// One encoded picture in the wire layout.
struct HevcAccessUnit {
  bool keyframe = false;
  std::vector<std::vector<uint8_t>> parameter_sets;  // VPS, SPS, PPS (keyframes)
  std::vector<uint8_t> nal_data;                     // length-prefixed slices + SEI
};

}  // namespace rdacore::codec
