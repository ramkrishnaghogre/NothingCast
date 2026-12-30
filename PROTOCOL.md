# NothingCast E2E Protocol v2

Audio+video-only (no input control), wireless, end-to-end encrypted projection protocol between **NothingCast Android (Sender)** and **NothingCast Windows (Receiver)**.

## 1. Network Ports & Discovery

| Purpose | Protocol | Port | Notes |
| :--- | :--- | :--- | :--- |
| Discovery Beacon | UDP | `47819` | Works on both regular Wi-Fi (`wlan0`) and Android Hotspot (`ap0`) |
| Control & Pairing | TCP | `47820` | Handshake + encrypted JSON control messages |
| Media Stream | TCP | `47821` | Reliable frame-level E2E-encrypted A/V stream (`TCP_NODELAY`, 4 MB buffers) |
| mDNS / DNS-SD | UDP | `5353` | `_nothingcast._tcp.local.` browsed in parallel on Android |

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
    * Server rejects immediately with `HS_AUTH_FAIL` `[0x02][uint16_be retryAfterSec]` while inside a lockout window.
    * Both compute `Z = ECDH(ephC, ephS)` (32 bytes).
    * `pairKey = HKDF-SHA256(ikm=Z, salt="NothingCast-v1-pair" || pinUTF8, info="pair-auth", len=32)`
    * `0x03 SERVER_AUTH`: `HMAC-SHA256(pairKey, "S" || ephS || ephC || idPubS)` (32 bytes)
    * `0x04 CLIENT_AUTH`: `HMAC-SHA256(pairKey, "C" || ephC || ephS || idPubC)` (32 bytes)
    * Server sends `SERVER_AUTH` first; client verifies before sending `CLIENT_AUTH` and before trusting `idPubS`.
    * Server verifies `CLIENT_AUTH` before saving `idPubC`, rotating the PIN, and sending `0x05 AUTH_OK` (`[0x00]`).
    * **Brute-force protection:** Every 3 consecutive failed attempts rotate the PIN & QR code and apply an escalating cooldown (`10s → 30s → 90s → …`, capped at `900s`), returning `0x06 AUTH_FAIL` `[0x02][uint16_be retryAfterSec]`.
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
* 12-byte GCM nonce for any frame with monotonic `uint64 seq`:
  `nonce = noncePref (4B) || uint64_be(seq) (8B)`
* TCP control (`47820`) uses `seq` starting at `0`, incrementing by `1` per direction.
* TCP media (`47821`) uses `seq` starting at `1` with bit 62 (`0x4000000000000000ULL`) set, keeping nonces strictly disjoint from the control channel.

---

## 3. Encrypted TCP Control Channel (`47820`, Post-`AUTH_OK`)

Frame format: `[uint64_be seq][uint32_be bodyLen][ciphertext || tag(16)]`
* AAD = `seq(8B) || bodyLen(4B)` (12 bytes)
* Plaintext = `[uint8 msgType][utf8 json]`
* Message types:
  * `0x10 START_STREAM` (C→S): `{"width":1084,"height":2412,"fps":60,"videoCodec":"h264","audioCodec":"pcm","audioRate":48000,"audioChannels":2,"bitrateKbps":8000,"bufferMs":1500}`
  * `0x11 STREAM_READY` (S→C): `{"udpPort":47821}`
  * `0x12 REQ_KEYFRAME` (S→C): `{}`
  * `0x13 STOP_STREAM` (both): `{}`
  * `0x14 PING` (both): `{"t":123456}`
  * `0x15 PONG` (both): `{"t":123456}`
  * `0x16 UNPAIR` (both): `{}`

> **Audio codecs:** `"pcm"` (16-bit LE 48 kHz stereo, default) and `"opus"` (48 kHz stereo via `c2.android.opus.encoder` → Windows `MSOpusDecoder`).

---

## 4. Encrypted TCP Media Format (`47821`)

Each complete video access unit or audio frame is encrypted in a single AES-256-GCM operation for minimal CPU overhead and zero partial-frame loss:

| Offset | Size | Field | Notes |
| :--- | :--- | :--- | :--- |
| `0` | `1` | `streamType` | `0x01` = Video H.264 Annex-B, `0x02` = Audio Opus, `0x03` = Audio AAC, `0x04` = Audio PCM16LE |
| `1` | `1` | `flags` | `bit0 (0x01)` = KEYFRAME, `bit1 (0x02)` = CONFIG (SPS/PPS), `bit2 (0x04)` = END_OF_FRAME |
| `2` | `8` | `seq` | `uint64_be` (with `0x4000000000000000` set; used in GCM nonce) |
| `10` | `8` | `ptsUs` | `uint64_be` monotonic presentation timestamp in microseconds |
| `18` | `4` | `ctLen` | `uint32_be` length of `ciphertext + gcmTag(16)` |
| `22` | `ctLen` | `ciphertext + gcmTag` | AES-256-GCM encrypted codec access unit + 16-byte tag |

* **AAD** = header bytes `[0..21]` (22 bytes).
* **Resolution changes:** The receiver's Media Foundation H.264 decoder automatically handles portrait ↔ landscape shifts via `MF_E_TRANSFORM_STREAM_CHANGE` without interrupting audio.
