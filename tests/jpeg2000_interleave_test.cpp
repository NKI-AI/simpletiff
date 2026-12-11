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

// Interleaving of JPEG 2000 components without colour conversion (e.g. Aperio
// 33005, RGB): the direct path for full-resolution 8-bit components must give
// exactly what the generic sampler gives, and the other layouts must still go
// through the generic sampler.

#include <algorithm>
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

// An image of `numcomps` components with random samples in [0, 2^prec).
ImagePtr MakeImage(uint32_t numcomps, uint32_t w, uint32_t h, uint32_t prec,
                   uint32_t chroma_dx = 1, uint32_t x0 = 0) {
  std::vector<opj_image_cmptparm_t> params(numcomps);
  for (uint32_t c = 0; c < numcomps; ++c) {
    auto& p = params[c];
    p.prec = prec;
    p.sgnd = 0;
    p.dx = c == 0 ? 1 : chroma_dx;
    p.dy = 1;
    p.x0 = x0;
    p.y0 = 0;
    p.w = (w + p.dx - 1) / p.dx;
    p.h = h;
  }
  ImagePtr image(opj_image_create(numcomps, params.data(), OPJ_CLRSPC_SRGB));
  image->x0 = x0;
  image->y0 = 0;
  image->x1 = x0 + w;
  image->y1 = h;
  std::mt19937 rng(42);
  const auto max_value = static_cast<OPJ_INT32>((1u << prec) - 1u);
  std::uniform_int_distribution<OPJ_INT32> sample(0, max_value);
  for (uint32_t c = 0; c < numcomps; ++c) {
    const auto& comp = image->comps[c];
    const size_t n = static_cast<size_t>(comp.w) * comp.h;
    for (size_t i = 0; i < n; ++i) {
      comp.data[i] = sample(rng);
    }
    comp.data[0] = 0;  // both ends of the range
    comp.data[n - 1] = max_value;
  }
  return image;
}

// The generic sampler's semantics (OpenJPEG's upsample_image_components()),
// written out independently: 8-bit output, little endian.
std::vector<uint8_t> Reference(const opj_image_t& image) {
  const uint32_t width = image.x1 - image.x0;
  const uint32_t height = image.y1 - image.y0;
  std::vector<uint8_t> out(static_cast<size_t>(width) * height *
                           image.numcomps);
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      for (uint32_t c = 0; c < image.numcomps; ++c) {
        const auto& comp = image.comps[c];
        // The component grid can start right of the image origin; samples
        // left of it, or past its end, are 0.
        const uint32_t xoff = comp.dx * comp.x0 - image.x0;
        const uint32_t sx = x < xoff ? comp.w : (x - xoff) / comp.dx;
        const uint32_t sy = y / comp.dy;
        const uint32_t v =
            sx < comp.w && sy < comp.h
                ? static_cast<uint32_t>(comp.data[sy * comp.w + sx])
                : 0u;
        out[(static_cast<size_t>(y) * width + x) * image.numcomps + c] =
            static_cast<uint8_t>(std::min(v, 255u));
      }
    }
  }
  return out;
}

std::vector<uint8_t> Pack(const opj_image_t& image, uint16_t bits) {
  int w = 0;
  int h = 0;
  std::vector<uint8_t> out;
  auto status =
      PackInterleavedForTest(image, /*file_big_endian=*/false, bits,
                             static_cast<uint16_t>(image.numcomps),
                             /*convert_ycbcr_to_rgb=*/false, w, h, out);
  EXPECT_TRUE(status.ok());
  EXPECT_EQ(static_cast<uint32_t>(w), image.x1 - image.x0);
  EXPECT_EQ(static_cast<uint32_t>(h), image.y1 - image.y0);
  return out;
}

TEST(Jpeg2000InterleaveTest, FullResolutionRgbMatchesGenericSampler) {
  auto image = MakeImage(3, 240, 240, 8);
  EXPECT_EQ(Pack(*image, 8), Reference(*image));
}

TEST(Jpeg2000InterleaveTest, FullResolutionFourComponentsMatchGenericSampler) {
  auto image = MakeImage(4, 37, 11, 8);
  EXPECT_EQ(Pack(*image, 8), Reference(*image));
}

TEST(Jpeg2000InterleaveTest, LowPrecisionSamplesAreCopiedUnscaled) {
  // Like the generic sampler, samples are not rescaled to 8 bits.
  auto image = MakeImage(3, 16, 16, 5);
  EXPECT_EQ(Pack(*image, 8), Reference(*image));
}

TEST(Jpeg2000InterleaveTest, SubsampledComponentsUseGenericSampler) {
  auto image = MakeImage(3, 31, 7, 8, /*chroma_dx=*/2);
  EXPECT_EQ(Pack(*image, 8), Reference(*image));
}

TEST(Jpeg2000InterleaveTest, OffsetImageUsesGenericSampler) {
  // Odd image x0 with subsampled chroma: the component grid starts left of
  // the image, which only the generic sampler handles.
  auto image = MakeImage(3, 9, 3, 8, /*chroma_dx=*/2, /*x0=*/1);
  EXPECT_EQ(Pack(*image, 8), Reference(*image));
}

TEST(Jpeg2000InterleaveTest, SixteenBitUsesGenericSampler) {
  auto image = MakeImage(3, 8, 4, 12);
  const auto out = Pack(*image, 16);
  ASSERT_EQ(out.size(), 8u * 4u * 3u * 2u);
  for (uint32_t c = 0; c < 3; ++c) {
    for (size_t i = 0; i < 8u * 4u; ++i) {
      const size_t at = (i * 3 + c) * 2;
      const uint32_t v = out[at] | (out[at + 1] << 8);
      EXPECT_EQ(v, static_cast<uint32_t>(image->comps[c].data[i]));
    }
  }
}

}  // namespace
}  // namespace simpletiff

#endif  // SIMPLETIFF_HAS_OPENJPEG
