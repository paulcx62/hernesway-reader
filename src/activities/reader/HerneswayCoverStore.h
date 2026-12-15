#pragma once

#include <string>

// Reader-side storage of the embedded cover in the book's cache folder (used by
// HerneswayCover for Home, and by the reader to write it). Kept apart from
// HerneswayCover.h, which Home and util include.
namespace hernesway_cover::store {

std::string stampPath(const std::string& bookPath);
std::string imagePath(const std::string& bookPath, bool png);
// Writes `bytes` as the cover copy, then the stamp. Removes the old stamp first,
// so a cut-off copy is never taken for a complete one. True when all is written.
// Forgets the cover copy (removes the stamp), so Home falls back to a companion image.
void forget(const std::string& bookPath);
bool install(const std::string& bookPath, const uint8_t* bytes, size_t len, bool png, const std::string& shaHex);

}  // namespace hernesway_cover::store
