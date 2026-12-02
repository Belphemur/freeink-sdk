// Host tests for the DecryptingBookSource seam and the encrypted-manifest
// gate. Run with test/host/run.sh.

#include <BookCatalog.h>
#include <DecryptingBookSource.h>
#include <FreeInkBook.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int checksRun = 0;
int checksFailed = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    ++checksRun;                                                          \
    if (!(cond)) {                                                        \
      ++checksFailed;                                                     \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);         \
    }                                                                     \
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

class RawSource : public BookSource {
 public:
  std::vector<uint8_t> bytes;
  bool fail = false;
  int calls = 0;

  bool load(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (f == nullptr) return false;
    std::fseek(f, 0, SEEK_END);
    bytes.resize(static_cast<size_t>(std::ftell(f)));
    std::rewind(f);
    const size_t got = std::fread(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    bytes.resize(got);
    return true;
  }

  int32_t readAt(uint64_t offset, void* dst, uint32_t len) override {
    ++calls;
    if (fail) return -1;
    if (offset >= bytes.size()) return 0;
    const size_t amount = len < bytes.size() - offset ? len : bytes.size() - offset;
    std::memcpy(dst, bytes.data() + offset, amount);
    return static_cast<int32_t>(amount);
  }

  uint64_t size() const override { return bytes.size(); }
};

struct XorCtx {
  uint8_t mask = 0xA5;
  bool fail = false;
  int calls = 0;
  uint64_t offsets[8] = {};
  uint32_t lens[8] = {};
};

bool xorDecrypt(void* opaque, uint64_t offset, uint32_t len, uint8_t* buf) {
  auto* ctx = static_cast<XorCtx*>(opaque);
  if (ctx->calls < 8) {
    ctx->offsets[ctx->calls] = offset;
    ctx->lens[ctx->calls] = len;
  }
  ++ctx->calls;
  if (ctx->fail) return false;
  for (uint32_t i = 0; i < len; ++i) buf[i] ^= static_cast<uint8_t>(ctx->mask + offset + i);
  return true;
}

bool identityDecrypt(void*, uint64_t, uint32_t, uint8_t*) { return true; }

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
    write_ = std::fopen(path(name), "wb");
    return write_ != nullptr;
  }
  bool write(const void* data, uint32_t len) override {
    return write_ != nullptr && std::fwrite(data, 1, len, write_) == len;
  }
  bool endWrite() override {
    if (write_ == nullptr) return false;
    const bool ok = std::fclose(write_) == 0;
    write_ = nullptr;
    return ok;
  }

 private:
  const char* path(const char* name) {
    std::snprintf(pathBuf_, sizeof(pathBuf_), "%s/%s", dir_, name);
    return pathBuf_;
  }
  const char* dir_;
  char pathBuf_[1024] = {};
  FILE* write_ = nullptr;
};

char fixturePath[1024];
const char* fixture(const char* dir, const char* name) {
  std::snprintf(fixturePath, sizeof(fixturePath), "%s/%s", dir, name);
  return fixturePath;
}

void testPassThrough(const char* fixtures) {
  RawSource raw;
  CHECK(raw.load(fixture(fixtures, "minimal.epub")));

  DecryptingBookSource plain(raw, nullptr);
  uint8_t a[64] = {};
  uint8_t b[64] = {};
  CHECK_EQ(plain.size(), raw.size());
  CHECK_EQ(plain.readAt(7, a, sizeof(a)), static_cast<int32_t>(sizeof(a)));
  CHECK_EQ(raw.readAt(7, b, sizeof(b)), static_cast<int32_t>(sizeof(b)));
  CHECK(std::memcmp(a, b, sizeof(a)) == 0);
  const int rawCalls = raw.calls;
  CHECK_EQ(plain.readAt(raw.size() - 3, a, sizeof(a)), 3);
  CHECK_EQ(raw.calls - rawCalls, 1);
}

void testDecryptWindows() {
  RawSource raw;
  for (uint32_t i = 0; i < 128; ++i) raw.bytes.push_back(static_cast<uint8_t>(i));
  XorCtx ctx;
  DecryptingBookSource source(raw, xorDecrypt, &ctx);

  uint8_t buf[32] = {};
  CHECK_EQ(source.readAt(0, buf, 16), 16);
  for (uint32_t i = 0; i < 16; ++i) CHECK_EQ(buf[i], static_cast<uint8_t>(i ^ (0xA5 + i)));
  CHECK_EQ(source.readAt(17, buf, 14), 14);
  for (uint32_t i = 0; i < 14; ++i) {
    CHECK_EQ(buf[i], static_cast<uint8_t>((17 + i) ^ (0xA5 + 17 + i)));
  }
  CHECK_EQ(source.readAt(64, buf, sizeof(buf)), 32);
  for (uint32_t i = 0; i < sizeof(buf); ++i) {
    CHECK_EQ(buf[i], static_cast<uint8_t>((64 + i) ^ (0xA5 + 64 + i)));
  }
  CHECK_EQ(ctx.calls, 3);
  CHECK_EQ(ctx.offsets[0], 0u);
  CHECK_EQ(ctx.lens[0], 16u);
  CHECK_EQ(ctx.offsets[1], 17u);
  CHECK_EQ(ctx.lens[1], 14u);
  CHECK_EQ(ctx.offsets[2], 64u);
  CHECK_EQ(ctx.lens[2], 32u);
  CHECK_EQ(source.size(), raw.size());

  const int beforeRawCalls = raw.calls;
  CHECK_EQ(source.readAt(128, buf, sizeof(buf)), 0);
  CHECK_EQ(raw.calls - beforeRawCalls, 1);
  CHECK_EQ(ctx.calls, 3);  // no callback for a short read of zero bytes

  ctx.fail = true;
  CHECK_EQ(source.readAt(0, buf, 16), -1);
  raw.fail = true;
  const int beforeFailedCalls = ctx.calls;
  CHECK_EQ(source.readAt(0, buf, 16), -1);
  CHECK_EQ(ctx.calls, beforeFailedCalls);  // raw I/O failure never reaches the callback
}

void testEncryptedManifestGate(const char* fixtures, const char* cacheDir) {
  RawSource raw;
  CHECK(raw.load(fixture(fixtures, "encrypted.epub")));

  uint8_t bookBuf[64 * 1024];
  uint8_t scratchBuf[256 * 1024];
  {
    Arena bookArena(bookBuf, sizeof(bookBuf));
    Arena scratch(scratchBuf, sizeof(scratchBuf));
    Book book;
    CHECK_EQ(static_cast<int>(book.open(raw, bookArena, scratch)), static_cast<int>(BookStatus::Encrypted));
  }
  DecryptingBookSource decrypted(raw, identityDecrypt);
  {
    Arena bookArena(bookBuf, sizeof(bookBuf));
    Arena scratch(scratchBuf, sizeof(scratchBuf));
    Book book;
    CHECK_EQ(static_cast<int>(book.open(decrypted, bookArena, scratch)), static_cast<int>(BookStatus::Ok));
    CHECK(std::strcmp(book.metadata().title, "The Test Book") == 0);
  }

  HostCacheStorage cache(cacheDir);
  cache.remove("seam_catalog.fibc");
  {
    Arena scratch(scratchBuf, sizeof(scratchBuf));
    CHECK_EQ(static_cast<int>(BookCatalog::build(raw, cache, scratch)), static_cast<int>(BookStatus::Encrypted));
  }
  {
    Arena scratch(scratchBuf, sizeof(scratchBuf));
    CHECK_EQ(static_cast<int>(BookCatalog::build(decrypted, cache, scratch)), static_cast<int>(BookStatus::Ok));
  }
  // The cache was built through a decrypting source: a raw reopen must fail
  // closed even though the container fingerprint still matches.
  {
    Arena rawBookArena(bookBuf, sizeof(bookBuf));
    Arena rawScratch(scratchBuf, sizeof(scratchBuf));
    BookCatalog rawCatalog;
    CHECK_EQ(static_cast<int>(rawCatalog.open(raw, cache, rawBookArena, rawScratch)),
             static_cast<int>(BookStatus::Encrypted));
  }
  Arena bookArena(bookBuf, sizeof(bookBuf));
  Arena scratch(scratchBuf, sizeof(scratchBuf));
  BookCatalog catalog;
  CHECK_EQ(static_cast<int>(catalog.open(decrypted, cache, bookArena, scratch)), static_cast<int>(BookStatus::Ok));
  CHECK_EQ(catalog.spineCount(), 11u);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: test_decrypting_source <fixtures> <cache-dir>\n");
    return 2;
  }
  testPassThrough(argv[1]);
  testDecryptWindows();
  testEncryptedManifestGate(argv[1], argv[2]);
  std::printf("%d checks, %d failed\n", checksRun, checksFailed);
  return checksFailed == 0 ? 0 : 1;
}
