import { createSignal, For, Show } from "solid-js";
import { Image, Text, View } from "@pocketjs/framework/components";
import { onFrame } from "@pocketjs/framework/lifecycle";
import { touches } from "@pocketjs/framework/input";
import { virtualNow } from "@pocketjs/framework/clock";
import { CARDS, DURATION } from "./cards.ts";

// Lyric hologram UI for 《詩歌舞街》 (My Little Airport), PocketJS
// edition of the native lyric mode. Scene geometry matches the
// native renderer: 368x380 prism window centred in the 368x448
// panel (34 px black bands), film-strip borders, phrase cards with
// a left-to-right reveal wipe and fade envelope, pavement light
// dots, amber progress line. Phrase glyphs are baked images (see
// tools/make_pocket_assets.py); everything else is live UI.
//
// Tap zones mirror the native mode: left third -10 s, centre
// restart, right third +10 s. The native side sees the same tap
// through its input source and seeks the music; this app seeks its
// own clock.

const WIN_Y = 34; // prism window top in panel space
const WIN_H = 380;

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
      x: 184 + ((rx - 500) * (90 + depth * 150)) / 500,
      y: 300 + depth * depth * 52,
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
      {/* 25.4 mm prism covers only the central 322x322 px; scale the
          368x380 scene by 322/380=0.847 around its centre (panel
          centre) so nothing falls outside the cube. */}
      <View
        class="absolute left-0 overflow-hidden"
        style={{ insetT: WIN_Y, width: 368, height: WIN_H, scale: 0.847 }}
      >
        {/* film borders, scrolling sprocket holes */}
        <Image
          src="assets/border-left.png"
          class="absolute"
          style={{ insetL: -10, insetT: borderShift(), width: 32, height: 512 }}
        />
        <Image
          src="assets/border-right.png"
          class="absolute"
          style={{ insetL: 346, insetT: borderShift(), width: 32, height: 512 }}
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
              style={{ insetT: 0, width: 368, height: WIN_H, opacity: env() }}
            >
              <Show when={c().kind === 1}>
                <Image
                  src="assets/vinyl.png"
                  class="absolute"
                  style={{
                    insetL: 184 - 84,
                    insetT: 112 - 84,
                    width: 168,
                    height: 168,
                    rotate: (now() * 137) % 360,
                  }}
                />
              </Show>
              {/* phrase card with reveal wipe */}
              <View
                class="absolute overflow-hidden"
                style={{
                  insetL: (368 - c().gw) / 2,
                  insetT:
                    (c().kind === 1
                      ? 212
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
                      (c().kind === 1 ? 212 : (WIN_H - 128) / 2 + 2) +
                      drift() +
                      64 +
                      c().gh / 2 +
                      10,
                    width: 368,
                    height: 32,
                  }}
                >
                  <Text
                    class="text-lg text-center text-[#b1a594]"
                    style={{ tracking: 4 }}
                  >
                    {c().sub}
                  </Text>
                </View>
              </Show>
            </View>
          )}
        </Show>

        {/* progress line, clear of the dots (dots end at y=352) */}
        <View
          class="absolute bg-[#342210]"
          style={{ insetL: 118, insetT: WIN_H - 14, width: 132, height: 3 }}
        />
        <View
          class="absolute bg-[#ffb040]"
          style={{
            insetL: 118,
            insetT: WIN_H - 14,
            width: (132 * now()) / DURATION,
            height: 3,
          }}
        />
      </View>
    </View>
  );
}
