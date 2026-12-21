#include "vni.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <vector>

#include <zlib.h>

#include "FrameUtil.h"
#include "vni_aes.h"
#include "vni_frameutil.h"
#include "vni_heatshrink.h"
#include "vni_internal.h"

namespace vni {

namespace {

constexpr uint32_t kDefaultWidth = 128;
constexpr uint32_t kDefaultHeight = 32;

uint16_t read_u16_be(std::istream& in) {
  uint8_t buf[2];
  in.read(reinterpret_cast<char*>(buf), 2);
  return static_cast<uint16_t>((buf[0] << 8) | buf[1]);
}

uint32_t read_u32_be(std::istream& in) {
  uint8_t buf[4];
  in.read(reinterpret_cast<char*>(buf), 4);
  return (static_cast<uint32_t>(buf[0]) << 24) |
         (static_cast<uint32_t>(buf[1]) << 16) |
         (static_cast<uint32_t>(buf[2]) << 8) | buf[3];
}

std::vector<uint8_t> read_bytes(std::istream& in, size_t len) {
  std::vector<uint8_t> out(len);
  in.read(reinterpret_cast<char*>(out.data()), len);
  out.resize(static_cast<size_t>(in.gcount()));
  return out;
}

std::vector<uint8_t> read_bytes_required(std::istream& in, size_t len) {
  std::vector<uint8_t> out(len);
  in.read(reinterpret_cast<char*>(out.data()), len);
  if (static_cast<size_t>(in.gcount()) != len) {
    out.clear();
  }
  return out;
}

uint8_t reverse_bits(uint8_t a) { return frameutil::ReverseByte(a); }

Palette* find_palette(PalFile* pal, uint16_t palette_index) {
  if (!pal) {
    return nullptr;
  }
  for (auto& palette : pal->palettes) {
    if (palette.index == palette_index) {
      return &palette;
    }
  }
  return nullptr;
}

std::vector<uint8_t> expand_palette(const Palette& palette, size_t colors) {
  std::vector<uint8_t> out;
  out.resize(colors * 3, 0);
  size_t available = palette.colors.size() / 3;
  if (available == 0) {
    return out;
  }
  for (size_t i = 0; i < colors; i++) {
    size_t src = std::min(i, available - 1);
    out[i * 3 + 0] = palette.colors[src * 3 + 0];
    out[i * 3 + 1] = palette.colors[src * 3 + 1];
    out[i * 3 + 2] = palette.colors[src * 3 + 2];
  }
  return out;
}

std::vector<std::vector<uint8_t>> split_planes(const uint8_t* frame,
                                               uint32_t width, uint32_t height,
                                               uint8_t bitlen) {
  size_t plane_size = static_cast<size_t>(width) * height / 8;
  std::vector<uint8_t> packed(bitlen * plane_size, 0);
  FrameUtil::Helper::Split(packed.data(), static_cast<uint16_t>(width),
                           static_cast<uint16_t>(height), bitlen,
                           const_cast<uint8_t*>(frame));

  std::vector<std::vector<uint8_t>> planes(bitlen,
                                           std::vector<uint8_t>(plane_size, 0));
  for (uint8_t i = 0; i < bitlen; i++) {
    std::copy(packed.begin() + i * plane_size,
              packed.begin() + (i + 1) * plane_size, planes[i].begin());
  }
  return planes;
}

std::vector<uint8_t> join_planes(
    const std::vector<std::vector<uint8_t>>& planes, const Dimensions& dim) {
  size_t surface = static_cast<size_t>(dim.width) * dim.height;
  std::vector<uint8_t> data(surface, 0);
  if (planes.empty()) {
    return data;
  }
  size_t plane_size = planes[0].size();
  std::vector<uint8_t> packed(planes.size() * plane_size, 0);
  for (size_t i = 0; i < planes.size(); i++) {
    std::copy(planes[i].begin(), planes[i].end(),
              packed.begin() + i * plane_size);
  }
  frameutil::Join(data.data(), static_cast<uint16_t>(dim.width),
                  static_cast<uint16_t>(dim.height),
                  static_cast<uint8_t>(planes.size()), packed.data());

  return data;
}

std::vector<uint8_t> scale_double_indexed(const std::vector<uint8_t>& data,
                                          const Dimensions& dim) {
  Dimensions out_dim(dim.width * 2, dim.height * 2);
  std::vector<uint8_t> out(out_dim.surface(), 0);
  FrameUtil::Helper::ScaleDoubleIndexed(out.data(), data.data(),
                                        static_cast<uint16_t>(dim.width),
                                        static_cast<uint16_t>(dim.height));
  return out;
}

std::vector<uint8_t> scale2x_indexed(const std::vector<uint8_t>& data,
                                     const Dimensions& dim) {
  Dimensions out_dim(dim.width * 2, dim.height * 2);
  std::vector<uint8_t> out(out_dim.surface(), 0);
  FrameUtil::Helper::Scale2XIndexed(out.data(), data.data(),
                                    static_cast<uint16_t>(dim.width),
                                    static_cast<uint16_t>(dim.height));
  return out;
}

void clear_plane(std::vector<uint8_t>& plane) {
  frameutil::ClearPlane(plane.data(), plane.size());
}

void or_plane(const std::vector<uint8_t>& src, std::vector<uint8_t>& dest) {
  size_t count = std::min(src.size(), dest.size());
  frameutil::OrPlane(src.data(), dest.data(), count);
}

std::vector<uint8_t> combine_plane_with_mask(
    const std::vector<uint8_t>& base, const std::vector<uint8_t>& overlay,
    const std::vector<uint8_t>& mask) {
  size_t count = std::min({base.size(), overlay.size(), mask.size()});
  std::vector<uint8_t> out(count, 0);
  frameutil::CombinePlaneWithMask(base.data(), overlay.data(), mask.data(),
                                  out.data(), count);
  return out;
}

uint32_t checksum_plane(const std::vector<uint8_t>& plane, bool reverse) {
  return frameutil::Checksum(plane.data(), plane.size(), reverse);
}

uint32_t checksum_plane_with_mask(const std::vector<uint8_t>& plane,
                                  const std::vector<uint8_t>& mask,
                                  bool reverse) {
  size_t count = std::min(plane.size(), mask.size());
  return frameutil::ChecksumWithMask(plane.data(), mask.data(), count, reverse);
}

}  // namespace

int64_t Context::now_ms() const {
  if (fixed_time_ms >= 0) {
    return fixed_time_ms;
  }
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

uint32_t Context::tick() const { return static_cast<uint32_t>(now_ms()); }

static bool read_pal_file(std::istream& in, PalFile* pal) {
  pal->version = static_cast<uint8_t>(in.get());
  if (!in.good()) {
    return false;
  }
  uint16_t num_palettes = read_u16_be(in);
  pal->palettes.clear();
  pal->palettes.reserve(num_palettes);
  pal->default_palette_index = -1;

  for (uint16_t i = 0; i < num_palettes; i++) {
    Palette palette;
    palette.index = read_u16_be(in);
    uint16_t num_colors = read_u16_be(in);
    palette.type = static_cast<uint8_t>(in.get());
    palette.colors.resize(static_cast<size_t>(num_colors) * 3);
    for (size_t j = 0; j < palette.colors.size(); j++) {
      palette.colors[j] = static_cast<uint8_t>(in.get());
    }
    if (pal->default_palette_index < 0 && palette.is_default()) {
      pal->default_palette_index = static_cast<int>(pal->palettes.size());
    }
    pal->palettes.push_back(std::move(palette));
  }
  if (pal->default_palette_index < 0 && !pal->palettes.empty()) {
    pal->default_palette_index = 0;
  }

  if (in.peek() == std::char_traits<char>::eof()) {
    return true;
  }

  uint16_t num_mappings = read_u16_be(in);
  pal->mappings.clear();
  for (uint16_t i = 0; i < num_mappings; i++) {
    Mapping mapping;
    mapping.checksum = read_u32_be(in);
    mapping.mode = static_cast<SwitchMode>(in.get());
    mapping.palette_index = read_u16_be(in);
    if (mapping.mode == SwitchMode::Palette) {
      mapping.duration = read_u32_be(in);
    } else {
      mapping.offset = read_u32_be(in);
    }
    pal->mappings.emplace(mapping.checksum, mapping);
  }

  if (in.peek() == std::char_traits<char>::eof()) {
    return true;
  }

  uint8_t num_masks = static_cast<uint8_t>(in.get());
  if (num_masks > 0) {
    std::streampos pos = in.tellg();
    in.seekg(0, std::ios::end);
    std::streampos end = in.tellg();
    in.seekg(pos);
    size_t remaining = static_cast<size_t>(end - pos);
    size_t mask_bytes = remaining / num_masks;
    if (mask_bytes != 256 && mask_bytes != 512 && mask_bytes != 1536 &&
        mask_bytes != 2048) {
      return true;
    }
    pal->masks.clear();
    pal->masks.reserve(num_masks);
    for (uint8_t i = 0; i < num_masks; i++) {
      auto mask = read_bytes_required(in, mask_bytes);
      if (mask.empty()) {
        return false;
      }
      pal->masks.push_back(std::move(mask));
    }
  }
  return true;
}

static bool read_vni_frame_seq(std::istream& in, int file_version,
                               FrameSeq* seq) {
  uint16_t name_len = read_u16_be(in);
  if (name_len > 0) {
    auto name_bytes = read_bytes(in, name_len);
    seq->name.assign(reinterpret_cast<char*>(name_bytes.data()),
                     name_bytes.size());
  } else {
    seq->name = "<undefined>";
  }

  read_u16_be(in);  // cycles
  read_u16_be(in);  // hold cycles
  read_u16_be(in);  // clock from
  in.get();         // clock small
  in.get();         // clock in front
  read_u16_be(in);  // clock offset x
  read_u16_be(in);  // clock offset y
  read_u16_be(in);  // refresh delay
  in.get();         // type
  in.get();         // fsk

  int num_frames = static_cast<int16_t>(read_u16_be(in));
  if (num_frames < 0) {
    num_frames += 65536;
  }

  if (file_version >= 2) {
    read_u16_be(in);
    uint16_t num_colors = read_u16_be(in);
    if (num_colors > 0) {
      read_bytes(in, static_cast<size_t>(num_colors) * 3);
    }
  }
  if (file_version >= 3) {
    in.get();  // edit mode
  }
  if (file_version >= 4) {
    seq->size.width = read_u16_be(in);
    seq->size.height = read_u16_be(in);
  } else {
    seq->size = Dimensions(kDefaultWidth, kDefaultHeight);
  }
  if (file_version >= 5) {
    uint16_t num_masks = read_u16_be(in);
    seq->masks.clear();
    seq->masks.reserve(num_masks);
    for (uint16_t i = 0; i < num_masks; i++) {
      in.get();  // locked
      uint16_t size = read_u16_be(in);
      auto mask = read_bytes_required(in, size);
      if (mask.empty()) {
        return false;
      }
      for (auto& b : mask) {
        b = reverse_bits(b);
      }
      seq->masks.push_back(std::move(mask));
    }
  }
  if (file_version >= 6) {
    in.get();  // compiled animation
    uint16_t size = read_u16_be(in);
    if (size > 0) {
      read_bytes(in, size);
    }
    read_u32_be(in);  // start frame
  }

  seq->frames.clear();
  seq->frames.reserve(num_frames);
  seq->animation_duration = 0;

  for (int i = 0; i < num_frames; i++) {
    AnimationFrame frame;
    frame.time = seq->animation_duration;
    int plane_size = static_cast<int16_t>(read_u16_be(in));
    frame.delay = static_cast<uint32_t>(read_u16_be(in));
    if (file_version >= 4) {
      frame.hash = read_u32_be(in);
    }
    frame.bit_length = static_cast<uint8_t>(in.get());

    bool compressed = false;
    if (file_version >= 3) {
      compressed = in.get() != 0;
    }

    auto read_planes = [&](std::istream& reader) -> bool {
      frame.planes.clear();
      frame.planes.reserve(frame.bit_length);
      for (uint8_t p = 0; p < frame.bit_length; p++) {
        int marker = reader.get();
        if (marker == std::char_traits<char>::eof()) {
          return false;
        }
        if (marker == 0x6d) {
          frame.mask = read_bytes_required(reader, plane_size);
          if (frame.mask.empty()) {
            return false;
          }
          for (auto& b : frame.mask) {
            b = reverse_bits(b);
          }
        } else {
          AnimationPlane plane;
          plane.marker = static_cast<uint8_t>(marker);
          plane.plane = read_bytes_required(reader, plane_size);
          if (plane.plane.empty()) {
            return false;
          }
          for (auto& b : plane.plane) {
            b = reverse_bits(b);
          }
          frame.planes.push_back(std::move(plane));
        }
      }
      return true;
    };

    if (!compressed) {
      if (!read_planes(in)) {
        return false;
      }
    } else {
      uint32_t compressed_size = read_u32_be(in);
      auto compressed_bytes = read_bytes_required(in, compressed_size);
      std::vector<uint8_t> decompressed;
      if (!heatshrink_decompress(compressed_bytes.data(),
                                 compressed_bytes.size(), 10, 5,
                                 &decompressed)) {
        return false;
      }
      std::stringstream reader(std::string(
          reinterpret_cast<char*>(decompressed.data()), decompressed.size()));
      if (!read_planes(reader)) {
        return false;
      }
    }
    seq->frames.push_back(std::move(frame));
    seq->animation_duration += seq->frames.back().delay;
  }

  return true;
}

static bool read_vni_file(std::istream& in, VniFile* vni) {
  auto header = read_bytes(in, 4);
  if (header.size() != 4 ||
      std::string(reinterpret_cast<char*>(header.data()), 4) != "VPIN") {
    return false;
  }
  vni->version = static_cast<uint16_t>(read_u16_be(in));
  uint16_t num_animations = read_u16_be(in);
  if (vni->version >= 2) {
    for (uint16_t i = 0; i < num_animations; i++) {
      read_u32_be(in);
    }
  }
  vni->animations.clear();
  vni->animations.reserve(num_animations);
  uint32_t max_w = 0;
  uint32_t max_h = 0;
  for (uint16_t i = 0; i < num_animations; i++) {
    FrameSeq seq;
    seq.offset = static_cast<uint32_t>(in.tellg());
    if (!read_vni_frame_seq(in, vni->version, &seq)) {
      return false;
    }
    max_w = std::max(max_w, seq.size.width);
    max_h = std::max(max_h, seq.size.height);
    vni->animations.push_back(std::move(seq));
  }
  vni->dimensions = Dimensions(max_w, max_h);
  return true;
}

// FSQ: the animation file that comes with a v1 palette, alone or as a PAC
// animation chunk. It starts with "FSQ " and a version byte (older files have
// no header) and has no index: animations are found at the offsets of the
// palette's mappings, and how one is stored depends on the mode it is played
// in, so each is read for the (offset, mode) of its mapping. Unlike VNI, the
// planes hold the leftmost pixel in the least significant bit already.
// Follows dmd-extensions FsqFile / FsqFrameSeq / FsqAnimationFrame.
static bool is_color_mask_mode(SwitchMode mode) {
  return mode == SwitchMode::ColorMask || mode == SwitchMode::Follow ||
         mode == SwitchMode::LayeredColorMask ||
         mode == SwitchMode::ColorMaskLoop;
}

static bool fsq_dimensions(size_t plane_size, Dimensions* dim) {
  switch (plane_size) {
    case 256:  // 128x16, played padded to 128x32 like the input
    case 512:
      *dim = Dimensions(128, 32);
      return true;
    case 1536:
      *dim = Dimensions(192, 64);
      return true;
    case 2048:
      *dim = Dimensions(256, 64);
      return true;
    default:
      return false;
  }
}

// 128x16 planes go in the middle of a 128x32 plane, where Vni_Colorize centers
// a 128x16 input frame.
static void pad_small_plane(std::vector<uint8_t>& plane) {
  if (plane.size() != 256) {
    return;
  }
  std::vector<uint8_t> padded(512, 0);
  std::copy(plane.begin(), plane.end(), padded.begin() + 128);
  plane = std::move(padded);
}

static bool read_fsq_frame_seq(const std::vector<uint8_t>& data,
                               uint32_t offset, int version, SwitchMode mode,
                               FrameSeq* seq) {
  if (offset + 2 > data.size()) {
    return false;
  }
  std::istringstream in(
      std::string(reinterpret_cast<const char*>(data.data()), data.size()),
      std::ios::binary);
  in.seekg(offset);
  seq->offset = offset;
  seq->read_mode = mode;
  seq->name = "FSQ@" + std::to_string(offset);

  const uint16_t num_frames = read_u16_be(in);
  std::vector<AnimationFrame> frames;
  std::vector<size_t> plane_sizes;
  frames.reserve(num_frames);
  uint32_t duration = 0;
  for (uint16_t i = 0; i < num_frames; i++) {
    AnimationFrame frame;
    frame.time = duration;
    frame.delay = read_u32_be(in);
    const uint16_t bit_length = read_u16_be(in);
    const uint16_t plane_size = read_u16_be(in);
    if (!in.good() || plane_size == 0) {
      return false;
    }
    if (version >= 2) {
      frame.hash = read_u32_be(in);
    }
    for (uint16_t p = 0; p < bit_length; p++) {
      const int marker = version >= 2 ? in.get() : 0;
      if (marker == std::char_traits<char>::eof()) {
        return false;
      }
      auto plane = read_bytes_required(in, plane_size);
      if (plane.empty()) {
        return false;
      }
      if (marker == 0x01) {  // the replace mask
        frame.mask = std::move(plane);
      } else {
        AnimationPlane ap;
        ap.marker = static_cast<uint8_t>(marker);
        ap.plane = std::move(plane);
        frame.planes.push_back(std::move(ap));
      }
    }
    duration += frame.delay;
    plane_sizes.push_back(plane_size);
    frames.push_back(std::move(frame));
  }
  seq->animation_duration = duration;

  // v3 Follow scenes keep a little-endian hash table in their first display
  // frame's first plane, after the 12-byte frame header and the plane marker.
  if (version > 2 && num_frames > 0 &&
      (mode == SwitchMode::Follow || mode == SwitchMode::FollowReplace)) {
    const size_t pos = static_cast<size_t>(offset) + 2 + 13;
    for (uint16_t i = 0; i < num_frames; i++) {
      const size_t p = pos + static_cast<size_t>(i) * 4;
      if (p + 4 > data.size()) {
        break;
      }
      frames[i].hash = static_cast<uint32_t>(data[p]) |
                       (static_cast<uint32_t>(data[p + 1]) << 8) |
                       (static_cast<uint32_t>(data[p + 2]) << 16) |
                       (static_cast<uint32_t>(data[p + 3]) << 24);
    }
  }

  // LCM and LRM scenes start with a metadata frame that is not displayed (no
  // delay, no hash, no replace mask): its planes are the masks and, from v3,
  // the hash table the other frames are matched against.
  if (version >= 2 && frames.size() >= 2 &&
      (mode == SwitchMode::LayeredColorMask ||
       mode == SwitchMode::MaskedReplace) &&
      frames[0].delay == 0 && frames[0].hash == 0 && frames[0].mask.empty()) {
    const AnimationFrame& mask_frame = frames[0];
    size_t num_masks = mask_frame.planes.size();
    if (version > 2) {
      const size_t hashes_per_plane = plane_sizes[0] / 4;
      if (hashes_per_plane == 0) {
        return false;
      }
      const size_t hash_planes =
          (num_frames - 1 + hashes_per_plane - 1) / hashes_per_plane;
      num_masks = num_masks > hash_planes ? num_masks - hash_planes : 0;
      std::vector<uint8_t> table;
      for (size_t p = num_masks; p < mask_frame.planes.size(); p++) {
        table.insert(table.end(), mask_frame.planes[p].plane.begin(),
                     mask_frame.planes[p].plane.end());
      }
      for (size_t i = 1; i < frames.size() && i * 4 <= table.size(); i++) {
        const size_t p = (i - 1) * 4;
        frames[i].hash = static_cast<uint32_t>(table[p]) |
                         (static_cast<uint32_t>(table[p + 1]) << 8) |
                         (static_cast<uint32_t>(table[p + 2]) << 16) |
                         (static_cast<uint32_t>(table[p + 3]) << 24);
      }
    }
    seq->masks.clear();
    for (size_t p = 0; p < num_masks; p++) {
      seq->masks.push_back(mask_frame.planes[p].plane);
    }
    frames.erase(frames.begin());
    plane_sizes.erase(plane_sizes.begin());
  }

  // Color-mask scenes below 256x64 store only the planes added to the input;
  // playback expects all of them, as in VNI.
  if (is_color_mask_mode(mode)) {
    for (size_t i = 0; i < frames.size(); i++) {
      if (plane_sizes[i] != 2048) {
        std::vector<AnimationPlane> planes(2);
        for (auto& ap : planes) {
          ap.plane.assign(plane_sizes[i], 0);
        }
        frames[i].planes.insert(frames[i].planes.begin(), planes.begin(),
                                planes.end());
      }
    }
  }

  // Pad 128x16 planes only now, after the hashes were read from the layout.
  for (auto& frame : frames) {
    for (auto& ap : frame.planes) {
      pad_small_plane(ap.plane);
    }
    pad_small_plane(frame.mask);
    frame.bit_length = static_cast<uint8_t>(frame.planes.size());
  }
  for (auto& mask : seq->masks) {
    pad_small_plane(mask);
  }

  if (!frames.empty() && !fsq_dimensions(plane_sizes[0], &seq->size)) {
    std::fprintf(stderr, "VNI: unsupported FSQ plane size %zu at offset %u\n",
                 plane_sizes[0], static_cast<unsigned>(offset));
    return false;
  }
  seq->frames = std::move(frames);
  return true;
}

static bool read_fsq_file(const std::vector<uint8_t>& data, const PalFile& pal,
                          VniFile* fsq) {
  fsq->fsq = true;
  fsq->version = (data.size() >= 5 && std::memcmp(data.data(), "FSQ ", 4) == 0)
                     ? data[4]
                     : 0;
  fsq->animations.clear();
  uint32_t max_w = 0;
  uint32_t max_h = 0;
  for (const auto& entry : pal.mappings) {
    const Mapping& mapping = entry.second;
    if (!mapping.is_animation()) {
      continue;
    }
    bool seen = false;
    for (const auto& seq : fsq->animations) {
      if (seq.offset == mapping.offset && seq.read_mode == mapping.mode) {
        seen = true;
        break;
      }
    }
    if (seen) {
      continue;
    }
    FrameSeq seq;
    if (!read_fsq_frame_seq(data, mapping.offset, fsq->version, mapping.mode,
                            &seq)) {
      std::fprintf(stderr, "VNI: cannot read FSQ animation at offset %u\n",
                   static_cast<unsigned>(mapping.offset));
      continue;
    }
    max_w = std::max(max_w, seq.size.width);
    max_h = std::max(max_h, seq.size.height);
    fsq->animations.push_back(std::move(seq));
  }
  fsq->dimensions = fsq->animations.empty() ? Dimensions()
                                            : Dimensions(max_w, max_h);
  return true;
}

// An animation file is VNI when it says so; otherwise FSQ when it says so or
// when the palette is v1, whose mappings point into an FSQ file
// (dmd-extensions VniLoader.LoadPacFsq).
static bool read_animation_file(const std::vector<uint8_t>& data,
                                const PalFile* pal, VniFile* out) {
  const bool vpin =
      data.size() >= 4 && std::memcmp(data.data(), "VPIN", 4) == 0;
  const bool fsq_header =
      data.size() >= 4 && std::memcmp(data.data(), "FSQ ", 4) == 0;
  if (!vpin && pal && (fsq_header || pal->version == 1)) {
    return read_fsq_file(data, *pal, out);
  }
  std::istringstream in(
      std::string(reinterpret_cast<const char*>(data.data()), data.size()),
      std::ios::binary);
  return read_vni_file(in, out);
}

static FrameSeq* find_animation(VniFile* vni, uint32_t offset,
                                SwitchMode mode) {
  if (!vni) {
    return nullptr;
  }
  for (auto& seq : vni->animations) {
    if (seq.offset == offset && (!vni->fsq || seq.read_mode == mode)) {
      return &seq;
    }
  }
  return nullptr;
}

static Mapping* find_mapping(PalFile* pal, const std::vector<uint8_t>& plane,
                             bool reverse, uint32_t* no_mask_crc) {
  if (!pal) {
    return nullptr;
  }
  uint32_t checksum = checksum_plane(plane, reverse);
  if (no_mask_crc) {
    *no_mask_crc = checksum;
  }
  auto it = pal->mappings.find(checksum);
  if (it != pal->mappings.end()) {
    return &it->second;
  }
  if (pal->masks.empty()) {
    return nullptr;
  }
  for (const auto& mask : pal->masks) {
    checksum = checksum_plane_with_mask(plane, mask, reverse);
    it = pal->mappings.find(checksum);
    if (it != pal->mappings.end()) {
      return &it->second;
    }
  }
  return nullptr;
}

static std::vector<std::vector<uint8_t>> render_color_mask(
    const FrameSeq& seq, const std::vector<std::vector<uint8_t>>& vpm_frame,
    uint32_t frame_index) {
  std::vector<std::vector<uint8_t>> out;
  if (seq.frames.empty()) {
    return out;
  }
  const auto& frame = seq.frames[frame_index];
  size_t frame_count = frame.planes.size();
  out.resize(frame_count);
  if (frame_count < 4) {
    return vpm_frame;
  }
  if (vpm_frame.size() == frame_count) {
    for (size_t i = 0; i + 2 < vpm_frame.size(); i++) {
      out[i] = vpm_frame[i];
    }
    for (size_t i = vpm_frame.size() - 2; i < frame_count; i++) {
      out[i] = frame.planes[i].plane;
    }
  } else {
    for (size_t i = 0; i < vpm_frame.size(); i++) {
      out[i] = vpm_frame[i];
    }
    for (size_t i = vpm_frame.size(); i < frame_count; i++) {
      out[i] = frame.planes[i].plane;
    }
  }
  return out;
}

static std::vector<std::vector<uint8_t>> render_lcm(
    FrameSeq& seq, const Dimensions& dim,
    std::vector<std::vector<uint8_t>> planes, ScalerMode scaler_mode) {
  size_t num_planes = seq.lcm_buffer_planes.size();
  std::vector<std::vector<uint8_t>> outplanes(num_planes);

  if (seq.switch_mode == SwitchMode::LayeredColorMask) {
    // like the color mask: when the input has as many planes as the scene, the
    // upper two come from the scene (dmd-extensions FrameSeq.RenderLCM)
    const size_t num_input = planes.size() < num_planes
                                 ? planes.size()
                                 : (num_planes > 2 ? num_planes - 2 : 0);
    for (size_t i = 0; i < num_input; i++) {
      outplanes[i] = planes[i];
    }
    for (size_t i = num_input; i < num_planes; i++) {
      outplanes[i] = seq.lcm_buffer_planes[i];
    }
    return outplanes;
  }

  if (seq.switch_mode == SwitchMode::MaskedReplace) {
    if (!planes.empty() &&
        seq.lcm_buffer_planes[0].size() == planes[0].size() * 4) {
      auto indexed = join_planes(planes, dim);
      Dimensions scaled(dim.width * 2, dim.height * 2);
      auto scaled_data = (scaler_mode == ScalerMode::Scale2x)
                             ? scale2x_indexed(indexed, dim)
                             : scale_double_indexed(indexed, dim);
      planes = split_planes(scaled_data.data(), scaled.width, scaled.height,
                            static_cast<uint8_t>(planes.size()));
    }
    for (size_t i = 0; i < num_planes; i++) {
      if (i < planes.size()) {
        outplanes[i] = combine_plane_with_mask(seq.lcm_buffer_planes[i],
                                               planes[i], seq.replace_mask);
      } else {
        outplanes[i] = seq.lcm_buffer_planes[i];
      }
    }
    return outplanes;
  }

  return planes;
}

static void start_lcm(FrameSeq& seq) {
  seq.lcm_buffer_planes.clear();
  if (seq.frames.empty()) {
    return;
  }
  size_t plane_count = seq.frames[0].planes.size();
  for (size_t i = 0; i < plane_count; i++) {
    seq.lcm_buffer_planes.emplace_back(
        frameutil::NewPlane(static_cast<uint16_t>(seq.size.width),
                                    static_cast<uint16_t>(seq.size.height)));
  }
  for (auto& plane : seq.lcm_buffer_planes) {
    clear_plane(plane);
  }
  if (seq.switch_mode == SwitchMode::MaskedReplace) {
    seq.replace_mask =
        frameutil::NewPlane(static_cast<uint16_t>(seq.size.width),
                                    static_cast<uint16_t>(seq.size.height));
  }
}

static void start_replace(const Context* ctx, FrameSeq& seq) {
  seq.last_tick = ctx->now_ms();
  seq.timer = 0;
}

static void start_enhance(const Context* ctx, FrameSeq& seq) {
  seq.last_tick = ctx->now_ms();
  seq.timer = 0;
}

static void initialize_frame(FrameSeq& seq) {
  if (seq.frame_index < seq.frames.size()) {
    seq.timer += static_cast<int64_t>(seq.frames[seq.frame_index].delay);
  }
}

static void output_frame(Context* ctx, FrameSeq& seq, const Dimensions& dim,
                         const std::vector<std::vector<uint8_t>>& planes) {
  std::vector<std::vector<uint8_t>> outplanes;
  switch (seq.switch_mode) {
    case SwitchMode::ColorMask:
    case SwitchMode::Follow:
    case SwitchMode::ColorMaskLoop:
      outplanes = render_color_mask(seq, planes, seq.frame_index);
      break;
    case SwitchMode::Replace:
    case SwitchMode::FollowReplace:
    case SwitchMode::ReplaceNoRetrigger:
      outplanes.clear();
      if (seq.frame_index < seq.frames.size()) {
        for (const auto& plane : seq.frames[seq.frame_index].planes) {
          outplanes.push_back(plane.plane);
        }
      }
      break;
    case SwitchMode::LayeredColorMask:
    case SwitchMode::MaskedReplace:
      outplanes = render_lcm(seq, dim, planes, ctx->scaler_mode);
      break;
    default:
      outplanes = planes;
      break;
  }

  Dimensions out_dim = dim;
  if (!outplanes.empty() && outplanes[0].size() == dim.surface() / 2) {
    out_dim = Dimensions(dim.width * 2, dim.height * 2);
  }

  ctx->output.data = join_planes(outplanes, out_dim);
  ctx->output.dimensions = out_dim;
  ctx->output.bitlen = static_cast<uint8_t>(outplanes.size());
  ctx->output.has_frame = true;
}

static void render_animation(Context* ctx, FrameSeq& seq, const Dimensions& dim,
                             const std::vector<std::vector<uint8_t>>& planes) {
  if (seq.switch_mode == SwitchMode::ColorMask ||
      seq.switch_mode == SwitchMode::Replace ||
      seq.switch_mode == SwitchMode::ReplaceNoRetrigger ||
      seq.switch_mode == SwitchMode::ColorMaskLoop) {
    const int64_t now = ctx->now_ms();
    int64_t delay = now - seq.last_tick;
    seq.last_tick = now;
    seq.timer -= delay;
    if (seq.timer > 0) {
      if (seq.frame_index > 0) {
        seq.frame_index--;
      }
      output_frame(ctx, seq, dim, planes);
      seq.frame_index++;
      return;
    }
  }

  // looping color masks start over instead of finishing
  if (seq.switch_mode == SwitchMode::ColorMaskLoop &&
      seq.frame_index >= seq.frames.size() && !seq.frames.empty()) {
    seq.frame_index = 0;
  }

  if (seq.frame_index < seq.frames.size()) {
    if (seq.switch_mode == SwitchMode::LayeredColorMask ||
        seq.switch_mode == SwitchMode::MaskedReplace ||
        seq.switch_mode == SwitchMode::Follow ||
        seq.switch_mode == SwitchMode::FollowReplace) {
      output_frame(ctx, seq, dim, planes);
      return;
    }

    initialize_frame(seq);
    output_frame(ctx, seq, dim, planes);
    seq.frame_index++;
    return;
  }

  seq.switch_mode = SwitchMode::Palette;
  output_frame(ctx, seq, dim, planes);
  seq.is_running = false;
  seq.frame_index = 0;
}

static void detect_follow(FrameSeq& seq, const std::vector<uint8_t>& plane,
                          uint32_t no_mask_crc,
                          const std::vector<std::vector<uint8_t>>& masks,
                          bool reverse) {
  uint32_t frame_index = 0;
  for (const auto& frame : seq.frames) {
    if (no_mask_crc == frame.hash) {
      seq.frame_index = frame_index;
      return;
    }
    if (!masks.empty()) {
      for (const auto& mask : masks) {
        uint32_t mask_crc = checksum_plane_with_mask(plane, mask, reverse);
        if (mask_crc == frame.hash) {
          seq.frame_index = frame_index;
          return;
        }
      }
    }
    frame_index++;
  }
}

static bool detect_lcm(FrameSeq& seq, const std::vector<uint8_t>& plane,
                       uint32_t no_mask_crc, bool reverse, bool clear) {
  uint32_t checksum = no_mask_crc;
  if (seq.masks.empty()) {
    return clear;
  }
  for (int k = -1; k < static_cast<int>(seq.masks.size()); k++) {
    if (k >= 0) {
      checksum = checksum_plane_with_mask(plane, seq.masks[k], reverse);
    }
    for (const auto& frame : seq.frames) {
      if (frame.hash == checksum) {
        if (clear) {
          for (auto& plane_buf : seq.lcm_buffer_planes) {
            clear_plane(plane_buf);
          }
          clear = false;
          if (seq.switch_mode == SwitchMode::MaskedReplace) {
            clear_plane(seq.replace_mask);
          }
        }
        for (size_t i = 0; i < frame.planes.size(); i++) {
          or_plane(frame.planes[i].plane, seq.lcm_buffer_planes[i]);
          if (seq.switch_mode == SwitchMode::MaskedReplace &&
              !frame.mask.empty()) {
            or_plane(frame.mask, seq.replace_mask);
          }
        }
      }
    }
  }
  return clear;
}

static void start_animation(Context* ctx, Mapping& mapping,
                            const Dimensions& dim,
                            const std::vector<std::vector<uint8_t>>& planes) {
  (void)dim;
  (void)planes;
  if (!ctx->pal) {
    return;
  }
  if (mapping.mode == SwitchMode::Event) {
    return;
  }
  if (ctx->active_seq &&
      (ctx->active_seq->switch_mode == SwitchMode::LayeredColorMask ||
       ctx->active_seq->switch_mode == SwitchMode::MaskedReplace) &&
      mapping.mode == ctx->active_seq->switch_mode &&
      mapping.offset == ctx->active_seq->offset) {
    return;
  }
  // modes 8 and 9 do not restart when their trigger shows up again
  if (ctx->active_seq && ctx->active_seq->is_running &&
      (ctx->active_seq->switch_mode == SwitchMode::ReplaceNoRetrigger ||
       ctx->active_seq->switch_mode == SwitchMode::ColorMaskLoop) &&
      mapping.is_animation() && mapping.offset == ctx->active_seq->offset) {
    return;
  }

  if (ctx->active_seq) {
    ctx->active_seq->is_running = false;
    ctx->active_seq = nullptr;
  }

  Palette* palette = find_palette(ctx->pal.get(), mapping.palette_index);
  if (!palette) {
    return;
  }
  ctx->palette = palette;
  ctx->palette_reset_at = -1;

  if (!mapping.is_animation() && mapping.duration > 0) {
    ctx->palette_reset_at = ctx->now_ms() + mapping.duration;
  }

  if (!mapping.is_animation()) {
    return;
  }

  if (!ctx->vni) {
    return;
  }
  ctx->active_seq = find_animation(ctx->vni.get(), mapping.offset, mapping.mode);
  if (!ctx->active_seq) {
    return;
  }
  ctx->active_seq->switch_mode = mapping.mode;
  ctx->active_seq->frame_index = 0;
  ctx->active_seq->is_running = true;

  switch (mapping.mode) {
    case SwitchMode::ColorMask:
    case SwitchMode::Follow:
    case SwitchMode::ColorMaskLoop:
      start_enhance(ctx, *ctx->active_seq);
      break;
    case SwitchMode::Replace:
    case SwitchMode::FollowReplace:
    case SwitchMode::ReplaceNoRetrigger:
      start_replace(ctx, *ctx->active_seq);
      break;
    case SwitchMode::LayeredColorMask:
    case SwitchMode::MaskedReplace:
      start_lcm(*ctx->active_seq);
      break;
    default:
      break;
  }
  // Not rendered here: Vni_Colorize renders the running scene once per input
  // frame, after trigger_animation has also run the LCM / follow detection.
  // Rendering here as well advanced timed scenes twice on their trigger frame,
  // skipping frame 0 whenever it has no delay.
}

static void trigger_animation(Context* ctx, const Dimensions& dim,
                              const std::vector<std::vector<uint8_t>>& planes,
                              bool reverse) {
  if (!ctx->pal || ctx->pal->mappings.empty()) {
    return;
  }
  uint32_t nomask_crc = 0;
  bool clear = true;
  for (const auto& plane : planes) {
    auto mapping = find_mapping(ctx->pal.get(), plane, reverse, &nomask_crc);
    if (mapping) {
      start_animation(ctx, *mapping, dim, planes);
      if (ctx->active_seq &&
          ctx->active_seq->switch_mode != SwitchMode::LayeredColorMask &&
          ctx->active_seq->switch_mode != SwitchMode::MaskedReplace) {
        return;
      }
    }
    if (ctx->active_seq) {
      if (ctx->active_seq->switch_mode == SwitchMode::LayeredColorMask ||
          ctx->active_seq->switch_mode == SwitchMode::MaskedReplace) {
        clear = detect_lcm(*ctx->active_seq, plane, nomask_crc, reverse, clear);
      } else if (ctx->active_seq->switch_mode == SwitchMode::Follow ||
                 ctx->active_seq->switch_mode == SwitchMode::FollowReplace) {
        detect_follow(*ctx->active_seq, plane, nomask_crc, ctx->pal->masks,
                      reverse);
      }
    }
  }
}

static void render(Context* ctx, const Dimensions& dim,
                   std::vector<std::vector<uint8_t>> planes) {
  if (!ctx->pal || !ctx->palette) {
    return;
  }
  Dimensions out_dim = dim;
  if (ctx->vni && (dim.width * 2 == ctx->vni->dimensions.width &&
                   dim.height * 2 == ctx->vni->dimensions.height)) {
    auto indexed = join_planes(planes, dim);
    if (ctx->scaler_mode == ScalerMode::Scale2x ||
        ctx->scaler_mode == ScalerMode::ScaleDouble) {
      indexed = (ctx->scaler_mode == ScalerMode::Scale2x)
                    ? scale2x_indexed(indexed, dim)
                    : scale_double_indexed(indexed, dim);
      out_dim = Dimensions(dim.width * 2, dim.height * 2);
      planes = split_planes(indexed.data(), out_dim.width, out_dim.height,
                            static_cast<uint8_t>(planes.size()));
    }
  }

  ctx->output.data = join_planes(planes, out_dim);
  ctx->output.dimensions = out_dim;
  ctx->output.bitlen = static_cast<uint8_t>(planes.size());
  ctx->output.has_frame = true;
}

static void maybe_reset_palette(Context* ctx) {
  if (ctx->palette_reset_at < 0) {
    return;
  }
  if (ctx->now_ms() >= ctx->palette_reset_at) {
    if (ctx->default_palette) {
      ctx->palette = ctx->default_palette;
    }
    ctx->palette_reset_at = -1;
  }
}

}  // namespace vni

using namespace vni;

namespace {

int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool hex_to_key16(const char* hex, uint8_t out[16]) {
  if (!hex) return false;
  size_t n = std::strlen(hex);
  if (n != 32) return false;
  for (size_t i = 0; i < 16; ++i) {
    int hi = hex_nibble(hex[2 * i]);
    int lo = hex_nibble(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}

bool gunzip_buffer(const uint8_t* in, size_t in_len,
                   std::vector<uint8_t>* out) {
  z_stream zs;
  std::memset(&zs, 0, sizeof(zs));
  if (inflateInit2(&zs, 15 + 32) != Z_OK) {
    return false;
  }
  zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(in));
  zs.avail_in = static_cast<uInt>(in_len);
  std::vector<uint8_t> chunk(64 * 1024);
  int ret;
  do {
    zs.next_out = chunk.data();
    zs.avail_out = static_cast<uInt>(chunk.size());
    ret = inflate(&zs, Z_NO_FLUSH);
    if (ret != Z_OK && ret != Z_STREAM_END) {
      inflateEnd(&zs);
      return false;
    }
    out->insert(out->end(), chunk.data(),
                chunk.data() + (chunk.size() - zs.avail_out));
  } while (ret != Z_STREAM_END);
  inflateEnd(&zs);
  return true;
}

bool read_be_u16(std::istream& in, uint16_t* v) {
  uint8_t b[2];
  in.read(reinterpret_cast<char*>(b), 2);
  if (in.gcount() != 2) return false;
  *v = static_cast<uint16_t>((b[0] << 8) | b[1]);
  return true;
}

bool read_be_u32(std::istream& in, uint32_t* v) {
  uint8_t b[4];
  in.read(reinterpret_cast<char*>(b), 4);
  if (in.gcount() != 4) return false;
  *v = (static_cast<uint32_t>(b[0]) << 24) |
       (static_cast<uint32_t>(b[1]) << 16) |
       (static_cast<uint32_t>(b[2]) << 8) | static_cast<uint32_t>(b[3]);
  return true;
}

bool load_pac_into_context(const char* pac_path, const char* vni_key,
                           Context* ctx) {
  uint8_t key[16];
  if (!hex_to_key16(vni_key, key)) {
    std::fprintf(
        stderr,
        "VNI: invalid PAC key (must be 32 hex chars); refusing to load %s\n",
        pac_path);
    return false;
  }
  std::ifstream pac(pac_path, std::ios::binary);
  if (!pac.is_open()) return false;
  char magic[4] = {0, 0, 0, 0};
  pac.read(magic, 4);
  if (pac.gcount() != 4 || std::memcmp(magic, "PAC ", 4) != 0) {
    std::fprintf(stderr, "VNI: %s is not a valid PAC file\n", pac_path);
    return false;
  }
  const int version = pac.get();
  if (version < 1 || version > 2) {
    std::fprintf(stderr, "VNI: %s is PAC v%d, only v1 and v2 are supported\n",
                 pac_path, version);
    return false;
  }
  while (pac.peek() != std::char_traits<char>::eof()) {
    uint16_t type;
    uint32_t len;
    if (!read_be_u16(pac, &type) || !read_be_u32(pac, &len)) {
      std::fprintf(stderr, "VNI: malformed PAC chunk header in %s\n",
                   pac_path);
      return false;
    }
    if (len == 0 || (len % 16) != 0) {
      std::fprintf(stderr, "VNI: bad PAC chunk size %u in %s\n",
                   static_cast<unsigned>(len), pac_path);
      return false;
    }
    std::vector<uint8_t> enc(len);
    pac.read(reinterpret_cast<char*>(enc.data()), len);
    if (static_cast<uint32_t>(pac.gcount()) != len) {
      std::fprintf(stderr, "VNI: short read on PAC chunk in %s\n", pac_path);
      return false;
    }
    if (version == 2) {
      // PAC v2 reverses all 32 bits of every four-byte word of the ciphertext
      // (byte order and the bits of each byte). The operation is its own
      // inverse and restores the v1 AES ciphertext (dmd-extensions
      // VniLoader.DecodePacV2).
      for (size_t i = 0; i + 4 <= enc.size(); i += 4) {
        const uint8_t b0 = reverse_bits(enc[i + 3]);
        const uint8_t b1 = reverse_bits(enc[i + 2]);
        const uint8_t b2 = reverse_bits(enc[i + 1]);
        const uint8_t b3 = reverse_bits(enc[i]);
        enc[i] = b0;
        enc[i + 1] = b1;
        enc[i + 2] = b2;
        enc[i + 3] = b3;
      }
    }
    auto plain = aes128_cbc_decrypt(enc.data(), enc.size(), key, key);
    std::vector<uint8_t> raw;
    if (!gunzip_buffer(plain.data(), plain.size(), &raw)) {
      std::fprintf(stderr, "VNI: PAC chunk decompression failed in %s\n",
                   pac_path);
      return false;
    }
    std::string asStr(raw.begin(), raw.end());
    std::istringstream iss(asStr, std::ios::binary);
    if (type == 1) {
      auto pal = std::make_unique<PalFile>();
      if (!read_pal_file(iss, pal.get())) return false;
      ctx->pal = std::move(pal);
    } else if (type == 2) {
      // the animation chunk is VNI or FSQ; FSQ needs the palette's mappings,
      // and the palette chunk comes first
      auto vni_obj = std::make_unique<VniFile>();
      if (!read_animation_file(raw, ctx->pal.get(), vni_obj.get()))
        return false;
      ctx->vni = std::move(vni_obj);
    } else {
      std::fprintf(stderr, "VNI: unknown PAC chunk type %u in %s\n",
                   static_cast<unsigned>(type), pac_path);
      return false;
    }
  }
  return true;
}

}  // namespace

Vni_Context* Vni_LoadFromPaths(const char* pal_path, const char* vni_path,
                               const char* pac_path, const char* vni_key) {
  auto ctx = std::make_unique<Context>();

  if (pac_path && pac_path[0] != '\0') {
    if (!load_pac_into_context(pac_path, vni_key, ctx.get())) {
      return nullptr;
    }
  }

  if (pal_path && pal_path[0] != '\0') {
    std::ifstream pal_file(pal_path, std::ios::binary);
    if (pal_file.is_open()) {
      auto pal = std::make_unique<PalFile>();
      if (!read_pal_file(pal_file, pal.get())) {
        return nullptr;
      }
      ctx->pal = std::move(pal);
    }
  }
  // vni_path is the animation file: a .vni, or the .fsq of a v1 palette
  if (vni_path && vni_path[0] != '\0') {
    std::ifstream vni_file(vni_path, std::ios::binary);
    if (vni_file.is_open()) {
      std::vector<uint8_t> data((std::istreambuf_iterator<char>(vni_file)),
                                std::istreambuf_iterator<char>());
      auto vni_obj = std::make_unique<VniFile>();
      if (!read_animation_file(data, ctx->pal.get(), vni_obj.get())) {
        return nullptr;
      }
      ctx->vni = std::move(vni_obj);
    }
  }

  if (!ctx->pal) {
    return nullptr;
  }

  if (ctx->pal->default_palette_index >= 0 &&
      ctx->pal->default_palette_index <
          static_cast<int>(ctx->pal->palettes.size())) {
    ctx->default_palette = &ctx->pal->palettes[ctx->pal->default_palette_index];
    ctx->palette = ctx->default_palette;
  }

  return reinterpret_cast<Vni_Context*>(ctx.release());
}

void Vni_Dispose(Vni_Context* ctx) {
  if (!ctx) {
    return;
  }
  auto* context = reinterpret_cast<Context*>(ctx);
  delete context;
}

const Vni_Frame_Struc* Vni_GetFrame(const Vni_Context* ctx) {
  if (!ctx) {
    return nullptr;
  }
  auto* context = reinterpret_cast<const Context*>(ctx);
  static Vni_Frame_Struc frame;
  frame.width = context->output.dimensions.width;
  frame.height = context->output.dimensions.height;
  frame.bitlen = context->output.bitlen;
  frame.has_frame = context->output.has_frame ? 1 : 0;
  frame.frame = context->output.data.data();
  frame.palette = context->output.palette.data();
  return &frame;
}

uint32_t Vni_SetPalette(Vni_Context* ctx, uint32_t palette_index) {
  if (!ctx || palette_index > 0xffff) {
    return 0;
  }
  auto* context = reinterpret_cast<Context*>(ctx);
  if (!context->pal) {
    return 0;
  }
  if (context->active_seq) {
    context->active_seq->is_running = false;
    context->active_seq = nullptr;
  }
  Palette* palette = find_palette(context->pal.get(), static_cast<uint16_t>(palette_index));
  if (!palette) {
    return 0;
  }
  context->palette = palette;
  context->palette_reset_at = -1;
  context->reset_embedded = false;
  context->last_embedded_palette = -1;
  return 1;
}

void Vni_SetTime(Vni_Context* ctx, int64_t time_ms) {
  if (!ctx) {
    return;
  }
  auto* context = reinterpret_cast<Context*>(ctx);
  context->fixed_time_ms = time_ms < 0 ? -1 : time_ms;
}

void Vni_SetScalerMode(Vni_Context* ctx, uint32_t mode) {
  if (!ctx) {
    return;
  }
  auto* context = reinterpret_cast<Context*>(ctx);
  context->scaler_mode = static_cast<ScalerMode>(mode);
}

uint32_t Vni_Has128x32Animation(const Vni_Context* ctx) {
  if (!ctx) {
    return 0;
  }
  auto* context = reinterpret_cast<const Context*>(ctx);
  if (!context->pal || context->pal->masks.empty()) {
    return 0;
  }
  return context->pal->masks[0].size() == 512 ? 1 : 0;
}

uint32_t Vni_Colorize(Vni_Context* ctx, const uint8_t* frame, uint32_t width,
                      uint32_t height, uint8_t bitlen) {
  if (!ctx || !frame) {
    return 0;
  }
  auto* context = reinterpret_cast<Context*>(ctx);
  if (!context->pal || !context->palette) {
    return 0;
  }

  Dimensions dim(width, height);
  context->output.has_frame = false;

  if (bitlen == 4 && context->pal->palettes.size() > 1 && !context->vni) {
    if (frame[0] == 0x08 && frame[1] == 0x09 && frame[2] == 0x0a &&
        frame[3] == 0x0b) {
      uint32_t new_pal = static_cast<uint32_t>(frame[5]) * 8 + frame[4];
      if (static_cast<size_t>(new_pal) < context->pal->palettes.size()) {
        context->palette = &context->pal->palettes[new_pal];
        if (!context->palette->is_persistent()) {
          context->reset_embedded = true;
        }
        context->last_embedded_palette = static_cast<int>(new_pal);
      }
    } else if (context->reset_embedded) {
      if (context->default_palette) {
        context->palette = context->default_palette;
      }
      context->reset_embedded = false;
    }
  }

  const uint8_t* effective_frame = frame;
  std::vector<uint8_t> padded_frame;

  Dimensions standard;
  if (dim.width < standard.width || dim.height < standard.height) {
    padded_frame.resize(standard.surface(), 0);
    FrameUtil::Helper::CenterIndexed(
        padded_frame.data(), static_cast<uint16_t>(standard.width),
        static_cast<uint8_t>(standard.height), frame,
        static_cast<uint16_t>(dim.width), static_cast<uint8_t>(dim.height));
    effective_frame = padded_frame.data();
    dim = standard;
  }

  auto planes = split_planes(effective_frame, dim.width, dim.height, bitlen);

  if (!context->pal->mappings.empty()) {
    trigger_animation(context, dim, planes, false);
  }

  if (context->active_seq && context->active_seq->is_running) {
    render_animation(context, *context->active_seq, dim, planes);
  } else {
    render(context, dim, planes);
  }

  maybe_reset_palette(context);

  if (context->output.has_frame) {
    size_t colors = 1u << context->output.bitlen;
    context->output.palette = expand_palette(*context->palette, colors);
  }

  return context->output.has_frame ? 1 : 0;
}
