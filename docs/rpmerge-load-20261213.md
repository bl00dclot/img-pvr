# rpmerge and LOAD colour passes (2026-12-13)

Package D5. **Nothing here was built or run**: the build ban is in force (no meson, no compilers, no
dEQP, no phone). Everything below is read from the `rp2` tree and its history, with file:line.

## The question

`pvr_rpm_pass_ok` opens with a guard that refuses any pass whose first subpass has a load-op program
(`src/imagination/vulkan/pvr_arch_cmd_buffer.c:2994-2997`, `lane/rp2`). If that guard is intentional,
rpmerge can never help this renderer, because every pass the frame records has a colour `LOAD`
(`docs/api/VK-FRAME.md`: all attachments `LOAD`/`STORE`), and the guard rejects exactly those. If it is
an over-broad version of "no CLEAR", a colour `LOAD` pair can merge and the rpmerge lever is real.

## What the code does

The guard:

```c
   if (subpass->input_count ||
       subpass->depth_stencil_resolve_attachment != VK_ATTACHMENT_UNUSED ||
       hw_render->depth_resolve_mode || hw_render->stencil_resolve_mode ||
       hw_render->sample_count != 1 ||
       pvr_arch_get_hw_subpass(pass, 0)->load_op) {
      return false;
   }
```

- `pvr_arch_get_hw_subpass(pass, 0)->load_op` is the first subpass's load-op program, set by
  `pvr_subpass_load_op_init` when `pvr_is_load_op_needed` is true (`pvr_arch_pass.c:425-449`,
  `pvr_arch_pass.c:607-613`).
- `pvr_is_load_op_needed` is true when the depth initop is `LOAD`/`CLEAR` with `z_replicate != -1`, or
  when any colour initop is `LOAD`/`CLEAR`.
- For a colour-only pass with a `LOAD` colour attachment, the first-use branch copies the attachment's
  `LOAD` into `color_initops` (`pvr_arch_hw_pass.c:2125-2136`), so the guard fires.

Consequences:

1. Every colour `LOAD` pass is refused, whatever the rest of its state.
2. `DONT_CARE` colour passes without a depth load-op program pass the guard; that is the only mergeable
   shape today (the probe's `R02a`).
3. `CLEAR` is refused here and again by the per-attachment loop below.

## What the same function says later

The per-attachment loop (`pvr_arch_cmd_buffer.c:3013-3029`, `lane/rp2`) admits, for non-depth aspects:

```c
         if ((a->load_op != VK_ATTACHMENT_LOAD_OP_LOAD &&
              a->load_op != VK_ATTACHMENT_LOAD_OP_DONT_CARE) ||
             !pvr_rpm_store_op_ok(a->store_op)) {
            return false;
         }
```

i.e. `LOAD` and `DONT_CARE` are allowed, `CLEAR` is not. The function's own comment says the same
(`:2949-2954`): "Load ops LOAD (always for depth and stencil) or DONT_CARE for colour … never CLEAR".

## History

`git log -L 2994,2997` on `lane/rp2` gives one commit: `46ac2c1` "pvr: PVR_DEBUG=rpmerge runs
consecutive render passes of one pass object as one render job" (2026-11-20), the original rpmerge
implementation. The guard has never been changed since; the later per-attachment loop and the comment
are from the same commit. So there is no history of a bug that motivated the early check: it is the
author's first-draft conservatism, and the comment describes a narrower rule than the code implements.

## Semantics: would a colour LOAD merge be correct?

The merged job keeps the first pass's job and drops the second pass's prologue; the second pass then
finds the first pass's result on the tile, which is exactly what its `LOAD` would have read from memory
if the first pass had stored. For a `LOAD` pair the load-op program therefore only has to run once, at
job start, which is what a merged job does. The one thing a merge must never do is run a `CLEAR` in the
middle of a job, and that is already refused twice.

That argument is why the guard reads as over-broad. It is not a proof: the load-op program's commands
are emitted into the PPP stream, and whether the splice in `pvr_rpm_end` removes the second pass's load
program cleanly is exactly what cannot be established by reading.

## Decision

**(c) cannot be settled by reading**, with the evidence weighted toward (a) over-conservative guard.
The deciding experiment is the probe's `R01b_load_pair`, which is already a `LOAD` pair of one pass
object and framebuffer:

- On `lane/rp2` unmodified: merge arm shows 2 TA3D kicks per frame (the guard refuses) and the pixels
  equal the norpmerge arm. That is the control, and it is the expected result today.
- With the guard relaxed for colour-only `LOAD` passes behind a new kill bit (sketch below): merge arm
  shows 1 kick per frame, pixels byte-identical to the control, HWR flat, dEQP `renderpass` unchanged.
- Any pixel difference, HWR event, or dEQP change rejects the relaxation.

## Patch sketch (not applied)

Behind a new `PVR_DEBUG` bit (default off, so today's behaviour is unchanged), replace the load-op term
with a `CLEAR`-only test and let the later per-attachment loop decide the rest:

```c
   bool has_clear = false;
   for (uint32_t i = 0; i < pass->attachment_count; i++)
      has_clear |= pass->attachments[i].load_op == VK_ATTACHMENT_LOAD_OP_CLEAR;
   if (subpass->input_count || ... || has_clear)
      return false;
```

It is not written into the tree because it cannot be compiled here and because a wrong relaxation is a
pixel-corruption bug, not a performance regression.

## What the app plan does meanwhile

Treat the per-pass rpmerge figure (0.23-0.25 ms down to 0.085-0.09 ms, `master:lanes/perjob.md:54-56`,
`master:lanes/rpass.md:25,122`) as **unavailable for LOAD passes** until the experiment above passes.
The app lever that does not depend on it is fewer passes (the render-area and break-rule work in
`reports/PowerVR fork optimization gaps.md` steps 0-3). If the relaxation is rejected, rpmerge stays a
`DONT_CARE`-only optimisation and the port's passes keep their per-job cost.

## Gates

- dEQP `renderpass` group 0 changed against the rp2 baseline (11,325 pass / 4,540 skip / 0 fail),
  validation core+sync clean, HWR start = end, T5CLK 680/680, and the probe's `R01b` merge arm 1 kick with
  byte-identical pixels. Two sessions for any claim.
- Stop on the first pixel difference or HWR event; keep the kill bit off.

## Update 2026-12-14: the probe ran on the driver-next build

The probe (`wip/rpmerge-probe-20261213`, T5 disabled) ran against a build of this branch (`561e878`) on the A2 at
680 MHz. Result: **`R01b_load_pair` and `R03_chain4` merged** (1 TA3D kick per frame in the merge arm; 2 and 4
with `PVR_DEBUG=norpmerge`), `R02a` merged as expected, and the pixels of all 15 printed tests were identical
between the arms; RPCLK 680000 -> 680000 both arms, HWR flat, 0 foreign GPU jobs. Validation is blocked (no
validation layer on that host), so it is not part of this evidence.

This settles the driver question for the **product line**: `wip/driver-next-20261213` carries the rpmerge that
came through `int3`/`lane/rpass` (`4f038ed`, `50dd642`, `7053bd9`) and does **not** contain the early
`load_op` guard at all (`pvr_rpm_pass_ok` is absent from that tree). So on the shipping driver a colour `LOAD`
pair merges, pixel-identically in these five cases, and the concern above is specific to **`lane/rp2`**, the
measurement epoch, where the guard exists.

Still open: whether rp2's guard was added later as a fix for a real defect (then the product line is missing
it and the G3 pixel identity is evidence for five cases, not proof of safety), or is first-draft
conservatism (then rp2's numbers understate rpmerge). That needs rp2's own history and a pixel-identity gate
on rp2; it does not block using rpmerge on the product line.

## Update 2026-12-14 (second): the contradiction the G3 run leaves

G3 merged the LOAD pairs on the driver-next build, but the guard **is** in that tree too (`pvr_rpm_pass_ok`,
`pvr_arch_cmd_buffer.c:2968`, from `4f038ed`, the same-day twin of rp2's `46ac2c1`). Static reading says
`pvr_is_load_op_needed` is true for a colour `LOAD` (`pvr_arch_pass.c:426-449`), so the guard should have
refused the merge. One of the following is therefore true, and the device log decides which:

- the probe's `RPMJOBS` attribution counts kicks per window wrongly (the merge may not have happened);
- `hw_subpass->load_op` is NULL on that pass for a reason not visible by reading (`pvr_hw_render_load_ops_setup`
  may not run where assumed);
- the guard is bypassed on the merge path (the chain opens on the first pass, and `pvr_rpm_end` splices on
  `prev->gfx.rpm.open` without re-checking `pass_ok` for the second pass).

Instrumentation added: with `PVR_DEBUG=rpmerge`, every render pass logs one line
`rpmerge: pass <ptr> load_op <ptr> open <0|1>` (the commit after this one). The next run of `R01b` resolves it:
`load_op` non-NULL with `open 1` means the guard is bypassed; `open 0` with a ledger of 1 means the kick counter
is wrong; `load_op` NULL means the load-op setup did not run.

The pixel identity from G3 stands whatever the answer (15/15), but a merge that happens behind the guard's back
would be a driver bug to fix, not a lever to use.

## Result 2026-12-16: load_op is NULL, the guard does not block

R01b with PVR_DEBUG=rpmerge on 0a7ee65 at 680 MHz: **997 `rpmerge:` lines, every one
`load_op 0x0`** (the guard's pointer is NULL for every rendered pass). `open` is 1 for the merging
passes and 0 for others; RPMJOBS reports `per_frame=1.000` for R01b (two passes merged into one
kick). So `pvr_subpass_load_op_setup` is not producing a load-op program for these colour-`LOAD`
passes on this tree; the early guard never sees one, and the LOAD pairs merge as in the earlier G3
run. HWR 0 -> 0.

Consequence: rpmerge is usable for the app's LOAD passes on the driver-next line. The pixel identity
was shown on R01b; the full probe verdict still waits on the remaining gates (validation layer
missing on decryptor). Next: include rpmerge in the v800 replay A/B.
