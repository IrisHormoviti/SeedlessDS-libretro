# SeedlessDS Workspace Rules

## Wireless / HLE Debugging & Verification
- **Anchor to SDK & disassembly first**: Before deploying to devices or asking the user to re-test, verify every struct layout, state machine transition, and PXI/hardware sequence against `refs/mkds-netcode lite/refs/NitroSDK/`, ROM disassembly, and local tests.
- **No diagnostic-log ping-pong**: Do not ask the user to repeatedly run builds just to capture one new diagnostic log line when the root cause can be isolated from NitroSDK sources, ROM disassembly, or a faithful unit/integration test.
- **Keep tests faithful to game behavior**: Ensure unit tests in `tests/` exercise the exact command/callback sequences and memory layouts used by the real games (e.g., `WM_ReadMPData`, `MB_Parent`, `PXI` callback ordering), not simplified mocks that pass while the game fails.
- **Complete all requested targets**: When multiple games or code paths are reported broken (e.g., both MKDS and NSMB), investigate and verify all of them before reporting completion.

## ClamOS Deployment (`10.55.0.1`)
- `/home/.local/lib/libretro/seedlessds_libretro.so` is a bind-mount over `/home/.scratch/seedlessds_libretro.so`. After `scp`ing a new build to `/home/.scratch/seedlessds_libretro.so`, always run:
  `umount -l /home/.local/lib/libretro/seedlessds_libretro.so 2>/dev/null || true; mount --bind /home/.scratch/seedlessds_libretro.so /home/.local/lib/libretro/seedlessds_libretro.so`
  and verify both paths report the same `md5sum`.
