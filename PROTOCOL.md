# NothingCast E2E Protocol v1

Low-latency, audio+video-only (no input control), wireless, end-to-end encrypted projection protocol between **NothingCast Android (Sender)** and **NothingCast Windows (Receiver)**.

## 1. Network Ports & Discovery

| Purpose | Protocol | Port | Notes |
| :--- | :--- | :--- | :--- |
| Discovery Beacon | UDP | `47819` | Works on both regular Wi-Fi (`wlan0`) and Android Hotspot (`ap0`) |
| Control & Pairing | TCP | `47820` | Handshake + encrypted JSON control messages |
| Media Stream | UDP | `47821` | E2E-encrypted A/V packets (server binds port and echoes in `STREAM_READY`) |
| mDNS / DNS-SD | UDP | `5353` | `_nothingcast._tcp.local.` advertised in parallel |

### Discovery Beacon (UDP `47819`, plaintext — zero secrets)
Phone sends `NC_DISCOVER` to subnet broadcast (e.g. `10.101.223.255:47819`) and `255.255.255.255:47819`.
Laptop responds (and broadcasts every 2 seconds while waiting) with:
```json
{
  "magic": "NC1",
  "name": "LAPTOP-NAME",
  "hostId": "16-hex-chars",
  "tcpPort": 47820,
  "udpPort": 47821,
  "fp": "first-16-hex-of-sha256-idPubS"
}
```

### QR Code Pairing URI
```
nothingcast://pair?h=<ip>&p=<tcpPort>&id=<hostId>&fp=<fullSha256Hex>&pin=<6digits>&n=<urlEncodedName>
```

---

## 2. Cryptographic Handshake (TCP `47820`)

* **Algorithms (native platform crypto, hardware accelerated):**
  * Key agreement: **ECDH P-256** (`secp256r1`, uncompressed point `0x04 || X || Y`, 65 bytes)
  * Identity signatures (reconnect): **ECDSA P-256 + SHA-256** (IEEE P1363 raw `r || s`, 64 bytes)
  * KDF: **HKDF-SHA256**
  * AEAD cipher: **AES-256-GCM** (32-byte key, 12-byte nonce, 16-byte tag)
* **Plaintext handshake frame:** `[uint8 type][uint16_be len][payload]`
  * `0x01 CLIENT_HELLO`: `version(1=0x01) || mode(1: 0x01=PAIR, 0x02=RESUME) || ephC(65) || idPubC(65)` (132 bytes)
  * `0x02 SERVER_HELLO`: `version(1=0x01) || status(1: 0x00=OK, 0x01=ERR_UNPAIRED, 0x02=ERR_BUSY, 0x03=ERR_VERSION) || ephS(65) || idPubS(65)` (132 bytes)
  * **If `mode == PAIR (0x01)`:**
    * Both compute `Z = ECDH(ephC, ephS)` (32 bytes)
    * `pairKey = HKDF-SHA256(ikm=Z, salt="NothingCast-v1-pair" || pinUTF8, info="pair-auth", len=32)`
    * `0x03 SERVER_AUTH`: `HMAC-SHA256(pairKey, "S" || ephS || ephC || idPubS)` (32 bytes)
    * `0x04 CLIENT_AUTH`: `HMAC-SHA256(pairKey, "C" || ephC || ephS || idPubC)` (32 bytes)
    * Server sends `SERVER_AUTH` first; client verifies before sending `CLIENT_AUTH` and before trusting `idPubS`.
    * Server verifies `CLIENT_AUTH` before saving `idPubC` and sending `0x05 AUTH_OK` (`[0x00]`). On mismatch, sends `0x06 AUTH_FAIL` (`[0x01]`) and closes.
  * **If `mode == RESUME (0x02)`:**
    * Server checks `SHA-256(idPubC)` is already paired; else returns `ERR_UNPAIRED` in `SERVER_HELLO`.
    * `transcript = "NC-v1-resume" || ephC || ephS || idPubC || idPubS`
    * `0x03 SERVER_AUTH`: `ECDSA-P256-Sign(idPrivS, transcript)` (64 bytes, raw `r || s`)
    * `0x04 CLIENT_AUTH`: `ECDSA-P256-Sign(idPrivC, transcript)` (64 bytes, raw `r || s`)
    * Both verify signatures against pinned peer identity public keys, then server sends `0x05 AUTH_OK` (`[0x00]`).

### Session Key Derivation (Forward Secrecy)
```
salt          = ephC (65B) || ephS (65B)
keyC2S        = HKDF-SHA256(Z, salt, "NC-v1-C2S-key", 32)
keyS2C        = HKDF-SHA256(Z, salt, "NC-v1-S2C-key", 32)
noncePrefC2S  = HKDF-SHA256(Z, salt, "NC-v1-C2S-np",  4)
noncePrefS2C  = HKDF-SHA256(Z, salt, "NC-v1-S2C-np",  4)
```
* 12-byte GCM nonce for any frame/packet with monotonic `uint64 seq`:
  `nonce = noncePref (4B) || uint64_be(seq) (8B)`
* TCP control uses `seq` starting at `0`, incrementing by `1` per direction.
* UDP media uses its own `packetSeq` starting at `1`, incrementing by `1` (guaranteed disjoint from TCP control by setting high bit `0x8000000000000000ULL` on UDP `packetSeq`!).

---

## 3. Encrypted TCP Control Channel (Post-`AUTH_OK`)

Frame format: `[uint64_be seq][uint32_be bodyLen][ciphertext || tag(16)]`
* AAD = `seq(8B) || bodyLen(4B)` (12 bytes)
* Plaintext = `[uint8 msgType][utf8 json]`
* Message types:
  * `0x10 START_STREAM` (C→S): `{"width":1084,"height":2412,"fps":60,"videoCodec":"h264","audioCodec":"pcm","audioRate":48000,"audioChannels":2,"bitrateKbps":8000}`
  * `0x11 STREAM_READY` (S→C): `{"udpPort":47821,"sessionToken":"hex"}`
  * `0x12 REQ_KEYFRAME` (S→C): `{}`
  * `0x13 STOP_STREAM` (both): `{}`
  * `0x14 PING` (both): `{"t":123456}`
  * `0x15 PONG` (both): `{"t":123456}`
  * `0x16 UNPAIR` (both): `{}`

> **Audio codec:** Supports `"opus"` (48 kHz stereo, 20 ms frames via `c2.android.opus.encoder` → Windows `MSOpusDecoder`), `"aac"` (AAC-LC ADTS), and `"pcm"` (16-bit LE 48 kHz stereo for guaranteed zero-codec-mismatch fallback). Default: `"opus"`.

---

## 4. Encrypted UDP Media Format

Datagram layout (max payload chunk `1200` bytes → max datagram `1244` bytes, MTU-safe):

| Offset | Size | Field | Notes |
| :--- | :--- | :--- | :--- |
| `0` | `1` | `version` | `0x01` |
| `1` | `1` | `streamType` | `0x01` = Video H.264 Annex-B, `0x02` = Audio Opus, `0x03` = Audio AAC, `0x04` = Audio PCM16LE |
| `2` | `1` | `flags` | `bit0 (0x01)` = KEYFRAME, `bit1 (0x02)` = CONFIG (SPS/PPS), `bit2 (0x04)` = END_OF_FRAME |
| `3` | `1` | `reserved` | `0x00` |
| `4` | `8` | `packetSeq` | `uint64_be` (with MSB `0x8000000000000000` set; also used in GCM nonce & replay window) |
| `12` | `4` | `frameId` | `uint32_be` (groups fragments of one video/audio access unit) |
| `16` | `2` | `fragIndex` | `uint16_be` (0-based) |
| `18` | `2` | `fragCount` | `uint16_be` (≥ 1) |
| `20` | `8 + N` | `ciphertext` | Encrypted `[uint64_be ptsUs][codec fragment bytes]` |
| `20+8+N` | `16` | `gcmTag` | AES-256-GCM authentication tag |

* **AAD** = header bytes `[0..19]` (20 bytes).
* **Replay protection:** Sliding 256-packet window on `packetSeq`; duplicates and out-of-window packets are dropped before decryption.
