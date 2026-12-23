// SPDX-License-Identifier: GPL-3.0-or-later

// Two contract rules over the real service: a PDF whose header is not at
// byte 0 opens as poppler opens it (and a load failure names the caller's
// doc_id), and Render answers in the pixel layout the request asks for.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "poppler_service_impl.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buf;
  buf << in.rdbuf();
  return buf.str();
}

void SetDeadline(grpc::ClientContext* ctx) {
  ctx->set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
}

// One service on a loopback port, and a stub for it.
struct Running {
  explicit Running(const grpc_poppler::ResourceLimits& limits)
      : service({8, 1u << 30}, limits) {
    grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                             &port);
    builder.RegisterService(&service);
    server = builder.BuildAndStart();
    Check(server != nullptr && port != 0, "server started");
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(-1);
    stub = pdfv1::PdfBackendService::NewStub(grpc::CreateCustomChannel(
        "127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials(),
        args));
  }
  grpc_poppler::PopplerServiceImpl service;
  std::unique_ptr<grpc::Server> server;
  std::unique_ptr<pdfv1::PdfBackendService::Stub> stub;
};

pdfv1::BackendCapabilities Probe(Running& running, const std::string& data,
                                 const std::string& doc_id = "") {
  grpc::ClientContext ctx;
  SetDeadline(&ctx);
  pdfv1::ProbeRequest request;
  request.mutable_document()->set_data(data);
  if (!doc_id.empty()) request.mutable_document()->set_doc_id(doc_id);
  pdfv1::ProbeResponse response;
  const grpc::Status status = running.stub->Probe(&ctx, request, &response);
  Check(status.ok(), "Probe answers: " + status.error_message());
  return response.capabilities();
}

// The text of every cell Parse gives for the bytes, one per line.
std::string ParsedText(Running& running, const std::string& data) {
  grpc::ClientContext ctx;
  SetDeadline(&ctx);
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(data);
  auto reader = running.stub->Parse(&ctx, request);
  pdfv1::ParseResponse msg;
  std::string text;
  while (reader->Read(&msg)) {
    if (!msg.has_page()) continue;
    for (const auto& cell : msg.page().text_cells()) text += cell.text() + "\n";
  }
  const grpc::Status status = reader->Finish();
  Check(status.ok(), "Parse ends OK: " + status.error_message());
  return text;
}

struct Paper {
  double red;
  double green;
  double blue;
};

pdfv1::PageRaster Render(Running& running, const std::string& data,
                         pdfv1::PixelFormat format, const Paper& paper,
                         bool omit_annotations, grpc::Status* status,
                         double dpi = 72.0) {
  grpc::ClientContext ctx;
  SetDeadline(&ctx);
  pdfv1::RenderRequest request;
  request.mutable_document()->set_data(data);
  request.set_dpi(dpi);
  request.set_pixel_format(format);
  request.set_omit_annotations(omit_annotations);
  request.mutable_background()->set_red(paper.red);
  request.mutable_background()->set_green(paper.green);
  request.mutable_background()->set_blue(paper.blue);
  request.mutable_background()->set_alpha(1.0);
  auto reader = running.stub->Render(&ctx, request);
  pdfv1::RenderResponse msg;
  pdfv1::PageRaster raster;
  while (reader->Read(&msg)) {
    if (msg.has_raster()) raster = msg.raster();
  }
  *status = reader->Finish();
  return raster;
}

int Byte(const pdfv1::PageRaster& raster, uint32_t x, uint32_t y,
         uint32_t bytes_per_pixel, uint32_t component) {
  const size_t at = size_t{y} * raster.stride_bytes() +
                    size_t{x} * bytes_per_pixel + component;
  return at < raster.pixels().size()
             ? static_cast<unsigned char>(raster.pixels()[at])
             : -1;
}

void CheckHeaderOffsets(Running& running, const std::string& hello) {
  const std::string whole = ParsedText(running, hello);
  Check(whole.find("Hello") != std::string::npos, "hello.pdf has its text");

  // poppler looks for "%PDF-" at every start up to byte 1018.
  const std::array<std::pair<const char*, std::string>, 5> opens = {{
      {"a UTF-8 byte order mark", "\xEF\xBB\xBF"},
      {"blank lines", "\r\n\r\n"},
      {"16 junk bytes", std::string(16, 'x')},
      {"NUL bytes", std::string(100, '\0')},
      {"1018 junk bytes", std::string(1018, 'x')},
  }};
  for (const auto& [name, prefix] : opens) {
    const pdfv1::BackendCapabilities caps = Probe(running, prefix + hello);
    Check(caps.load_status() == pdfv1::LOAD_STATUS_OK && caps.page_count() == 1,
          std::string("a PDF after ") + name + " opens: " + caps.load_detail());
    Check(ParsedText(running, prefix + hello) == whole,
          std::string("a PDF after ") + name + " parses to the same text");
  }

  const std::array<std::pair<const char*, std::string>, 4> refused = {{
      {"a header past poppler's search", std::string(1019, 'x') + hello},
      {"no header", "not a pdf"},
      {"a cut header", "%PDF"},
      {"no bytes but one", "x"},
  }};
  for (const auto& [name, data] : refused) {
    Check(Probe(running, data).load_status() == pdfv1::LOAD_STATUS_NOT_PDF,
          std::string(name) + " is NOT_PDF");
  }

  Check(Probe(running, "not a pdf", "invoice-17").load_detail().find(
            "invoice-17") != std::string::npos,
        "a load failure names the caller's doc_id");
  Check(Probe(running, "not a pdf").load_detail().find("doc_id") ==
            std::string::npos,
        "a load failure without a doc_id names none");
  Check(!Probe(running, hello, "invoice-17").has_load_detail(),
        "a loaded document has no load_detail");
}

// Every layout shows the page BGR8 shows, in its own byte order.
void CheckFormats(Running& running, const std::string& rich, const Paper& paper,
                  bool omit_annotations) {
  const std::string where = " (paper " + std::to_string(paper.red) + " " +
                            std::to_string(paper.green) + " " +
                            std::to_string(paper.blue) +
                            (omit_annotations ? ", no annotations)" : ")");
  grpc::Status status;
  const pdfv1::PageRaster bgr =
      Render(running, rich, pdfv1::PIXEL_FORMAT_BGR8, paper, omit_annotations,
             &status);
  Check(status.ok() && bgr.pixel_format() == pdfv1::PIXEL_FORMAT_BGR8 &&
            bgr.width_px() > 0,
        "BGR8 renders" + where);
  const std::array<double, 3> bgr_paper = {paper.blue, paper.green, paper.red};
  for (uint32_t c = 0; c < 3; ++c) {
    Check(std::abs(Byte(bgr, 2, 2, 3, c) - 255.0 * bgr_paper[c]) <= 1.0,
          "BGR8 has the paper's colour in byte " + std::to_string(c) + where);
  }

  struct Layout {
    pdfv1::PixelFormat format;
    uint32_t bytes;
    // Where blue, green and red sit in a pixel.
    std::array<uint32_t, 3> at;
  };
  const std::array<Layout, 3> layouts = {{
      {pdfv1::PIXEL_FORMAT_RGB8, 3, {2, 1, 0}},
      {pdfv1::PIXEL_FORMAT_BGRA8, 4, {0, 1, 2}},
      {pdfv1::PIXEL_FORMAT_RGBA8, 4, {2, 1, 0}},
  }};
  for (const Layout& layout : layouts) {
    const std::string name = pdfv1::PixelFormat_Name(layout.format) + where;
    const pdfv1::PageRaster raster = Render(
        running, rich, layout.format, paper, omit_annotations, &status);
    Check(status.ok() && raster.pixel_format() == layout.format,
          name + " is answered in that layout");
    Check(raster.width_px() == bgr.width_px() &&
              raster.height_px() == bgr.height_px() &&
              raster.stride_bytes() >= raster.width_px() * layout.bytes &&
              raster.pixels().size() ==
                  size_t{raster.stride_bytes()} * raster.height_px(),
          name + " has the page's size");
    int farthest = 0;
    bool opaque = true;
    for (uint32_t y = 0; y < bgr.height_px(); ++y) {
      for (uint32_t x = 0; x < bgr.width_px(); ++x) {
        for (uint32_t c = 0; c < 3; ++c) {
          farthest = std::max(
              farthest, std::abs(Byte(bgr, x, y, 3, c) -
                                 Byte(raster, x, y, layout.bytes, layout.at[c])));
        }
        if (layout.bytes == 4 && Byte(raster, x, y, 4, 3) != 255) opaque = false;
      }
    }
    Check(farthest == 0, name + " shows what BGR8 shows, off by " +
                             std::to_string(farthest));
    Check(opaque, name + " is opaque");
  }

  const pdfv1::PageRaster gray =
      Render(running, rich, pdfv1::PIXEL_FORMAT_GRAY8, paper, omit_annotations,
             &status);
  const std::string name = "GRAY8" + where;
  Check(status.ok() && gray.pixel_format() == pdfv1::PIXEL_FORMAT_GRAY8 &&
            gray.width_px() == bgr.width_px() &&
            gray.height_px() == bgr.height_px() &&
            gray.stride_bytes() >= gray.width_px() &&
            gray.pixels().size() * 3 == bgr.pixels().size(),
        name + " takes a third of the bytes");
  const double luminance =
      255.0 * (0.3 * paper.red + 0.59 * paper.green + 0.11 * paper.blue);
  Check(std::abs(Byte(gray, 2, 2, 1, 0) - luminance) <= 1.0,
        name + " has the paper's luminance, got " +
            std::to_string(Byte(gray, 2, 2, 1, 0)));
  bool ink = false;
  for (const char c : gray.pixels()) ink = ink || c != gray.pixels()[0];
  Check(ink, name + " shows the page");
}

// Rows are padded to four bytes, and what is in the padding goes to the
// client: it must not be what the memory held before.
void CheckPadding(Running& running, const std::string& rich, double dpi,
                  bool omit_annotations) {
  // splash clears a page to coloured paper pixel by pixel.
  const Paper paper{0.9, 0.5, 0.1};
  for (const auto& [format, bytes] :
       {std::pair{pdfv1::PIXEL_FORMAT_GRAY8, 1u},
        std::pair{pdfv1::PIXEL_FORMAT_BGR8, 3u},
        std::pair{pdfv1::PIXEL_FORMAT_RGB8, 3u}}) {
    grpc::Status status;
    const pdfv1::PageRaster raster =
        Render(running, rich, format, paper, omit_annotations, &status, dpi);
    const std::string name =
        pdfv1::PixelFormat_Name(format) + " at " + std::to_string(dpi) + " dpi";
    Check(status.ok() && raster.stride_bytes() > raster.width_px() * bytes,
          name + " has padded rows");
    size_t dirty = 0;
    for (uint32_t y = 0; y < raster.height_px(); ++y) {
      for (uint32_t at = raster.width_px() * bytes; at < raster.stride_bytes();
           ++at) {
        dirty += Byte(raster, 0, y, 1, at) != 0;
      }
    }
    Check(dirty == 0, name + " has " + std::to_string(dirty) +
                          " padding bytes that are not zero");
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <fixture dir>\n", argv[0]);
    return 2;
  }
  const std::string hello = ReadFile(std::string(argv[1]) + "/hello.pdf");
  const std::string rich = ReadFile(std::string(argv[1]) + "/rich.pdf");
  Check(!hello.empty() && !rich.empty(), "fixtures read");

  Running running{grpc_poppler::ResourceLimits{}};
  CheckHeaderOffsets(running, hello);
  for (const bool omit_annotations : {false, true}) {
    // White; a gray, which splash clears with one memset; and a colour with
    // three different components, which shows a swapped channel.
    for (const Paper& paper :
         {Paper{1.0, 1.0, 1.0}, Paper{0.5, 0.5, 0.5}, Paper{0.9, 0.5, 0.1}}) {
      CheckFormats(running, rich, paper, omit_annotations);
    }
  }

  // 72.15 dpi makes the page 613 pixels wide, which no layout but the
  // four-byte ones fills a row with.
  for (const bool omit_annotations : {false, true}) {
    CheckPadding(running, rich, 72.15, omit_annotations);
  }

  // A request that names no layout still gets BGR8.
  grpc::Status status;
  Check(Render(running, hello, pdfv1::PIXEL_FORMAT_UNSPECIFIED,
               Paper{1.0, 1.0, 1.0}, false, &status)
                .pixel_format() == pdfv1::PIXEL_FORMAT_BGR8 &&
            status.ok(),
        "no pixel_format means BGR8");

  // The pixel limit holds the message's bytes: a page that just fits at
  // three bytes a pixel does not fit at four.
  grpc_poppler::ResourceLimits limits;
  limits.max_raster_pixels = 612 * 792;  // hello.pdf at 72 dpi
  Running tight{limits};
  for (const pdfv1::PixelFormat format :
       {pdfv1::PIXEL_FORMAT_GRAY8, pdfv1::PIXEL_FORMAT_RGB8,
        pdfv1::PIXEL_FORMAT_BGR8}) {
    Render(tight, hello, format, Paper{1.0, 1.0, 1.0}, false, &status);
    Check(status.ok(), pdfv1::PixelFormat_Name(format) + " fits the limit");
  }
  for (const pdfv1::PixelFormat format :
       {pdfv1::PIXEL_FORMAT_BGRA8, pdfv1::PIXEL_FORMAT_RGBA8}) {
    Render(tight, hello, format, Paper{1.0, 1.0, 1.0}, false, &status);
    Check(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED,
          pdfv1::PixelFormat_Name(format) + " is over the limit");
  }

  running.server->Shutdown();
  tight.server->Shutdown();
  if (failures == 0) std::puts("header_and_format_test: all checks passed");
  return failures == 0 ? 0 : 1;
}
