#pragma once

#include <string>

// Cover thumbnails for Hernesway books (.hwb) on Home. The cover is an image
// beside the book with the same name (<name>.jpg/.jpeg/.png/.bmp) or cover.*,
// found the same way as a text book's companion cover.
namespace hernesway_cover {

// The book's cache folder (/.crosspoint/hwb_<hash>), cleared with CrossPoint's book caches.
std::string cacheDir(const std::string& bookPath);
// The thumbnail path template, with [HEIGHT] for the size Home asks for.
std::string thumbTemplate(const std::string& bookPath);
// True when there is an image beside the book to make a cover from.
bool hasImage(const std::string& bookPath);
// Makes the thumbnail at `height` from the companion image. False when there
// is no image or it can't be converted.
bool makeThumb(const std::string& bookPath, int height);

}  // namespace hernesway_cover
