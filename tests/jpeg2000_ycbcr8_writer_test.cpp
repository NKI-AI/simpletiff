// Copyright 2026 Jonas Teuwen. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// 8-bit YCbCr -> RGB output (e.g. Aperio 33003) has its own writer. For every
// sampling pattern, including odd sizes and odd origins, its output must equal
// the generic writer's, which 16-bit output from the same 8-bit components
// goes through: same tables and clamping, values in the low byte.

#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include "aifocore/status/result.h"
#include "gtest/gtest.h"

#if defined(SIMPLETIFF_HAS_OPENJPEG)

extern "C" {
#include "openjpeg.h"
}  // extern "C"

namespace simpletiff {

// Declared in src/jpeg2000.cpp for test-only use.
aifocore::Result<void> PackInterleavedForTest(
    const opj_image_t& image, bool file_big_endian,
    uint16_t expected_bits_per_sample, uint16_t expected_samples_per_pixel,
    bool convert_ycbcr_to_rgb, int& out_width, int& out_height,
    std::vector<uint8_t>& out);

namespace {

struct ImageDeleter {
  void operator()(opj_image_t* image) const { opj_image_destroy(image); }
};
using ImagePtr = std::unique_ptr<opj_image_t, ImageDeleter>;

// 8-bit Y, Cb, Cr with chroma sub-sampled by (dx, dy), random samples.
ImagePtr MakeYcc(uint32_t w, uint32_t h, uint32_t dx, uint32_t dy, uint32_t x0,
                 uint32_t y0) {
  opj_image_cmptparm_t params[3]{};
  for (uint32_t c = 0; c < 3; ++c) {
    auto& p = params[c];
    p.prec = 8;
    p.sgnd = 0;
    p.dx = c == 0 ? 1 : dx;
    p.dy = c == 0 ? 1 : dy;
    p.x0 = (x0 + p.dx - 1) / p.dx;
    p.y0 = (y0 + p.dy - 1) / p.dy;
    p.w = (w + p.dx - 1) / p.dx;
    p.h = (h + p.dy - 1) / p.dy;
  }
  ImagePtr image(opj_image_create(3, params, OPJ_CLRSPC_SYCC));
  image->x0 = x0;
  image->y0 = y0;
  image->x1 = x0 + w;
  image->y1 = y0 + h;
  std::mt19937 rng(7);
  std::uniform_int_distribution<OPJ_INT32> sample(0, 255);
  for (uint32_t c = 0; c < 3; ++c) {
    const auto& comp = image->comps[c];
    const size_t n = static_cast<size_t>(comp.w) * comp.h;
    for (size_t i = 0; i < n; ++i) {
      comp.data[i] = sample(rng);
    }
    comp.data[0] = 0;  // both ends of the range
    comp.data[n - 1] = 255;
  }
  return image;
}

std::vector<uint8_t> Pack(const opj_image_t& image, uint16_t bits) {
  int w = 0;
  int h = 0;
  std::vector<uint8_t> out;
  auto status =
      PackInterleavedForTest(image, /*file_big_endian=*/false, bits,
                             /*expected_samples_per_pixel=*/3,
                             /*convert_ycbcr_to_rgb=*/true, w, h, out);
  EXPECT_TRUE(status.ok());
  return out;
}

void ExpectWritersAgree(uint32_t w, uint32_t h, uint32_t dx, uint32_t dy,
                        uint32_t x0, uint32_t y0) {
  auto image = MakeYcc(w, h, dx, dy, x0, y0);
  const auto out8 = Pack(*image, 8);
  const auto out16 = Pack(*image, 16);
  ASSERT_EQ(out8.size(), static_cast<size_t>(w) * h * 3);
  ASSERT_EQ(out16.size(), out8.size() * 2);
  for (size_t i = 0; i < out8.size(); ++i) {
    ASSERT_EQ(out16[2 * i + 1], 0) << "sample " << i;
    ASSERT_EQ(out8[i], out16[2 * i]) << "sample " << i;
  }
}

TEST(Jpeg2000Ycbcr8WriterTest, Sampling444) {
  ExpectWritersAgree(17, 5, 1, 1, 0, 0);
}

TEST(Jpeg2000Ycbcr8WriterTest, Sampling422) {
  ExpectWritersAgree(240, 240, 2, 1, 0, 0);
}

TEST(Jpeg2000Ycbcr8WriterTest, Sampling422OddWidthAndOrigin) {
  ExpectWritersAgree(13, 3, 2, 1, 1, 0);
}

TEST(Jpeg2000Ycbcr8WriterTest, Sampling420) {
  ExpectWritersAgree(16, 8, 2, 2, 0, 0);
}

TEST(Jpeg2000Ycbcr8WriterTest, Sampling420OddSizeAndOrigin) {
  ExpectWritersAgree(13, 7, 2, 2, 1, 1);
}

}  // namespace
}  // namespace simpletiff

#endif  // SIMPLETIFF_HAS_OPENJPEG
