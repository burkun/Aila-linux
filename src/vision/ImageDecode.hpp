#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace aila::vision {

// Decode a PNG/JPEG/BMP/GIF image into tightly packed RGB888, top-down.
bool decode_image_rgb_from_memory(const uint8_t* data, size_t size,
                                  int& width, int& height,
                                  std::vector<uint8_t>& rgb,
                                  std::string* error_message);

bool decode_image_rgb_from_file(const std::string& path,
                                int& width, int& height,
                                std::vector<uint8_t>& rgb,
                                std::string* error_message);

} // namespace aila::vision
