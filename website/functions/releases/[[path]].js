/**
 * Release Asset Smart Router & Streaming Proxy for apt.ohos.wiki
 *
 * Routes:
 *   GET/HEAD https://apt.ohos.wiki/releases/latest/download/<asset>
 *   GET/HEAD https://apt.ohos.wiki/releases/download/<tag>/<asset>
 *
 * Route selection:
 *   - Mainland China visitors (request.cf.country === "CN") or `?source=gitcode`:
 *     302 redirects directly to GitCode China CDN (file-cdn.gitcode.com) for full domestic speed.
 *   - International visitors or `?source=github`:
 *     Streams directly from GitHub Releases with Range support and automatic GitCode failover.
 *   - Strictly locked to HanversionOvO/ohos-apt (GitHub) & MikannQAQ/ohos-apt (GitCode).
 */

const DEFAULT_GITHUB_REPO = "HanversionOvO/ohos-apt";
const DEFAULT_GITCODE_REPO = "MikannQAQ/ohos-apt";
const DEFAULT_LATEST_TAG = "v1.0.0";
const SAFE_SEGMENT = /^[A-Za-z0-9._+-]+$/;

async function fetchStreamed(upstreamUrl, request, asset, tag, originLabel) {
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
    return null;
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
  outHeaders.set("X-Apt-Ohos-Origin", originLabel);

  return new Response(request.method === "HEAD" ? null : upstreamResp.body, {
    status: upstreamResp.status,
    headers: outHeaders,
  });
}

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

  const url = new URL(request.url);
  const sourceParam = (url.searchParams.get("source") || "").toLowerCase();
  const country = (request.cf && request.cf.country) ? String(request.cf.country).toUpperCase() : "";

  const githubRepo = (env.GITHUB_REPO || DEFAULT_GITHUB_REPO).trim();
  const gitcodeRepo = (env.GITCODE_REPO || DEFAULT_GITCODE_REPO).trim();
  let latestTag = (env.LATEST_TAG || DEFAULT_LATEST_TAG).trim();
  if (tag === "latest" && env.ASSETS) {
    try {
      const vResp = await env.ASSETS.fetch(new Request(new URL("/version.json", request.url)));
      if (vResp.ok) {
        const vData = await vResp.json();
        if (vData && typeof vData.version === "string" && SAFE_SEGMENT.test(vData.version)) {
          latestTag = vData.version;
        }
      }
    } catch (_) {}
  }
  const resolvedTag = tag === "latest" ? latestTag : tag;

  const gitcodeUrl = `https://gitcode.com/${gitcodeRepo}/releases/download/${encodeURIComponent(resolvedTag)}/${encodeURIComponent(asset)}`;
  const githubPath =
    tag === "latest"
      ? `latest/download/${encodeURIComponent(asset)}`
      : `download/${encodeURIComponent(tag)}/${encodeURIComponent(asset)}`;
  const githubUrl = `https://github.com/${githubRepo}/releases/${githubPath}`;

  // Optional R2 bucket fast-path if configured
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
    } catch (_) {}
  }

  // Prefer GitCode direct China CDN redirect for Mainland China visitors or ?source=gitcode
  const preferGitCode = sourceParam === "gitcode" || (sourceParam !== "github" && country === "CN");
  if (preferGitCode) {
    return new Response(null, {
      status: 302,
      headers: {
        Location: gitcodeUrl,
        "Cache-Control": "public, max-age=300",
        "X-Apt-Ohos-Origin": "gitcode-redirect",
      },
    });
  }

  // International / ?source=github: stream from GitHub Releases, auto-failover to GitCode
  const ghResp = await fetchStreamed(githubUrl, request, asset, tag, "github-proxy");
  if (ghResp) return ghResp;

  const gcResp = await fetchStreamed(gitcodeUrl, request, asset, tag, "gitcode-proxy");
  if (gcResp) return gcResp;

  return new Response("Upstream error: 404", {
    status: 404,
    headers: { "Content-Type": "text/plain; charset=utf-8" },
  });
}
