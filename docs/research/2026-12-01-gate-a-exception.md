# Gate A Exception Report — guard/app_main split (resident-fw)

Spec: `docs/design/2026-12-01-resident-fw-improvements-design.md` §6.
Reference: `firmware/custom/reference/proven_slot0.elf` (booted from Slot 0, 2026-12-01).
Candidate: `firmware/custom/build/lmc1_fw.elf` at the commit that adds this file.

## Gate A output

```
DIFF uvc_app_thread_entry (guard path): step 1: ref 'push {r4, r5, r6, r7, r8, r9, sl, fp, lr}' != new 'push {lr}'
FAIL: 1 difference(s)
```

Only `uvc_app_thread_entry`'s guard path differs. Every other pre-guard function, every pre-guard
initialized data object and the entry symbol are identical (checks added in Task 4). Regenerated
at the commit that fixes the review findings. The vendored `cyfxtx.c` and its
CyU3PDmaBufferInit difference were dropped (see the spec amendments), so that category is unused.

## Full guard-path diff

```diff
--- proven_slot0.elf
+++ lmc1_fw.elf
@@ -1,21 +1,19 @@
 @0:
-push {r4, r5, r6, r7, r8, r9, sl, fp, lr}
+push {lr}
 ldr r1, =0x7530
-sub sp, sp, #116
+sub sp, sp, #12
 mov r0, #1
 bl <CyU3PSysWatchDogConfigure>
 ldr r3, =0x4007f000
-ldrb r4, [r3]
-cmp r4, #1
-beq @13
-mov r2, #40
-mov r1, #0
-ldr r0, =<g_events+0x0>
-bl <_txe_event_flags_create>
-@13:
+ldrb r3, [r3]
+cmp r3, #1
+beq @10
+bl <app_main>
+@10:
+str r3, [sp, #4]
 bl <SpiFlashInit>
 subs r1, r0, #0
 bne @9
-mov r0, r4
+ldr r0, [sp, #4]
 bl <SpiFlashSetSlotActive>
 bl <SpiFlashDeInit>
```

## Classification (spec §6.1 allowed: prologue / frame immediates / matching sp offsets, the
## app_main call, the CyU3PDmaBufferInit constant)

| Line(s) | Category | Notes |
|---|---|---|
| `push {r4-fp, lr}` → `push {lr}` | prologue | the loop's callee-saved registers left with app_main |
| `sub sp, sp, #116` → `#12` | frame immediate | |
| `mov r2,#40 / mov r1,#0 / ldr r0,=g_events / bl _txe_event_flags_create` → `bl <app_main>` | app_main call | first post-guard call on the not-Slot-0 path; the walk stops there in both |
| `ldrb r4` / `cmp r4` → `ldrb r3` / `cmp r3` | **outside the list: register allocation** | same load and compare of the boot-slot byte |
| `mov r0, r4` → `str r3, [sp, #4]` … `ldr r0, [sp, #4]` | **outside the list: register allocation (spill)** | keeps the value 1 across `SpiFlashInit` in a stack slot instead of callee-saved r4; r0 = 1 for `SpiFlashSetSlotActive(1, 0)` in both |

## Verdict

**Outside the accepted categories.** Two lines are a register-allocation change: the boot-slot
value lives in r3 plus a stack slot instead of r4. It follows from the smaller prologue (no
callee-saved register pushed any more). Under the spec's rule this ends the exception until the
user decides. Semantics, as read: identical. Both versions load 0x4007F000, branch to the guard
when it is 1, call `SpiFlashInit`, and on success call `SpiFlashSetSlotActive(1, 0)` and then
`SpiFlashDeInit`. The spilled value is stored after the compare and reloaded before the call,
and nothing between them writes `[sp, #4]`.

## Decision

2026-12-01: the user accepted the register-allocation difference (r4 → r3 plus a stack spill)
as part of this transition. The rest of §6 still applies: RAM boot and stream no worse, the fast
writer proven on known-good bytes first, Gate B and `matches-elf`. The re-baseline from the Slot 0
boot ends the exception.
