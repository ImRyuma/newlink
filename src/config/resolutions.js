"use strict";
// Per-eye render size of each resolution preset of the streaming tab, and the bitrate it starts with (Mb/s).
const RESOLUTIONS = {
  smooth: { width: 1728, defaultBitrate: 20 },
  sd: { width: 1920, defaultBitrate: 60 },
  hd: { width: 2208, defaultBitrate: 100 },
  ultra: { width: 2592, defaultBitrate: 150 },
  uhd: { width: 3120, defaultBitrate: 150 },
  uhdplus: { width: 3480, defaultBitrate: 150 },
};

module.exports = { RESOLUTIONS };
