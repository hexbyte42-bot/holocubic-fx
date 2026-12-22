# Vendored PocketJS components

Copied 2026-12-22 from pocket-nexus/pocketjs commit
5b2801e83a1fb2bab0ec7c82d2e6b15ef97642bb (framework 0.18.0):

- `pocket_runtime`, `pocket_guest_quickjs`, `pocket_display_esp_lcd`,
  `pocket_runner` from `platforms/esp-idf/`
- `pocket_guest_quickjs/generated/` from `engine/guest-quickjs/src/`
  (guest.c + generated_ops.h), headers merged into its `include/`
- `pocket_runtime/include/*.h` from `contracts/generated/`
- `pocket_runtime/lib/esp32s3/libpocket_idf_runtime.a` is the release
  SDK archive (`pocket sdk export --triple xtensa-esp32s3-none-elf`,
  v0.18.0, hostAbi 12), renamed to the component's expected name.
  No Xtensa Rust toolchain is needed to build this firmware.

The PocketJS CLI (Bun) compiles `pocket/` into `pocket/lyric.pkb`;
the firmware build embeds that prebuilt bundle offline
(`pocketjs_embed_bundle`). Rebuild the bundle with
`tools/build_pocket_bundle.sh` after changing the TSX sources.
