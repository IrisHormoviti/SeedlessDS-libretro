# SeedlessDS-libretro

A libretro Nintendo DS core built on [SeedlessDS-Core](https://github.com/SapphireRhodonite/SeedlessDS-Core).

SeedlessDS-Core is a DraStic reconstruction. The CPU backend is an **AArch64 JIT**, so this core only runs on aarch64 hosts or cross-compiled aarch64 targets (e.g. Android arm64, Linux aarch64).

This specific fork is adapted for running on [ClamOS](https://github.com/IrisHormoviti/ClamOS)

---

## Features

- Dual screens stacked vertically (256×384, XRGB8888)
- 44100 Hz stereo (OpenSL stub → ring buffer → libretro)
- Standard NDS buttons + touch (Pointer / Mouse on the lower screen)
- Virtual stylus: right stick moves the cursor, R3 presses the lower screen; crosshair overlay
- Left stick acts as the D-pad
- BIOS / Firmware under the system directory (same filenames as SeedlessDS)
- Core options map DraStic / Seedless `config_bits` (frameskip, hires 3D, audio, saves, Slot-2, etc.)
- `seedlessds_hinge()` frontend extension maps a host sleep to the emulated
  lid, so games get their sleep behaviour and wake on the lid-open IRQ

---

## Build

```bash
git submodule update --init --recursive

# Native aarch64 host
make

# Debian/Ubuntu cross packages
make CROSS=aarch64-linux-gnu-

# Custom toolchain (match the actual binary prefix)
make CROSS_PREFIX=/path/to/toolchain/bin/aarch64-buildroot-linux-gnu-
```

Output：`build/seedlessds_libretro.so`

Requires CMake ≥ 3.18 and pthread. If the target lacks zlib, zlib 1.3.1 is fetched and linked statically. The first configure also downloads UnRAR / LZMA SDK.

### DS wireless

Enable **Local Wireless Multiplayer** for DS-to-DS wireless and Download Play.
**Local Wireless Transport** defaults to `Automatic`. In that mode Seedless
uses the frontend's netplay session when one is active and otherwise connects
SeedlessDS peers directly over UDP on the local network. No netplay session,
host setting or libretro option is needed for local play: both instances start
when the game raises its wireless hardware, discover each other with a beacon on
UDP 7065, and exchange frames as a peer mesh. Frames are zero-run compressed on
TCP when that makes them smaller. Peers running a different ROM are ignored. Use `Direct LAN` to force the direct path, `Libretro Netpacket` to
force the frontend's `RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE` session, or
`Join melonDS LAN session` to join a melonDS LAN host on the local network.

With netplay, **Adaptive** is the default **Local Wireless Sync
Mode**. The emulator waits for replies to the current multiplayer command and
delivers the host's acknowledgement, including its retry mask. After a
successful acknowledgement, Adaptive lets the client resume listening within
roughly one DS frame of emulated time. **Strict Lockstep** is available for
compatibility and uses the full runahead signaled by the host. Both modes bound
network waits to 120–250 ms based on observed delay. **Realtime** polls for host
packets without blocking and caps reply and acknowledgement waits at 50 ms.
The direct LAN transport keeps the same reply and acknowledgement pacing.

The **Internet Access Point** option exposes the emulated `melonAP` access point
and a dependency-free Rust user-mode NAT for WFC games. The NAT supports DHCP,
DNS forwarding, UDP, TCP proxying, and ICMP echo over IPv4. Its resolver is read from the host's
`/etc/resolv.conf`, with `1.1.1.1` as a fallback. Building requires Cargo and the
Rust standard library for the target (AArch64 GNU for Linux, AArch64 Android for
NDK builds). Install the matching Rust target with `rustup target add` if needed.

Android NDK example：

```bash
cmake -S . -B build-android \
  -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-28 \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-android -j
```

### RG DS / RG DS Plus performance

New AArch64 builds default to Cortex-A55 CPU targeting, including A55-specific
instruction selection, and use the selected CMake build type's optimization
level (`-O3` for Release). This targets the RG DS Plus; builds intended for
other AArch64 CPUs should set `-DSEEDLESS_ARM_CPU=` or choose a matching CPU.
Set `-DSEEDLESS_ARM_USE_NATIVE_CPU=OFF` to keep A55 scheduling while avoiding
A55-specific instructions. IPO is enabled automatically when the toolchain
supports it; an unavailable auto-detected IPO mode falls back cleanly, while
`-DSEEDLESS_ENABLE_IPO=ON` makes IPO required. Pass
`-DSEEDLESS_ENABLE_IPO=OFF` to disable IPO.

The libretro frontend converts each DS screen directly into its half of the
stacked output frame. This removes a 384 KiB copy per delivered frame, following
BananaDS's approach of writing directly to the presentation buffer.
[BananaDS KMS design](https://github.com/JorreFog/SuperDrastic/blob/e54aaa8e2693352ad9f33a0d3d75ea4b887f1957/bananads/docs/BANANALINUX.md)

The AArch64 JIT emitter uses host `CLZ` and `RBIT` instructions when it encodes
ARM logical immediates. This replaces the portable bit-scanning and bit-reversal
sequences and reduces work during block compilation. The guest-code output is
unchanged.

JIT block analysis reads instructions through the page table directly when the
code page has a direct mapping, retaining the bus helper for handled or unmapped
pages. This avoids a helper call for each decoded instruction on the common
ROM/RAM path without changing guest memory mapping behavior.

The ARM64 analyzer keeps records for common blocks in a small stack buffer,
spilling only larger blocks to the heap. It also avoids shrinking this
temporary buffer after every block compilation.

Slow ARM LDMs batch reads from directly mapped memory after refreshing the
page-table descriptors. ARM9 STM bursts into the GX FIFO reuse the existing
batched command decoder when the command ring is safely below its flush
boundary, avoiding a slow I/O dispatch for each word.

With the Linux GLES build, use the ROM replay tool to collect startup and
scheduler throughput from the same fresh process. Use the same BIOS, saves and
benchmark interval for both builds.

```sh
cmake --build build-device --target seedless_rom_replay
build-device/libretro/compute/seedless_rom_replay \
  --bench "$rom" "$system_dir" software 120 1200
```

Configure the build with -DSEEDLESS_JIT_PROFILE=ON to also report cold-start
block analysis count and time, plus blocks analyzed during warmup. The option
adds timing only around JIT compilation misses and is off in normal builds.
It also reports primary target-cache misses and hits in both secondary ways
during the measured interval, showing what share of misses they rescue. The ROM
replay tool also reports per-engine OBJ sprite-kind row counts and summed sprite
widths for the measured interval, to identify which scanline path is worth
optimizing. Widths are nominal sprite widths, not counts of nontransparent pixels.
For Linux perf sampling, set `SEEDLESS_JIT_PROFILE_MAP=1` to print each newly
compiled JIT block's native address, size, CPU, and guest PC to stderr. This
lets samples from the anonymous JIT arena be attributed to guest code; use it
only for a dedicated profile run because it adds one log line per compiled
block.
For the compute renderer, configure with -DSEEDLESS_COMPUTE_PROFILE=ON to report
average CPU time per draw for uploads, dispatch submission, buffer-map wait, and
copy/unmap after the warmup interval. When the driver exposes
GL_EXT_disjoint_timer_query, it also reports elapsed GPU time for the raster and
edge compute passes; disjoint timer samples are excluded. The map wait includes
GPU completion and driver readback; dispatch submission time is CPU-side and is
not a GPU timer.

The first video callback includes the replay tool's scheduler wait. Throughput
is measured after the 120-frame warmup and excludes frontend pacing and KMS.
Use `compute` in place of `software` to measure the GLES path with the same ROM.
The persistent JIT warm-start manifest keeps up to 8,192 validated guest PCs,
then precompiles at most the 2,048 highest-ranked entries at startup.
Once per emulated frame it samples the ARM9 and ARM7 PCs, then prioritizes
repeatedly sampled blocks for precompilation on the next normal JIT-enabled
boot. During savestate restore, manifest entries are revalidated and warmed
after the saved memory has been restored; direct-ROM boot seeds are skipped.
On a direct header boot, Seedless also seeds any ARM9 and ARM7 executable
entry points that the manifest did not already warm. The JIT's existing
direct-branch linking discovers reachable blocks; modified code and overlays
still use normal runtime compilation and invalidation.

In addition to the warm-start manifest, the AArch64 JIT now writes a persistent
native snapshot in the current user's private `~/.cache/seedless-native-jit`
directory. It contains generated code and lookup/invalidation state from
blocks observed in prior play sessions. On a normal ROM boot, Seedless restores
it only when the compiler/emitter ABI, bus mapping, ROM identity, and full
guest-instruction signatures all match; any
failure leaves the standard JIT path active. It also validates guest data
ranges folded into native code, includes directly compiled branch targets, and
rebuilds page write watches on restore. Saves use a temporary file and atomic
replacement so an interrupted write keeps the previous snapshot. Native cache
restore is disabled when a private home cache directory is unavailable.
Savestate loads continue to use their own memory-aware warm path.
The core does not scan or compile the whole ROM before first play, so cold
launch remains lazy. With `SEEDLESS_JIT_PROFILE` enabled, ROM replay reports
how many native blocks were restored, and shutdown logs why a native snapshot
was saved or skipped (including cache completeness, per-block dependency-limit,
mapping, ITCM, and file I/O checks).

BananaLinux builds BananaDS at `e54aaa8e2693352ad9f33a0d3d75ea4b887f1957`
with a patched melonDS core. Build that source as a separate baseline so its JIT,
Banana 2D renderer, Gengis, and KMS frontend can run together on the handheld.
Keep the stock BananaDS build flags when reproducing upstream numbers. Compare
identical ROMs, saves, input, resolution, and clock settings. Measure emulator
throughput and presentation latency separately because RetroArch and BananaDS's
KMS frontend have different presentation paths.
[BananaLinux build recipe](https://github.com/JorreFog/BananaLinux/blob/main/buildroot/package/bananads/bananads.mk)
[BananaDS performance results](https://github.com/JorreFog/BananaLinux/blob/main/docs/PERFORMANCE-0.5.0.md)

Seedless already links JIT blocks and rejects primitives with a common clip-plane
outcode. Two candidates to evaluate against that baseline are BananaDS's cheaper
indirect JIT exits (`0342`–`0345`) and its reuse of unchanged 2D output. Use a
profile to pick between them. Changes to JIT exits need tests for CPU timing,
interrupts, and code invalidation. Changes to scanline reuse need tests for
mid-frame writes, display capture, and savestate restore.
[BananaDS patch series](https://github.com/JorreFog/SuperDrastic/tree/e54aaa8e2693352ad9f33a0d3d75ea4b887f1957/bananads/patches/melonds)

For Mali, measure the software and GLES paths at matching settings and separate
GPU dispatch time from readback stalls. If the readback dominates, evaluate
melonDS's GPU-resident 2D composition and capture in a standalone GPL build
before choosing a Seedless integration. For faster startup, first measure ROM
loading and JIT compilation separately. Use a recorded startup block set to
evaluate prewarming while retaining JIT fallback for overlays and modified code.
[melonDS GPU compositor](https://github.com/melonDS-emu/melonDS/blob/906e9ebb27da8c6a715cd7abab4abfe8a8d29427/src/GPU_OpenGL.cpp)

Follow-up: investigate frontend audio delay on ClamOS. Check whether the frontend
handles `RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY`, how many callback periods
it primes, and whether its output queue can grow without a bound during pacing
stalls. Tune these frontend settings independently of emulated audio generation.

---

## Usage

1. Place `seedlessds_libretro.so` and `seedlessds_libretro.info` in RetroArch’s cores / info directories.

2. Put BIOS / Firmware in the RetroArch **System Directory** (the core copies them to `$system/User/system/`):
   - `nds_bios_arm9.bin` / `nds_bios_arm7.bin`（`*_replacement.bin`）
   - optional：`nds_firmware.bin` / `nds_firmware_modified.bin`

3. Load a `.nds` / `.dsi` / `.ids` / `.srl` ROM.

The core uses `SEEDLESS_ROOT` (defaults to the System Directory) to find BIOS and data under `User/system/`.

---

## Core options
Configure under RetroArch Quick Menu → Core Options. Options map to Seedless / DraStic `config_bits` by category; some require a **ROM reload** (marked Restart).

| Category | Main options |
|---------------|------------------------|
| Video | Frameskip type/value、Safe frameskip、Hires 3D、Threaded 3D、Edge marking、Keep main on top、16-bit colour、Show FPS |
| Audio | Sound、Latency、Volume、Host mic / audio path |
| System | Cheats、Savestate extra、Raw `.sav`、RTC、Ignore gamecard limit、Auto-trim、Preload ROMs、Slot-2 |
| Advanced | Compose thread count、Button profile、Fast-forward toggle/hold、Lua |

Defaults：

- **Frameskip Type** = `None`
- **3D Raster Thread Count** = `8` (the software renderer clamps this to the
  worker pool size; four participants fit the RG DS Plus's four A55 cores)
- **Sound** = enabled；**Audio Latency** = low

If the menu still shows old defaults, use “Reset to defaults” in core options.

**Fast-Forward Toggle** defaults to `L2 + R2`: press the pair once to
fast-forward and again to return to normal. **Fast-Forward Hold** is unbound by
default; set it to a separate combination to accelerate only while it is held.
The DS does not use L2/R2/L3, so those buttons are free, and a local wireless
session is never accelerated.

---

## Architecture

| Component | Description |
|----------------|------------------|
| `core/` | SeedlessDS-Core vendored clone |
| `libretro/libretro.c` | libretro API; emu on a worker thread, `retro_run` syncs video/audio |
| `libretro/libretro_core_options.h` | Core option definitions (v2) |
| `libretro/opensl_stub.c` | OpenSL ES stub → ring buffer |
| `libretro/gl_stubs.c` | GLES stubs for software path |
| `libretro/cpu_stub.c` | JIT/LZMA stubs for non-aarch64 builds |
| `core/.../files_posix.c` | Non-JNI file I/O (`SEEDLESS_ROOT`) |
| `core/.../mirror.c` | Memory maps; prefer memfd, ashmem fallback |

---

## Attribution
Full attribution to [lualiliu](https://github.com/lualiliu) for adapting the seedlessDS core into libretro.

DraStic is owned by its original authors (including Exophase). This project is a libretro frontend for the reconstructed library, not official DraStic. Game ROMs, original BIOS / Firmware, and DraStic binaries are not included. See `core/third_party/LICENSES.md` for dependency licenses.
