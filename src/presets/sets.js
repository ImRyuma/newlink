// Streaming presets for one headset model (presets.json). "presets" is the default list (tuned on a PICO 4 Pro, also
// used by unknown headsets); a set in "sets" replaces it for the models it lists. A preset in a set may hold
// "byModel": settings that differ for one of its models (null removes a key). Each returned preset has:
//   id    unique id ("sharpest", "quest-xr2.sharpest"), what the settings are matched against
//   base  the generic preset it stands for ("sharpest", "balanced", "light"), for its translated name
//   key   translation key prefix of its description ("preset.sharpest", "preset.quest-xr2.sharpest")
// Works in Node (require) and in the browser (window.NewLinkPresetSets).
(function (root, factory) {
  if (typeof module === "object" && module.exports) module.exports = factory();
  else root.NewLinkPresetSets = factory();
})(typeof self !== "undefined" ? self : this, function () {
  "use strict";

  /** The set listing this model, or null (default presets). */
  function setFor(data, modelId) {
    return ((data && data.sets) || []).find((s) => (s.models || []).includes(modelId)) || null;
  }

  /** The presets of a headset model, with its own settings resolved. */
  function presetsFor(data, modelId) {
    const set = setFor(data, modelId);
    const list = set ? set.presets : (data && data.presets) || [];
    return list.map((p) => {
      const settings = Object.assign({}, p.settings);
      const own = (p.byModel || {})[modelId];
      if (own) for (const [k, v] of Object.entries(own)) { if (v === null) delete settings[k]; else settings[k] = v; }
      return {
        id: set ? set.id + "." + p.id : p.id,
        base: p.id,
        key: set ? "preset." + set.id + "." + p.id : "preset." + p.id,
        settings,
      };
    });
  }

  /** id of the preset the settings match (get reads a dotted key), or null. */
  function matchPreset(presets, get) {
    const hit = presets.find((p) => Object.entries(p.settings).every(([k, v]) => get(k) === v));
    return hit ? hit.id : null;
  }

  return { setFor, presetsFor, matchPreset };
});
