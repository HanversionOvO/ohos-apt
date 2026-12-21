/**
 * Cloudflare Pages Function: Streaming Release Asset Proxy for apt.ohos.wiki
 *
 * Routes:
 *   GET/HEAD https://apt.ohos.wiki/releases/latest/download/<asset>
 *   GET/HEAD https://apt.ohos.wiki/releases/download/<tag>/<asset>
 *
 * Security:
 *   - Strictly locked to a single repository (env.GITHUB_REPO || "HanversionOvO/ohos-apt")
 *   - Rejects path traversal and arbitrary upstream hosts (cannot be abused as an open proxy)
 *
 * Optional R2 acceleration:
 *   - If you bind an R2 bucket named `RELEASES_BUCKET` in Cloudflare Pages settings,
 *     this function serves matching objects directly from R2 and falls back to GitHub Releases.
 */

const DEFAULT_REPO = "HanversionOvO/ohos-apt";
const SAFE_SEGMENT = /^[A-Za-z0-9._+-]+$/;

export async function onRequest(context) {
  const { request, env, params } = context;

  if (request.method !== "GET" && request.method !== "HEAD") {
    return new Response("Method Not Allowed", { status: 405 });
  }

  const rawSegments = Array.isArray(params.path)
    ? params.path
    : params.path
      ? [params.path]
      : [];

  // Accept ONLY:
  //   ["latest", "download", "<asset>"]
  //   ["download", "<tag>", "<asset>"]
  let tag = null;
  let asset = null;
  if (rawSegments.length === 3 && rawSegments[0] === "latest" && rawSegments[1] === "download") {
    tag = "latest";
    asset = rawSegments[2];
  } else if (rawSegments.length === 3 && rawSegments[0] === "download") {
    tag = rawSegments[1];
    asset = rawSegments[2];
  } else {
    return new Response("Not Found", { status: 404 });
  }

  if (!SAFE_SEGMENT.test(tag) || !SAFE_SEGMENT.test(asset) || tag === ".." || asset === "..") {
    return new Response("Bad Request", { status: 400 });
  }

  // 1. Optional Cloudflare R2 bucket fast-path (if RELEASES_BUCKET binding is configured)
  if (env.RELEASES_BUCKET) {
    const r2Key = `${tag}/${asset}`;
    try {
      const obj = await env.RELEASES_BUCKET.get(r2Key, {
        range: request.headers.get("Range") || undefined,
      });
      if (obj) {
        const headers = new Headers();
        obj.writeHttpMetadata(headers);
        headers.set("ETag", obj.httpEtag);
        headers.set("Accept-Ranges", "bytes");
        headers.set(
          "Cache-Control",
          tag === "latest" ? "public, max-age=300" : "public, max-age=31536000, immutable"
        );
        headers.set("X-Apt-Ohos-Origin", "r2");
        return new Response(request.method === "HEAD" ? null : obj.body, {
          status: obj.range ? 206 : 200,
          headers,
        });
      }
    } catch (_) {
      // Fall through cleanly to GitHub Releases upstream
    }
  }

  // 2. Streaming proxy to GitHub Releases (zero in-worker buffering, supports 50MB+ tarballs & Range)
  const repo = (env.GITHUB_REPO || DEFAULT_REPO).trim();
  const upstreamPath =
    tag === "latest"
      ? `latest/download/${encodeURIComponent(asset)}`
      : `download/${encodeURIComponent(tag)}/${encodeURIComponent(asset)}`;
  const upstreamUrl = `https://github.com/${repo}/releases/${upstreamPath}`;

  const upstreamHeaders = new Headers({
    "User-Agent": "apt-ohos-release-proxy/1.0",
    Accept: "application/octet-stream, */*",
  });
  const rangeHdr = request.headers.get("Range");
  if (rangeHdr) upstreamHeaders.set("Range", rangeHdr);
  const ifNoneMatch = request.headers.get("If-None-Match");
  if (ifNoneMatch) upstreamHeaders.set("If-None-Match", ifNoneMatch);

  const upstreamResp = await fetch(upstreamUrl, {
    method: request.method,
    headers: upstreamHeaders,
    redirect: "follow",
  });

  if (!upstreamResp.ok && upstreamResp.status !== 206 && upstreamResp.status !== 304) {
    return new Response(`Upstream error: ${upstreamResp.status}`, {
      status: upstreamResp.status,
      headers: { "Content-Type": "text/plain; charset=utf-8" },
    });
  }

  const outHeaders = new Headers();
  for (const h of [
    "Content-Type",
    "Content-Length",
    "Content-Range",
    "Accept-Ranges",
    "ETag",
    "Last-Modified",
  ]) {
    const val = upstreamResp.headers.get(h);
    if (val) outHeaders.set(h, val);
  }
  if (!outHeaders.has("Content-Type")) {
    outHeaders.set("Content-Type", "application/octet-stream");
  }
  outHeaders.set("Content-Disposition", `attachment; filename="${asset}"`);
  outHeaders.set(
    "Cache-Control",
    tag === "latest" ? "public, max-age=300" : "public, max-age=31536000, immutable"
  );
  outHeaders.set("X-Apt-Ohos-Origin", "github-proxy");

  return new Response(request.method === "HEAD" ? null : upstreamResp.body, {
    status: upstreamResp.status,
    headers: outHeaders,
  });
}
