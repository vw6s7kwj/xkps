#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <algorithm>
#include <vector>

#if defined(_WIN32)
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #pragma comment(lib, "ws2_32.lib")
  using SocketHandle = SOCKET;
  constexpr SocketHandle INVALID_SOCK = INVALID_SOCKET;
  inline void closeSocket(SocketHandle s) { closesocket(s); }
  static bool initNetwork() {
      WSADATA wsa{};
      return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  }
  static void cleanupNetwork() { WSACleanup(); }
#else
  #include <arpa/inet.h>
  #include <cerrno>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <sys/socket.h>
  #include <unistd.h>
  using SocketHandle = int;
  constexpr SocketHandle INVALID_SOCK = -1;
  inline void closeSocket(SocketHandle s) { ::close(s); }
  static bool initNetwork() { return true; }
  static void cleanupNetwork() {}
#endif

/**
 * High-speed, resilient TCP/stream downloader helper.
 * Fixed for safe startup on PS4/Orbis (XKPS) and desktop:
 *  - No blocking accept() on the main/UI thread
 *  - Heap-allocated buffers (avoids stack overflow)
 *  - Safe socket buffer fallback (tries 4MB -> 2MB -> 512KB -> 256KB)
 *  - Clean cancellation & shutdown without hanging on splash screen
 */
class FastDownloader {
public:
    struct Config {
        size_t bufferSizeBytes   = 256 * 1024;      // 256 KB chunk buffer
        int    socketRecvBufSize = 2 * 1024 * 1024; // 2 MB OS receive buffer (safe default)
        int    recvTimeoutSec    = 15;              // Timeout for high-load bursts
        int    maxRetries        = 5;               // Retries on transient errors
        bool   usePartFile       = true;            // Write to .part then rename
        uint64_t expectedSize    = 0;               // 0 = unknown size
    };

    using ProgressCallback = std::function<void(uint64_t downloadedBytes, uint64_t expectedBytes, double speedMBps)>;
    using CompletionCallback = std::function<void(bool success, const std::string& message)>;

    FastDownloader() = default;
    ~FastDownloader() { stop(); }

    FastDownloader(const FastDownloader&) = delete;
    FastDownloader& operator=(const FastDownloader&) = delete;

    static void tuneSocket(SocketHandle sock, const Config& cfg) {
        if (sock == INVALID_SOCK) return;

        int nodelay = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

        // Safe fallback chain for constrained kernels (like PS4/Orbis)
        const int candidates[] = {
            cfg.socketRecvBufSize,
            2 * 1024 * 1024,
            1 * 1024 * 1024,
            512 * 1024,
            256 * 1024
        };
        for (int rcvbuf : candidates) {
            if (rcvbuf <= 0) continue;
            if (setsockopt(sock, SOL_SOCKET, SO_RCVBUF,
                           reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf)) == 0) {
                break;
            }
        }

#if defined(_WIN32)
        DWORD timeoutMs = static_cast<DWORD>(cfg.recvTimeoutSec * 1000);
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
#else
        struct timeval tv{};
        tv.tv_sec = cfg.recvTimeoutSec;
        tv.tv_usec = 0;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }

    bool receiveToFile(SocketHandle sock,
                       const std::string& outputPath,
                       const Config& cfg,
                       ProgressCallback onProgress = nullptr,
                       std::string* outError = nullptr) {
        if (sock == INVALID_SOCK) {
            if (outError) *outError = "Invalid socket handle.";
            return false;
        }

        tuneSocket(sock, cfg);

        const std::string tempPath = cfg.usePartFile ? (outputPath + ".part") : outputPath;
        FILE* fp = std::fopen(tempPath.c_str(), "wb");
        if (!fp) {
            if (outError) *outError = "Failed to open output file: " + tempPath;
            return false;
        }

        // Allocate buffers on the heap to avoid stack overflow on consoles
        std::vector<char> ioBuf(cfg.bufferSizeBytes);
        std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

        std::vector<char> netBuf(cfg.bufferSizeBytes);

        uint64_t totalBytes = 0;
        int retries = 0;
        auto startTime = std::chrono::steady_clock::now();
        auto lastReport = startTime;

        cancelFlag_.store(false);
        running_.store(true);

        while (!cancelFlag_.load()) {
            long n = ::recv(sock, netBuf.data(), static_cast<int>(netBuf.size()), 0);

            if (n > 0) {
                retries = 0;
                size_t written = std::fwrite(netBuf.data(), 1, static_cast<size_t>(n), fp);
                if (written != static_cast<size_t>(n)) {
                    if (outError) *outError = "Disk write error (storage full or I/O failure).";
                    std::fclose(fp);
                    running_.store(false);
                    return false;
                }
                totalBytes += static_cast<uint64_t>(n);

                auto now = std::chrono::steady_clock::now();
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastReport).count();
                if (onProgress && elapsedMs >= 250) {
                    double totalSec = std::chrono::duration<double>(now - startTime).count();
                    double speedMBps = (totalSec > 0.0)
                        ? (static_cast<double>(totalBytes) / (1024.0 * 1024.0)) / totalSec
                        : 0.0;
                    onProgress(totalBytes, cfg.expectedSize, speedMBps);
                    lastReport = now;
                }

                if (cfg.expectedSize > 0 && totalBytes >= cfg.expectedSize) {
                    break;
                }
            } else if (n == 0) {
                break;
            } else {
                bool transient = false;
#if !defined(_WIN32)
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    transient = true;
                }
#else
                int err = WSAGetLastError();
                if (err == WSAEINTR || err == WSAEWOULDBLOCK || err == WSAETIMEDOUT) {
                    transient = true;
                }
#endif
                if (transient && retries < cfg.maxRetries) {
                    ++retries;
                    continue;
                }
                if (outError) *outError = "Socket recv failed or timed out after retries.";
                std::fclose(fp);
                running_.store(false);
                return false;
            }
        }

        std::fflush(fp);
        std::fclose(fp);
        running_.store(false);

        if (cancelFlag_.load()) {
            if (outError) *outError = "Download cancelled.";
            return false;
        }

        if (cfg.expectedSize > 0 && totalBytes != cfg.expectedSize) {
            if (outError) {
                *outError = "Size mismatch: expected " + std::to_string(cfg.expectedSize) +
                            " bytes, got " + std::to_string(totalBytes) + " bytes.";
            }
            return false;
        }

        if (cfg.usePartFile) {
            std::remove(outputPath.c_str());
            if (std::rename(tempPath.c_str(), outputPath.c_str()) != 0) {
                if (outError) *outError = "Failed to finalize .part file.";
                return false;
            }
        }

        if (onProgress) {
            auto now = std::chrono::steady_clock::now();
            double totalSec = std::chrono::duration<double>(now - startTime).count();
            double speedMBps = (totalSec > 0.0)
                ? (static_cast<double>(totalBytes) / (1024.0 * 1024.0)) / totalSec
                : 0.0;
            onProgress(totalBytes, cfg.expectedSize, speedMBps);
        }

        return true;
    }

    void startAsync(SocketHandle sock,
                    const std::string& outputPath,
                    const Config& cfg,
                    ProgressCallback onProgress,
                    CompletionCallback onComplete) {
        stop();
        worker_ = std::thread([this, sock, outputPath, cfg, onProgress, onComplete]() {
            std::string err;
            bool ok = receiveToFile(sock, outputPath, cfg, onProgress, &err);
            if (onComplete) {
                onComplete(ok, ok ? "Download completed successfully." : err);
            }
        });
    }

    void cancel() { cancelFlag_.store(true); }

    void stop() {
        cancelFlag_.store(true);
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    bool isRunning() const { return running_.load(); }

private:
    std::atomic<bool> cancelFlag_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

namespace {

constexpr int SERVER_PORT = 12800;

inline void notify(const std::string& msg) {
    std::cout << "[NOTIFY] " << msg << std::endl;
}

inline std::string localIp() {
    SocketHandle sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock == INVALID_SOCK) return "127.0.0.1";

    // Set a short timeout so localIp() never hangs at startup if offline
#if defined(_WIN32)
    DWORD timeoutMs = 1000;
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
#else
    struct timeval tv{};
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif

    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(53);
    ::inet_pton(AF_INET, "8.8.8.8", &remote.sin_addr);

    if (::connect(sock, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) != 0) {
        closeSocket(sock);
        return "127.0.0.1";
    }

    sockaddr_in local{};
#if defined(_WIN32)
    int len = sizeof(local);
#else
    socklen_t len = sizeof(local);
#endif
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&local), &len) != 0) {
        closeSocket(sock);
        return "127.0.0.1";
    }

    char buf[INET_ADDRSTRLEN] = {};
    ::inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf));
    closeSocket(sock);
    return std::string(buf);
}

SocketHandle createServerSocket(int port, const FastDownloader::Config& cfg) {
    SocketHandle serverSock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (serverSock == INVALID_SOCK) return INVALID_SOCK;

    int opt = 1;
    setsockopt(serverSock, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&opt), sizeof(opt));

    FastDownloader::tuneSocket(serverSock, cfg);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<uint16_t>(port));

    if (::bind(serverSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closeSocket(serverSock);
        return INVALID_SOCK;
    }

    if (::listen(serverSock, 4) != 0) {
        closeSocket(serverSock);
        return INVALID_SOCK;
    }

    return serverSock;
}

} // namespace

int main() {
    if (!initNetwork()) {
        std::cerr << "Failed to initialize network stack." << std::endl;
        return 1;
    }

    FastDownloader::Config cfg;
    cfg.bufferSizeBytes   = 256 * 1024;      // 256 KB read/write chunk buffer
    cfg.socketRecvBufSize = 2 * 1024 * 1024; // 2 MB with automatic fallback
    cfg.recvTimeoutSec    = 15;              // Safe timeout for high-load bursts
    cfg.maxRetries        = 5;               // Retry transient EINTR/EAGAIN errors
    cfg.usePartFile       = true;            // Write safely to .part then rename
    cfg.expectedSize      = 0;

    SocketHandle serverSock = createServerSocket(SERVER_PORT, cfg);
    if (serverSock == INVALID_SOCK) {
        notify("Failed to bind/listen on port " + std::to_string(SERVER_PORT));
        cleanupNetwork();
        return 1;
    }

    notify("Listening on " + localIp() + ":" + std::to_string(SERVER_PORT) + " (High-Speed Safe Mode)");

    std::atomic<bool> quit{false};
    std::atomic<bool> downloadActive{false};
    FastDownloader downloader;

    // Move accept() onto a background thread so the main/UI thread NEVER freezes on the splash screen
    std::thread acceptThread([&]() {
        while (!quit.load()) {
            sockaddr_in clientAddr{};
#if defined(_WIN32)
            int clientLen = sizeof(clientAddr);
#else
            socklen_t clientLen = sizeof(clientAddr);
#endif
            SocketHandle clientSock = ::accept(serverSock, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
            if (clientSock == INVALID_SOCK) {
                if (quit.load()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }

            const std::string outputPath = "received_file.bin";
            downloadActive.store(true);
            notify("Client connected. Starting fast download...");

            downloader.startAsync(
                clientSock,
                outputPath,
                cfg,
                [](uint64_t downloaded, uint64_t total, double speedMBps) {
                    double downloadedMB = static_cast<double>(downloaded) / (1024.0 * 1024.0);
                    if (total > 0) {
                        double pct = (static_cast<double>(downloaded) * 100.0) / static_cast<double>(total);
                        std::printf("\rProgress: %.1f%% (%.2f MB) | Speed: %.2f MB/s", pct, downloadedMB, speedMBps);
                    } else {
                        std::printf("\rDownloaded: %.2f MB | Speed: %.2f MB/s", downloadedMB, speedMBps);
                    }
                    std::fflush(stdout);
                },
                [clientSock, &downloadActive](bool success, const std::string& message) {
                    std::cout << std::endl;
                    notify(success ? ("Completed: " + message) : ("Error: " + message));
                    closeSocket(clientSock);
                    downloadActive.store(false);
                }
            );

            // Wait for current transfer to finish before accepting next
            while (downloadActive.load() && !quit.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    });

    // Main/UI loop stays 100% responsive immediately after startup
    while (!quit.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(16)); // ~60 Hz frame pacing
    }

    quit.store(true);
    downloader.stop();
    closeSocket(serverSock);
    if (acceptThread.joinable()) {
        acceptThread.join();
    }
    cleanupNetwork();
    return 0;
}
