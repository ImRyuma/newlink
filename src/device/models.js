// Headset models: recognised from the name the headset reports (the system name of its OpenXR runtime, e.g.
// "PICO 4 Pro HMD"). The Android product code is not enough: a PICO 4 Pro reports ro.product.model "A8110", like a PICO 4.
// Works in Node (require) and in the browser (window.NewLinkModels).
(function (root, factory) {
  if (typeof module === "object" && module.exports) module.exports = factory();
  else root.NewLinkModels = factory();
})(typeof self !== "undefined" ? self : this, function () {
  "use strict";

  // art: silhouette drawn on the home screen (app/ui/app.js, headsetArt()); front: colour of its front plate. Order matters: the first match wins, so a longer name
  // ("4 Ultra Enterprise", "Quest 3S") comes before a shorter one ("4 Ultra", "Quest 3").
  const MODELS = [
    { id: "pico4ultra_enterprise", match: /4\s*ultra\s*enterprise/i, name: "PICO 4 Ultra Enterprise", art: "pico4ultra", front: "white",
      faceTracking: false, eyeTracking: false, handTracking: true, motionTrackers: true },
    { id: "pico4ultra", match: /4\s*ultra/i, name: "PICO 4 Ultra", art: "pico4ultra", front: "dark",
      faceTracking: false, eyeTracking: false, handTracking: true, motionTrackers: true },
    { id: "pico4enterprise", match: /4\s*enterprise/i, name: "PICO 4 Enterprise", art: "pico4", front: "gold",
      faceTracking: true, eyeTracking: true, handTracking: true, motionTrackers: true },
    { id: "pico4pro", match: /4\s*pro/i, name: "PICO 4 Pro", art: "pico4", front: "gold",
      faceTracking: true, eyeTracking: true, handTracking: true, motionTrackers: true },
    { id: "pico4", match: /pico\s*4\b/i, name: "PICO 4", art: "pico4", front: "dark",
      faceTracking: false, eyeTracking: false, handTracking: true, motionTrackers: true },
    { id: "neo3proeye", match: /neo\s*3\s*pro\s*eye/i, name: "PICO Neo3 Pro Eye", art: "neo3", front: "white",
      faceTracking: false, eyeTracking: true, handTracking: true, motionTrackers: false },
    { id: "neo3", match: /neo\s*3/i, name: "PICO Neo3", art: "neo3", front: "white",
      faceTracking: false, eyeTracking: false, handTracking: true, motionTrackers: false },
    // Meta: OpenXR system names such as "Oculus Quest2" or "Meta Quest 3". Capabilities follow Meta's published specs.
    { id: "questpro", match: /quest\s*pro/i, name: "Meta Quest Pro", art: "questpro", front: "visor",
      faceTracking: true, eyeTracking: true, handTracking: true, motionTrackers: false },
    { id: "quest3s", match: /quest\s*3\s*s/i, name: "Meta Quest 3S", art: "quest3s", front: "white",
      faceTracking: false, eyeTracking: false, handTracking: true, motionTrackers: false },
    { id: "quest3", match: /quest\s*3/i, name: "Meta Quest 3", art: "quest3", front: "white",
      faceTracking: false, eyeTracking: false, handTracking: true, motionTrackers: false },
    { id: "quest2", match: /quest\s*2/i, name: "Meta Quest 2", art: "quest2", front: "white",
      faceTracking: false, eyeTracking: false, handTracking: true, motionTrackers: false },
    // The first Quest reports "Oculus Quest" with no number; a later numbered Quest stays unknown rather than becoming it.
    { id: "quest1", match: /quest(?!\s*\d)/i, name: "Oculus Quest", art: "quest1", front: "charcoal",
      faceTracking: false, eyeTracking: false, handTracking: true, motionTrackers: false },
    // Samsung Galaxy XR runs Android XR, an OpenXR runtime. Eye and hand tracking are built in; face tracking stays
    // available until it is checked on the headset.
    { id: "galaxyxr", match: /galaxy\s*xr/i, name: "Samsung Galaxy XR", art: "galaxyxr", front: "black",
      faceTracking: true, eyeTracking: true, handTracking: true, motionTrackers: false },
    // Apple Vision Pro runs visionOS, which has no OpenXR or Android: NewLink's headset app cannot run on it. Listed so a
    // future visionOS client is recognised.
    { id: "visionpro", match: /vision\s*pro/i, name: "Apple Vision Pro", art: "visionpro", front: "glass",
      faceTracking: true, eyeTracking: true, handTracking: true, motionTrackers: false },
    // HTC: "VIVE Focus 3", "VIVE XR Elite", "VIVE Focus Vision". Face and eye tracking come from HTC's add-on trackers
    // (built-in eye tracking on Focus Vision), so the options stay available.
    { id: "vivefocusvision", match: /focus\s*vision/i, name: "VIVE Focus Vision", art: "focusvision", front: "dark",
      faceTracking: true, eyeTracking: true, handTracking: true, motionTrackers: false },
    { id: "vivexrelite", match: /xr\s*(elite|series)/i, name: "VIVE XR Elite", art: "xrelite", front: "mirror",
      faceTracking: true, eyeTracking: true, handTracking: true, motionTrackers: false },
    { id: "vivefocus3", match: /focus\s*3/i, name: "VIVE Focus 3", art: "focus3", front: "black",
      faceTracking: true, eyeTracking: true, handTracking: true, motionTrackers: false },
  ];
  const UNKNOWN = { id: "unknown", name: null, art: "generic", front: "dark", faceTracking: true, eyeTracking: true, handTracking: true, motionTrackers: true };

  /** Model for a device name. Unknown names keep every option available rather than hiding features. */
  function identify(deviceName) {
    const s = String(deviceName || "");
    const m = MODELS.find((x) => x.match.test(s));
    const out = Object.assign({}, m || UNKNOWN);
    delete out.match;
    if (!m) out.name = s || null;
    return out;
  }

  return { MODELS, identify };
});
