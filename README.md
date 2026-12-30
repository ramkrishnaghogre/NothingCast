# NothingCast

Wireless, **audio + video only**, **end-to-end encrypted** screen projection from Android to Windows **without Developer Options or USB Debugging**.

Built with:
- **Android Sender (`android/`):** Kotlin, Jetpack Compose, Material 3 (Material You), `MediaProjection`, `AudioPlaybackCapture`, hardware H.264 High Profile `MediaCodec`, and Google Code Scanner for QR pairing.
- **Windows Receiver (`windows/`):** Native C++20, Direct3D 11 + Media Foundation **D3D11VA hardware decode**, zero-copy `ID3D11VideoProcessor` presentation, WASAPI audio, Windows CNG crypto, and Direct2D Material 3 pairing UI.

---

## Features
- **Zero Developer Options / Zero ADB:** Uses standard Android `MediaProjection` + `AudioPlaybackCapture` APIs only—no `AccessibilityService`, so banking and UPI apps stay unblocked.
- **No Internet Required:** Works 100% locally over Wi-Fi or your phone's mobile hotspot.
- **End-to-End Encrypted:** Ephemeral **ECDH P-256** key exchange authenticated by QR code or 6-digit PIN on first pair, **ECDSA P-256** pinned-key resume for 1-tap reconnects, and hardware-accelerated **AES-256-GCM** per-frame encryption on dedicated control (`47820`) and reliable media (`47821`) TCP channels.
- **Smooth Buffered A/V Sync:** Configurable synchronized audio/video playout buffer (`200 / 400 / 750 ms`, default `400 ms`) with a 1 ms waitable timer pacer and private GPU texture ring queue for jitter-free 1080p60 playback.
- **Lightweight:** Single standalone Windows `.exe` with zero external DLL dependencies.

See [PROTOCOL.md](PROTOCOL.md) for the exact wire protocol and cryptographic specification.

---

## Windows Receiver Shortcuts
| Key | Action |
| :--- | :--- |
| `F11` / Double-click | Toggle fullscreen |
| `B` | Cycle A/V buffer (`200` / `400` / `750 ms`) |
| `M` | Mute / unmute audio |
| `S` | Toggle live stats HUD |
| `R` | Generate new pairing PIN |
| `C` | Clear paired devices |
| `Esc` | Exit fullscreen / disconnect |

---

## Building From Source

### Windows Receiver (C++20 / MSVC 2022)
```powershell
cmake -S windows -B windows/build -G "Visual Studio 17 2022" -A x64
cmake --build windows/build --config Release
```
Output: `windows/build/Release/NothingCastReceiver.exe`

To allow local connections on a Public Wi-Fi/hotspot profile, run `windows/setup_firewall.ps1` as Administrator (or allow the prompt when launching).

### Android Sender (Gradle / JDK 17+)
```powershell
cd android
gradle assembleDebug
```
Output: `android/app/build/outputs/apk/debug/app-debug.apk`

---

## Code Signing Policy
Free code signing for Windows release builds is intended to be provided through **[SignPath Foundation](https://signpath.org/)** using automated GitHub Actions builds (see `.github/workflows/release.yml`).

- **Committers and reviewers:** Repository maintainer(s) only.
- **Build reproducibility:** Every signed binary is built directly from public source on GitHub-hosted runners (`windows-latest`).

---

## License
[MIT](LICENSE)
