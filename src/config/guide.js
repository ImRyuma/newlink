// The getting-started guide (app/ui/app.js, guide): a tour of the window that opens once, on the first start after
// a fresh install, and ends with the performance analysis of this PC.
// Works in Node (require, from app/electron/main.js) and in the browser (window.NewLinkGuide).
//
// Its state is kept in settings.json, in the global settings: ui.guide is
//   "pending"  the guide has not been finished nor skipped yet (it opens at the next start),
//   "done"     it was followed to the end,
//   "skipped"  it was closed before the end.
// Only a fresh install starts "pending": no settings.json yet. An update of an older NewLink keeps its settings.json
// without ui.guide and does not show the guide; it can still be opened from the help button or Settings, General.
(function (root, factory) {
  if (typeof module === "object" && module.exports) module.exports = factory();
  else root.NewLinkGuide = factory();
})(typeof self !== "undefined" ? self : this, function () {
  "use strict";
  const STATES = ["pending", "done", "skipped"];

  /**
   * Called on the settings read at start; fileStatus is readJsonFile's status for settings.json ("ok", "missing" or
   * "unreadable"). Marks a first start as pending, so that the guide still opens if the app closes before its end.
   * Returns the settings (changed in place).
   */
  function markFirstStart(settings, fileStatus) {
    const ui = Object.assign({}, settings.ui);
    if (!STATES.includes(ui.guide)) {
      if (fileStatus === "missing") ui.guide = "pending";
      else delete ui.guide;
    }
    settings.ui = ui;
    return settings;
  }

  /** Whether the guide opens by itself with these settings. */
  function shouldShow(settings) {
    return !!(settings && settings.ui && settings.ui.guide === "pending");
  }

  /** The change to save when the guide closes: completed (it reached its end) or skipped. */
  function closed(completed) {
    return { "ui.guide": completed ? "done" : "skipped" };
  }

  return { STATES, markFirstStart, shouldShow, closed };
});
