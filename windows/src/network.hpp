#pragma once
#include "audio_renderer.hpp"
#include "crypto.hpp"
#include "video_decoder.hpp"

#include <winsock2.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nc {

struct ReceiverStats {
    bool connected = false;
    bool streaming = false;
    bool buffering = false;
    std::string peerFpShort;
    std::string localIp;
    std::string computerName;
    std::string hostId;
    std::string pin;
    std::string pairingUri;
    int width = 0;
    int height = 0;
    int fps = 0;
    int bitrateKbps = 0;
    int rttMs = 0;
    int targetBufferMs = 400;
    int audioBufMs = 0;
    int videoBufFrames = 0;
    int syncDeltaMs = 0;
    bool audioActive = false;
    std::string audioCodec;
    std::string hwStatus;
    int pairedCount = 0;
    int lockRemainingSec = 0;
};

class NetworkServer {
public:
    NetworkServer(VideoDecoder& video, AudioRenderer& audio, std::function<void()> onNewFrame);
    ~NetworkServer();

    bool start();
    void stop();

    void regeneratePin();
    void disconnectClient();
    void clearPairings();
    void cycleBufferMs();

    ReceiverStats getStats() const;

    static std::string detectPrimaryIp();
    static std::vector<std::string> getLocalBroadcastIps();
    static std::string getComputerNameUtf8();

private:
    void discoveryLoop();
    void acceptLoop();
    void handleClient(SOCKET sock);
    void mediaLoop(SessionKeys keys);
    void pacerLoop();
    bool sendControl(uint8_t msgType, const std::string& json);
    void requestKeyframe();
    void updatePairingUri();
    void resetClockAnchor();

    bool sendExact(SOCKET s, const uint8_t* data, size_t len);
    bool recvExact(SOCKET s, uint8_t* data, size_t len);

    VideoDecoder& video_;
    AudioRenderer& audio_;
    std::function<void()> onNewFrame_;

    IdentityKey identity_;
    std::string computerName_;
    std::string hostId_;
    std::string primaryIp_;

    std::atomic<bool> running_{ false };
    std::atomic<bool> clientConnected_{ false };
    std::atomic<bool> streaming_{ false };
    std::atomic<bool> mediaRunning_{ false };

    SOCKET discSock_ = INVALID_SOCKET;
    SOCKET tcpListen_ = INVALID_SOCKET;
    SOCKET mediaListen_ = INVALID_SOCKET;
    SOCKET mediaClient_ = INVALID_SOCKET;
    SOCKET activeClient_ = INVALID_SOCKET;

    std::thread discThread_;
    std::thread acceptThread_;
    std::thread mediaThread_;
    std::thread pacerThread_;

    mutable std::mutex stateMutex_;
    std::string pin_;
    std::string pairingUri_;
    std::string peerFpShort_;
    std::string audioCodec_ = "off";
    bool audioActive_ = false;
    int pairedCount_ = 0;
    int failedPinAttempts_ = 0;
    int lockTier_ = 0;          // 1 -> 10s, 2 -> 30s, 3 -> 90s, 4 -> 270s...
    uint64_t lockUntilMs_ = 0;  // monotonic steady clock ms

    std::mutex ctrlSendMutex_;
    AesGcmCipher ctrlEnc_;
    std::array<uint8_t, 4> noncePrefS2C_{};
    uint64_t ctrlSendSeq_ = 0;

    // Synchronized A/V playout clock
    std::mutex clockMutex_;
    bool anchorValid_ = false;
    uint64_t anchorPtsUs_ = 0;
    uint64_t anchorWallUs_ = 0;
    std::atomic<bool> buffering_{ true };
    std::atomic<int>  targetBufferMs_{ 750 };
    std::atomic<int>  syncDeltaMs_{ 0 };

    // Live metrics
    std::atomic<int> fps_{ 0 };
    std::atomic<int> bitrateKbps_{ 0 };
    std::atomic<int> rttMs_{ 0 };
    std::atomic<uint64_t> bytesRecvWindow_{ 0 };
    std::atomic<int> framesPresentedWindow_{ 0 };
    std::atomic<uint64_t> lastKeyframeReqMs_{ 0 };
};

} // namespace nc
