// Update check against the project's GitHub releases (https://api.github.com/repos/<owner>/<repo>/releases).
// Works in Node 18+ / Electron (global fetch) and in the browser (window.NewLinkUpdate). Read only: it never downloads
// or installs anything; the app shows the result and opens the release page.
(function (root, factory) {
  if (typeof module === "object" && module.exports) module.exports = factory();
  else root.NewLinkUpdate = factory();
})(typeof self !== "undefined" ? self : this, function () {
  "use strict";

  /** "v1.2.3-beta.1" -> {major: 1, minor: 2, patch: 3, pre: ["beta", 1]}; null if it is not a version. */
  function parseVersion(text) {
    const m = /^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z.-]+))?(?:\+[0-9A-Za-z.-]+)?$/.exec(String(text || "").trim());
    if (!m) return null;
    const pre = m[4] ? m[4].split(".").map((p) => (/^\d+$/.test(p) ? Number(p) : p)) : [];
    return { major: +m[1], minor: +m[2], patch: +m[3], pre };
  }

  /** Semantic-version order: -1 if a < b, 0 if equal, 1 if a > b. A pre-release is older than its release. */
  function compareVersions(a, b) {
    const x = typeof a === "string" ? parseVersion(a) : a, y = typeof b === "string" ? parseVersion(b) : b;
    if (!x || !y) throw new Error("not a version: " + (!x ? a : b));
    for (const k of ["major", "minor", "patch"]) if (x[k] !== y[k]) return x[k] < y[k] ? -1 : 1;
    if (!x.pre.length || !y.pre.length) return x.pre.length === y.pre.length ? 0 : x.pre.length ? -1 : 1;
    for (let i = 0; i < Math.max(x.pre.length, y.pre.length); i++) {
      const p = x.pre[i], q = y.pre[i];
      if (p === undefined) return -1;
      if (q === undefined) return 1;
      if (p === q) continue;
      if (typeof p === "number" && typeof q === "number") return p < q ? -1 : 1;
      if (typeof p === "number") return -1;
      if (typeof q === "number") return 1;
      return p < q ? -1 : 1;
    }
    return 0;
  }

  function summarise(release) {
    const assets = (release.assets || []).map((a) => ({ name: a.name, url: a.browser_download_url, size: a.size }));
    const windows = assets.find((a) => /\.(exe|msi|zip)$/i.test(a.name) && !/mac|darwin|linux/i.test(a.name));
    return {
      version: String(release.tag_name || "").replace(/^v/, ""),
      name: release.name || release.tag_name,
      url: release.html_url,
      publishedAt: release.published_at,
      prerelease: !!release.prerelease,
      notes: String(release.body || "").slice(0, 4000),
      download: windows ? windows.url : null,
    };
  }

  /**
   * Looks for a newer release.
   * @param {object} o {current: "0.1.0", repository: "owner/name", includePrereleases: false, fetch, timeoutMs: 10000}
   * @returns {Promise<{status: "available"|"up-to-date"|"no-release"|"error", current, latest?, error?}>}
   */
  async function checkForUpdate(o) {
    const current = o.current;
    const doFetch = o.fetch || (typeof fetch === "function" ? fetch : null);
    if (!/^[A-Za-z0-9-]+\/[A-Za-z0-9._-]+$/.test(o.repository || "")) return { status: "error", current, error: "bad-repository" };
    if (!parseVersion(current)) return { status: "error", current, error: "bad-current-version" };
    if (!doFetch) return { status: "error", current, error: "no-network" };
    const url = "https://api.github.com/repos/" + o.repository + "/releases?per_page=20";
    const ctrl = typeof AbortController === "function" ? new AbortController() : null;
    const timer = ctrl ? setTimeout(() => ctrl.abort(), o.timeoutMs || 10000) : null;
    let res;
    try {
      // Browsers forbid setting User-Agent; Node/Electron send it (GitHub asks API clients for one).
      const headers = { Accept: "application/vnd.github+json", "X-GitHub-Api-Version": "2022-11-28" };
      if (typeof window === "undefined") headers["User-Agent"] = "NewLink-update-check";
      res = await doFetch(url, { headers, signal: ctrl ? ctrl.signal : undefined });
    } catch (e) {
      return { status: "error", current, error: e && e.name === "AbortError" ? "timeout" : "network" };
    } finally { if (timer) clearTimeout(timer); }
    if (res.status === 404) return { status: "no-release", current };   // repository not published (yet)
    if (res.status === 403 || res.status === 429) return { status: "error", current, error: "rate-limited" };
    if (!res.ok) return { status: "error", current, error: "http-" + res.status };
    let list;
    try { list = await res.json(); } catch (_) { return { status: "error", current, error: "bad-response" }; }
    const releases = (Array.isArray(list) ? list : [])
      .filter((r) => !r.draft && parseVersion(r.tag_name) && (o.includePrereleases || !r.prerelease))
      .sort((a, b) => compareVersions(b.tag_name, a.tag_name));
    if (!releases.length) return { status: "no-release", current };
    const latest = summarise(releases[0]);
    return { status: compareVersions(latest.version, current) > 0 ? "available" : "up-to-date", current, latest };
  }

  return { parseVersion, compareVersions, checkForUpdate };
});
