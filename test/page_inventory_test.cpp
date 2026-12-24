// SPDX-License-Identifier: GPL-3.0-or-later

// Reading a document page by page: the pages are loaded and described once
// per document and not on every Parse, a range's font table holds that
// range's fonts, and an answer from the cached inventory is the answer a
// fresh read gives, damaged documents included.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "inventory_cache.h"
#include "page_inventory.h"
#include "poppler_service_impl.h"
#include "sha256.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;
using grpc_poppler::InventoryCache;
using grpc_poppler::PageInventory;
using grpc_poppler::PageLoads;

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buf;
  buf << in.rdbuf();
  return buf.str();
}

constexpr std::array<const char*, 3> kFonts = {"Helvetica", "Times-Roman",
                                               "Courier"};

// A document of count Letter pages. Page i draws "Page<i>" in kFonts[i % 3],
// the one font in its resources. tag makes the bytes, and so the hash, its
// own.
//
// The cross-reference entry of misplaced_page, when there is one, points
// into the middle of nowhere: poppler opens the document as a sound one and
// rebuilds the table from a scan of the file when it first needs that page.
// The scan also finds what the table leaves out, a second content stream
// for page 2 that draws "Leftover". The page tree has a null where
// null_page would be.
struct Damage {
  std::optional<int> misplaced_page;
  std::optional<int> null_page;
};

std::string MakePdf(int count, const std::string& tag,
                    const Damage& damage = {}) {
  std::vector<std::string> objects;
  objects.push_back("<< /Type /Catalog /Pages 2 0 R >>");
  const int first_page = 3 + static_cast<int>(kFonts.size());
  std::string kids;
  for (int i = 0; i < count; ++i) {
    kids += damage.null_page == i
                ? "null "
                : std::to_string(first_page + 2 * i) + " 0 R ";
  }
  objects.push_back("<< /Type /Pages /Kids [" + kids + "] /Count " +
                    std::to_string(count) + " >>");
  for (const char* font : kFonts) {
    objects.push_back(std::string("<< /Type /Font /Subtype /Type1 /BaseFont /") +
                      font + " >>");
  }
  for (int i = 0; i < count; ++i) {
    objects.push_back(
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << "
        "/Font << /F1 " +
        std::to_string(3 + i % 3) + " 0 R >> >> /Contents " +
        std::to_string(first_page + 2 * i + 1) + " 0 R >>");
    const std::string content =
        "BT /F1 24 Tf 72 700 Td (Page" + std::to_string(i) + ") Tj ET";
    objects.push_back("<< /Length " + std::to_string(content.size()) +
                      " >>\nstream\n" + content + "\nendstream");
  }
  std::string out = "%PDF-1.7\n%" + tag + "\n";
  std::vector<size_t> offsets;
  for (size_t i = 0; i < objects.size(); ++i) {
    offsets.push_back(out.size());
    out += std::to_string(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
  }
  if (damage.misplaced_page.has_value()) {
    offsets[static_cast<size_t>(first_page + 2 * *damage.misplaced_page - 1)] +=
        9;
    const std::string content = "BT /F1 24 Tf 72 700 Td (Leftover) Tj ET";
    out += std::to_string(first_page + 2 * 2 + 1) + " 0 obj\n<< /Length " +
           std::to_string(content.size()) + " >>\nstream\n" + content +
           "\nendstream\nendobj\n";
  }
  const size_t xref = out.size();
  const std::string size = std::to_string(objects.size() + 1);
  out += "xref\n0 " + size + "\n0000000000 65535 f \n";
  for (const size_t offset : offsets) {
    std::array<char, 32> line{};
    std::snprintf(line.data(), line.size(), "%010zu 00000 n \n", offset);
    out += line.data();
  }
  out += "trailer\n<< /Size " + size + " /Root 1 0 R >>\nstartxref\n" +
         std::to_string(xref) + "\n%%EOF\n";
  return out;
}

struct Running {
  explicit Running(InventoryCache::Limits inventories = {})
      : service({8, 1u << 30}, grpc_poppler::ResourceLimits(), inventories) {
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

using Range = std::optional<std::pair<uint32_t, uint32_t>>;

pdfv1::ParseRequest Request(const std::string& data, const Range& range,
                            const std::vector<pdfv1::PdfFamily>& families = {}) {
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(data);
  if (range.has_value()) {
    request.mutable_pages()->set_begin(range->first);
    request.mutable_pages()->set_end(range->second);
  }
  for (const pdfv1::PdfFamily family : families) request.add_families(family);
  return request;
}

// The same request with the document named by hash. with_data uploads it
// too, as the first call for a document has to.
pdfv1::ParseRequest ByHash(pdfv1::ParseRequest request, bool with_data) {
  request.mutable_document()->set_sha256(
      grpc_poppler::Sha256Hex(request.document().data()));
  if (!with_data) request.mutable_document()->clear_data();
  return request;
}

struct Answer {
  std::vector<pdfv1::ParseResponse> messages;
  uint64_t page_loads = 0;
  std::chrono::nanoseconds took{};

  const pdfv1::ParseHeader& Header() const {
    return messages.front().header();
  }
  const pdfv1::ParseTrailer& Trailer() const {
    return messages.back().trailer();
  }
  std::set<std::string> FontTable() const {
    std::set<std::string> names;
    for (const auto& message : messages) {
      for (const auto& font : message.fonts().fonts()) {
        names.insert(font.base_name());
      }
    }
    return names;
  }
  std::string Text() const {
    std::string text;
    for (const auto& message : messages) {
      for (const auto& cell : message.page().text_cells()) {
        text += cell.text() + " ";
      }
    }
    return text;
  }
  std::string Printed() const {
    std::string all;
    for (const auto& message : messages) all += message.DebugString() + "\n";
    return all;
  }
};

Answer Parse(Running& running, const pdfv1::ParseRequest& request) {
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
  Answer answer;
  const uint64_t loads = PageLoads();
  const auto started = std::chrono::steady_clock::now();
  auto reader = running.stub->Parse(&ctx, request);
  pdfv1::ParseResponse message;
  while (reader->Read(&message)) answer.messages.push_back(message);
  const grpc::Status status = reader->Finish();
  answer.took = std::chrono::steady_clock::now() - started;
  answer.page_loads = PageLoads() - loads;
  Check(status.ok(), "Parse ends OK: " + status.error_message());
  if (answer.messages.empty()) {
    Check(false, "Parse answers something");
    answer.messages.emplace_back();
  }
  return answer;
}

const std::vector<pdfv1::PdfFamily> kTextAndFonts = {
    pdfv1::PDF_FAMILY_TEXT_CELLS, pdfv1::PDF_FAMILY_FONTS};

// What gRParse asks for: one Parse per page, text and fonts.
void CheckPageByPage(Running& running) {
  constexpr int kPages = 60;
  const std::string pdf = MakePdf(kPages, "page by page");
  for (uint32_t i = 0; i < kPages; ++i) {
    const std::string page = "page " + std::to_string(i);
    const Answer answer = Parse(
        running,
        ByHash(Request(pdf, std::pair{i, i + 1}, kTextAndFonts), i == 0));
    const uint64_t want = i == 0 ? kPages : 1;
    Check(answer.page_loads == want,
          page + " loads " + std::to_string(want) + " page(s), not " +
              std::to_string(answer.page_loads));
    Check(answer.Header().pages_size() == kPages,
          page + " comes with the whole inventory");
    Check(answer.Text() == "Page" + std::to_string(i) + " ",
          page + " has its own text, got " + answer.Text());
    Check(answer.FontTable() == std::set<std::string>{kFonts[i % 3]},
          page + " has its own font alone");
  }
  const Answer two = Parse(
      running, ByHash(Request(pdf, std::pair{4u, 6u}, kTextAndFonts), false));
  Check(two.page_loads == 2 &&
            two.FontTable() == std::set<std::string>{kFonts[1], kFonts[2]},
        "two pages load two pages and list their two fonts");
  const Answer whole =
      Parse(running, ByHash(Request(pdf, std::nullopt, kTextAndFonts), false));
  Check(whole.FontTable() ==
            std::set<std::string>(kFonts.begin(), kFonts.end()),
        "without a range the font table is the document's");
  const Answer past = Parse(
      running, ByHash(Request(pdf, std::pair{90u, 91u}, kTextAndFonts), false));
  Check(past.page_loads == 0 && past.FontTable().empty() &&
            past.Header().pages_size() == kPages,
        "a range past the end loads no page and lists no font");
  const Answer header = Parse(
      running,
      ByHash(Request(pdf, std::nullopt, {pdfv1::PDF_FAMILY_PAGE_INVENTORY}),
             false));
  Check(header.page_loads == 0 && header.Header().pages_size() == kPages,
        "the inventory alone loads no page once it is known");

  // Without a hash there is nothing to remember the document by.
  for (int i = 0; i < 2; ++i) {
    Check(Parse(running, Request(pdf, std::pair{0u, 1u}, kTextAndFonts))
                  .page_loads == kPages,
          "a document sent without a hash is read every time");
  }
}

// ParsePages on a ParseStream go by the hash of the upload.
void CheckStream(Running& running) {
  constexpr int kPages = 50;
  const std::string pdf = MakePdf(kPages, "stream");
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
  auto stream = running.stub->ParseStream(&ctx);
  pdfv1::ParseStreamRequest message;
  message.mutable_open()->add_families(pdfv1::PDF_FAMILY_TEXT_CELLS);
  message.mutable_open()->mutable_pages()->set_end(1);
  Check(stream->Write(message), "stream opens");
  message.Clear();
  message.mutable_chunk()->set_data(pdf);
  message.mutable_chunk()->set_last(true);
  uint64_t loads = PageLoads();
  Check(stream->Write(message), "stream takes the upload");
  for (uint32_t id = 0; id < 4; ++id) {
    std::string text;
    pdfv1::ParseStreamResponse response;
    while (stream->Read(&response) && !response.has_request_done()) {
      for (const auto& cell : response.parse().page().text_cells()) {
        text += cell.text();
      }
    }
    Check(response.request_id() == id && text == "Page" + std::to_string(id),
          "request " + std::to_string(id) + " gives its page, got " + text);
    const uint64_t want = id == 0 ? kPages : 1;
    Check(PageLoads() - loads == want,
          "request " + std::to_string(id) + " of a stream loads " +
              std::to_string(want) + " page(s), not " +
              std::to_string(PageLoads() - loads));
    loads = PageLoads();
    message.Clear();
    message.mutable_parse()->set_request_id(id + 1);
    message.mutable_parse()->add_families(pdfv1::PDF_FAMILY_TEXT_CELLS);
    message.mutable_parse()->mutable_pages()->set_begin(id + 1);
    message.mutable_parse()->mutable_pages()->set_end(id + 2);
    if (id < 3) Check(stream->Write(message), "stream takes a request");
  }
  stream->WritesDone();
  pdfv1::ParseStreamResponse rest;
  while (stream->Read(&rest)) {
  }
  Check(stream->Finish().ok(), "stream ends OK");
}

// A document's answers must not depend on whether its inventory was known:
// every fixture, every family, with and without a range.
void CheckSameAnswers(Running& running, const std::string& name,
                      const std::string& pdf, const std::string& password) {
  for (const Range& range : std::vector<Range>{
           std::nullopt, std::pair{0u, 1u}, std::pair{1u, 2u},
           std::pair{1u, 3u}}) {
    pdfv1::ParseRequest request = Request(pdf, range);
    if (!password.empty()) request.mutable_document()->set_password(password);
    const std::string where =
        name + (range.has_value() ? " [" + std::to_string(range->first) + ", " +
                                        std::to_string(range->second) + ")"
                                  : "");
    const std::string fresh = Parse(running, request).Printed();
    Parse(running, ByHash(request, true));
    const std::string known = Parse(running, ByHash(request, false)).Printed();
    Check(known == fresh, where + " is answered differently once known:\n" +
                              fresh + "\n--- known ---\n" + known);
  }
}

void CheckMissingPages(Running& running, const std::string& pdf) {
  for (const bool first : {true, false}) {
    const Answer answer =
        Parse(running, ByHash(Request(pdf, std::pair{0u, 1u},
                                      {pdfv1::PDF_FAMILY_TEXT_CELLS}),
                              first));
    Check(answer.page_loads == (first ? 3 : 1),
          "missing_pages.pdf loads its pages once");
    std::set<uint32_t> named;
    for (const auto& warning : answer.Trailer().warnings()) {
      if (warning.family() == pdfv1::PDF_FAMILY_PAGE_INVENTORY &&
          warning.message().find("could not load page") != std::string::npos) {
        named.insert(warning.page_index());
      }
    }
    Check(named == std::set<uint32_t>{1, 2},
          std::string("the trailer names the unloadable pages, ") +
              (first ? "first" : "second") + " call");
  }
}

// Loading page 5 makes poppler rebuild the open document's cross-reference
// table, and page 2 then reads differently, so no call may skip it.
void CheckRebuiltTable(Running& running) {
  constexpr int kPages = 8;
  const std::string pdf = MakePdf(kPages, "misplaced", {5, std::nullopt});
  std::string first;
  for (int i = 0; i < 3; ++i) {
    const Answer answer =
        Parse(running, ByHash(Request(pdf, std::pair{2u, 3u}, kTextAndFonts),
                              i == 0));
    Check(answer.page_loads == kPages,
          "a document whose table a page rebuilds is read in full each time");
    Check(answer.Text() == "Leftover ",
          "page 2 reads as after the rebuild, got " + answer.Text());
    bool said = false;
    for (const auto& warning : answer.Trailer().warnings()) {
      said = said || (warning.page_index() == 5 &&
                      warning.message().find("xref num") != std::string::npos);
    }
    Check(said, "the rebuild is reported on the page that caused it");
    if (i == 0) first = answer.Printed();
    Check(answer.Printed() == first, "every call gives the same answer");
  }
}

// The saving itself: a page of a long document comes sooner once the
// document's inventory is known. The best of several calls stands for each,
// so a busy machine does not decide.
void CheckFaster(Running& running) {
  constexpr int kPages = 3000;
  auto first = std::chrono::nanoseconds::max();
  auto later = first;
  for (int round = 0; round < 5; ++round) {
    const std::string pdf = MakePdf(kPages, "round " + std::to_string(round));
    const pdfv1::ParseRequest request =
        Request(pdf, std::pair{7u, 8u}, kTextAndFonts);
    // The bytes are uploaded and hashed ahead of both.
    grpc::ClientContext ctx;
    pdfv1::ProbeRequest probe;
    *probe.mutable_document() = ByHash(request, true).document();
    pdfv1::ProbeResponse probed;
    Check(running.stub->Probe(&ctx, probe, &probed).ok(), "Probe answers");
    first = std::min(first, Parse(running, ByHash(request, false)).took);
    later = std::min(later, Parse(running, ByHash(request, false)).took);
  }
  std::printf("one page of %d: first %.2f ms, later %.2f ms\n", kPages,
              static_cast<double>(first.count()) / 1e6,
              static_cast<double>(later.count()) / 1e6);
  Check(later < first, "a later page comes faster than the first");
}

std::shared_ptr<const PageInventory> Inventory(int pages, int warnings) {
  auto inventory = std::make_shared<PageInventory>();
  for (int i = 0; i < pages; ++i) inventory->pages.Add();
  inventory->warnings.resize(static_cast<size_t>(warnings));
  return inventory;
}

void CheckCacheBounds() {
  InventoryCache cache({2, 10});
  const InventoryCache::Key a{"a", 1, 4};
  const InventoryCache::Key b{"b", 1, 4};
  const InventoryCache::Key c{"c", 1, 1};
  cache.Insert(a, Inventory(4, 0));
  cache.Insert(b, Inventory(4, 0));
  Check(cache.Lookup(a) != nullptr && cache.Lookup(b) != nullptr,
        "two inventories fit");
  Check(cache.Lookup({"a", 2, 4}) == nullptr &&
            cache.Lookup({"a", 1, 5}) == nullptr,
        "another size or page count under the same hash is a miss");
  Check(cache.Lookup(a) != nullptr, "a is the one used last");
  cache.Insert(c, Inventory(1, 0));
  Check(cache.Lookup(b) == nullptr && cache.Lookup(a) != nullptr &&
            cache.Lookup(c) != nullptr,
        "past the document count the one unused longest goes");
  cache.Insert(b, Inventory(4, 3));
  Check(cache.Lookup(b) != nullptr && cache.Lookup(a) == nullptr &&
            cache.Lookup(c) != nullptr,
        "past the total the one unused longest goes, warnings counted");
  cache.Insert(a, Inventory(11, 0));
  Check(cache.Lookup(a) == nullptr && cache.Lookup(b) != nullptr,
        "one past the total alone is not kept and evicts nothing");
  for (int i = 0; i < 20; ++i) cache.Insert(b, Inventory(4, 3));
  Check(cache.Lookup(b) != nullptr && cache.Lookup(c) != nullptr,
        "the same document again is counted once");
  InventoryCache off({0, 10});
  off.Insert(a, Inventory(1, 0));
  Check(off.Lookup(a) == nullptr, "a limit of 0 documents keeps nothing");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <fixture dir>\n", argv[0]);
    return 2;
  }
  CheckCacheBounds();
  Running running;
  CheckPageByPage(running);
  CheckStream(running);
  const std::filesystem::path fixtures(argv[1]);
  CheckMissingPages(running, ReadFile(fixtures / "missing_pages.pdf"));
  int compared = 0;
  for (const auto& file : std::filesystem::directory_iterator(fixtures)) {
    if (file.path().extension() != ".pdf") continue;
    const std::string name = file.path().filename().string();
    CheckSameAnswers(running, name, ReadFile(file.path()),
                     name == "encrypted.pdf" ? "user" : "");
    ++compared;
  }
  Check(compared >= 8, "the fixtures are there");
  CheckSameAnswers(running, "misplaced page",
                   MakePdf(6, "same", {4, std::nullopt}), "");
  const std::string null_page = MakePdf(6, "null", {std::nullopt, 1});
  bool said = false;
  const Answer answer = Parse(running, Request(null_page, std::nullopt));
  for (const auto& warning : answer.Trailer().warnings()) {
    said = said || warning.message().find("not an indirect reference") !=
                       std::string::npos;
  }
  Check(said, "poppler reports the null in the page tree");
  CheckSameAnswers(running, "null in the page tree", null_page, "");
  CheckRebuiltTable(running);
  CheckFaster(running);
  {
    Running off({0, 0});
    const std::string pdf = MakePdf(9, "off");
    for (const bool first : {true, false}) {
      Check(Parse(off, ByHash(Request(pdf, std::pair{0u, 1u}), first))
                    .page_loads == 9,
            "with the cache off every call loads every page");
    }
    off.server->Shutdown();
  }
  running.server->Shutdown();
  if (failures == 0) std::puts("page_inventory_test: all checks passed");
  return failures == 0 ? 0 : 1;
}
