// Copyright 2025 Jonas Teuwen. All Rights Reserved.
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

#include "simpletiff/io_utils.h"

// The following is needed on gcc-11, and must take precedence over
// <jpeglib.h>: it uses global FILE*. <cstdio> only guarantees std::FILE.
#include <stdio.h>

#include <jpeglib.h>

#include <algorithm>
#include <csetjmp>
#include <span>
#include <utility>
#include <vector>

#include "simpletiff/reader.h"

namespace simpletiff {

DecodeContext::DecodeContext() = default;

DecodeContext::~DecodeContext() {
  if (jpeg_cinfo) {
    jpeg_destroy_decompress(jpeg_cinfo);
    delete jpeg_cinfo;
    delete jpeg_err;
  }
}

DecodeContext::DecodeContext(DecodeContext&& other) noexcept
    : jpeg_stream_buffer(std::move(other.jpeg_stream_buffer)),
      temp_buffer(std::move(other.temp_buffer)),
      jpeg_cinfo(other.jpeg_cinfo),
      jpeg_err(other.jpeg_err) {
  other.jpeg_cinfo = nullptr;
  other.jpeg_err = nullptr;
}

DecodeContext& DecodeContext::operator=(DecodeContext&& other) noexcept {
  if (this != &other) {
    if (jpeg_cinfo) {
      jpeg_destroy_decompress(jpeg_cinfo);
      delete jpeg_cinfo;
      delete jpeg_err;
    }

    jpeg_stream_buffer = std::move(other.jpeg_stream_buffer);
    temp_buffer = std::move(other.temp_buffer);
    jpeg_cinfo = other.jpeg_cinfo;
    jpeg_err = other.jpeg_err;

    other.jpeg_cinfo = nullptr;
    other.jpeg_err = nullptr;
  }
  return *this;
}

namespace {

void SilentJpegOutputMessage(j_common_ptr cinfo) {
  (void)cinfo;  // Suppress all libjpeg warnings.
}

// libjpeg's default error_exit calls exit(). Jump back to DecodeJpeg instead,
// so a tile that cannot be decoded fails that decode, not the whole process.
[[noreturn]] void JumpToDecodeJpeg(j_common_ptr cinfo) {
  std::longjmp(*static_cast<std::jmp_buf*>(cinfo->client_data), 1);
}

// libjpeg only warns on corrupt entropy-coded data ("Corrupt JPEG data:
// premature end of data segment", a missing restart marker, ...) and fills the
// rest of the image with grey. Fail the decode instead, so a damaged tile is
// not returned as if it were image data.
void FailOnJpegWarning(j_common_ptr cinfo, int msg_level) {
  if (msg_level < 0) {
    JumpToDecodeJpeg(cinfo);
  }
}

void EnsureJpegDecompressor(DecodeContext& ctx) {
  // Lazily create + reuse the decompressor: setup is expensive and the
  // calling tile executor reuses one DecodeContext per worker thread.
  if (!ctx.jpeg_cinfo) {
    ctx.jpeg_err = new jpeg_error_mgr;
    ctx.jpeg_cinfo = new jpeg_decompress_struct;
    ctx.jpeg_cinfo->err = jpeg_std_error(ctx.jpeg_err);
    ctx.jpeg_err->output_message = SilentJpegOutputMessage;
    jpeg_create_decompress(ctx.jpeg_cinfo);
    // Only after creation: DecodeJpeg sets the jump target for each decode.
    ctx.jpeg_err->error_exit = JumpToDecodeJpeg;
    ctx.jpeg_err->emit_message = FailOnJpegWarning;
  } else {
    jpeg_abort_decompress(ctx.jpeg_cinfo);
  }
}

}  // namespace

bool DecodeJpeg(DecodeContext& ctx, std::span<const uint8_t> jpeg_data,
                int& out_width, int& out_height, std::vector<uint8_t>& out_rgb,
                const JpegDecodeOptions& options) {
  if (jpeg_data.empty()) {
    return false;
  }

  EnsureJpegDecompressor(ctx);
  jpeg_decompress_struct& cinfo = *ctx.jpeg_cinfo;

  // Fatal libjpeg errors (e.g. "Not a JPEG file") land here. Nothing below
  // creates an object with a destructor that the jump would skip.
  std::jmp_buf on_error;
  cinfo.client_data = &on_error;
  if (setjmp(on_error)) {
    jpeg_abort_decompress(&cinfo);
    return false;
  }

  jpeg_mem_src(&cinfo, const_cast<uint8_t*>(jpeg_data.data()),
               static_cast<size_t>(jpeg_data.size()));

  if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
    return false;
  }

  // Color-space handling. TIFF-in-JPEG comes in two flavours in the wild:
  //  - genuine YCbCr (Photometric=YCbCr) that needs YCbCr->RGB conversion;
  //  - "legacy RGB" that's actually stored as JCS_YCbCr but should be read
  //    verbatim (treat_ycbcr_as_rgb = true skips conversion).
  if (cinfo.jpeg_color_space == JCS_YCbCr) {
    if (options.treat_ycbcr_as_rgb) {
      cinfo.jpeg_color_space = JCS_RGB;
      cinfo.out_color_space = JCS_RGB;
    } else {
      cinfo.out_color_space = JCS_RGB;
    }
  } else if (cinfo.jpeg_color_space == JCS_RGB) {
    cinfo.out_color_space = JCS_RGB;
  } else if (cinfo.jpeg_color_space == JCS_GRAYSCALE) {
    cinfo.out_color_space = JCS_GRAYSCALE;
  } else {
    cinfo.out_color_space = JCS_RGB;
  }

  // The IDCT, upsampling and smoothing settings are left at libjpeg's
  // defaults (JDCT_ISLOW, fancy upsampling), which jpeg_read_header resets on
  // every call: the output then matches libtiff, OpenSlide and Pillow.

  if (jpeg_start_decompress(&cinfo) != TRUE) {
    jpeg_abort_decompress(&cinfo);
    return false;
  }

  if (options.out_crop_x != nullptr) {
    *options.out_crop_x = 0;
  }
#ifdef LIBJPEG_TURBO_VERSION
  // jpeg_crop_scanline is a libjpeg-turbo extension (also in mozjpeg). With
  // another libjpeg the whole image is decoded and *out_crop_x stays 0.
  if (options.crop_width > 0 && options.crop_x < cinfo.output_width &&
      options.crop_width <= cinfo.output_width - options.crop_x &&
      options.crop_width < cinfo.output_width) {
    // jpeg_crop_scanline treats the crop edges as image edges, so with fancy
    // upsampling (libjpeg's default) the outermost decoded columns differ from
    // a full decode. Widen the crop by two iMCUs on each side so every
    // requested column is upsampled with its real neighbours.
    const JDIMENSION margin = 2 * static_cast<JDIMENSION>(
                                      cinfo.max_h_samp_factor) *
                              static_cast<JDIMENSION>(DCTSIZE);
    const JDIMENSION x0 = options.crop_x > margin ? options.crop_x - margin : 0;
    const JDIMENSION x1 = std::min<JDIMENSION>(
        cinfo.output_width, options.crop_x + options.crop_width + margin);
    JDIMENSION xoffset = x0;
    JDIMENSION width = x1 - x0;
    jpeg_crop_scanline(&cinfo, &xoffset, &width);
    if (options.out_crop_x != nullptr) {
      *options.out_crop_x = static_cast<uint32_t>(xoffset);
    }
  }
#endif

  out_width = static_cast<int>(cinfo.output_width);
  out_height = static_cast<int>(cinfo.output_height);

  const size_t row_stride = static_cast<size_t>(cinfo.output_width) *
                            static_cast<size_t>(cinfo.output_components);
  out_rgb.resize(row_stride * cinfo.output_height);

  while (cinfo.output_scanline < cinfo.output_height) {
    JSAMPROW row_pointer =
        out_rgb.data() +
        static_cast<size_t>(cinfo.output_scanline) * row_stride;
    if (jpeg_read_scanlines(&cinfo, &row_pointer, 1) != 1) {
      jpeg_abort_decompress(&cinfo);
      return false;
    }
  }

  if (jpeg_finish_decompress(&cinfo) != TRUE) {
    jpeg_abort_decompress(&cinfo);
    return false;
  }

  return true;
}

}  // namespace simpletiff
