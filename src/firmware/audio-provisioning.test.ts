import { describe, expect, it } from "vitest";
import {
  AUDIO_PROVISIONING_FRAME_BYTES,
  AUDIO_PROVISIONING_MAGIC,
  chunkProvisioningPayload,
  compactMindHost,
  crc16Ccitt,
  packCompactProvisioningConfig,
} from "./audio-provisioning.ts";

describe("audio-provisioning", () => {
  it("compacts mind URLs and hosts cleanly", () => {
    expect(compactMindHost("https://iterate.iterate.com/")).toBe("iterate.iterate.com");
    expect(compactMindHost("https://iterate.templestein.family")).toBe("templestein.family");
    expect(compactMindHost("iterate.example.org")).toBe("example.org");
  });

  it("packs and chunks credentials into CRC16-verified 64-byte 0xA2 frames", () => {
    const packed = packCompactProvisioningConfig({
      wifiSsid: "mispwoso-iot",
      wifiPassword: "thanksforallthedevices",
      mindHost: "https://iterate.iterate.com",
      oauthToken: "tok_0123456789abcdef0123456789abcdef",
      clientId: "client_satellite1_test_001",
    });

    const frames = chunkProvisioningPayload(packed, 7);
    expect(frames.length).toBe(3);

    const reassembled: number[] = [];
    for (let i = 0; i < frames.length; i += 1) {
      const f = frames[i]!;
      expect(f.length).toBe(AUDIO_PROVISIONING_FRAME_BYTES);
      expect(f[0]).toBe(AUDIO_PROVISIONING_MAGIC);
      expect(f[1]).toBe(7);
      expect(f[2]).toBe((i << 4) | frames.length);
      const dataLen = f[3]!;
      const crcInput = new Uint8Array(4 + dataLen);
      crcInput.set(f.subarray(0, 4), 0);
      crcInput.set(f.subarray(6, 6 + dataLen), 4);
      const expectedCrc = crc16Ccitt(crcInput);
      const gotCrc = f[4]! | (f[5]! << 8);
      expect(gotCrc).toBe(expectedCrc);
      for (let j = 0; j < dataLen; j += 1) reassembled.push(f[6 + j]!);
    }

    expect(new Uint8Array(reassembled)).toEqual(packed);
  });

  it("rejects empty SSID", () => {
    expect(() =>
      packCompactProvisioningConfig({
        wifiSsid: "",
        wifiPassword: "pw",
        mindHost: "iterate.com",
        oauthToken: "tok",
        clientId: "cid",
      }),
    ).toThrow(/wifiSsid/);
  });
});
