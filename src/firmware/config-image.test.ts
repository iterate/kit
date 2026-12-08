import { expect, test } from "vitest";
import {
  crc32,
  encodeDeviceConfiguration,
  normalizeOsBaseUrl,
  type DeviceConfiguration,
} from "./config-image.ts";

const configuration: DeviceConfiguration = {
  wifi: { ssid: "studio", password: "correct horse battery staple" },
  iterate: {
    baseUrl: "https://os.iterate.com",
    projectId: "prj_voice_lab",
    projectApiKey: "itxk_secret",
  },
  statusVoice: "greensleeves",
};

test("normalizeOsBaseUrl: defaults a bare host to HTTPS", () => {
  expect(normalizeOsBaseUrl("os.iterate.com")).toBe("https://os.iterate.com");
});

test("normalizeOsBaseUrl: preserves an explicit local HTTP origin", () => {
  expect(normalizeOsBaseUrl("http://localhost:5173")).toBe("http://localhost:5173");
});

test("normalizeOsBaseUrl: rejects paths so the device cannot silently dial the wrong endpoint", () => {
  expect(() => normalizeOsBaseUrl("https://os.iterate.com/not-os")).toThrow("must be an origin");
});

test("encodeDeviceConfiguration: writes fields the firmware's own decoder accepts", () => {
  const image = encodeDeviceConfiguration(configuration, 512);
  const fields = decodeLikeFirmware(image);

  expect(fields.get(1)).toBe("studio");
  expect(fields.get(2)).toBe("correct horse battery staple");
  expect(fields.get(3)).toBe("https://os.iterate.com");
  expect(fields.get(4)).toBe("prj_voice_lab");
  expect(fields.get(5)).toBe("itxk_secret");
  expect(fields.get(6)).toBe("greensleeves");
  // Every field the firmware requires, the status voice, and nothing it would reject.
  expect([...fields.keys()].sort()).toEqual([1, 2, 3, 4, 5, 6]);
});

test("encodeDeviceConfiguration: writes an empty password tag for an open network", () => {
  // The firmware requires tag 2 to be PRESENT and decodes it with
  // allow_empty — the one field where those two rules differ. Dropping it
  // for an open SSID made the partition fail closed as "missing field".
  const fields = decodeLikeFirmware(
    encodeDeviceConfiguration({ ...configuration, wifi: { ssid: "open-cafe", password: "" } }, 512),
  );
  expect(fields.get(2)).toBe("");
  expect([...fields.keys()].sort()).toEqual([1, 2, 3, 4, 5, 6]);
});

test("encodeDeviceConfiguration: refuses an empty required field instead of shipping a partition the device will reject", () => {
  expect(() =>
    encodeDeviceConfiguration({ ...configuration, wifi: { ssid: "", password: "x" } }, 512),
  ).toThrow("missing its Wi-Fi SSID");
  expect(() =>
    encodeDeviceConfiguration(
      { ...configuration, iterate: { ...configuration.iterate, projectApiKey: "" } },
      512,
    ),
  ).toThrow("missing its project API key");
});

test("encodeDeviceConfiguration: pads the rest of the partition as erased flash", () => {
  const image = encodeDeviceConfiguration(configuration, 512);
  const payloadLength = new DataView(image.buffer, image.byteOffset, 16).getUint32(8, true);
  expect(image.slice(16 + payloadLength).every((byte) => byte === 0xff)).toBe(true);
});

test("encodeDeviceConfiguration: encodes non-ASCII credentials by byte length, not character count", () => {
  const fields = decodeLikeFirmware(
    encodeDeviceConfiguration(
      { ...configuration, wifi: { ...configuration.wifi, ssid: "café–studio" } },
      512,
    ),
  );
  expect(fields.get(1)).toBe("café–studio");
});

test("encodeDeviceConfiguration: rejects a payload larger than the firmware's declared partition", () => {
  expect(() => encodeDeviceConfiguration(configuration, 32)).toThrow("the partition allows");
});

test("encodeDeviceConfiguration: rejects values the firmware's fixed C strings cannot represent", () => {
  expect(() =>
    encodeDeviceConfiguration(
      { ...configuration, wifi: { ...configuration.wifi, ssid: "a".repeat(33) } },
      512,
    ),
  ).toThrow("Wi-Fi SSID is longer than firmware allows");
  expect(() =>
    encodeDeviceConfiguration(
      { ...configuration, iterate: { ...configuration.iterate, projectApiKey: "key\0suffix" } },
      512,
    ),
  ).toThrow("project API key cannot contain a NUL");
});

test("encodeDeviceConfiguration: rejects Wi-Fi and project identities that boot networking would reject", () => {
  expect(() =>
    encodeDeviceConfiguration(
      { ...configuration, wifi: { ...configuration.wifi, password: "short" } },
      512,
    ),
  ).toThrow("invalid Wi-Fi password");
  expect(() =>
    encodeDeviceConfiguration(
      { ...configuration, wifi: { ...configuration.wifi, password: "g".repeat(64) } },
      512,
    ),
  ).toThrow("invalid Wi-Fi password");
  expect(() =>
    encodeDeviceConfiguration(
      { ...configuration, iterate: { ...configuration.iterate, projectId: "voice lab" } },
      512,
    ),
  ).toThrow("invalid project id");
});

test("encodeDeviceConfiguration: writes the status voice by the name configuration.c decodes", () => {
  const fields = decodeLikeFirmware(
    encodeDeviceConfiguration({ ...configuration, statusVoice: "lass-of-aughrim" }, 512),
  );
  expect(fields.get(6)).toBe("lass-of-aughrim");
  expect(() =>
    encodeDeviceConfiguration(
      // @ts-expect-error a name the firmware does not know, as a stale page could send
      { ...configuration, statusVoice: "sea-shanty" },
      512,
    ),
  ).toThrow("invalid status voice");
});

/* A project's id on the platform IS its DNS-safe slug: no `prj_` to insist on,
 * and hyphens are ordinary. Refusing one here is a board that cannot be
 * provisioned for the deployment it is meant to talk to. */
test("encodeDeviceConfiguration: writes a bare slug project id", () => {
  const image = encodeDeviceConfiguration(
    { ...configuration, iterate: { ...configuration.iterate, projectId: "prj-voice" } },
    512,
  );
  expect(decodeLikeFirmware(image).get(4)).toBe("prj-voice");
});

/**
 * Read the image back the way `configuration.c` reads it.
 *
 * Deliberately a second implementation rather than a helper shared with the
 * encoder: the defect this guards against was an encoder and a decoder that
 * agreed only on the magic number, and a round trip through the encoder's own
 * idea of the format would have passed all the way through that.
 */
function decodeLikeFirmware(image: Uint8Array) {
  const header = new DataView(image.buffer, image.byteOffset, 16);
  if (new TextDecoder().decode(image.slice(0, 8)) !== "ITERKIT1") {
    throw new Error("bad magic");
  }
  const payloadLength = header.getUint32(8, true);
  const payload = image.slice(16, 16 + payloadLength);
  if (header.getUint32(12, true) !== crc32(payload)) throw new Error("bad checksum");

  const fields = new Map<number, string>();
  let offset = 0;
  while (offset < payload.byteLength) {
    if (payload.byteLength - offset < 3) throw new Error("truncated field header");
    const tag = payload[offset]!;
    const length = payload[offset + 1]! | (payload[offset + 2]! << 8);
    offset += 3;
    if (length > payload.byteLength - offset) throw new Error("truncated field value");
    if (fields.has(tag)) throw new Error(`duplicate field ${tag}`);
    fields.set(tag, new TextDecoder().decode(payload.slice(offset, offset + length)));
    offset += length;
  }
  return fields;
}

const mindConfiguration: DeviceConfiguration = {
  wifi: { ssid: "studio", password: "correct horse battery staple" },
  iterate: {
    baseUrl: "https://iterate.example.com",
    clientId: "https://k.iterate.com/devices/mac/clients/00000000-0000-4000-8000-000000000000.json",
    refreshToken: "user_1:grant_1:secret",
  },
  statusVoice: "spoken",
};

test("encodeDeviceConfiguration: a mind board carries its OAuth client and refresh token, and no project", () => {
  const fields = decodeLikeFirmware(encodeDeviceConfiguration(mindConfiguration, 512));
  expect(fields.get(3)).toBe("https://iterate.example.com");
  expect(fields.get(7)).toBe(
    "https://k.iterate.com/devices/mac/clients/00000000-0000-4000-8000-000000000000.json",
  );
  expect(fields.get(8)).toBe("user_1:grant_1:secret");
  expect([...fields.keys()].sort()).toEqual([1, 2, 3, 6, 7, 8]);
});

test("encodeDeviceConfiguration: refuses a refresh token longer than the firmware holds", () => {
  expect(() =>
    encodeDeviceConfiguration(
      {
        ...mindConfiguration,
        iterate: { ...mindConfiguration.iterate, refreshToken: "t".repeat(161) },
      },
      512,
    ),
  ).toThrow("refresh token is longer than firmware allows");
});

/** The mind golden image firmware/tests/configuration_fixture.h pins, so C and TypeScript agree. */
test("encodeDeviceConfiguration: the mind golden image", () => {
  const image = encodeDeviceConfiguration(mindConfiguration, 512);
  const size = new DataView(image.buffer).getUint32(8, true) + 16;
  expect(
    Array.from(image.subarray(0, size), (byte) => byte.toString(16).padStart(2, "0")).join(""),
  ).toMatchInlineSnapshot(
    `"495445524b495431bd000000e57ff5f901060073747564696f021c00636f727265637420686f727365206261747465727920737461706c65031b0068747470733a2f2f697465726174652e6578616d706c652e636f6d07530068747470733a2f2f6b2e697465726174652e636f6d2f646576696365732f6d61632f636c69656e74732f30303030303030302d303030302d343030302d383030302d3030303030303030303030302e6a736f6e081500757365725f313a6772616e745f313a73656372657406060073706f6b656e"`,
  );
});

test("encodeDeviceConfiguration: encodes repeatable tag-9 extra Wi-Fi networks up to 8 total", () => {
  const image = encodeDeviceConfiguration(
    {
      ...mindConfiguration,
      extraWifi: [
        { ssid: "mispwoso-iot", password: "thanksforallthedevices" },
        { ssid: "hotel-open", password: "" },
      ],
    },
    1024,
  );
  const view = new DataView(image.buffer, image.byteOffset, image.byteLength);
  const payloadLength = view.getUint32(8, true);
  const payload = image.subarray(16, 16 + payloadLength);
  const extra: Array<{ ssid: string; password: string }> = [];
  let offset = 0;
  const decoder = new TextDecoder();
  while (offset < payload.byteLength) {
    const tag = payload[offset]!;
    const length = payload[offset + 1]! | (payload[offset + 2]! << 8);
    offset += 3;
    const raw = payload.subarray(offset, offset + length);
    offset += length;
    if (tag === 9) {
      const ssidLen = raw[0]!;
      extra.push({
        ssid: decoder.decode(raw.subarray(1, 1 + ssidLen)),
        password: decoder.decode(raw.subarray(1 + ssidLen)),
      });
    }
  }
  expect(extra).toEqual([
    { ssid: "mispwoso-iot", password: "thanksforallthedevices" },
    { ssid: "hotel-open", password: "" },
  ]);

  expect(() =>
    encodeDeviceConfiguration(
      {
        ...mindConfiguration,
        extraWifi: Array.from({ length: 8 }, (_, i) => ({
          ssid: `travel-${i}`,
          password: "password1234",
        })),
      },
      2048,
    ),
  ).toThrow("at most 8 Wi-Fi networks");
});
