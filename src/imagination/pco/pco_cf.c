/*
 * Copyright © 2025 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pco_cf.c
 *
 * \brief PCO control-flow passes.
 */

#include "pco.h"
#include "pco_builder.h"
#include "util/bitscan.h"
#include "util/bitset.h"
#include "util/list.h"
#include "util/macros.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#include <assert.h>
#include <stdbool.h>

pco_ref pco_emc_ref(pco_func *func, pco_builder *b)
{
   if (pco_ref_is_null(func->emc) && func->type == PCO_FUNC_TYPE_CALLABLE) {
      /* XCLIPSE: a subroutine continues the caller's execution mask counter (passed in a register) instead
       * of starting a new one: lanes the caller masked off stay off. */
      func->emc = pco_ref_new_vreg(func);
      func->uses_emc = true;
      pco_block *first = pco_func_first_block(func);
      pco_instr *fp = pco_first_instr(first);
      if (fp && fp->op == PCO_OP_FPARAM) {
         fp->dest[1] = func->emc;
      } else {
         pco_builder fb = pco_builder_create(func, pco_cursor_before_block(first));
         pco_fparam(&fb, pco_ref_null(), func->emc);
      }
   }

   if (pco_ref_is_null(func->emc)) {
      /* Allocate and initialize the emc. */
      func->emc = pco_ref_new_vreg(func);

      pco_cndst(b,
                pco_ref_pred(PCO_PRED_PE),
                func->emc,
                pco_zero,
                pco_ref_imm8(1),
                .exec_cnd = PCO_EXEC_CND_EX_ZX,
                .cnd = PCO_CND_ALWAYS);
   }

   return func->emc;
}

static inline pco_block *cf_section_create(pco_func *func,
                                           pco_cf_node *parent_cf_node,
                                           struct list_head *cf_node_list,
                                           enum pco_cf_node_flag flag)
{
   assert(flag == PCO_CF_NODE_FLAG_PROLOGUE ||
          flag == PCO_CF_NODE_FLAG_INTERLOGUE ||
          flag == PCO_CF_NODE_FLAG_EPILOGUE);

   pco_block *block = pco_block_create(func);
   block->cf_node.parent = parent_cf_node;
   block->cf_node.flag = flag;
   list_addtail(&block->cf_node.link, cf_node_list);

   return block;
}

static inline bool body_has_non_preds(struct list_head *body)
{
   if (list_is_empty(body))
      return false;

   pco_block *block = pco_cf_node_as_block(pco_cf_node_head(body));
   pco_instr *last_instr = NULL;
   pco_foreach_instr_in_block (instr, block) {
      /* Make sure there are no instructions that read/write predicates. */
      pco_foreach_instr_src (psrc, instr) {
         if (pco_ref_is_pred(*psrc))
            return true;
      }

      pco_foreach_instr_dest (pdest, instr) {
         if (pco_ref_is_pred(*pdest))
            return true;
      }

      if (!pco_instr_has_exec_cnd(instr))
         return true;

      if (!pco_instr_has_default_exec(instr))
         return true;

      /* Vote is implemented using predicates and control flow. */
      if (instr->op == PCO_OP_VOTE)
         return true;

      last_instr = instr;
   }

   assert(last_instr);
   return last_instr->op == PCO_OP_BR;
}

static unsigned body_instr_count(struct list_head *body)
{
   unsigned n = 0;
   if (list_is_empty(body))
      return 0;

   pco_block *block = pco_cf_node_as_block(pco_cf_node_head(body));
   pco_foreach_instr_in_block (instr, block)
      n++;
   return n;
}

/* XCLIPSE: ubrest: a uniform if is if-converted whatever its body size and gets one predicated branch over the
 * then-body (tstz into p0, `if(p0) br target`), not the emc/pe cndst/br.allinst/cndend sequence. The bodies stay
 * predicated, so the branch is only a shortcut: correct whether or not the hardware takes it. The target is an empty
 * block after the then-body (the else body starts there, predicated on the opposite condition, or the if ends).
 * vkbench ubs1..8 (10 uniform ifs, N dependent fmads each, 680 MHz, 3D ms): branch / predicate-only = 0.42-0.61
 * with all flags off, 0.77-0.80 with every other flag on, 1.00-1.025 with all on (N=1..8); the old cndst branch was
 * 1.06-1.50x slower than predicate-only with all flags on. The vendor's own form (lanes/ubogap.md dumps) is a tst
 * into p0 plus one control group in front of predicated bodies. PCO_DEBUG=no_ubrfast restores the old rule below. */
static inline bool ubrfast(pco_if *pif)
{
   return pif->uniform_cond && !PCO_DEBUG(NO_UBRFAST) && !PCO_DEBUG(NO_PRED_CF) && !list_is_empty(&pif->then_body);
}

static inline bool can_pred_exec(pco_if *pif)
{
   if (PCO_DEBUG(NO_PRED_CF))
      return false;

   /* Skip if there is any nesting. */
   if (list_length(&pif->then_body) > 1 || list_length(&pif->else_body) > 1)
      return false;

   /* Skip if then/else blocks end with a branch, or contain non-predicatable
    * instructions.
    * Note: WDFs can't be predicated and won't be inserted until the scheduling
    * pass which comes after this one, but we don't have to worry about it as if
    * there are no outstanding data fences it'll simply NOP.
    */
   if (body_has_non_preds(&pif->then_body) ||
       body_has_non_preds(&pif->else_body))
      return false;

   /* XCLIPSE: a uniform condition keeps a real branch (cndst/br) when the bodies hold more than 7 instructions
    * (counted before the phi copies are merged, so a body of N ALU ops counts N+2). vkbench ubs1..8 (10 uniform ifs,
    * N dependent fmads each; flags all off / every other on / all on, 680 MHz, 3D ms): a taken branch costs about
    * 4 groups more than the predicated form (flag test, cndst, br, cndend), a skipped one costs a flat 1.075 ms.
    * Branch/predicate ratio at flags off / half / on: N=4 0.87/1.13/1.32, N=6 0.81/1.06/1.25, N=8 0.74/1.00/1.21:
    * predication is never worse than 1.35x, a branch up to 1.5x at N=1 and 1.3x at N=4; they cross at half the flags
    * on for N=8. Bodies of up to 5 ops therefore stay predicated (the old limit 5 branched N>=4, 31 % slower with all flags on
    * and only 13 % faster with all off). N=6 is a tie. The game corpus has no uniform body of 6-7 ops: bench-only.
    */
   if (ubrfast(pif))
      return true;

   if (pif->uniform_cond && !PCO_DEBUG(NO_UBRANCH) &&
       body_instr_count(&pif->then_body) + body_instr_count(&pif->else_body) >
          7)
      return false;

   return true;
}

static inline void set_body_exec_cnd(struct list_head *body,
                                     enum pco_exec_cnd exec_cnd)
{
   assert(!list_is_empty(body));

   pco_block *block = pco_cf_node_as_block(pco_cf_node_head(body));
   pco_foreach_instr_in_block (instr, block) {
      pco_instr_set_exec_cnd(instr, exec_cnd);
   }
}

/* XCLIPSE: p0 = (cond == 0), or nothing when a compare in front of the if has set p0 = cond already (pco_trans_nir). */
static inline void if_set_p0(pco_if *pif, pco_builder *b)
{
   if (pif->p0_cond)
      return;

   pco_tstz(b, pco_ref_null(), pco_ref_pred(PCO_PRED_P0), pif->cond, .tst_type_main = PCO_TST_TYPE_MAIN_U32);
}

static inline void
lower_if_pred_exec(pco_if *pif, pco_func *func, bool has_else, bool invert_cond)
{
   pco_block *prologue = cf_section_create(func,
                                           &pif->cf_node,
                                           &pif->prologue,
                                           PCO_CF_NODE_FLAG_PROLOGUE);

   /* Setup the prologue. */
   pco_builder b = pco_builder_create(func, pco_cursor_after_block(prologue));

   if_set_p0(pif, &b);
   invert_cond ^= pif->p0_cond;

   set_body_exec_cnd(&pif->then_body,
                     invert_cond ? PCO_EXEC_CND_E1_Z1 : PCO_EXEC_CND_E1_Z0);

   if (ubrfast(pif)) {
      /* Then-body skipped when p0 says the condition failed (p0 = cond is zero); the bodies stay predicated, so a
       * branch that is not taken for any reason only costs time. With an else body the target is an empty block
       * between the two bodies. */
      pco_block *target = cf_section_create(func, &pif->cf_node, has_else ? &pif->interlogue : &pif->epilogue,
                                            has_else ? PCO_CF_NODE_FLAG_INTERLOGUE : PCO_CF_NODE_FLAG_EPILOGUE);
      pco_br(&b, &target->cf_node,
             .exec_cnd = invert_cond ? PCO_EXEC_CND_E1_Z0 : PCO_EXEC_CND_E1_Z1,
             .branch_cnd = PCO_BRANCH_CND_EXEC_COND);
   }

   if (has_else) {
      set_body_exec_cnd(&pif->else_body,
                        invert_cond ? PCO_EXEC_CND_E1_Z0 : PCO_EXEC_CND_E1_Z1);
   }
}

/* XCLIPSE: t5fix: a uniform if whose bodies cannot be predicated (nested ifs, smp, ditr, wdf, discard, loads: the
 * can_pred_exec cases above) skips the emc/pe sequence (flag test, cndst, br.allinst, cndend: 4 groups when skipped,
 * lanes/gapscan.md) for `tstz p0; if(p0) br else-or-end`, bodies unpredicated; with an else body the then-body ends
 * in a plain br over it. Every active instance takes the same side, so the mask never has to change. Only when the
 * whole path to the if is plain too: not in a loop (break/continue count emc nestings), not in a subroutine (called
 * from masked code), no parent that masks instances; and no break/continue/call/vote/loop in the bodies.
 * PCO_DEBUG=no_ubrplain (bit 32) restores the cndst form. */
static bool plain_body_ok(struct list_head *body, bool allow_jump)
{
   list_for_each_entry (pco_cf_node, node, body, link) {
      switch (node->type) {
      case PCO_CF_NODE_TYPE_BLOCK: {
         pco_block *block = pco_cf_node_as_block(node);
         pco_foreach_instr_in_block (instr, block) {
            if (instr->op == PCO_OP_CALL || instr->op == PCO_OP_VOTE)
               return false;

            if (!allow_jump && (instr->op == PCO_OP_BREAK || instr->op == PCO_OP_CONTINUE))
               return false;
         }
         break;
      }

      case PCO_CF_NODE_TYPE_IF: {
         pco_if *pif = pco_cf_node_as_if(node);
         if (!plain_body_ok(&pif->then_body, allow_jump) || !plain_body_ok(&pif->else_body, allow_jump))
            return false;
         break;
      }

      default:
         return false;
      }
   }

   return true;
}

static inline bool can_plain(pco_if *pif, pco_func *func, struct util_dynarray *pif_stack,
                             struct util_dynarray *loop_stack)
{
   if (!pif->uniform_cond || PCO_DEBUG(NO_UBRPLAIN) || PCO_DEBUG(NO_PRED_CF) || PCO_DEBUG(NO_UBRANCH) ||
       func->type != PCO_FUNC_TYPE_ENTRYPOINT || list_is_empty(&pif->then_body))
      return false;

   /* XCLIPSE: uloop: loops that are plain themselves (pco_cf.c loop_can_plain) do not mask either, and
    * break/continue in them are branches. */
   bool in_plain_loop = false;
   for (unsigned i = 0; i < util_dynarray_num_elements(loop_stack, pco_loop *); i++) {
      if (!(*util_dynarray_element(loop_stack, pco_loop *, i))->plain)
         return false;
      in_plain_loop = true;
   }

   for (unsigned i = 0; i < util_dynarray_num_elements(pif_stack, pco_if *); i++) {
      pco_if *parent = *util_dynarray_element(pif_stack, pco_if *, i);
      if (!parent->plain)
         return false;
   }

   return plain_body_ok(&pif->then_body, in_plain_loop) && plain_body_ok(&pif->else_body, in_plain_loop);
}

/* XCLIPSE: uloop: does a break/continue of this loop sit in the body (not in a nested loop)? */
static bool body_has_jump(struct list_head *body)
{
   list_for_each_entry (pco_cf_node, node, body, link) {
      if (node->type == PCO_CF_NODE_TYPE_BLOCK) {
         pco_foreach_instr_in_block (instr, pco_cf_node_as_block(node)) {
            if (instr->op == PCO_OP_BREAK || instr->op == PCO_OP_CONTINUE)
               return true;
         }
      } else if (node->type == PCO_CF_NODE_TYPE_IF) {
         pco_if *pif = pco_cf_node_as_if(node);
         if (body_has_jump(&pif->then_body) || body_has_jump(&pif->else_body))
            return true;
      }
   }

   return false;
}

/* XCLIPSE: uloop: every if on the way to a break/continue must become a plain branch (uniform, bodies of blocks and ifs
 * only). \param needs_emc set when the body holds ifs/loops that may mask (they need an initialised emc before the loop). */
static bool loop_scan(struct list_head *body, bool *needs_emc)
{
   list_for_each_entry (pco_cf_node, node, body, link) {
      switch (node->type) {
      case PCO_CF_NODE_TYPE_BLOCK:
         pco_foreach_instr_in_block (instr, pco_cf_node_as_block(node)) {
            if (instr->op == PCO_OP_CALL || instr->op == PCO_OP_VOTE)
               return false;
         }
         break;

      case PCO_CF_NODE_TYPE_IF: {
         pco_if *pif = pco_cf_node_as_if(node);
         if (!loop_scan(&pif->then_body, needs_emc) || !loop_scan(&pif->else_body, needs_emc))
            return false;

         if (body_has_jump(&pif->then_body) || body_has_jump(&pif->else_body)) {
            if (!pif->uniform_cond || list_is_empty(&pif->then_body) || !plain_body_ok(&pif->then_body, true) ||
                !plain_body_ok(&pif->else_body, true))
               return false;
         } else {
            *needs_emc = true;
         }
         break;
      }

      case PCO_CF_NODE_TYPE_LOOP:
         *needs_emc = true;
         break;

      default:
         return false;
      }
   }

   return true;
}

/* XCLIPSE: uloop: a loop whose break/continue are all uniform (NIR divergence analysis) in an unmasked entrypoint
 * needs no execution mask bookkeeping: the back edge is a plain `br`, break/continue are plain `br`s, behind plain
 * ifs. Measured: the emc form is 13 of 15 groups per iteration in the compute alu micro (lanes/uloop.md).
 * PCO_DEBUG=no_uloop (bit 34) restores the cndst/cndsm/cndend/cndlt form. */
static bool loop_can_plain(pco_loop *loop, pco_func *func, struct util_dynarray *pif_stack,
                           struct util_dynarray *loop_stack, bool *needs_emc)
{
   if (!loop->uniform || PCO_DEBUG(NO_ULOOP) || PCO_DEBUG(NO_PRED_CF) || PCO_DEBUG(NO_UBRANCH) ||
       PCO_DEBUG(NO_UBRPLAIN) || func->type != PCO_FUNC_TYPE_ENTRYPOINT)
      return false;

   for (unsigned i = 0; i < util_dynarray_num_elements(pif_stack, pco_if *); i++) {
      if (!(*util_dynarray_element(pif_stack, pco_if *, i))->plain)
         return false;
   }

   for (unsigned i = 0; i < util_dynarray_num_elements(loop_stack, pco_loop *); i++) {
      if (!(*util_dynarray_element(loop_stack, pco_loop *, i))->plain)
         return false;
   }

   *needs_emc = false;
   return loop_scan(&loop->body, needs_emc);
}

static inline void lower_if_plain(pco_if *pif, pco_func *func, bool has_else, bool invert_cond)
{
   pco_block *prologue = cf_section_create(func, &pif->cf_node, &pif->prologue, PCO_CF_NODE_FLAG_PROLOGUE);
   pco_block *interlogue = has_else ? cf_section_create(func, &pif->cf_node, &pif->interlogue,
                                                        PCO_CF_NODE_FLAG_INTERLOGUE)
                                    : NULL;
   pco_block *epilogue = cf_section_create(func, &pif->cf_node, &pif->epilogue, PCO_CF_NODE_FLAG_EPILOGUE);

   pco_builder b = pco_builder_create(func, pco_cursor_after_block(prologue));

   /* p0 = cond is zero; the then-body is skipped when p0 says so (inverted for an else-only if). */
   if_set_p0(pif, &b);
   invert_cond ^= pif->p0_cond;
   pco_br(&b, has_else ? pco_cf_node_head(&pif->else_body) : &epilogue->cf_node,
          .exec_cnd = invert_cond ? PCO_EXEC_CND_E1_Z0 : PCO_EXEC_CND_E1_Z1,
          .branch_cnd = PCO_BRANCH_CND_EXEC_COND);

   if (has_else) {
      b.cursor = pco_cursor_after_block(interlogue);
      pco_br(&b, &epilogue->cf_node);
   }
}

static inline void
lower_if_cond_exec(pco_if *pif, pco_func *func, bool has_else, bool invert_cond)
{
   pco_block *prologue = cf_section_create(func,
                                           &pif->cf_node,
                                           &pif->prologue,
                                           PCO_CF_NODE_FLAG_PROLOGUE);

   pco_block *interlogue = has_else
                              ? cf_section_create(func,
                                                  &pif->cf_node,
                                                  &pif->interlogue,
                                                  PCO_CF_NODE_FLAG_INTERLOGUE)
                              : NULL;

   pco_block *epilogue = cf_section_create(func,
                                           &pif->cf_node,
                                           &pif->epilogue,
                                           PCO_CF_NODE_FLAG_EPILOGUE);

   /* Setup the prologue. */
   pco_builder b = pco_builder_create(func, pco_cursor_after_block(prologue));
   pco_ref emc = pco_emc_ref(func, &b);

   if_set_p0(pif, &b);
   invert_cond ^= pif->p0_cond;

   pco_cndst(&b,
             pco_ref_pred(PCO_PRED_PE),
             emc,
             emc,
             pco_ref_imm8(1),
             .exec_cnd = PCO_EXEC_CND_EX_ZX,
             .cnd = invert_cond ? PCO_CND_P0_TRUE : PCO_CND_P0_FALSE);

   pco_br(&b,
          has_else ? &interlogue->cf_node : &epilogue->cf_node,
          .branch_cnd = PCO_BRANCH_CND_ALLINST);

   /* Setup the interlogue (if needed). */
   if (has_else) {
      b.cursor = pco_cursor_after_block(interlogue);

      pco_cndef(&b,
                pco_ref_pred(PCO_PRED_PE),
                emc,
                emc,
                pco_ref_imm8(1),
                .exec_cnd = PCO_EXEC_CND_EX_ZX,
                .cnd = PCO_CND_ALWAYS);

      pco_br(&b, &epilogue->cf_node, .branch_cnd = PCO_BRANCH_CND_ALLINST);
   }

   /* Setup the epilogue. */
   b.cursor = pco_cursor_after_block(epilogue);

   pco_cndend(&b,
              pco_ref_pred(PCO_PRED_PE),
              emc,
              emc,
              pco_ref_imm8(1),
              .exec_cnd = PCO_EXEC_CND_EX_ZX);
}

static inline void lower_if(pco_if *pif, pco_func *func)
{
   assert(!pco_ref_is_null(pif->cond));
   assert(list_is_empty(&pif->prologue));
   assert(list_is_empty(&pif->interlogue));
   assert(list_is_empty(&pif->epilogue));

   bool has_then = !list_is_empty(&pif->then_body);
   bool has_else = !list_is_empty(&pif->else_body);
   assert(has_then || has_else);

   /* If we only have an else body, invert the condition and bodies. */
   bool invert_cond = false;
   if (!has_then && has_else) {
      struct list_head temp;
      memcpy(&temp, &pif->then_body, sizeof(pif->then_body));
      memcpy(&pif->then_body, &pif->else_body, sizeof(pif->else_body));
      memcpy(&pif->else_body, &pif->then_body, sizeof(pif->then_body));
      invert_cond = true;

      has_then = true;
      has_else = false;
   }

   assert(has_then);

   if (pif->pred_exec)
      lower_if_pred_exec(pif, func, has_else, invert_cond);
   else if (pif->plain)
      lower_if_plain(pif, func, has_else, invert_cond);
   else
      lower_if_cond_exec(pif, func, has_else, invert_cond);

   pif->cond = pco_ref_null();
}

static inline void lower_loop_plain(pco_loop *loop, pco_func *func, bool needs_emc)
{
   assert(list_is_empty(&loop->prologue));
   assert(list_is_empty(&loop->interlogue));
   assert(list_is_empty(&loop->epilogue));

   /* The mask counter of masking ifs inside the loop has to be set before the loop: its first use may be skipped. */
   if (needs_emc) {
      pco_block *prologue = cf_section_create(func, &loop->cf_node, &loop->prologue, PCO_CF_NODE_FLAG_PROLOGUE);
      pco_builder pb = pco_builder_create(func, pco_cursor_after_block(prologue));
      pco_emc_ref(func, &pb);
   }

   /* Back edge, then the landing block of break. */
   pco_block *epilogue = cf_section_create(func, &loop->cf_node, &loop->epilogue, PCO_CF_NODE_FLAG_EPILOGUE);
   cf_section_create(func, &loop->cf_node, &loop->epilogue, PCO_CF_NODE_FLAG_EPILOGUE);

   pco_builder b = pco_builder_create(func, pco_cursor_after_block(epilogue));
   pco_br(&b, pco_cf_node_head(&loop->body));
}

static inline void lower_loop(pco_loop *loop, pco_func *func)
{
   assert(list_is_empty(&loop->prologue));
   assert(list_is_empty(&loop->interlogue));
   assert(list_is_empty(&loop->epilogue));

   pco_block *prologue = cf_section_create(func,
                                           &loop->cf_node,
                                           &loop->prologue,
                                           PCO_CF_NODE_FLAG_PROLOGUE);

   pco_block *interlogue = cf_section_create(func,
                                             &loop->cf_node,
                                             &loop->interlogue,
                                             PCO_CF_NODE_FLAG_INTERLOGUE);

   pco_block *epilogue = cf_section_create(func,
                                           &loop->cf_node,
                                           &loop->epilogue,
                                           PCO_CF_NODE_FLAG_EPILOGUE);

   /* Setup the prologue. */
   pco_builder b = pco_builder_create(func, pco_cursor_after_block(prologue));
   pco_ref emc = pco_emc_ref(func, &b);

   pco_cndst(&b,
             pco_ref_pred(PCO_PRED_PE),
             emc,
             emc,
             pco_ref_imm8(2), /* TODO: make this a define */
             .exec_cnd = PCO_EXEC_CND_EX_ZX,
             .cnd = PCO_CND_ALWAYS);

   pco_br(&b, &epilogue->cf_node, .branch_cnd = PCO_BRANCH_CND_ALLINST);

   /* Setup the interlogue. */
   b.cursor = pco_cursor_after_block(interlogue);

   pco_cndend(&b,
              pco_ref_pred(PCO_PRED_PE),
              emc,
              emc,
              pco_ref_imm8(1), /* TODO: make this a define */
              .exec_cnd = PCO_EXEC_CND_EX_ZX);

   pco_cndst(&b,
             pco_ref_pred(PCO_PRED_PE),
             emc,
             emc,
             pco_ref_imm8(1), /* TODO: make this a define */
             .exec_cnd = PCO_EXEC_CND_EX_ZX,
             .cnd = PCO_CND_ALWAYS);

   /* Setup the epilogue. */
   b.cursor = pco_cursor_after_block(epilogue);

   pco_cndlt(&b,
             pco_ref_pred(PCO_PRED_PE),
             emc,
             pco_ref_pred(PCO_PRED_P0),
             emc,
             pco_ref_imm8(2), /* TODO: make this a define */
             .exec_cnd = PCO_EXEC_CND_EX_ZX,
             .cnd = PCO_CND_ALWAYS);

   pco_br(&b,
          pco_cf_node_head(&loop->body),
          .exec_cnd = PCO_EXEC_CND_E1_Z1,
          .branch_cnd = PCO_BRANCH_CND_EXEC_COND);
}

static inline void lower_break_continue(pco_instr *instr,
                                        pco_func *func,
                                        pco_if *pif,
                                        pco_loop *loop,
                                        unsigned loop_nestings,
                                        bool is_continue)
{
   pco_builder b = pco_builder_create(func, pco_cursor_before_instr(instr));

   if (loop->plain) {
      assert(pco_instr_get_exec_cnd(instr) == PCO_EXEC_CND_E1_ZX);
      pco_br(&b, is_continue ? pco_cf_node_head(&loop->body) : pco_cf_node_tail(&loop->epilogue));
      pco_instr_delete(instr);
      return;
   }

   pco_ref emc = pco_emc_ref(func, &b);
   enum pco_exec_cnd exec_cnd = pco_instr_get_exec_cnd(instr);

   pco_ref val = pco_ref_new_ssa32(func);
   pco_movi32(&b,
              val,
              pco_ref_imm32(loop_nestings + (is_continue ? 1 : 2)),
              .exec_cnd = exec_cnd);

   enum pco_cnd cnd;
   switch (exec_cnd) {
   case PCO_CC_E1_ZX:
      assert(!pif || !pif->pred_exec);
      cnd = PCO_CND_ALWAYS;
      break;

   case PCO_CC_E1_Z1:
      assert(!pif || pif->pred_exec);
      cnd = PCO_CND_P0_TRUE;
      break;

   case PCO_CC_E1_Z0:
      assert(!pif || pif->pred_exec);
      cnd = PCO_CND_P0_FALSE;
      break;

   default:
      UNREACHABLE("");
   }

   pco_cndsm(&b,
             pco_ref_pred(PCO_PRED_PE),
             emc,
             emc,
             val,
             .exec_cnd = PCO_EXEC_CND_EX_ZX,
             .cnd = cnd);

   pco_instr_delete(instr);
}

static inline bool pco_lower_cf(pco_func *func)
{
   bool progress = false;

   void *mem_ctx = ralloc_context(NULL);
   unsigned loop_nestings = 0;
   struct util_dynarray loop_nestings_stack;
   struct util_dynarray pif_stack;
   struct util_dynarray loop_stack;

   util_dynarray_init(&loop_nestings_stack, mem_ctx);
   util_dynarray_init(&pif_stack, mem_ctx);
   util_dynarray_init(&loop_stack, mem_ctx);

   pco_foreach_cf_node_in_func_structured (cf_node, cf_node_completed, func) {
      /* Handle the end of an if/loop. */
      if (cf_node_completed) {
         switch (cf_node_completed->type) {
         case PCO_CF_NODE_TYPE_IF: {
            pco_if *pif = pco_cf_node_as_if(cf_node_completed);

            ASSERTED pco_if *last_pif = util_dynarray_pop(&pif_stack, pco_if *);
            assert(pif == last_pif);

            if (!pif->pred_exec && !pif->plain)
               --loop_nestings;

            break;
         }

         case PCO_CF_NODE_TYPE_LOOP: {
            ASSERTED pco_loop *loop = pco_cf_node_as_loop(cf_node_completed);
            ASSERTED pco_loop *last_loop =
               util_dynarray_pop(&loop_stack, pco_loop *);
            assert(loop == last_loop);

            assert(loop_nestings == 0);
            loop_nestings = util_dynarray_pop(&loop_nestings_stack, unsigned);
            break;
         }

         default:
            break;
         }
      }

      /* Handle the start of an if/loop, or lower break/continue for blocks. */
      switch (cf_node->type) {
      case PCO_CF_NODE_TYPE_IF: {
         pco_if *pif = pco_cf_node_as_if(cf_node);
         /* XCLIPSE: uloop: break/continue of a plain loop are branches, so their ifs cannot be predicated. */
         pco_loop *top_loop = util_dynarray_num_elements(&loop_stack, pco_loop *)
                                 ? util_dynarray_top(&loop_stack, pco_loop *)
                                 : NULL;
         bool jump_if = top_loop && top_loop->plain &&
                        (body_has_jump(&pif->then_body) || body_has_jump(&pif->else_body));
         pif->pred_exec = !jump_if && can_pred_exec(pif);
         pif->plain = !pif->pred_exec && can_plain(pif, func, &pif_stack, &loop_stack);
         util_dynarray_append(&pif_stack, pif);

         if (!pif->pred_exec && !pif->plain)
            ++loop_nestings;

         assert(!jump_if || pif->plain);
         lower_if(pif, func);
         progress = true;

         break;
      }

      case PCO_CF_NODE_TYPE_LOOP: {
         util_dynarray_append(&loop_nestings_stack, loop_nestings);
         loop_nestings = 0;

         pco_loop *loop = pco_cf_node_as_loop(cf_node);

         bool needs_emc = false;
         loop->plain = loop_can_plain(loop, func, &pif_stack, &loop_stack, &needs_emc);
         util_dynarray_append(&loop_stack, loop);

         if (loop->plain)
            lower_loop_plain(loop, func, needs_emc);
         else
            lower_loop(loop, func);
         progress = true;

         break;
      }

      case PCO_CF_NODE_TYPE_BLOCK: {
         pco_block *block = pco_cf_node_as_block(cf_node);
         pco_foreach_instr_in_block_safe (instr, block) {
            if (instr->op == PCO_OP_CALL) {
               pco_func *callee = pco_cf_node_as_func(instr->target_cf_node);
               if (callee->uses_emc) {
                  if (func->type == PCO_FUNC_TYPE_CALLABLE) {
                     pco_builder cb = pco_builder_create(func, pco_cursor_before_instr(instr));
                     instr->src[1] = pco_emc_ref(func, &cb);
                  } else {
                     instr->src[1] = pco_ref_is_null(func->emc) ? pco_zero : func->emc;
                  }
               }
               continue;
            }

            if (instr->op != PCO_OP_BREAK && instr->op != PCO_OP_CONTINUE)
               continue;

            /* This has to be the last instruction in the block. */
            assert(instr == pco_last_instr(block));

            pco_if *current_pif = NULL;
            if (instr->parent_block->cf_node.parent->type ==
                PCO_CF_NODE_TYPE_IF) {
               current_pif = util_dynarray_top(&pif_stack, pco_if *);
               assert(current_pif ==
                      pco_cf_node_as_if(instr->parent_block->cf_node.parent));
            }

            pco_loop *current_loop = util_dynarray_top(&loop_stack, pco_loop *);

            lower_break_continue(instr,
                                 func,
                                 current_pif,
                                 current_loop,
                                 loop_nestings,
                                 instr->op == PCO_OP_CONTINUE);

            progress = true;
         }

         break;
      }

      default:
         break;
      }
   }

   assert(!util_dynarray_num_elements(&loop_stack, pco_loop *));
   assert(!util_dynarray_num_elements(&pif_stack, pco_if *));
   assert(!util_dynarray_num_elements(&loop_nestings_stack, unsigned));
   assert(loop_nestings == 0);

   ralloc_free(mem_ctx);

   return progress;
}

/**
 * \brief Control-flow pass.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
static bool cf_func(pco_func *func, unsigned depth)
{
   assert(depth < 64);
   if (func->cf_done)
      return false;
   func->cf_done = true;

   /* XCLIPSE: callees first, a caller needs to know whether a callee takes the emc. */
   pco_foreach_instr_in_func (instr, func) {
      if (instr->op == PCO_OP_CALL)
         cf_func(pco_cf_node_as_func(instr->target_cf_node), depth + 1);
   }

   return pco_lower_cf(func);
}

bool pco_cf(pco_shader *shader)
{
   bool progress = false;

   pco_foreach_func_in_shader (func, shader) {
      progress |= cf_func(func, 0);
   }

   return progress;
}
