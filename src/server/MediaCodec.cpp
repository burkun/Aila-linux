// Platform-neutral audio/vision helpers shared by the Windows and POSIX
// media worker clients.
#include "server/MediaWorkerClient.hpp"

#include <simdjson.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace aila::server {
namespace {

uint16_t ReadLe16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t ReadLe32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void AppendLe16(std::string& out, uint16_t v) {
    out.push_back(static_cast<char>(v & 0xff));
    out.push_back(static_cast<char>((v >> 8) & 0xff));
}

void AppendLe32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xff));
    out.push_back(static_cast<char>((v >> 8) & 0xff));
    out.push_back(static_cast<char>((v >> 16) & 0xff));
    out.push_back(static_cast<char>((v >> 24) & 0xff));
}

int16_t FloatToPcm16(float sample) noexcept {
    if (!std::isfinite(sample)) return 0;
    const float clamped = std::clamp(sample, -1.0f, 1.0f);
    const long rounded = std::lround(clamped * 32767.0f);
    return static_cast<int16_t>(std::clamp<long>(rounded, -32768L, 32767L));
}

} // namespace

std::string EncodePcm16BytesFromFloat(const float* samples, size_t sampleCount) {
    std::string pcm;
    pcm.reserve(sampleCount * sizeof(int16_t));
    for (size_t i = 0; i < sampleCount; ++i) {
        const int16_t s = FloatToPcm16(samples ? samples[i] : 0.0f);
        AppendLe16(pcm, static_cast<uint16_t>(s));
    }
    return pcm;
}

std::string EncodePcm16WavFromFloat(const float* samples, size_t sampleCount,
                                    uint32_t sampleRate, uint16_t channels) {
    const std::string pcm = EncodePcm16BytesFromFloat(samples, sampleCount);
    const uint32_t dataSize = static_cast<uint32_t>(pcm.size());
    const uint32_t riffSize = 36u + dataSize;
    const uint16_t bitsPerSample = 16;
    const uint16_t blockAlign = static_cast<uint16_t>(channels * (bitsPerSample / 8));
    const uint32_t byteRate = sampleRate * blockAlign;

    std::string wav;
    wav.reserve(44 + pcm.size());
    wav.append("RIFF", 4);
    AppendLe32(wav, riffSize);
    wav.append("WAVE", 4);
    wav.append("fmt ", 4);
    AppendLe32(wav, 16); // PCM fmt chunk size
    AppendLe16(wav, 1);  // WAVE_FORMAT_PCM
    AppendLe16(wav, channels);
    AppendLe32(wav, sampleRate);
    AppendLe32(wav, byteRate);
    AppendLe16(wav, blockAlign);
    AppendLe16(wav, bitsPerSample);
    wav.append("data", 4);
    AppendLe32(wav, dataSize);
    wav.append(pcm);
    return wav;
}

std::string NormalizeWavBytesToPcm16(std::string_view wavBytes, bool rawPcmOnly) {
    if (wavBytes.size() < 44 ||
        wavBytes.substr(0, 4) != "RIFF" ||
        wavBytes.substr(8, 4) != "WAVE") {
        return std::string(wavBytes);
    }
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(wavBytes.data());
    size_t offset = 12;
    uint16_t audioFormat = 0;
    uint16_t channels = 1;
    uint32_t sampleRate = 24000;
    uint16_t bitsPerSample = 16;
    bool hasFmt = false;
    std::string_view dataChunk;

    while (offset + 8 <= wavBytes.size()) {
        const std::string_view chunkId(wavBytes.data() + offset, 4);
        const uint32_t chunkSize = ReadLe32(ptr + offset + 4);
        offset += 8;
        if (offset + chunkSize > wavBytes.size()) {
            break;
        }
        if (chunkId == "fmt " && chunkSize >= 16) {
            audioFormat = ReadLe16(ptr + offset);
            channels = ReadLe16(ptr + offset + 2);
            sampleRate = ReadLe32(ptr + offset + 4);
            bitsPerSample = ReadLe16(ptr + offset + 14);
            hasFmt = true;
        } else if (chunkId == "data") {
            dataChunk = wavBytes.substr(offset, chunkSize);
        }
        offset += chunkSize + (chunkSize & 1u);
    }

    if (!hasFmt || dataChunk.empty()) {
        return std::string(wavBytes);
    }
    if (audioFormat == 1 && bitsPerSample == 16) {
        return rawPcmOnly ? std::string(dataChunk) : std::string(wavBytes);
    }
    if (audioFormat == 3 && bitsPerSample == 32 && (dataChunk.size() % sizeof(float) == 0)) {
        const size_t sampleCount = dataChunk.size() / sizeof(float);
        std::vector<float> samples(sampleCount);
        std::memcpy(samples.data(), dataChunk.data(), dataChunk.size());
        if (rawPcmOnly) {
            return EncodePcm16BytesFromFloat(samples.data(), samples.size());
        }
        return EncodePcm16WavFromFloat(samples.data(), samples.size(), sampleRate, channels);
    }
    return std::string(wavBytes);
}

bool DecodeBase64Strict(std::string_view input, std::string& output) {
    output.clear();
    static constexpr int kInvalid = -1;
    static constexpr int kPad = -2;
    auto decodeChar = [](unsigned char ch) noexcept -> int {
        if (ch >= 'A' && ch <= 'Z') return ch - 'A';
        if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
        if (ch >= '0' && ch <= '9') return ch - '0' + 52;
        if (ch == '+') return 62;
        if (ch == '/') return 63;
        if (ch == '=') return kPad;
        return kInvalid;
    };

    std::string cleaned;
    cleaned.reserve(input.size());
    for (const unsigned char ch : input) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
        cleaned.push_back(static_cast<char>(ch));
    }
    if (cleaned.empty() || (cleaned.size() % 4) != 0) {
        return false;
    }

    output.reserve((cleaned.size() / 4) * 3);
    for (size_t i = 0; i < cleaned.size(); i += 4) {
        const int a = decodeChar(static_cast<unsigned char>(cleaned[i]));
        const int b = decodeChar(static_cast<unsigned char>(cleaned[i + 1]));
        const int c = decodeChar(static_cast<unsigned char>(cleaned[i + 2]));
        const int d = decodeChar(static_cast<unsigned char>(cleaned[i + 3]));
        if (a < 0 || b < 0 || c == kInvalid || d == kInvalid) return false;
        if (c == kPad && d != kPad) return false;
        if ((c == kPad || d == kPad) && (i + 4 != cleaned.size())) return false;

        const uint32_t triple = (static_cast<uint32_t>(a) << 18) |
                                (static_cast<uint32_t>(b) << 12) |
                                (static_cast<uint32_t>(c == kPad ? 0 : c) << 6) |
                                static_cast<uint32_t>(d == kPad ? 0 : d);
        output.push_back(static_cast<char>((triple >> 16) & 0xff));
        if (c != kPad) output.push_back(static_cast<char>((triple >> 8) & 0xff));
        if (d != kPad) output.push_back(static_cast<char>(triple & 0xff));
    }
    return true;
}

std::vector<VisionDetection> ParseDetectionResultJson(std::string_view payloadJson) {
    simdjson::dom::parser parser;
    simdjson::dom::element root;
    simdjson::dom::array arr;
    if (parser.parse(payloadJson.data(), payloadJson.size()).get(root) != simdjson::SUCCESS ||
        root["detections"].get_array().get(arr) != simdjson::SUCCESS) {
        throw MediaWorkerError(500, "worker_protocol_error", "Malformed vision detection payload from worker");
    }
    std::vector<VisionDetection> out;
    for (simdjson::dom::element elem : arr) {
        simdjson::dom::object obj;
        double x1 = 0, y1 = 0, x2 = 0, y2 = 0, conf = 0;
        int64_t classId = 0;
        std::string_view className;
        if (elem.get_object().get(obj) != simdjson::SUCCESS ||
            obj["x1"].get_double().get(x1) != simdjson::SUCCESS ||
            obj["y1"].get_double().get(y1) != simdjson::SUCCESS ||
            obj["x2"].get_double().get(x2) != simdjson::SUCCESS ||
            obj["y2"].get_double().get(y2) != simdjson::SUCCESS ||
            obj["confidence"].get_double().get(conf) != simdjson::SUCCESS ||
            obj["classId"].get_int64().get(classId) != simdjson::SUCCESS ||
            obj["className"].get_string().get(className) != simdjson::SUCCESS) {
            throw MediaWorkerError(500, "worker_protocol_error", "Malformed detection entry from worker");
        }
        VisionDetection det;
        det.x1 = static_cast<float>(x1);
        det.y1 = static_cast<float>(y1);
        det.x2 = static_cast<float>(x2);
        det.y2 = static_cast<float>(y2);
        det.confidence = static_cast<float>(conf);
        det.classId = static_cast<int>(classId);
        det.className.assign(className.data(), className.size());
        out.push_back(std::move(det));
    }
    return out;
}

std::vector<AlignedItem> ParseAlignmentResultPayload(std::string_view payloadJson,
                                                     const std::vector<std::byte>& attachment) {
    simdjson::dom::parser parser;
    simdjson::dom::element root;
    simdjson::dom::object obj;
    uint64_t wordCount = 0;
    uint64_t textByteCount = 0;
    simdjson::dom::array words;
    if (parser.parse(payloadJson.data(), payloadJson.size()).get(root) != simdjson::SUCCESS ||
        root.get_object().get(obj) != simdjson::SUCCESS ||
        obj["wordCount"].get_uint64().get(wordCount) != simdjson::SUCCESS ||
        obj["textByteCount"].get_uint64().get(textByteCount) != simdjson::SUCCESS ||
        obj["words"].get_array().get(words) != simdjson::SUCCESS ||
        textByteCount != attachment.size()) {
        throw MediaWorkerError(500, "worker_protocol_error", "Malformed alignment result JSON from worker");
    }
    std::vector<AlignedItem> out;
    out.reserve(static_cast<size_t>(wordCount));
    for (simdjson::dom::element elem : words) {
        simdjson::dom::object itemObj;
        uint64_t textOffset = 0;
        uint64_t textBytes = 0;
        int64_t startMs = 0;
        int64_t endMs = 0;
        if (elem.get_object().get(itemObj) != simdjson::SUCCESS ||
            itemObj["textOffset"].get_uint64().get(textOffset) != simdjson::SUCCESS ||
            itemObj["textBytes"].get_uint64().get(textBytes) != simdjson::SUCCESS ||
            itemObj["startMs"].get_int64().get(startMs) != simdjson::SUCCESS ||
            itemObj["endMs"].get_int64().get(endMs) != simdjson::SUCCESS ||
            textOffset > attachment.size() ||
            textBytes > attachment.size() - textOffset) {
            throw MediaWorkerError(500, "worker_protocol_error", "Malformed alignment item from worker");
        }
        AlignedItem item;
        if (textBytes > 0) {
            item.text.assign(reinterpret_cast<const char*>(attachment.data() + textOffset),
                             static_cast<size_t>(textBytes));
        }
        item.startMs = static_cast<int>(startMs);
        item.endMs = static_cast<int>(endMs);
        out.push_back(std::move(item));
    }
    if (out.size() != static_cast<size_t>(wordCount)) {
        throw MediaWorkerError(500, "worker_protocol_error", "Alignment word count mismatch from worker");
    }
    return out;
}

} // namespace aila::server
