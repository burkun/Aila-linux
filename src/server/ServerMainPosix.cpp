// POSIX entry point for AilaServer (OpenAI-compatible HTTP/SSE server).
#ifndef _WIN32

#include "server/HttpServer.hpp"
#include "server/ServerConfig.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <vector>

#include <unistd.h>

#ifndef AILA_WORKER_BUILD_ID
#error "The ordinary C++ server requires the expected Worker build identity"
#endif

namespace {

std::atomic<bool> stopRequested{false};

void OnSignal(int) { stopRequested.store(true); }

} // namespace

int main(int argc, char** argv) {
    try {
        const auto pristineEnv = aila::server::CaptureEnvironmentBlock();
        (void)pristineEnv;
        aila::server::ServerOptions options;
        options.expectedBuildId = AILA_WORKER_BUILD_ID;

        const auto parsed = aila::server::ParseServerCliArgs(argc, argv, options);
        if (parsed.helpRequested) {
            std::cout << aila::server::ServerCliUsage();
            return 0;
        }
        aila::server::ResolveServerStartupOptions(parsed, options);

        struct sigaction action {};
        action.sa_handler = OnSignal;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, nullptr);
        sigaction(SIGTERM, &action, nullptr);
        std::signal(SIGPIPE, SIG_IGN);

        bool restartRequested = false;
        const int result = aila::server::RunHttpServer(options, stopRequested, &restartRequested);

        if (restartRequested && result == 0) {
            std::error_code ec;
            const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
            if (ec) {
                std::cerr << "AilaServer: failed to resolve executable path for restart\n";
                return 1;
            }
            std::cout.flush();
            std::cerr.flush();
            ::execv(self.c_str(), argv);
            std::perror("AilaServer: execv restart failed");
            return 1;
        }
        return result;
    } catch (const std::invalid_argument& error) {
        std::cerr << "AilaServer: " << error.what() << "\nTry 'AilaServer --help' for usage information.\n";
        return 1;
    } catch (const std::exception& error) {
        std::cerr << "AilaServer: " << error.what() << '\n';
        return 1;
    }
}

#endif
