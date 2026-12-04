// Host-side tests for FreeInkBook Phase 3 (page cache + anchors): cached
// pages must be equivalent to direct layout, stale generations must be
// rejected, reading position must survive a font-size change exactly, and
// the page-read path must stay tiny (no ZIP/inflate/XML anywhere near it).

#include <FreeInkBook.h>
#include <cache/PageCache.h>
#include <layout/ChapterLayout.h>
#include <text/Hyphenator.h>

#include <cstdio>
#include <cstring>

namespace {

int checksRun = 0;
int checksFailed = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    ++checksRun;                                                           \
    if (!(cond)) {                                                         \
      ++checksFailed;                                                      \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);          \
    }                                                                      \
  } while (0)

#define CHECK_EQ(a, b)                                                                  \
  do {                                                                                  \
    ++checksRun;                                                                        \
    const auto va = (a);                                                                \
    const auto vb = (b);                                                                \
    if (!(va == vb)) {                                                                  \
      ++checksFailed;                                                                   \
      std::printf("FAIL %s:%d  %s == %s  (%ld != %ld)\n", __FILE__, __LINE__, #a, #b,   \
                  static_cast<long>(va), static_cast<long>(vb));                        \
    }                                                                                   \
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

// FILE*-backed cache storage rooted in the test build directory.
class HostCacheStorage : public CacheStorage {
 public:
  explicit HostCacheStorage(const char* dir) : dir_(dir) {}

  bool exists(const char* name) override {
    FILE* f = std::fopen(path(name), "rb");
    if (f == nullptr) return false;
    std::fclose(f);
    return true;
  }
  bool remove(const char* name) override { return ::remove(path(name)) == 0; }
  int64_t fileSize(const char* name) override {
    FILE* f = std::fopen(path(name), "rb");
    if (f == nullptr) return -1;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fclose(f);
    return size;
  }
  int32_t readAt(const char* name, uint32_t offset, void* dst, uint32_t len) override {
    FILE* f = std::fopen(path(name), "rb");
    if (f == nullptr) return -1;
    std::fseek(f, static_cast<long>(offset), SEEK_SET);
    const size_t n = std::fread(dst, 1, len, f);
    std::fclose(f);
    return static_cast<int32_t>(n);
  }
  bool beginWrite(const char* name) override {
    std::snprintf(writePath_, sizeof(writePath_), "%s/%s", dir_, name);
    writeFile_ = std::fopen(writePath_, "wb");
    return writeFile_ != nullptr;
  }
  bool write(const void* data, uint32_t len) override {
    return writeFile_ != nullptr && std::fwrite(data, 1, len, writeFile_) == len;
  }
  bool endWrite() override {
    if (writeFile_ == nullptr) return false;
    const bool ok = std::fclose(writeFile_) == 0;
    writeFile_ = nullptr;
    return ok;
  }
  int32_t readBackAt(uint32_t offset, void* dst, uint32_t len) override {
    if (writeFile_ == nullptr) return -1;
    std::fflush(writeFile_);
    FILE* f = std::fopen(writePath_, "rb");
    if (f == nullptr) return -1;
    std::fseek(f, static_cast<long>(offset), SEEK_SET);
    const size_t n = std::fread(dst, 1, len, f);
    std::fclose(f);
    return static_cast<int32_t>(n);
  }

 private:
  const char* path(const char* name) {
    std::snprintf(pathBuf_, sizeof(pathBuf_), "%s/%s", dir_, name);
    return pathBuf_;
  }
  const char* dir_;
  char pathBuf_[1024];
  char writePath_[1024];
  FILE* writeFile_ = nullptr;
};

// Counts readAt calls: on device each call is a full SD open+seek+close, so
// the cache-open cost is dominated by the call count, not the bytes moved.
class CountingCacheStorage : public CacheStorage {
 public:
  explicit CountingCacheStorage(CacheStorage& inner) : inner_(inner) {}

  bool exists(const char* name) override { return inner_.exists(name); }
  bool remove(const char* name) override { return inner_.remove(name); }
  int64_t fileSize(const char* name) override { return inner_.fileSize(name); }
  int32_t readAt(const char* name, uint32_t offset, void* dst, uint32_t len) override {
    ++readAtCalls;
    readAtBytes += len;
    return inner_.readAt(name, offset, dst, len);
  }
  bool beginWrite(const char* name) override { return inner_.beginWrite(name); }
  bool write(const void* data, uint32_t len) override { return inner_.write(data, len); }
  bool endWrite() override { return inner_.endWrite(); }
  int32_t readBackAt(uint32_t offset, void* dst, uint32_t len) override {
    return inner_.readBackAt(offset, dst, len);
  }

  uint32_t readAtCalls = 0;
  uint64_t readAtBytes = 0;

 private:
  CacheStorage& inner_;
};

class FakeFont : public BookFont {
 public:
  int16_t advance(uint32_t codepoint, uint16_t sizePx, uint8_t styleFlags) override {
    (void)codepoint;
    return static_cast<int16_t>(sizePx / 2 + ((styleFlags & StyleBold) ? 1 : 0));
  }
  int16_t lineHeight(uint16_t sizePx) override { return static_cast<int16_t>(sizePx + 4); }
  int16_t ascent(uint16_t sizePx) override { return static_cast<int16_t>(sizePx); }
};

// Captures one specific page from a live layout for comparison with the
// cached copy.
class CapturePageSink : public PageSink {
 public:
  explicit CapturePageSink(uint32_t wanted) : wanted_(wanted) {}

  bool onPage(const Page& page) override {
    ++pages;
    if (page.pageIndex == wanted_) {
      runCount = page.runCount;
      charStart = page.charStart;
      textLen = 0;
      for (uint16_t r = 0; r < page.runCount && textLen + page.runs[r].len < sizeof(text); ++r) {
        std::memcpy(text + textLen, page.runs[r].text, page.runs[r].len);
        textLen += page.runs[r].len;
      }
      text[textLen] = '\0';
    }
    return true;
  }

  uint32_t wanted_;
  uint32_t pages = 0;
  uint16_t runCount = 0;
  uint32_t charStart = 0;
  char text[32 * 1024];
  uint32_t textLen = 0;
};

uint8_t bookBuf[64 * 1024];
uint8_t scratchBuf[256 * 1024];
uint8_t cacheBuf[128 * 1024];

char fixturePath[1024];
const char* fixturesDir = nullptr;

const char* fixture(const char* name) {
  std::snprintf(fixturePath, sizeof(fixturePath), "%s/%s", fixturesDir, name);
  return fixturePath;
}

LayoutParams makeParams(BookFont& font, uint16_t baseSizePx) {
  LayoutParams params;
  params.pageWidth = 800;
  params.pageHeight = 480;
  params.baseSizePx = baseSizePx;
  params.font = &font;
  return params;
}

// Lays out the big chapter into the cache; returns the generation hash.
uint32_t getU32At(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

void putU32At(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}

void putU16At(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
}

bool rewriteCache(HostCacheStorage& cache, const char* name, const uint8_t* bytes, uint32_t len) {
  return cache.beginWrite(name) && cache.write(bytes, len) && cache.endWrite();
}

uint32_t buildCache(HostFileSource& source, Book& book, HostCacheStorage& cache,
                    const LayoutParams& params, Arena& scratch, uint32_t* pagesOut) {
  const uint32_t hash = layoutGenerationHash(params, /*fontFingerprint=*/1);
  char name[64];
  CHECK(pageCacheName(1, hash, name, sizeof(name)));

  const size_t marked = scratch.mark();
  PageCacheWriter writer;
  CHECK(writer.begin(cache, name, hash, scratch));
  const ZipEntry* entry = book.zip().find(book.spineItem(1)->href);
  CHECK(entry != nullptr);
  uint32_t pages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name, params, scratch, writer,
                                                  &pages)),
           static_cast<int>(BookStatus::Ok));
  CHECK(writer.finish());
  CHECK_EQ(writer.pageCount(), pages);
  scratch.release(marked);
  if (pagesOut != nullptr) *pagesOut = pages;
  return hash;
}

// Issue #360: a file whose shell (magic/version/generation/footer arithmetic)
// is intact but whose page index cannot describe valid blobs must be refused
// at open, not after the firmware has retried every page read. The offset
// checks are in-memory; no extra SD reads are allowed at open.
void testOpenRejectsCorruptIndex(HostCacheStorage& cache) {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)), static_cast<int>(BookStatus::Ok));

  FakeFont font;
  const LayoutParams params = makeParams(font, 16);
  uint32_t pages = 0;
  const uint32_t hash = buildCache(source, book, cache, params, scratch, &pages);
  char name[64];
  CHECK(pageCacheName(1, hash, name, sizeof(name)));
  CHECK(pages > 3);

  // Healthy path first: the new validation must not reject a real cache.
  Arena goodArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader good;
  CHECK_EQ(static_cast<int>(good.open(cache, name, hash, goodArena)), static_cast<int>(BookStatus::Ok));
  CHECK_EQ(good.pageCount(), pages);

  const int64_t fileSize = cache.fileSize(name);
  CHECK(fileSize > 32);
  const uint32_t size = static_cast<uint32_t>(fileSize);
  uint8_t* original = new uint8_t[size];
  uint8_t* bytes = new uint8_t[size];
  CHECK_EQ(cache.readAt(name, 0, original, size), static_cast<int32_t>(size));
  const uint32_t indexOffset = getU32At(original + size - 24);
  const uint32_t pageCount = getU32At(original + size - 20);
  CHECK_EQ(pageCount, pages);
  CHECK(indexOffset > 128u * 1024u + 16u);  // room for the oversized-blob case

  struct Case {
    const char* name;
    uint32_t page;
    uint32_t value;
    int secondPage;  // -1 when only one index entry is corrupted
    uint32_t secondValue;
  };
  const Case cases[] = {
      {"bad-nonmonotonic.fibp", 1, getU32At(original + indexOffset), -1, 0u},
      {"bad-oversize.fibp", 1, 12u + 128u * 1024u + 1u, -1, 0u},
      {"bad-below-header.fibp", 0, 0u, -1, 0u},
      {"bad-short-span.fibp", pageCount - 1, indexOffset - 1u, -1, 0u},  // 1 byte: below kBlobHeaderSize
      {"bad-past-index.fibp", pageCount - 1, indexOffset + 16u, -1, 0u},
      // Reversed u32 span: 28 - 0xfffffff0 wraps to 44, inside both size
      // bounds. The second entry must also be lowered so earlier pages keep
      // valid spans and the wrapped pair is the first one validated.
      {"bad-wrapped-span.fibp", 0, 0xfffffff0u, 1, 28u},
  };
  for (const Case& c : cases) {
    std::memcpy(bytes, original, size);
    putU32At(bytes + indexOffset + c.page * 8, c.value);
    if (c.secondPage >= 0) putU32At(bytes + indexOffset + c.secondPage * 8, c.secondValue);
    CHECK(rewriteCache(cache, c.name, bytes, size));
    Arena badArena(cacheBuf, sizeof(cacheBuf));
    PageCacheReader bad;
    CHECK_EQ(static_cast<int>(bad.open(cache, c.name, hash, badArena)), static_cast<int>(BookStatus::Stale));
    cache.remove(c.name);
  }

  // Port of /tmp/issue-360/cache_corruption_probe.cpp: overwrite every blob
  // payload with a plausible header and one run whose declared length is far
  // beyond the blob, leaving header/footer/index/generation untouched. ADR
  // 2026-12-04 deliberately defers a payload digest, so this byte-level case
  // still opens Ok; the regression pins that all reads are classified Stale
  // (the firmware's separate status-aware PR handles the self-heal).
  std::memcpy(bytes, original, size);
  for (uint32_t p = 0; p < pageCount; ++p) {
    const uint32_t begin = getU32At(original + indexOffset + p * 8);
    const uint32_t end = p + 1 < pageCount ? getU32At(original + indexOffset + (p + 1) * 8) : indexOffset;
    CHECK(end > begin + 24);
    std::memset(bytes + begin, 0, end - begin);
    putU32At(bytes + begin, p * 100);
    putU16At(bytes + begin + 4, 1);  // runCount = 1
    putU16At(bytes + begin + 24, 0xFFFF);  // run.len beyond the blob
  }
  const char* payloadName = "bad-payload.fibp";
  CHECK(rewriteCache(cache, payloadName, bytes, size));
  Arena payloadArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader payload;
  CHECK_EQ(static_cast<int>(payload.open(cache, payloadName, hash, payloadArena)), static_cast<int>(BookStatus::Ok));
  for (uint32_t p = 0; p < payload.pageCount(); ++p) {
    const size_t mark = scratch.mark();
    Page page{};
    CHECK_EQ(static_cast<int>(payload.readPage(p, scratch, &page)), static_cast<int>(BookStatus::Stale));
    scratch.release(mark);
  }
  cache.remove(payloadName);

  // Torn-footer handling is unchanged: cutting the file off must stay
  // Stale/NotFound, never Ok. Existing testRoundtripAndStaleness covers it.
  delete[] original;
  delete[] bytes;
  cache.remove(name);
}

void testRoundtripAndStaleness(HostCacheStorage& cache) {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)),
           static_cast<int>(BookStatus::Ok));

  FakeFont font;
  const LayoutParams params = makeParams(font, 16);
  uint32_t pages = 0;
  const uint32_t hash = buildCache(source, book, cache, params, scratch, &pages);
  CHECK(pages > 10);

  char name[64];
  CHECK(pageCacheName(1, hash, name, sizeof(name)));

  // Reopen from cache and compare a middle page against direct layout.
  Arena cacheArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader reader;
  CHECK_EQ(static_cast<int>(reader.open(cache, name, hash, cacheArena)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(reader.pageCount(), pages);

  const uint32_t middle = pages / 2;
  CapturePageSink direct(middle);
  {
    const size_t marked = scratch.mark();
    const ZipEntry* entry = book.zip().find(book.spineItem(1)->href);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name, params, scratch, direct,
                                                    nullptr)),
             static_cast<int>(BookStatus::Ok));
    scratch.release(marked);
  }

  const size_t marked = scratch.mark();
  Page page{};
  CHECK_EQ(static_cast<int>(reader.readPage(middle, scratch, &page)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(page.runCount, direct.runCount);
  CHECK_EQ(page.charStart, direct.charStart);
  char cachedText[32 * 1024];
  uint32_t cachedLen = 0;
  for (uint16_t r = 0; r < page.runCount && cachedLen + page.runs[r].len < sizeof(cachedText);
       ++r) {
    std::memcpy(cachedText + cachedLen, page.runs[r].text, page.runs[r].len);
    cachedLen += page.runs[r].len;
  }
  cachedText[cachedLen] = '\0';
  CHECK_EQ(cachedLen, direct.textLen);
  CHECK(std::strcmp(cachedText, direct.text) == 0);

  // The page-read memory story: index open + one page decode, nothing else.
  std::printf("  cache open %zu B, page read %zu B\n", cacheArena.highWater(),
              scratch.used() - marked);
  CHECK(cacheArena.highWater() < 8 * 1024);
  CHECK(scratch.used() - marked < 16 * 1024);
  scratch.release(marked);

  // Anchors are monotonically nondecreasing and start at 0.
  CHECK_EQ(reader.charStart(0), 0u);
  for (uint32_t p = 1; p < reader.pageCount(); ++p) {
    CHECK(reader.charStart(p) >= reader.charStart(p - 1));
  }

  // A different generation hash must refuse the file.
  PageCacheReader stale;
  Arena staleArena(cacheBuf, sizeof(cacheBuf));
  CHECK_EQ(static_cast<int>(stale.open(cache, name, hash ^ 0xDEAD, staleArena)),
           static_cast<int>(BookStatus::Stale));

  // A torn file (footer cut off) must also be refused.
  const int64_t size = cache.fileSize(name);
  CHECK(size > 0);
  uint8_t* copy = new uint8_t[static_cast<size_t>(size) - 5];
  CHECK_EQ(cache.readAt(name, 0, copy, static_cast<uint32_t>(size) - 5),
           static_cast<int32_t>(size - 5));
  CHECK(cache.beginWrite("torn.fibp"));
  CHECK(cache.write(copy, static_cast<uint32_t>(size) - 5));
  CHECK(cache.endWrite());
  delete[] copy;
  PageCacheReader torn;
  Arena tornArena(cacheBuf, sizeof(cacheBuf));
  const BookStatus tornStatus = torn.open(cache, "torn.fibp", hash, tornArena);
  CHECK(tornStatus == BookStatus::Stale || tornStatus == BookStatus::NotFound);
}

// Cache open must not scale with the page count: on device every readAt is
// a full SD open/close cycle (~8-10 ms), so the per-record index/anchor reads
// cost ~2 s on a 200-page chapter. open() must batch the two contiguous
// regions instead.
void testOpenReadCallCount(HostCacheStorage& cache) {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)), static_cast<int>(BookStatus::Ok));

  FakeFont font;
  const LayoutParams params = makeParams(font, 16);
  uint32_t pages = 0;
  const uint32_t hash = buildCache(source, book, cache, params, scratch, &pages);
  CHECK(pages > 10);

  char name[64];
  CHECK(pageCacheName(1, hash, name, sizeof(name)));

  CountingCacheStorage counting(cache);
  Arena cacheArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader reader;
  CHECK_EQ(static_cast<int>(reader.open(counting, name, hash, cacheArena)), static_cast<int>(BookStatus::Ok));
  CHECK_EQ(reader.pageCount(), pages);

  std::printf("  open readAt calls %u (%u B) for %u pages\n", counting.readAtCalls,
              static_cast<unsigned>(counting.readAtBytes), pages);
  // Bounded: header + magic + footer + a few region chunks, not O(pageCount).
  CHECK(counting.readAtCalls <= 10);
  CHECK(counting.readAtCalls < pages);

  // Same data must still come out: charStarts are the reader's page map.
  CHECK_EQ(reader.charStart(0), 0u);
  for (uint32_t p = 1; p < reader.pageCount(); ++p) {
    CHECK(reader.charStart(p) >= reader.charStart(p - 1));
  }
  cache.remove(name);
}

// The position-restore promise: pick a spot on a page at 16 px, relayout the
// chapter at 22 px into a second generation, and land on the page containing
// the same character — exactly, not approximately.
void testPositionMigration(HostCacheStorage& cache) {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)),
           static_cast<int>(BookStatus::Ok));

  FakeFont font;
  const LayoutParams small = makeParams(font, 16);
  const LayoutParams large = makeParams(font, 22);
  uint32_t smallPages = 0;
  uint32_t largePages = 0;
  const uint32_t smallHash = buildCache(source, book, cache, small, scratch, &smallPages);
  const uint32_t largeHash = buildCache(source, book, cache, large, scratch, &largePages);
  CHECK(smallHash != largeHash);
  CHECK(largePages > smallPages);  // bigger text, more pages

  char smallName[64];
  char largeName[64];
  CHECK(pageCacheName(1, smallHash, smallName, sizeof(smallName)));
  CHECK(pageCacheName(1, largeHash, largeName, sizeof(largeName)));

  Arena smallArena(cacheBuf, sizeof(cacheBuf) / 2);
  Arena largeArena(cacheBuf + sizeof(cacheBuf) / 2, sizeof(cacheBuf) / 2);
  PageCacheReader smallReader;
  PageCacheReader largeReader;
  CHECK_EQ(static_cast<int>(smallReader.open(cache, smallName, smallHash, smallArena)),
           static_cast<int>(BookStatus::Ok));
  CHECK_EQ(static_cast<int>(largeReader.open(cache, largeName, largeHash, largeArena)),
           static_cast<int>(BookStatus::Ok));

  // "Reading position" = first character of small-generation page 7.
  const uint32_t position = smallReader.charStart(7);
  const uint32_t largePage = largeReader.pageForChar(position);
  CHECK(largeReader.charStart(largePage) <= position);
  if (largePage + 1 < largeReader.pageCount()) {
    CHECK(largeReader.charStart(largePage + 1) > position);
  }

  // And back: the large page's own anchor maps into small-generation page 7
  // or its immediate neighborhood (the same text, re-flowed).
  const uint32_t back = smallReader.pageForChar(largeReader.charStart(largePage));
  CHECK(back <= 7 && back + 1 >= 7);
}

}  // namespace


// Incremental build: pages must be readable from the WRITER while the
// chapter is still laying out (readBackAt), a suspended build must commit a
// partial file the reader accepts (isPartial, watermark page count, build
// progress fields), and the partial's pages must be byte-identical to the
// same pages of a finished build.
void testPartialCacheAndMidBuildRead(HostCacheStorage& cache) {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)),
           static_cast<int>(BookStatus::Ok));

  FakeFont font;
  const LayoutParams params = makeParams(font, 16);
  const uint32_t hash = layoutGenerationHash(params, /*fontFingerprint=*/1);
  char name[64];
  CHECK(pageCacheName(7, hash, name, sizeof(name)));
  const ZipEntry* entry = book.zip().find(book.spineItem(1)->href);
  CHECK(entry != nullptr);

  // Reference: capture page 2 from a plain one-shot layout.
  CapturePageSink direct(2);
  {
    const size_t marked = scratch.mark();
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name,
                                                    params, scratch, direct, nullptr)),
             static_cast<int>(BookStatus::Ok));
    scratch.release(marked);
  }
  CHECK(direct.pages > 10);

  // Incremental: writer as sink, stepped session, stop mid-chapter.
  const size_t marked = scratch.mark();
  PageCacheWriter writer;
  CHECK(writer.begin(cache, name, hash, scratch));
  ChapterLayoutSession session;
  CHECK_EQ(static_cast<int>(session.begin(source, &book.zip(), source, *entry, entry->name,
                                          params, scratch, writer)),
           static_cast<int>(BookStatus::Ok));
  while (!session.done() && session.pagesEmitted() < 6) {
    CHECK_EQ(static_cast<int>(session.step(2)), static_cast<int>(BookStatus::Ok));
  }
  CHECK(!session.done());  // genuinely suspended mid-chapter
  const uint32_t watermark = writer.pageCount();
  CHECK(watermark >= 6u);
  CHECK(watermark < direct.pages);

  // Mid-build read-back of page 2 matches the live layout byte for byte.
  {
    Arena pageArena(cacheBuf, sizeof(cacheBuf));
    Page page{};
    CHECK_EQ(static_cast<int>(writer.readPage(2, pageArena, &page)),
             static_cast<int>(BookStatus::Ok));
    CHECK_EQ(page.runCount, direct.runCount);
    CHECK_EQ(page.charStart, direct.charStart);
    char text[32 * 1024];
    uint32_t textLen = 0;
    for (uint16_t r = 0; r < page.runCount && textLen + page.runs[r].len < sizeof(text); ++r) {
      std::memcpy(text + textLen, page.runs[r].text, page.runs[r].len);
      textLen += page.runs[r].len;
    }
    text[textLen] = '\0';
    CHECK(std::strcmp(text, direct.text) == 0);
    // Index navigation against the writer works mid-build.
    CHECK_EQ(writer.pageForChar(writer.charStart(3)), 3u);
  }

  // Suspend: commits a partial the reader accepts and serves.
  writer.setTotalChars(12345);  // chars-so-far watermark (any value works here)
  CHECK(writer.suspend(1000, 4000));
  session.abort();
  scratch.release(marked);

  Arena cacheArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader reader;
  CHECK_EQ(static_cast<int>(reader.open(cache, name, hash, cacheArena)),
           static_cast<int>(BookStatus::Ok));
  CHECK(reader.isPartial());
  CHECK_EQ(reader.pageCount(), watermark);
  CHECK_EQ(reader.buildBytesConsumed(), 1000u);
  CHECK_EQ(reader.buildBytesTotal(), 4000u);
  {
    Page page{};
    CHECK_EQ(static_cast<int>(reader.readPage(2, cacheArena, &page)),
             static_cast<int>(BookStatus::Ok));
    CHECK_EQ(page.runCount, direct.runCount);
    CHECK_EQ(page.charStart, direct.charStart);
  }
  // A partial under a different generation is still Stale.
  {
    Arena tmpArena(cacheBuf, sizeof(cacheBuf));
    PageCacheReader stale;
    CHECK_EQ(static_cast<int>(stale.open(cache, name, hash + 1, tmpArena)),
             static_cast<int>(BookStatus::Stale));
  }
  cache.remove(name);
}

// The layoutFlags artifact must survive the cache byte-for-byte: build a
// hyphenated generation, count runs that carry LayoutHyphenated both in the
// live layout and after a cache decode round-trip, and require the counts
// (and every flagged run's tail byte) to agree.
void testHyphenFlagRoundtrip(HostCacheStorage& cache, const Hyphenator& hyphenator) {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)),
           static_cast<int>(BookStatus::Ok));

  FakeFont font;
  LayoutParams params = makeParams(font, 16);
  params.pageWidth = 240;  // narrow column forces hyphenated breaks
  params.hyphenator = &hyphenator;
  const uint32_t hash = buildCache(source, book, cache, params, scratch, nullptr);
  char name[64];
  CHECK(pageCacheName(1, hash, name, sizeof(name)));

  // Direct layout: count hyphenated runs page by page.
  class FlagCountSink : public PageSink {
   public:
    bool onPage(const Page& page) override {
      for (uint16_t r = 0; r < page.runCount; ++r) {
        const PageTextRun& run = page.runs[r];
        if (run.layoutFlags & PageTextRun::LayoutHyphenated) {
          ++flagged;
          if (run.len == 0 || run.text[run.len - 1] != '-') ++badTail;
        }
      }
      return true;
    }
    int flagged = 0;
    int badTail = 0;
  };
  FlagCountSink live;
  {
    const size_t marked = scratch.mark();
    const ZipEntry* entry = book.zip().find(book.spineItem(1)->href);
    CHECK(entry != nullptr);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name, params,
                                                    scratch, live, nullptr)),
             static_cast<int>(BookStatus::Ok));
    scratch.release(marked);
  }
  CHECK(live.flagged > 0);           // the narrow column did hyphenate
  CHECK_EQ(live.badTail, 0);         // flagged runs end in '-'

  // Cache decode: same counts, same tails.
  Arena cacheArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader reader;
  CHECK_EQ(static_cast<int>(reader.open(cache, name, hash, cacheArena)),
           static_cast<int>(BookStatus::Ok));
  FlagCountSink cached;
  for (uint32_t p = 0; p < reader.pageCount(); ++p) {
    const size_t marked = scratch.mark();
    Page page{};
    CHECK_EQ(static_cast<int>(reader.readPage(p, scratch, &page)),
             static_cast<int>(BookStatus::Ok));
    CHECK(cached.onPage(page));
    scratch.release(marked);
  }
  CHECK_EQ(cached.flagged, live.flagged);
  CHECK_EQ(cached.badTail, 0);

  cache.remove(name);
}

// Per-run chapter anchoring (v5): charStart/charLen and the word-
// continuation bits survive a cache encode/decode round-trip identical to
// the live layout, so hit-testing built from cached pages matches the live
// layout.
void testRunAnchorRoundtrip(HostCacheStorage& cache, const Hyphenator& hyphenator) {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)),
           static_cast<int>(BookStatus::Ok));

  FakeFont font;
  LayoutParams params = makeParams(font, 16);
  params.pageWidth = 240;  // narrow column: words wrap mid-word
  params.hyphenator = &hyphenator;
  constexpr uint32_t kMaxRuns = 16384;
  const uint32_t hash = buildCache(source, book, cache, params, scratch, nullptr);
  char name[64];
  CHECK(pageCacheName(1, hash, name, sizeof(name)));

  class AnchorRecordSink : public PageSink {
   public:
    bool onPage(const Page& page) override {
      for (uint16_t r = 0; r < page.runCount; ++r) {
        const PageTextRun& run = page.runs[r];
        if (count < kMaxRuns) {
          charStart[count] = run.charStart;
          charLen[count] = run.charLen;
          flags[count] = run.layoutFlags;
          ++count;
        }
      }
      return true;
    }
    uint32_t charStart[kMaxRuns] = {};
    uint16_t charLen[kMaxRuns] = {};
    uint8_t flags[kMaxRuns] = {};
    uint32_t count = 0;
  };

  AnchorRecordSink live;
  {
    const size_t marked = scratch.mark();
    const ZipEntry* entry = book.zip().find(book.spineItem(1)->href);
    CHECK(entry != nullptr);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name, params,
                                                    scratch, live, nullptr)),
             static_cast<int>(BookStatus::Ok));
    scratch.release(marked);
  }
  CHECK(live.count > 0);

  Arena cacheArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader reader;
  CHECK_EQ(static_cast<int>(reader.open(cache, name, hash, cacheArena)),
           static_cast<int>(BookStatus::Ok));
  AnchorRecordSink cached;
  for (uint32_t p = 0; p < reader.pageCount(); ++p) {
    const size_t marked = scratch.mark();
    Page page{};
    CHECK_EQ(static_cast<int>(reader.readPage(p, scratch, &page)),
             static_cast<int>(BookStatus::Ok));
    CHECK(cached.onPage(page));
    scratch.release(marked);
  }
  CHECK_EQ(cached.count, live.count);
  uint32_t contRuns = 0;
  for (uint32_t r = 0; r < live.count; ++r) {
    CHECK_EQ(cached.charStart[r], live.charStart[r]);
    CHECK_EQ(cached.charLen[r], live.charLen[r]);
    CHECK_EQ(cached.flags[r], live.flags[r]);
    if (live.flags[r] & (PageTextRun::LayoutFirstContinues | PageTextRun::LayoutLastContinues)) {
      ++contRuns;
    }
  }
  CHECK(contRuns > 0);  // the narrow column actually wrapped words

  cache.remove(name);
}

// A <hr> page round-trips its rule records through the cache byte-identical:
// rules appended after links in the page blob.
void testRuleRoundtrip(HostCacheStorage& cache) {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)),
           static_cast<int>(BookStatus::Ok));

  FakeFont font;
  LayoutParams params = makeParams(font, 16);

  // Direct layout: capture the page carrying the first rule.
  struct RulePageSink : PageSink {
    bool onPage(const Page& page) override {
      if (ruleCount > 0 || captured) return true;
      if (page.ruleCount > 0) {
        captured = true;
        pageIndex = page.pageIndex;
        charStart = page.charStart;
        // Clamp to the sink's fixed buffer: kMaxRulesPerPage can exceed it
        // (up to 24 on LARGE), so a raw copy could overflow.
        const uint16_t cap = static_cast<uint16_t>(sizeof(rules) / sizeof(rules[0]));
        ruleCount = page.ruleCount < cap ? page.ruleCount : cap;
        for (uint16_t r = 0; r < ruleCount; ++r) rules[r] = page.rules[r];
      }
      return true;
    }
    bool captured = false;
    uint16_t ruleCount = 0;
    uint32_t pageIndex = 0;
    uint32_t charStart = 0;
    PageRule rules[16];
  } direct;
  {
    const size_t marked = scratch.mark();
    const ZipEntry* entry = book.zip().find("OEBPS/text/ch9.hr.xhtml");
    CHECK(entry != nullptr);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name, params, scratch, direct,
                                                    nullptr)),
             static_cast<int>(BookStatus::Ok));
    scratch.release(marked);
  }
  CHECK(direct.captured);
  CHECK(direct.ruleCount > 0);

  // Build the cache for the same chapter, then read the rule page back.
  const uint32_t hash = layoutGenerationHash(params, /*fontFingerprint=*/1);
  char name[64];
  CHECK(pageCacheName(0, hash, name, sizeof(name)));
  const size_t marked = scratch.mark();
  PageCacheWriter writer;
  CHECK(writer.begin(cache, name, hash, scratch));
  const ZipEntry* entry = book.zip().find("OEBPS/text/ch9.hr.xhtml");
  CHECK(entry != nullptr);
  uint32_t pages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name, params, scratch, writer,
                                                  &pages)),
           static_cast<int>(BookStatus::Ok));
  CHECK(writer.finish());
  scratch.release(marked);

  Arena cacheArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader reader;
  CHECK_EQ(static_cast<int>(reader.open(cache, name, hash, cacheArena)), static_cast<int>(BookStatus::Ok));
  CHECK_EQ(reader.pageCount(), pages);

  const size_t marked2 = scratch.mark();
  Page page{};
  CHECK_EQ(static_cast<int>(reader.readPage(direct.pageIndex, scratch, &page)),
           static_cast<int>(BookStatus::Ok));
  scratch.release(marked2);
  CHECK_EQ(page.ruleCount, direct.ruleCount);
  CHECK_EQ(page.charStart, direct.charStart);
  for (uint16_t r = 0; r < direct.ruleCount; ++r) {
    CHECK_EQ(page.rules[r].x, direct.rules[r].x);
    CHECK_EQ(page.rules[r].y, direct.rules[r].y);
    CHECK_EQ(page.rules[r].width, direct.rules[r].width);
    CHECK_EQ(page.rules[r].thicknessPx, direct.rules[r].thicknessPx);
  }
  cache.remove(name);
}

void testRubyRoundtrip(HostCacheStorage& cache) {
  HostFileSource source;
  CHECK(source.open(fixture("minimal.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)),
           static_cast<int>(BookStatus::Ok));

  FakeFont font;
  LayoutParams params = makeParams(font, 16);

  // Direct layout: capture the first page carrying ruby annotations.
  struct RubyPageSink : PageSink {
    bool onPage(const Page& page) override {
      if (rubyCount > 0 || captured) return true;
      if (page.rubyCount > 0) {
        captured = true;
        pageIndex = page.pageIndex;
        charStart = page.charStart;
        const uint16_t cap = static_cast<uint16_t>(sizeof(rubies) / sizeof(rubies[0]));
        rubyCount = page.rubyCount < cap ? page.rubyCount : cap;
        for (uint16_t r = 0; r < rubyCount; ++r) rubies[r] = page.rubies[r];
      }
      return true;
    }
    bool captured = false;
    uint16_t rubyCount = 0;
    uint32_t pageIndex = 0;
    uint32_t charStart = 0;
    PageRuby rubies[16];
    char textPool[16 * 1024];
    uint32_t poolLen = 0;
  } direct;
  {
    const size_t marked = scratch.mark();
    const ZipEntry* entry = book.zip().find("OEBPS/text/ch11.ruby.xhtml");
    CHECK(entry != nullptr);
    CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name, params, scratch, direct,
                                                    nullptr)),
             static_cast<int>(BookStatus::Ok));
    scratch.release(marked);
  }
  CHECK(direct.captured);
  CHECK(direct.rubyCount > 0);
  // Copy the texts out before the scratch release invalidates them.
  char texts[16][128];
  for (uint16_t r = 0; r < direct.rubyCount; ++r) {
    CHECK(strlen(direct.rubies[r].text) < sizeof(texts[0]));
    snprintf(texts[r], sizeof(texts[0]), "%s", direct.rubies[r].text);
  }

  // Build the cache for the same chapter, then read the ruby page back.
  const uint32_t hash = layoutGenerationHash(params, /*fontFingerprint=*/1);
  char name[64];
  CHECK(pageCacheName(0, hash, name, sizeof(name)));
  const size_t marked = scratch.mark();
  PageCacheWriter writer;
  CHECK(writer.begin(cache, name, hash, scratch));
  const ZipEntry* entry = book.zip().find("OEBPS/text/ch11.ruby.xhtml");
  CHECK(entry != nullptr);
  uint32_t pages = 0;
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name, params, scratch, writer,
                                                  &pages)),
           static_cast<int>(BookStatus::Ok));
  CHECK(writer.finish());
  scratch.release(marked);

  Arena cacheArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader reader;
  CHECK_EQ(static_cast<int>(reader.open(cache, name, hash, cacheArena)), static_cast<int>(BookStatus::Ok));
  CHECK_EQ(reader.pageCount(), pages);

  const size_t marked2 = scratch.mark();
  Page page{};
  CHECK_EQ(static_cast<int>(reader.readPage(direct.pageIndex, scratch, &page)),
           static_cast<int>(BookStatus::Ok));
  scratch.release(marked2);
  CHECK_EQ(page.rubyCount, direct.rubyCount);
  CHECK_EQ(page.charStart, direct.charStart);
  for (uint16_t r = 0; r < direct.rubyCount; ++r) {
    CHECK(std::strcmp(page.rubies[r].text, texts[r]) == 0);
    CHECK_EQ(page.rubies[r].x, direct.rubies[r].x);
    CHECK_EQ(page.rubies[r].baselineY, direct.rubies[r].baselineY);
    CHECK_EQ(page.rubies[r].sizePx, direct.rubies[r].sizePx);
  }
  cache.remove(name);
}

// End-to-end proof with the synthetic issue #360 book: open the real EPUB,
// lay out its short third spine into a cache, reopen that cache and read
// every page back. The fixture is generated by run.sh; no licensed book is
// ever checked into the repository.
void testIssue360SyntheticBook(HostCacheStorage& cache) {
  HostFileSource source;
  CHECK(source.open(fixture("issue360.epub")));
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  Book book;
  CHECK_EQ(static_cast<int>(book.open(source, bookArena, scratch)), static_cast<int>(BookStatus::Ok));
  CHECK_EQ(book.spineCount(), 81u);
  const ManifestItem* item = book.spineItem(2);
  CHECK(item != nullptr);
  const ZipEntry* entry = item != nullptr ? book.zip().find(item->href) : nullptr;
  CHECK(entry != nullptr);

  FakeFont font;
  const LayoutParams params = makeParams(font, 16);
  const uint32_t hash = layoutGenerationHash(params, /*fontFingerprint=*/1);
  char name[64];
  CHECK(pageCacheName(2, hash, name, sizeof(name)));

  uint32_t pages = 0;
  const size_t marked = scratch.mark();
  PageCacheWriter writer;
  CHECK(writer.begin(cache, name, hash, scratch));
  CHECK_EQ(static_cast<int>(ChapterLayout::layout(source, book.zip(), *entry, entry->name, params, scratch,
                                                  writer, &pages)),
           static_cast<int>(BookStatus::Ok));
  CHECK(writer.finish());
  CHECK(pages > 0);
  scratch.release(marked);

  Arena cacheArena(cacheBuf, sizeof(cacheBuf));
  PageCacheReader reader;
  CHECK_EQ(static_cast<int>(reader.open(cache, name, hash, cacheArena)), static_cast<int>(BookStatus::Ok));
  CHECK_EQ(reader.pageCount(), pages);

  uint32_t textChars = 0;
  uint32_t images = 0;
  uint32_t links = 0;
  uint32_t rules = 0;
  for (uint32_t p = 0; p < reader.pageCount(); ++p) {
    const size_t pageMark = scratch.mark();
    Page page{};
    CHECK_EQ(static_cast<int>(reader.readPage(p, scratch, &page)), static_cast<int>(BookStatus::Ok));
    for (uint16_t r = 0; r < page.runCount; ++r) textChars += page.runs[r].len;
    images += page.imageCount;
    links += page.linkCount;
    rules += page.ruleCount;
    scratch.release(pageMark);
  }
  CHECK(textChars > 1500);
  CHECK(images > 0);
  CHECK(links > 0);
  CHECK(rules > 0);
  cache.remove(name);
}

int main(int argc, char** argv) {
  if (argc < 4) {
    std::printf("usage: %s <fixtures-build-dir> <cache-dir> <hyph-en-us.fibh>\n", argv[0]);
    return 2;
  }
  fixturesDir = argv[1];
  HostCacheStorage cache(argv[2]);

  static uint8_t hyphBuf[96 * 1024];
  Hyphenator hyphenator;
  {
    FILE* f = std::fopen(argv[3], "rb");
    CHECK(f != nullptr);
    const size_t n = f != nullptr ? std::fread(hyphBuf, 1, sizeof(hyphBuf), f) : 0;
    if (f != nullptr) std::fclose(f);
    CHECK(hyphenator.init(hyphBuf, static_cast<uint32_t>(n)));
  }

  testOpenRejectsCorruptIndex(cache);
  testRoundtripAndStaleness(cache);
  testIssue360SyntheticBook(cache);
  testOpenReadCallCount(cache);
  testPositionMigration(cache);
  testPartialCacheAndMidBuildRead(cache);
  testHyphenFlagRoundtrip(cache, hyphenator);
  testRunAnchorRoundtrip(cache, hyphenator);
  testRuleRoundtrip(cache);
  testRubyRoundtrip(cache);

  std::printf("%d checks, %d failed\n", checksRun, checksFailed);
  return checksFailed == 0 ? 0 : 1;
}
