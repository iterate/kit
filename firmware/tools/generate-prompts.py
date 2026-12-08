#!/usr/bin/env python3
"""Generate offline spoken status prompts (16 kHz mono WAV + 4-bit IMA ADPCM C tables).

Supports:
  - ElevenLabs TTS API  (--provider elevenlabs, env ELEVENLABS_API_KEY)
  - Gemini Voice TTS    (--provider gemini,     env GEMINI_API_KEY)
  - Local WAV directory (--provider wav,        re-encodes committed 16 kHz mono WAVs)
  - Offline dry-run     (--provider dry-run,    generates synthetic tone placeholders)

All output is normalized to -4.6 dBFS (peak 19339, matching firmware/tools/make-sounds.py),
silence-trimmed, written as 16 kHz mono PCM16 .wav files, and packed into a compact
4-bit IMA ADPCM C header (8,000 B/s = 4:1 vs PCM16) matching iterate/kit/ima_adpcm.h.

Zero third-party Python dependencies (stdlib only).
"""

from __future__ import annotations

import argparse
import base64
import json
import math
import os
import pathlib
import struct
import sys
import urllib.error
import urllib.request
import wave

SAMPLE_RATE = 16000
SPEECH_PEAK = 19339  # -4.6 dBFS, matching make-sounds.py

# Order matches enum iterate_kit_announcement in firmware/components/core/include/iterate/kit/announcer.h
PROMPTS: list[tuple[str, str, str]] = [
    (
        "connecting_to_wifi",
        "ITERATE_KIT_ANNOUNCEMENT_CONNECTING_TO_WIFI",
        "Connecting to Wi-Fi.",
    ),
    (
        "wifi_password_rejected",
        "ITERATE_KIT_ANNOUNCEMENT_WIFI_PASSWORD_REJECTED",
        "I couldn't connect to Wi-Fi. Please visit k.iterate.com to set me up.",
    ),
    (
        "wifi_not_found",
        "ITERATE_KIT_ANNOUNCEMENT_WIFI_NOT_FOUND",
        "Can't find the Wi-Fi network. Please visit k.iterate.com to set me up.",
    ),
    (
        "connecting_to_iterate",
        "ITERATE_KIT_ANNOUNCEMENT_CONNECTING_TO_ITERATE",
        "Connecting to iterate.",
    ),
    (
        "iterate_unreachable",
        "ITERATE_KIT_ANNOUNCEMENT_ITERATE_UNREACHABLE",
        "Can't reach iterate. Still trying.",
    ),
    (
        "key_refused",
        "ITERATE_KIT_ANNOUNCEMENT_KEY_REFUSED",
        "Iterate refused my key. Please visit k.iterate.com to set me up again.",
    ),
    (
        "ready",
        "ITERATE_KIT_ANNOUNCEMENT_READY",
        "Ready.",
    ),
    (
        "hello",
        "ITERATE_KIT_ANNOUNCEMENT_HELLO",
        "Hello!",
    ),
    (
        "call_ended",
        "ITERATE_KIT_ANNOUNCEMENT_CALL_ENDED",
        "Call ended.",
    ),
    (
        "incoming_call",
        "ITERATE_KIT_ANNOUNCEMENT_INCOMING_CALL",
        "Incoming call.",
    ),
]

# Standard IMA ADPCM tables — bit-exact mirror of firmware/components/core/src/ima_adpcm.c
IMA_INDEX_TABLE = [
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
]

IMA_STEP_TABLE = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
]


def encode_ima_adpcm(samples: list[int]) -> bytes:
    """Encode signed 16-bit PCM samples to 4-bit IMA ADPCM (low nibble first)."""
    predictor = 0
    step_index = 0

    def encode_one(sample: int) -> int:
        nonlocal predictor, step_index
        step = IMA_STEP_TABLE[step_index]
        diff = sample - predictor
        code = 0
        if diff < 0:
            code = 8
            diff = -diff

        threshold = step
        if diff >= threshold:
            code |= 4
            diff -= threshold
        threshold >>= 1
        if diff >= threshold:
            code |= 2
            diff -= threshold
        threshold >>= 1
        if diff >= threshold:
            code |= 1

        # Exact decoder step update so encoder/decoder stay bit-locked
        recon = step >> 3
        if code & 1:
            recon += step >> 2
        if code & 2:
            recon += step >> 1
        if code & 4:
            recon += step
        predictor = predictor - recon if (code & 8) else predictor + recon
        predictor = max(-32768, min(32767, predictor))
        step_index = max(0, min(88, step_index + IMA_INDEX_TABLE[code]))
        return code

    out = bytearray()
    for i in range(0, len(samples), 2):
        low = encode_one(samples[i])
        high = encode_one(samples[i + 1]) if (i + 1 < len(samples)) else 0
        out.append(low | (high << 4))
    return bytes(out)


def trim_silence(samples: list[int], threshold: int = 220, pad_samples: int = 320) -> list[int]:
    """Trim leading/trailing silence while keeping a 20 ms cushion at both ends."""
    start = 0
    while start < len(samples) and abs(samples[start]) < threshold:
        start += 1
    end = len(samples)
    while end > start and abs(samples[end - 1]) < threshold:
        end -= 1
    if start >= end:
        return samples[: min(len(samples), 1600)]
    start = max(0, start - pad_samples)
    end = min(len(samples), end + pad_samples)
    return samples[start:end]


def normalize_peak(samples: list[int], target_peak: int = SPEECH_PEAK) -> list[int]:
    peak = max((abs(s) for s in samples), default=0)
    if peak == 0:
        return samples
    scale = target_peak / peak
    return [max(-32768, min(32767, int(round(s * scale)))) for s in samples]


def resample_linear(samples: list[int], src_rate: int, dst_rate: int) -> list[int]:
    if src_rate == dst_rate or not samples:
        return samples
    dst_len = max(1, int(round(len(samples) * dst_rate / src_rate)))
    out = [0] * dst_len
    ratio = src_rate / dst_rate
    last = len(samples) - 1
    for i in range(dst_len):
        pos = i * ratio
        idx = int(pos)
        frac = pos - idx
        s0 = samples[min(idx, last)]
        s1 = samples[min(idx + 1, last)]
        out[i] = max(-32768, min(32767, int(round(s0 + (s1 - s0) * frac))))
    return out


def synthesize_elevenlabs(text: str, voice_id: str, model_id: str, api_key: str) -> list[int]:
    url = f"https://api.elevenlabs.io/v1/text-to-speech/{voice_id}?output_format=pcm_16000"
    payload = json.dumps({
        "text": text,
        "model_id": model_id,
        "voice_settings": {
            "stability": 0.6,
            "similarity_boost": 0.75,
        },
    }).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=payload,
        headers={
            "xi-api-key": api_key,
            "Content-Type": "application/json",
            "Accept": "application/octet-stream",
        },
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=30) as resp:
        pcm = resp.read()
    if len(pcm) % 2 != 0:
        pcm = pcm[:-1]
    return list(struct.unpack(f"<{len(pcm) // 2}h", pcm))


def synthesize_gemini(text: str, voice_name: str, model_id: str, api_key: str) -> list[int]:
    url = (
        f"https://generativelanguage.googleapis.com/v1beta/models/"
        f"{model_id}:generateContent?key={api_key}"
    )
    payload = json.dumps({
        "contents": [{"parts": [{"text": f"Say clearly and warmly: {text}"}]}],
        "generationConfig": {
            "responseModalities": ["AUDIO"],
            "speechConfig": {
                "voiceConfig": {
                    "prebuiltVoiceConfig": {"voiceName": voice_name},
                }
            },
        },
    }).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=payload,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=45) as resp:
        body = json.loads(resp.read().decode("utf-8"))
    part = body["candidates"][0]["content"]["parts"][0]["inlineData"]
    raw = base64.b64decode(part["data"])
    # Gemini TTS returns 24 kHz mono signed 16-bit LE PCM
    src_rate = 24000
    mime = part.get("mimeType", "")
    if "rate=" in mime:
        try:
            src_rate = int(mime.split("rate=")[1].split(";")[0])
        except ValueError:
            pass
    if len(raw) % 2 != 0:
        raw = raw[:-1]
    samples = list(struct.unpack(f"<{len(raw) // 2}h", raw))
    return resample_linear(samples, src_rate, SAMPLE_RATE)


def synthesize_openai(text: str, voice: str, model: str, api_key: str) -> list[int]:
    """Synthesize natural speech via OpenAI Audio Speech API (24 kHz PCM16 -> 16 kHz mono)."""
    url = "https://api.openai.com/v1/audio/speech"
    body = json.dumps({
        "model": model,
        "voice": voice,
        "input": text,
        "response_format": "pcm",
    }).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=body,
        headers={
            "Authorization": f"Bearer {api_key}",
            "Content-Type": "application/json",
        },
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=30) as resp:
        raw = resp.read()
    if len(raw) % 2 != 0:
        raw = raw[:-1]
    samples = list(struct.unpack(f"<{len(raw) // 2}h", raw))
    return resample_linear(samples, 24000, SAMPLE_RATE)


def synthesize_dry_run(text: str, idx: int) -> list[int]:
    """Generate a short deterministic chime proportional to phrase length (offline test)."""
    duration_s = max(0.35, min(2.2, len(text) * 0.032))
    count = int(duration_s * SAMPLE_RATE)
    freq = 440.0 + idx * 45.0
    samples = []
    for n in range(count):
        env = min(1.0, n / 400.0, (count - n) / 400.0)
        val = int(round(math.sin(2.0 * math.pi * freq * n / SAMPLE_RATE) * SPEECH_PEAK * env))
        samples.append(val)
    return samples


def read_wav_16k(path: pathlib.Path) -> list[int]:
    with wave.open(str(path), "rb") as w:
        if w.getnchannels() != 1 or w.getsampwidth() != 2 or w.getcomptype() != "NONE":
            raise SystemExit(f"{path}: expected mono 16-bit PCM WAV")
        raw = w.readframes(w.getnframes())
        samples = list(struct.unpack(f"<{len(raw) // 2}h", raw))
        return resample_linear(samples, w.getframerate(), SAMPLE_RATE)


def write_wav_16k(path: pathlib.Path, samples: list[int]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SAMPLE_RATE)
        w.writeframes(struct.pack(f"<{len(samples)}h", *samples))


def write_c_include(path: pathlib.Path, entries: list[tuple[str, str, str, bytes, int]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    total_adpcm = sum(len(adpcm) for _, _, _, adpcm, _ in entries)
    total_pcm = sum(nsamp * 2 for _, _, _, _, nsamp in entries)
    with path.open("w", encoding="utf-8") as out:
        out.write(
            "/* GENERATED by firmware/tools/generate-prompts.py — do not edit.\n"
            f" * Format: 16 kHz mono 4-bit IMA ADPCM (64 kbps, low nibble first).\n"
            f" * Total flash: {total_adpcm} bytes ({total_adpcm / 1024:.1f} KiB) vs "
            f"{total_pcm} bytes ({total_pcm / 1024:.1f} KiB) raw PCM16.\n"
            " */\n\n"
        )
        for slug, _, text, adpcm, nsamp in entries:
            out.write(f"/* \"{text}\" ({nsamp / SAMPLE_RATE:.2f} s, {len(adpcm)} bytes ADPCM) */\n")
            out.write(f"static const uint8_t prompt_{slug}_adpcm[] = {{\n")
            for i in range(0, len(adpcm), 20):
                chunk = ",".join(str(b) for b in adpcm[i : i + 20])
                out.write(f"  {chunk},\n")
            out.write("};\n\n")

        out.write(
            "struct iterate_kit_offline_prompt {\n"
            "  const uint8_t *adpcm;\n"
            "  uint32_t adpcm_bytes;\n"
            "  uint32_t sample_count;\n"
            "};\n\n"
            "static const struct iterate_kit_offline_prompt "
            "iterate_kit_offline_prompts[ITERATE_KIT_ANNOUNCEMENT_COUNT] = {\n"
            "  [ITERATE_KIT_ANNOUNCEMENT_NONE] = {NULL, 0U, 0U},\n"
        )
        for slug, enum_name, _, adpcm, nsamp in entries:
            out.write(
                f"  [{enum_name}] = "
                f"{{prompt_{slug}_adpcm, {len(adpcm)}U, {nsamp}U}},\n"
            )
        out.write("};\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--provider",
        choices=["openai", "elevenlabs", "gemini", "wav", "dry-run"],
        required=True,
    )
    parser.add_argument("--wav-dir", type=pathlib.Path, required=True, help="Directory for 16 kHz mono WAVs")
    parser.add_argument("--output-inc", type=pathlib.Path, required=True, help="Generated C .inc file path")
    parser.add_argument("--voice", default=None, help="ElevenLabs voice_id or Gemini voiceName")
    parser.add_argument("--model", default=None, help="Provider TTS model ID")
    args = parser.parse_args()

    entries: list[tuple[str, str, str, bytes, int]] = []
    for idx, (slug, enum_name, text) in enumerate(PROMPTS):
        wav_path = args.wav_dir / f"{slug}.wav"
        if args.provider == "wav":
            samples = read_wav_16k(wav_path)
        elif args.provider == "openai":
            api_key = os.environ.get("OPENAI_API_KEY", "")
            if not api_key:
                raise SystemExit("OPENAI_API_KEY is required for --provider openai")
            voice_name = args.voice or "marin"
            model_id = args.model or "gpt-4o-mini-tts"
            samples = synthesize_openai(text, voice_name, model_id, api_key)
        elif args.provider == "elevenlabs":
            api_key = os.environ.get("ELEVENLABS_API_KEY", "")
            if not api_key:
                raise SystemExit("ELEVENLABS_API_KEY is required for --provider elevenlabs")
            voice_id = args.voice or "EXAVITQu4vr4xnSDxMaL"  # Sarah
            model_id = args.model or "eleven_flash_v2_5"
            samples = synthesize_elevenlabs(text, voice_id, model_id, api_key)
        elif args.provider == "gemini":
            api_key = os.environ.get("GEMINI_API_KEY", "")
            if not api_key:
                raise SystemExit("GEMINI_API_KEY is required for --provider gemini")
            voice_name = args.voice or "Kore"
            model_id = args.model or "gemini-2.5-flash-preview-tts"
            samples = synthesize_gemini(text, voice_name, model_id, api_key)
        else:
            samples = synthesize_dry_run(text, idx)

        samples = normalize_peak(trim_silence(samples))
        if args.provider != "wav":
            write_wav_16k(wav_path, samples)
        adpcm = encode_ima_adpcm(samples)
        entries.append((slug, enum_name, text, adpcm, len(samples)))
        print(
            f"  {slug:24s}  {len(samples) / SAMPLE_RATE:5.2f}s  "
            f"PCM={len(samples) * 2:6d} B  ADPCM={len(adpcm):5d} B"
        )

    write_c_include(args.output_inc, entries)
    total_adpcm = sum(len(e[3]) for e in entries)
    total_sec = sum(e[4] for e in entries) / SAMPLE_RATE
    print(
        f"Wrote {args.output_inc}: {len(entries)} prompts, {total_sec:.2f}s total, "
        f"{total_adpcm} bytes ({total_adpcm / 1024:.1f} KiB) IMA ADPCM."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
