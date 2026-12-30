#include "network.hpp"
#include "protocol.hpp"

#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <avrt.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace nc {

static uint64_t nowUs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
static uint64_t nowMs() { return nowUs() / 1000ULL; }

static void netLog(const std::string& msg) {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    auto path = (n > 0 ? std::filesystem::path(buf) / L"NothingCast" : std::filesystem::path(L".")) / L"receiver.log";
    std::filesystem::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::app);
    f << "[NET] " << msg << "\n";
}

static std::string urlEncode(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[8];
            snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

static bool writeHandshake(SOCKET s, uint8_t type, const uint8_t* payload, uint16_t len) {
    uint8_t hdr[3] = { type, static_cast<uint8_t>(len >> 8), static_cast<uint8_t>(len & 0xFF) };
    int sent = 0;
    while (sent < 3) {
        int n = send(s, reinterpret_cast<const char*>(hdr) + sent, 3 - sent, 0);
        if (n <= 0) return false;
        sent += n;
    }
    size_t off = 0;
    while (off < len) {
        int n = send(s, reinterpret_cast<const char*>(payload) + off, static_cast<int>(len - off), 0);
        if (n <= 0) return false;
        off += n;
    }
    return true;
}

NetworkServer::NetworkServer(VideoDecoder& video, AudioRenderer& audio, std::function<void()> onNewFrame)
    : video_(video), audio_(audio), onNewFrame_(std::move(onNewFrame)) {}

NetworkServer::~NetworkServer() {
    stop();
}

std::string NetworkServer::getComputerNameUtf8() {
    wchar_t wbuf[256]{};
    DWORD sz = 256;
    if (!GetComputerNameW(wbuf, &sz)) return "Windows PC";
    int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, out.data(), n, nullptr, nullptr);
    return out.empty() ? "Windows PC" : out;
}

std::string NetworkServer::detectPrimaryIp() {
    std::string fallback = "127.0.0.1";
    ULONG bufLen = 15000;
    std::vector<uint8_t> buf(bufLen);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, addrs, &bufLen) != NO_ERROR)
        return fallback;
    for (auto* a = addrs; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        std::wstring desc = a->Description ? a->Description : L"";
        if (desc.find(L"Virtual") != std::wstring::npos || desc.find(L"MuMu") != std::wstring::npos) continue;
        for (auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
            auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            char ip[64]{};
            inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
            std::string s(ip);
            if (s.rfind("169.254.", 0) == 0) continue;
            if (a->IfType == IF_TYPE_IEEE80211) return s;
            fallback = s;
        }
    }
    return fallback;
}

std::vector<std::string> NetworkServer::getLocalBroadcastIps() {
    std::vector<std::string> out{ "255.255.255.255" };
    ULONG bufLen = 15000;
    std::vector<uint8_t> buf(bufLen);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, addrs, &bufLen) == NO_ERROR) {
        for (auto* a = addrs; a != nullptr; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
                auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
                ULONG ipHost = ntohl(sin->sin_addr.S_un.S_addr);
                ULONG plen = u->OnLinkPrefixLength;
                if (plen > 0 && plen < 32) {
                    ULONG mask = 0xFFFFFFFFUL << (32 - plen);
                    ULONG bcast = htonl(ipHost | (~mask));
                    char ip[64]{};
                    inet_ntop(AF_INET, &bcast, ip, sizeof(ip));
                    out.emplace_back(ip);
                }
            }
        }
    }
    return out;
}

bool NetworkServer::start() {
    stop();
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    if (!Crypto::loadOrCreateIdentity(identity_)) return false;
    computerName_ = getComputerNameUtf8();
    hostId_ = identity_.fingerprintHex.substr(0, 16);
    primaryIp_ = detectPrimaryIp();

    std::vector<PairedClient> paired;
    Crypto::loadPairedClients(paired);

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        pairedCount_ = static_cast<int>(paired.size());
        pin_ = Crypto::randomPin6();
    }
    updatePairingUri();

    // Bind TCP control server (47820)
    tcpListen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (tcpListen_ == INVALID_SOCKET) return false;
    BOOL yes = TRUE;
    setsockopt(tcpListen_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(DEFAULT_TCP_PORT);
    if (bind(tcpListen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) return false;
    if (listen(tcpListen_, 4) == SOCKET_ERROR) return false;

    // Bind reliable TCP media server (47821)
    mediaListen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (mediaListen_ == INVALID_SOCKET) return false;
    setsockopt(mediaListen_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in mAddr{};
    mAddr.sin_family = AF_INET;
    mAddr.sin_addr.s_addr = INADDR_ANY;
    mAddr.sin_port = htons(DEFAULT_UDP_PORT); // port 47821
    if (bind(mediaListen_, reinterpret_cast<sockaddr*>(&mAddr), sizeof(mAddr)) == SOCKET_ERROR) return false;
    if (listen(mediaListen_, 2) == SOCKET_ERROR) return false;

    // Bind UDP discovery beacon socket (47819)
    discSock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (discSock_ != INVALID_SOCKET) {
        setsockopt(discSock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
        setsockopt(discSock_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
        DWORD timeoutMs = 1000;
        setsockopt(discSock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        sockaddr_in dAddr{};
        dAddr.sin_family = AF_INET;
        dAddr.sin_addr.s_addr = INADDR_ANY;
        dAddr.sin_port = htons(DISCOVERY_PORT);
        bind(discSock_, reinterpret_cast<sockaddr*>(&dAddr), sizeof(dAddr));
    }

    netLog("Started v2 (reliable E2E TCP media + synced A/V buffer) IP=" + primaryIp_);
    running_.store(true);
    discThread_ = std::thread(&NetworkServer::discoveryLoop, this);
    acceptThread_ = std::thread(&NetworkServer::acceptLoop, this);
    return true;
}

void NetworkServer::stop() {
    running_.store(false);
    disconnectClient();
    if (tcpListen_ != INVALID_SOCKET)   { closesocket(tcpListen_);   tcpListen_ = INVALID_SOCKET; }
    if (mediaListen_ != INVALID_SOCKET) { closesocket(mediaListen_); mediaListen_ = INVALID_SOCKET; }
    if (discSock_ != INVALID_SOCKET)    { closesocket(discSock_);    discSock_ = INVALID_SOCKET; }
    if (discThread_.joinable())   discThread_.join();
    if (acceptThread_.joinable()) acceptThread_.join();
    if (mediaThread_.joinable())  mediaThread_.join();
    if (pacerThread_.joinable())  pacerThread_.join();
}

void NetworkServer::regeneratePin() {
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        pin_ = Crypto::randomPin6();
        primaryIp_ = detectPrimaryIp();
    }
    updatePairingUri();
}

void NetworkServer::clearPairings() {
    Crypto::clearPairedClients();
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        pairedCount_ = 0;
        pin_ = Crypto::randomPin6();
    }
    updatePairingUri();
}

void NetworkServer::cycleBufferMs() {
    int cur = targetBufferMs_.load();
    int next = (cur < 600) ? 750 : (cur < 1200) ? 1500 : (cur < 1800) ? 2000 : 400;
    targetBufferMs_.store(next);
    audio_.setTargetBufferMs(next);
    resetClockAnchor();
}

void NetworkServer::resetClockAnchor() {
    std::lock_guard<std::mutex> lk(clockMutex_);
    anchorValid_ = false;
    buffering_.store(true);
    audio_.setPaused(true);
}

void NetworkServer::updatePairingUri() {
    std::lock_guard<std::mutex> lk(stateMutex_);
    std::ostringstream ss;
    ss << "nothingcast://pair?h=" << primaryIp_
       << "&p=" << DEFAULT_TCP_PORT
       << "&id=" << hostId_
       << "&fp=" << identity_.fingerprintHex
       << "&pin=" << pin_
       << "&n=" << urlEncode(computerName_);
    pairingUri_ = ss.str();
}

void NetworkServer::disconnectClient() {
    if (clientConnected_.load()) sendControl(MSG_STOP_STREAM, "{}");
    mediaRunning_.store(false);
    if (mediaClient_ != INVALID_SOCKET)  { closesocket(mediaClient_);  mediaClient_ = INVALID_SOCKET; }
    if (activeClient_ != INVALID_SOCKET) { closesocket(activeClient_); activeClient_ = INVALID_SOCKET; }
}

ReceiverStats NetworkServer::getStats() const {
    ReceiverStats st;
    st.connected = clientConnected_.load();
    st.streaming = streaming_.load();
    st.buffering = buffering_.load();
    st.width = video_.videoWidth();
    st.height = video_.videoHeight();
    st.fps = fps_.load();
    st.bitrateKbps = bitrateKbps_.load();
    st.rttMs = rttMs_.load();
    st.targetBufferMs = targetBufferMs_.load();
    st.audioBufMs = audio_.queuedMs();
    st.videoBufFrames = static_cast<int>(video_.queuedFrameCount());
    st.syncDeltaMs = syncDeltaMs_.load();
    st.hwStatus = video_.statusInfo();
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        st.peerFpShort = peerFpShort_;
        st.localIp = primaryIp_;
        st.computerName = computerName_;
        st.hostId = hostId_;
        st.pin = pin_;
        st.pairingUri = pairingUri_;
        st.audioActive = audioActive_;
        st.audioCodec = audioCodec_;
        st.pairedCount = pairedCount_;
        uint64_t now = nowMs();
        st.lockRemainingSec = (lockUntilMs_ > now) ? static_cast<int>((lockUntilMs_ - now + 999) / 1000) : 0;
    }
    return st;
}

bool NetworkServer::sendExact(SOCKET s, const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n = send(s, reinterpret_cast<const char*>(data) + off, static_cast<int>(len - off), 0);
        if (n <= 0) return false;
        off += n;
    }
    return true;
}

bool NetworkServer::recvExact(SOCKET s, uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n = recv(s, reinterpret_cast<char*>(data) + off, static_cast<int>(len - off), 0);
        if (n <= 0) return false;
        off += n;
    }
    return true;
}

void NetworkServer::discoveryLoop() {
    auto lastBeacon = nowMs() - 2500;
    while (running_.load()) {
        if (discSock_ == INVALID_SOCKET) { Sleep(500); continue; }
        char beacon[512];
        snprintf(beacon, sizeof(beacon),
                 "{\"magic\":\"NC1\",\"name\":\"%s\",\"hostId\":\"%s\",\"tcpPort\":%u,\"udpPort\":%u,\"fp\":\"%s\"}",
                 computerName_.c_str(), hostId_.c_str(), DEFAULT_TCP_PORT, DEFAULT_UDP_PORT,
                 identity_.fingerprintHex.substr(0, 16).c_str());

        uint64_t now = nowMs();
        if (now - lastBeacon >= 2000) {
            lastBeacon = now;
            std::string freshIp = detectPrimaryIp();
            if (freshIp != primaryIp_) {
                { std::lock_guard<std::mutex> lk(stateMutex_); primaryIp_ = freshIp; }
                updatePairingUri();
            }
            for (const auto& bIp : getLocalBroadcastIps()) {
                sockaddr_in to{};
                to.sin_family = AF_INET;
                to.sin_port = htons(DISCOVERY_PORT);
                if (inet_pton(AF_INET, bIp.c_str(), &to.sin_addr) == 1) {
                    sendto(discSock_, beacon, static_cast<int>(strlen(beacon)), 0,
                           reinterpret_cast<sockaddr*>(&to), sizeof(to));
                }
            }
        }

        char buf[512]{};
        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(discSock_, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n > 0 && std::string(buf, n).find("NC_DISCOVER") != std::string::npos) {
            sendto(discSock_, beacon, static_cast<int>(strlen(beacon)), 0,
                   reinterpret_cast<sockaddr*>(&from), fromLen);
        }
    }
}

void NetworkServer::acceptLoop() {
    while (running_.load()) {
        sockaddr_in peer{};
        int peerLen = sizeof(peer);
        SOCKET client = accept(tcpListen_, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (client == INVALID_SOCKET) {
            if (!running_.load()) break;
            continue;
        }
        BOOL noDelay = TRUE;
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

        if (clientConnected_.load()) {
            uint8_t busy[132]{ PROTO_VERSION, STATUS_ERR_BUSY };
            writeHandshake(client, HS_SERVER_HELLO, busy, sizeof(busy));
            closesocket(client);
            continue;
        }
        handleClient(client);
    }
}

bool NetworkServer::sendControl(uint8_t msgType, const std::string& json) {
    std::lock_guard<std::mutex> lk(ctrlSendMutex_);
    if (activeClient_ == INVALID_SOCKET) return false;
    std::vector<uint8_t> plain(1 + json.size());
    plain[0] = msgType;
    if (!json.empty()) memcpy(plain.data() + 1, json.data(), json.size());

    uint64_t seq = ctrlSendSeq_++;
    uint32_t bodyLen = static_cast<uint32_t>(plain.size() + TAG_SIZE);
    uint8_t aad[12];
    writeBE64(aad, seq);
    writeBE32(aad + 8, bodyLen);
    auto nonce = Crypto::buildNonce(noncePrefS2C_, seq);

    std::vector<uint8_t> ct;
    if (!ctrlEnc_.encrypt(nonce.data(), aad, sizeof(aad), plain.data(), plain.size(), ct)) return false;
    return sendExact(activeClient_, aad, sizeof(aad)) && sendExact(activeClient_, ct.data(), ct.size());
}

void NetworkServer::requestKeyframe() {
    uint64_t now = nowMs();
    if (now - lastKeyframeReqMs_.load() < 250) return;
    lastKeyframeReqMs_.store(now);
    sendControl(MSG_REQ_KEYFRAME, "{}");
}

void NetworkServer::handleClient(SOCKET sock) {
    activeClient_ = sock;
    DWORD timeoutMs = 10000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    auto cleanup = [&]() {
        mediaRunning_.store(false);
        streaming_.store(false);
        clientConnected_.store(false);
        audio_.stop();
        if (mediaClient_ != INVALID_SOCKET)  { closesocket(mediaClient_);  mediaClient_ = INVALID_SOCKET; }
        if (activeClient_ != INVALID_SOCKET) { closesocket(activeClient_); activeClient_ = INVALID_SOCKET; }
        if (mediaThread_.joinable()) mediaThread_.join();
        if (pacerThread_.joinable()) pacerThread_.join();
        video_.reset();
        resetClockAnchor();
        fps_.store(0);
        bitrateKbps_.store(0);
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            peerFpShort_.clear();
            audioActive_ = false;
            audioCodec_ = "off";
        }
        if (onNewFrame_) onNewFrame_();
    };

    uint8_t hdr[3];
    if (!recvExact(sock, hdr, 3) || hdr[0] != HS_CLIENT_HELLO || readBE16(hdr + 1) != 132) { cleanup(); return; }
    uint8_t ch[132];
    if (!recvExact(sock, ch, 132)) { cleanup(); return; }

    uint8_t cVer = ch[0], mode = ch[1];
    std::array<uint8_t, 65> ephC{}, idPubC{};
    memcpy(ephC.data(), ch + 2, 65);
    memcpy(idPubC.data(), ch + 67, 65);
    std::string clientFp = Crypto::sha256Hex(idPubC.data(), 65);

    if (cVer != PROTO_VERSION) {
        uint8_t sh[132]{ PROTO_VERSION, STATUS_ERR_VERSION };
        writeHandshake(sock, HS_SERVER_HELLO, sh, sizeof(sh));
        cleanup(); return;
    }

    if (mode == MODE_RESUME) {
        std::vector<PairedClient> paired;
        Crypto::loadPairedClients(paired);
        bool found = false;
        for (const auto& p : paired) if (p.fingerprintHex == clientFp) { found = true; break; }
        if (!found) {
            uint8_t sh[132]{ PROTO_VERSION, STATUS_ERR_UNPAIRED };
            writeHandshake(sock, HS_SERVER_HELLO, sh, sizeof(sh));
            cleanup(); return;
        }
    }

    std::vector<uint8_t> ephPrivS;
    std::array<uint8_t, 65> ephS{};
    if (!Crypto::generateEphemeralEcdh(ephPrivS, ephS)) { cleanup(); return; }

    uint8_t sh[132]{};
    sh[0] = PROTO_VERSION; sh[1] = STATUS_OK;
    memcpy(sh + 2, ephS.data(), 65);
    memcpy(sh + 67, identity_.publicPoint.data(), 65);
    if (!writeHandshake(sock, HS_SERVER_HELLO, sh, sizeof(sh))) { cleanup(); return; }

    std::array<uint8_t, 32> sharedSecret{};
    if (!Crypto::computeEcdhSecret(ephPrivS, ephC.data(), sharedSecret)) { cleanup(); return; }

    auto recordPinFailureAndCheckLock = [&]() -> uint16_t {
        bool rotated = false;
        int lockSec = 0;
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            failedPinAttempts_++;
            if (failedPinAttempts_ % 3 == 0) {
                lockTier_++;
                int mult = 1;
                for (int i = 1; i < lockTier_ && mult < 90; ++i) mult *= 3;
                lockSec = std::min(900, 10 * mult);
                lockUntilMs_ = nowMs() + static_cast<uint64_t>(lockSec) * 1000ULL;
                pin_ = Crypto::randomPin6();
                rotated = true;
            }
        }
        if (rotated) {
            updatePairingUri();
            netLog("PIN failure #" + std::to_string(failedPinAttempts_) +
                   " — rotated PIN & QR, locked for " + std::to_string(lockSec) + "s");
            if (onNewFrame_) onNewFrame_();
            return static_cast<uint16_t>(lockSec);
        }
        return 0;
    };

    auto sendLockFail = [&](uint16_t retrySec) {
        uint8_t failPayload[3] = {
            0x02, // code 2 = locked out
            static_cast<uint8_t>((retrySec >> 8) & 0xFF),
            static_cast<uint8_t>(retrySec & 0xFF)
        };
        writeHandshake(sock, HS_AUTH_FAIL, failPayload, 3);
    };

    if (mode == MODE_PAIR) {
        // Reject immediately if currently in escalating PIN lockout window
        uint16_t remSec = 0;
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            uint64_t now = nowMs();
            if (lockUntilMs_ > now) {
                remSec = static_cast<uint16_t>((lockUntilMs_ - now + 999) / 1000);
            }
        }
        if (remSec > 0) {
            // Send dummy SERVER_AUTH then wait? Wait: client checks SERVER_AUTH before reading AUTH_FAIL.
            // Sending HS_AUTH_FAIL directly in place of SERVER_AUTH is cleanly handled by CastSession!
            sendLockFail(remSec);
            cleanup(); return;
        }

        std::string currentPin;
        { std::lock_guard<std::mutex> lk(stateMutex_); currentPin = pin_; }
        auto pairKey = Crypto::derivePairKey(sharedSecret, currentPin);
        std::vector<uint8_t> sMsg{ 'S' };
        sMsg.insert(sMsg.end(), ephS.begin(), ephS.end());
        sMsg.insert(sMsg.end(), ephC.begin(), ephC.end());
        sMsg.insert(sMsg.end(), identity_.publicPoint.begin(), identity_.publicPoint.end());
        auto sProof = Crypto::hmacSha256(pairKey.data(), 32, sMsg.data(), sMsg.size());
        if (!writeHandshake(sock, HS_SERVER_AUTH, sProof.data(), 32)) { cleanup(); return; }

        uint8_t caHdr[3], cProof[32];
        if (!recvExact(sock, caHdr, 3) || caHdr[0] != HS_CLIENT_AUTH || readBE16(caHdr + 1) != 32 ||
            !recvExact(sock, cProof, 32)) {
            uint16_t lockSec = recordPinFailureAndCheckLock();
            if (lockSec > 0) sendLockFail(lockSec);
            else { uint8_t fail = 1; writeHandshake(sock, HS_AUTH_FAIL, &fail, 1); }
            cleanup(); return;
        }

        std::vector<uint8_t> cMsg{ 'C' };
        cMsg.insert(cMsg.end(), ephC.begin(), ephC.end());
        cMsg.insert(cMsg.end(), ephS.begin(), ephS.end());
        cMsg.insert(cMsg.end(), idPubC.begin(), idPubC.end());
        auto expectedC = Crypto::hmacSha256(pairKey.data(), 32, cMsg.data(), cMsg.size());
        if (!Crypto::constantTimeEq(expectedC.data(), cProof, 32)) {
            uint16_t lockSec = recordPinFailureAndCheckLock();
            if (lockSec > 0) sendLockFail(lockSec);
            else { uint8_t fail = 1; writeHandshake(sock, HS_AUTH_FAIL, &fail, 1); }
            cleanup(); return;
        }
        Crypto::savePairedClient(PairedClient{ clientFp, idPubC });
        std::vector<PairedClient> all;
        Crypto::loadPairedClients(all);
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            pairedCount_ = static_cast<int>(all.size());
            failedPinAttempts_ = 0;
            lockTier_ = 0;
            lockUntilMs_ = 0;
            pin_ = Crypto::randomPin6();
        }
        updatePairingUri();
    } else if (mode == MODE_RESUME) {
        std::vector<uint8_t> tr;
        const char* label = "NC-v1-resume";
        tr.insert(tr.end(), label, label + strlen(label));
        tr.insert(tr.end(), ephC.begin(), ephC.end());
        tr.insert(tr.end(), ephS.begin(), ephS.end());
        tr.insert(tr.end(), idPubC.begin(), idPubC.end());
        tr.insert(tr.end(), identity_.publicPoint.begin(), identity_.publicPoint.end());
        std::array<uint8_t, 64> sigS{};
        if (!Crypto::signRaw64(identity_.privateBlob, tr.data(), tr.size(), sigS) ||
            !writeHandshake(sock, HS_SERVER_AUTH, sigS.data(), 64)) { cleanup(); return; }

        uint8_t caHdr[3], sigC[64];
        if (!recvExact(sock, caHdr, 3) || caHdr[0] != HS_CLIENT_AUTH || readBE16(caHdr + 1) != 64 ||
            !recvExact(sock, sigC, 64) ||
            !Crypto::verifyRaw64(idPubC.data(), tr.data(), tr.size(), sigC)) {
            uint8_t fail = 1;
            writeHandshake(sock, HS_AUTH_FAIL, &fail, 1);
            cleanup(); return;
        }
    } else {
        cleanup(); return;
    }

    uint8_t okByte = 0;
    if (!writeHandshake(sock, HS_AUTH_OK, &okByte, 1)) { cleanup(); return; }

    auto keys = Crypto::deriveSessionKeys(sharedSecret, ephC, ephS);
    {
        std::lock_guard<std::mutex> lk(ctrlSendMutex_);
        ctrlEnc_.init(keys.keyS2C.data());
        noncePrefS2C_ = keys.noncePrefS2C;
        ctrlSendSeq_ = 0;
    }
    AesGcmCipher ctrlDec;
    ctrlDec.init(keys.keyC2S.data());

    clientConnected_.store(true);
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        peerFpShort_ = clientFp.substr(0, 4) + " " + clientFp.substr(4, 4) + " " + clientFp.substr(8, 4);
    }

    // Accept the dedicated reliable TCP media connection on port 47821
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(mediaListen_, &rfds);
    timeval tv{ 8, 0 };
    if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) {
        netLog("Timed out waiting for media TCP connection on 47821");
        cleanup(); return;
    }
    sockaddr_in mp{};
    int mpLen = sizeof(mp);
    mediaClient_ = accept(mediaListen_, reinterpret_cast<sockaddr*>(&mp), &mpLen);
    if (mediaClient_ == INVALID_SOCKET) { cleanup(); return; }

    BOOL noDelay = TRUE;
    int rcvBuf = 4 * 1024 * 1024;
    setsockopt(mediaClient_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
    setsockopt(mediaClient_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));

    DWORD zero = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&zero), sizeof(zero));

    resetClockAnchor();
    mediaRunning_.store(true);
    mediaThread_ = std::thread(&NetworkServer::mediaLoop, this, keys);
    pacerThread_ = std::thread(&NetworkServer::pacerLoop, this);

    char readyJson[128];
    snprintf(readyJson, sizeof(readyJson), "{\"udpPort\":%u}", DEFAULT_UDP_PORT);
    sendControl(MSG_STREAM_READY, readyJson);
    netLog("Peer authenticated (" + peerFpShort_ + "), reliable media TCP connected!");
    if (onNewFrame_) onNewFrame_();

    std::vector<uint8_t> ctBuf, plainBuf;
    while (running_.load() && clientConnected_.load()) {
        uint8_t aad[12];
        if (!recvExact(sock, aad, 12)) break;
        uint64_t seq = readBE64(aad);
        uint32_t bodyLen = readBE32(aad + 8);
        if (bodyLen < TAG_SIZE || bodyLen > 1024 * 1024) break;
        ctBuf.resize(bodyLen);
        plainBuf.resize(bodyLen - TAG_SIZE);
        if (!recvExact(sock, ctBuf.data(), bodyLen)) break;

        auto nonce = Crypto::buildNonce(keys.noncePrefC2S, seq);
        size_t plainLen = 0;
        if (!ctrlDec.decrypt(nonce.data(), aad, 12, ctBuf.data(), bodyLen, plainBuf.data(), plainLen)) break;
        if (plainLen == 0) continue;

        uint8_t msgType = plainBuf[0];
        std::string json(reinterpret_cast<const char*>(plainBuf.data() + 1), plainLen - 1);
        if (msgType == MSG_START_STREAM) {
            std::string ac = jsonGetString(json, "audioCodec", "off");
            int sr = static_cast<int>(jsonGetInt(json, "audioRate", 48000));
            int ch = static_cast<int>(jsonGetInt(json, "audioChannels", 2));
            int bufMs = static_cast<int>(jsonGetInt(json, "bufferMs", targetBufferMs_.load()));
            if (bufMs >= 200 && bufMs <= 3000) {
                targetBufferMs_.store(bufMs);
                audio_.setTargetBufferMs(bufMs);
            }
            resetClockAnchor();
            bool okAudio = (ac != "off") && audio_.start(ac, sr, ch);
            {
                std::lock_guard<std::mutex> lk(stateMutex_);
                audioCodec_ = ac;
                audioActive_ = okAudio;
            }
            netLog("START_STREAM audio=" + ac + " bufferMs=" + std::to_string(bufMs));
            streaming_.store(true);
            sendControl(MSG_STREAM_READY, readyJson);
            requestKeyframe();
        } else if (msgType == MSG_PING) {
            sendControl(MSG_PONG, json);
        } else if (msgType == MSG_STOP_STREAM) {
            break;
        } else if (msgType == MSG_UNPAIR) {
            Crypto::clearPairedClients();
            { std::lock_guard<std::mutex> lk(stateMutex_); pairedCount_ = 0; }
            break;
        }
    }

    cleanup();
}

void NetworkServer::mediaLoop(SessionKeys keys) {
    AesGcmCipher mediaDec;
    mediaDec.init(keys.keyC2S.data());

    std::vector<uint8_t> ctBuf;
    std::vector<uint8_t> plainBuf;
    uint8_t hdr[MEDIA_HEADER_SIZE];
    auto lastLogMs = nowMs();

    while (mediaRunning_.load() && running_.load()) {
        if (!recvExact(mediaClient_, hdr, MEDIA_HEADER_SIZE)) break;
        uint8_t streamType = hdr[0];
        uint64_t seq = readBE64(hdr + 2);
        uint64_t ptsUs = readBE64(hdr + 10);
        uint32_t ctLen = readBE32(hdr + 18);
        if (ctLen < TAG_SIZE || ctLen > 8 * 1024 * 1024) break;

        ctBuf.resize(ctLen);
        plainBuf.resize(ctLen - TAG_SIZE);
        if (!recvExact(mediaClient_, ctBuf.data(), ctLen)) break;

        bytesRecvWindow_.fetch_add(MEDIA_HEADER_SIZE + ctLen);

        auto nonce = Crypto::buildNonce(keys.noncePrefC2S, seq);
        size_t plainLen = 0;
        if (!mediaDec.decrypt(nonce.data(), hdr, MEDIA_HEADER_SIZE, ctBuf.data(), ctLen, plainBuf.data(), plainLen)) {
            netLog("GCM decrypt failure on media stream");
            break;
        }

        if (streamType == STREAM_AUDIO_PCM16 || streamType == STREAM_AUDIO_OPUS) {
            audio_.pushPacket(streamType, plainBuf.data(), plainLen);
        } else if (streamType == STREAM_VIDEO_H264) {
            video_.decodeIntoQueue(plainBuf.data(), plainLen, ptsUs);
        }

        uint64_t now = nowMs();
        if (now - lastLogMs >= 2000) {
            lastLogMs = now;
            netLog("STATS fps=" + std::to_string(fps_.load()) +
                   " kbps=" + std::to_string(bitrateKbps_.load()) +
                   " vBuf=" + std::to_string(video_.queuedFrameCount()) +
                   " aBufMs=" + std::to_string(audio_.queuedMs()) +
                   " syncMs=" + std::to_string(syncDeltaMs_.load()) +
                   " hw=" + video_.statusInfo());
        }
    }
    mediaRunning_.store(false);
}

/**
 * High-precision synchronized A/V playout pacer:
 * - Pre-rolls `targetBufferMs` of both audio and video before unlocking playback.
 * - Uses 1 ms waitable timer to release each decoded GPU video frame at its EXACT PTS timestamp.
 */
void NetworkServer::pacerLoop() {
    DWORD taskIdx = 0;
    HANDLE hMm = AvSetMmThreadCharacteristicsW(L"Games", &taskIdx);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    auto lastStatsMs = nowMs();
    while (mediaRunning_.load() && running_.load()) {
        LARGE_INTEGER due{};
        due.QuadPart = -20000; // 2 ms tick (500 Hz scheduling accuracy, ~0.1% CPU!)
        if (timer) {
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 10);
        } else {
            Sleep(2);
        }

        uint64_t wallNowUs = nowUs();
        uint64_t nowMsVal = wallNowUs / 1000ULL;
        if (nowMsVal - lastStatsMs >= 1000) {
            uint64_t bytes = bytesRecvWindow_.exchange(0);
            bitrateKbps_.store(static_cast<int>((bytes * 8ULL) / 1000ULL));
            fps_.store(framesPresentedWindow_.exchange(0));
            lastStatsMs = nowMsVal;
        }

        int targetMs = targetBufferMs_.load();
        bool needAnchor = false;
        uint64_t targetPtsUs = 0;
        {
            std::lock_guard<std::mutex> lk(clockMutex_);
            if (!anchorValid_) {
                uint64_t oldest = 0, newest = 0;
                if (video_.peekOldestPts(oldest) && video_.peekNewestPts(newest)) {
                    uint64_t vSpanMs = (newest > oldest) ? (newest - oldest) / 1000ULL : 0;
                    int aMs = audio_.queuedMs();
                    bool audioReady = !audio_.isActive() || aMs >= std::min(targetMs - 100, std::max(150, targetMs * 3 / 4));
                    // Wait until FULL requested buffer fills (prevents instant underrun on slow Wi-Fi!)
                    if ((vSpanMs >= static_cast<uint64_t>(targetMs) && audioReady) ||
                        vSpanMs >= static_cast<uint64_t>(targetMs + 300)) {
                        anchorPtsUs_ = oldest;
                        anchorWallUs_ = wallNowUs;
                        anchorValid_ = true;
                        buffering_.store(false);
                        audio_.setPaused(false);
                        netLog("Pre-roll complete! vSpanMs=" + std::to_string(vSpanMs) +
                               " aBufMs=" + std::to_string(aMs) +
                               " targetMs=" + std::to_string(targetMs));
                    }
                }
                needAnchor = !anchorValid_;
            }
            if (!needAnchor) {
                targetPtsUs = anchorPtsUs_ + (wallNowUs - anchorWallUs_);

                // Auto-rebuffer on underrun: if audio starves OR video falls way behind live,
                // pause cleanly like a streaming player and refill the full buffer instead of jittering!
                uint64_t newest = 0;
                if (video_.peekNewestPts(newest)) {
                    int64_t leadUs = static_cast<int64_t>(newest) - static_cast<int64_t>(targetPtsUs);
                    bool audioStarved = audio_.isActive() && audio_.queuedMs() == 0;
                    if (audioStarved && leadUs < -250000LL) {
                        anchorValid_ = false;
                        buffering_.store(true);
                        audio_.setPaused(true);
                        netLog("Re-buffering after Wi-Fi underrun (targetMs=" + std::to_string(targetMs) + ")");
                        needAnchor = true;
                    } else if (leadUs > static_cast<int64_t>(targetMs + 1500) * 1000LL) {
                        anchorPtsUs_ = newest - static_cast<uint64_t>(targetMs) * 1000ULL;
                        anchorWallUs_ = wallNowUs;
                        targetPtsUs = anchorPtsUs_;
                    } else if (leadUs < -1800000LL) {
                        // Static screen idle — keep clock anchored softly without re-buffer spam
                        anchorPtsUs_ = newest;
                        anchorWallUs_ = wallNowUs;
                        targetPtsUs = anchorPtsUs_;
                    }
                }
            }
        }

        if (needAnchor) continue;

        int64_t deltaUs = 0;
        if (video_.advanceToPts(targetPtsUs, deltaUs)) {
            syncDeltaMs_.store(static_cast<int>(deltaUs / 1000));
            framesPresentedWindow_.fetch_add(1);
            if (onNewFrame_) onNewFrame_();
        }
    }

    if (timer) CloseHandle(timer);
    if (hMm) AvRevertMmThreadCharacteristics(hMm);
}

} // namespace nc
