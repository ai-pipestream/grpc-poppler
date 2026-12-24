// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "document_cache.h"
#include "inventory_cache.h"
#include "parse_stream_session.h"

namespace grpc_poppler {

// Bounds on how much one request can make the service decode. The defaults
// keep every message inside the 520 MiB limit the server runs with
// (src/main.cpp); tests pass tighter ones.
struct ResourceLimits {
  // Most bytes one attachment may decode to. A larger attachment is sent
  // without its data, and the trailer carries a ParseWarning.
  uint64_t max_attachment_bytes = 256ull * 1024 * 1024;
  // Highest Render dpi accepted; a higher one is INVALID_ARGUMENT.
  double max_render_dpi = 1200.0;
  // Most pixels one rendered page may have. A page past it fails the
  // Render with RESOURCE_EXHAUSTED before splash allocates anything; at
  // three bytes a pixel the default is a 450 MB raster. A four-byte layout
  // may have three quarters as many, the same bytes.
  uint64_t max_raster_pixels = 150'000'000;
};

// PdfBackendService over poppler-cpp: the extraction-quality reference and
// the GPL differential leg. Mirrors the exact poppler-cpp usage of
// gRParse's in-process path for the tier 0 floor (text boxes with fonts,
// BGR24 rasters, page geometry), with the text boxes mapped into the
// contract's page space (user space before /Rotate), and adds the
// document-level families the cpp API carries: info keys and XMP,
// permissions, the outline, and the document font table. Embedded files
// and AcroForm widgets come from poppler's core API, which the cpp wrapper
// does not expose (src/poppler_attachments.h, src/poppler_forms.h).
//
// The document handshake (PdfDocument.sha256) is served from an in-process
// byte cache: this service is single-process, so the cache lives beside the
// RPC surface.
class PopplerServiceImpl final
    : public ai::protomolt::parse::pdf::v1::PdfBackendService::Service {
 public:
  // Cache limits from GRPC_POPPLER_CACHE_MAX_DOCUMENTS /
  // GRPC_POPPLER_CACHE_MAX_BYTES, and for the page inventories from
  // GRPC_POPPLER_INVENTORY_MAX_DOCUMENTS / GRPC_POPPLER_INVENTORY_MAX_ENTRIES.
  PopplerServiceImpl()
      : cache_(DocumentCache::LimitsFromEnv()),
        inventories_(InventoryCache::LimitsFromEnv()) {}
  // Explicit cache limits and resource bounds, for tests.
  explicit PopplerServiceImpl(DocumentCache::Limits cache_limits,
                              ResourceLimits limits = ResourceLimits(),
                              InventoryCache::Limits inventory_limits =
                                  InventoryCache::Limits())
      : cache_(cache_limits),
        inventories_(inventory_limits),
        limits_(limits) {}

  grpc::Status Probe(
      grpc::ServerContext* context,
      const ai::protomolt::parse::pdf::v1::ProbeRequest* request,
      ai::protomolt::parse::pdf::v1::ProbeResponse* response) override;

  grpc::Status Parse(
      grpc::ServerContext* context,
      const ai::protomolt::parse::pdf::v1::ParseRequest* request,
      grpc::ServerWriter<ai::protomolt::parse::pdf::v1::ParseResponse>*
          writer) override;

  grpc::Status Render(
      grpc::ServerContext* context,
      const ai::protomolt::parse::pdf::v1::RenderRequest* request,
      grpc::ServerWriter<ai::protomolt::parse::pdf::v1::RenderResponse>*
          writer) override;

  grpc::Status GetServiceInfo(
      grpc::ServerContext* context,
      const ai::protomolt::parse::pdf::v1::ServiceInfoRequest* request,
      ai::protomolt::parse::pdf::v1::ServiceInfoResponse* response) override;

  // The bidirectional session (parse_stream_session.h): the chunked upload
  // is assembled once, and the open, every ParsePages and every RenderPages
  // are served by the same code as Parse and Render, on the stream's bytes
  // with no re-upload and no cache lookup.
  grpc::Status ParseStream(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<
          ai::protomolt::parse::pdf::v1::ParseStreamResponse,
          ai::protomolt::parse::pdf::v1::ParseStreamRequest>* stream) override;

 private:
  // Parse and Render to any sink. stream_bytes, when set, are the document
  // (a ParseStream's upload) and request->document() supplies only the
  // password; otherwise the document resolves through the handshake.
  grpc::Status ParseTo(
      grpc::ServerContext* context,
      const ai::protomolt::parse::pdf::v1::ParseRequest* request,
      const std::string* stream_bytes,
      MessageSink<ai::protomolt::parse::pdf::v1::ParseResponse>* writer);
  grpc::Status RenderTo(
      grpc::ServerContext* context,
      const ai::protomolt::parse::pdf::v1::RenderRequest* request,
      const std::string* stream_bytes,
      MessageSink<ai::protomolt::parse::pdf::v1::RenderResponse>* writer);

  DocumentCache cache_;
  InventoryCache inventories_;
  const ResourceLimits limits_;
};

}  // namespace grpc_poppler
