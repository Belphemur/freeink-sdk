#pragma once

// FreeInk SDK — byte-level decryption adapter for FreeInkBook sources.
//
// The engine reads ZIP windows through BookSource; a host that holds a
// content key can wrap its own source here so both the catalog and entry
// readers see plaintext while file offsets and size stay source-relative.
// Freestanding C++17 — no heap, exceptions, RTTI, or crypto library.

#include "BookStorage.h"

namespace freeink {
namespace book {

class DecryptingBookSource : public BookSource {
 public:
  // ctx is opaque and non-owning: the firmware-side object that supplied the
  // callback must outlive this adapter. Return false to fail the read.
  using DecryptFn = bool (*)(void* ctx, uint64_t offset, uint32_t len, uint8_t* buf);

  DecryptingBookSource(BookSource& raw, DecryptFn decrypt, void* ctx = nullptr)
      : raw_(&raw), decrypt_(decrypt), ctx_(ctx) {}

  int32_t readAt(uint64_t offset, void* dst, uint32_t len) override {
    const int32_t got = raw_->readAt(offset, dst, len);
    if (got <= 0 || decrypt_ == nullptr) return got;
    if (!decrypt_(ctx_, offset, static_cast<uint32_t>(got), static_cast<uint8_t*>(dst))) return -1;
    return got;
  }

  // Raw file size: ZIP offsets and FIBP cache layouts do not move.
  uint64_t size() const override { return raw_->size(); }

  // Book::open() only admits an encrypted manifest when reads can be decoded.
  bool decryptsContent() const override { return decrypt_ != nullptr; }

 private:
  BookSource* raw_;
  DecryptFn decrypt_;
  void* ctx_;
};

}  // namespace book
}  // namespace freeink
