import { createSignal, For, Show } from "solid-js";
import { Image, Text, View } from "@pocketjs/framework/components";
import { onFrame } from "@pocketjs/framework/lifecycle";
import { touches } from "@pocketjs/framework/input";
import { virtualNow } from "@pocketjs/framework/clock";
import { CARDS, DURATION } from "./cards.ts";

// Lyric hologram UI for 《詩歌舞街》 (My Little Airport), PocketJS
// edition of the native lyric mode. Scene geometry matches the
// native renderer: a 322x322 prism window (25.4 mm cube at this
// panel's 0.0789 mm/px) centred in the 368x448 panel, so 23 px of
// black at each side and 63 px top and bottom. Film-strip borders,
// phrase cards with a left-to-right reveal wipe and fade envelope,
// pavement light dots, amber progress line. Phrase glyphs are baked
// images (see tools/make_pocket_assets.py); everything else is live
// UI. Tap zones stay in PANEL space -- the touch controller reports
// panel coordinates, not window ones.
//
// Tap zones mirror the native mode: left third -10 s, centre
// restart, right third +10 s. The native side sees the same tap
// through its input source and seeks the music; this app seeks its
// own clock.

// Prism window: a 25.4 mm cube shows a 322x322 px patch of the 368x448
// panel (0.0789 mm/px), centred both ways. main/fx.h carries the same
// numbers for the native renderer -- the two must agree or the same deck
// lands in different places depending on which renderer is up.
//
// The scene is laid out IN window coordinates, not scaled with a
// transform. v8.14 fitted the prism by putting `scale: 0.847` on this
// container; a non-unit scale routes every image in the subtree through
// the raster's bilinear tex_tri_linear path instead of an axis-aligned
// blit, which is what took a frame to 751 ms (engine/raster/src/lib.rs
// 3990/5388 vs the quad dispatch at 5545). Same picture, computed in the
// layout instead.
const PANEL_W = 368;
const PANEL_H = 448;
const WIN_W = 322;
const WIN_H = 322;
const WIN_X = (PANEL_W - WIN_W) / 2; // 23
const WIN_Y = (PANEL_H - WIN_H) / 2; // 63
// Ratios of the 368x380 design the scene was drawn for, so the
// composition survives the window change. Mirrors main/lyric.c, which
// computes these as (int)(WIN_H * ratio) -- a C cast truncates, so these
// use Math.floor, not Math.round, or the two renderers place the vinyl,
// the intro card and the progress line 1 px apart.
const BORDER_W = 22;
const VINYL_R = Math.floor(WIN_H * 0.221); // 84 / 380
const VINYL_CY = Math.floor(WIN_H * 0.295); // 112 / 380
const INTRO_Y = Math.floor(WIN_H * 0.558); // 212 / 380
const PROGRESS_W = Math.floor(WIN_W * 0.359); // 132 / 368

interface Dot {
  x: number;
  y: number;
  r: number;
  phase: number;
}

// Same LCG layout as the native ground dots.
const DOTS: Dot[] = (() => {
  let s = 0x5eed1234;
  const next = () => {
    s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
    return (s >> 8) % 1000;
  };
  const dots: Dot[] = [];
  for (let i = 0; i < 90; i++) {
    const rx = next();
    const ry = next();
    const phase = next() % 1024;
    const depth = ry / 1000;
    dots.push({
      x: WIN_W / 2 + ((rx - 500) * WIN_W * (0.245 + depth * 0.408)) / 500,
      y: WIN_H * 0.789 + depth * depth * (WIN_H * 0.137),
      r: depth > 0.75 ? 2 : 1,
      phase,
    });
  }
  return dots;
})();

function clamp(v: number, lo: number, hi: number) {
  return v < lo ? lo : v > hi ? hi : v;
}

export default function App() {
  const [now, setNow] = createSignal(0);
  // Song position runs on the WALL clock, not virtualNow: virtual
  // time only advances one frame per rendered frame, so if the
  // renderer misses the 30 Hz cadence the cards drift behind the
  // music (seen on device in v8.11). Date.now() in the guest is
  // host monotonic time. If it ever reads frozen while virtual time
  // advances (some simulators), fall back to virtualNow.
  let wall0 = -1;
  let virt0 = 0;
  let useWall = true;
  const clock = () => {
    const v = virtualNow();
    const w = Date.now() / 1000;
    if (wall0 < 0) {
      wall0 = w;
      virt0 = v;
    }
    if (useWall && v - virt0 > 2 && w - wall0 < 0.05) useWall = false;
    return useWall ? w - wall0 : v - virt0;
  };
  // Seek state: song position = basePos + (clock - baseClock).
  let basePos = 0;
  let baseClock = 0;
  let touchWas = false;

  const songPos = () => {
    const p = (basePos + (clock() - baseClock)) % DURATION;
    return p < 0 ? p + DURATION : p;
  };

  onFrame(() => {
    const contacts = touches();
    const down = contacts.length > 0;
    if (down && !touchWas) {
      const x = contacts[0].x;
      let pos = songPos();
      if (x < 368 / 3) pos -= 10;
      else if (x > (368 * 2) / 3) pos += 10;
      else pos = 0;
      basePos = clamp(pos, 0, DURATION - 0.1);
      baseClock = clock();
    }
    touchWas = down;
    // Quantize to 10 Hz: every now() change re-evaluates the whole
    // reactive tree (90 dots, borders, wipe) and a frame costs
    // ~330 ms on device; 100 ms steps keep motion smooth enough
    // for fades while cutting JS work between steps.
    const q = Math.floor(songPos() * 10) / 10;
    if (q !== now()) setNow(q);
  });

  const card = () => CARDS.find((c) => now() >= c.start && now() < c.end);
  const local = () => {
    const c = card();
    return c ? now() - c.start : 0;
  };
  const span = () => {
    const c = card();
    return c ? c.end - c.start : 1;
  };
  const env = () =>
    clamp(Math.min(local() / 0.9, (span() - local()) / 0.9), 0, 1);
  const wipeFrac = () => {
    const wipeSpan = Math.min(span() * 0.45, 3.2);
    return clamp(local() / wipeSpan, 0, 1);
  };
  const drift = () => (1 - clamp(local() / 0.9, 0, 1)) * 14;
  const borderShift = () => -((now() * 16) % 34) - 34;

  return (
    <View class="w-full h-full bg-black">
      {/* The 25.4 mm prism window, centred in the panel. Everything
          below is in window coordinates; overflow-hidden keeps the
          scrolling borders and the wide dot spread inside it. */}
      <View
        class="absolute overflow-hidden"
        style={{ insetL: WIN_X, insetT: WIN_Y, width: WIN_W, height: WIN_H }}
      >
        {/* film borders, scrolling sprocket holes. Each strip is 32 px
            wide and shows its inner 22 px (BORDER_W). */}
        <Image
          src="assets/border-left.png"
          class="absolute"
          style={{ insetL: -10, insetT: borderShift(), width: 32, height: 512 }}
        />
        <Image
          src="assets/border-right.png"
          class="absolute"
          style={{
            insetL: WIN_W - BORDER_W,
            insetT: borderShift(),
            width: 32,
            height: 512,
          }}
        />

        {/* pavement light dots */}
        <For each={DOTS}>
          {(dot) => (
            <View
              class="absolute rounded-[3] bg-[#ffc460]"
              style={{
                insetL: dot.x - dot.r,
                insetT: dot.y - dot.r,
                width: dot.r * 2 + 1,
                height: dot.r * 2 + 1,
                opacity:
                  ((0.3 +
                    0.7 *
                      (0.5 +
                        0.5 *
                          Math.sin(
                            ((dot.phase + now() * 140) / 1024) * Math.PI * 2,
                          ))) *
                    (card()?.sparkle ?? 0)) /
                  3,
              }}
            />
          )}
        </For>

        <Show when={card()}>
          {(c) => (
            <View
              class="absolute left-0"
              style={{ insetT: 0, width: WIN_W, height: WIN_H, opacity: env() }}
            >
              <Show when={c().kind === 1}>
                <Image
                  src="assets/vinyl.png"
                  class="absolute"
                  style={{
                    insetL: WIN_W / 2 - VINYL_R,
                    insetT: VINYL_CY - VINYL_R,
                    width: VINYL_R * 2,
                    height: VINYL_R * 2,
                    rotate: (now() * 137) % 360,
                  }}
                />
              </Show>
              {/* phrase card with reveal wipe */}
              <View
                class="absolute overflow-hidden"
                style={{
                  insetL: (WIN_W - c().gw) / 2,
                  insetT:
                    (c().kind === 1
                      ? INTRO_Y
                      : (WIN_H - 128) / 2 + 2) + drift(),
                  width: Math.max(1, wipeFrac() * c().gw),
                  height: 128,
                }}
              >
                <Image
                  src={c().img}
                  class="absolute"
                  style={{
                    insetL: -(512 - c().gw) / 2,
                    insetT: 0,
                    width: 512,
                    height: 128,
                  }}
                />
              </View>
              <Show when={c().sub}>
                <View
                  class="absolute flex-col items-center"
                  style={{
                    insetL: 0,
                    insetT:
                      (c().kind === 1 ? INTRO_Y : (WIN_H - 128) / 2 + 2) +
                      drift() +
                      64 +
                      c().gh / 2 +
                      10,
                    width: WIN_W,
                    height: 32,
                  }}
                >
                  {/* Artist credit on a dim plate with light text, as on
                      the reference device. The native deck bakes the same
                      plate into the sub alpha plane (render_card's
                      plate=True), so both renderers agree. */}
                  <View class="bg-[#3a352c] rounded-[6] px-[10] py-[3]">
                    <Text
                      class="text-lg text-center text-[#e9e3d7]"
                      style={{ tracking: 4 }}
                    >
                      {c().sub}
                    </Text>
                  </View>
                </View>
              </Show>
            </View>
          )}
        </Show>

        {/* progress line, clear of the dots (dots end at 0.926*WIN_H) */}
        <View
          class="absolute bg-[#342210]"
          style={{
            insetL: (WIN_W - PROGRESS_W) / 2,
            insetT: WIN_H - 14,
            width: PROGRESS_W,
            height: 3,
          }}
        />
        <View
          class="absolute bg-[#ffb040]"
          style={{
            insetL: (WIN_W - PROGRESS_W) / 2,
            insetT: WIN_H - 14,
            width: (PROGRESS_W * now()) / DURATION,
            height: 3,
          }}
        />
      </View>
    </View>
  );
}
