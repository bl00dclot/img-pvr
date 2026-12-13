#!/usr/bin/env bash
# First-session outline for wip/ubrfast-20261213 (img-pvr: beatgl + int3 + ubrfast).
#
# OUTLINE ONLY. Written 2026-12-13 under the build ban; never built, never run, no step below has been executed.
# Every command and path is the one an earlier lane used (lanes/beatgl.md, lanes/int3.md, lanes/int3b.md,
# lanes/uloop.md, lanes/ubrest.md, lanes/frame5.md, lanes/c1.md in /root/dev/vulkan-redmi2). Numbers in comments
# are references from those lanes, not expected results of this branch.
#
# Order is deliberate: build and host corpus first, then correctness (dEQP, pixel sums), then HWR, then timing.
# Stop rules are stated per section; the first one that fires ends the session and the branch is not called clean.
set -euo pipefail

R=/root/dev/img-pvr                 # fork checkout
W=/root/dev/wt-ubrfast              # this branch
D=/data/local/tmp/lane-ubrfast      # device dir, created by adb shell (never by a root-side adb push into a missing dir)
L=/data/local/tmp/l7                # deqp-runner tree: deqp-vk, skips-dev.txt, baseline-fails.txt, vk-default/*.txt, all-cases.txt
G=/data/local/tmp/s0/b2             # gputrace.sh, trace-session.sh (older lane dir, still on the device)
S=${SERIAL:-IF756TSCHMCQOJYL}
OUT=$W/results/ubrfast-20261213     # host results; nothing here writes to git
CORPUS=$W/results/corpus-port       # does not exist on this host: the operator must produce DIR/corpus.txt
                                    # (same format as tools/pco-stats/corpus.txt) and DIR/spv/*.spv first;
                                    # -c names DIR, not a file, and run.sh copies DIR/spv/*.spv into the container
mkdir -p "$OUT"

# ---------------------------------------------------------------- 0. build (operator, not a subagent)
# tools/pco-stats runs on the host and is the first falsifier for "kill bits change nothing but their feature".
# img-pvr build, armv7 + DDK 1.13 (lanes/int3.md "ARM ddk113"):
#   cd $W && flock .locks/build env DDK=1.13 scripts/docker-build.sh ~/tools/android-ndk-r27c
#   md5sum build-armv7-ddk113/stripped/libvulkan_powervr.so     # record it
#   unzip -l dist/img-pvr-*-armv7-ddk113.zip                    # record it
#
# Host corpus. run.sh takes the out file as its positional argument; -c is an extra corpus DIRECTORY holding
# corpus.txt and spv/ (produced once from the private corpus; see tools/pco-stats/README.md).
# The identity check is against the BASE tree, not against this tree with the bits clear (the bits clear is the
# feature-on default and must differ where a feature fires):
#   git worktree add /var/tmp/wt-beatgl-base afa5ce4   (or any checkout of the beatgl tree; build it the same way)
#   cd /var/tmp/wt-beatgl-base && tools/pco-stats/run.sh -c "$CORPUS" "$OUT/corpus-port-base.txt"
#   cd $W && tools/pco-stats/run.sh -c "$CORPUS" "$OUT/corpus-port-bits-on.txt"     # default: features on
#   (one line) cd $W && PCO_DEBUG=no_selbound,no_lazytobj,no_ubrplain,no_ubrfast,no_cscheck,no_uloop,no_divreg,no_ifcmp,no_hoistimm,no_litshared tools/pco-stats/run.sh -c "$CORPUS" "$OUT/corpus-port-bits-off.txt"
# Compare on "name stage" (the first two fields), not on the whole file. run.sh always also runs the built-in
# tools/pco-stats/corpus.txt, and 10 of its lines (corpus.txt:31-41: stats/malu1, malu4, lp_cont, lp_nest, lp_div,
# lp_divbrk, lp_inif, lp_mem, lp_call, lp_while) carry -c; the base tool at afa5ce4 has no -c option (its option
# loop ends in `goto usage; return 1`, pco_stats.c:656-686 at afa5ce4), so run.sh prints FAIL for those and leaves
# them out of base.txt. Keep only lines whose name+stage exists in both files (this also drops FS-only lines,
# which 048dbaa's rev_link change touches only on this branch):
# (each awk below is one line: the pattern reads A for its keys, then prints B's lines whose key is in A)
#   awk 'NR==FNR { k[$1" "$2]; next } (($1" "$2) in k)' "$OUT/corpus-port-base.txt" "$OUT/corpus-port-bits-off.txt" | sort > "$OUT/bits-off.shared.txt"
#   awk 'NR==FNR { k[$1" "$2]; next } (($1" "$2) in k)' "$OUT/corpus-port-bits-off.txt" "$OUT/corpus-port-base.txt" | sort > "$OUT/base.shared.txt"
#   diff "$OUT/base.shared.txt" "$OUT/bits-off.shared.txt"   # STOP if not empty: a kill bit leaks.
#   awk 'NR==FNR { k[$1" "$2]; next } (($1" "$2) in k)' "$OUT/corpus-port-base.txt" "$OUT/corpus-port-bits-on.txt" | sort > "$OUT/bits-on.shared.txt"
#   diff "$OUT/base.shared.txt" "$OUT/bits-on.shared.txt"    # record of what the stack changes (expected non-empty).
# A difference on a shared line is only a kill-bit leak if that shader is reached by a kill-bitted feature:
# 075bbc2, 0b0f5c3, 5825228 and 4ad626c have no PCO_DEBUG use at all, so name them before blaming a bit.
# (PCO_DEBUG is forwarded into the run.sh container; -b selects the host build dir, default build-host.)
# Also record the static counts for the first-build table (igrps, temps, spills) and compare with int3's
# 33976 -> 33949 on 134 stages and ubrfast's +332 on the pre-int3 corpus (reference only).

# ---------------------------------------------------------------- 1. preflight
# Never install while the game runs (pidof empty), never uninstall (it deletes discs, settings, memory card).
[ -z "$(adb -s "$S" shell pidof local.shadowofrome || true)" ] || { echo "game running: stop"; exit 1; }
adb -s "$S" shell input keyevent KEYCODE_WAKEUP
adb -s "$S" shell dumpsys deviceidle | grep -i 'mState=' || true       # want idle/dozing before a timing session
hwr() { adb -s "$S" shell "su -c \"grep 'Number of HWR' /proc/pvr/debug_dump; grep 'HWR Event' /proc/pvr/status\""; }
hwr > "$OUT/hwr-start.txt" 2>&1 || true
# Reference baseline from lanes/beatgl.md session 18/21: TA 82/83, 3D 72485, CDM 3, events 72570/72571.
# Accept a start above it only with the user's word; a rise during the session is a stop (see below).
adb -s "$S" shell "su -c \"rm -rf $D; mkdir -p $D/drv $D/tr $D/out; chmod -R 777 $D\""
adb -s "$S" push "$W/build-armv7-ddk113/stripped/libvulkan_powervr.so" "$D/drv/libvulkan_powervr.so"
adb -s "$S" shell "su -c \"md5sum $D/drv/libvulkan_powervr.so\""    # must match step 0
# probe to build separately: scripts/build-native.sh in /root/dev/vulkan-redmi2, then push:
#   adb -s $S push /root/dev/vulkan-redmi2/results/<lane>/vkprobe-native $D/vkprobe-native

# ---------------------------------------------------------------- 2. dEQP: per-test old vs new
# deqp-runner, jobs 2, l7 baseline + skips, same caselists for the old driver (beatgl afa5ce4 build) and the new one.
# Any caselist name under $L/vk-default may differ between sessions: ls it first, else use --deqp-case filters.
deqp() {                                   # deqp <driver-dir> <tag> <runner args...>
  local drv=$1 tag=$2; shift 2
  adb -s "$S" shell "cd $L && PVR_DEBUG=nodrain LD_LIBRARY_PATH=$drv \
    deqp-runner --skips $L/skips-dev.txt --baseline $L/baseline-fails.txt --jobs 2 \
      --output $D/out/$tag.csv $*" > "$OUT/deqp-$tag.log" 2>&1
}
# Usage per group: deqp $D/drv loops-old "--caselist $L/vk-default/loops.txt"
#                  deqp $D/drv loops-new "--caselist $L/vk-default/loops.txt"
# A list that does not exist on the device is replaced by a filter, e.g. --deqp-case 'dEQP-VK.glsl.loops.*'.
# Groups, in this order (the first six are the compiler's own paths):
#   glsl.loops (full; the 14 ul_* corpus cases first)   ref 624 Pass
#   glsl.functions                                      ref 198
#   glsl.conditionals                                   ref 18
#   glsl.switch                                         ref 122
#   glsl.return / glsl.discard / fragment_operations    ref 38 / 25 / 151
#   glsl.indexing                                       ref 760
#   glsl.operator 1/3                                   ref 1210 Pass
#   glsl.builtin (full)                                 ref 2131 (37 Fail in both drivers, known baseline)
#   compute 1/10                                        ref 3527 (45 Pass, 3482 Skip); sizes 32..256 take no_cscheck, 1..31/48/100 do not
#   pipeline.*cache* (cold, warm, and a cache written by a no_litshared run)  ref 7187
#   draw 1/10 / renderpass 1/5 / renderpass2 1/5 / api 1/100 / synchronization 1/20
#                                                       ref 3045 / 3173 / - / 2997 / 3017
# PASS: 0 per-test status changes new vs old (cut -d, -f1,2 | sort | diff) and runner exit 0 against the baseline.
# STOP on any new Fail/Crash/Timeout, any device-lost, or any hang that costs a recovery.

# ---------------------------------------------------------------- 3. kill-bit attribution (only after step 2 is clean)
# new + no_ubrfast; new + the five uloop bits; new + the whole stack. Same subsets, same comparison.
#   PCO_DEBUG=no_ubrfast
#   PCO_DEBUG=no_cscheck,no_uloop,no_divreg,no_ifcmp,no_hoistimm
#   PCO_DEBUG=no_selbound,no_lazytobj,no_ubrplain,no_cscheck,no_uloop,no_divreg,no_ifcmp,no_hoistimm,no_litshared,no_ubrfast
# (PVR_DEBUG=nodrain is the tree's default; keep it out of PCO_DEBUG.)

# ---------------------------------------------------------------- 4. T5 pixel identity
# Device, as root, inside the phone lock, after `cd $G && ./trace-session.sh on`.
# One VK variant vs the old driver, same probe binary, same env, MESA_SHADER_CACHE_DIR per variant.
t5_sums() {                                # t5_sums <tag> <driver-dir>
  adb -s "$S" shell "cd $D && env LD_LIBRARY_PATH=$2 MESA_SHADER_CACHE_DIR=$D/cache-$1 \
    PROBE_PHASES=1 PROBE_T5_PIPE=1 PROBE_T5_SUMS=1 FR=10 PVR_DEBUG=nodrain \
    PROBE_T5_UPLOAD=host PROBE_T5_DEP=frag PROBE_T5_SPEC=1 PROBE_T5_VSFAM=1 PROBE_T5_FBSPREAD=3 \
    PROBE_T5_TRICS=5 PROBE_T5_VSMODE=1 PROBE_T5_EARLY=1 PROBE_T5_RAREA=1 PROBE_T5_COPY1=1 PROBE_T5_CCIA=1 \
    $G/gputrace.sh $D/tr/sums-$1.trace $D/vkprobe-native vk $2 5 40 1 > $D/out/sums-$1.txt 2>&1"
}
# Warm each cache first (FR=3). PASS: every PIXELS line in sums-old.txt equals sums-new.txt (diff empty), and the
# frame-run validation PIXELSMD5 equals the recorded a8a3c498 (validation core+sync, 2 benign messages).
# Orientation only (older drivers, same probe family): T5_F0 215432742, T5_G0 72092136, T5_W 279032679;
# T1 198639616, T2 282240902, T3 216989696, T4 33423360.
# STOP on any pixel difference: that is a correctness bug, not a timing question.

# ---------------------------------------------------------------- 5. HWR gate around the whole session
hwr > "$OUT/hwr-end.txt" 2>&1 || true
# diff the two files; ANY rise in TA / 3D / CDM / events -> stop, report which counter, pull
# /proc/pvr/debug_dump to $OUT/debug_dump.txt, and do not continue. Recovery counters are the device's only
# record that a shader path misbehaved without failing a test.

# ---------------------------------------------------------------- 6. timing at 680 MHz
# 5 interleaved repeats old/new, PROBE_T5_PIPE=1 (no SUMS), one frame run per repeat, order rotating.
t5_tim() {                                 # t5_tim <tag> <driver-dir>
  adb -s "$S" shell "cd $D && env LD_LIBRARY_PATH=$2 MESA_SHADER_CACHE_DIR=$D/cache-$1 \
    PROBE_PHASES=1 PROBE_T5_PIPE=1 PVR_DEBUG=nodrain \
    PROBE_T5_UPLOAD=host PROBE_T5_DEP=frag PROBE_T5_SPEC=1 PROBE_T5_VSFAM=1 PROBE_T5_FBSPREAD=3 \
    PROBE_T5_TRICS=5 PROBE_T5_VSMODE=1 PROBE_T5_EARLY=1 PROBE_T5_RAREA=1 PROBE_T5_COPY1=1 PROBE_T5_CCIA=1 \
    $G/gputrace.sh $D/tr/tim-$1.trace $D/vkprobe-native vk $2 5 40 1 > $D/out/tim-$1.txt 2>&1"
}
# ACCEPT a run only if the log has `T5CLK ... khz_before=680000 khz_after=680000`; retry up to 3, then drop it.
# A run at 400/500 MHz is void (fw time changes unit with the level: lanes/clock.md). Log thermal zone 0;
# >35 C or `BADCLK` -> void the run.
# Table: median [min-max] of T5 and T5_pipe ms/frame per tag; tools/gputrace/bench_table.py frag_times for the
# 3D job side, tools/stats/welch.py for the pair.
# PASS: new median not worse than old by >1 % with disjoint ranges, on both T5 and T5_pipe, and the same in a
# second session. Note the ranges seen for this base (compiler-only, lanes/beatgl.md session 6): old 138.22 /
# 113.11, beatgl 133.24 / 107.93; full beatgl probe configuration (session 18): 106.96 / 99.08 vs GL 113.11 / 99.42;
# T5_pipe in sessions 19/21: 96.47 / 96.50 vs GL 99.45 / 99.31. These are references, not predictions: int3 and
# ubrfast were not in that tree.
# STOP if T5 or T5_pipe is worse by >1 % in two repeats of one tag: report, do not tune in the same session.

# ---------------------------------------------------------------- 7. close
# adb -s "$S" shell "cd $G && ./trace-session.sh off"
# Record in the session note: driver md5, probe md5, kernel, HWR start/end, every rejected run and why, the
# kill-bit combinations run, and the dEQP CSVs. Anything not in that list was not measured.
