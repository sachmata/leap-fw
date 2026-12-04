# Resident Firmware Improvements — Design

Date: 2026-12-01
Status: approved 2026-12-01 (builder check done; rulings marked "my call")
Context: `docs/research/2026-12-01-custom-firmware-bringup.md` (§5 stage-1 rules, §6 RAM loader, §7 frame rate, §8 Slot 1 resident).

## 1. Intent

Slot 1 now holds our firmware; stock is gone from flash. Before the next promotion to Slot 1, the resident firmware should:

- **update itself quickly and safely**, without the stock-from-RAM workaround and its 194 s write;
- **stop tripping Gate A on loop edits**, so ordinary post-guard work doesn't block flashing;
- **stream with no bad frames at start/stop**;
- **close the three deferred review minors**.

User decisions:
- Fold in all four items.
- Transport A (EP0 vendor requests).
- A one-time reviewed Gate A exception for this transition (§6).

## 2. Goals, non-goals, anti-goals

Goals:
- `fx3flash flash <img>` writes the **inactive** slot in < 15 s with full readback verification.
- A fresh `uvc_app_thread_entry` structure whose machine code no longer depends on the streaming loop.
- 0 bad frames across 10 start/stop cycles in modes 2 and 3.
- The launch window is no longer part of the DMA buffer pool.
- A clean handover to the loader.
- Gate A also compares initialized data and the entry point.

Non-goals:
- USB 3.0.
- SHA-1 auth / leapd compatibility.
- Faster erase than the chip allows.
- Writing the active slot.
- A host GUI.

Anti-goals (would be a failure even if it "works"):
- Any code path that can write sector 0 (stage-1 + serial `0x00FF00`), sector 15 (calibration `0x0F0000`), or the **active** slot.
- An interrupted flash that leaves the device unbootable.
- Promoting to Slot 1 bytes that have not booted from Slot 0.
- Weakening Gate A beyond the single documented transition.

## 3. Constraints and facts

- **Flash layout:** 64 KB blocks.
  - Slot 0 = blocks 1–7 (`0x010000–0x07FFFF`).
  - Slot 1 = blocks 8–14 (`0x080000–0x0EFFFF`).
  - Slot id is 1 or 8 (as `0x4007F000` / `g_reg[0x60]` report).
  - Inactive slot = `9 - boot_slot`.
- **Stage-1 slot choice** (disassembly `0x400781d0–0x40078208`):

  | Slot 0 flag | Slot 1 flag | Boots |
  |---|---|---|
  | `'A'` | any | Slot 1 |
  | `'C'` | any | Slot 0 |
  | other (e.g. `0xFF`) | `'C'` | Slot 1 |
  | other | not `'C'` | Slot 0 |

  A failed checksum falls back to the other slot.
- **The resident Slot 1 flag must stay `'C'`** (it is `'C'` today). Then an interrupted or uncommitted Slot 0 write (flag `0xFF`) still boots Slot 1.
- **NOR:** programming clears bits only.
  - `0xFF → 'C'` (0x43) is a valid one-byte program; `'A' → 'C'` is not.
  - The boot guard turns `'C'` into `'A'` by programming `0xFD`.
- **Existing SPI driver** (`firmware/custom/spi_flash.c`):
  - `SpiFlashInit/DeInit`, `ReadPage`/`WritePage` (256 B, DMA), `EraseBlock64K`, `SetSlotActive`.
  - SPI is torn down after boot and re-initialized on demand.
- **EP0:** the launcher already does 2048 B OUT data stages (`0xE0`, bounce buffer `g_launch_buf`).
  - UVC class requests are deferred from `usb_setup_cb` to the ctrl thread via `EVT_UVC_CTRL`.
- **Watchdog:** 30 s, fed by the app thread per `firmware/common/wdt_policy.h`. Flash work runs in the ctrl thread, so the app thread keeps feeding.
- **Memory:** SDK `cyfxtx.c` (512 KB map) places the DMA buffer pool at `0x40040000–0x40078000` (`CY_U3P_SYS_MEM_TOP = 0x40078000`). That overlaps the launch window `[0x40068000, 0x40070000)` and the loader scratch `0x40077000`.
- **Gate A** (`tools/preguard_check.py`) compares the normalized pre-guard machine code against `firmware/custom/reference/proven_slot0.elf`.
  - The thread entry's prologue (`sub sp, sp, #N`) is part of the pre-guard path.
  - The streaming loop lives in the same function, so loop edits move `N` (seen: 116 vs 108).

## 4. Approaches (fast flash transport)

- **A — EP0 vendor requests, 2 KB data stages (chosen).**
  - Reuses the proven `0xE0` mechanism; no descriptor or endpoint changes.
  - EP0 throughput (~2 MB/s) is far above the chip's program rate, so it is never the bottleneck.
- B — a dedicated bulk OUT endpoint.
  - Faster on the wire, but erase and program time dominate.
  - Needs a new interface/endpoint (risk to UVC hosts) and a DMA channel. Rejected.
- C — the RAM loader writes flash.
  - Breaks the loader's core rule (it never touches flash) and uses the thinner boot-lib SPI. Rejected.

## 5. Design

### 5.1 Fast flash protocol (device: `firmware/custom/main.c`, protocol constants in `firmware/common/launcher_proto.h`)

**Version:** the version marker becomes `99 03`. `fx3flash flash` refuses older devices.

**Requests** (vendor, recipient device). Each is refused with a STALL when its preconditions fail:

| bReq | Dir | wValue / wIndex | wLength | Action |
|---|---|---|---|---|
| `0xE4` ERASE | OUT | 0 / 0 | 0 | Erase the 7 blocks of the inactive slot; open a flash session. |
| `0xE5` WRITE | OUT | offset low / high (offset within slot) | 256..2048, multiple of 256 | Program pages at `slot_base + offset`. |
| `0xE6` READ | IN | offset low / high | 1..2048 | Read back from `slot_base + offset`. |
| `0xE7` COMMIT | OUT | 0 / 0 | 0 | Program the flag byte `'C'` at `slot_base + 0`; close the session. |
| `0xE8` RESET | OUT | 0 / 0 | 0 | ACK, then `CyU3PDeviceReset(CyFalse)` ~50 ms later. |

**Rules, enforced on the device in a pure, host-testable header `firmware/common/flash_policy.h`:**
- `target_slot = 9 - boot_slot`, and it must be 1 or 8. Any other boot value refuses all flash requests.
- An absolute address is allowed only in `[target_slot<<16, (target_slot+7)<<16)`. By construction this excludes sector 0, sector 15 and the active slot.
- WRITE and READ require `offset + len <= 7*64 KB`. WRITE also requires `offset % 256 == 0`, `len % 256 == 0` and an open session (ERASE done since boot, no COMMIT since).
- **The flag byte goes last.** A WRITE covering offset 0 always programs byte 0 as `0xFF`, whatever the host sent. COMMIT programs only byte 0, only if it currently reads `0xFF`, and then verifies it reads `'C'`.
- All flash requests are refused while streaming. Streaming is refused while a session is open.
- RESET is allowed any time. It is the only way the new image gets booted.

**Execution:**
- `usb_setup_cb` defers 0xE4–0xE7 to the ctrl thread, like UVC class requests: it posts an event, and the ctrl thread runs `CyU3PUsbGetEP0Data` / `SendEP0Data`, the SPI work, and the ACK or STALL.
- ERASE is synchronous (≈5 s); the host uses a ≥ 20 s timeout.
- SPI is initialized at ERASE and de-initialized at COMMIT, or at session abort (stream start attempt, USB reset).

**Where the SPI code goes (builder check, my call):** in a **new file**, `firmware/custom/spi_flash_fast.c`. It has its own fast busy-poll: no 5 ms sleep per poll, which costs ~9 s over 1792 pages.
- `spi_flash.c` stays **byte-identical**. Its functions are pre-guard (`SpiFlashInit`, `SetSlotActive`, `DeInit`) or compared by Gate A, and even adding callers there can change GCC's cloning and inlining.
- The two legacy functions left without callers (`SpiFlashEraseSlot`, `SpiFlashWriteStreamWord`) stay linked with `__attribute__((used))`, so Gate A sees them unchanged. Cost: ~200 B of dead code.
- This keeps the §6 exception as narrow as written. Removing them later needs its own reviewed re-baseline.

**Retired:** the legacy stock-compatible magics in `handle_reg_write` (`0xE2817DA6` erase + CT sel 6 word stream, `0x91F15151` flip). They were never exercised on hardware.
- Their flip cannot work on NOR after the guard (`'A' → 'C'`).
- Registers `0x28..0x2B` become plain storage; CT `0x06` SET_CUR is always the fps scale.
- `uvcflash` stays the tool for stock (including stock running from RAM).

**Host (`tools/fx3flash.c`): `fx3flash flash <img> --yes-write-flash [--no-reset]`**
1. Validate the image before touching USB, with the same checks as `launch`/`ram` (header, sections, checksum, stage-1 window rule) plus size ≤ 7×64 KB.
2. Open `f182:0003` and check the version (`99 03`+). Read the boot slot (`g_reg[0x60]` via the existing register read). Print `"writing Slot N (inactive); booted from Slot M"`.
3. ERASE.
4. WRITE in 2048 B chunks; the last chunk is padded with `0xFF` to 256.
5. READ the whole written range back and compare it with the image (byte 0 expected `0xFF`). Abort before COMMIT on any mismatch: the slot then has a `0xFF` flag and stays unbootable-by-choice.
6. COMMIT, then READ byte 0 and expect `'C'`.
7. RESET unless `--no-reset`. Then wait for `f182:0003` and print the active slot and version.

### 5.2 Gate A robustness

- `uvc_app_thread_entry` becomes: arm watchdog + guard (unchanged statements), then `app_main()`.
  - `app_main()` is a `static void __attribute__((noinline))` function holding everything that was after the guard: init, USB, DMA, the streaming loop.
  - The entry's frame then depends only on the guard code.
- `POST_GUARD` in `preguard_check.py` gains `app_main` (and any new post-guard helpers).
- **This changes pre-guard code once**: the entry prologue and frame offsets, plus §5.4's `CyU3PDmaBufferInit` constant. That is what the one-time exception covers (§6).
- After the transition, `firmware/custom/reference/proven_slot0.elf` is replaced by the ELF of the build that booted from Slot 0. The old one is kept as `proven_slot0_v1.elf`.

### 5.3 Start/stop bad frames

- **Measure first:**
  - Over 10 start/stop cycles, record where the bad frames fall (first N frames after start or the last before stop) and their sizes, using `leapcam` stats or an extended counter.
  - Record PIB errors around start and stop (a temporary DIAG counter, not committed).
- **Working hypothesis:** at stream start the order is `DmaMultiChannelReset`, `SetXfer`, `SWInput(False)`, then `SMSwitch`. Meanwhile the still-running SM (sensor free-runs) writes mid-frame into the freshly armed sockets.
  - Candidate fix: gate first (`SWInput(True)`), then reset, `SetXfer`, `SMSwitch` to state 0, then ungate.
  - Similarly at stop: gate before the DMA reset.
- The fix is decided by the measurement.
- **Acceptance:** 0 bad frames attributable to the device in 10 cycles each of modes 2 and 3 (4 s runs).
  - If the measurement places the bad frames on the host side (for example `leapcam` joining mid-frame, or a partial frame at stop), document that and fix `leapcam` instead.
- **Not on the critical path (my call):** §5.1, §5.2 and §5.4 do not wait for this. The flashing gate in §6 only requires "no worse than the current build".

### 5.4 Deferred minors

1. **DMA pool vs launch window.**
   - Vendor `cyfxtx.c` into `firmware/custom/cyfxtx.c`, changed only by `CY_U3P_SYS_MEM_TOP = 0x40068000`.
   - The Makefile builds it instead of the SDK copy, with a header comment stating the diff.
   - The pool becomes 160 KB (the DMA channel needs 6 × 16 KB plus SDK internals).
   - A test asserts that the ELF's `glBufferManager` init constant / literal is `0x40068000 - base`. Or simpler: the vendored file equals the SDK file except that line.
2. **Handover hygiene** (`jump_to_loader`):
   - drive the IR LEDs and status LED to off;
   - `CyU3PGpioDeInit()`;
   - disable the WDT1 OS-tick timer (`GCTLAON->watchdog_cs |= WDT1 disable`) before masking interrupts and jumping.
3. **Gate A data and entry:**
   - `check()` also compares the initial bytes of every `.data`/`.rodata` object referenced from a pre-guard function, by symbol, so a pre-guard constant table cannot change unnoticed;
   - it requires the ELF entry to resolve to the same symbol (`CyU3PFirmwareEntry`) in both files.

## 6. The one-time Gate A exception (user-approved)

For this build only, flashing to Slot 0 may proceed despite Gate A differences if all of these hold:
1. A diff report (`preguard_check.py` output, saved under `docs/research/`) shows only:
   - the entry prologue / stack-frame immediates and the matching `sp`-relative offsets;
   - the call to `app_main` replacing the inlined post-guard code;
   - the `CyU3PDmaBufferInit` heap-top constant.

   Anything else ends the exception.
2. The exact image boots and streams from RAM (modes 2 and 3, no more bad frames than the current build).
3. The fast writer has already written, committed and booted a **known-good** image in Slot 0 (§7 step 2) before it writes this one.
4. Gate B passes, and `matches-elf` passes.

**Residual risk, stated plainly:**
- The RAM boot test starts the image through the loader, not stage-1, so stage-1's startup path into this image is first exercised by the real Slot 0 boot.
- If the exception image hangs before its guard there, the watchdog is not yet armed and Slot 0 keeps its `'C'` flag. Every power-up then boots Slot 0 again, which cannot be recovered without an SPI clip.
- This is the risk the exception accepts. It is bounded by the reviewed diff (stack frame and layout only), not removed.

## 7. Rollout (each flash step is a user-gated stop)

1. **RAM:**
   - build, unit tests, and both gates (report);
   - RAM-load the build, stream-test, run the start/stop acceptance.
2. **Fast writer proven on a known-good image → Slot 0.** Start from the RAM-loaded new build, booted from Slot 1, so the target is Slot 0.
   - `fx3flash flash reference/resident_slot1.img --no-reset`. These bytes have already booted from Slot 0 and Slot 1.
   - Run it a second time, to exercise erase over a written slot.
   - RESET. The device boots Slot 0 and the guard flips it to `'A'`; check that it streams.
   - Replug: the device boots Slot 1 (resident).
3. **Exception image → Slot 0.** RAM-load the new build again (target Slot 0).
   - `fx3flash flash build.img`, then RESET into Slot 0.
   - Stream-test from flash. Re-baseline the Gate A reference.
4. **Promotion → Slot 1:** use **stock from RAM** (the proven writer) with the same bytes, as in §8 of the bring-up notes.
   - The fast writer will have only two Slot 0 runs behind it, so it does not write Slot 1 this time.
   - Then cold replug and verify, including a power-only check (no reset within 60 s; LED heartbeat).
5. Pin `reference/resident_slot1.*` to the new bytes and update the README and bring-up notes.

From the next promotion on, the fast writer may write Slot 1, once it has ≥ 3 verified Slot 0 runs on record.

## 8. Testing

- **Host unit tests:**
  - `flash_policy.h`: slot/offset/len/alignment/session rules, sector 0/15 and active-slot exclusion, flag-byte forcing;
  - `fx3flash flash` image rejection before USB (mirrors the existing CLI tests);
  - vendored `cyfxtx.c` diff = one line;
  - Gate A: data-object comparison detects a changed pre-guard table and ignores a post-guard one; a post-guard edit inside `app_main` is ignored.
- **Hardware:** as in §7, with measured timings (erase, write, verify, total) recorded in the bring-up notes.

## 9. Left to the builder

- Exact event names, buffer reuse (`g_launch_buf` can serve as the 2 KB bounce buffer for WRITE/READ), and error codes printed by `fx3flash`.
- Whether `flash_policy.h` also tracks a per-page written bitmap. It is not required, because readback verify catches double programming.
- The DIAG instrumentation for §5.3 (temporary, not committed).

## 10. Amendments during implementation (2026-12-01)

Where this list differs from §§1–9, the list wins. Each item is a ruling recorded in the
implementation ledger.

1. **Command name.** The host command is `fx3flash slot-flash`, because `fx3flash flash` already
   drives the Cypress programmer. Added options:
   - `--dry-run`: every device check, then stop before ERASE.
   - `--slot1`: required to write Slot 1, the resident fallback. Without it the tool refuses
     whenever the inactive slot is Slot 1.

   The tool claims interface 0 for the whole run.
2. **Stream start during a flash session** aborts the session (the flag stays 0xFF) instead of
   being refused. An uncommitted slot can never boot, so this is the fail-safe direction. READ is
   still allowed while streaming. That is a deferred minor, since it never writes.
3. **Keeping the legacy SPI functions linked** is done with `-Wl,--undefined=…` in the Makefile.
   A `used` table does not survive `--gc-sections`, and attributes in `spi_flash.c` would change
   that file.
4. **§5.4.1 heap cap: dropped.** It cannot work. Capping `CY_U3P_SYS_MEM_TOP` at 0x40068000 leaves
   160 KB, but the video channel needs 2 × 6 × 16 KB = 192 KB. Measured: 0 frames with the cap,
   115.1 fps with only that constant reverted. The goal "launch window no longer part of the DMA
   pool" is therefore **not met**. What replaces it:
   - The SDK allocates DMA buffers only when a channel is created.
   - A stream start now invalidates any launch upload (`launch_state_t`, `ram_window.h`).
   - 0xE1 STALLs until a new 0xE0 upload.
   - So uploaded code is never run after a stream could have overwritten it.
5. **§6.1 categories.** The CyU3PDmaBufferInit category is unused (see 4). The user accepted one
   extra difference: register allocation in the guard path, where the slot byte moves from r4 to
   r3 plus a stack spill (`docs/research/2026-12-01-gate-a-exception.md`).
6. **§5.3 root cause** (measured):
   - **Bulk data-toggle mismatch at HS.** The host resets its toggle on SET_INTERFACE; the FX3 kept
     its own. On every other start the host dropped the first packet, the one with the UVC header.
   - **Frame-tail leak.** When the sockets were armed before the SM was held or reset, the tail of
     a frame in progress leaked into the fresh buffers.

   Fix:
   - Stop holds the SM at EOF.
   - Start runs NAK, DMA reset, flush, toggle reset (`CyU3PUsbStall(ep, CyFalse, CyTrue)`), then
     arms the sockets, then switches the SM to state 0.

   Mode 4 still loses about one frame per 3 s mid-stream. This was already the case before this
   work and is out of scope.
