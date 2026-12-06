"use strict";
const assert = require("assert");
const { identify } = require("../src/device/models");

module.exports = [
  ["recognises each PICO 4 model from the name it reports", () => {
    const cases = {
      "PICO 4": ["pico4", "dark", false], "PICO 4 Pro": ["pico4pro", "gold", true], "PICO 4 Enterprise": ["pico4enterprise", "gold", true],
      "PICO 4 Ultra": ["pico4ultra", "dark", false], "PICO 4 Ultra Enterprise": ["pico4ultra_enterprise", "white", false],
      "PICO Neo3": ["neo3", "white", false], "Pico Neo 3 Pro Eye": ["neo3proeye", "white", false],
    };
    for (const [name, [id, front, face]] of Object.entries(cases)) {
      const m = identify(name);
      assert.deepStrictEqual([m.id, m.front, m.faceTracking], [id, front, face], name);
    }
  }],
  ["recognises Meta and HTC headsets from their OpenXR system names", () => {
    const cases = {
      "Oculus Quest2": "quest2", "Meta Quest 3": "quest3", "Meta Quest 3S": "quest3s", "Meta Quest Pro": "questpro",
      "VIVE Focus 3": "vivefocus3", "VIVE XR Series": "vivexrelite", "VIVE XR Elite": "vivexrelite",
      "VIVE Focus Vision": "vivefocusvision", "Oculus Quest": "quest1", "Samsung Galaxy XR": "galaxyxr",
      "Apple Vision Pro": "visionpro",
    };
    for (const [name, id] of Object.entries(cases)) assert.strictEqual(identify(name).id, id, name);
    assert.ok(identify("Meta Quest Pro").faceTracking && !identify("Meta Quest 3").faceTracking);
    // A future numbered Quest must not be taken for the first one.
    assert.strictEqual(identify("Meta Quest 4").id, "unknown");
  }],
  ["gives every model a drawing", () => {
    const { MODELS } = require("../src/device/models");
    for (const m of MODELS) assert.ok(typeof m.art === "string" && m.art && m.front, m.id);
    assert.strictEqual(identify("PICO Swan").art, "generic");
  }],
  ["keeps every option for an unknown headset", () => {
    const m = identify("PICO Swan");
    assert.strictEqual(m.id, "unknown");
    assert.strictEqual(m.name, "PICO Swan");
    assert.ok(m.faceTracking && m.motionTrackers);
  }],
];
