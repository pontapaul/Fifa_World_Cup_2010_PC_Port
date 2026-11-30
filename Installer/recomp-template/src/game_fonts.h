// The title's own menu fonts, for the overlays of the runtime.
//
// Copyright (c) 2026, world-cup-2010-pc-port contributors
// All rights reserved.
//
// BSD 3-Clause License
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice,
//    this list of conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright notice,
//    this list of conditions and the following disclaimer in the documentation
//    and/or other materials provided with the distribution.
//
// 3. Neither the name of the copyright holder nor the names of its
//    contributors may be used to endorse or promote products derived from this
//    software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.

#pragma once

#include <rex/logging.h>
#include <rex/ui/guide_font.h>

#include <imgui.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

// The runtime looks for its overlay fonts in data0.big, under names and in a
// compression ("chunklzx") that are those of another title.  This one keeps
// its menu fonts in data1.big, packed with RefPack.
namespace game_fonts {

inline uint32_t Be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

// Reads an entry of a BIG4 archive; `wanted` is in lower case.  Empty if it is
// not there or the archive is damaged.
inline std::vector<uint8_t> ReadBigEntry(const std::filesystem::path& archive,
                                         std::string_view wanted) {
  std::ifstream file(archive, std::ios::binary | std::ios::ate);
  if (!file) {
    return {};
  }
  const uint64_t file_size = static_cast<uint64_t>(file.tellg());
  uint8_t head[16];
  file.seekg(0);
  if (!file.read(reinterpret_cast<char*>(head), sizeof(head)) ||
      std::memcmp(head, "BIG4", 4) != 0) {
    return {};
  }
  const uint32_t count = Be32(head + 8);
  const uint32_t header_size = Be32(head + 12);
  if (header_size <= sizeof(head) || header_size > file_size) {
    return {};
  }
  std::vector<uint8_t> table(header_size - sizeof(head));
  if (!file.read(reinterpret_cast<char*>(table.data()),
                 static_cast<std::streamsize>(table.size()))) {
    return {};
  }
  size_t p = 0;
  for (uint32_t i = 0; i < count && p + 8 < table.size(); ++i) {
    const uint32_t offset = Be32(&table[p]);
    const uint32_t size = Be32(&table[p + 4]);
    const auto name_begin = table.begin() + static_cast<std::ptrdiff_t>(p + 8);
    const auto name_end = std::find(name_begin, table.end(), uint8_t(0));
    if (name_end == table.end()) {
      break;
    }
    p = static_cast<size_t>(name_end - table.begin()) + 1;
    if (!std::equal(name_begin, name_end, wanted.begin(), wanted.end(),
                    [](uint8_t a, char b) { return std::tolower(a) == b; })) {
      continue;
    }
    if (uint64_t(offset) + size > file_size) {
      break;
    }
    std::vector<uint8_t> data(size);
    file.seekg(offset);
    if (!file.read(reinterpret_cast<char*>(data.data()), size)) {
      break;
    }
    return data;
  }
  return {};
}

// RefPack: literal bytes and copies of what has already been produced.  Empty
// if the data is damaged; every length is checked against both buffers.
inline std::vector<uint8_t> DecompressRefPack(const std::vector<uint8_t>& in) {
  constexpr size_t kMaxSize = size_t(16) << 20;
  if (in.size() < 2 || in[1] != 0xFB) {
    return {};
  }
  const size_t field = (in[0] & 0x80) ? 4 : 3;
  size_t p = 2 + ((in[0] & 0x01) ? field : 0);  // the packed size, if present
  if (p + field > in.size()) {
    return {};
  }
  size_t size = 0;
  for (size_t i = 0; i < field; ++i) {
    size = (size << 8) | in[p++];
  }
  if (!size || size > kMaxSize) {
    return {};
  }

  std::vector<uint8_t> out;
  out.reserve(size);
  for (bool last = false; !last;) {
    if (p >= in.size()) {
      return {};
    }
    const uint32_t a = in[p];
    const size_t length = a < 0x80 ? 2 : a < 0xC0 ? 3 : a < 0xE0 ? 4 : 1;
    if (p + length > in.size()) {
      return {};
    }
    size_t plain = 0, copy = 0, distance = 0;
    if (length == 2) {
      plain = a & 0x03;
      copy = ((a & 0x1C) >> 2) + 3;
      distance = ((a & 0x60) << 3) + in[p + 1] + 1;
    } else if (length == 3) {
      plain = in[p + 1] >> 6;
      copy = (a & 0x3F) + 4;
      distance = ((in[p + 1] & 0x3Fu) << 8) + in[p + 2] + 1;
    } else if (length == 4) {
      plain = a & 0x03;
      copy = ((a & 0x0C) << 6) + in[p + 3] + 5;
      distance = ((a & 0x10) << 12) + (uint32_t(in[p + 1]) << 8) + in[p + 2] + 1;
    } else if (a < 0xFC) {
      plain = ((a & 0x1F) << 2) + 4;
    } else {
      plain = a & 0x03;
      last = true;
    }
    p += length;
    if (plain > in.size() - p || plain + copy > size - out.size() ||
        (copy && distance > out.size() + plain)) {
      return {};
    }
    out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(p),
               in.begin() + static_cast<std::ptrdiff_t>(p + plain));
    p += plain;
    // Byte by byte: a copy may overlap what it produces.
    for (size_t i = 0; i < copy; ++i) {
      out.push_back(out[out.size() - distance]);
    }
  }
  if (out.size() != size) {
    return {};
  }
  return out;
}

inline ImFont* AddFont(ImFontAtlas* atlas, const std::filesystem::path& archive,
                       std::string_view entry) {
  const std::vector<uint8_t> ttf = DecompressRefPack(ReadBigEntry(archive, entry));
  constexpr uint8_t kTrueType[4] = {0x00, 0x01, 0x00, 0x00};
  if (ttf.size() < sizeof(kTrueType) ||
      std::memcmp(ttf.data(), kTrueType, sizeof(kTrueType)) != 0) {
    REXLOG_WARN("Game UI font {} could not be loaded from {}", entry, archive.string());
    return nullptr;
  }
  void* copy = ImGui::MemAlloc(ttf.size());  // owned by the atlas
  std::memcpy(copy, ttf.data(), ttf.size());
  // Latin, with the accents of the languages of the title.
  static const ImWchar kRanges[] = {0x0020, 0x017F, 0};
  ImFontConfig config;
  config.OversampleH = config.OversampleV = 2;
  return atlas->AddFontFromMemoryTTF(copy, static_cast<int>(ttf.size()), 48.0f, &config,
                                     kRanges);
}

// Sets the fonts the overlays use; the runtime leaves them alone once set.
inline void Load(ImFontAtlas* atlas, const std::filesystem::path& game_data_root) {
  const auto archive = game_data_root / "data1.big";
  rex::ui::g_guide_font =
      AddFont(atlas, archive, "data/ui/fonts/eafrutigerltboldcon-mod.ttf");
  rex::ui::g_guide_font_light =
      AddFont(atlas, archive, "data/ui/fonts/eafrutigerceroman-mod.ttf");
  REXLOG_INFO("Game UI fonts: bold={} regular={}", rex::ui::g_guide_font != nullptr,
              rex::ui::g_guide_font_light != nullptr);
}

}  // namespace game_fonts
