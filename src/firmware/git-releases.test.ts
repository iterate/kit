import { describe, expect, it, vi } from "vitest";
import { resolveGitIterateOtaRelease, triggerDeviceOtaUpdate } from "./git-releases.ts";

const DIGEST = "a".repeat(64);

describe("git.iterate.com OTA firmware releases", () => {
  it("picks the newest valid release tag for a device and extracts url + sha256", async () => {
    const fetchMock = vi.fn(
      async () =>
        new Response(
          JSON.stringify([
            {
              tag_name: "kit-firmware/satellite1/003112-2026-11-12-6b3356f",
              assets: [
                {
                  name: "iterate-kit-satellite1.bin",
                  browser_download_url:
                    "https://git.iterate.com/repos/kit/releases/download/kit-firmware/satellite1/003112-2026-11-12-6b3356f/iterate-kit-satellite1.bin",
                  digest: `sha256:${"b".repeat(64)}`,
                },
              ],
            },
            {
              tag_name: "kit-firmware/satellite1/003115-2026-12-08-99044b7",
              assets: [
                {
                  name: "iterate-kit-satellite1.bin",
                  browser_download_url:
                    "https://git.iterate.com/repos/kit/releases/download/kit-firmware/satellite1/003115-2026-12-08-99044b7/iterate-kit-satellite1.bin",
                  digest: `sha256:${DIGEST}`,
                },
              ],
            },
          ]),
          { status: 200 },
        ),
    );

    const release = await resolveGitIterateOtaRelease({
      deviceId: "satellite1",
      fetchImpl: fetchMock as unknown as typeof fetch,
    });

    expect(release).not.toBeNull();
    expect(release?.version).toBe("003115-2026-12-08-99044b7");
    expect(release?.sha256).toBe(DIGEST);
    expect(release?.url).toContain("https://git.iterate.com/repos/kit/releases/download/");

    const update = vi.fn(async () => true);
    const ok = await triggerDeviceOtaUpdate({ system: { update } }, release!);
    expect(ok).toBe(true);
    expect(update).toHaveBeenCalledWith({ url: release!.url, sha256: DIGEST });
  });

  it("falls back to sibling .sha256 asset when inline digest is absent", async () => {
    const fetchMock = vi.fn(async (url: string) => {
      if (url.endsWith(".sha256")) {
        return new Response(`${DIGEST}  iterate-kit-satellite1.bin\n`, { status: 200 });
      }
      return new Response(
        JSON.stringify([
          {
            tag_name: "kit-firmware/satellite1/003115-2026-12-08-99044b7",
            assets: [
              {
                name: "iterate-kit-satellite1.bin",
                browser_download_url:
                  "https://git.iterate.com/repos/kit/releases/download/v1/iterate-kit-satellite1.bin",
              },
              {
                name: "iterate-kit-satellite1.bin.sha256",
                browser_download_url:
                  "https://git.iterate.com/repos/kit/releases/download/v1/iterate-kit-satellite1.bin.sha256",
              },
            ],
          },
        ]),
        { status: 200 },
      );
    });

    const release = await resolveGitIterateOtaRelease({
      deviceId: "satellite1",
      fetchImpl: fetchMock as unknown as typeof fetch,
    });
    expect(release?.sha256).toBe(DIGEST);
  });
});
