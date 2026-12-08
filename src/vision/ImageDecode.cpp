// Cross-platform image decoding for the Linux vision path. Windows keeps
// using WIC; this implementation is compiled only on POSIX.
#ifndef _WIN32

#include "vision/ImageDecode.hpp"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include <fstream>
#include <limits>
#include <stdexcept>

namespace aila::vision {
namespace {

void set_error(std::string* error_message, const std::string& text) {
    if (error_message) *error_message = text;
}

} // namespace

bool decode_image_rgb_from_memory(const uint8_t* data, size_t size,
                                  int& width, int& height,
                                  std::vector<uint8_t>& rgb,
                                  std::string* error_message) {
    width = 0;
    height = 0;
    rgb.clear();
    if (!data || size == 0) {
        set_error(error_message, "Image memory data is empty");
        return false;
    }
    if (size > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        set_error(error_message, "Image is too large to decode");
        return false;
    }

    int channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(
        data, static_cast<int>(size), &width, &height, &channels, 3);
    if (!pixels || width <= 0 || height <= 0) {
        const char* reason = stbi_failure_reason();
        set_error(error_message, std::string("Image decode failed") +
                                     (reason ? std::string(": ") + reason : ""));
        return false;
    }

    const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 3u;
    rgb.assign(pixels, pixels + bytes);
    stbi_image_free(pixels);
    return true;
}

bool decode_image_rgb_from_file(const std::string& path,
                                int& width, int& height,
                                std::vector<uint8_t>& rgb,
                                std::string* error_message) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        set_error(error_message, "Image file does not exist: " + path);
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff length = file.tellg();
    if (length <= 0) {
        set_error(error_message, "Image file is empty: " + path);
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(static_cast<size_t>(length));
    file.read(reinterpret_cast<char*>(bytes.data()), length);
    if (!file) {
        set_error(error_message, "Failed reading image file: " + path);
        return false;
    }
    return decode_image_rgb_from_memory(bytes.data(), bytes.size(),
                                        width, height, rgb, error_message);
}

} // namespace aila::vision

#endif
