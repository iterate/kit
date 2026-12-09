#!/usr/bin/env node
/**
 * scripts/sim-test.ts — Automated end-to-end ESP32-S3 simulator test using
 * mikroverk/esp32sim against our unmodified ESP-IDF v6.1 firmware.
 *
 * Verifies in ~4s wall time:
 *   1. Full ROM -> bootloader -> 8 MB Octal PSRAM -> app_main() boot
 *   2. ES8311 16 kHz duplex I2S audio pipeline (+ 1 kHz mic WAV injection + speaker WAV capture)
 *   3. Unmodified Espressif Wi-Fi WPA2 join + DHCP + DNS + real TLS NAT to iterate.iterate.com
 *   4. CO5300 368x448 AMOLED framebuffer capture (--tft-png)
 *   5. Optional: pass --config <cfg.bin> with a real mind grant to assert `transport state=ready`
 */
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { existsSync, mkdirSync, statSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";

const ROOT = fileURLToPath(new URL("..", import.meta.url));
const OUT_DIR = join(ROOT, "firmware", ".build", "sim-test");
mkdirSync(OUT_DIR, { recursive: true });

const { values } = parseArgs({
  options: {
    target: { type: "string", default: "waveshare_s3_amoled" },
    config: { type: "string" },
    "max-seconds": { type: "string", default: "9" },
  },
});

function writeSineWav(path: string, sampleRate = 16000, freqHz = 1000, seconds = 2): void {
  const numSamples = sampleRate * seconds;
  const dataBytes = numSamples * 2;
  const buf = Buffer.alloc(44 + dataBytes);
  buf.write("RIFF", 0);
  buf.writeUInt32LE(36 + dataBytes, 4);
  buf.write("WAVE", 8);
  buf.write("fmt ", 12);
  buf.writeUInt32LE(16, 16);
  buf.writeUInt16LE(1, 20); // PCM
  buf.writeUInt16LE(1, 22); // mono
  buf.writeUInt32LE(sampleRate, 24);
  buf.writeUInt32LE(sampleRate * 2, 28);
  buf.writeUInt16LE(2, 32);
  buf.writeUInt16LE(16, 34);
  buf.write("data", 36);
  buf.writeUInt32LE(dataBytes, 40);
  for (let i = 0; i < numSamples; i++) {
    const sample = Math.round(Math.sin((2 * Math.PI * freqHz * i) / sampleRate) * 12000);
    buf.writeInt16LE(sample, 44 + i * 2);
  }
  writeFileSync(path, buf);
}

const micWav = join(OUT_DIR, "mic-1khz.wav");
const spkWav = join(OUT_DIR, "spk-out.wav");
const tftPng = join(OUT_DIR, "display.png");
writeSineWav(micWav);

const simArgs = [
  join(ROOT, "scripts", "sim.ts"),
  "--target",
  values.target!,
  "--mic-wav",
  micWav,
  "--wav",
  spkWav,
  "--tft-png",
  tftPng,
  "--max-seconds",
  values["max-seconds"]!,
  "--timeout",
  "30s",
];
if (values.config) simArgs.push("--config", values.config);

const t0 = Date.now();
const res = spawnSync(process.execPath, simArgs, { encoding: "utf8" });
const elapsedMs = Date.now() - t0;
const log = `${res.stdout ?? ""}\n${res.stderr ?? ""}`;

if (res.status !== 0) {
  console.error(log.slice(-4000));
  throw new Error(`esp32sim exited with status ${res.status}`);
}

assert.match(log, /ESP-IDF:\s+v6\.1/, "expected ESP-IDF v6.1 boot banner");
assert.match(log, /Found 8MB PSRAM device/, "expected 8 MB Octal PSRAM");
assert.match(
  log,
  /ES8311 duplex audio ready at 16 kHz/,
  "expected ES8311 16 kHz duplex audio init",
);
assert.match(log, /wifi:connected with /, "expected unmodified Espressif Wi-Fi WPA2 association");
assert.match(log, /esp_netif_handlers: sta ip: 10\.0\.2\.15/, "expected DHCP lease 10.0.2.15");
assert.match(log, /transport state=websocket_connecting/, "expected WebSocket/TLS connect attempt");
assert.match(
  log,
  /nat:\s+[1-9]\d* TCP connections \(0 failed\)/,
  "expected successful TLS/TCP NAT connection",
);
assert.match(
  log,
  /i2s frames out:\s+[1-9]\d{4,}\s+\(i2s0 @ 16000 Hz\)/,
  "expected >10k I2S audio frames",
);

if (values.config) {
  assert.match(log, /transport state=ready/, "expected full Cap'n Web mount with real mind config");
}

assert.ok(
  existsSync(tftPng) && statSync(tftPng).size > 100,
  "expected non-empty AMOLED screenshot PNG",
);
assert.ok(
  existsSync(spkWav) && statSync(spkWav).size > 44,
  "expected non-empty speaker WAV output",
);

console.log(
  `[sim-test] PASS (${elapsedMs} ms wall): target=${values.target} png=${statSync(tftPng).size}B wav=${statSync(spkWav).size}B`,
);
