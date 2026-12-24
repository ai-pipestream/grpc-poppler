// SPDX-License-Identifier: GPL-3.0-or-later

// Reading a document page by page: the pages are loaded and described once
// per document and not on every Parse, a range's font table holds that
// range's fonts, and the answer to a request does not depend on what was
// asked for before it, damaged documents included.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "document_pages.h"
#include "inventory_cache.h"
#include "page_inventory.h"
#include "page_inventory_files.h"
#include "poppler_load.h"
#include "poppler_service_impl.h"
#include "sha256.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;
using grpc_poppler::InventoryCache;
using grpc_poppler::KnownDocument;
using grpc_poppler::PageList;
using grpc_poppler::PageLoads;
using grpc_poppler::TableLooks;
using namespace page_inventory_files;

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
    // The first call loads every page to describe it, and its own to read it.
    const uint64_t want = i == 0 ? kPages + 1 : 1;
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
  const Answer fonts = Parse(
      running,
      ByHash(Request(pdf, std::pair{4u, 5u}, {pdfv1::PDF_FAMILY_FONTS}), false));
  Check(fonts.page_loads == 1 &&
            fonts.FontTable() == std::set<std::string>{kFonts[1]},
        "fonts alone load the pages they are asked for");
  const Answer header = Parse(
      running,
      ByHash(Request(pdf, std::nullopt, {pdfv1::PDF_FAMILY_PAGE_INVENTORY}),
             false));
  Check(header.page_loads == 0 && header.Header().pages_size() == kPages,
        "the inventory alone loads no page once it is known");

  const std::string unnamed = MakePdf(kPages, "without a hash");
  for (const uint64_t want : {kPages + 1, 1}) {
    Check(Parse(running, Request(unnamed, std::pair{0u, 1u}, kTextAndFonts))
                  .page_loads == want,
          "a document sent without a hash is known by its bytes");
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
  const uint64_t looks = TableLooks();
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
    const uint64_t want = id == 0 ? kPages + 1 : 1;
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
  Check(TableLooks() - looks == 1,
        "the table of an upload without a hash is looked at once");
}

// A document's answers must not depend on whether its inventory was known:
// all families at once, then each of those that read pages alone, with and
// without a range.
void CheckSameAnswers(Running& running, const std::string& name,
                      const std::string& pdf, const std::string& password) {
  const std::vector<std::vector<pdfv1::PdfFamily>> wanted = {
      {},
      {pdfv1::PDF_FAMILY_TEXT_CELLS},
      {pdfv1::PDF_FAMILY_FONTS},
      {pdfv1::PDF_FAMILY_FORM_FIELDS},
      {pdfv1::PDF_FAMILY_PAGE_INVENTORY},
      {pdfv1::PDF_FAMILY_DOC_METADATA},
      {pdfv1::PDF_FAMILY_OUTLINE},
      {pdfv1::PDF_FAMILY_ATTACHMENTS},
      {pdfv1::PDF_FAMILY_ENCRYPTION_INFO}};
  pdfv1::ParseRequest whole = Request(pdf, std::nullopt);
  if (!password.empty()) whole.mutable_document()->set_password(password);
  const std::string all_pages = Parse(running, whole).Printed();
  for (const std::vector<pdfv1::PdfFamily>& families : wanted) {
    for (const Range& range : std::vector<Range>{
             std::nullopt, std::pair{0u, 1u}, std::pair{1u, 2u},
             std::pair{2u, 3u}, std::pair{1u, 3u}}) {
      pdfv1::ParseRequest request = Request(pdf, range, families);
      if (!password.empty()) request.mutable_document()->set_password(password);
      const std::string where =
          name + (range.has_value() ? " [" + std::to_string(range->first) +
                                          ", " + std::to_string(range->second) +
                                          ")"
                                    : "") +
          (families.empty() ? "" : " " + pdfv1::PdfFamily_Name(families[0]));
      const std::string fresh = Parse(running, request).Printed();
      {
        Running first;
        Check(Parse(first, ByHash(request, true)).Printed() == fresh,
              where + " is answered differently by hash");
        Check(Parse(first, ByHash(whole, false)).Printed() == all_pages,
              where + " changes what the whole document answers after it");
        first.server->Shutdown();
      }
      Parse(running, ByHash(request, true));
      const std::string known =
          Parse(running, ByHash(request, false)).Printed();
      Check(known == fresh, where + " is answered differently once known:\n" +
                                fresh + "\n--- known ---\n" + known);
    }
  }
}

void CheckMissingPages(Running& running, const std::string& pdf) {
  for (const bool first : {true, false}) {
    const Answer answer =
        Parse(running, ByHash(Request(pdf, std::pair{0u, 1u},
                                      {pdfv1::PDF_FAMILY_TEXT_CELLS}),
                              first));
    Check(answer.page_loads == 3,
          "a document with pages poppler cannot load is read in full each time");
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
// With off_by 10 the page reads as one long broken string, and poppler says
// more about that than is kept.
void CheckRebuiltTable(Running& running, size_t off_by) {
  constexpr int kPages = 8;
  const std::string pdf =
      MakePdf(kPages, "misplaced", {5, std::nullopt, off_by});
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
    Check(said || off_by != 9,
          "the rebuild is reported on the page that caused it");
    if (i == 0) first = answer.Printed();
    Check(answer.Printed() == first, "every call gives the same answer");
  }
}

// A document in which reading one page changes what is said or read of
// another. No call may skip a page of it.
void CheckUnsettled(Running& running, const std::string& name,
                    const std::string& pdf, const std::string& page_two,
                    uint64_t pages = 8) {
  CheckSameAnswers(running, name, pdf, "");
  const Answer answer = Parse(
      running, ByHash(Request(pdf, std::pair{2u, 3u}, kTextAndFonts), false));
  Check(answer.page_loads == pages, name + ": read in full each time");
  Check(answer.Text() == page_two,
        name + ": page 2 reads " + page_two + "got " + answer.Text());
  Check(Parse(running,
              ByHash(Request(pdf, std::nullopt, {pdfv1::PDF_FAMILY_OUTLINE}),
                     false))
                .page_loads == 0,
        name + ": no page is loaded for a request that reads none");
}

// The warning that the table was rebuilt to open the document comes on every
// call and before the others, kept or not.
void CheckRebuiltWarning(Running& running) {
  std::string pdf = MakePdf(9, "startxref", {5, std::nullopt});
  const size_t at = pdf.rfind("startxref\n") + 10;
  pdf.replace(at, pdf.find('\n', at) - at, "7");
  Running small({8, 8});
  for (Running* server : {&running, &small}) {
    for (const bool first : {true, false, false}) {
      const Answer answer = Parse(
          *server, ByHash(Request(pdf, std::pair{0u, 1u}, kTextAndFonts), first));
      int named = 0;
      for (const auto& warning : answer.Trailer().warnings()) {
        named += warning.message() == grpc_poppler::kXrefRebuiltWarning;
      }
      Check(named == 1, "a table rebuilt at the open is reported once per call");
    }
  }
  small.server->Shutdown();
}

// Most updated documents are sound, and theirs is remembered.
void CheckSoundUpdate(Running& running) {
  const std::string pdf = SoundUpdate(8);
  CheckSameAnswers(running, "a sound update", pdf, "");
  const Answer answer = Parse(
      running, ByHash(Request(pdf, std::pair{1u, 2u}, kTextAndFonts), false));
  Check(answer.page_loads == 1 && answer.Text() == "Updated ",
        "an updated page of a sound document is read alone, got " +
            answer.Text());
}

// The saving itself: a page of a long document comes sooner when its
// inventory is remembered than from a server that remembers none. Both have
// been asked for the document before. The best of several calls stands for
// each, so a busy machine does not decide.
void CheckFaster(Running& running, Running& forgetful) {
  const std::string pdf = MakePdf(3000, "faster");
  const pdfv1::ParseRequest request =
      Request(pdf, std::pair{7u, 8u}, kTextAndFonts);
  std::array<std::chrono::nanoseconds, 2> best;
  best.fill(std::chrono::nanoseconds::max());
  const std::array<Running*, 2> servers = {&running, &forgetful};
  for (Running* server : servers) Parse(*server, ByHash(request, true));
  for (int round = 0; round < 8; ++round) {
    for (size_t i = 0; i < servers.size(); ++i) {
      best[i] = std::min(best[i], Parse(*servers[i], ByHash(request, false)).took);
    }
  }
  std::printf("one page of 3000: remembered %.2f ms, forgotten %.2f ms\n",
              static_cast<double>(best[0].count()) / 1e6,
              static_cast<double>(best[1].count()) / 1e6);
  Check(best[0] < best[1], "a remembered document gives a page faster");
}

// A document may read differently for another password, so an inventory is
// remembered with the one it was read with.
void CheckPasswords(Running& running, const std::string& pdf) {
  const auto loads = [&](const std::string& password) {
    pdfv1::ParseRequest request = Request(pdf, std::pair{9u, 10u});
    request.mutable_document()->set_password(password);
    return Parse(running, ByHash(request, true)).page_loads;
  };
  const uint64_t pages = loads("user");
  Check(pages > 0 && loads("user") == 0,
        "the same password finds the inventory");
  Check(loads("owner") == pages && loads("owner") == 0,
        "another password reads the pages itself");
}

// Two documents of the same length and page count, sent without a hash, are
// told apart by their bytes.
void CheckTwins(Running& running) {
  const std::string letter = MakePdf(4, "twins");
  std::string square = letter;
  square.replace(square.find("612 792"), 7, "612 612");
  for (const bool first : {true, false}) {
    for (const bool other : {false, true}) {
      const Answer answer = Parse(running, Request(other ? square : letter,
                                                   std::pair{0u, 1u}));
      Check(answer.Header().pages(0).height_pts() ==
                (other ? 612 : 792),
            "each document has its own page list");
      Check(first == (answer.page_loads > 1), "known from the second call on");
    }
  }
}

// The page tree is a number: poppler counts no pages and says so.
void CheckNoPageTree(Running& running) {
  std::vector<std::string> objects = Objects(3);
  objects[1] = "42";
  File file("no page tree");
  file.AddAll(objects);
  file.EndWithTable(file.offsets, PageObject(3));
  CheckSameAnswers(running, "no page tree", file.out, "");
}

// The look at the table can cost a scan of the file, so it is made once for
// a document that is kept, and not where it cannot matter.
void CheckLooks(Running& running) {
  const auto looks_of = [](const auto& work) {
    const uint64_t before = TableLooks();
    work();
    return TableLooks() - before;
  };
  const std::string unsettled = UnlistedPage(9);
  Check(looks_of([&] {
          for (const bool first : {true, false, false}) {
            Parse(running,
                  ByHash(Request(unsettled, std::pair{0u, 1u}), first));
          }
        }) == 1,
        "the table of a document read in full each time is looked at once");
  Running small({8, 8});
  Check(looks_of([&] {
          for (const bool first : {true, false, false}) {
            const Answer answer = Parse(
                small, ByHash(Request(unsettled, std::pair{2u, 3u}), first));
            Check(answer.Text() == "Leftover " &&
                      answer.Header().pages_size() == 9,
                  "a document with too many pages to keep is answered in full");
          }
        }) == 1,
        "so is that of a document with more pages than are kept");
  small.server->Shutdown();
  const std::string pdf = MakePdf(9, "looks");
  Check(looks_of([&] { Parse(running, Request(pdf, std::nullopt)); }) == 0,
        "no look for a whole document without a hash");
  Check(looks_of([&] {
          pdfv1::RenderRequest render;
          render.mutable_document()->set_data(pdf);
          render.mutable_document()->set_sha256(grpc_poppler::Sha256Hex(pdf));
          render.set_dpi(72);
          render.mutable_pages()->set_end(1);
          grpc::ClientContext ctx;
          auto reader = running.stub->Render(&ctx, render);
          pdfv1::RenderResponse image;
          while (reader->Read(&image)) {
          }
          Check(reader->Finish().ok(), "Render ends OK");
        }) == 0,
        "no look for Render");
}

std::shared_ptr<const KnownDocument> Inventory(int pages, int warnings = 0) {
  auto known = std::make_shared<KnownDocument>();
  known->load_all = true;
  for (int i = 0; i < pages; ++i) known->pages.Add();
  known->warnings.resize(static_cast<size_t>(warnings));
  return known;
}

void CheckCacheBounds() {
  const InventoryCache::Key a{"a", 1, 4, ""};
  const InventoryCache::Key b{"b", 1, 4, ""};
  const InventoryCache::Key c{"c", 1, 1, ""};
  InventoryCache two({2, 100});
  two.Insert(a, Inventory(4));
  two.Insert(b, Inventory(4));
  Check(two.Lookup(a) != nullptr && two.Lookup(b) != nullptr,
        "two inventories fit");
  Check(two.Lookup({"a", 2, 4, ""}) == nullptr &&
            two.Lookup({"a", 1, 5, ""}) == nullptr,
        "another size or page count under the same hash is a miss");
  Check(two.Lookup({"a", 1, 4, "password"}) == nullptr,
        "so is another password");
  Check(two.Lookup(a) != nullptr, "a is the one used last");
  two.Insert(c, Inventory(1));
  Check(two.Lookup(b) == nullptr && two.Lookup(a) != nullptr &&
            two.Lookup(c) != nullptr,
        "past the document count the one unused longest goes");

  InventoryCache ten({100, 10});
  ten.Insert(a, Inventory(4));
  ten.Insert(b, Inventory(4));
  ten.Insert(c, Inventory(2));
  Check(ten.Lookup(a) != nullptr && ten.Lookup(b) != nullptr &&
            ten.Lookup(c) != nullptr,
        "ten pages fit");
  ten.Insert(c, Inventory(3));
  Check(ten.Lookup(a) == nullptr && ten.Lookup(b) != nullptr &&
            ten.Lookup(c) != nullptr,
        "past the total of pages the one unused longest goes");
  ten.Insert(a, Inventory(10, 1));
  const std::shared_ptr<const KnownDocument> large = ten.Lookup(a);
  Check(large != nullptr && !large->listed && large->load_all &&
            large->pages.empty() && large->warnings.empty() &&
            ten.Lookup(b) != nullptr && ten.Lookup(c) != nullptr,
        "of one past the total alone the flags are kept, and it evicts nothing");
  for (int i = 0; i < 20; ++i) ten.Insert(b, Inventory(4));
  Check(ten.Lookup(b) != nullptr && ten.Lookup(c) != nullptr,
        "the same document again is counted once");
  InventoryCache::Key other = b;
  other.password_sha256_hex = "password";
  ten.Insert(other, Inventory(2, 1));
  Check(ten.Lookup(b) != nullptr && ten.Lookup(other) != nullptr,
        "a document is kept for each password");
  ten.Insert(other, Inventory(2, 2));
  Check(ten.Lookup(c) == nullptr && ten.Lookup(other) != nullptr,
        "warnings count as pages");
  InventoryCache off({0, 10});
  off.Insert(a, Inventory(1));
  Check(off.Lookup(a) == nullptr, "a limit of 0 documents keeps nothing");
  InventoryCache none({8, 0});
  none.Insert({"empty", 1, 0, ""}, Inventory(0));
  Check(none.Lookup({"empty", 1, 0, ""}) == nullptr,
        "a limit of 0 pages keeps not even an empty inventory");
}

void CheckLimitsFromEnv() {
  Check(InventoryCache::LimitsFromEnv().max_documents == 1024 &&
            InventoryCache::LimitsFromEnv().max_pages == 100'000,
        "the limits have the defaults the README gives");
  setenv("GRPC_POPPLER_INVENTORY_MAX_DOCUMENTS", "3", 1);
  setenv("GRPC_POPPLER_INVENTORY_MAX_PAGES", "7", 1);
  Check(InventoryCache::LimitsFromEnv().max_documents == 3 &&
            InventoryCache::LimitsFromEnv().max_pages == 7,
        "the environment sets the limits");
  unsetenv("GRPC_POPPLER_INVENTORY_MAX_DOCUMENTS");
  unsetenv("GRPC_POPPLER_INVENTORY_MAX_PAGES");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <fixture dir>\n", argv[0]);
    return 2;
  }
  CheckCacheBounds();
  CheckLimitsFromEnv();
  Running running;
  CheckPageByPage(running);
  CheckStream(running);
  const std::filesystem::path fixtures(argv[1]);
  CheckPasswords(running, ReadFile(fixtures / "encrypted.pdf"));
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
  CheckRebuiltTable(running, 9);
  CheckRebuiltTable(running, 10);
  CheckUnsettled(running, "a page the table leaves out", UnlistedPage(8),
                 "Leftover ");
  // poppler sizes a rebuilt table in steps of 256 entries: with 125 pages it
  // is as long as the one it replaces.
  Check(PageObject(125) == 256, "125 pages make 256 entries");
  CheckUnsettled(running, "a page left out of 256 entries", UnlistedPage(125),
                 "Leftover ", 125);
  CheckUnsettled(running, "a short update, streams", ShortUpdate(true),
                 "Moved ");
  CheckUnsettled(running, "a short update, tables", ShortUpdate(false),
                 "Moved ");
  CheckUnsettled(running, "a stray annotation", StrayAnnotation(), "Page2 ");
  CheckSameAnswers(running, "a font glued to %%EOF", GluedFont(), "");
  CheckSameAnswers(running, "a stuck stream", StuckStream(), "");
  CheckUnsettled(running, "a moved entry", MovedEntry(), "Page2 ");
  Check(Parse(running,
              Request(MovedEntry(), std::pair{0u, 1u}, kTextAndFonts))
                .Text() == "Page0 ",
        "a moved entry: page 0 keeps its text");
  CheckUnsettled(running, "an outline that is not there",
                 DanglingCatalog("/Outlines 40 0 R"), "Leftover ");
  CheckUnsettled(running, "an outline past the table",
                 DanglingCatalog("/Outlines 99 0 R"), "Leftover ");
  CheckUnsettled(running, "attachments that are not there",
                 DanglingCatalog("/Names << /EmbeddedFiles 40 0 R >>"),
                 "Leftover ");
  CheckSameAnswers(running, "a misplaced page tree", MisplacedPageTree(), "");
  CheckRebuiltWarning(running);
  CheckLooks(running);
  CheckSoundUpdate(running);
  CheckTwins(running);
  CheckNoPageTree(running);
  {
    Running off({0, 0});
    CheckFaster(running, off);
    const std::string pdf = MakePdf(9, "off");
    for (const bool first : {true, false}) {
      Check(Parse(off, ByHash(Request(pdf, std::pair{0u, 1u}), first))
                    .page_loads == 10,
            "with the cache off every call loads every page");
    }
    off.server->Shutdown();
  }
  running.server->Shutdown();
  if (failures == 0) std::puts("page_inventory_test: all checks passed");
  return failures == 0 ? 0 : 1;
}
