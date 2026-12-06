"use strict";
const assert = require("assert");
const path = require("path");
const { parseVersion, compareVersions, checkForUpdate } = require("../src/update/update");
const APP = require(path.join(__dirname, "..", "app", "app.json"));

// Fake GitHub API: no network in tests.
function fakeFetch(status, body, seen) {
  return async (url, init) => {
    if (seen) { seen.url = url; seen.headers = init.headers; }
    return { status, ok: status >= 200 && status < 300, json: async () => body };
  };
}
const release = (tag, extra = {}) => Object.assign({
  tag_name: tag, name: "NewLink " + tag, html_url: "https://github.com/o/r/releases/tag/" + tag,
  published_at: "2026-12-01T10:00:00Z", prerelease: false, draft: false, body: "notes",
  assets: [{ name: "NewLink-Setup.exe", browser_download_url: "https://github.com/o/r/releases/download/x/setup.exe", size: 1 }],
}, extra);

module.exports = [
  ["orders versions like semantic versioning", () => {
    const ordered = ["0.1.0-dev", "0.1.0-rc.1", "0.1.0", "0.1.1", "0.2.0-beta.2", "0.2.0-beta.10", "0.2.0", "1.0.0", "v1.10.0"];
    for (let i = 0; i + 1 < ordered.length; i++) assert.strictEqual(compareVersions(ordered[i], ordered[i + 1]), -1, ordered[i] + " < " + ordered[i + 1]);
    assert.strictEqual(compareVersions("v1.2.3", "1.2.3"), 0);
    assert.strictEqual(parseVersion("latest"), null);
  }],
  ["finds a newer release on GitHub and skips drafts and pre-releases", async () => {
    const seen = {};
    const list = [release("v0.3.0", { draft: true }), release("v0.2.1-beta.1", { prerelease: true }), release("v0.2.0"), release("v0.1.0")];
    const r = await checkForUpdate({ current: "0.1.0", repository: "o/r", fetch: fakeFetch(200, list, seen) });
    assert.strictEqual(r.status, "available");
    assert.strictEqual(r.latest.version, "0.2.0");
    assert.strictEqual(r.latest.download, "https://github.com/o/r/releases/download/x/setup.exe");
    assert.strictEqual(seen.url, "https://api.github.com/repos/o/r/releases?per_page=20");
    assert.ok(/NewLink/.test(seen.headers["User-Agent"]), "generic user agent, no personal data");
    const beta = await checkForUpdate({ current: "0.1.0", repository: "o/r", includePrereleases: true, fetch: fakeFetch(200, list) });
    assert.strictEqual(beta.latest.version, "0.2.1-beta.1");
  }],
  ["reports up to date, no release and errors", async () => {
    assert.strictEqual((await checkForUpdate({ current: "0.2.0", repository: "o/r", fetch: fakeFetch(200, [release("v0.2.0")]) })).status, "up-to-date");
    assert.strictEqual((await checkForUpdate({ current: "0.2.0", repository: "o/r", fetch: fakeFetch(200, []) })).status, "no-release");
    assert.strictEqual((await checkForUpdate({ current: "0.2.0", repository: "o/r", fetch: fakeFetch(404, {}) })).status, "no-release");
    assert.strictEqual((await checkForUpdate({ current: "0.2.0", repository: "o/r", fetch: fakeFetch(403, {}) })).error, "rate-limited");
    const down = async () => { throw new TypeError("fetch failed"); };
    assert.strictEqual((await checkForUpdate({ current: "0.2.0", repository: "o/r", fetch: down })).error, "network");
    assert.strictEqual((await checkForUpdate({ current: "0.2.0", repository: "../x", fetch: down })).error, "bad-repository");
  }],
  ["has a valid app version and repository", () => {
    assert.ok(parseVersion(APP.version), APP.version);
    assert.ok(/^[A-Za-z0-9-]+\/[A-Za-z0-9._-]+$/.test(APP.repository), APP.repository);
  }],
];
