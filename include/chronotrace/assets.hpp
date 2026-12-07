// ChronoTrace - static frontend assets embedded into the binary.
//
// cmake/EmbedAssets.cmake turns every file of web/dist into a byte array in a
// generated source file (chronotrace_assets.cpp) that defines all(). The HTTP
// server serves them from memory, so the single executable is the whole
// product - no files to ship next to it.

#pragma once

#include <cstddef>
#include <span>
#include <string_view>

namespace chronotrace::assets {

struct Asset {
  std::string_view path;  // request path, e.g. "/index.html"
  std::string_view mime;  // Content-Type value
  const unsigned char* data;
  std::size_t size;
};

// Every embedded asset (empty when the dashboard has not been built).
[[nodiscard]] std::span<const Asset> all() noexcept;

// Looks up a request path. Query strings / fragments are ignored and "/" maps
// to "/index.html". Returns nullptr when there is no such asset.
[[nodiscard]] const Asset* find(std::string_view path) noexcept;

}  // namespace chronotrace::assets
