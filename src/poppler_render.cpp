// SPDX-License-Identifier: GPL-3.0-or-later

#include "poppler_render.h"

#include <cmath>
#include <cstring>
#include <memory>
#include <utility>

#include <poppler/cpp/poppler-image.h>
#include <poppler/cpp/poppler-page-renderer.h>

// poppler's core headers, installed by its ENABLE_UNSTABLE_API_ABI_HEADERS
// option; poppler.pc puts <includedir>/poppler on the include path.
#include <Object.h>
#include <PDFDoc.h>
#include <SplashOutputDev.h>
#include <Stream.h>
#include <goo/GooString.h>
#include <splash/SplashBitmap.h>
#include <splash/SplashTypes.h>

#include "poppler_errors.h"

namespace grpc_poppler {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

bool NoAnnotation(Annot* /*annot*/, void* /*user_data*/) { return false; }

// splash draws four-byte pixels as B, G, R, X; RGBA8 is made from it. RGB8
// is made from BGR8: in its own RGB mode splash lays the paper under the
// page with red and blue swapped (Splash::compositeBackground).
SplashColorMode SplashMode(pdfv1::PixelFormat format) {
  switch (format) {
    case pdfv1::PIXEL_FORMAT_GRAY8:
      return splashModeMono8;
    case pdfv1::PIXEL_FORMAT_RGBA8:
    case pdfv1::PIXEL_FORMAT_BGRA8:
      return splashModeXBGR8;
    default:
      return splashModeBGR8;
  }
}

poppler::image::format_enum CppFormat(pdfv1::PixelFormat format) {
  switch (format) {
    case pdfv1::PIXEL_FORMAT_GRAY8:
      return poppler::image::format_gray8;
    case pdfv1::PIXEL_FORMAT_RGBA8:
    case pdfv1::PIXEL_FORMAT_BGRA8:
      return poppler::image::format_argb32;
    default:
      return poppler::image::format_bgr24;
  }
}

// The paper as splash takes it. A gray bitmap is cleared with one component
// alone, so gray paper has the paper's luminance in all three, with the
// weights poppler turns RGB into gray with (GfxDeviceRGBColorSpace).
uint32_t PaperFor(uint32_t paper, pdfv1::PixelFormat format) {
  if (format != pdfv1::PIXEL_FORMAT_GRAY8) return paper;
  const double luminance = 0.3 * ((paper >> 16) & 0xff) +
                           0.59 * ((paper >> 8) & 0xff) +
                           0.11 * (paper & 0xff);
  const auto gray = static_cast<uint32_t>(std::lround(luminance));
  return (gray << 16) | (gray << 8) | gray;
}

// Copies what splash drew into the raster, red first where the layout asks
// for it. The page is opaque, so alpha is set here, whatever splash has in
// the fourth byte. The padding behind each row is set to zero: on coloured
// paper splash writes the pixels only, and leaves there what the memory held
// before.
void FillRaster(const char* pixels, uint32_t width, uint32_t height,
                uint32_t stride, int page_index, double dpi,
                const RasterLayout& layout, pdfv1::PageRaster* raster) {
  raster->set_page_index(static_cast<uint32_t>(page_index));
  raster->set_width_px(width);
  raster->set_height_px(height);
  raster->set_stride_bytes(stride);
  raster->set_pixel_format(layout.format);
  raster->set_dpi(dpi);
  raster->set_pixels(pixels, static_cast<size_t>(stride) * height);

  const bool red_first = layout.format == pdfv1::PIXEL_FORMAT_RGB8 ||
                         layout.format == pdfv1::PIXEL_FORMAT_RGBA8;
  const bool alpha = layout.bytes_per_pixel == 4;
  const size_t row = static_cast<size_t>(width) * layout.bytes_per_pixel;
  char* const out = raster->mutable_pixels()->data();
  if (row < stride) {
    for (uint32_t y = 0; y < height; ++y) {
      std::memset(out + static_cast<size_t>(stride) * y + row, 0, stride - row);
    }
  }
  if (!red_first && !alpha) return;
  for (uint32_t y = 0; y < height; ++y) {
    char* pixel = out + static_cast<size_t>(stride) * y;
    for (uint32_t x = 0; x < width; ++x, pixel += layout.bytes_per_pixel) {
      if (red_first) std::swap(pixel[0], pixel[2]);
      if (alpha) pixel[3] = static_cast<char>(0xff);
    }
  }
}

}  // namespace

RasterLayout LayoutFor(pdfv1::PixelFormat requested) {
  switch (requested) {
    case pdfv1::PIXEL_FORMAT_GRAY8:
      return {requested, 1};
    case pdfv1::PIXEL_FORMAT_RGB8:
      return {requested, 3};
    case pdfv1::PIXEL_FORMAT_RGBA8:
    case pdfv1::PIXEL_FORMAT_BGRA8:
      return {requested, 4};
    default:
      return {pdfv1::PIXEL_FORMAT_BGR8, 3};
  }
}

bool RenderWithAnnotations(const poppler::page& page, int page_index,
                           double dpi, uint32_t paper,
                           const RasterLayout& layout,
                           pdfv1::PageRaster* raster) {
  poppler::page_renderer renderer;
  renderer.set_image_format(CppFormat(layout.format));
  renderer.set_paper_color(0xff000000u | PaperFor(paper, layout.format));
  const poppler::image image = renderer.render_page(&page, dpi, dpi);
  if (!image.is_valid()) return false;
  FillRaster(image.const_data(), static_cast<uint32_t>(image.width()),
             static_cast<uint32_t>(image.height()),
             static_cast<uint32_t>(image.bytes_per_row()), page_index, dpi,
             layout, raster);
  return true;
}

CoreRender RenderWithoutAnnotations(const std::string& data,
                                    const std::optional<std::string>& password,
                                    int page_index, double dpi, uint32_t paper,
                                    const RasterLayout& layout,
                                    pdfv1::PageRaster* raster) {
  // Keeps globalParams alive for the core document, and sends what poppler
  // reports to the caller's PopplerErrorScope (src/poppler_errors.h).
  EnsurePopplerErrorCapture();
  std::optional<GooString> owner;
  std::optional<GooString> user;
  if (password.has_value()) {
    owner.emplace(*password);
    user.emplace(*password);
  }
  // MemStream borrows the bytes; `data` outlives the document.
  PDFDoc doc(std::make_unique<MemStream>(data.data(), 0,
                                         static_cast<Goffset>(data.size()),
                                         Object::null()),
             owner, user);
  if (!doc.isOk()) return CoreRender::kDocumentUnreadable;
  if (page_index < 0 || page_index >= doc.getNumPages()) {
    return CoreRender::kFailed;
  }

  // As poppler-cpp's page_renderer::render_page sets splash up with its
  // default hints and line mode.
  paper = PaperFor(paper, layout.format);
  SplashColor paper_color;
  paper_color[0] = static_cast<unsigned char>(paper & 0xff);
  paper_color[1] = static_cast<unsigned char>((paper >> 8) & 0xff);
  paper_color[2] = static_cast<unsigned char>((paper >> 16) & 0xff);
  SplashOutputDev splash(SplashMode(layout.format), 4, paper_color, true,
                         splashThinLineDefault);
  splash.setFontAntialias(false);
  splash.setVectorAntialias(false);
  splash.setFreeTypeHinting(false, false);
  splash.startDoc(&doc);
  doc.displayPageSlice(&splash, page_index + 1, dpi, dpi, 0, false, true,
                       false, -1, -1, -1, -1, nullptr, nullptr, &NoAnnotation,
                       nullptr, true);

  SplashBitmap* bitmap = splash.getBitmap();
  if (bitmap == nullptr || bitmap->getDataPtr() == nullptr ||
      bitmap->getWidth() <= 0 || bitmap->getHeight() <= 0) {
    return CoreRender::kFailed;
  }
  FillRaster(reinterpret_cast<const char*>(bitmap->getDataPtr()),
             static_cast<uint32_t>(bitmap->getWidth()),
             static_cast<uint32_t>(bitmap->getHeight()),
             static_cast<uint32_t>(bitmap->getRowSize()), page_index, dpi,
             layout, raster);
  return CoreRender::kRendered;
}

}  // namespace grpc_poppler
