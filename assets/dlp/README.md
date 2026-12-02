# Download Play art

The PNGs in this directory are the runtime art for the Download Play menu.
`scripts/gen-dlp-assets.py` discovers every PNG here and converts them into
`libretro/dlp_assets.h`; run it after editing or adding any PNG and commit both
files. The converter accepts the palette/greyscale bit depths and interlacing
that image editors commonly save pixel art in.

- `ds_current.png`, `ds_host.png`, `ds_empty.png` — the current device, the
  detected host and the empty host outline.
- `battery_0.png` … `battery_4.png`, `battery_bolt.png` — the top-screen
  battery indicator.
- `user.png`, `game_placeholder.png`, `button_b.png` — slot and input badges.
- `signal_0.png` … `signal_3.png` — the local-wireless signal-strength icons
  used by DS Download Play. These are the DS System BIOS icons (three-bar
  local multiplayer set, dark-background variant) from The Spriters Resource's
  "DS Wireless Play Icons" sheet. They are kept pixel-exact on purpose.
- The speech bubble, scanlines and the 3×3 loading dots are drawn by the
  renderer rather than stored as sprites.
