<p align="center">
  <img src="assets/logo.svg" width="96" height="96" alt="tinyflow logo" />
</p>

# tinyflow

> Offline push-to-talk dictation for Windows 11, powered by TinyASR and fresh Blood — 1.8 MB, floating HUD, zero cloud.

`tinyflow` is a tiny, 100% offline push-to-talk voice-to-prompt app for Windows 11 written in the [Blood](https://github.com/anomalyco/blood) programming language (`0.x`) and powered by [TinyASR](https://github.com/dkaraush/tinyasr) (quantized INT4 Zipformer + Silero VAD).

Hold a hotkey anywhere in Windows, speak your prompt, release, and `tinyflow` transcribes locally on CPU and pastes punctuated text straight into the active window or terminal.

<p align="center">
  <img src="assets/demo.gif" width="760" alt="tinyflow floating HUD dictation demo" />
</p>

## How it works

- **Zero UWP / Microsoft Store dependencies:** Uses classic Win32 `winmm.lib` (`waveInOpen` / `waveInAddBuffer`) for 16 kHz mono PCM microphone capture, `user32.lib` (`GetAsyncKeyState`, clipboard, `SendInput`), and `kernel32.lib`. Runs cleanly on stripped/minimal Windows 11 installs.
- **Direct Blood FFI:** `src/ffi_tinyasr.blood` binds `dkaraush/tinyasr`'s C API v10 (`tinyasr_load_file`, `tinyasr_session_new`, `tinyasr_session_push`, `tinyasr_session_finish`, `tinyasr_session_free`, `tinyasr_free`) using Blood `extern service` and a `linear struct` handle (`AsrEngine`) to enforce cleanup at compile time.
- **Double-click & Raycast ready:** Resolves `models\` relative to `tinyflow.exe` (or `%LOCALAPPDATA%\tinyflow\models`), auto-selects up to 4 CPU threads, hides its console window automatically when double-clicked, and puts an icon in the Windows System Tray with live controls for **Language / Model**, **Hotkey**, **Paste Mode**, **Custom Vocabulary (`vocab.txt`)**, and **Start with Windows**.
- **Custom vocabulary biasing:** Edit `vocab.txt` right from the System Tray (or pass `--vocab` / `--words`) to boost niche names, acronyms, and slang via `tinyasr_session_set_context`—changes take effect on your very next dictation.
- **Live language & model switching:** Drop additional TinyASR `.tzf` models (like `ja.tzf` via `.\scripts\download-models.ps1 -ModelName ja.tzf`) into `models\` and switch languages live from the tray menu without restarting.
- **Small Win32 C shims:** `c/win32_shim.c` and `c/win32_hud.c` (compiled automatically by Blood's `Ffi.windows.c_sources`) handle WinMM ring-buffer polling (no driver callback deadlocks), clipboard UTF-16 conversion with retry on busy locks, `SendInput` paste/typing injection, System Tray menu (`Shell_NotifyIconW`), and an anti-aliased bottom-center floating pill HUD (`UpdateLayeredWindow` + `WS_EX_NOACTIVATE` so it never steals keyboard focus).
- **Offline & private:** Zero network requests during dictation. Models sit on disk (~32 MiB `.tzf` + ~2 MiB `silero_vad.onnx`).

## Project layout

```text
tinyflow/
  package.blood               # Blood FFI manifest & Windows link settings
  c/win32_shim.c              # WinMM 16 kHz PCM capture, hotkey polling, clipboard/SendInput
  c/win32_hud.c               # Anti-aliased layered floating pill HUD (never steals focus)
  src/ffi_win32.blood         # Blood extern service wrappers & hotkey/paste enums
  src/ffi_tinyasr.blood       # TinyASR C API v10 FFI, JSON event decoder, 16 kHz WAV reader
  src/main.blood              # CLI flags, push-to-talk event loop, --dry-run, --wav
  src/tinyflow_tests.blood    # VM unit tests (JSON events, WAV decoding, CLI parsers)
  scripts/download-models.ps1 # Downloads & extracts TinyASR English model + Silero VAD
  build.ps1                   # Local build helper
```

## Quick start

### 1. Download `tinyflow-windows-x86_64.exe` and double-click it

Grab the latest `tinyflow-windows-x86_64.exe` from [GitHub Releases](https://github.com/JeraldPascual/tinyflow/releases) and double-click it:
- On first launch, `tinyflow` prompts to download the one-time **~34 MB** TinyASR English model (`en-es-it-pt.tzf`) + Silero VAD (`silero_vad.onnx`) from `TelegramMessenger/TinyASR` on HuggingFace and extracts them natively using Blood's built-in `std.compress.gzip`.
- After that one-time download, `tinyflow` runs **100% offline**—zero network calls during dictation.

*(Optional: you can also pre-download models manually or fetch extra languages like Japanese `ja.tzf` via `.\scripts\download-models.ps1 -ModelName ja.tzf`.)*

### 2. Or build from source

**Option A: No local Rust needed (CI-built `tinyasr.lib` or release binary)**
- Download `tinyflow-windows-x86_64.exe` from GitHub Releases or Actions artifacts, **or**
- Download the CI-built `tinyasr.lib` artifact into `vendor\lib\tinyasr.lib` and build locally with Blood + Clang/LLD:
  ```powershell
  gh run download --name tinyasr-windows-x86_64 -D vendor\lib
  .\build.ps1
  ```

**Option B: Build everything locally (requires Rust + Blood + MSVC Build Tools + Clang/LLD)**
```powershell
.\build.ps1
```

### 3. Run

**Double-click `tinyflow.exe`** (or launch it from **Raycast** / Start Menu / Windows Startup):
- Automatically locates `models\` beside `tinyflow.exe`, uses up to 4 CPU threads, hides the console window, flashes a brief `Ready · Hold Right Alt` pill, and adds a tray icon (click or right-click the tray icon to change **Hotkey**, **Paste Mode**, or **Quit**).

**Or run from a terminal:**
```powershell
# Test microphone capture & transcription in the terminal without auto-pasting
.\tinyflow.exe --dry-run

# Live push-to-talk (hold Right Alt to speak, pastes via Ctrl+V on release)
.\tinyflow.exe

# Use Shift+Insert for Git Bash (mintty), or direct Unicode typing
.\tinyflow.exe --paste shift-insert
.\tinyflow.exe --hotkey f9 --paste type

# Transcribe a 16 kHz mono 16-bit PCM WAV file once and exit
.\tinyflow.exe --wav sample.wav --dry-run
```

## CLI options

| Flag | Short | Default | Description |
| --- | --- | --- | --- |
| `--model <path>` | `-m` | `models/en-es-it-pt.tzf` | Path to uncompressed `.tzf` model (also reads `TINYFLOW_MODEL`) |
| `--vad <path>` | | `models/silero_vad.onnx` | Path to uncompressed Silero VAD ONNX file (also reads `TINYFLOW_VAD`) |
| `--lang <code>` | `-l` | `en` | Single language code supported by the loaded model (`en`, `es`, `it`, `pt`, etc.) |
| `--hotkey <key>` | `-k` | `ralt` | Hold-to-talk key: `ralt`, `rctrl`, `f9`, or `ctrl+space` |
| `--paste <mode>` | `-p` | `ctrl-v` | Text injection mode: `ctrl-v`, `shift-insert`, or `type` |
| `--threads <n>` | `-t` | `0` | TinyASR CPU worker threads (`0` = auto, up to 4 cores) |
| `--beam <n>` | | `0` | Full-context beam width (`0` = default `4`, `1` = greedy/fastest) |
| `--vocab <path>` | | | Custom vocabulary file (auto-loads `vocab.txt` beside `tinyflow.exe` if present) |
| `--words <csv>` | `-w` | | Comma-separated extra words to bias recognition (e.g. `-w "Blood,TinyASR,Raycast"`) |
| `--vocab-score <n>` | | `2.0` | Context biasing boost score for custom vocabulary |
| `--dry-run` | | `false` | Print transcript in terminal without touching clipboard or sending keys |
| `--no-ui` | | `false` | Disable the floating bottom-center HUD pill (terminal status only) |
| `--no-download` | | `false` | Skip first-run automatic download when default models are missing |
| `--wav <path>` | | | Transcribe a 16 kHz mono 16-bit PCM WAV file once and exit |

## Development commands

```powershell
blood check
blood lint
blood test --engine vm
blood build --release -o tinyflow.exe
```

## Windows caveats

- **Elevated windows (UIPI):** Windows blocks a standard (non-Administrator) process from sending `SendInput` keystrokes into an elevated Administrator window. Run `tinyflow` at the same privilege level as your target window if you need to dictate into an elevated terminal.
- **Git Bash (`mintty`):** Uses `Shift+Insert` instead of `Ctrl+V` by default—pass `--paste shift-insert` or `--paste type`.
- **TinyASR license:** `tinyflow` is MIT-licensed; `dkaraush/tinyasr` is Apache-2.0 licensed.
