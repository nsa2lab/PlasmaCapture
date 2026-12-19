# PlasmaCapture

**PlasmaCapture** is a native **KDE Plasma 6 (Wayland)** port of [HyprCapture](https://github.com/gfhdhytghd/HyprCapture).

It reuses HyprCapture's full Qt 6 + `LayerShellQt` interactive UI, annotation editor, HDR backdrop & gain-map HEIC pipeline, OCR live-text layer, macOS-style result thumbnail, desktop pinning, OpenCV scroll stitcher, and PipeWire/PulseAudio + DTLN-AEC audio stack, paired with a standalone **KWin / Plasma 6 Wayland backend** that requires no KWin binary plugin and does not break on KWin ABI updates.

## Open-source Acknowledgements & License

- Ported from [HyprCapture](https://github.com/gfhdhytghd/HyprCapture) (GPL-3.0).
- Annotation interface originally inspired by [Omarchy Screenshot](https://github.com/manateelazycat/omarchy-screenshot) (GPL-3.0-only).
- KDE Wayland protocol definitions in `protocols/` come from KDE `plasma-wayland-protocols` (LGPL-2.1-or-later / MIT-CMU).
- Licensed under the **GNU General Public License v3.0** (see [`LICENSE`](LICENSE)).

## How the KDE Plasma 6 Backend Works

| Subsystem | PlasmaCapture (KDE Plasma 6 Wayland) |
| --- | --- |
| Frozen monitor & window capture (including occluded/off-screen windows, borders, shadows, alpha) | `org.kde.KWin.ScreenShot2` (D-Bus) |
| Window discovery, geometry, Z-order stacking, virtual desktop filtering, PIDs | `org_kde_plasma_window_management` & `org_kde_plasma_virtual_desktop_management` |
| Output layout, HiDPI scale & HDR metadata | `wl_output`, `zxdg_output_manager_v1`, `kde_output_device_registry_v2` |
| Zero-dialog screen, region & window recording + scrolling capture streams | `zkde_screencast_unstable_v1` + `libpipewire-0.3` |
| Scrolling screenshot wheel forwarding | `org_kde_kwin_fake_input` |
| Overlay, annotation editor, pin & result thumbnail surfaces | `LayerShellQt` (`zwlr_layer_shell_v1`) |
| Native HDR preview & ISO 21496-1 gain-map HEIC | `wp_color_manager_v1`, `wp_viewporter`, `zwp_linux_dmabuf_v1`, `libultrahdr` / `libheif` |
| Session lock guard | `org.freedesktop.ScreenSaver` (D-Bus) |
| Configuration | `~/.config/plasmacapture/config.ini` |

## Build Dependencies (Arch Linux)

```sh
sudo pacman -S --needed base-devel cmake ninja pkgconf \
  qt6-base qt6-svg qt6-wayland layer-shell-qt \
  libpipewire libpulse fftw ffmpeg icu openssl glib2 \
  x265 libde265 libjpeg-turbo
# Optional recommended runtime tools (Tesseract enables automatic Live Text & Screen OCR):
sudo pacman -S --needed tesseract tesseract-data-eng tesseract-data-tur libnotify wl-clipboard
```

*(If `nlohmann-json` or `opencv` are not installed system-wide, CMake fetches pinned sources automatically. Pass `-DHYPRCAPTURE_GAINMAP_HEIC=OFF` for a PNG-only build without HEIC.)*

## Build & Install

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
./packaging/install.sh build
```

This installs `plasmacapture`, `plasmacapture-ui`, `plasmacapture-shot`, `plasmacapture-ocr`, `plasmacapture-translate`, `plasmacapture-aec`, the desktop entry (`~/.local/share/applications/org.plasmacapture.PlasmaCapture.desktop`), and the user daemon unit (`~/.config/systemd/user/plasmacapture.service`), cleanly initializes or upgrades default config while preserving user customizations, and restarts the running daemon.

## Usage

```sh
# Interactive overlay (auto-starts daemon if needed)
plasmacapture open-editor             # select target, then annotate, pin, scroll, or use Live Text OCR
plasmacapture ocr                     # select target and interactively select/copy text directly on the image
plasmacapture ocr --copy              # select target and immediately copy all recognized text to clipboard
plasmacapture translate               # select target and translate text directly on the image (100% offline)
plasmacapture open                    # default mode (region / fusion; press O or click OCR for on-image Live Text)
plasmacapture open window             # window selection mode
plasmacapture open fullscreen         # fullscreen capture
plasmacapture quick fullscreen        # immediate capture without overlay

# Recording
plasmacapture record                  # open overlay in recording mode
plasmacapture record-toggle           # start recording or stop active recording
plasmacapture record-stop             # stop active recording
plasmacapture status                  # JSON status (monitors, windows, recording state)

# OCR CLI utilities
plasmacapture-ocr status              # show auto-detected, scene-text model, and configured OCR engine
plasmacapture-ocr install-model       # download & SHA-256 verify offline PP-OCRv5 scene-text model (~12.3 MiB)
plasmacapture-ocr probe               # verify configured OCR engine on built-in sample
plasmacapture-ocr read shot.png       # extract text from a PNG (add --json or --engine auto|scene|tesseract)

# Translation CLI utilities
plasmacapture-translate status                     # show active engine (Google + offline NLLB-200 fallback) and paths
plasmacapture-translate languages                  # list supported 15 languages & NLLB-200 codes
plasmacapture-translate install-model              # download & SHA-256 verify offline NLLB-200 INT8 model (~600 MiB)
plasmacapture-translate probe [--engine ENGINE]    # verify EN->TR and TR->EN translation (auto|google|ctranslate2|ollama|command)
plasmacapture-translate text "Hello, world!" --to tur --engine google
plasmacapture-translate text "Hello, world!" --to tur --engine ctranslate2

# Shell pipelines (blocking PNG output)
plasmacapture-shot > shot.png
plasmacapture-shot --editor -o annotated.png
plasmacapture-shot window | wl-copy -t image/png

# Configuration path
plasmacapture config-path
```

## OCR / Screen Reading & UI Localization

- **Native Offline Neural Scene-Text OCR (PP-OCRv5 + ONNX Runtime)**: Text overlaid on photos, posters, memes, gradients, or video frames (including white/colored/outlined/shadowed text) is detected and recognized natively in C++ using **Microsoft ONNX Runtime** and **PaddlePaddle PP-OCRv5 mobile** (`PP-OCRv5_mobile_det` + `latin_PP-OCRv5_mobile_rec`, full Turkish `çğıöşüÇĞİÖŞÜ` + English + European Latin support, ~12.3 MiB total).
  - Run `plasmacapture-ocr install-model` once to download and verify the commit-pinned, OpenSSL SHA-256-checked models into `$XDG_DATA_HOME/plasmacapture/ocr/models/scene/` (zero silent downloads at runtime; 100% offline once installed).
  - With `ocr_engine = auto` (the default), PlasmaCapture uses the neural scene-text engine whenever installed and automatically falls back to contrast-enhanced Tesseract (`--psm 3` + OpenCV CLAHE / inverted `--psm 11` sparse fallback) otherwise. You can also force `ocr_engine = scene` or `ocr_engine = tesseract` in `~/.config/plasmacapture/config.ini`.
- **Two ways to read text**:
  - **On-Image Live Text Selection (default)**: Run `plasmacapture ocr` (or click **Read Text from Screen (OCR)** / toggle **`O`** in the capture overlay or editor) to highlight recognized text directly over the screenshot, drag-select words/lines (double-click word, triple-click line, `Ctrl+A`, `Ctrl+C`), and copy selected snippets or all text from the floating **Copy / Copy all text** bubble without closing the image.
  - **1-Click Copy All Text**: Run `plasmacapture ocr --copy` for headless copy-all-and-notify, or press **`Shift+O`** (or click **Copy all text**) in the editor toolbar.
- **UI Languages**: Supports `auto` (system locale), `en`, `tr` (Turkish), `zh_CN`, `zh_TW`, `ja`, `de`, `fr`, `es`, and `ko`.

## Translation (Free Google Translate + Offline NLLB-200 / Local Ollama)

- **Smart Hybrid Engine (`translate_engine = auto`)**: Uses **free keyless Google Translate** (`https://translate.googleapis.com/translate_a/single`, batched over HTTPS via `curl -q -K -` with zero user text in argv) for fast, natural idiomatic translations, and **automatically falls back offline** to native C++ **CTranslate2 + SentencePiece** (Meta **NLLB-200-distilled-600M INT8**, ~600 MiB, or `nllb-1.3b`) whenever offline, timed out, or rate-limited.
- **100% Offline Privacy Mode (`translate_engine = ctranslate2`)**: Forces strictly offline local neural translation with zero network calls. Local models are downloaded **only** when explicitly requested via `plasmacapture-translate install-model` or the inline **Download local model** button in Live Text, pinned to an immutable HuggingFace commit SHA with per-file OpenSSL SHA-256 verification.
- **Translation Quality Pipeline (both Cloud & Offline)**: Per-block independent language detection (preserving already-target-language blocks on mixed-language screenshots), ALL-CAPS normalization (preserving technical acronyms like `HDR`, `OCR`, `API`, `KDE`), soft-wrap line joining so wrapped sentences preserve natural SVO ↔ SOV grammar, and beam-4 NLLB-200 decoding.
- **Optional Local Ollama & Custom CLI**: If local Ollama is running on loopback (`http://127.0.0.1:11434`, strictly loopback-enforced), `translate_engine = ollama` (or `auto` offline fallback) can use locally pulled models (`translategemma`, `gemma3`, `qwen2.5`, `aya`, `llama3`). `translate_engine = command` also supports trusted argv-only local CLI binaries (no shell expansion).
- **On-Image Translation Workflows**:
  - **Selection Card**: In Live Text mode, select any word/phrase and press **`T`** or click **Translate** to open an inline selectable translation card with source/target selectors, 1-click **Google ↔ Local** engine toggle, and **Copy translation**.
  - **In-Place Image Translation**: Run `plasmacapture translate` (or press **`Shift+T`** / click **Translate image** in Live Text) to translate all recognized text blocks directly on the image over translucent frosted-glass backdrops with instant **Original / Translated** toggle and selectable translated text.
- **Configuration (`~/.config/plasmacapture/config.ini`)**: `[Translate]` supports `translate_mode`, `translate_engine` (`auto`, `google`, `ctranslate2`, `ollama`, `command`), `translate_source_language`, `translate_target_language` (`auto` resolves from locale and automatically flips `tur <-> eng`), `translate_model`, `translate_model_dir`, `translate_ollama_url`, `translate_command`, and `translate_timeout`.

## KDE Plasma Global Shortcuts

Open **System Settings → Keyboard → Shortcuts → Add New → Application → PlasmaCapture** to bind keys to:
- **Capture & Annotate (Editor + OCR)** (`plasmacapture open-editor`)
- **Read Text from Screen (OCR)** (`plasmacapture ocr`)
- **Translate Text on Screen (Offline)** (`plasmacapture translate`)
- **Capture Region** (`plasmacapture open region`)
- **Capture Window** (`plasmacapture open window`)
- **Capture Fullscreen** (`plasmacapture open fullscreen`)
- **Start/Stop Screen Recording** (`plasmacapture record-toggle`)
