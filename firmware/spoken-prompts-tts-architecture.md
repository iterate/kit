# Spoken Prompts, Streamed Audio & Mind On-Demand TTS Architecture

Replaces the deleted `tinyvoice` phoneme synthesizer with real spoken feedback and a unified speaker playback pipeline across four audio sources:

1. **Offline spoken prompts** (flash-resident 16 kHz mono IMA ADPCM, available before Wi-Fi).
2. **Online streamed audio assets** (HTTPS from `iterate.com`, `*.iterate.com`, or the board's configured mind host).
3. **Mind on-demand TTS announcements** (mind synthesizes TTS and streams it to the device via `speaker.playUrl` / `speaker.playPcm` — no TTS API keys on the board, lighter than starting a WebRTC call).
4. **Background music / Spotify streaming** (lowest priority; cleanly preempted/paused when an announcement, wake word, or voice call starts, and resumed afterwards).

---

## 1. Flash, RAM & CPU Budget

### Measured OTA Flash Headroom (current `webrtc-calls` builds)

| Board                             | Partition table       |               OTA slot |          Current `.bin` | Free headroom |
| --------------------------------- | --------------------- | ---------------------: | ----------------------: | ------------: |
| **M5StickS3** (tightest)          | `partitions-8mb.csv`  | 2,048 KiB (`0x200000`) | 1,703 KiB (1,743,872 B) |   **345 KiB** |
| HA Voice PE                       | `partitions-16mb.csv` | 5,120 KiB (`0x500000`) | 1,753 KiB (1,795,520 B) |     3,367 KiB |
| Satellite1                        | `partitions-16mb.csv` | 5,120 KiB (`0x500000`) | 1,920 KiB (1,965,616 B) |     3,200 KiB |
| StackChan                         | `partitions-16mb.csv` | 5,120 KiB (`0x500000`) | 1,814 KiB (1,857,616 B) |     3,306 KiB |
| Waveshare AMOLED / RLCD / ZECTRIX | `partitions-16mb.csv` | 5,120 KiB (`0x500000`) |         1,438–1,534 KiB |    >3,580 KiB |

### Codec Comparison for Offline Prompts (~13–15 s across 9–10 phrases at 16 kHz mono)

| Codec                         |              Bitrate |       15 s Flash | RAM State |                   Code Size | Fits M5StickS3?                            |
| ----------------------------- | -------------------: | ---------------: | --------: | --------------------------: | ------------------------------------------ |
| Raw PCM16 (16 kHz)            |   256 kbps (32 KB/s) |          480 KiB |       0 B |                         0 B | **No** (exceeds 345 KiB free)              |
| **IMA ADPCM (16 kHz, 4-bit)** | **64 kbps (8 KB/s)** | **~104–120 KiB** |   **4 B** |                **<1.5 KiB** | **Yes (~225 KiB spare)**                   |
| Opus (16 kbps via `libopus`)  |     16 kbps (2 KB/s) |          ~30 KiB |   ~20 KiB | Already linked (`esp_peer`) | Yes, but pulls `libopus` into offline path |

**Choice for Layer 1 (offline prompts): 16 kHz mono 4-bit IMA ADPCM.**

- Self-contained C99 in `components/core/src/ima_adpcm.c` (zero heap, zero external dependencies, passes `verify_core_boundary.cmake`, host-testable under ASan/UBSan).
- Decodes in 20 ms chunks (160 ADPCM bytes -> 320 PCM16 samples = 640 bytes) in <0.5% ESP32-S3 CPU.
- Leaves >220 KiB of OTA headroom even on M5StickS3.

### Runtime RAM Budget

| Component                                     |                Internal SRAM |   PSRAM | Notes                                                                                      |
| --------------------------------------------- | ---------------------------: | ------: | ------------------------------------------------------------------------------------------ |
| `iterate_kit_ima_adpcm_state`                 |                          4 B |     0 B | Inside `iterate_kit_audio_player`                                                          |
| `iterate_kit_audio_player`                    |                        ~64 B |     0 B | Arbitrator + WAV parser + ADPCM state                                                      |
| `speaker.playPcm` decode scratch              |                      9.5 KiB |     0 B | 5,464 B base64 + 4,096 B decoded (matches `screen.c` 4 KiB chunk budget)                   |
| HTTPS audio streamer task (when active)       | 8 KiB stack + 4 KiB read buf |     0 B | Reuses `esp_http_client` + `esp_crt_bundle_attach` on Core 0 (priority 4); freed when idle |
| Shared speaker playout ring (`voice_playout`) |                          0 B | 320 KiB | **Already allocated** (`ITERATE_KIT_VOICE_SPEAKER_BUFFER_BYTES`, 10 s jitter buffer)       |

---

## 2. Three-Layer Design

### Layer 1: Offline On-Device Spoken Prompts

- Policy stays in `components/core/src/announcer.c` (unchanged: boot narration with 1 s settle / 3 min cap, wake-word "Hello!", offline press reason, "Call ended.").
- Clips are recorded once with ElevenLabs or Gemini TTS via `firmware/tools/generate-prompts.py`:
  ```sh
  ELEVENLABS_API_KEY=... python3 firmware/tools/generate-prompts.py \
    --provider elevenlabs \
    --wav-dir firmware/assets/prompts \
    --output-inc firmware/assets/prompts/prompts_generated.inc
  ```
  Committed 16 kHz mono WAVs can be deterministically re-baked in CI with `--provider wav` (no API keys in CI, matching `make-sounds.py`).
- In `voice_loop.c`'s `status_voice_say(phrase, now)`, the clip is streamed from flash `.rodata` through `iterate_kit_audio_player_play_flash_adpcm(...)` directly into `on_speaker_pcm` (or decoded into PSRAM for `board->play_clip`).

### Layer 2: Online Streamed Audio Assets over HTTPS

- `iterate_kit_audio_url_allowed(url, mind_host)` enforces:
  - `https://` only (rejects `http://`, userinfo `@`, whitespace/control chars).
  - Host must be `iterate.com`, `*.iterate.com` (e.g. `k.iterate.com`), or the board's configured `mind_host` (e.g. `iterate.templestein.family`).
- Platform streamer task (`audio_http_stream.c` on ESP-IDF, matching `system_update.c`'s `esp_http_client` + `esp_crt_bundle_attach` pattern):
  - Runs on Core 0 at low priority (4) so audio DMA and capture on Core 1 are never starved.
  - Reads 4 KiB chunks and feeds `iterate_kit_audio_player_feed(&player, &sink, gen, buf, n)`.
  - `sink.emit_pcm` calls `on_speaker_pcm`, feeding the existing `voice_playout` ring with its prefill, lag-catchup, and amplifier-phase lifecycle (`ARRIVED -> FEEDING -> DRAINING -> QUIET`).
  - Checks `generation` on every chunk; if preempted by a voice call or `speaker.stop()`, aborts the HTTP stream cleanly within one read timeout.
  - Supports three formats:
    - `wav`: streaming RIFF/WAVE header parser (validates 16 kHz mono PCM16, skips `LIST`/`JUNK`/`fact` chunks, supports unknown-length `0xFFFFFFFF` streamed TTS WAVs).
    - `pcm16`: raw 16 kHz mono signed 16-bit LE (handles odd-byte chunk boundaries automatically).
    - `adpcm`: raw 4-bit IMA ADPCM (64 kbps — 4x lower Wi-Fi bandwidth than PCM16).

### Layer 3: Mind On-Demand TTS Announcements

The ESP32 holds **no TTS API keys**. The mind already holds OpenAI / ElevenLabs / Gemini keys and exposes a helper such as `device.speaker.say(text, { voice?, priority? })`:

```
Mind (Worker / @iterate-com/voice)              ESP32-S3 Board
----------------------------------              --------------
1. Mint short-lived signed token URL:
   https://iterate.<domain>/tts/<id>.wav
   (or .adpcm) backed by streaming TTS
2. Cap'n Web RPC:
   speaker.playUrl({
     url: "https://iterate.<domain>/tts/<id>.wav",
     format: "wav",
     priority: "announcement"
   }) ----------------------------------------> 3. Validate URL + priority
                                                4. Arbitrate (pause music if playing;
                                                   reject if live call is active)
                                                5. Reply `true` immediately
6. Stream chunked TTS audio <==== HTTPS GET === 6. Core 0 HTTP task streams 4 KiB chunks
   (first byte in ~250 ms)                         -> audio_player_feed()
                                                   -> on_speaker_pcm()
                                                   -> voice_playout -> I2S DAC
```

For ultra-short clips (<512 ms ADPCM / <128 ms PCM16, e.g., a custom chime or single word), the mind can call `speaker.playPcm({ data: "<base64>", format: "adpcm", priority: "announcement" })` directly over the existing Cap'n Web WebSocket — saving the ~200 ms TLS handshake.

---

## 3. Unified Speaker Capability API (`speaker.h` / `speaker.c`)

All methods live on the existing `speaker` capability module:

| Method              | Arguments                                                                                   | Reply                  | Notes                                    |
| ------------------- | ------------------------------------------------------------------------------------------- | ---------------------- | ---------------------------------------- |
| `speaker.setVolume` | `{ percent: 0..100 }`                                                                       | `{ percent, ceiling }` | Existing                                 |
| `speaker.volume`    | `()`                                                                                        | `{ percent, ceiling }` | Existing                                 |
| `speaker.playUrl`   | `{ url, format?: "wav"\|"pcm16"\|"adpcm", priority?: "announcement"\|"music"\|"prompt" }`   | `true`                 | Validates `https://` + host allowlist    |
| `speaker.playPcm`   | `{ data: base64, format?: "pcm16"\|"adpcm", priority?: "announcement"\|"music"\|"prompt" }` | `true`                 | Up to 4,096 decoded bytes per call       |
| `speaker.stop`      | `()`                                                                                        | `true`                 | Cancels non-call playback & flushes ring |

All new driver callbacks (`play_url`, `play_pcm`, `stop`, `mind_host`) are optional (`NULL` -> `ITERATE_KIT_UNAVAILABLE`), preserving 100% compatibility with existing boards.

---

## 4. Unified Priority Arbitration & Spotify / Music Compatibility

`iterate_kit_audio_player` arbitrates four strict priority levels:

| Priority       | Value | Owner                                    | Preemption behavior                                                                                     |
| -------------- | ----: | ---------------------------------------- | ------------------------------------------------------------------------------------------------------- |
| `CALL`         |     3 | Live WebRTC voice call / wake word       | Always wins; calls `abandon_speaker_audio()`, suspends `MUSIC`, aborts any `ANNOUNCEMENT`               |
| `PROMPT`       |     2 | Offline status prompts / local chimes    | Preempts `ANNOUNCEMENT` & `MUSIC`; rejected during active `CALL`                                        |
| `ANNOUNCEMENT` |     1 | Mind TTS (`speaker.playUrl` / `playPcm`) | Preempts & suspends `MUSIC`; rejected during `CALL` or `PROMPT`                                         |
| `MUSIC`        |     0 | Spotify / background music stream        | Runs when speaker is idle; `finish()` / `stop()` of higher-priority audio returns `resume_music = true` |

This fits both Spotify options in `SPOTIFY_STREAMING_BRIEF.md`:

- **Mind/Beelink-assisted `librespot` -> HTTPS/WS stream**: feeds `speaker.playUrl({ url, format: "adpcm"|"pcm16", priority: "music" })` straight into `iterate_kit_audio_player` -> `voice_playout`.
- **On-device `cspot`**: hooks its PCM output into the same `MUSIC` priority slot and honors the pause/resume signal whenever `ANNOUNCEMENT` or `CALL` preempts it.

---

## 5. Wiring into `voice_loop.c` (deferred while `satellite1-calls` edits `voice_loop.c`)

Once `satellite1-calls` lands its `voice_loop.c` changes, wiring takes ~40 lines:

1. Add `struct iterate_kit_audio_player audio_player;` to `runtime`, initialized in `iterate_kit_voice_loop_init`.
2. Provide `audio_sink = { .flush = abandon_speaker_audio_thunk, .emit_pcm = on_speaker_pcm }`.
3. On call start / wake word: `iterate_kit_audio_player_begin(&runtime.audio_player, &audio_sink, ITERATE_KIT_AUDIO_PRIORITY_CALL, ITERATE_KIT_AUDIO_FORMAT_PCM16, &call_gen)`.
4. In `status_voice_say()`: look up `iterate_kit_offline_prompts[phrase]` and call `iterate_kit_audio_player_play_flash_adpcm(...)`.
5. Attach `play_url`, `play_pcm`, `stop`, and `mind_host` to `runtime.facts->speaker` when initializing `iterate_kit_speaker`.
