#pragma once

// Minimal baseline JPEG encoder (JFIF, 4:4:4, standard Huffman tables) for
// the simulator's viewer streams. Dependency-free; not tuned for speed.

#include <cstdint>
#include <string>

namespace agent::glasses {

// rgb: width*height*3 bytes, row-major. quality 1..100. Empty on bad input.
std::string encode_jpeg(const std::uint8_t* rgb, int width, int height, int quality = 75);
// Same for 8-bit grayscale (one component).
std::string encode_jpeg_gray(const std::uint8_t* gray, int width, int height, int quality = 75);

// Standard base64 (RFC 4648) for embedding images in JSON requests.
std::string base64_encode(const std::string& bytes);

}  // namespace agent::glasses
