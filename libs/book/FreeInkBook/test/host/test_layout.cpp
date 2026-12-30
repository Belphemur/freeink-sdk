// Host-side tests for FreeInkBook Phase 2 (streaming layout + pagination).
// A fake fixed-metrics font stands in for rasterization, so line breaking,
// block flow, style runs, page assembly, and — critically — the O(page)
// memory invariant are all verified with no device or font files.

#include <BookProfile.h>
#include <FreeInkBook.h>
#include <cache/PageCache.h>
#include <epub/ImageProbe.h>
#include <epub/ZipCatalog.h>
#include <layout/ChapterLayout.h>
#include <render/ImageRenderer.h>

// Oracle for the wide-progressive tile-assembly test: the raw vendored
// decoder, included only by host tests (the include path carries
// third_party/jpegdec/src). Same stdlib-branch guard as ImageRenderer.cpp.
#if !defined(ARDUINO) && !defined(__MACH__) && !defined(ESP_PLATFORM) && !defined(__LINUX__)
#define __LINUX__ 1
#endif
#include <JPEGDEC.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

int checksRun = 0;
int checksFailed = 0;

#define CHECK(cond)                                               \
  do {                                                            \
    ++checksRun;                                                  \
    if (!(cond)) {                                                \
      ++checksFailed;                                             \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
    }                                                             \
  } while (0)

#define CHECK_EQ(a, b)                                                                                       \
  do {                                                                                                       \
    ++checksRun;                                                                                             \
    const auto va = (a);                                                                                     \
    const auto vb = (b);                                                                                     \
    if (!(va == vb)) {                                                                                       \
      ++checksFailed;                                                                                        \
      std::printf("FAIL %s:%d  %s == %s  (%ld != %ld)\n", __FILE__, __LINE__, #a, #b, static_cast<long>(va), \
                  static_cast<long>(vb));                                                                    \
    }                                                                                                        \
  } while (0)

using namespace freeink::book;

class HostFileSource : public BookSource {
 public:
  ~HostFileSource() override {
    if (file_ != nullptr) std::fclose(file_);
  }
  bool open(const char* path) {
    file_ = std::fopen(path, "rb");
    if (file_ == nullptr) return false;
    std::fseek(file_, 0, SEEK_END);
    size_ = static_cast<uint64_t>(std::ftell(file_));
    return true;
  }
  int32_t readAt(uint64_t offset, void* dst, uint32_t len) override {
    if (std::fseek(file_, static_cast<long>(offset), SEEK_SET) != 0) return -1;
    return static_cast<int32_t>(std::fread(dst, 1, len, file_));
  }
  uint64_t size() const override { return size_; }

 private:
  FILE* file_ = nullptr;
  uint64_t size_ = 0;
};

// Deterministic metrics: advance = sizePx/2 (+1 when bold), line height =
// size + 4, ascent = size. Enough to make width math and style-dependent
// measurement observable.
class FakeFont : public BookFont {
 public:
  int16_t advance(uint32_t codepoint, uint16_t sizePx, uint8_t styleFlags) override {
    (void)codepoint;
    int16_t adv = static_cast<int16_t>(sizePx / 2);
    if (styleFlags & StyleBold) adv = static_cast<int16_t>(adv + 1);
    return adv;
  }
  int16_t lineHeight(uint16_t sizePx) override { return static_cast<int16_t>(sizePx + 4); }
  int16_t ascent(uint16_t sizePx) override { return static_cast<int16_t>(sizePx); }
};

// Collects all delivered pages: concatenated text (runs in order, newline per
// page) plus geometry checks that hold for every valid page.
class CollectSink : public PageSink {
 public:
  CollectSink(const LayoutParams& params, BookFont& font) : params_(params), font_(font) {}

  bool onPage(const Page& page) override {
    ++pages;
    int16_t prevBaseline = -1;
    for (uint16_t r = 0; r < page.runCount; ++r) {
      const PageTextRun& run = page.runs[r];
      // Geometry invariants.
      if (run.x < params_.marginLeft) ++geometryViolations;
      int32_t width = 0;
      uint32_t i = 0;
      uint32_t prevCp = 0;
      while (i < run.len) {
        uint32_t cp = static_cast<uint8_t>(run.text[i]);
        uint32_t extra = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
        i += 1 + extra;
        width += font_.advance(cp, run.sizePx, run.styleFlags);
        if (prevCp != 0) width += font_.kerning(prevCp, cp, run.sizePx, run.styleFlags);
        prevCp = cp;
      }
      if (run.x + width > params_.pageWidth - params_.marginRight) ++geometryViolations;
      if (run.baselineY > params_.pageHeight - params_.marginBottom) ++geometryViolations;
      if (run.baselineY < prevBaseline) ++orderViolations;
      prevBaseline = run.baselineY;

      if (run.sizePx > maxSizeSeen) maxSizeSeen = run.sizePx;
      if (run.sizePx < minSizeSeen) minSizeSeen = run.sizePx;
      if (run.styleFlags & StyleBold) ++boldRuns;
      if (run.styleFlags & StyleItalic) ++italicRuns;

      if (textLen + run.len + 2 < sizeof(text)) {
        if (r > 0 && run.baselineY != page.runs[r - 1].baselineY) text[textLen++] = ' ';
        std::memcpy(text + textLen, run.text, run.len);
        textLen += run.len;
      }
    }
    text[textLen] = '\0';
    return !stopAfterFirst;
  }

  const LayoutParams& params_;
  BookFont& font_;
  uint32_t pages = 0;
  int geometryViolations = 0;
  int orderViolations = 0;
  uint16_t maxSizeSeen = 0;
  uint16_t minSizeSeen = 0xFFFF;
  int boldRuns = 0;
  int italicRuns = 0;
  bool stopAfterFirst = false;
  char text[512 * 1024];
  uint32_t textLen = 0;
};

uint8_t bookBuf[64 * 1024];
#if FREEINK_BOOK_PROFILE == FREEINK_BOOK_PROFILE_LARGE
uint8_t scratchBuf[512 * 1024];  // the LARGE tier's fixed buffers need room
#else
uint8_t scratchBuf[256 * 1024];
#endif

char fixturePath[1024];
const char* fixturesDir = nullptr;

const char* fixture(const char* name) {
  std::snprintf(fixturePath, sizeof(fixturePath), "%s/%s", fixturesDir, name);
  return fixturePath;
}

struct OpenedBook {
  HostFileSource source;
  Arena bookArena{bookBuf, sizeof(bookBuf)};
  Arena scratch{scratchBuf, sizeof(scratchBuf)};
  Book book;

  bool open(const char* name) {
    if (!source.open(fixture(name))) return false;
    return book.open(source, bookArena, scratch) == BookStatus::Ok;
  }
};

LayoutParams stickyParams(BookFont& font) {
  LayoutParams params;
  params.pageWidth = 800;
  params.pageHeight = 480;
  params.baseSizePx = 16;
  params.font = &font;
  return params;
}

void testSmallChapter() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  CollectSink sink(params, font);

  const ZipEntry* entry = opened.book.zip().find(opened.book.spineItem(0)->href);
  CHECK(entry != nullptr);
  uint32_t pages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, &pages)),
           static_cast<int>(BookStatus::Ok));

  CHECK(pages >= 1);
  CHECK_EQ(pages, sink.pages);
  CHECK_EQ(sink.geometryViolations, 0);
  CHECK_EQ(sink.orderViolations, 0);
  CHECK(std::strstr(sink.text, "Call me Ishmael") != nullptr);
  CHECK(std::strstr(sink.text, "Chapter One") != nullptr);
  // The <head><title> must not leak into the page text.
  CHECK(std::strstr(sink.text, "Chapter OneChapter One") == nullptr);

  // Multiple font sizes on the page: h1 at 200% of base 16 = 32 px, body 16.
  CHECK_EQ(sink.maxSizeSeen, 32);
  CHECK_EQ(sink.minSizeSeen, 16);
  CHECK_EQ(opened.scratch.used(), 0u);  // layout released everything
}

void testStylesEntitiesAndBreaks() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  CollectSink sink(params, font);

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch3.xhtml");
  CHECK(entry != nullptr);
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, nullptr)),
           static_cast<int>(BookStatus::Ok));

  // Entities resolved to UTF-8 (nbsp stays no-break, mdash/hellip literal),
  // numeric references pass through, unknown names degrade to U+FFFD, and a
  // bare ampersand survives as text.
  CHECK(std::strstr(sink.text,
                    "Alpha\xC2\xA0"
                    "beta\xE2\x80\x94gamma\xE2\x80\xA6") != nullptr);
  CHECK(std::strstr(sink.text,
                    "numeric\xE2\x80\x94"
                    "dashes") != nullptr);
  CHECK(std::strstr(sink.text, "\xEF\xBF\xBD") != nullptr);
  CHECK(std::strstr(sink.text, "AT&T stay alive") != nullptr);

  // Inline styles produced distinct runs.
  CHECK(sink.boldRuns > 0);
  CHECK(sink.italicRuns > 0);

  // The unbreakable-word paragraph forced character-level breaks without
  // overflowing the margin (geometry check covers the width); the hard <br/>
  // kept "Line one" and "line two" apart.
  CHECK_EQ(sink.geometryViolations, 0);
  CHECK(std::strstr(sink.text, "Line one line two") != nullptr);
}

// The design's headline invariant: layout memory does not grow with chapter
// size. The big generated chapter (>100 KB) must peak within a whisker of the
// small one — the difference is at most one page of denser text runs.
void testMemoryIndependence() {
  FakeFont font;
  LayoutParams params = stickyParams(font);

  size_t highWater[2] = {0, 0};
  const char* items[2] = {nullptr, "OEBPS/text/ch2.xhtml"};
  uint32_t bigPages = 0;

  for (int round = 0; round < 2; ++round) {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const char* href = round == 0 ? opened.book.spineItem(0)->href : items[1];
    const ZipEntry* entry = opened.book.zip().find(href);
    CHECK(entry != nullptr);

    const size_t before = opened.scratch.highWater();
    (void)before;
    Arena layoutArena{scratchBuf, sizeof(scratchBuf)};  // fresh, isolated measurement
    CollectSink sink(params, font);
    uint32_t pages = 0;
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                    layoutArena, sink, &pages)),
             static_cast<int>(BookStatus::Ok));
    highWater[round] = layoutArena.highWater();
    if (round == 1) bigPages = pages;
  }

  std::printf("  layout high water: small %zu B, big %zu B (%u pages)\n", highWater[0], highWater[1], bigPages);
  // Ceiling anatomy: fixed layout buffers (paragraph text + breaks + bidi
  // levels + line records + run table) + page sub-arena + ~50 KB
  // parse/inflate state — all profile-tiered, all O(1) in chapter size.
#if FREEINK_BOOK_PROFILE == FREEINK_BOOK_PROFILE_SMALL
  constexpr size_t kCeiling = 120 * 1024;
#elif FREEINK_BOOK_PROFILE == FREEINK_BOOK_PROFILE_LARGE
  constexpr size_t kCeiling = 256 * 1024;
#else
  constexpr size_t kCeiling = 152 * 1024;
#endif
  CHECK(bigPages > 10);                             // the big chapter really paginated
  CHECK(highWater[1] < kCeiling);                   // absolute ceiling
  CHECK(highWater[1] <= highWater[0] + 16 * 1024);  // O(page), not O(chapter)
}

// Split-arena mode: parse-side allocations in their own arena must produce
// byte-identical pages (fragmented-heap hosts pass two ~50 KB blocks where
// one ~100 KB block does not exist). Also asserts each side's ceiling: the
// split is only useful if BOTH arenas stay comfortably under a single-block
// budget.
// Resumable layout: a stepped session must deliver byte-identical pages to
// the one-shot call (which is itself the session pumped to completion), take
// multiple steps to finish a big chapter, and respect the raw-chapterSource
// mode (chapter bytes from an extracted file, image probes from the book).
void testChapterLayoutSession() {
  FakeFont font;
  LayoutParams params = stickyParams(font);

  // Reference: one-shot layout of the big generated chapter.
  uint32_t refPages = 0;
  char refText[16 * 1024];
  {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
    CHECK(entry != nullptr);
    CollectSink sink(params, font);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                    opened.scratch, sink, &refPages)),
             static_cast<int>(BookStatus::Ok));
    std::snprintf(refText, sizeof(refText), "%.*s", static_cast<int>(sizeof(refText) - 1), sink.text);
  }
  CHECK(refPages > 50);  // the fixture really is a big chapter

  // Stepped: 4 pages per step; identical output, genuinely incremental.
  {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
    CHECK(entry != nullptr);
    CollectSink sink(params, font);
    ChapterLayoutSession session;
    CHECK_EQ(static_cast<int>(session.begin(opened.source, &opened.book.zip(), opened.source, *entry, entry->name,
                                            params, opened.scratch, sink)),
             static_cast<int>(BookStatus::Ok));
    uint32_t steps = 0;
    uint64_t lastConsumed = 0;
    while (!session.done()) {
      CHECK_EQ(static_cast<int>(session.step(4)), static_cast<int>(BookStatus::Ok));
      CHECK(session.bytesConsumed() >= lastConsumed);  // monotonic input progress
      lastConsumed = session.bytesConsumed();
      ++steps;
      CHECK(steps < 100000u);  // no livelock
    }
    CHECK(steps > 5);  // it really ran incrementally, not one big gulp
    CHECK_EQ(session.pagesEmitted(), refPages);
    CHECK(std::strncmp(sink.text, refText, std::strlen(refText)) == 0);
    CHECK_EQ(sink.geometryViolations, 0);
    CHECK(session.totalChars() > 0);
  }

  // Raw chapterSource: extract the IMAGE chapter to a buffer, lay it out as
  // a headerless stored entry with probes still resolving via the book zip.
  {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch5.xhtml");
    CHECK(entry != nullptr);

    // One-shot reference for the image chapter.
    uint32_t imgRefPages = 0;
    char imgRefText[16 * 1024];
    {
      CollectSink sink(params, font);
      const size_t mark = opened.scratch.mark();
      CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                      opened.scratch, sink, &imgRefPages)),
               static_cast<int>(BookStatus::Ok));
      opened.scratch.release(mark);
      std::snprintf(imgRefText, sizeof(imgRefText), "%.*s", static_cast<int>(sizeof(imgRefText) - 1), sink.text);
    }

    // Extract the chapter bytes (the app does this to SD; here to a buffer).
    static uint8_t extracted[64 * 1024];
    uint32_t extractedLen = 0;
    {
      const size_t mark = opened.scratch.mark();
      ZipEntryReader reader;
      CHECK_EQ(static_cast<int>(reader.open(opened.source, *entry, opened.scratch)), static_cast<int>(BookStatus::Ok));
      for (;;) {
        const int32_t n =
            reader.read(extracted + extractedLen, static_cast<uint32_t>(sizeof(extracted) - extractedLen));
        CHECK(n >= 0);
        if (n <= 0) break;
        extractedLen += static_cast<uint32_t>(n);
      }
      opened.scratch.release(mark);
    }
    CHECK_EQ(extractedLen, entry->uncompressedSize);

    class MemSource : public BookSource {
     public:
      MemSource(const uint8_t* data, uint32_t len) : data_(data), len_(len) {}
      int32_t readAt(uint64_t offset, void* dst, uint32_t len) override {
        if (offset >= len_) return 0;
        const uint32_t n = static_cast<uint32_t>(
            len < len_ - static_cast<uint32_t>(offset) ? len : len_ - static_cast<uint32_t>(offset));
        std::memcpy(dst, data_ + offset, n);
        return static_cast<int32_t>(n);
      }
      uint64_t size() const override { return len_; }

     private:
      const uint8_t* data_;
      uint32_t len_;
    };
    MemSource chapterSource(extracted, extractedLen);
    const ZipEntry rawEntry = ZipEntryReader::rawEntry(extractedLen);

    class ImageCountingSink : public CollectSink {
     public:
      ImageCountingSink(const LayoutParams& p, BookFont& f) : CollectSink(p, f) {}
      bool onPage(const Page& page) override {
        images += page.imageCount;
        return CollectSink::onPage(page);
      }
      uint32_t images = 0;
    };
    ImageCountingSink sink(params, font);
    ChapterLayoutSession session;
    CHECK_EQ(static_cast<int>(session.begin(opened.source, &opened.book.zip(), chapterSource, rawEntry, entry->name,
                                            params, opened.scratch, sink)),
             static_cast<int>(BookStatus::Ok));
    while (!session.done()) {
      CHECK_EQ(static_cast<int>(session.step(2)), static_cast<int>(BookStatus::Ok));
    }
    CHECK_EQ(session.pagesEmitted(), imgRefPages);
    CHECK(std::strncmp(sink.text, imgRefText, std::strlen(imgRefText)) == 0);
    CHECK(sink.images > 0);  // the image really laid out via book-side probes
  }
}

void testSplitParseArena() {
  FakeFont font;
  LayoutParams params = stickyParams(font);

  // Reference: classic single-arena layout of the big generated chapter.
  uint32_t singlePages = 0;
  char singleText[16 * 1024];
  {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
    CHECK(entry != nullptr);
    CollectSink sink(params, font);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                    opened.scratch, sink, &singlePages)),
             static_cast<int>(BookStatus::Ok));
    std::snprintf(singleText, sizeof(singleText), "%.*s", static_cast<int>(sizeof(singleText) - 1), sink.text);
  }

  // Split: layout buffers and parse state in separate ~56 KB arenas.
  {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
    CHECK(entry != nullptr);
    static uint8_t layoutBuf[224 * 1024];  // sized for the LARGE tier's buffers
    static uint8_t parseBuf[64 * 1024];
    Arena layoutArena{layoutBuf, sizeof(layoutBuf)};
    Arena parseArena{parseBuf, sizeof(parseBuf)};
    CollectSink sink(params, font);
    uint32_t pages = 0;
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                    layoutArena, sink, &pages, nullptr, &parseArena)),
             static_cast<int>(BookStatus::Ok));
    CHECK_EQ(pages, singlePages);
    CHECK(std::strncmp(sink.text, singleText, std::strlen(singleText)) == 0);
    CHECK_EQ(sink.geometryViolations, 0);
    CHECK_EQ(parseArena.used(), 0u);   // parse state fully released
    CHECK_EQ(layoutArena.used(), 0u);  // layout state fully released
    std::printf("  split arenas: layout high water %zu B, parse high water %zu B\n", layoutArena.highWater(),
                parseArena.highWater());
#if FREEINK_BOOK_PROFILE == FREEINK_BOOK_PROFILE_SMALL
    // The split exists so PSRAM-less hosts can pass two ~50 KB blocks where
    // no single ~100 KB block survives fragmentation — hold each side to it.
    CHECK(layoutArena.highWater() < 52 * 1024);
    CHECK(parseArena.highWater() < 52 * 1024);
#endif
  }

  // Device-shaped: the real build path drives a PageCacheWriter as the sink,
  // and its index accumulates in the LAYOUT arena. This run holds the
  // combined layout+writer footprint to the same single-block budget — a
  // StatsSink-only measurement hid a ~10 KB up-front writer reservation that
  // OOM'd on hardware while every host number said "fits".
  {
    class DiscardCacheStorage : public CacheStorage {
     public:
      bool exists(const char*) override { return false; }
      bool remove(const char*) override { return true; }
      int64_t fileSize(const char*) override { return -1; }
      int32_t readAt(const char*, uint32_t, void*, uint32_t) override { return -1; }
      bool beginWrite(const char*) override { return true; }
      bool write(const void*, uint32_t) override { return true; }
      bool endWrite() override { return true; }
    };

    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
    CHECK(entry != nullptr);
    static uint8_t layoutBuf[224 * 1024];
    static uint8_t parseBuf[64 * 1024];
    Arena layoutArena{layoutBuf, sizeof(layoutBuf)};
    Arena parseArena{parseBuf, sizeof(parseBuf)};
    DiscardCacheStorage cacheStorage;
    PageCacheWriter writer;
    CHECK(writer.begin(cacheStorage, "split.fibp", 0x1234u, layoutArena));
    uint32_t pages = 0;
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                    layoutArena, writer, &pages, nullptr, &parseArena)),
             static_cast<int>(BookStatus::Ok));
    CHECK(writer.finish());
    CHECK_EQ(pages, singlePages);
    CHECK_EQ(writer.pageCount(), singlePages);
    std::printf("  split arenas + writer: layout high water %zu B (writer index included)\n", layoutArena.highWater());
#if FREEINK_BOOK_PROFILE == FREEINK_BOOK_PROFILE_SMALL
    CHECK(layoutArena.highWater() < 52 * 1024);
#endif
  }
}

void testEarlyStop() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  CollectSink sink(params, font);
  sink.stopAfterFirst = true;

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
  CHECK(entry != nullptr);
  uint32_t pages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, &pages)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(pages, 1u);  // sink declined more — layout stopped promptly
}

// Window layout (params.windowStartChar > 0): the transient page-local
// preview's contract. Exactly one page is delivered — the page containing the
// window start (which begins at its paragraph boundary) — and pages before it
// are never laid, so the delivered text is a contiguous slice of the chapter
// text starting at that paragraph boundary.
void testWindowLayout() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
  CHECK(entry != nullptr);

  // Full reference pass: per-page char anchors and text.
  struct FullSink : PageSink {
    bool onPage(const Page& page) override {
      if (charStarts.size() < 4096) charStarts.push_back(page.charStart);
      for (uint16_t r = 0; r < page.runCount; ++r) {
        if (textLen + page.runs[r].len + 1 >= sizeof(texts)) break;
        std::memcpy(texts + textLen, page.runs[r].text, page.runs[r].len);
        textLen += page.runs[r].len;
      }
      texts[textLen++] = '\n';
      return true;
    }
    std::vector<uint32_t> charStarts;
    char texts[512 * 1024];
    uint32_t textLen = 0;
  } full;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, full, nullptr)),
           static_cast<int>(BookStatus::Ok));
  full.texts[full.textLen] = '\0';  // strstr needs a terminated haystack
  CHECK(full.charStarts.size() > 3);  // multi-page chapter so the window is meaningful
  opened.scratch.reset();

  // Window at the char anchor of reference page 2: one page delivered, the
  // page containing the anchor (its paragraph boundary precedes the anchor,
  // its content reaches past it).
  const uint32_t anchor = full.charStarts[2];
  CHECK(anchor > 0);
  struct WindowSink : PageSink {
    bool onPage(const Page& page) override {
      if (textLen == 0) {
        charStart = page.charStart;
        charEnd = 0;
        for (uint16_t r = 0; r < page.runCount; ++r) {
          if (textLen + page.runs[r].len + 1 >= sizeof(text)) break;
          std::memcpy(text + textLen, page.runs[r].text, page.runs[r].len);
          textLen += page.runs[r].len;
          charEnd = page.runs[r].charStart + page.runs[r].charLen;
        }
      }
      ++pages;
      return false;
    }
    uint32_t pages = 0;
    uint32_t charStart = 0;
    uint32_t charEnd = 0;
    char text[128 * 1024];
    uint32_t textLen = 0;
  } win;
  const LayoutParams plainParams = params;  // full-layout generation reference
  params.windowStartChar = anchor;
  // Windowed layouts must not share the full chapter's cache generation.
  CHECK(layoutGenerationHash(params, 1) != layoutGenerationHash(plainParams, 1));
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, win, nullptr)),
           static_cast<int>(BookStatus::Ok));
  win.text[win.textLen] = '\0';  // strstr needs a terminated needle
  opened.scratch.reset();
  CHECK_EQ(win.pages, 1u);                     // exactly the window page
  CHECK(win.charStart <= anchor);              // starts at the paragraph boundary
  CHECK(win.charEnd > anchor);                 // the page contains the anchor
  CHECK(std::strstr(full.texts, win.text) != nullptr);  // contiguous chapter slice

  // Window at 0 = the chapter's first page, byte-identical to the full pass.
  struct FirstSink : PageSink {
    bool onPage(const Page& page) override {
      ++pages;
      firstCharStart = page.charStart;
      for (uint16_t r = 0; r < page.runCount; ++r) {
        if (textLen + page.runs[r].len + 1 >= sizeof(text)) break;
        std::memcpy(text + textLen, page.runs[r].text, page.runs[r].len);
        textLen += page.runs[r].len;
      }
      return false;
    }
    uint32_t pages = 0;
    uint32_t firstCharStart = 0;
    char text[64 * 1024];
    uint32_t textLen = 0;
  } first;
  params.windowStartChar = 1;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, first, nullptr)),
           static_cast<int>(BookStatus::Ok));
  opened.scratch.reset();
  CHECK_EQ(first.pages, 1u);
  CHECK_EQ(first.firstCharStart, full.charStarts[0]);
  // Page 0's text (up to its newline) matches the full pass byte for byte.
  const char* nl = std::strchr(full.texts, '\n');
  CHECK(nl != nullptr);
  if (nl != nullptr) {
    const size_t firstPageLen = static_cast<size_t>(nl - full.texts);
    CHECK(first.textLen == firstPageLen || first.textLen == firstPageLen + 1);
    CHECK(std::memcmp(first.text, full.texts, firstPageLen) == 0);
  }

  // A window past the chapter's last char delivers nothing (and does not
  // hang or fail).
  struct NoneSink : PageSink {
    bool onPage(const Page&) override {
      ++pages;
      return true;
    }
    uint32_t pages = 0;
  } none;
  params.windowStartChar = 0xFFFFFFFF;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, none, nullptr)),
           static_cast<int>(BookStatus::Ok));
  opened.scratch.reset();
  CHECK_EQ(none.pages, 0u);
}

// --- Phase 4: CSS, justification, hyphenation, kerning, widow/orphan --------

void testCssUnit() {
  uint8_t buf[32 * 1024];
  Arena arena(buf, sizeof(buf));
  CssStylesheetBuilder builder;
  CHECK(builder.begin(arena));
  const char css[] =
      "/* c */ p, h1 { text-align: justify; margin-top: 1em }\n"
      ".big { font-size: 150% }\n"
      "p.deep { font-weight: 700; text-indent: 2em }\n"
      "@media print { p { text-indent: 99em } }\n"
      "div > p { font-style: italic }\n"
      "#id, p:first-child { font-size: 99em }\n";
  builder.addText(css, sizeof(css) - 1);
  const CssStylesheet sheet = builder.finish();
  CHECK(sheet.ruleCount >= 4);
  CHECK(sheet.contentHash != 0);

  CssDecl p = cascadeFor(sheet, "p", nullptr, nullptr);
  CHECK(p.align == TextAlign::Justify);
  CHECK_EQ(p.marginTopPct, 100);
  CHECK_EQ(p.sizePct, 0);  // #id and :first-child rules were skipped

  CssDecl pBig = cascadeFor(sheet, "p", "big", nullptr);
  CHECK_EQ(pBig.sizePct, 150);

  CssDecl pDeep = cascadeFor(sheet, "p", "other deep", nullptr);
  CHECK_EQ(pDeep.weightBold, 1);
  CHECK_EQ(pDeep.textIndentPct, 200);

  CssDecl h1 = cascadeFor(sheet, "h1", "big", nullptr);
  CHECK(h1.align == TextAlign::Justify);
  CHECK_EQ(h1.sizePct, 150);

  // "div > p" matches its rightmost simple selector (p).
  CHECK_EQ(cascadeFor(sheet, "p", nullptr, nullptr).styleItalic, 1);

  const CssDecl inlineDecl = parseInlineStyle("font-weight:bold; font-size: 2em");
  CssDecl withInline = cascadeFor(sheet, "p", "big", &inlineDecl);
  CHECK_EQ(withInline.sizePct, 200);  // inline beats class
  CHECK_EQ(withInline.weightBold, 1);

  // Lengths with more fractional digits than are kept (as Calibre emits)
  // still parse; the extra digits are not taken for the unit.
  const CssDecl longFrac =
      parseInlineStyle("font-size: 1.16667em; margin-top: 0.83333em; text-indent: 1.5em");
  CHECK_EQ(longFrac.sizePct, 116);
  CHECK_EQ(longFrac.marginTopPct, 83);
  CHECK_EQ(longFrac.textIndentPct, 150);
}

// Builds the fixture book's stylesheet the way an app would: every manifest
// item with media-type text/css.
CssStylesheet buildBookStylesheet(OpenedBook& opened, Arena& arena) {
  CssStylesheetBuilder builder;
  CHECK(builder.begin(arena));
  for (size_t m = 0; m < opened.book.manifestCount(); ++m) {
    const ManifestItem* item = opened.book.manifestItem(m);
    if (std::strcmp(item->mediaType, "text/css") != 0) continue;
    const ZipEntry* entry = opened.book.zip().find(item->href);
    CHECK(entry != nullptr);
    CHECK_EQ(static_cast<int>(builder.addSheet(opened.source, *entry, opened.scratch)),
             static_cast<int>(BookStatus::Ok));
  }
  return builder.finish();
}

void testStyledChapter() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  static uint8_t sheetBuf[32 * 1024];
  Arena sheetArena(sheetBuf, sizeof(sheetBuf));
  const CssStylesheet sheet = buildBookStylesheet(opened, sheetArena);
  CHECK(sheet.ruleCount >= 5);
  params.stylesheet = &sheet;

  CollectSink sink(params, font);
  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch4.xhtml");
  CHECK(entry != nullptr);
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, nullptr)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(sink.geometryViolations, 0);

  // display:none removed the hidden span entirely.
  CHECK(std::strstr(sink.text, "INVISIBLE-MARKER") == nullptr);
  CHECK(std::strstr(sink.text, "Visible before.") != nullptr);
  CHECK(std::strstr(sink.text, "Visible after.") != nullptr);
  // Hidden breaks and blocks must leave the surrounding text on one line.
  CHECK(std::strstr(sink.text, "NOBREAK") != nullptr);
  CHECK(std::strstr(sink.text, "ONELINE") != nullptr);
  // A visible display value can override the same element, but not a hidden ancestor.
  CHECK(std::strstr(sink.text, "RESTORED") != nullptr);
  CHECK(std::strstr(sink.text, "SHOWN") != nullptr);
  CHECK(std::strstr(sink.text, "STILLHIDDEN") == nullptr);

  const int16_t rightEdge = params.pageWidth - params.marginRight;

  // Per-run assertions need the raw runs — re-walk them via a second layout
  // with a recording sink.
  struct RunSink : PageSink {
    bool onPage(const Page& page) override {
      for (uint16_t r = 0; r < page.runCount && count < 512; ++r) {
        runs[count] = page.runs[r];
        char* copy = text + textUsed;
        std::memcpy(copy, page.runs[r].text, page.runs[r].len);
        copy[page.runs[r].len] = '\0';
        textUsed += page.runs[r].len + 1;
        runText[count] = copy;
        ++count;
      }
      return true;
    }
    PageTextRun runs[512];
    const char* runText[512];
    uint32_t count = 0;
    char text[64 * 1024];
    uint32_t textUsed = 0;
  } rs;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, rs, nullptr)),
           static_cast<int>(BookStatus::Ok));

  auto findRun = [&](const char* prefix) -> const PageTextRun* {
    for (uint32_t r = 0; r < rs.count; ++r) {
      if (std::strstr(rs.runText[r], prefix) != nullptr) return &rs.runs[r];
    }
    return nullptr;
  };
  auto lineRightEdge = [&](const PageTextRun* first) -> int32_t {
    // Right edge of the last run sharing first's baseline.
    int32_t edge = 0;
    for (uint32_t r = 0; r < rs.count; ++r) {
      if (rs.runs[r].baselineY != first->baselineY) continue;
      int32_t width = 0;
      uint32_t i = 0;
      while (i < rs.runs[r].len) {
        const uint32_t cp = static_cast<uint8_t>(rs.runText[r][i]);
        i += cp >= 0xF0 ? 4 : cp >= 0xE0 ? 3 : cp >= 0xC0 ? 2 : 1;
        width += font.advance(cp, rs.runs[r].sizePx, rs.runs[r].styleFlags);
      }
      if (rs.runs[r].x + width > edge) edge = rs.runs[r].x + width;
    }
    return edge;
  };

  // h2.plain: size scaled (160% of 16 = 25) but CSS stripped the bold.
  const PageTextRun* h2 = findRun("Styled");
  CHECK(h2 != nullptr);
  CHECK_EQ(h2->sizePx, 25);
  CHECK((h2->styleFlags & StyleBold) == 0);

  // p { text-indent: 1.2em } → first line starts at margin + 19 px.
  const PageTextRun* just = findRun("JUSTIFY-MARKER");
  CHECK(just != nullptr);
  CHECK_EQ(just->x, params.marginLeft + 19);
  // body { text-align: justify } → the first (non-last) line of the long
  // paragraph ends exactly at the right margin.
  CHECK_EQ(lineRightEdge(just), rightEdge);

  // Right and center alignment.
  const PageTextRun* right = findRun("RIGHT-MARKER");
  CHECK(right != nullptr);
  CHECK_EQ(lineRightEdge(right), rightEdge);
  CHECK(right->x > params.marginLeft + 100);  // clearly shifted right

  const PageTextRun* center = findRun("CENTER-MARKER");
  CHECK(center != nullptr);
  const int32_t centerEdge = lineRightEdge(center);
  const int32_t leftGap = center->x - params.marginLeft;
  const int32_t rightGap = rightEdge - centerEdge;
  CHECK(leftGap > 0 && rightGap > 0);
  CHECK(leftGap - rightGap >= -1 && leftGap - rightGap <= 1);

  // .note span: 87% of 16 → 13 px, italic — a second size on the page.
  const PageTextRun* note = findRun("NOTE-MARKER");
  CHECK(note != nullptr);
  CHECK_EQ(note->sizePx, 13);
  CHECK((note->styleFlags & StyleItalic) != 0);

  // Inline style attribute.
  const PageTextRun* inlineBold = findRun("INLINE-BOLD-MARKER");
  CHECK(inlineBold != nullptr);
  CHECK((inlineBold->styleFlags & StyleBold) != 0);
}

void testCssPaddingParse() {
  uint8_t buf[32 * 1024];
  Arena arena(buf, sizeof(buf));
  CssStylesheetBuilder builder;
  CHECK(builder.begin(arena));
  const char css[] =
      "div.p { padding: 1em 2em 3em 4px }\n"
      "p.s { padding: 10% }\n"
      "p.t { padding-top: 0.5em }\n";
  builder.addText(css, sizeof(css) - 1);
  const CssStylesheet sheet = builder.finish();

  // 4-value shorthand: top right bottom left.
  CssDecl d = cascadeFor(sheet, "div", "p", nullptr);
  CHECK_EQ(d.paddingTopPct, 100);
  CHECK_EQ(d.paddingRightPct, 200);
  CHECK_EQ(d.paddingBottomPct, 300);
  CHECK_EQ(d.paddingLeftPct, 25);  // 4px → 4/16 em

  // 1-value shorthand applies to all four sides.
  CssDecl s = cascadeFor(sheet, "p", "s", nullptr);
  CHECK_EQ(s.paddingTopPct, 10);
  CHECK_EQ(s.paddingRightPct, 10);
  CHECK_EQ(s.paddingBottomPct, 10);
  CHECK_EQ(s.paddingLeftPct, 10);

  // Elements without padding declarations stay unset.
  CssDecl none = cascadeFor(sheet, "blockquote", nullptr, nullptr);
  CHECK_EQ(none.paddingTopPct, -1);
  CHECK_EQ(none.paddingLeftPct, -1);

  // Longhand padding-top on p.t: class rule matches only that class.
  CssDecl t = cascadeFor(sheet, "p", "t", nullptr);
  CHECK_EQ(t.paddingTopPct, 50);
  CHECK_EQ(t.paddingBottomPct, -1);

  // Inline style overrides the class side it declares; others survive.
  const CssDecl inlineDecl = parseInlineStyle("padding-top: 0.25em; padding-bottom: 2rem");
  CssDecl withInline = cascadeFor(sheet, "p", "s", &inlineDecl);
  CHECK_EQ(withInline.paddingTopPct, 25);
  CHECK_EQ(withInline.paddingBottomPct, 200);
  CHECK_EQ(withInline.paddingLeftPct, 10);
}

void testCssPaddingLayout() {
  FakeFont font;
  LayoutParams params = stickyParams(font);
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));
  static uint8_t sheetBuf[32 * 1024];
  Arena sheetArena(sheetBuf, sizeof(sheetBuf));
  const CssStylesheet sheet = buildBookStylesheet(opened, sheetArena);
  params.stylesheet = &sheet;
  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch10.pad.xhtml");
  CHECK(entry != nullptr);

  struct RunSink : PageSink {
    bool onPage(const Page& page) override {
      for (uint16_t r = 0; r < page.runCount && count < 256; ++r) {
        runs[count] = page.runs[r];
        char* copy = text + textUsed;
        std::memcpy(copy, page.runs[r].text, page.runs[r].len);
        copy[page.runs[r].len] = '\0';
        textUsed += page.runs[r].len + 1;
        runText[count] = copy;
        ++count;
      }
      return true;
    }
    PageTextRun runs[256];
    const char* runText[256];
    uint32_t count = 0;
    char text[32 * 1024];
    uint32_t textUsed = 0;
  };
  RunSink rs;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, rs, nullptr)),
           static_cast<int>(BookStatus::Ok));

  auto findRun = [&](RunSink& sink, const char* prefix) -> const PageTextRun* {
    for (uint32_t r = 0; r < sink.count; ++r) {
      if (std::strstr(sink.runText[r], prefix) != nullptr) return &sink.runs[r];
    }
    return nullptr;
  };
  auto lineRightEdge = [&](RunSink& sink, const PageTextRun* first) -> int32_t {
    int32_t edge = 0;
    for (uint32_t r = 0; r < sink.count; ++r) {
      if (sink.runs[r].baselineY != first->baselineY) continue;
      int32_t width = 0;
      uint32_t i = 0;
      while (i < sink.runs[r].len) {
        const uint32_t cp = static_cast<uint8_t>(sink.runText[r][i]);
        i += cp >= 0xF0 ? 4 : cp >= 0xE0 ? 3 : cp >= 0xC0 ? 2 : 1;
        width += font.advance(cp, sink.runs[r].sizePx, sink.runs[r].styleFlags);
      }
      if (sink.runs[r].x + width > edge) edge = sink.runs[r].x + width;
    }
    return edge;
  };

  // p { text-indent: 1.2em } = 19 px; .padded { padding-left: 2em } = 32 px.
  const PageTextRun* inside = findRun(rs, "INSIDE-MARKER");
  CHECK(inside != nullptr);
  CHECK_EQ(inside->x, params.marginLeft + 32 + 19);

  // The nested container inherits the open padded block's insets.
  const PageTextRun* nested = findRun(rs, "NESTED-MARKER");
  CHECK(nested != nullptr);
  CHECK_EQ(nested->x, params.marginLeft + 32 + 19);

  // Horizontal padding survives a nested block close.
  const PageTextRun* afterClose = findRun(rs, "AFTER-CLOSE-MARKER");
  CHECK(afterClose != nullptr);
  CHECK_EQ(afterClose->x, params.marginLeft + 32 + 19);

  // After the padded container itself closes, its padding is gone.
  const PageTextRun* outside = findRun(rs, "OUTSIDE-MARKER");
  CHECK(outside != nullptr);
  CHECK_EQ(outside->x, params.marginLeft + 19);

  // .padded { padding-right: 1.5em } = 24 px: justified non-last lines stop
  // short of the page's right margin by the padded inset (1 px justify
  // rounding slack).
  CHECK(lineRightEdge(rs, inside) <= params.pageWidth - params.marginRight - 23);

  // Vertical: without the stylesheet the .padded padding disappears, so the
  // INSIDE paragraph's first baseline sits exactly one padding-top (1em =
  // 16 px) lower with the stylesheet than without. Run the baseline layout
  // AFTER the assertions above — the second layout reuses the shared
  // scratch arena and invalidates rs's text pointers.
  const int16_t insideBaseline = inside->baselineY;
  LayoutParams bare = stickyParams(font);
  RunSink rsBare;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, bare,
                                                  opened.scratch, rsBare, nullptr)),
           static_cast<int>(BookStatus::Ok));
  const PageTextRun* insideBare = findRun(rsBare, "INSIDE-MARKER");
  CHECK(insideBare != nullptr);
  CHECK_EQ(static_cast<int>(insideBaseline) - static_cast<int>(insideBare->baselineY), 16);

  // Bare geometry stays margin-clean (no padding anywhere).
  CHECK_EQ(insideBare->x, params.marginLeft);
}

void testInlineFontSizes() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  params.pageWidth = 220;
  static uint8_t sheetBuf[32 * 1024];
  Arena sheetArena(sheetBuf, sizeof(sheetBuf));
  CssStylesheetBuilder builder;
  CHECK(builder.begin(sheetArena));
  const char css[] =
      ".em120 { font-size: 1.2em }\n"
      ".em070 { font-size: 0.7em }\n"
      ".outer150 { font-size: 1.5em }\n"
      ".inner050 { font-size: 0.5em }\n"
      ".rem060 { font-size: 0.6rem }\n"
      ".opener { font-size: 1.6em }\n"
      ".footnote { font-size: 80% }\n"
      ".sup { vertical-align: super; font-size: 0.7em }\n"
      ".huge400 { font-size: 400% }\n"
      ".tiny10 { font-size: 10% }\n";
  builder.addText(css, sizeof(css) - 1);
  static CssStylesheet sheet;
  sheet = builder.finish();
  params.stylesheet = &sheet;

  struct RunSink : PageSink {
    struct Line {
      uint32_t page;
      int16_t baselineY;
      uint16_t maxSizePx;
    };
    bool onPage(const Page& page) override {
      int16_t lastBaseline = -1;
      for (uint16_t r = 0; r < page.runCount && count < 256; ++r) {
        runs[count] = page.runs[r];
        char* copy = text + textUsed;
        std::memcpy(copy, page.runs[r].text, page.runs[r].len);
        copy[page.runs[r].len] = '\0';
        textUsed += page.runs[r].len + 1;
        runText[count] = copy;
        ++count;

        if (page.runs[r].baselineY != lastBaseline && lineCount < 128) {
          lines[lineCount++] = {page.pageIndex, page.runs[r].baselineY, page.runs[r].sizePx};
          lastBaseline = page.runs[r].baselineY;
        } else if (lineCount > 0 && page.runs[r].sizePx > lines[lineCount - 1].maxSizePx) {
          lines[lineCount - 1].maxSizePx = page.runs[r].sizePx;
        }
      }
      return true;
    }
    PageTextRun runs[256];
    const char* runText[256];
    uint32_t count = 0;
    Line lines[128];
    uint32_t lineCount = 0;
    char text[32 * 1024];
    uint32_t textUsed = 0;
  } rs;

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/font_sizes.xhtml");
  CHECK(entry != nullptr);
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, rs, nullptr)),
           static_cast<int>(BookStatus::Ok));

  auto findRun = [&](const char* prefix) -> const PageTextRun* {
    for (uint32_t r = 0; r < rs.count; ++r) {
      if (std::strstr(rs.runText[r], prefix) != nullptr) return &rs.runs[r];
    }
    return nullptr;
  };

  const PageTextRun* small = findRun("SMALLTAG");
  CHECK(small != nullptr);
  if (small != nullptr) CHECK_EQ(small->sizePx, 12);
  const PageTextRun* big = findRun("BIGTAG");
  CHECK(big != nullptr);
  if (big != nullptr) CHECK_EQ(big->sizePx, 19);
  const PageTextRun* doubleSmall = findRun("DOUBLESMALL");
  CHECK(doubleSmall != nullptr);
  if (doubleSmall != nullptr) CHECK_EQ(doubleSmall->sizePx, 10);
  const PageTextRun* sup = findRun("SUPTAG");
  CHECK(sup != nullptr);
  if (sup != nullptr) {
    CHECK_EQ(sup->sizePx, 8);
    CHECK((sup->styleFlags & StyleSuperscript) != 0);
  }
  const PageTextRun* sub = findRun("SUBTAG");
  CHECK(sub != nullptr);
  if (sub != nullptr) {
    CHECK_EQ(sub->sizePx, 8);
    CHECK((sub->styleFlags & StyleSubscript) != 0);
  }

  const PageTextRun* inline070 = findRun("INLINE070");
  CHECK(inline070 != nullptr);
  if (inline070 != nullptr) CHECK_EQ(inline070->sizePx, 11);
  const PageTextRun* marginLeft = findRun("MARGINLEFT3EM");
  CHECK(marginLeft != nullptr);
  if (marginLeft != nullptr) {
    CHECK_EQ(marginLeft->x, params.marginLeft + 48);
    CHECK_EQ(marginLeft->sizePx, 11);
  }
  const PageTextRun* em120 = findRun("EM120");
  CHECK(em120 != nullptr);
  if (em120 != nullptr) CHECK_EQ(em120->sizePx, 19);
  const PageTextRun* outer = findRun("OUTER150");
  CHECK(outer != nullptr);
  if (outer != nullptr) CHECK_EQ(outer->sizePx, 24);
  const PageTextRun* inner = findRun("INNER075");
  CHECK(inner != nullptr);
  if (inner != nullptr) CHECK_EQ(inner->sizePx, 12);
  const PageTextRun* rem = findRun("REM060");
  CHECK(rem != nullptr);
  if (rem != nullptr) CHECK_EQ(rem->sizePx, 9);

  const PageTextRun* opener = findRun("OPENER160");
  CHECK(opener != nullptr);
  if (opener != nullptr) CHECK_EQ(opener->sizePx, 25);
  const PageTextRun* footnote = findRun("FOOTNOTE080");
  CHECK(footnote != nullptr);
  if (footnote != nullptr) CHECK_EQ(footnote->sizePx, 12);

  const PageTextRun* supCss = findRun("SUPCSS42");
  CHECK(supCss != nullptr);
  if (supCss != nullptr) {
    CHECK_EQ(supCss->sizePx, 11);
    CHECK((supCss->styleFlags & StyleSuperscript) != 0);
  }

  const PageTextRun* huge = findRun("HUGEWORD");
  CHECK(huge != nullptr);
  if (huge != nullptr) CHECK_EQ(huge->sizePx, 40);  // 400% clamps to 250% of 16.
  const PageTextRun* tiny = findRun("TINYWORD");
  CHECK(tiny != nullptr);
  if (tiny != nullptr) CHECK_EQ(tiny->sizePx, 4);  // 10% clamps to 30% of 16.
}

// CrossPoint parity: inline font-size spans must not disturb the line grid.
// Every page starts its first line at the same spot and advances by the body
// line height, even when a line carries a much larger span (drop caps, styled
// openers). Regression test for per-line line-box sizing, which made pages
// start at inconsistent offsets and hold varying line counts.
void testInlineSizesKeepLineGrid() {
  static uint8_t sheetBuf[32 * 1024];
  Arena sheetArena(sheetBuf, sizeof(sheetBuf));
  CssStylesheetBuilder builder;
  CHECK(builder.begin(sheetArena));
  const char css[] = "p { margin: 0 } .dc { font-size: 300% }";
  builder.addText(css, sizeof(css) - 1);
  CssStylesheet sheet = builder.finish();

  FakeFont font;
  LayoutParams params = stickyParams(font);
  params.stylesheet = &sheet;

  std::string xhtml =
      "<?xml version=\"1.0\"?><html xmlns=\"http://www.w3.org/1999/xhtml\">"
      "<head><title>t</title></head><body>";
  for (int p = 0; p < 8; ++p) {
    xhtml += "<p><span class=\"dc\">L</span>orem ";
    for (int w = 0; w < 60; ++w) xhtml += "ipsum dolor sit amet consectetur adipiscing ";
    xhtml += "</p>";
  }
  xhtml += "</body></html>";

  struct GridSink : PageSink {
    bool onPage(const Page& page) override {
      ++pages;
      int16_t prev = -1;
      bool first = true;
      for (uint16_t r = 0; r < page.runCount; ++r) {
        const int16_t y = page.runs[r].baselineY;
        if (y == prev) continue;
        if (first) {
          if (firstBaseline == -1) firstBaseline = y;
          if (y != firstBaseline) ++firstLineDrift;
          first = false;
        } else if (y - prev != 20) {  // FakeFont: lineHeight(16) = 20
          ++pitchViolations;
        }
        prev = y;
      }
      return true;
    }
    uint32_t pages = 0;
    int16_t firstBaseline = -1;
    int firstLineDrift = 0;
    int pitchViolations = 0;
  } gs;

  class MemSource : public BookSource {
   public:
    MemSource(const uint8_t* data, uint32_t len) : data_(data), len_(len) {}
    int32_t readAt(uint64_t offset, void* dst, uint32_t len) override {
      if (offset >= len_) return 0;
      const uint32_t n = static_cast<uint32_t>(
          len < len_ - static_cast<uint32_t>(offset) ? len : len_ - static_cast<uint32_t>(offset));
      std::memcpy(dst, data_ + offset, n);
      return static_cast<int32_t>(n);
    }
    uint64_t size() const override { return len_; }

   private:
    const uint8_t* data_;
    uint32_t len_;
  };
  MemSource src(reinterpret_cast<const uint8_t*>(xhtml.data()), static_cast<uint32_t>(xhtml.size()));
  const ZipEntry entry = ZipEntryReader::rawEntry(static_cast<uint32_t>(xhtml.size()));

  Arena scratch(scratchBuf, sizeof(scratchBuf));
  ChapterLayoutSession session;
  CHECK_EQ(static_cast<int>(session.begin(src, nullptr, src, entry, "ch.xhtml", params, scratch, gs)),
           static_cast<int>(BookStatus::Ok));
  while (!session.done()) {
    CHECK_EQ(static_cast<int>(session.step(4)), static_cast<int>(BookStatus::Ok));
  }

  CHECK(gs.pages > 2);
  CHECK_EQ(gs.firstBaseline, params.marginTop + 16);  // marginTop + ascent(16)
  CHECK_EQ(gs.firstLineDrift, 0);                     // every page's first line starts at the same spot
  CHECK_EQ(gs.pitchViolations, 0);                    // uniform grid despite the 300% drop caps
}

void testHyphenation(const Hyphenator& hyphenator) {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  params.pageWidth = 240;  // narrow column forces breaks inside words
  params.hyphenator = &hyphenator;

  CollectSink sink(params, font);
  const ZipEntry* entry = opened.book.zip().find(opened.book.spineItem(0)->href);
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, nullptr)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(sink.geometryViolations, 0);
  // The narrow column hyphenated something ("par-ticular", "wa-tery", ...).
  CHECK(std::strstr(sink.text, "- ") != nullptr);
  // One-way invariant: every LayoutHyphenated run ends in the baked '-'
  // (that is what the flag promises). The converse is NOT asserted — a real
  // hyphen from the source text can also land at a run end without being a
  // synthetic hyphenation artifact — so counting bare '-' runs here would be
  // a false-positive trap. We still require at least one flagged run (the
  // narrow-column fixture does hyphenate; the strstr("- ") check above pins
  // a break, this pins the flag landing).
  {
    class HyphenFlagSink : public CollectSink {
     public:
      using CollectSink::CollectSink;
      bool onPage(const Page& page) override {
        for (uint16_t r = 0; r < page.runCount; ++r) {
          const PageTextRun& run = page.runs[r];
          if (run.layoutFlags & PageTextRun::LayoutHyphenated) {
            ++flaggedRuns;
            if (run.len == 0 || run.text[run.len - 1] != '-') ++badTail;
          }
        }
        return CollectSink::onPage(page);
      }
      int flaggedRuns = 0;
      int badTail = 0;
    };
    HyphenFlagSink fsink(params, font);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                    opened.scratch, fsink, nullptr)),
             static_cast<int>(BookStatus::Ok));
    CHECK(fsink.flaggedRuns > 0);  // the fixture produced flagged runs
    CHECK_EQ(fsink.badTail, 0);    // ...and every flagged run ends in '-'
  }

  // Same layout without the hyphenator must produce different (worse) fill —
  // and a different generation hash.
  LayoutParams plain = params;
  plain.hyphenator = nullptr;
  CHECK(layoutGenerationHash(params, 1) != layoutGenerationHash(plain, 1));
}

// Run-granular hit-testing substrate (dictionary lookup / selection
// groups): every run carries a chapter char range and word-continuation
// bits pairing the fragments of a word that layout split across a line /
// capacity page split / paragraph-segment flush.
void testRunCharAnchoring(const Hyphenator& hyphenator) {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));
  FakeFont font;
  LayoutParams params = stickyParams(font);
  params.pageWidth = 240;  // narrow column: words wrap mid-word
  params.hyphenator = &hyphenator;
  constexpr uint32_t kMaxAnchors = 8192;

  class AnchorSink : public PageSink {
   public:
    bool onPage(const Page& page) override {
      ++pages;
      if (page.runCount > 0) {
        // The page anchor is the chapter offset of its first text run —
        // including on pages opened by a mid-line capacity split.
        CHECK_EQ(page.runs[0].charStart, page.charStart);
      }
      for (uint16_t r = 0; r < page.runCount; ++r) {
        const PageTextRun& run = page.runs[r];
        CHECK(run.charLen > 0);  // every seg covers at least one chapter char
        if (run.layoutFlags & PageTextRun::LayoutLastContinues) {
          tails[tailCount++] = run.charStart + run.charLen;
        }
        if (run.layoutFlags & PageTextRun::LayoutFirstContinues) {
          heads[headCount++] = run.charStart;
        }
        // A flagged hyphen tail must end in the baked '-' the flag promises;
        // its char range excludes that synthetic hyphen (re-encoded text is
        // one codepoint longer than the logical range's rendering).
        if ((run.layoutFlags & (PageTextRun::LayoutHyphenated | PageTextRun::LayoutLastContinues)) ==
            (PageTextRun::LayoutHyphenated | PageTextRun::LayoutLastContinues)) {
          CHECK(run.len > 0 && run.text[run.len - 1] == '-');
          ++hyphenTails;
        }
        runsCollected++;
      }
      return true;
    }
    uint32_t tails[kMaxAnchors] = {};
    uint32_t heads[kMaxAnchors] = {};
    uint32_t tailCount = 0;
    uint32_t headCount = 0;
    uint32_t pages = 0;
    uint32_t runsCollected = 0;
    uint32_t hyphenTails = 0;
  };

  AnchorSink sink;
  const ZipEntry* entry = opened.book.zip().find(opened.book.spineItem(0)->href);
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, nullptr)),
           static_cast<int>(BookStatus::Ok));
  CHECK(sink.pages > 0);
  CHECK(sink.runsCollected > 0);
  CHECK(sink.hyphenTails > 0);  // the narrow column hyphenates something
  CHECK(sink.tailCount > 0);    // ...and wraps words across boundaries
  // Pairing is a bijection on the split boundary: every continuation head
  // matches exactly one tail ending at the same chapter offset (and vice
  // versa). Matching by offset — not stream adjacency — keeps the check
  // valid when a bidi reorder separates logically adjacent segs.
  CHECK_EQ(sink.tailCount, sink.headCount);
  for (uint32_t t = 0; t < sink.tailCount; ++t) {
    uint32_t matches = 0;
    for (uint32_t h = 0; h < sink.headCount; ++h) {
      if (sink.tails[t] == sink.heads[h]) ++matches;
    }
    CHECK_EQ(matches, 1);
  }
}

void testKerningAffectsMeasurement() {
  class KerningFont : public FakeFont {
   public:
    int16_t kerning(uint32_t, uint32_t, uint16_t, uint8_t) override { return -1; }
  };

  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));
  KerningFont kernFont;
  FakeFont plainFont;
  LayoutParams kerned = stickyParams(kernFont);
  LayoutParams plain = stickyParams(plainFont);

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
  CollectSink kernedSink(kerned, kernFont);
  CollectSink plainSink(plain, plainFont);
  uint32_t kernedPages = 0;
  uint32_t plainPages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, kerned,
                                                  opened.scratch, kernedSink, &kernedPages)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, plain,
                                                  opened.scratch, plainSink, &plainPages)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(kernedSink.geometryViolations, 0);
  // Tighter kerned text packs more per line, so fewer or equal pages.
  CHECK(kernedPages <= plainPages);
  CHECK(kernedSink.textLen >= plainSink.textLen - 8);  // same content either way
}

// Reader typography controls. characterSpacingPx widens every non-space glyph
// advance and wordSpacingPx widens the space glyph's own advance (the same
// term justification distributes its slack across). Both must change measured
// line width — and therefore pagination — not just the stored run geometry.
void testCharacterAndWordSpacing() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));
  FakeFont font;
  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
  CHECK(entry != nullptr);

  // Baseline, character-spaced, word-spaced, both — all over the same fixture.
  LayoutParams plain = stickyParams(font);
  LayoutParams charSpaced = stickyParams(font);
  charSpaced.characterSpacingPx = 3;
  LayoutParams wordSpaced = stickyParams(font);
  wordSpaced.wordSpacingPx = 40;
  LayoutParams bothSpaced = stickyParams(font);
  bothSpaced.characterSpacingPx = 3;
  bothSpaced.wordSpacingPx = 40;

  CollectSink plainSink(plain, font);
  CollectSink charSink(charSpaced, font);
  CollectSink wordSink(wordSpaced, font);
  CollectSink bothSink(bothSpaced, font);
  uint32_t plainPages = 0;
  uint32_t charPages = 0;
  uint32_t wordPages = 0;
  uint32_t bothPages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, plain,
                                                  opened.scratch, plainSink, &plainPages)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, charSpaced,
                                                  opened.scratch, charSink, &charPages)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, wordSpaced,
                                                  opened.scratch, wordSink, &wordPages)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, bothSpaced,
                                                  opened.scratch, bothSink, &bothPages)),
           static_cast<int>(BookStatus::Ok));

  CHECK_EQ(charSink.geometryViolations, 0);
  CHECK_EQ(wordSink.geometryViolations, 0);
  CHECK_EQ(bothSink.geometryViolations, 0);

  // Widening glyphs and gaps cannot fit more per line, so pagination is
  // monotonic: plain <= char, plain <= word, and both >= either alone.
  CHECK(charPages > plainPages);   // spacing must actually re-paginate
  CHECK(wordPages > plainPages);
  CHECK(bothPages >= charPages);
  CHECK(bothPages >= wordPages);
  // Same content: the opening text is identical, and each variant delivers at
  // least as many characters as the baseline (line breaks move, so only the
  // direction is meaningful — never an exact total).
  CHECK(std::strncmp(plainSink.text, charSink.text, 64) == 0);
  CHECK(std::strncmp(plainSink.text, wordSink.text, 64) == 0);
  CHECK(charSink.textLen > 0);
  CHECK(wordSink.textLen > 0);
  CHECK(bothSink.textLen > 0);
  CHECK(std::strstr(charSink.text, "quick brown fox") != nullptr);
  CHECK(std::strstr(wordSink.text, "quick brown fox") != nullptr);
  CHECK(std::strstr(bothSink.text, "quick brown fox") != nullptr);
}

// Widow/orphan control, observed through first-line indents: with
// p { text-indent: 1.5em } every paragraph-opening line starts at
// margin + 24 while continuation lines start at the margin. A paragraph
// split may leave neither a single opening line at a page bottom (orphan)
// nor a single continuation line at a page top (widow).
void testWidowOrphan() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  static uint8_t sheetBuf[24 * 1024];
  Arena sheetArena(sheetBuf, sizeof(sheetBuf));
  CssStylesheetBuilder builder;
  CHECK(builder.begin(sheetArena));
  const char css[] = "p { text-indent: 1.5em; margin-bottom: 0.2em }";
  builder.addText(css, sizeof(css) - 1);
  static CssStylesheet sheet;
  sheet = builder.finish();
  params.stylesheet = &sheet;

  struct LineSink : PageSink {
    struct Line {
      uint32_t page;
      int16_t x;
      uint16_t sizePx;
    };
    bool onPage(const Page& page) override {
      int16_t lastBaseline = -1;
      for (uint16_t r = 0; r < page.runCount; ++r) {
        if (page.runs[r].baselineY != lastBaseline && count < kMax) {
          lines[count++] = {page.pageIndex, page.runs[r].x, page.runs[r].sizePx};
          lastBaseline = page.runs[r].baselineY;
        }
      }
      return true;
    }
    enum : uint32_t { kMax = 4096 };
    Line lines[kMax];
    uint32_t count = 0;
  } ls;

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, ls, nullptr)),
           static_cast<int>(BookStatus::Ok));
  CHECK(ls.count > 100);

  // Walk body lines (sizePx == 16; the h1 is larger), grouping paragraphs by
  // indented first lines.
  const int16_t indentX = 24 + 24;  // margin + 1.5em
  int orphanViolations = 0;
  int widowViolations = 0;
  uint32_t paraStart = 0;
  bool inPara = false;
  for (uint32_t i = 0; i < ls.count; ++i) {
    if (ls.lines[i].sizePx != 16) continue;
    const bool opensParagraph = ls.lines[i].x == indentX;
    if (opensParagraph) {
      paraStart = i;
      inPara = true;
    } else if (inPara) {
      // Continuation line: a page break inside the paragraph must not leave
      // exactly one line on either side.
      if (ls.lines[i].page != ls.lines[i - 1].page) {
        uint32_t before = 0;
        for (uint32_t b = paraStart; b < i; ++b) {
          if (ls.lines[b].sizePx == 16) ++before;
        }
        if (before == 1) ++orphanViolations;
        uint32_t after = 1;
        for (uint32_t a = i + 1; a < ls.count && ls.lines[a].sizePx == 16 && ls.lines[a].x != indentX &&
                                 ls.lines[a].page == ls.lines[i].page;
             ++a) {
          ++after;
        }
        if (after == 1) ++widowViolations;
      }
    }
  }
  CHECK_EQ(orphanViolations, 0);
  CHECK_EQ(widowViolations, 0);
}

// --- Phase 5: CJK ---------------------------------------------------------------

// Fullwidth CJK advances, halfwidth Latin — the shape real CJK fonts have.
class CjkFakeFont : public FakeFont {
 public:
  int16_t advance(uint32_t codepoint, uint16_t sizePx, uint8_t styleFlags) override {
    if (codepoint >= 0x2E80) return static_cast<int16_t>(sizePx);
    return FakeFont::advance(codepoint, sizePx, styleFlags);
  }
};

// Image dimension pre-scan: an image-bearing chapter must peak at the
// text-chapter level plus the small probe table — never text + a second
// concurrent inflate stream (~47 KB), which was the old image-chapter peak.
void testImagePrescanMemory() {
  FakeFont font;
  LayoutParams params = stickyParams(font);
  const char* items[2] = {"OEBPS/text/ch2.xhtml", "OEBPS/text/ch5.xhtml"};
  size_t highWater[2] = {0, 0};

  for (int round = 0; round < 2; ++round) {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find(items[round]);
    CHECK(entry != nullptr);
    Arena layoutArena{scratchBuf, sizeof(scratchBuf)};  // fresh, isolated measurement
    CollectSink sink(params, font);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                    layoutArena, sink, nullptr)),
             static_cast<int>(BookStatus::Ok));
    highWater[round] = layoutArena.highWater();
  }

  std::printf("  image-chapter high water: text %zu B, image %zu B\n", highWater[0], highWater[1]);
  // Allowance covers the probed-image table (<= 6 KB at the LARGE tier) and
  // arena alignment noise; a regression to concurrent probe streams costs
  // ~47 KB and trips this.
  CHECK(highWater[1] <= highWater[0] + 16 * 1024);
}

void testCjk() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  CjkFakeFont font;
  LayoutParams params = stickyParams(font);
  // "-strict" selects strict kinsoku (UAX #14 CJ→NS): small kana and the
  // prolonged sound mark may not start lines either. Plain "ja" gives
  // normal kinsoku, where only closing punctuation is prohibited.
  params.language = "ja-strict";
  params.defaultAlign = TextAlign::Justify;

  struct LineSink : PageSink {
    bool onPage(const Page& page) override {
      int16_t lastY = -1;
      for (uint16_t r = 0; r < page.runCount; ++r) {
        const PageTextRun& run = page.runs[r];
        if (run.baselineY != lastY) {
          if (count < kMax) {
            firstCp[count] = decodeFirst(run.text);
            rightEdge[count] = 0;
            sizes[count] = run.sizePx;
            ++count;
          }
          lastY = run.baselineY;
        }
        if (count > 0) {
          int32_t width = 0;
          uint32_t i = 0;
          while (i < run.len) {
            const uint8_t b = static_cast<uint8_t>(run.text[i]);
            uint32_t cp = b;
            uint32_t extra = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : 0;
            if (extra == 1) cp = b & 0x1F;
            if (extra == 2) cp = b & 0x0F;
            if (extra == 3) cp = b & 0x07;
            for (uint32_t k = 0; k < extra; ++k) {
              cp = (cp << 6) | (static_cast<uint8_t>(run.text[i + 1 + k]) & 0x3F);
            }
            i += 1 + extra;
            width += cp >= 0x2E80 ? run.sizePx : run.sizePx / 2;
          }
          const int32_t edge = run.x + width;
          if (edge > rightEdge[count - 1]) rightEdge[count - 1] = edge;
        }
      }
      return true;
    }
    static uint32_t decodeFirst(const char* text) {
      const uint8_t b = static_cast<uint8_t>(text[0]);
      uint32_t cp = b;
      uint32_t extra = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : 0;
      if (extra == 1) cp = b & 0x1F;
      if (extra == 2) cp = b & 0x0F;
      if (extra == 3) cp = b & 0x07;
      for (uint32_t k = 0; k < extra; ++k) {
        cp = (cp << 6) | (static_cast<uint8_t>(text[1 + k]) & 0x3F);
      }
      return cp;
    }
    enum : uint32_t { kMax = 512 };
    uint32_t firstCp[kMax];
    int32_t rightEdge[kMax];
    uint16_t sizes[kMax];
    uint32_t count = 0;
  } ls;

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch6.xhtml");
  CHECK(entry != nullptr);
  uint32_t pages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, ls, &pages)),
           static_cast<int>(BookStatus::Ok));
  CHECK(pages >= 1);
  CHECK(ls.count > 6);  // three paragraphs of fullwidth text wrap plenty

  // Kinsoku: no line may start with a closing/prohibited character. These
  // arrive via libunibreak's UAX #14 classes (CL/NS) — this asserts the
  // engine actually honors them end to end.
  static const uint32_t kProhibited[] = {0x3002, 0x3001, 0x300D, 0x300F, 0xFF01, 0xFF1F,
                                         0x30FC, 0x3063, 0x3083, 0x3085, 0x3087};
  int kinsokuViolations = 0;
  for (uint32_t l = 0; l < ls.count; ++l) {
    for (uint32_t p : kProhibited) {
      if (ls.firstCp[l] == p) {
        ++kinsokuViolations;
        std::printf("  kinsoku violation: line %u starts with U+%04X\n", l, p);
      }
    }
  }
  CHECK_EQ(kinsokuViolations, 0);

  // Inter-character justification: body lines (16 px) that wrapped must end
  // exactly at the right margin even though CJK text has no spaces.
  const int32_t rightEdge = params.pageWidth - params.marginRight;
  int flushLines = 0;
  for (uint32_t l = 0; l + 1 < ls.count; ++l) {
    if (ls.sizes[l] == 16 && ls.rightEdge[l] == rightEdge) ++flushLines;
  }
  CHECK(flushLines >= 3);
}

// --- Phase 4b: images ---------------------------------------------------------

struct ImageCollectSink : PageSink {
  bool onPage(const Page& page) override {
    for (uint16_t m = 0; m < page.imageCount && count < 8; ++m) {
      images[count] = page.images[m];
      std::snprintf(hrefs[count], sizeof(hrefs[count]), "%s", page.images[m].href);
      images[count].href = hrefs[count];
      pageOf[count] = page.pageIndex;
      ++count;
    }
    for (uint16_t r = 0; r < page.runCount; ++r) {
      if (textLen + page.runs[r].len + 1 < sizeof(text)) {
        std::memcpy(text + textLen, page.runs[r].text, page.runs[r].len);
        textLen += page.runs[r].len;
        text[textLen] = '\0';
      }
    }
    return true;
  }
  PageImage images[8];
  char hrefs[8][256];
  uint32_t pageOf[8];
  uint32_t count = 0;
  char text[16 * 1024];
  uint32_t textLen = 0;
};

struct GrayCapture {
  uint8_t pixels[800 * 480];
  uint16_t width = 0;
  uint16_t rows = 0;
  static bool onRow(void* user, uint16_t y, const uint8_t* gray, uint16_t width) {
    GrayCapture* self = static_cast<GrayCapture*>(user);
    self->width = width;
    if (y + 1u > self->rows) self->rows = y + 1u;
    if (static_cast<uint32_t>(y) * width + width <= sizeof(self->pixels)) {
      std::memcpy(self->pixels + static_cast<uint32_t>(y) * width, gray, width);
    }
    return true;
  }
};

void testImages() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  ImageCollectSink sink;
  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch5.xhtml");
  CHECK(entry != nullptr);
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, nullptr)),
           static_cast<int>(BookStatus::Ok));

  // Four placed images (PNG + JPEG + GIF + BMP); the missing file is still
  // skipped without failing, regardless of its (probeable) extension.
  CHECK_EQ(sink.count, 4u);
  CHECK(std::strstr(sink.text, "Text before the picture.") != nullptr);
  CHECK(std::strstr(sink.text, "Text at the end.") != nullptr);
  if (sink.count < 2) return;  // CHECK doesn't abort — don't walk off the array

  // GIF and BMP now probe to real dimensions, so both reserve layout space.

  // 64x48 fits without scaling; centered in the 752 px content box.
  const PageImage& png = sink.images[0];
  CHECK(std::strcmp(png.href, "OEBPS/images/pattern.png") == 0);
  CHECK_EQ(png.width, 64);
  CHECK_EQ(png.height, 48);
  CHECK_EQ(png.x, 24 + (752 - 64) / 2);

  // Render the PNG at its natural size and verify known pixels: left half is
  // a gradient (0 at x=0), right half black top / white bottom.
  {
    const size_t marked = opened.scratch.mark();
    static GrayCapture cap;
    CHECK_EQ(static_cast<int>(ImageRenderer::render(opened.source, opened.book.zip(), png, opened.scratch,
                                                    GrayCapture::onRow, &cap)),
             static_cast<int>(BookStatus::Ok));
    CHECK_EQ(cap.width, 64);
    CHECK_EQ(cap.rows, 48);
    CHECK_EQ(cap.pixels[0], 0);             // gradient start
    CHECK(cap.pixels[31] > 240);            // gradient end
    CHECK(cap.pixels[10 * 64 + 48] < 16);   // right half, top: black
    CHECK(cap.pixels[40 * 64 + 48] > 240);  // right half, bottom: white
    opened.scratch.release(marked);
  }

  // Render scaled to half size — dimensions and pattern still hold.
  {
    PageImage half = png;
    half.width = 32;
    half.height = 24;
    const size_t marked = opened.scratch.mark();
    static GrayCapture cap;
    cap = GrayCapture{};
    CHECK_EQ(static_cast<int>(ImageRenderer::render(opened.source, opened.book.zip(), half, opened.scratch,
                                                    GrayCapture::onRow, &cap)),
             static_cast<int>(BookStatus::Ok));
    CHECK_EQ(cap.width, 32);
    CHECK_EQ(cap.rows, 24);
    CHECK(cap.pixels[5 * 32 + 24] < 16);    // top right: black
    CHECK(cap.pixels[20 * 32 + 24] > 240);  // bottom right: white
    opened.scratch.release(marked);
  }

  // JPEG render (sips-converted twin of the pattern): lossy, so tolerances.
  const PageImage& jpg = sink.images[1];
  if (std::strstr(jpg.href, ".jpg") != nullptr && jpg.width == 64) {
    const size_t marked = opened.scratch.mark();
    static GrayCapture cap;
    cap = GrayCapture{};
    const BookStatus st =
        ImageRenderer::render(opened.source, opened.book.zip(), jpg, opened.scratch, GrayCapture::onRow, &cap);
    if (st == BookStatus::Ok) {  // skipped when no JPEG converter existed
      CHECK_EQ(cap.rows, 48);
      CHECK(cap.pixels[10 * 64 + 48] < 60);
      CHECK(cap.pixels[40 * 64 + 48] > 200);
    }
    opened.scratch.release(marked);
  }

  // GIF and BMP probe to real dimensions now — reserved, not skipped.
  const PageImage* gif = nullptr;
  const PageImage* bmp = nullptr;
  for (uint32_t i = 2; i < sink.count; ++i) {
    if (std::strstr(sink.images[i].href, ".gif") != nullptr) gif = &sink.images[i];
    if (std::strstr(sink.images[i].href, ".bmp") != nullptr) bmp = &sink.images[i];
  }
  CHECK(gif != nullptr);
  if (gif != nullptr) {
    CHECK_EQ(gif->width, 64);
    CHECK_EQ(gif->height, 48);
  }
  CHECK(bmp != nullptr);
  if (bmp != nullptr) {
    CHECK_EQ(bmp->width, 64);
    CHECK_EQ(bmp->height, 48);
  }
  // The SDK does not decode GIF/BMP: render reports Unsupported and no rows
  // are emitted; painting them is the host app's job.
  if (gif != nullptr && bmp != nullptr) {
    static GrayCapture noRows;
    const int pngStatus = static_cast<int>(ImageRenderer::render(
        opened.source, opened.book.zip(), *gif, opened.scratch, GrayCapture::onRow, &noRows));
    CHECK_EQ(pngStatus, static_cast<int>(BookStatus::Unsupported));
    const int bmpStatus = static_cast<int>(ImageRenderer::render(
        opened.source, opened.book.zip(), *bmp, opened.scratch, GrayCapture::onRow, &noRows));
    CHECK_EQ(bmpStatus, static_cast<int>(BookStatus::Unsupported));
  }

  // Dither helper: solid black and solid white rows.
  {
    uint8_t gray[16];
    uint8_t bits[2];
    std::memset(gray, 0, sizeof(gray));
    ditherRowOrdered(gray, 16, 0, bits);
    CHECK_EQ(bits[0], 0xFF);
    CHECK_EQ(bits[1], 0xFF);
    std::memset(gray, 255, sizeof(gray));
    ditherRowOrdered(gray, 16, 0, bits);
    CHECK_EQ(bits[0], 0x00);
    CHECK_EQ(bits[1], 0x00);
  }
}

void testPlainText() {
  // Write a .txt fixture: three paragraphs, single newlines inside one.
  char path[1024];
  std::snprintf(path, sizeof(path), "%s/sample.txt", fixturesDir);
  FILE* f = std::fopen(path, "wb");
  CHECK(f != nullptr);
  std::fputs(
      "\xEF\xBB\xBF"
      "First paragraph starts the file\nand continues on a new line.\n\n"
      "Second paragraph after a blank line.\r\n\r\n"
      "Third one ends without a newline.",
      f);
  std::fclose(f);

  HostFileSource source;
  CHECK(source.open(path));
  FakeFont font;
  LayoutParams params = stickyParams(font);
  CollectSink sink(params, font);
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  uint32_t pages = 0;
  uint32_t totalChars = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layoutPlainText(source, params, scratch, sink, &pages, &totalChars)),
           static_cast<int>(BookStatus::Ok));
  CHECK(pages >= 1);
  CHECK(totalChars > 100);
  CHECK_EQ(sink.geometryViolations, 0);
  // Single newline flowed as a space; blank lines split paragraphs.
  CHECK(std::strstr(sink.text, "the file and continues") != nullptr);
  CHECK(std::strstr(sink.text, "Second paragraph") != nullptr);
  CHECK(std::strstr(sink.text, "Third one ends") != nullptr);
  CHECK(std::strstr(sink.text, "\xEF\xBB\xBF") == nullptr);  // BOM skipped
  CHECK_EQ(scratch.used(), 0u);
}

void testProbeGifBmp() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  struct Case {
    const char* href;
    ImageInfo::Kind kind;
    uint16_t w;
    uint16_t h;
  };
  const Case cases[] = {
      {"OEBPS/images/pattern.gif", ImageInfo::Kind::Gif, 64, 48},
      {"OEBPS/images/pattern.bmp", ImageInfo::Kind::Bmp, 64, 48},
      // Top-down BMP: height field negative — dims are the absolute value.
      {"OEBPS/images/pattern_tdb.bmp", ImageInfo::Kind::Bmp, 64, 48},
      // Top-down BMP with height INT32_MIN: outside the +/-0xFFFF bound,
      // probed as Unknown (negating INT32_MIN would be signed-overflow UB).
      {"OEBPS/images/pattern_tdb_min.bmp", ImageInfo::Kind::Unknown, 0, 0},
      // OS/2 BITMAPCOREHEADER: 12-byte DIB, LE16 dims at offsets 18/20.
      {"OEBPS/images/pattern_core.bmp", ImageInfo::Kind::Bmp, 24, 18},
  };
  for (const Case& c : cases) {
    const ZipEntry* entry = opened.book.zip().find(c.href);
    CHECK(entry != nullptr);
    if (entry == nullptr) continue;
    ImageInfo info;
    CHECK_EQ(static_cast<int>(probeImage(opened.source, *entry, opened.scratch, &info)),
             static_cast<int>(BookStatus::Ok));
    CHECK_EQ(static_cast<int>(info.kind), static_cast<int>(c.kind));
    CHECK_EQ(info.width, c.w);
    CHECK_EQ(info.height, c.h);
  }

  // Non-image data probes to Unknown (skip, not failure): the ch5 page body.
  const ZipEntry* notImage = opened.book.zip().find("OEBPS/text/ch5.xhtml");
  CHECK(notImage != nullptr);
  if (notImage != nullptr) {
    ImageInfo info;
    CHECK_EQ(static_cast<int>(probeImage(opened.source, *notImage, opened.scratch, &info)),
             static_cast<int>(BookStatus::Ok));
    CHECK_EQ(static_cast<int>(info.kind), static_cast<int>(ImageInfo::Kind::Unknown));
  }
  CHECK_EQ(opened.scratch.used(), 0u);
}

// Progressive JPEG (SOF2): the JPEGDEC DC-fallback path decodes the first
// scan (block averages = a correct 1/8-scale image) and bilinear-resamples to
// the placement box. Coarse, never blank.
// DC-only path decodes the first scan (block averages = a correct 1/8-scale
// image) and bilinear-resamples to the placement box. Coarse, never blank.
void testProgressiveJpeg() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));
  const ZipEntry* entry = opened.book.zip().find("OEBPS/images/pattern_prog.jpg");
  if (entry == nullptr) {
    std::printf("  (progressive JPEG fixture absent — PIL not installed; skipped)\n");
    return;
  }
  ImageInfo info;
  CHECK_EQ(static_cast<int>(probeImage(opened.source, *entry, opened.scratch, &info)),
           static_cast<int>(BookStatus::Ok));
  CHECK(info.progressive);
  CHECK_EQ(info.width, 64);
  CHECK_EQ(info.height, 48);

  PageImage img{};
  img.href = "OEBPS/images/pattern_prog.jpg";
  img.width = 64;
  img.height = 48;
  static GrayCapture cap;
  cap = GrayCapture{};
  const size_t marked = opened.scratch.mark();
  CHECK_EQ(static_cast<int>(
               ImageRenderer::render(opened.source, opened.book.zip(), img, opened.scratch, GrayCapture::onRow, &cap)),
           static_cast<int>(BookStatus::Ok));
  opened.scratch.release(marked);
  CHECK_EQ(cap.width, 64);
  CHECK_EQ(cap.rows, 48);
  // Tonal checks with DC-sized tolerance: right half is black-top/white-
  // bottom, left half a rising gradient. run.sh generates this fixture with
  // whatever Pillow is installed; Pillow 13.0.0's progressive JPEG gives the
  // DC-only decoder a bottom-right block average of ~106 (older Pillow gave
  // >160). Pin the tonal ordering, not the absolute white point, so a blank
  // or inverted decode still fails on every fixture version.
  CHECK(cap.pixels[10 * 64 + 52] < 100);
  CHECK(cap.pixels[40 * 64 + 52] > cap.pixels[10 * 64 + 52] + 64);
  CHECK(cap.pixels[24 * 64 + 4] < cap.pixels[24 * 64 + 27]);
}

// Baseline JPEG pre-scale: the fidelity 1.5x rule picks the widest band
// (srcW * kBandRows); when a caller arena cannot hold it, the renderer must
// step to a smaller power-of-two decode that still covers the placement
// instead of losing the page to OutOfMemory (review 2026-11-11).
void testJpegScaleArenaRetry() {
  OpenedBook opened;
  // stored512.epub: every entry STORED, so the render needs no 32 KB
  // inflate window and a tiny scratch arena is meaningful.
  CHECK(opened.open("stored512.epub"));
  const ZipEntry* entry = opened.book.zip().find("OEBPS/images/pattern_512.jpg");
  if (entry == nullptr) {
    std::printf("  (512px JPEG fixture absent — no converter; skipped)\n");
    return;
  }
  ImageInfo info;
  CHECK_EQ(static_cast<int>(probeImage(opened.source, *entry, opened.scratch, &info)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(static_cast<int>(info.kind), static_cast<int>(ImageInfo::Kind::Jpeg));
  CHECK(!info.progressive);
  CHECK_EQ(info.width, 512);
  CHECK_EQ(info.height, 512);

  struct DimsCapture {
    uint16_t w = 0, h = 0;
    bool reduced = false;
    static bool onDims(void* user, uint16_t srcW, uint16_t srcH, bool scaleReduced) {
      static_cast<DimsCapture*>(user)->w = srcW;
      static_cast<DimsCapture*>(user)->h = srcH;
      static_cast<DimsCapture*>(user)->reduced = scaleReduced;
      return true;
    }
  } dims;
  static GrayCapture cap;

  // Roomy arena: the fidelity pick survives — 512x512 into 128x128 keeps
  // scale 1 (256x256 decode; halving again would drop the 1.5x margin).
  {
    cap = GrayCapture{};
    dims = DimsCapture{};
    const size_t marked = opened.scratch.mark();
    CHECK_EQ(static_cast<int>(ImageRenderer::renderSourceRows(
                 opened.source, opened.book.zip(), "OEBPS/images/pattern_512.jpg", 128, 128,
                 opened.scratch, DimsCapture::onDims, &dims, GrayCapture::onRow, &cap)),
             static_cast<int>(BookStatus::Ok));
    opened.scratch.release(marked);
    CHECK_EQ(dims.w, 256);
    CHECK_EQ(dims.h, 256);
    CHECK(!dims.reduced);  // the preferred pick must not report a reduction
    CHECK_EQ(cap.width, 256);
    CHECK_EQ(cap.rows, 256);  // the scale-1 decode emits 256 rows
  }

  // Tight arena: the JPEGDEC decoder itself lives on the heap, so the caller
  // arena holds only the decode band (srcW*16) plus scaler state (dstW*7).
  // 4 KiB fits the scale-2 band (128*16 = 2 KiB) but not the scale-0 band
  // (512*16 = 8 KiB) nor the scale-1 band (256*16 = 4 KiB), so the render
  // steps to scale 2 and still renders. Pre-JPEGDEC (TJpgDec) this returned
  // OutOfMemory.
  static uint8_t tinyBuf[4 * 1024];
  {
    Arena tiny(tinyBuf, sizeof(tinyBuf));
    cap = GrayCapture{};
    dims = DimsCapture{};
    CHECK_EQ(static_cast<int>(ImageRenderer::renderSourceRows(
                 opened.source, opened.book.zip(), "OEBPS/images/pattern_512.jpg", 128, 128,
                 tiny, DimsCapture::onDims, &dims, GrayCapture::onRow, &cap)),
             static_cast<int>(BookStatus::Ok));
    CHECK_EQ(dims.w, 128);
    CHECK_EQ(dims.h, 128);
    CHECK(dims.reduced);  // the arena-driven step-down must be reported
    CHECK_EQ(cap.width, 128);
    CHECK_EQ(cap.rows, 128);  // the retried scale-2 decode emits 128 rows
    CHECK(tiny.highWater() <= sizeof(tinyBuf));
  }
}

// Front-end parity: the committed real-fixture JPEG pages decode through the
// JPEGDEC front end at full resolution with top→bottom row order, and the
// sampled luma matches the TJpgDec-era reference probe (captured before the
// swap on the same fixtures). One documented delta: JPEGDEC 1.8.5 renders
// 00006's row-274 last sample column 249 vs the reference's 254 — a
// near-white paper pixel one IDCT rounding step apart; every other sampled
// byte is identical. dstW/dstH = source dims pins the full-res decode
// (scale 0; progressive 00004 goes through the full-fidelity ProgressiveJpeg
// path, never the 1/8 DC thumbnail).
namespace jpegfix {
struct Expect {
  const char* href;
  uint16_t w;
  uint16_t h;
  bool progressive;
  // Sampled luma at columns {0,1,3,7,15,31,63,127}, rows {0,137,274,411,511}.
  uint8_t sample[5][8];
};
const Expect kExpect[3] = {
    {"OEBPS/images/00004.jpeg", 577, 1400, true,
     {{130, 126, 133, 135, 129, 144, 130, 121},
      {123, 124, 126, 127, 123, 133, 130, 124},
      {172, 171, 164, 158, 150, 151, 150, 172},
      {184, 184, 183, 186, 187, 191, 144, 55},
      {180, 180, 172, 178, 128, 172, 150, 224}}},
    {"OEBPS/images/00005.jpeg", 934, 1400, false,
     {{168, 168, 168, 168, 174, 170, 172, 178},
      {182, 182, 182, 182, 178, 179, 184, 208},
      {196, 196, 196, 196, 196, 205, 217, 254},
      {225, 225, 225, 225, 225, 231, 243, 223},
      {230, 230, 230, 230, 235, 244, 248, 201}}},
    {"OEBPS/images/00006.jpeg", 965, 1400, false,
     {{254, 254, 254, 254, 254, 254, 254, 254},
      {254, 254, 254, 254, 254, 254, 254, 254},
      {254, 254, 254, 254, 254, 254, 254, 249},
      {254, 254, 254, 254, 254, 254, 254, 254},
      {254, 254, 254, 254, 254, 254, 254, 254}}},
};
const uint32_t kSampleY[5] = {0, 137, 274, 411, 511};
const uint32_t kSampleX[8] = {0, 1, 3, 7, 15, 31, 63, 127};

struct Cap {
  uint32_t rows = 0;
  uint16_t prevY = 0;
  bool firstRow = true;
  bool ordered = true;
  uint8_t sample[5][8] = {};
  static bool onDims(void* user, uint16_t w, uint16_t h, bool reduced) {
    auto* self = static_cast<Cap*>(user);
    self->rows = 0;  // dims callback precedes the first row
    self->dimsW = w;
    self->dimsH = h;
    self->reduced = reduced;
    return true;
  }
  uint16_t dimsW = 0;
  uint16_t dimsH = 0;
  bool reduced = false;
  static bool onRow(void* user, uint16_t y, const uint8_t* gray, uint16_t width) {
    auto* self = static_cast<Cap*>(user);
    if (!self->firstRow && y != self->prevY + 1) self->ordered = false;
    self->firstRow = false;
    self->prevY = y;
    self->rows++;
    for (int r = 0; r < 5; ++r) {
      if (kSampleY[r] != y) continue;
      for (int c = 0; c < 8; ++c) {
        self->sample[r][c] = kSampleX[c] < width ? gray[kSampleX[c]] : gray[width - 1];
      }
    }
    return true;
  }
};
}  // namespace jpegfix

void testJpegFixtureParity() {
  static HostFileSource source;
  if (!source.open(fixture("images.epub"))) {
    std::printf("  (fixture JPEG pages absent — skipped)\n");
    return;
  }
  static uint8_t parityScratchBuf[512 * 1024];
  Arena scratch{parityScratchBuf, sizeof(parityScratchBuf)};
  const size_t marked = scratch.mark();
  ZipCatalog zip;
  CHECK_EQ(static_cast<int>(zip.open(source, scratch)), static_cast<int>(BookStatus::Ok));
  for (const auto& expect : jpegfix::kExpect) {
    const ZipEntry* entry = zip.find(expect.href);
    CHECK(entry != nullptr);
    if (entry == nullptr) continue;
    ImageInfo info;
    CHECK_EQ(static_cast<int>(probeImage(source, *entry, scratch, &info)),
             static_cast<int>(BookStatus::Ok));
    CHECK_EQ(static_cast<int>(info.kind), static_cast<int>(ImageInfo::Kind::Jpeg));
    CHECK_EQ(info.progressive, expect.progressive);
    CHECK_EQ(info.width, expect.w);
    CHECK_EQ(info.height, expect.h);
    jpegfix::Cap cap;
    CHECK_EQ(static_cast<int>(ImageRenderer::renderSourceRows(
                 source, zip, expect.href, expect.w, expect.h, scratch, jpegfix::Cap::onDims, &cap,
                 jpegfix::Cap::onRow, &cap)),
             static_cast<int>(BookStatus::Ok));
    CHECK(!cap.reduced);  // full-res decode, never the 1/8 DC thumbnail
    CHECK_EQ(cap.dimsW, expect.w);
    CHECK_EQ(cap.dimsH, expect.h);
    CHECK_EQ(cap.rows, expect.h);
    CHECK(cap.ordered);  // strict top→bottom row order
    for (int r = 0; r < 5; ++r) {
      for (int c = 0; c < 8; ++c) {
        CHECK_EQ(static_cast<int>(cap.sample[r][c]), static_cast<int>(expect.sample[r][c]));
      }
    }
  }
  scratch.release(marked);
}

// Wide progressive JPEG (8208x16): at the DC fallback's 1/8 scale JPEGDEC's
// 1000-MCU draw cap splits every block row across two horizontal tiles
// (x=0 w=1000, x=1000 w=26). The renderer must assemble the full 1026-wide
// row before resampling — feeding each tile as a full row corrupts rows and
// reads past the tile buffer. The oracle decodes the same entry with raw
// JPEGDEC and assembles the tiles manually; the renderer's output at a 1:1
// placement (identity resample) must match it byte for byte.
void testProgJpegWideTiles() {
  static HostFileSource source;
  if (!source.open(fixture("images.epub"))) {
    std::printf("  (fixture JPEG pages absent — skipped)\n");
    return;
  }
  static uint8_t wideScratchBuf[512 * 1024];
  Arena scratch{wideScratchBuf, sizeof(wideScratchBuf)};
  const size_t marked = scratch.mark();
  ZipCatalog zip;
  CHECK_EQ(static_cast<int>(zip.open(source, scratch)), static_cast<int>(BookStatus::Ok));
  const ZipEntry* entry = zip.find("OEBPS/images/wide_prog.jpeg");
  CHECK(entry != nullptr);
  if (entry == nullptr) return;
  ImageInfo info;
  CHECK_EQ(static_cast<int>(probeImage(source, *entry, scratch, &info)), static_cast<int>(BookStatus::Ok));
  CHECK(info.progressive);
  CHECK_EQ(info.width, 8208);
  CHECK_EQ(info.height, 16);

  // Oracle: raw JPEGDEC over the entry bytes; record each draw's (x, y,
  // width, rows) and place every row fragment at its true offset.
  static uint8_t jpegBytes[64 * 1024];
  static uint8_t grid[2][1026];
  struct TileSink {
    uint32_t draws = 0;
    static int onDraw(JPEGDRAW* p) {
      auto* self = static_cast<TileSink*>(p->pUser);
      ++self->draws;
      const uint8_t* src = reinterpret_cast<const uint8_t*>(p->pPixels);
      const uint16_t stride = static_cast<uint16_t>(p->iWidth);
      for (int r = 0; r < p->iHeight; ++r) {
        std::memcpy(grid[p->y + r] + p->x, src + static_cast<size_t>(r) * stride,
                    static_cast<size_t>(p->iWidthUsed));
      }
      return 1;
    }
  } sink;
  {
    ZipEntryReader reader;
    CHECK_EQ(static_cast<int>(reader.open(source, *entry, scratch)), static_cast<int>(BookStatus::Ok));
    int32_t got = 0;
    while ((got = reader.read(jpegBytes, sizeof(jpegBytes))) > 0) {
    }
    CHECK(got == 0);  // clean end of stream
  }
  JPEGDEC raw;
  CHECK_EQ(raw.openRAM(jpegBytes, sizeof(jpegBytes), TileSink::onDraw), 1);
  raw.setPixelType(EIGHT_BIT_GRAYSCALE);
  raw.setUserPointer(&sink);
  CHECK_EQ(raw.decode(0, 0, JPEG_SCALE_EIGHTH), 1);
  // Two tiles per row is what makes the fixture a tile-assembly test.
  CHECK_EQ(sink.draws, 4u);

  // The renderer at a 1:1 placement resamples identically, so its rows must
  // equal the assembled grid exactly.
  PageImage img{};
  img.href = "OEBPS/images/wide_prog.jpeg";
  img.width = 1026;
  img.height = 2;
  static GrayCapture cap;
  cap = GrayCapture{};
  CHECK_EQ(static_cast<int>(ImageRenderer::render(source, zip, img, scratch, GrayCapture::onRow, &cap)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(cap.width, 1026);
  CHECK_EQ(cap.rows, 2);
  for (int y = 0; y < 2; ++y) {
    CHECK_EQ(std::memcmp(cap.pixels + y * 1026, grid[y], 1026), 0);
  }
  scratch.release(marked);
}

// Malformed JPEG header (SOF length never delivered): jpegDecOpen returns
// null on header rejection, and the callers must surface ParseError — not
// OutOfMemory, which callers retry against.
void testJpegParseErrorStatus() {
  OpenedBook opened;
  CHECK(opened.open("images.epub"));
  const ZipEntry* entry = opened.book.zip().find("OEBPS/images/broken.jpg");
  CHECK(entry != nullptr);
  if (entry == nullptr) return;
  ImageInfo info;
  CHECK_EQ(static_cast<int>(probeImage(opened.source, *entry, opened.scratch, &info)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(static_cast<int>(info.kind), static_cast<int>(ImageInfo::Kind::Jpeg));
  CHECK(info.progressive);  // the fixture is a truncated progressive SOF

  PageImage img{};
  img.href = "OEBPS/images/broken.jpg";
  img.width = 32;
  img.height = 16;
  static GrayCapture noRows;
  noRows = GrayCapture{};
  const BookStatus st =
      ImageRenderer::render(opened.source, opened.book.zip(), img, opened.scratch, GrayCapture::onRow, &noRows);
  CHECK_EQ(static_cast<int>(st), static_cast<int>(BookStatus::ParseError));
  CHECK_EQ(noRows.rows, 0);
}

// Odd-dimension baseline JPEG at forced HALF/QUARTER/EIGHTH pre-scales:
// JPEGDEC 1.8.5 trims the last MCU row/column against the CEIL scaled dims
// (jpeg.inl iCurW/iCurH = (dim + (1<<shift) - 1) >> shift), so delivery is
// exactly the renderer's srcW/srcH. Pinned so a future repin that changes
// the rounding fails here instead of feeding a stale/unwritten band row.
void testJpegOddDimScalePins() {
  OpenedBook opened;
  CHECK(opened.open("images.epub"));
  const ZipEntry* entry = opened.book.zip().find("OEBPS/images/odd_dim.jpeg");
  CHECK(entry != nullptr);
  if (entry == nullptr) return;
  ImageInfo info;
  CHECK_EQ(static_cast<int>(probeImage(opened.source, *entry, opened.scratch, &info)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(static_cast<int>(info.kind), static_cast<int>(ImageInfo::Kind::Jpeg));
  CHECK(!info.progressive);
  CHECK_EQ(info.width, 511);
  CHECK_EQ(info.height, 397);

  struct DimsCapture {
    uint16_t w = 0, h = 0;
    static bool onDims(void* user, uint16_t srcW, uint16_t srcH, bool) {
      static_cast<DimsCapture*>(user)->w = srcW;
      static_cast<DimsCapture*>(user)->h = srcH;
      return true;
    }
  } dims;
  static GrayCapture cap;

  // 128x128 placement -> HALF: srcW/srcH = (511+1)>>1 x (397+1)>>1 = 256x199.
  {
    cap = GrayCapture{};
    dims = DimsCapture{};
    const size_t marked = opened.scratch.mark();
    CHECK_EQ(static_cast<int>(ImageRenderer::renderSourceRows(
                 opened.source, opened.book.zip(), "OEBPS/images/odd_dim.jpeg", 128, 128,
                 opened.scratch, DimsCapture::onDims, &dims, GrayCapture::onRow, &cap)),
             static_cast<int>(BookStatus::Ok));
    opened.scratch.release(marked);
    CHECK_EQ(dims.w, 256);
    CHECK_EQ(dims.h, 199);
    CHECK_EQ(cap.width, 256);
    CHECK_EQ(cap.rows, 199);  // ceil(397/2), floor would be 198
    // Diagonal gradient: the last delivered row must be real content, not a
    // stale band slot from 16 rows up.
    CHECK(cap.pixels[198 * 256] > cap.pixels[0]);
  }
  // 64x64 placement -> QUARTER: 128x100 (ceil(397/4), floor 99).
  {
    cap = GrayCapture{};
    dims = DimsCapture{};
    const size_t marked = opened.scratch.mark();
    CHECK_EQ(static_cast<int>(ImageRenderer::renderSourceRows(
                 opened.source, opened.book.zip(), "OEBPS/images/odd_dim.jpeg", 64, 64,
                 opened.scratch, DimsCapture::onDims, &dims, GrayCapture::onRow, &cap)),
             static_cast<int>(BookStatus::Ok));
    opened.scratch.release(marked);
    CHECK_EQ(dims.w, 128);
    CHECK_EQ(dims.h, 100);
    CHECK_EQ(cap.rows, 100);
  }
  // 32x32 placement -> EIGHTH: 64x50 (ceil(397/8), floor 49).
  {
    cap = GrayCapture{};
    dims = DimsCapture{};
    const size_t marked = opened.scratch.mark();
    CHECK_EQ(static_cast<int>(ImageRenderer::renderSourceRows(
                 opened.source, opened.book.zip(), "OEBPS/images/odd_dim.jpeg", 32, 32,
                 opened.scratch, DimsCapture::onDims, &dims, GrayCapture::onRow, &cap)),
             static_cast<int>(BookStatus::Ok));
    opened.scratch.release(marked);
    CHECK_EQ(dims.w, 64);
    CHECK_EQ(dims.h, 50);
    CHECK_EQ(cap.rows, 50);
  }
}

// Hebrew fixture chapter (ch7): RTL paragraphs with an embedded Latin word,
// a number, and mirrored parentheses, plus one all-Latin paragraph. Runs are
// stored in VISUAL order (UAX #9 L2 down to the character), so a plain
// left-to-right glyph blit renders correct RTL text.
void testBidi() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);  // defaultAlign Left -> mirrored to Right

  struct RunSink : PageSink {
    bool onPage(const Page& page) override {
      for (uint16_t r = 0; r < page.runCount && count < kMax; ++r) {
        const PageTextRun& run = page.runs[r];
        runs[count].x = run.x;
        runs[count].y = run.baselineY;
        runs[count].cps = 0;
        uint32_t i = 0;
        while (i < run.len) {
          const uint8_t b = static_cast<uint8_t>(run.text[i]);
          i += 1 + (b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : 0);
          ++runs[count].cps;
        }
        const uint32_t n =
            run.len < sizeof(runs[count].text) - 1 ? run.len : static_cast<uint32_t>(sizeof(runs[count].text) - 1);
        std::memcpy(runs[count].text, run.text, n);
        runs[count].text[n] = '\0';
        ++count;
      }
      return true;
    }
    struct Rec {
      int16_t x;
      int16_t y;
      uint32_t cps;
      char text[192];
    };
    enum : uint32_t { kMax = 256 };
    Rec runs[kMax];
    uint32_t count = 0;
  } rs;

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch7.xhtml");
  CHECK(entry != nullptr);
  uint32_t pages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, rs, &pages)),
           static_cast<int>(BookStatus::Ok));
  CHECK(pages >= 1);
  CHECK(rs.count > 3);

  // Helper lambdas over collected runs.
  auto findRun = [&](const char* needle) -> const RunSink::Rec* {
    for (uint32_t i = 0; i < rs.count; ++i) {
      if (std::strstr(rs.runs[i].text, needle) != nullptr) return &rs.runs[i];
    }
    return nullptr;
  };

  // 1. Character reversal: logical "המחשב" must be stored as visual "בשחמה";
  //    the logical byte order must not appear anywhere.
  const char* logicalWord = "\xD7\x94\xD7\x9E\xD7\x97\xD7\xA9\xD7\x91";  // המחשב
  const char* visualWord = "\xD7\x91\xD7\xA9\xD7\x97\xD7\x9E\xD7\x94";   // בשחמה
  CHECK(findRun(visualWord) != nullptr);
  CHECK(findRun(logicalWord) == nullptr);
  // Same for the opening word of the first paragraph: בראשית -> תישארב.
  CHECK(findRun("\xD7\xAA\xD7\x99\xD7\xA9\xD7\x90\xD7\xA8\xD7\x91") != nullptr);

  // 2. Embedded Latin keeps LTR order, and numbers stay "25", not "52".
  const RunSink::Rec* latin = findRun("Linux");
  CHECK(latin != nullptr);
  CHECK(findRun("xuniL") == nullptr);
  CHECK(findRun("25") != nullptr);
  CHECK(findRun("52") == nullptr);

  // 3. Visual order on the mixed line: the paragraph's first logical word
  //    (המחשב, visual בשחמה) sits at the RIGHT of the line; the embedded
  //    Latin run sits further left.
  const RunSink::Rec* firstWord = findRun(visualWord);
  CHECK(firstWord != nullptr);
  if (latin != nullptr && firstWord != nullptr) {
    CHECK_EQ(latin->y, firstWord->y);  // same line (the paragraph fits one line)
    CHECK(latin->x < firstWord->x);
  }

  // 4. Mirrored + reversed parentheses: logical "(בערך)" must be stored as
  //    visual "(ךרעב)" — same-direction parens after L4 mirroring + L2 order.
  CHECK(findRun("(\xD7\x9A\xD7\xA8\xD7\xA2\xD7\x91)") != nullptr);

  // 5. RTL alignment mirroring: with Left alignment requested, RTL lines end
  //    flush at the right margin. FakeFont advances are sizePx/2 = 8 px, so
  //    the rightmost run's end lands exactly on pageWidth - marginRight.
  if (firstWord != nullptr) {
    int32_t lineEnd = 0;
    for (uint32_t i = 0; i < rs.count; ++i) {
      if (rs.runs[i].y != firstWord->y) continue;
      const int32_t end = rs.runs[i].x + static_cast<int32_t>(rs.runs[i].cps) * 8;
      if (end > lineEnd) lineEnd = end;
    }
    CHECK_EQ(lineEnd, params.pageWidth - params.marginRight);
  }

  // 6. The all-Latin paragraph in the same chapter keeps LTR order and left
  //    alignment.
  const RunSink::Rec* ltr = findRun("Latin paragraph inside");
  CHECK(ltr != nullptr);
  if (ltr != nullptr) CHECK_EQ(ltr->x, params.marginLeft);
}

// Arabic fixture chapter (ch8): joining forms resolve per Unicode ch. 9 and
// bake into run text as Presentation Forms codepoints, already in visual
// order. Expected sequences are hand-derived from the joining rules:
// dual-joining letters take initial/medial/final by actual connection,
// right-joining letters (alef, dal, reh...) never join forward, transparent
// marks (harakat) are skipped for context, and lam+alef fuses (U+FEFB/FEFC).
void testArabicShaping() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  CollectSink sink(params, font);

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch8.xhtml");
  CHECK(entry != nullptr);
  uint32_t pages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, &pages)),
           static_cast<int>(BookStatus::Ok));
  CHECK(pages >= 1);
  CHECK_EQ(sink.geometryViolations, 0);

  // كتب (kaf teh beh, all dual): initial FEDB, medial FE98, final FE90 —
  // stored visually reversed.
  CHECK(std::strstr(sink.text, "\xEF\xBA\x90\xEF\xBA\x98\xEF\xBB\x9B") != nullptr);
  // مدرسة exercises right-joining mid-word: meem-initial FEE3, dal-final
  // FEAA, reh-ISOLATED FEAD (dal never joins forward), seen-initial FEB3,
  // teh-marbuta-final FE94.
  CHECK(std::strstr(sink.text, "\xEF\xBA\x94\xEF\xBA\xB3\xEF\xBA\xAD\xEF\xBA\xAA\xEF\xBB\xA3") != nullptr);
  // Lam-alef ligatures: isolated لا -> FEFB; joined بلا -> beh-initial FE91
  // + final ligature FEFC.
  CHECK(std::strstr(sink.text, "\xEF\xBB\xBB") != nullptr);
  CHECK(std::strstr(sink.text, "\xEF\xBB\xBC\xEF\xBA\x91") != nullptr);
  // الكتاب: alef-iso FE8D, lam-initial FEDF (next is kaf, no ligature),
  // kaf-medial FEDC, teh-medial FE98, alef-final FE8E, beh-ISOLATED FE8F
  // (the final alef cannot join forward).
  CHECK(std::strstr(sink.text, "\xEF\xBA\x8F\xEF\xBA\x8E\xEF\xBA\x98\xEF\xBB\x9C\xEF\xBB\x9F\xEF\xBA\x8D") != nullptr);
  // Vocalized كَتَبَ: fatha (U+064E) is transparent — the letters shape as if
  // adjacent, and the marks pass through in place.
  CHECK(std::strstr(sink.text, "\xD9\x8E\xEF\xBA\x90\xD9\x8E\xEF\xBA\x98\xD9\x8E\xEF\xBB\x9B") != nullptr);
  // Numbers still read left-to-right inside the RTL flow.
  CHECK(std::strstr(sink.text, "42") != nullptr);
  CHECK(std::strstr(sink.text, "24") == nullptr);
  // Every Arabic letter was substituted: no base-form beh (D8 A8) remains.
  CHECK(std::strstr(sink.text, "\xD8\xA8") == nullptr);

  // A font without Presentation Forms coverage degrades to base letters —
  // exactly the pre-shaping behavior, and the lam-alef pair is NOT consumed.
  struct NoFormsFont : FakeFont {
    bool covers(uint32_t cp) override { return cp < 0xFB50; }
  } bare;
  LayoutParams bareParams = stickyParams(bare);
  CollectSink bareSink(bareParams, bare);
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, bareParams,
                                                  opened.scratch, bareSink, nullptr)),
           static_cast<int>(BookStatus::Ok));
  CHECK(std::strstr(bareSink.text, "\xEF\xBB\xBB") == nullptr);  // no FEFB
  CHECK(std::strstr(bareSink.text, "\xEF\xBA\x90") == nullptr);  // no FE90
  // لا survives as its two base letters (visual order: alef then lam).
  CHECK(std::strstr(bareSink.text, "\xD8\xA7\xD9\x84") != nullptr);
}

// Fixed CJ metrics: full-width (sizePx) at U+1100 and above, half-width
// below — makes Hangul/CJK line math exact.
class CjFakeFont : public BookFont {
 public:
  int16_t advance(uint32_t cp, uint16_t sizePx, uint8_t) override {
    return static_cast<int16_t>(cp >= 0x1100 ? sizePx : sizePx / 2);
  }
  int16_t lineHeight(uint16_t sizePx) override { return static_cast<int16_t>(sizePx + 4); }
  int16_t ascent(uint16_t sizePx) override { return static_cast<int16_t>(sizePx); }
};

// Per-run collector with CjFakeFont width accounting.
struct CjRunSink : PageSink {
  struct Rec {
    int16_t x;
    int16_t y;
    int32_t width;
    uint8_t flags;
    char text[192];
  };
  bool onPage(const Page& page) override {
    for (uint16_t r = 0; r < page.runCount && count < kMax; ++r) {
      const PageTextRun& run = page.runs[r];
      Rec& rec = runs[count++];
      rec.x = run.x;
      rec.y = run.baselineY;
      rec.flags = run.styleFlags;
      rec.width = 0;
      uint32_t i = 0;
      while (i < run.len) {
        const uint8_t b = static_cast<uint8_t>(run.text[i]);
        uint32_t cp = b;
        const uint32_t extra = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : 0;
        if (extra == 1) cp = b & 0x1F;
        if (extra == 2) cp = b & 0x0F;
        if (extra == 3) cp = b & 0x07;
        for (uint32_t k = 0; k < extra; ++k) {
          cp = (cp << 6) | (static_cast<uint8_t>(run.text[i + 1 + k]) & 0x3F);
        }
        i += 1 + extra;
        rec.width += cp >= 0x1100 ? run.sizePx : run.sizePx / 2;
      }
      const uint32_t n = run.len < sizeof(rec.text) - 1 ? run.len : static_cast<uint32_t>(sizeof(rec.text) - 1);
      std::memcpy(rec.text, run.text, n);
      rec.text[n] = '\0';
    }
    return true;
  }
  const Rec* find(const char* needle) const {
    for (uint32_t i = 0; i < count; ++i) {
      if (std::strstr(runs[i].text, needle) != nullptr) return &runs[i];
    }
    return nullptr;
  }
  enum : uint32_t { kMax = 512 };
  Rec runs[kMax];
  uint32_t count = 0;
};

bool layoutTxt(const char* name, const char* content, const LayoutParams& params, PageSink& sink) {
  char path[1024];
  std::snprintf(path, sizeof(path), "%s/%s", fixturesDir, name);
  FILE* f = std::fopen(path, "wb");
  if (f == nullptr) return false;
  std::fputs(content, f);
  std::fclose(f);
  HostFileSource source;
  if (!source.open(path)) return false;
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  return ChapterLayout::layoutPlainText(source, params, scratch, sink, nullptr, nullptr) == BookStatus::Ok;
}

// Korean is the spaced CJK script: justification must stretch the word
// spaces (like English), NOT the gaps inside words — except on space-less
// lines, where inter-character justification is all there is. And
// "ko-keep-all" turns off intra-word syllable breaks entirely.
void testKoreanSpacing() {
  CjFakeFont font;

  // 1. Justified, spaced text: words stay intact (one run each — Hangul
  //    inter-syllable gaps neither split nor stretch) and lines end flush.
  {
    char text[4096] = "";
    for (int i = 0; i < 30; ++i) std::strcat(text, "\xEA\xB0\x80\xEB\x82\x98\xEB\x8B\xA4\xEB\x9D\xBC ");  // 가나다라
    LayoutParams params = stickyParams(font);
    params.language = "ko";
    params.marginRight = 27;  // usable 749 px: never a multiple of 16, so
                              // justified lines always have slack to place
    params.defaultAlign = TextAlign::Justify;
    CjRunSink sink;
    CHECK(layoutTxt("korean1.txt", text, params, sink));
    CHECK(sink.count > 3);
    int16_t lastY = -1;
    int32_t maxEdge = 0;
    uint32_t lineRuns = 0, maxLineRuns = 0;
    int flushLines = 0;
    for (uint32_t i = 0; i < sink.count; ++i) {
      if (sink.runs[i].y != lastY) {
        lastY = sink.runs[i].y;
        if (maxEdge == params.pageWidth - params.marginRight) ++flushLines;
        maxEdge = 0;
        lineRuns = 0;
      }
      ++lineRuns;
      if (lineRuns > maxLineRuns) maxLineRuns = lineRuns;
      const int32_t edge = sink.runs[i].x + sink.runs[i].width;
      if (edge > maxEdge) maxEdge = edge;
    }
    CHECK(flushLines >= 2);    // all non-last lines justified flush
    CHECK(maxLineRuns <= 15);  // runs = words (+wrap tail), NOT syllables
  }

  // 2. Space-less Hangul run: inter-character justification kicks in — every
  //    syllable boundary stretches, so runs split per syllable and the line
  //    still ends flush.
  {
    char text[4096] = "";
    for (int i = 0; i < 100; ++i) std::strcat(text, "\xEA\xB0\x80");  // 가 x100
    LayoutParams params = stickyParams(font);
    params.language = "ko";
    params.marginRight = 32;  // usable 744: 46 chars + 8 px slack per line
    params.defaultAlign = TextAlign::Justify;
    CjRunSink sink;
    CHECK(layoutTxt("korean2.txt", text, params, sink));
    int16_t firstY = sink.count > 0 ? sink.runs[0].y : -1;
    uint32_t firstLineRuns = 0;
    int32_t firstLineEdge = 0;
    for (uint32_t i = 0; i < sink.count && sink.runs[i].y == firstY; ++i) {
      ++firstLineRuns;
      const int32_t edge = sink.runs[i].x + sink.runs[i].width;
      if (edge > firstLineEdge) firstLineEdge = edge;
    }
    CHECK(firstLineRuns >= 40);  // split at (nearly) every syllable
    CHECK_EQ(firstLineEdge, params.pageWidth - params.marginRight);
  }

  // 3. "ko-keep-all": intra-word syllable breaks demoted — lines break at
  //    spaces only, so they end well short of where normal mode fills to.
  {
    char word[256] = "";
    for (int i = 0; i < 4; ++i)
      std::strcat(word,
                  "\xEA\xB0\x80\xEB\x82\x98\xEB\x8B\xA4\xEB\x9D\xBC\xEB\xA7\x88");  // 가나다라마
    char text[4096] = "";
    for (int i = 0; i < 6; ++i) {
      std::strcat(text, word);  // 20 syllables = 320 px
      std::strcat(text, " ");
    }
    int32_t maxEdge[2] = {0, 0};
    const char* langs[2] = {"ko", "ko-keep-all"};
    for (int mode = 0; mode < 2; ++mode) {
      LayoutParams params = stickyParams(font);
      params.language = langs[mode];
      CjRunSink sink;
      CHECK(layoutTxt("korean3.txt", text, params, sink));
      for (uint32_t i = 0; i < sink.count; ++i) {
        const int32_t edge = sink.runs[i].x + sink.runs[i].width;
        if (edge > maxEdge[mode]) maxEdge[mode] = edge;
      }
    }
    CHECK(maxEdge[0] > 700);  // normal: syllable breaks fill the measure
    CHECK(maxEdge[1] < 700);  // keep-all: whole words wrap to the next line
  }
}

// Adjacent full-width punctuation compresses by half an em (JLREQ): the
// closer's trailing space (or the opener's leading space) comes out, via a
// run split with a negative gap — so rendering needs no shaping logic.
void testCjPunctuationCompression() {
  CjFakeFont font;
  LayoutParams params = stickyParams(font);
  params.language = "ja";
  CjRunSink sink;
  // Three paragraphs: 。」pair, 』（ pair, and a control with no adjacency.
  CHECK(layoutTxt("cjpunct.txt",
                  "\xE3\x80\x8C\xE3\x81\x93\xE3\x81\xAE\xE3\x80\x82\xE3\x80\x8D\xE6\xAC\xA1"
                  "\n\n"
                  "\xE3\x80\x8E\xE3\x81\x82\xE3\x80\x8F\xEF\xBC\x88\xE3\x81\x84\xEF\xBC\x89"
                  "\n\n"
                  "\xE3\x81\x93\xE3\x81\xAE\xE3\x80\x82\xE6\xAC\xA1",
                  params, sink));

  // 「この。」次 → 「この。 at the margin (width 64), then 」次 pulled back
  // half an em: x = 24 + 64 - 8 = 80.
  const CjRunSink::Rec* head = sink.find("\xE3\x80\x8C\xE3\x81\x93");  // 「こ
  const CjRunSink::Rec* tail = sink.find("\xE3\x80\x8D\xE6\xAC\xA1");  // 」次
  CHECK(head != nullptr && tail != nullptr);
  if (head != nullptr && tail != nullptr) {
    CHECK_EQ(head->x, 24);
    CHECK_EQ(head->width, 64);
    CHECK_EQ(tail->x, 80);
    CHECK_EQ(tail->y, head->y);
  }
  // 『あ』（い） → closer+opener pair also compresses: （い） at 24+48-8.
  const CjRunSink::Rec* paren = sink.find("\xEF\xBC\x88\xE3\x81\x84");  // （い
  CHECK(paren != nullptr);
  if (paren != nullptr) CHECK_EQ(paren->x, 64);
  // Control: この。次 has no adjacent punctuation pair — one unsplit run.
  const CjRunSink::Rec* plain = sink.find("\xE3\x81\x93\xE3\x81\xAE\xE3\x80\x82\xE6\xAC\xA1");
  CHECK(plain != nullptr);
  if (plain != nullptr) CHECK_EQ(plain->width, 64);
}

// The quarter-em CJK↔Latin gap is Japanese convention; Korean attaches
// particles directly to Latin words with no extra air.
void testCjkLatinGap() {
  CjFakeFont font;
  LayoutParams params = stickyParams(font);
  params.language = "ja";
  CjRunSink sink;
  // GPS装置 (gap applies) and TV를 (Hangul: it must not).
  CHECK(layoutTxt("cjgap.txt", "GPS\xE8\xA3\x85\xE7\xBD\xAE\n\nTV\xEB\xA5\xBC", params, sink));
  const CjRunSink::Rec* latin = sink.find("GPS");
  const CjRunSink::Rec* cjk = sink.find("\xE8\xA3\x85\xE7\xBD\xAE");  // 装置
  CHECK(latin != nullptr && cjk != nullptr);
  if (latin != nullptr && cjk != nullptr) {
    CHECK_EQ(latin->x, 24);
    CHECK_EQ(cjk->x, 24 + 24 + 4);  // three half-width Latin + quarter of 16
  }
  // TV를 stays one run — no script gap, no split.
  CHECK(sink.find("TV\xEB\xA5\xBC") != nullptr);
}

// Non-ASCII hyphenation: UTF-8 patterns match, uppercase folds, and the
// left/right minimums count characters (not bytes). Patterns: о1л о1к.
void testCyrillicHyphenation(const Hyphenator& ru) {
  uint8_t pos[8];
  // молоко (6 chars, 12 bytes): break before л (char 2 -> byte 4). The о1к
  // match (before к, char 4) violates rightmin=3 chars and must be dropped —
  // in bytes it would have passed, so this pins the char-based minimums.
  uint8_t n = ru.breakPositions("\xD0\xBC\xD0\xBE\xD0\xBB\xD0\xBE\xD0\xBA\xD0\xBE", 12, pos, 8);
  CHECK_EQ(n, 1);
  CHECK_EQ(pos[0], 4);
  // МОЛОКО folds to the same word.
  n = ru.breakPositions("\xD0\x9C\xD0\x9E\xD0\x9B\xD0\x9E\xD0\x9A\xD0\x9E", 12, pos, 8);
  CHECK_EQ(n, 1);
  CHECK_EQ(pos[0], 4);

  // End to end: a narrow measure forces the second молоко to hyphenate, so
  // a line ends "…мо-" (hyphen appended to the run, soft break in layout).
  FakeFont font;
  LayoutParams params = stickyParams(font);
  params.language = "ru";
  params.marginLeft = params.marginRight = 350;  // usable 100 px = 12 chars
  params.hyphenator = &ru;
  // Counting sink: also verifies the "…мо-" run carries LayoutHyphenated.
  class RuHyphenFlagSink : public CollectSink {
   public:
    using CollectSink::CollectSink;
    bool onPage(const Page& page) override {
      for (uint16_t r = 0; r < page.runCount; ++r) {
        const PageTextRun& run = page.runs[r];
        if (run.len >= 3 && std::memcmp(run.text + run.len - 3, "\xD0\xBE-", 3) == 0) {
          ++hyphenRuns;
          if ((run.layoutFlags & PageTextRun::LayoutHyphenated) == 0) ++missingFlag;
        }
      }
      return CollectSink::onPage(page);
    }
    int hyphenRuns = 0;
    int missingFlag = 0;
  };
  RuHyphenFlagSink sink(params, font);
  char path[1024];
  std::snprintf(path, sizeof(path), "%s/cyrillic.txt", fixturesDir);
  FILE* f = std::fopen(path, "wb");
  CHECK(f != nullptr);
  for (int i = 0; i < 6; ++i) std::fputs("\xD0\xBC\xD0\xBE\xD0\xBB\xD0\xBE\xD0\xBA\xD0\xBE ", f);
  std::fclose(f);
  HostFileSource source;
  CHECK(source.open(path));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  CHECK_EQ(static_cast<int>(ChapterLayout::layoutPlainText(source, params, scratch, sink, nullptr, nullptr)),
           static_cast<int>(BookStatus::Ok));
  CHECK(std::strstr(sink.text, "\xD0\xBC\xD0\xBE-") != nullptr);  // мо-
  CHECK_EQ(sink.geometryViolations, 0);
  CHECK(sink.hyphenRuns > 0);     // "мо-" run seen
  CHECK_EQ(sink.missingFlag, 0);  // and flagged as hyphenated
}

// Focus reading (CrossPoint parity): each word's first ~45% of characters
// (clamped 1..9) emits as a bold run; the tail stays regular.
void testFocusReading() {
  CjFakeFont font;
  LayoutParams params = stickyParams(font);
  params.focusReading = true;
  CjRunSink sink;
  CHECK(layoutTxt("focus.txt", "reading focus now", params, sink));

  // 6 runs: rea|ding |fo|cus |n|ow — bold prefix, regular tail per word.
  CHECK_EQ(sink.count, 6u);
  const char* expect[6] = {"rea", "ding ", "fo", "cus ", "n", "ow"};
  const bool bold[6] = {true, false, true, false, true, false};
  for (uint32_t i = 0; i < 6 && i < sink.count; ++i) {
    CHECK(std::strcmp(sink.runs[i].text, expect[i]) == 0);
    CHECK_EQ((sink.runs[i].flags & StyleBold) != 0, bold[i]);
  }

  // The toggle is a layout input: it must change the cache generation.
  LayoutParams off = stickyParams(font);
  CHECK(layoutGenerationHash(params, 1) != layoutGenerationHash(off, 1));
}

// <hr> is a drawn PageRule (CrossPoint parity with the old PageHorizontalRule):
// 2px ink, a quarter of the content width, centered, half a line of air above
// and below. Geometry is checked with FakeFont (lineHeight = size + 4, base
// 16 → 20): air = 10, rule height = 2, advance = 22.
void testRubyAnnotations() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);

  // FakeFont: advance = sizePx/2 (+1 bold), ascent = sizePx. Base size 16:
  // ruby lift = 8, ruby records render at 8px with 4px advances.
  struct RubySink : PageSink {
    bool onPage(const Page& page) override {
      for (uint16_t r = 0; r < page.rubyCount && count < 16; ++r) {
        rubies[count] = page.rubies[r];
        pages[count] = page.pageIndex;
        ++count;
      }
      for (uint16_t r = 0; r < page.runCount && textLen + page.runs[r].len < sizeof(text); ++r) {
        std::memcpy(text + textLen, page.runs[r].text, page.runs[r].len);
        textLen += page.runs[r].len;
      }
      text[textLen] = '\0';
      return true;
    }
    PageRuby rubies[16];
    uint32_t pages[16];
    uint32_t count = 0;
    char text[16 * 1024];
    uint32_t textLen = 0;
  } sink;

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch11.ruby.xhtml");
  CHECK(entry != nullptr);
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, nullptr)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(opened.scratch.used(), 0u);

  // Four annotations total: かんじ (漢字), にほんご (日本語) on the pure-CJK
  // line; かん+じ (empty-base <rt> appends to 漢), じ (字) on the prose line.
  CHECK_EQ(sink.count, 4u);

  // Base text flows intact; <rp> fallback parens are suppressed.
  CHECK(std::strstr(sink.text, "漢字と日本語の本") != nullptr);
  CHECK(std::strstr(sink.text, "漢字") != nullptr);
  CHECK(std::strstr(sink.text, "works here.") != nullptr);
  CHECK(std::strstr(sink.text, "（") == nullptr);
  CHECK(std::strstr(sink.text, "(") == nullptr);

  // The first paragraph is one pure-CJK line: x=24, one run, width 64.
  // Group 1 (漢字, 16px) gets かんじ (12px wide) centered: 24 - (12-16)/2 = 26.
  // Group 2 (日本語, 24px) starts at 24+16+8 = 48 and gets にほんご (16px):
  // 48 - (16-24)/2 = 52.
  int32_t seen26 = 0, seen52 = 0, seen64 = 0;
  for (uint32_t i = 0; i < sink.count; ++i) {
    const PageRuby& ruby = sink.rubies[i];
    CHECK_EQ(static_cast<int>(ruby.sizePx), 8);
    CHECK(ruby.x >= params.marginLeft);
    CHECK(ruby.x + 64 <= params.pageWidth - params.marginRight);
    if (std::memcmp(ruby.text, "かんじ", 10) == 0) {
      seen64 = ruby.baselineY;
      if (ruby.x == 26) ++seen26;
    }
    if (std::memcmp(ruby.text, "にほんご", 13) == 0) {
      CHECK_EQ(static_cast<int>(ruby.x), 52);
      ++seen52;
    }
  }
  CHECK_EQ(seen26, 1);  // かんじ over 漢字, centered at x=26
  // The pure-CJK line: lifted run baseline = pageY + ascent + 8; the ruby
  // baseline sits 16 above the run's (both derivable without pageY tracking
  // by diffing the two records sharing the line).
  CHECK(seen64 != 0);
  CHECK_EQ(seen52, 1);  // にほんご centered at x=52

  // Every ruby record's baseline is exactly 16 (one base-size ascent) above
  // some run baseline on the same page — the lifted-line parity invariant.
  // (Re-scan pages to pair them.)
  struct LineScanSink : PageSink {
    bool onPage(const Page& page) override {
      for (uint16_t r = 0; r < page.rubyCount; ++r) {
        bool paired = false;
        for (uint16_t u = 0; u < page.runCount; ++u) {
          if (page.runs[u].baselineY - page.rubies[r].baselineY == 16) paired = true;
        }
        CHECK(paired);
      }
      return true;
    }
  } scan;
  {
    const size_t marked = opened.scratch.mark();
    const ZipEntry* e2 = opened.book.zip().find("OEBPS/text/ch11.ruby.xhtml");
    CHECK(e2 != nullptr);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *e2, e2->name, params,
                                                    opened.scratch, scan, nullptr)),
             static_cast<int>(BookStatus::Ok));
    opened.scratch.release(marked);
  }
}

void testHorizontalRule() {
  OpenedBook opened;
  CHECK(opened.open("minimal.epub"));

  FakeFont font;
  LayoutParams params = stickyParams(font);
  const int16_t left = params.marginLeft;
  const int16_t right = params.pageWidth - params.marginRight;
  const int16_t contentW = static_cast<int16_t>(right - left);
  const int16_t ruleW = static_cast<int16_t>(contentW / 4);
  const int16_t ruleX = static_cast<int16_t>(left + (contentW - ruleW) / 2);

  struct RuleSink : PageSink {
    bool onPage(const Page& page) override {
      for (uint16_t r = 0; r < page.ruleCount && count < 64; ++r) rules[count++] = page.rules[r];
      for (uint16_t r = 0; r < page.runCount && textLen + page.runs[r].len < sizeof(text); ++r) {
        std::memcpy(text + textLen, page.runs[r].text, page.runs[r].len);
        textLen += page.runs[r].len;
      }
      text[textLen] = '\0';
      return true;
    }
    PageRule rules[64];
    uint32_t count = 0;
    char text[16 * 1024];
    uint32_t textLen = 0;
  } sink;

  const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch9.hr.xhtml");
  CHECK(entry != nullptr);
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                  opened.scratch, sink, nullptr)),
           static_cast<int>(BookStatus::Ok));

  // The fixture carries 4 <hr> elements; every one placed a rule.
  CHECK_EQ(sink.count, 4u);
  CHECK_EQ(opened.scratch.used(), 0u);

  for (uint32_t i = 0; i < sink.count; ++i) {
    const PageRule& rule = sink.rules[i];
    CHECK_EQ(static_cast<int>(rule.thicknessPx), 2);
    CHECK_EQ(static_cast<int>(rule.width), ruleW);
    CHECK_EQ(static_cast<int>(rule.x), ruleX);
    // The rule stays inside the content box.
    CHECK(rule.x >= left);
    CHECK(rule.x + rule.width <= right);
    CHECK(rule.y >= params.marginTop);
    CHECK(rule.y + rule.thicknessPx <= params.pageHeight - params.marginBottom);
    if (i > 0) {
      // The rule run never overlaps the previous rule.
      CHECK(sink.rules[i].y >= sink.rules[i - 1].y + sink.rules[i - 1].thicknessPx);
    }
  }

  // Paragraph text is intact and in order around the rule run.
  CHECK(std::strstr(sink.text, "Before the first rule.") != nullptr);
  CHECK(std::strstr(sink.text, "Between rules.") != nullptr);
  CHECK(std::strstr(sink.text, "After a rule run.") != nullptr);
  CHECK(std::strstr(sink.text, "Between rules.After a rule run.") != nullptr);

  // A leading <hr> must not create a blank leading page: the rule shares the
  // page with the text that follows it (no page whose only content is air).
  CHECK(std::strlen(sink.text) > 0);
}

// Lifetime regression (crash post-mortem): a resumable session outlives the
// begin() call, so it must OWN copies of caller stack-locals (ZipEntry,
// LayoutParams) rather than borrow them. begin() runs in a scope where those
// locals die; every step() after that scope must still read valid values.
void testResumableSessionOwnsBeginLocals() {
  FakeFont font;
  LayoutParams params = stickyParams(font);

  // Reference: one-shot layout with long-lived params/entry.
  uint32_t refPages = 0;
  char refText[16 * 1024];
  {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
    CHECK(entry != nullptr);
    CollectSink sink(params, font);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(opened.source, opened.book.zip(), *entry, entry->name, params,
                                                    opened.scratch, sink, &refPages)),
             static_cast<int>(BookStatus::Ok));
    std::snprintf(refText, sizeof(refText), "%.*s", static_cast<int>(sizeof(refText) - 1), sink.text);
  }
  CHECK(refPages > 50);

  // Session: begin() consumes STACK-LOCAL entry and params that die before
  // the first step(); a borrowed pointer to either is stack-use-after-scope
  // from that point on (crash #2 class).
  {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
    CHECK(entry != nullptr);
    CollectSink sink(params, font);
    ChapterLayoutSession session;
    {
      const ZipEntry localEntry = *entry;
      LayoutParams localParams = params;
      CHECK_EQ(static_cast<int>(session.begin(opened.source, &opened.book.zip(), opened.source, localEntry, entry->name,
                                              localParams, opened.scratch, sink)),
               static_cast<int>(BookStatus::Ok));
    }  // localEntry/localParams die here
    uint32_t steps = 0;
    while (!session.done()) {
      CHECK_EQ(static_cast<int>(session.step(4)), static_cast<int>(BookStatus::Ok));
      if (++steps >= 100000u) break;  // no livelock
    }
    CHECK_EQ(session.pagesEmitted(), refPages);
    CHECK(std::strncmp(sink.text, refText, std::strlen(refText)) == 0);
    CHECK(session.totalChars() > 0);
  }

  // Same lifetime rule for ZipEntryReader: open() with a stack-local entry,
  // then read() after that local died — the reader must own its record.
  {
    OpenedBook opened;
    CHECK(opened.open("minimal.epub"));
    const ZipEntry* entry = opened.book.zip().find("OEBPS/text/ch2.xhtml");
    CHECK(entry != nullptr);

    const uint32_t cap = entry->uncompressedSize;
    CHECK(cap > 0 && cap < 4u * 1024 * 1024);
    const auto ref = std::unique_ptr<uint8_t[]>(new uint8_t[cap]);
    uint32_t refLen = 0;
    {
      const size_t mark = opened.scratch.mark();
      ZipEntryReader reader;
      CHECK_EQ(static_cast<int>(reader.open(opened.source, *entry, opened.scratch)), static_cast<int>(BookStatus::Ok));
      for (;;) {
        const int32_t n = reader.read(ref.get() + refLen, cap - refLen);
        CHECK(n >= 0);
        if (n <= 0) break;
        refLen += static_cast<uint32_t>(n);
      }
      opened.scratch.release(mark);
    }
    CHECK_EQ(refLen, entry->uncompressedSize);

    // Resumable pattern: open in a scope, read to completion outside it.
    const auto got = std::unique_ptr<uint8_t[]>(new uint8_t[cap]);
    uint32_t gotLen = 0;
    {
      const size_t mark = opened.scratch.mark();
      ZipEntryReader reader;
      {
        const ZipEntry localEntry = *entry;
        CHECK_EQ(static_cast<int>(reader.open(opened.source, localEntry, opened.scratch)),
                 static_cast<int>(BookStatus::Ok));
      }  // localEntry dies here; reader.read() must still see valid fields
      for (;;) {
        CHECK(gotLen <= cap);  // read() clamps to the entry's remaining bytes
        const int32_t n = reader.read(got.get() + gotLen, cap - gotLen < 512 ? cap - gotLen : 512);
        CHECK(n >= 0);
        if (n <= 0) break;
        gotLen += static_cast<uint32_t>(n);
      }
      CHECK_EQ(reader.totalProduced(), entry->uncompressedSize);
      opened.scratch.release(mark);
    }
    CHECK_EQ(gotLen, refLen);
    CHECK(std::memcmp(got.get(), ref.get(), refLen) == 0);
  }
}

// entry()/read() keep the pre-owned-copy nullptr contract: nothing is visible
// until an open() actually succeeds, and a failed open re-closes the reader.
void testZipEntryReaderOpenContract() {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  ZipEntryReader reader;
  char byte = 0;

  CHECK(!reader.isOpen());
  CHECK(reader.entry() == nullptr);
  CHECK_EQ(reader.read(&byte, 1), -1);

  ZipEntry bad = ZipEntryReader::rawEntry(16);
  bad.method = 8;  // raw synthetic entries are stored-only
  CHECK_EQ(static_cast<int>(reader.open(source, bad, scratch)), static_cast<int>(BookStatus::Unsupported));
  CHECK(!reader.isOpen());
  CHECK(reader.entry() == nullptr);
  CHECK_EQ(reader.read(&byte, 1), -1);

  const ZipEntry ok = ZipEntryReader::rawEntry(4);
  CHECK_EQ(static_cast<int>(reader.open(source, ok, scratch)), static_cast<int>(BookStatus::Ok));
  CHECK(reader.isOpen());
  CHECK(reader.entry() != nullptr);
  CHECK_EQ(reader.entry()->uncompressedSize, 4u);
  CHECK_EQ(reader.read(&byte, 1), 1);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: %s <fixtures-build-dir> <hyph-en-us.fibh>\n", argv[0]);
    return 2;
  }
  fixturesDir = argv[1];

  static uint8_t hyphBuf[96 * 1024];
  Hyphenator hyphenator;
  {
    FILE* f = std::fopen(argv[2], "rb");
    CHECK(f != nullptr);
    const size_t n = f != nullptr ? std::fread(hyphBuf, 1, sizeof(hyphBuf), f) : 0;
    if (f != nullptr) std::fclose(f);
    CHECK(hyphenator.init(hyphBuf, static_cast<uint32_t>(n)));
  }
  // Hyphenator sanity: known dictionary splits.
  {
    uint8_t pos[8];
    const uint8_t n = hyphenator.breakPositions("hyphenation", 11, pos, 8);
    CHECK_EQ(n, 2);
    CHECK_EQ(pos[0], 2);  // hy-phen-ation
    CHECK_EQ(pos[1], 6);
  }

  testSmallChapter();
  testStylesEntitiesAndBreaks();
  testMemoryIndependence();
  testEarlyStop();
  testWindowLayout();
  testSplitParseArena();
  testChapterLayoutSession();
  testResumableSessionOwnsBeginLocals();
  testZipEntryReaderOpenContract();
  testCssUnit();
  testStyledChapter();
  testCssPaddingParse();
  testCssPaddingLayout();
  testInlineFontSizes();
  testInlineSizesKeepLineGrid();
  testHyphenation(hyphenator);
  testRunCharAnchoring(hyphenator);
  testKerningAffectsMeasurement();
  testCharacterAndWordSpacing();
  testWidowOrphan();
  testImages();
  testProbeGifBmp();
  testProgressiveJpeg();
  testJpegScaleArenaRetry();
  testJpegFixtureParity();
  testProgJpegWideTiles();
  testJpegParseErrorStatus();
  testJpegOddDimScalePins();
  testImagePrescanMemory();
  testCjk();
  testPlainText();
  testBidi();
  testArabicShaping();
  testKoreanSpacing();
  testCjPunctuationCompression();
  testCjkLatinGap();
  testFocusReading();
  testHorizontalRule();
  testRubyAnnotations();
  if (argc > 3) {
    static uint8_t ruBuf[4096];
    Hyphenator ru;
    FILE* rf = std::fopen(argv[3], "rb");
    CHECK(rf != nullptr);
    const size_t rn = rf != nullptr ? std::fread(ruBuf, 1, sizeof(ruBuf), rf) : 0;
    if (rf != nullptr) std::fclose(rf);
    CHECK(ru.init(ruBuf, static_cast<uint32_t>(rn)));
    testCyrillicHyphenation(ru);
  }

  std::printf("%d checks, %d failed\n", checksRun, checksFailed);
  return checksFailed == 0 ? 0 : 1;
}
