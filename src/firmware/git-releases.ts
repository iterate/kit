import { z } from "zod";
import { FIRMWARE_VERSION_PATTERN, firmwareReleaseTag } from "./catalog.ts";

export const DEFAULT_GIT_ITERATE_ORIGIN = "https://git.iterate.com";
export const DEFAULT_GIT_ITERATE_REPO = "repos/kit";

export interface GitIterateOtaRelease {
  readonly deviceId: string;
  readonly version: string;
  readonly tag: string;
  readonly url: string;
  readonly sha256: string;
  readonly releasePageUrl: string;
}

const SHA256_HEX = /^[0-9a-f]{64}$/;

const gitReleaseAssetSchema = z.object({
  name: z.string(),
  browser_download_url: z.string().url().optional(),
  download_url: z.string().url().optional(),
  url: z.string().url().optional(),
  sha256: z.string().optional(),
  digest: z.string().optional(),
});

const gitReleaseSchema = z.object({
  tag_name: z.string(),
  html_url: z.string().url().optional(),
  assets: z.array(gitReleaseAssetSchema).default([]),
});

function extractSha256(asset: z.infer<typeof gitReleaseAssetSchema>): string | null {
  const raw = asset.sha256 ?? asset.digest ?? "";
  const cleaned = raw.startsWith("sha256:") ? raw.slice(7) : raw;
  return SHA256_HEX.test(cleaned) ? cleaned : null;
}

/**
 * Resolve the newest OTA firmware `.bin` asset + SHA-256 for `deviceId` from a
 * `git.iterate.com` release feed (e.g. `https://git.iterate.com/repos/kit`).
 *
 * Accepts either a direct Forgejo/Gitea/GitHub-style releases JSON endpoint
 * (`<origin>/api/v1/<repo>/releases`) or an explicit `releasesUrl`.
 */
export async function resolveGitIterateOtaRelease(options: {
  deviceId: string;
  origin?: string;
  repo?: string;
  releasesUrl?: string;
  fetchImpl?: typeof fetch;
}): Promise<GitIterateOtaRelease | null> {
  const origin = (options.origin ?? DEFAULT_GIT_ITERATE_ORIGIN).replace(/\/+$/, "");
  const repo = (options.repo ?? DEFAULT_GIT_ITERATE_REPO).replace(/^\/+|\/+$/g, "");
  const releasesUrl = options.releasesUrl ?? `${origin}/api/v1/${repo}/releases`;
  const fetchImpl = options.fetchImpl ?? fetch;

  const response = await fetchImpl(releasesUrl, {
    headers: { accept: "application/json" },
  });
  if (!response.ok) {
    throw new Error(`Could not list git.iterate.com releases: HTTP ${response.status}.`);
  }

  const releases = z.array(gitReleaseSchema).parse(await response.json());
  const tagPrefix = firmwareReleaseTag(options.deviceId, "");

  const candidates: Array<{ version: string; release: z.infer<typeof gitReleaseSchema> }> = [];
  for (const release of releases) {
    if (!release.tag_name.startsWith(tagPrefix)) continue;
    const version = release.tag_name.slice(tagPrefix.length);
    if (!FIRMWARE_VERSION_PATTERN.test(version)) continue;
    candidates.push({ version, release });
  }
  candidates.sort((a, b) => a.version.localeCompare(b.version));
  const latest = candidates.at(-1);
  if (!latest) return null;

  const binAsset = latest.release.assets.find((a) => a.name.endsWith(".bin"));
  if (!binAsset) {
    throw new Error(`Release ${latest.release.tag_name} has no .bin OTA image asset.`);
  }
  const url = binAsset.browser_download_url ?? binAsset.download_url ?? binAsset.url;
  if (!url || !url.startsWith("https://")) {
    throw new Error(`Release ${latest.release.tag_name} OTA asset must be an https:// URL.`);
  }

  let sha256 = extractSha256(binAsset);
  if (!sha256) {
    // Optional sibling `<name>.sha256` file in the same release.
    const shaAsset = latest.release.assets.find(
      (a) => a.name === `${binAsset.name}.sha256` || a.name === "SHA256SUMS",
    );
    const shaUrl = shaAsset?.browser_download_url ?? shaAsset?.download_url ?? shaAsset?.url;
    if (shaUrl) {
      const shaResp = await fetchImpl(shaUrl);
      if (shaResp.ok) {
        const text = (await shaResp.text()).trim();
        const match = text.match(/\b([0-9a-f]{64})\b/);
        if (match) sha256 = match[1];
      }
    }
  }
  if (!sha256) {
    throw new Error(`Release ${latest.release.tag_name} is missing a 64-hex SHA-256 digest.`);
  }

  return {
    deviceId: options.deviceId,
    version: latest.version,
    tag: latest.release.tag_name,
    url,
    sha256,
    releasePageUrl:
      latest.release.html_url ?? `${origin}/${repo}/releases/tag/${latest.release.tag_name}`,
  };
}

export interface DeviceOtaClient {
  system: {
    update(input: { url: string; sha256: string }): Promise<boolean>;
  };
}

/**
 * Trigger an over-the-air firmware update on a mounted board pointing at a
 * verified `git.iterate.com` release `.bin` and SHA-256 digest.
 */
export async function triggerDeviceOtaUpdate(
  device: DeviceOtaClient,
  release: Pick<GitIterateOtaRelease, "url" | "sha256">,
): Promise<boolean> {
  if (!release.url.startsWith("https://")) {
    throw new Error("OTA update URL must use https://");
  }
  if (!SHA256_HEX.test(release.sha256)) {
    throw new Error("OTA update requires a 64-character lowercase hex SHA-256 digest");
  }
  return device.system.update({ url: release.url, sha256: release.sha256 });
}
