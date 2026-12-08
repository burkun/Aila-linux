// POSIX media worker client placeholder.
//
// The Windows server drives ASR/alignment/TTS/YOLO through the legacy v1
// WorkerProcess transport. That transport is Win32-specific, so the Linux
// server rejects media co-hosting explicitly instead of silently misbehaving.
// Text chat through InferenceClient/IPC v2 is fully supported.
#ifndef _WIN32

#include "server/MediaWorkerClient.hpp"

namespace aila::server {
namespace {

[[noreturn]] void unsupported() {
    throw MediaWorkerError(
        501, "unsupported_platform",
        "Media worker co-hosting requires the Windows build of AilaServer");
}

} // namespace

MediaWorkerClient::MediaWorkerClient(std::string modality,
                                     std::filesystem::path workerExecutable,
                                     std::filesystem::path modelDirectory,
                                     std::string expectedBuildId,
                                     int maxSeqLen,
                                     ServerLog& logger)
    : modality_(std::move(modality)),
      logSource_(modality_ == "diffusion_gemma" ? "worker:llm" : ("worker:" + modality_)),
      workerExecutable_(std::move(workerExecutable)),
      modelDirectory_(std::move(modelDirectory)),
      expectedBuildId_(std::move(expectedBuildId)),
      maxSeqLen_(maxSeqLen),
      logger_(logger) {}

MediaWorkerClient::~MediaWorkerClient() noexcept { Shutdown(); }

void MediaWorkerClient::Start(int) { unsupported(); }

void MediaWorkerClient::Shutdown() noexcept { ready_.store(false); }

void MediaWorkerClient::SetLogLevel(int) {}

void MediaWorkerClient::ApplyPendingLogLevelLocked() {}

bool MediaWorkerClient::IsReady() const noexcept { return false; }

bool MediaWorkerClient::IsHealthy() const { return false; }

std::string MediaWorkerClient::LastError() const {
    return "Media worker co-hosting is not available on this platform";
}

ipc::Frame MediaWorkerClient::RequestLocked(std::string, std::string, std::vector<std::byte>,
                                            std::chrono::milliseconds) {
    unsupported();
}

AsrResult MediaWorkerClient::Transcribe(std::string_view, std::string_view, std::string_view,
                                        std::string_view, float, int, std::optional<double>) {
    unsupported();
}

AlignResult MediaWorkerClient::Align(std::string_view, std::string_view, std::string_view,
                                     std::string_view) {
    unsupported();
}

TtsResult MediaWorkerClient::Synthesize(const TtsRequestParams&) { unsupported(); }

std::vector<VisionDetection> MediaWorkerClient::DetectEncoded(std::string_view, float, int) {
    unsupported();
}

DiffusionChatResult MediaWorkerClient::GenerateMessagesStream(
    std::string_view, const DiffusionChatParams&, const std::function<bool(std::string_view)>&,
    const std::function<bool()>&, std::chrono::milliseconds) {
    unsupported();
}

} // namespace aila::server

#endif
