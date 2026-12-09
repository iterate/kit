/**
 * Acoustic ("audio-modem") provisioning frame encoder.
 *
 * Produces CRC16-protected 64-byte `0xA2` frames wire-compatible with
 * `firmware/components/audio/src/audio_provisioning.cpp` (`GGWaveRxLite` 824 B decoder)
 * and `ggwave.js` (`AUDIBLE_FAST` / `AUDIBLE_NORMAL` / `AUDIBLE_FASTEST`).
 */

export const AUDIO_PROVISIONING_MAGIC = 0xa2;
export const AUDIO_PROVISIONING_FRAME_BYTES = 64;
export const AUDIO_PROVISIONING_HEADER_BYTES = 6;
export const AUDIO_PROVISIONING_MAX_CHUNK_DATA =
  AUDIO_PROVISIONING_FRAME_BYTES - AUDIO_PROVISIONING_HEADER_BYTES; // 58
export const AUDIO_PROVISIONING_MAX_CHUNKS = 8;

export interface AudioProvisioningPayload {
  wifiSsid: string;
  wifiPassword: string;
  mindHost: string;
  oauthToken: string;
  clientId: string;
}

const encoder = new TextEncoder();

export function crc16Ccitt(bytes: Uint8Array): number {
  let crc = 0xffff;
  for (let i = 0; i < bytes.length; i += 1) {
    crc ^= bytes[i]! << 8;
    for (let b = 0; b < 8; b += 1) {
      crc = (crc & 0x8000) !== 0 ? ((crc << 1) ^ 0x1021) & 0xffff : (crc << 1) & 0xffff;
    }
  }
  return crc;
}

function appendLengthPrefixed(parts: Uint8Array[], value: string, maxLen: number, label: string) {
  const bytes = encoder.encode(value);
  if (bytes.length > maxLen) {
    throw new RangeError(`${label} exceeds ${maxLen} bytes (${bytes.length})`);
  }
  const chunk = new Uint8Array(1 + bytes.length);
  chunk[0] = bytes.length;
  chunk.set(bytes, 1);
  parts.push(chunk);
}

/** Normalize a Mind URL (`https://iterate.example.com`) into its compact host form (`example.com`). */
export function compactMindHost(mindUrlOrHost: string): string {
  const trimmed = mindUrlOrHost.trim().replace(/\/+$/, "");
  const withoutScheme = trimmed.replace(/^https?:\/\//i, "");
  if (/^iterate\./i.test(withoutScheme)) {
    const rest = withoutScheme.slice("iterate.".length);
    /* Keep "iterate.iterate.com" intact if stripping would leave a bare "iterate.com" (which starts with "iterate."). */
    if (!/^iterate\./i.test(rest)) return rest;
  }
  return withoutScheme;
}

/** Pack credentials into the compact length-prefixed binary format expected by `audio_provisioning.cpp`. */
export function packCompactProvisioningConfig(payload: AudioProvisioningPayload): Uint8Array {
  if (!payload.wifiSsid.trim()) {
    throw new RangeError("wifiSsid is required for acoustic provisioning");
  }
  const parts: Uint8Array[] = [];
  appendLengthPrefixed(parts, payload.wifiSsid, 32, "wifiSsid");
  appendLengthPrefixed(parts, payload.wifiPassword, 64, "wifiPassword");
  appendLengthPrefixed(parts, compactMindHost(payload.mindHost), 95, "mindHost");
  appendLengthPrefixed(parts, payload.oauthToken, 160, "oauthToken");
  appendLengthPrefixed(parts, payload.clientId, 192, "clientId");

  const total = parts.reduce((sum, p) => sum + p.length, 0);
  const out = new Uint8Array(total);
  let off = 0;
  for (const part of parts) {
    out.set(part, off);
    off += part.length;
  }
  return out;
}

/**
 * Split a packed payload into fixed 64-byte `0xA2` frames with CRC16-CCITT, ready
 * to be encoded one-by-one into audible FSK chirps via `ggwave.js`.
 */
export function chunkProvisioningPayload(
  packed: Uint8Array,
  sessionId: number = Math.floor(Math.random() * 255) + 1,
): Uint8Array[] {
  if (packed.length === 0) {
    throw new RangeError("packed provisioning payload cannot be empty");
  }
  const totalChunks = Math.ceil(packed.length / AUDIO_PROVISIONING_MAX_CHUNK_DATA);
  if (totalChunks > AUDIO_PROVISIONING_MAX_CHUNKS) {
    throw new RangeError(
      `payload too large for acoustic provisioning (${packed.length} B > ${
        AUDIO_PROVISIONING_MAX_CHUNKS * AUDIO_PROVISIONING_MAX_CHUNK_DATA
      } B)`,
    );
  }
  const sess = sessionId & 0xff;
  const frames: Uint8Array[] = [];
  for (let seq = 0; seq < totalChunks; seq += 1) {
    const start = seq * AUDIO_PROVISIONING_MAX_CHUNK_DATA;
    const slice = packed.subarray(start, Math.min(packed.length, start + AUDIO_PROVISIONING_MAX_CHUNK_DATA));
    const frame = new Uint8Array(AUDIO_PROVISIONING_FRAME_BYTES);
    frame[0] = AUDIO_PROVISIONING_MAGIC;
    frame[1] = sess;
    frame[2] = ((seq & 0x0f) << 4) | (totalChunks & 0x0f);
    frame[3] = slice.length;
    frame.set(slice, AUDIO_PROVISIONING_HEADER_BYTES);

    const crcInput = new Uint8Array(4 + slice.length);
    crcInput[0] = frame[0];
    crcInput[1] = frame[1];
    crcInput[2] = frame[2];
    crcInput[3] = frame[3];
    crcInput.set(slice, 4);
    const crc = crc16Ccitt(crcInput);
    frame[4] = crc & 0xff;
    frame[5] = (crc >> 8) & 0xff;
    frames.push(frame);
  }
  return frames;
}
