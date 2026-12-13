#!/usr/bin/env bash
# First-session outline for wip/moves-20261213 (img-pvr: driver-next + register coalescing + nir_opt_uub).
#
# OUTLINE ONLY. Written 2026-12-13 under the build ban; never built, never run, no step below has been
# executed and no number in a comment is a result of this branch. Paths and commands are the ones the
# earlier lanes used (docs/ubrfast-20261213-first-session.sh, lanes/*.md in /root/dev/vulkan-redmi2).
#
# Order: build, host corpus (this is the stop rule), sanitizer, kill-bit identity, dEQP, pixels, phone.
# The first section whose stop rule fires ends the session: revert the commit, do not "fix forward".
set -euo pipefail

W=/root/dev/wt-moves                      # this branch
BASE=/var/tmp/wt-moves-base               # base tree: wip/driver-next-20261213 d00e1e0
OUT=$W/results/moves-20261213             # host results; nothing here writes to git
CORPUS=$W/results/corpus-port             # operator-built: DIR/corpus.txt + DIR/spv/*.spv (tools/pco-stats/README.md)
S=${SERIAL:-IF756TSCHMCQOJYL}
L=/data/local/tmp/l7                      # deqp-runner tree on the device
mkdir -p "$OUT"

# ---------------------------------------------------------------- 0. build (operator, not a subagent)
#   cd $BASE && flock .locks/build env DDK=1.13 scripts/docker-build.sh ~/tools/android-ndk-r27c
#   cd $W    && flock .locks/build env DDK=1.13 scripts/docker-build.sh ~/tools/android-ndk-r27c
#   md5sum build-armv7-ddk113/stripped/libvulkan_powervr.so     # record both
# meson will fail here on a missing source file if the new pco_nir_regs.c is not in
# src/imagination/pco/meson.build; check that first if the link fails.

# ---------------------------------------------------------------- 1. host corpus: the stop rule
#   cd $BASE && tools/pco-stats/run.sh -c "$CORPUS" "$OUT/corpus-base.txt"
#   cd $W    && tools/pco-stats/run.sh -c "$CORPUS" "$OUT/corpus-moves.txt"
#   cd $W    && tools/pco-stats/compare.py "$OUT/corpus-base.txt" "$OUT/corpus-moves.txt" -s igrps,temps,spills,code_size
#   cd $W    && tools/pco-stats/check-moves.py "$OUT/corpus-base.txt" "$OUT/corpus-moves.txt" | tee "$OUT/stop-rule.txt"
# STOP if check-moves.py exits non-zero: igrps not down, temps up >2 on a shader, any spill, or
# code_size up on a shader whose igrps did not fall. Fill docs/moves-20261213.md section 5 from
# compare.py's line for the lean FS, lean-blend FS, edge detect and std FS (they are in the private
# corpus, not in tools/pco-stats/corpus.txt).
# Then per feature, to see which one is doing the work:
#   PCO_DEBUG=no_regcoal tools/pco-stats/run.sh -c "$CORPUS" "$OUT/corpus-no-regcoal.txt"
#   PCO_DEBUG=no_uub     tools/pco-stats/run.sh -c "$CORPUS" "$OUT/corpus-no-uub.txt"
#   PCO_DEBUG=no_regcoal,no_uub tools/pco-stats/run.sh -c "$CORPUS" "$OUT/corpus-bits.txt"
# STOP if either single bit reproduces the base file exactly: that feature does nothing and should
# be dropped from the branch rather than carried.

# ---------------------------------------------------------------- 2. kill-bit identity
#   tools/pco-stats/check-moves.py -i "$OUT/corpus-base.txt" "$OUT/corpus-bits.txt"
# STOP if it reports a difference: a bit does not restore the old code.

# ---------------------------------------------------------------- 3. sanitizer + NIR validation
#   cd $W && flock .locks/build scripts/docker-build.sh --debug        (ASan+UBSan, asserts)
#   IMAGE=img-pvr-build:trixie-san NIR_DEBUG=validate_ssa tools/pco-stats/run.sh -b build-dbg -c "$CORPUS" "$OUT/san.txt"
# Accept: 0 FAIL, no ASan, no assert, output equal to the release run, only the known
# "applying zero offset to null pointer" UBSan class (docs/moves-20261213.md section 6).

# ---------------------------------------------------------------- 4. dEQP (per-test, 0 changed)
#   adb -s "$S" shell pidof local.shadowofrome     # must be empty: never install over a live session
#   (install the armv7-ddk113 zip, then:)
#   deqp-runner --deqp $L/deqp-vk --skips $L/skips-dev.txt --baseline $L/baseline-fails.txt \
#     --output $L/moves --caselist $L/glsl.conditionals.txt
# Repeat for glsl.loops, glsl.functions, glsl.builtin, draw (1/10), renderpass (1/5), compute,
# operator (1/3), ubo. STOP on any changed test: the two known failure modes of this family
# (a load folded across a write, a condition rewritten into a branch operand) are exactly what
# these catch; group counters cannot.

# ---------------------------------------------------------------- 5. pixels, then the phone
#   the four-frame image gate and the vkbench sums must be identical to the base build;
#   then one session at 680 MHz, median of 3x200 frames, A/B, p95 no worse, and a second session
#   before any claim (plan section 6, G2/G3). Anything measured at 400/500 MHz is void.
echo "outline only: nothing above has been run" >&2
