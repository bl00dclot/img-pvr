/*
 * Copyright © 2024 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pco_debug.c
 *
 * \brief Debug-related functions.
 */

#include "pco.h"
#include "pco_internal.h"
#include "util/macros.h"
#include "util/u_call_once.h"
#include "util/u_debug.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const struct debug_named_value pco_debug_options[] = {
   { "val_skip", PCO_DEBUG_VAL_SKIP, "Skip IR validation." },
   { "reindex", PCO_DEBUG_REINDEX, "Reindex IR at the end of each pass." },
   { "no_pred_cf", PCO_DEBUG_NO_PRED_CF, "No predicated execution in CF." },
   { "alloc_extra_vtxins",
     PCO_DEBUG_ALLOC_EXTRA_VTXINS,
     "Allocates additional vertex input registers." },
   { "int_smp",
     PCO_DEBUG_INT_SMP,
     "Enable integer coordinate support for sampler instructions." },
   { "global_shmem",
     PCO_DEBUG_GLOBAL_SHMEM,
     "Force spill shared memory to global memory." },
   { "ra_force_spill",
     PCO_DEBUG_RA_FORCE_SPILL,
     "Force spilling of temps during register allocation." },
   { "ra_skip_opt",
     PCO_DEBUG_RA_SKIP_OPT,
     "Skip attempting to allocate temps with the optimal amount during RA." },
   { "no_dma_cache", PCO_DEBUG_NO_DMA_CACHE, "Disable DMA cache." },
   { "no_fence", PCO_DEBUG_NO_FENCE, "XCLIPSE: emit no ditr fence (experiment)." },
   { "fence1", PCO_DEBUG_FENCE1, "XCLIPSE: ditr fence as one plain br.next (experiment)." },
   { "no_coissue", PCO_DEBUG_NO_COISSUE, "XCLIPSE: do not pair independent main-ALU ops in one group (A/B)." },
   { "no_fwdfix", PCO_DEBUG_NO_FWDFIX, "XCLIPSE: one forward-propagation round only, as before (A/B)." },
   { "fuse_all", PCO_DEBUG_FUSE_ALL, "XCLIPSE: let any producer be fused into a pixel output write (test for the backend-destination legalisation, tools/vktest/test_smp_po0.sh)." },
   { "no_itrsmp", PCO_DEBUG_NO_ITRSMP, "XCLIPSE: no fused iterate-and-sample (itrsmp): ditr, fence and smp as before." },
   { "no_schedwdf", PCO_DEBUG_NO_SCHEDWDF, "XCLIPSE: itrsmp followed by a wdf group instead of its own sched = wdf." },
   { "no_imadd_addr", PCO_DEBUG_NO_IMADD_ADDR, "XCLIPSE: buffer read address as add64_32 (not one imadd64)." },
   { "no_vreg_coalesce", PCO_DEBUG_NO_VREG_COALESCE, "XCLIPSE: keep the copy into a phi register after its producer." },
   { "no_ubo_push", PCO_DEBUG_NO_UBO_PUSH, "XCLIPSE: no promotion of constant-offset UBO reads to shared registers (every read stays an ld)." },
   { "no_dynoff_skip", PCO_DEBUG_NO_DYNOFF_SKIP, "XCLIPSE: add the dynamic offset to every buffer read address, also for buffers that are not dynamic (A/B)." },
   { "no_ubranch", PCO_DEBUG_NO_UBRANCH, "XCLIPSE: predicate uniform ifs too (no real branch for uniform conditions)." },
   { "no_sharedsrc", PCO_DEBUG_NO_SHAREDSRC, "XCLIPSE: shared-register reads stay mbyp copies (no direct ALU sources, no flag test into p0) (A/B)." },
   { "no_scrtree", PCO_DEBUG_NO_SCRTREE, "XCLIPSE: small indirectly indexed temp arrays go to scratch memory, not to if/else trees (A/B)." },
   { "no_litshared", PCO_DEBUG_NO_LITSHARED, "XCLIPSE: float and integer literals stay `bbyp0bm_imm32` groups (no literal pool in shared registers) (A/B)." },
   { "no_fetchcoord", PCO_DEBUG_NO_FETCHCOORD, "XCLIPSE: texelFetch coordinates lowered as before (A/B)." },
   { "no_predcoal", PCO_DEBUG_NO_PREDCOAL, "XCLIPSE: keep the copy into a phi register after a predicated producer (A/B)." },
   { "no_ubrfast", PCO_DEBUG_NO_UBRFAST, "XCLIPSE: no skip branch over the predicated body of a uniform if (A/B)." },
   { "ra_calls_fail", PCO_DEBUG_RA_CALLS_FAIL, "XCLIPSE: pretend register allocation of a shader with subroutines needs a spill (tests the no-calls fallback)." },
   { "no_calls", PCO_DEBUG_NO_CALLS, "XCLIPSE: inline every function (no subroutine calls) (A/B)." },
   { "no_selbound", PCO_DEBUG_NO_SELBOUND, "XCLIPSE: if/else trees over indirectly indexed temp arrays cover every element, not only those the index can reach (A/B)." },
   { "no_lazytobj", PCO_DEBUG_NO_LAZYTOBJ, "XCLIPSE: driver flag, read with the PCO flags: insert the transparent object at a fragment-to-fragment barrier at once (A/B)." },
   { "no_ubrplain", PCO_DEBUG_NO_UBRPLAIN, "XCLIPSE: uniform ifs whose bodies cannot be predicated keep the cndst/br.allinst/cndend sequence (A/B)." },
   { "no_cscheck", PCO_DEBUG_NO_CSCHECK, "XCLIPSE: compute shaders keep the instance check (flat id < workgroup size) also when the workgroup size is a multiple of 32 (A/B)." },
   { "no_uloop", PCO_DEBUG_NO_ULOOP, "XCLIPSE: loops with only uniform break/continue keep the cndst/cndsm/cndend/cndlt execution mask sequence (A/B)." },
   { "no_divreg", PCO_DEBUG_NO_DIVREG, "XCLIPSE: out of SSA does not carry divergence into registers, so every value read from a register counts as uniform (the old, wrong behaviour; A/B only)." },
   { "no_ifcmp", PCO_DEBUG_NO_IFCMP, "XCLIPSE: an if on a single compare tests a boolean register (compare, then tstz of it) instead of the compare writing p0 (A/B)." },
   { "no_hoistimm", PCO_DEBUG_NO_HOISTIMM, "XCLIPSE: 32-bit literals (imm32 groups) stay inside the loop that uses them, reloaded every iteration (A/B)." },
   { "no_regcoal",
     PCO_DEBUG_NO_REGCOAL,
     "XCLIPSE: keep the redundant register loads (NIR coalescing) and the load copies the pre-RA containment rule removes (A/B)." },
   { "no_uub",
     PCO_DEBUG_NO_UUB,
     "XCLIPSE: no range-based simplification of compares and min/max (nir_opt_uub), so selects the bounds decide stay (A/B)." },
   DEBUG_NAMED_VALUE_END,
};

static const struct debug_named_value pco_debug_print_options[] = {
   { "vs", PCO_DEBUG_PRINT_VS, "Print the IR for vertex shaders." },
   { "fs", PCO_DEBUG_PRINT_FS, "Print the IR for fragment shaders." },
   { "cs", PCO_DEBUG_PRINT_CS, "Print the IR for compute shaders." },
   { "all", PCO_DEBUG_PRINT_ALL, "Print the IR for all shaders." },
   { "internal",
     PCO_DEBUG_PRINT_INTERNAL,
     "Print the IR for internal shader types." },
   { "passes", PCO_DEBUG_PRINT_PASSES, "Print the IR after each pass." },
   { "nir", PCO_DEBUG_PRINT_NIR, "Print the resulting NIR." },
   { "binary", PCO_DEBUG_PRINT_BINARY, "Print the resulting binary." },
   { "verbose", PCO_DEBUG_PRINT_VERBOSE, "Print verbose IR." },
   { "ra", PCO_DEBUG_PRINT_RA, "Print register alloc info." },
   { "stats", PCO_DEBUG_PRINT_STATS, "Print shader stats." },
   DEBUG_NAMED_VALUE_END,
};

DEBUG_GET_ONCE_FLAGS_OPTION(pco_debug, "PCO_DEBUG", pco_debug_options, 0U)
uint64_t pco_debug = 0U;

DEBUG_GET_ONCE_FLAGS_OPTION(pco_debug_print,
                            "PCO_DEBUG_PRINT",
                            pco_debug_print_options,
                            0U)
uint64_t pco_debug_print = 0U;

DEBUG_GET_ONCE_OPTION(pco_skip_passes, "PCO_SKIP_PASSES", "")
const char *pco_skip_passes = "";

DEBUG_GET_ONCE_OPTION(pco_color, "PCO_COLOR", NULL)
bool pco_color = false;

static void pco_debug_init_once(void)
{
   /* Get debug flags. */
   pco_debug = debug_get_option_pco_debug();
   pco_debug_print = debug_get_option_pco_debug_print();
   pco_skip_passes = debug_get_option_pco_skip_passes();

   /* Get/parse color option. */
   const char *color_opt = debug_get_option_pco_color();
   if (!color_opt || !strcmp(color_opt, "auto") || !strcmp(color_opt, "a"))
      pco_color = isatty(fileno(stdout));
   else if (!strcmp(color_opt, "on") || !strcmp(color_opt, "1"))
      pco_color = true;
   else if (!strcmp(color_opt, "off") || !strcmp(color_opt, "0"))
      pco_color = false;
}

void pco_debug_init(void)
{
   static util_once_flag flag = UTIL_ONCE_FLAG_INIT;
   util_call_once(&flag, pco_debug_init_once);
}
