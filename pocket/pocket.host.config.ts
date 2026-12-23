import { defineHostConfig } from "@pocketjs/framework/host-config";

// Waveshare ESP32-S3-Touch-AMOLED-1.8 V2 under a 30 mm beam-splitter
// prism. The panel is 368x448; the prism window is the centred
// 368x380 band (app.tsx offsets the scene by 34 px). The panel
// itself mirrors Y in hardware for the prism optics, so the app
// renders in normal orientation.
export default defineHostConfig({
  host: "./pocket.host.json",
  app: {
    id: "local.holocubic.lyric",
    title: "Holocubic Lyric",
    version: "8.14.0",
    entry: "main.tsx",
    output: "lyric",
    framework: "solid",
    viewport: { logical: [368, 448], presentation: "native" },
    features: ["input.touch", "text.glyphs.baked"],
    tickHz: 30,
    // Sub-label face: typewriter serif to match the film borders.
    fonts: { regular: "fonts/CourierPrime-Regular.ttf" },
  },
});
