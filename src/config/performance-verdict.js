// What a performance analysis of this PC (newlink_analyzer.exe, src/service/performance.js) says about a setting.
// Works in Node (require) and in the browser (window.NewLinkPerformance).
//
// The analyzer encodes both eyes at the real frame rate for each tested size and refresh rate, without a headset. A
// size and rate pass when the encoder kept up (at most 1 % of frames skipped, its slowest 1 % within the frame time).
// A game also uses the GPU while it streams, so a setting is only recommended with room to spare: the slowest 1 % of
// frames within COMFORT of the frame time (measured 2026-12-02 on an RTX 4070 laptop: 2096 px at 90 Hz passed alone
// at 84 % and stuttered in game, 1792 px at 76 % streamed smoothly).
(function (root, factory) {
  if (typeof module === "object" && module.exports) module.exports = factory();
  else root.NewLinkPerformance = factory();
})(typeof self !== "undefined" ? self : this, function () {
  "use strict";
  const COMFORT = 0.8;

  /**
   * How this PC handles an encoded size per eye at a refresh rate:
   *   "ok"      kept up with room for the game,
   *   "tight"   kept up alone, little room left (probable stutter in demanding games),
   *   "over"    did not keep up (stutter),
   *   "unknown" not measured (no analysis, or a size or rate beyond the tested ones).
   * A size between two tested ones takes the larger one's result.
   */
  function verdict(analysis, encodeSize, fps) {
    if (!analysis || !Array.isArray(analysis.runs)) return { level: "unknown" };
    const runs = analysis.runs.filter((r) => r.fps === fps).sort((a, b) => a.size - b.size);
    const r = runs.find((x) => x.size >= encodeSize);
    if (!r) {
      // Larger than everything tested: over if even the largest failed, otherwise not known.
      const last = runs[runs.length - 1];
      return last && !last.ok ? { level: "over", size: last.size } : { level: "unknown" };
    }
    if (!r.ok) return { level: "over", size: r.size, busyMs: r.busyP99Ms };
    const budget = 1000 / fps;
    return { level: r.busyP99Ms <= budget * COMFORT ? "ok" : "tight", size: r.size, busyMs: r.busyP99Ms,
      share: r.busyP99Ms / budget };
  }

  /**
   * The best resolution preset this PC streams with room to spare at a refresh rate. presets: resolutions.js
   * RESOLUTIONS ({ id: { width } }); encodeSize(width): the size sent per eye for that render width (the user's foveated
   * encoding choice). Null without an analysis.
   */
  function recommend(analysis, { fps = 90, presets, encodeSize }) {
    if (!analysis || !Array.isArray(analysis.runs)) return null;
    const order = Object.entries(presets).sort((a, b) => b[1].width - a[1].width);
    for (const [id, p] of order) {
      const size = encodeSize(p.width);
      const v = verdict(analysis, size, fps);
      if (v.level === "ok") return { resolution: id, width: p.width, encodeSize: size, fps, verdict: v };
    }
    const [id, p] = order[order.length - 1];
    return { resolution: id, width: p.width, encodeSize: encodeSize(p.width), fps, verdict: verdict(analysis, encodeSize(p.width), fps) };
  }

  /** Whether the analysis was made on another GPU than the ones Windows reports now (names, from the diagnostics). */
  function outdated(analysis, gpuNames) {
    if (!analysis || !analysis.system || !Array.isArray(gpuNames) || !gpuNames.length) return false;
    const tested = (analysis.system.gpus || []).find((g) => g.tested);
    return !!tested && !gpuNames.includes(tested.name);
  }

  return { COMFORT, verdict, recommend, outdated };
});
