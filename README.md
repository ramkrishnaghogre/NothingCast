# NothingCast

Wireless, **audio + video only**, **end-to-end encrypted** screen projection from Android to Windows **without Developer Options or USB Debugging**.

Built with:
- **Android Sender (`android/`):** Kotlin, Jetpack Compose, Material 3 (Material You), `MediaProjection`, `AudioPlaybackCapture`, hardware H.264 High Profile `MediaCodec`, and Google Code Scanner for QR pairing.
- **Windows Receiver (`windows/`):** Native C++20, Direct3D 11 + Media Foundation **D3D11VA hardware decode**, zero-copy `ID3D11VideoProcessor` presentation, WASAPI audio, Windows CNG crypto, and Direct2D Material 3 pairing UI.

---

## Features
- **No Developer Options / No ADB:** Uses standard Android `MediaProjection` + `AudioPlaybackCapture` APIs only—no `AccessibilityService`, so banking and UPI apps stay unblocked.
- **No Internet Required:** Works 100% locally over home Wi-Fi or your phone's mobile hotspot.
- **End-to-End Encrypted:**
  - Ephemeral **ECDH P-256** key exchange authenticated by QR code or 6-digit PIN on first pair.
  - **ECDSA P-256** pinned-key signatures for 1-tap reconnects.
  - Hardware-accelerated **AES-256-GCM** per-frame encryption on dedicated control (`TCP 47820`) and reliable media (`TCP 47821`) channels.
  - **Brute-force protection:** PIN is verified *before* Android's `"Start now"` prompt; wrong entries auto-clear, 3 consecutive failures rotate both the PIN and QR code, and pairing locks with escalating cooldowns (`10s → 30s → 90s → …`) mirrored as a live countdown on the phone.
- **Smooth Buffered A/V Sync:**
  - H.264 High Profile (CBR) video + **PCM 16-bit lossless stereo** or **Opus** audio.
  - Synchronized A/V playout buffer (`400 / 750 / 1500 / 2000 ms`, default `1500 ms`) with auto-rebuffering on Wi-Fi underrun and a 1 ms waitable timer pacer.
  - Private GPU texture ring queue for jitter-free 1080p60 playback (auto-trimmed on disconnect to keep idle RAM low).
- **Quality of Life:**
  - Seamless portrait ↔ landscape resize (no audio dropout).
  - Unlock auto-resume when the `MediaProjection` token remains active, plus a quick **`Start`** notification action after stopping.
  - Clean single standalone Windows `.exe` with zero external DLL dependencies.

See [PROTOCOL.md](PROTOCOL.md) for the wire protocol and cryptographic specification.

---

## Windows Receiver Shortcuts
| Key | Action |
| :--- | :--- |
| `F11` / Double-click | Toggle fullscreen |
| `B` | Cycle A/V buffer (`400` / `750` / `1500` / `2000 ms`) |
| `M` | Mute / unmute audio |
| `S` | Toggle live stats HUD |
| `R` | Generate new pairing PIN & QR code |
| `C` | Clear paired devices |
| `Esc` | Exit fullscreen / disconnect |

---

## Quick Start
1. **Windows:** Run `NothingCast-Windows-Setup.exe` *(or launch `NothingCastReceiver.exe` directly and run `windows/setup_firewall.ps1` as Administrator to allow `TCP 47820, 47821` and `UDP 47819`).*
   - *Note:* The prebuilt Windows executable is unsigned. On Windows 11 with **Smart App Control** enabled, you must either turn Smart App Control off or sign the binary with your own trusted certificate.
2. **Android:** Install `NothingCast-Android.apk` (Android 12–17).
3. Connect both devices to the **same Wi-Fi network** or your **phone's mobile hotspot** (5 GHz recommended for 1080p60).
4. Open NothingCast on both devices, tap **Pair with QR** (or tap your laptop and enter the 6-digit PIN), then tap **Start now** on Android's screen-capture prompt.

---

## Building From Source

### Windows Receiver (C++20 / MSVC)
```powershell
cmake -S windows -B windows/build -A x64
cmake --build windows/build --config Release
```
Output: `windows/build/Release/NothingCastReceiver.exe`

To build the Windows installer (requires [Inno Setup 6](https://jrsoftware.org/isinfo.php)):
```powershell
iscc windows/installer.iss
```
Output: `final/NothingCast-Windows-Setup.exe`

### Android Sender (Gradle / JDK 21)
```powershell
cd android
gradle assembleRelease
```
Output: `android/app/build/outputs/apk/release/app-release.apk`

---

## License
[MIT](LICENSE)
