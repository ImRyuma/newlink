"use strict";
const assert = require("assert");
const { parsePing, fromTelemetry } = require("../src/stats/live");

module.exports = [
  ["reads ping replies in any language", () => {
    assert.strictEqual(parsePing("Réponse de 192.168.0.20 : octets=32 temps=4 ms TTL=64"), 4);
    assert.strictEqual(parsePing("Reply from 192.168.0.20: bytes=32 time<1ms TTL=64"), 1);
    assert.ok(Number.isNaN(parsePing("Délai d'attente de la demande dépassé.")));
  }],
  ["takes the frame rate and bitrate from the headset app's telemetry while it streams", () => {
    assert.deepStrictEqual(fromTelemetry({ streaming: true, fpsShown: 89.8, networkMbps: 101.5 }), { fps: 89.8, bitrateMbps: 101.5 });
    const idle = fromTelemetry({ streaming: false, fpsShown: 72, networkMbps: 0 });
    assert.ok(Number.isNaN(idle.fps) && Number.isNaN(idle.bitrateMbps), "not streaming: no numbers");
    assert.ok(Number.isNaN(fromTelemetry(null).fps));
  }],
];
