#!/usr/bin/env node
/**
 * scripts/sim.ts — Launch an unmodified iterate/kit ESP32-S3 firmware binary in
 * mikroverk/esp32sim with real Wi-Fi NAT, I2S mic/speaker WAV hooks, and an
 * optional real-time browser board UI (`--web 8080`).
 *
 * Examples:
 *   pnpm firmware:sim --target waveshare_s3_amoled --web 8080 --config /tmp/sim-cfg.bin
 *   pnpm firmware:sim --target satellite1 --config /tmp/sim-cfg.bin --mic-wav test.wav --wav out.wav --max-seconds 15
 */
import { spawnSync } from "node:child_process";
import { existsSync, mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { homedir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";
import { encodeDeviceConfiguration } from "../src/firmware/config-image.ts";

const ROOT = fileURLToPath(new URL("..", import.meta.url));
const TARGETS_DIR = join(ROOT, "firmware", "targets");

type TargetSimProfile = {
  board: string;
  flashMb: number;
  psramMb: number;
  configOffset: number;
  otaDataOffset: number;
  binName: string;
};

const PROFILES: Record<string, TargetSimProfile> = {
  waveshare_s3_amoled: {
    board: "waveshare-amoled18-v2",
    flashMb: 16,
    psramMb: 8,
    configOffset: 0x510000,
    otaDataOffset: 0x511000,
    binName: "iterate-kit-waveshare-s3-amoled.bin",
  },
  waveshare_s3_rlcd: {
    board: "none",
    flashMb: 16,
    psramMb: 8,
    configOffset: 0x510000,
    otaDataOffset: 0x511000,
    binName: "iterate-kit-waveshare-s3-rlcd.bin",
  },
  satellite1: {
    board: "none",
    flashMb: 16,
    psramMb: 8,
    configOffset: 0x510000,
    otaDataOffset: 0x511000,
    binName: "iterate-kit-satellite1.bin",
  },
  havpe: {
    board: "none",
    flashMb: 16,
    psramMb: 8,
    configOffset: 0x510000,
    otaDataOffset: 0x511000,
    binName: "iterate-kit-havpe.bin",
  },
  stackchan: {
    board: "none",
    flashMb: 16,
    psramMb: 8,
    configOffset: 0x510000,
    otaDataOffset: 0x511000,
    binName: "iterate-kit-stackchan.bin",
  },
  zectrix_note4: {
    board: "none",
    flashMb: 16,
    psramMb: 8,
    configOffset: 0x510000,
    otaDataOffset: 0x511000,
    binName: "iterate-kit-zectrix-note4.bin",
  },
  m5sticks3: {
    board: "none",
    flashMb: 8,
    psramMb: 8,
    configOffset: 0x210000,
    otaDataOffset: 0x211000,
    binName: "iterate-kit-m5sticks3.bin",
  },
};

const { values } = parseArgs({
  options: {
    target: { type: "string", default: "waveshare_s3_amoled" },
    config: { type: "string" },
    "wifi-ssid": { type: "string", default: "iterate-sim" },
    "wifi-password": { type: "string", default: "iterate-sim-psk" },
    "os-base-url": { type: "string", default: "https://iterate.iterate.com" },
    "client-id": { type: "string" },
    "refresh-token-file": { type: "string" },
    web: { type: "string" },
    "mic-wav": { type: "string" },
    wav: { type: "string" },
    "tft-png": { type: "string" },
    pcap: { type: "string" },
    "max-seconds": { type: "string" },
    timeout: { type: "string" },
    esp32sim: { type: "string" },
    rom: { type: "string" },
  },
});

const target = values.target!;
const profile = PROFILES[target];
if (!profile) {
  console.error(`Unknown target "${target}". Expected one of: ${Object.keys(PROFILES).join(", ")}`);
  process.exit(1);
}

const simDir = join(homedir(), ".iterate", "esp32sim");
const esp32simBin = values.esp32sim || join(simDir, "target", "release", "esp32sim");
const romPath = values.rom || join(simDir, "web", "wasm", "fw", "esp32s3_rev0_rom.elf");

if (!existsSync(esp32simBin)) {
  console.error(`esp32sim binary not found at ${esp32simBin}. Build it in ${simDir} first.`);
  process.exit(1);
}
if (!existsSync(romPath)) {
  console.error(
    `ESP32-S3 mask ROM not found at ${romPath}. Run tools/fetch-demo-assets.sh --no-linux in ${simDir}.`,
  );
  process.exit(1);
}

const buildDir = join(TARGETS_DIR, target, "build");
const bootloaderPath = join(buildDir, "bootloader", "bootloader.bin");
const ptablePath = join(buildDir, "partition_table", "partition-table.bin");
const appPath = join(buildDir, profile.binName);
const otaDataPath = join(buildDir, "ota_data_initial.bin");

for (const file of [bootloaderPath, ptablePath, appPath]) {
  if (!existsSync(file)) {
    console.error(`Missing build artifact: ${file}\nBuild the target first with idf.py build.`);
    process.exit(1);
  }
}

// Assemble a full flash image so the unmodified bootloader + app + ITERKIT1 config partition boot cleanly.
const flashSize = profile.flashMb * 1024 * 1024;
const flash = Buffer.alloc(flashSize, 0xff);
flash.set(readFileSync(bootloaderPath), 0x0);
flash.set(readFileSync(ptablePath), 0x8000);
flash.set(readFileSync(appPath), 0x10000);
if (existsSync(otaDataPath)) {
  flash.set(readFileSync(otaDataPath), profile.otaDataOffset);
}

if (values.config) {
  flash.set(readFileSync(values.config), profile.configOffset);
} else {
  const refreshToken = values["refresh-token-file"]
    ? readFileSync(values["refresh-token-file"], "utf8").trim()
    : "sim-placeholder-token";
  const cfg = encodeDeviceConfiguration(
    {
      wifi: { ssid: values["wifi-ssid"]!, password: values["wifi-password"]! },
      iterate: {
        baseUrl: values["os-base-url"]!,
        clientId: values["client-id"] || "https://kit.iterate.com/oauth/client.json",
        refreshToken,
      },
      statusVoice: "off",
    },
    0x1000,
  );
  Buffer.from(cfg).copy(flash, profile.configOffset);
}

const simOutDir = join(ROOT, "firmware", ".build", "sim");
mkdirSync(simOutDir, { recursive: true });
const flashImgPath = join(simOutDir, `${target}-flash.bin`);
writeFileSync(flashImgPath, flash);

const args: string[] = [
  "--chip",
  "s3",
  "--boot",
  "rom",
  "--rom",
  romPath,
  "--board",
  profile.board,
  "--flash-mb",
  String(profile.flashMb),
  "--psram-mb",
  String(profile.psramMb),
  "--flash-image",
  flashImgPath,
  "--wifi",
  `ssid=${values["wifi-ssid"]},psk=${values["wifi-password"]}`,
  "--console",
  "both",
  "--no-dump",
];

if (values.web) args.push("--web", values.web);
if (values["mic-wav"]) args.push("--mic-wav", values["mic-wav"]);
if (values.wav) args.push("--wav", values.wav);
if (values["tft-png"]) args.push("--tft-png", values["tft-png"]);
if (values.pcap) args.push("--pcap", values.pcap);
if (values["max-seconds"]) args.push("--max-seconds", values["max-seconds"]);
if (values.timeout) args.push("--timeout", values.timeout);

console.log(
  `[kit-sim] target=${target} board=${profile.board} wifi=${values["wifi-ssid"]}${values.web ? ` web=http://127.0.0.1:${values.web}/` : ""}`,
);
const res = spawnSync(esp32simBin, args, { stdio: "inherit" });
process.exit(res.status ?? 1);
