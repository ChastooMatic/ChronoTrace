#include "chronotrace/assets.hpp"

namespace chronotrace::assets {

const Asset* find(std::string_view path) noexcept {
  if (const auto cut = path.find_first_of("?#"); cut != std::string_view::npos) {
    path = path.substr(0, cut);
  }
  if (path.empty() || path == "/") path = "/index.html";
  for (const Asset& asset : all()) {
    if (asset.path == path) return &asset;
  }
  return nullptr;
}

}  // namespace chronotrace::assets
