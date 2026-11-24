/*
 * Copyright © 2024 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pco_opt.c
 *
 * \brief PCO optimization passes.
 */

#include "pco.h"
#include "pco_builder.h"
#include "pco_internal.h"
#include "util/bitscan.h"
#include "util/bitset.h"
#include "util/macros.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#include <assert.h>
#include <stdbool.h>

/** Source use. */
struct pco_use {
   pco_instr *instr;
   pco_ref *psrc;
};

/** Shared optimization context. */
struct pco_opt_ctx {
   void *mem_ctx;
   struct util_dynarray mods;
};

/**
 * \brief Prepares modifiers and their users for propagation.
 *
 * Instructions with commutative sources may use a modifier in the source which
 * can't have said modifier applied to it, e.g. fadd can have {abs,neg,flr} set
 * in src0, but src1 only supports abs.
 *
 * \param[in,out] shader PCO shader.
 * \param[in,out] ctx Shared optimization context.
 * \return True if any instructions were modified.
 */
static inline bool pco_opt_prep_mods(pco_shader *shader,
                                     struct pco_opt_ctx *ctx)
{
   bool progress = false;

   util_dynarray_init(&ctx->mods, ctx->mem_ctx);

   /* TODO: support for more modifiers/ops. */
   /* TODO: support cases where > 1 modifier can be applied (e.g. .abs.neg),
    * and where modifiers might need to be applied on more than one source.
    */
   pco_foreach_func_in_shader (func, shader) {
      pco_foreach_instr_in_func_safe (mod, func) {
         if (mod->op != PCO_OP_FNEG && mod->op != PCO_OP_FABS &&
             mod->op != PCO_OP_FFLR)
            continue;

         pco_foreach_instr_in_func_from (instr, mod) {
            if (instr->op != PCO_OP_FADD && instr->op != PCO_OP_FMUL)
               continue;

            pco_ref *match_src = NULL;
            pco_ref *other_src = NULL;
            pco_foreach_instr_src (psrc, instr) {
               if (!pco_ref_is_ssa(*psrc) || psrc->val != mod->dest[0].val)
                  other_src = psrc;
               else
                  match_src = psrc;
            }

            /* Instruction doesn't use the mod. */
            if (!match_src)
               continue;

            /* Mod used in *both* sources; swapping would do nothing. */
            if (!other_src)
               continue;

            unsigned match_src_index = match_src - instr->src;
            unsigned other_src_index = other_src - instr->src;

            bool match_has_mod = false;
            bool other_has_mod = false;

            switch (mod->op) {
            case PCO_OP_FNEG:
               match_has_mod = pco_instr_src_has_neg(instr, match_src_index);
               other_has_mod = pco_instr_src_has_neg(instr, other_src_index);
               break;

            case PCO_OP_FABS:
               match_has_mod = pco_instr_src_has_abs(instr, match_src_index);
               other_has_mod = pco_instr_src_has_abs(instr, other_src_index);
               break;

            case PCO_OP_FFLR:
               match_has_mod = pco_instr_src_has_flr(instr, match_src_index);
               other_has_mod = pco_instr_src_has_flr(instr, other_src_index);
               break;

            default:
               UNREACHABLE("");
            }

            /* Source can already have the mod set. */
            if (match_has_mod)
               continue;

            /* Other source can't have the mod set either. */
            if (!other_has_mod)
               continue;

            /* Swap the sources. */
            pco_ref tmp = *match_src;
            *match_src = *other_src;
            *other_src = tmp;

            progress = true;
         }

         /* Rewrite the mod op to a mov. */
         pco_ref src = mod->src[0];
         switch (mod->op) {
         case PCO_OP_FNEG:
            src = pco_ref_neg(src);
            break;

         case PCO_OP_FABS:
            src = pco_ref_abs(src);
            break;

         case PCO_OP_FFLR:
            src = pco_ref_flr(src);
            break;

         default:
            UNREACHABLE("");
         }

         pco_builder b = pco_builder_create(func, pco_cursor_before_instr(mod));
         pco_instr *mov = pco_mov(&b, mod->dest[0], src);
         util_dynarray_append(&ctx->mods, mov);
         pco_instr_delete(mod);

         progress = true;
      }
   }

   return progress;
}

/**
 * \brief Lowers modifiers to hardware instructions.
 *
 * \param[in,out] shader PCO shader.
 * \param[in,out] ctx Shared optimization context.
 * \return True if any instructions were modified.
 */
static inline bool pco_opt_lower_mods(pco_shader *shader,
                                      struct pco_opt_ctx *ctx)
{
   bool progress = false;

   util_dynarray_foreach (&ctx->mods, pco_instr *, pmod) {
      pco_instr *mod = *pmod;

      pco_builder b =
         pco_builder_create(mod->parent_func, pco_cursor_before_instr(mod));

      /* XCLIPSE: floor(special register), what texelFetch of gl_FragCoord compiles to (x_p, y_p): a special register
       * cannot be read through fadd's S0 (ref_src_map_valid: S1, S2, S4 only), so the fadd.flr cost a `movs1` copy
       * group per axis; fmad's third source is S2 and has the flr modifier: 0 * 0 + floor(sr) is one group
       * (alu/probe t6fp, lanes/alufloor.md). */
      if (mod->src[0].flr && !PCO_DEBUG(NO_FETCHCOORD) && pco_ref_is_reg(mod->src[0]) &&
          pco_ref_get_reg_class(mod->src[0]) == PCO_REG_CLASS_SPEC && !mod->src[0].abs && !mod->src[0].neg)
         pco_fmad(&b, mod->dest[0], pco_zero, pco_zero, mod->src[0]);
      else if (mod->src[0].flr)
         pco_fadd(&b, mod->dest[0], mod->src[0], pco_nzero);
      else
         pco_mbyp(&b, mod->dest[0], mod->src[0]);

      pco_instr_delete(mod);

      progress = true;
   }

   return progress;
}

/**
 * \brief Checks if an instruction can be back-propagated.
 *
 * \param[in] to Instruction being back-propagated to.
 * \param[in] from Instruction being back-propagated from.
 * \return True if from can be back-propagated.
 */
static inline bool can_back_prop_instr(const pco_instr *to,
                                       const pco_instr *from)
{
   const struct pco_op_info *info = &pco_op_info[from->op];

   /* Ensure any op mods set in from can also be set in to. */
   u_foreach_bit64 (mod, info->mods) {
      if (pco_instr_has_mod(from, mod) && pco_instr_mod_is_set(from, mod) &&
          !pco_instr_has_mod(to, mod))
         return false;
   }

   return true;
}

/**
 * \brief Transfers any op mods that have been set.
 *
 * \param[in] to Instruction receiving the op mods.
 * \param[in] from Instruction providing the op mods.
 */
static inline void xfer_set_op_mods(pco_instr *to, const pco_instr *from)
{
   const struct pco_op_info *info = &pco_op_info[from->op];

   /* Transfer set op mods. */
   u_foreach_bit64 (mod, info->mods) {
      if (pco_instr_has_mod(from, mod) && pco_instr_mod_is_set(from, mod)) {
         assert(pco_instr_has_mod(to, mod));
         pco_instr_set_mod(to, mod, pco_instr_get_mod(from, mod));
      }
   }
}

/**
 * \brief Tries to back-propagate an instruction.
 *
 * \param[in] uses Global list of uses.
 * \param[in] instr Instruction to try and back-propagate.
 * \return True if back-propagation was successful.
 */
static inline bool try_back_prop_instr(struct pco_use *uses, pco_instr *instr)
{
   pco_ref *pdest_to = &instr->dest[0];
   if (instr->num_dests != 1 || !pco_ref_is_ssa(*pdest_to))
      return false;

   struct pco_use *use = &uses[pdest_to->val];
   if (!use->instr)
      return false;

   /* TODO: allow propagating instructions which can have their dest/op
    * modifiers set to perform the same operations as use source modifiers.
    *
    * Make sure to check in can_back_prop_instr when implementing this.
    * We're fine for now since mov has no settable dest mods.
    */
   if (use->instr->op != PCO_OP_MOV || pco_ref_has_mods_set(*use->psrc))
      return false;

   if (!can_back_prop_instr(instr, use->instr))
      return false;

   pco_ref *pdest_from = &use->instr->dest[0];

   if (pco_ref_is_idx_reg(*pdest_from))
      return false;

   if (pco_ref_is_reg(*pdest_from) &&
       pco_ref_get_reg_class(*pdest_from) == PCO_REG_CLASS_PIXOUT) {
      /* XCLIPSE: enabled (was `return false;` from the import). The pixout
       * write keeps its olchk: xfer_set_op_mods() moves the mov's olchk onto
       * the producer (pck carries an olchk mod, which the group header
       * encodes).
       * Only pck and movi32 (a folded constant colour): dEQP renderpass 1/5 failed 47 cases with every producer
       * allowed, because the load-op/transfer shaders' smp (a backend op whose
       * result must land in a temp) was fused into po0 and legalization then
       * dropped the pixout write. That is fixed in the legalizer (insert_mov_ref(), a backend
       * destination gets its copy after the instruction); the restriction stays because other producers
       * gain no group here. PCO_DEBUG=fuse_all lifts it (tools/vktest/test_smp_po0.sh). */
      if (!PCO_DEBUG(FUSE_ALL) && instr->op != PCO_OP_PCK && instr->op != PCO_OP_MOVI32)
         return false;

      bool has_isp_fb = false;

      pco_foreach_instr_in_func_from_rev (rev_instr, use->instr) {
         if (rev_instr == instr)
            break;

         if (rev_instr->op == PCO_OP_ALPHAF || rev_instr->op == PCO_OP_DEPTHF) {
            has_isp_fb = true;
            break;
         }
      }

      if (has_isp_fb)
         return false;

      /* Don't move pixout regs into instructions that already use them. */
      pco_foreach_instr_src (psrc, instr) {
         if (pco_ref_is_reg(*psrc) &&
             pco_ref_get_reg_class(*psrc) == PCO_REG_CLASS_PIXOUT) {
            return false;
         }
      }
   }

   assert(pco_ref_get_bits(*pdest_from) == pco_ref_get_bits(*pdest_to));
   assert(pco_ref_get_chans(*pdest_from) == pco_ref_get_chans(*pdest_to));
   assert(!pco_ref_has_mods_set(*pdest_from) &&
          !pco_ref_has_mods_set(*pdest_to));

   /* Propagate the destination and the set op mods. */
   /* TODO: types? */
   *pdest_to = *pdest_from;
   xfer_set_op_mods(instr, use->instr);
   pco_instr_delete(use->instr);

   return true;
}

/**
 * \brief Instruction back-propagation pass.
 *
 * \param[in,out] shader PCO shader.
 * \return True if any back-propagations were performed.
 */
static inline bool pco_opt_back_prop(pco_shader *shader)
{
   bool progress = false;
   struct pco_use *uses;
   BITSET_WORD *multi_uses;

   pco_foreach_func_in_shader_rev (func, shader) {
      uses = rzalloc_array_size(NULL, sizeof(*uses), func->next_ssa);
      multi_uses = rzalloc_array_size(uses,
                                      sizeof(*multi_uses),
                                      BITSET_WORDS(func->next_ssa));

      pco_foreach_instr_in_func_safe_rev (instr, func) {
         pco_foreach_instr_src_ssa (psrc, instr) {
            if (BITSET_TEST(multi_uses, psrc->val) || uses[psrc->val].instr) {
               BITSET_SET(multi_uses, psrc->val);
               uses[psrc->val].instr = NULL;
               continue;
            }

            uses[psrc->val] = (struct pco_use){
               .instr = instr,
               .psrc = psrc,
            };
         }

         progress |= try_back_prop_instr(uses, instr);
      }

      ralloc_free(uses);
   }

   return progress;
}

/**
 * \brief Checks if a source can be forward-propagated.
 *
 * \param[in] to_instr Instruction being forward-propagated to.
 * \param[in] to Source being forward-propagated to.
 * \param[in] from Source being forward-propagated from.
 * \return True if from can be forward-propagated.
 */
static inline bool can_fwd_prop_src(const pco_instr *to_instr,
                                    const pco_ref *to,
                                    const pco_ref *from)
{
   /* Check sizes. */
   if (pco_ref_get_bits(*from) != pco_ref_get_bits(*to))
      return false;

   if (pco_ref_get_chans(*from) != pco_ref_get_chans(*to))
      return false;

   /* See if the modifiers can be propagated. */
   unsigned to_src_index = to - to_instr->src;
   if (pco_ref_has_mods_set(*from)) {
      if (from->oneminus && !pco_instr_src_has_oneminus(to_instr, to_src_index))
         return false;
      if (from->clamp && !pco_instr_src_has_clamp(to_instr, to_src_index))
         return false;
      if (from->flr && !pco_instr_src_has_flr(to_instr, to_src_index))
         return false;
      if (from->abs && !pco_instr_src_has_abs(to_instr, to_src_index))
         return false;
      if (from->neg && !pco_instr_src_has_neg(to_instr, to_src_index))
         return false;
      if (from->elem && !pco_instr_src_has_elem(to_instr, to_src_index))
         return false;
   }

   /* TODO: Also need to consider whether the source can be represented in the
    * propagated instruction.
    *  Or, a legalize pass to insert movs; probably better since
    * feature/arch-agnostic.
    */

   if (pco_ref_is_reg(*from) &&
       pco_ref_get_reg_class(*from) == PCO_REG_CLASS_PIXOUT) {
      /* XCLIPSE: a read of the destination colour (blending) goes straight into
       * the unpack that consumes it (the unpack's group then carries the olchk),
       * instead of through a copy group. Only unpck: the other consumers have not
       * been checked against the pixout read mapping. */
      if (to_instr->op != PCO_OP_UNPCK || !pco_instr_has_olchk(to_instr))
         return false;
   }

   return true;
}

/* XCLIPSE: True if a pixout register is written between from_instr and to_instr. Used when a read of
 * po0 is forwarded into its consumer (blend: unpck reads po0 directly, FS 8 -> 7 groups, pco_stats):
 * the forward is refused if po0 gets a new value in between, and when the end is not found. */
static inline bool pixout_written_between(pco_instr *from_instr,
                                          const pco_instr *to_instr)
{
   pco_foreach_instr_in_func_from (i, from_instr) {
      if (i == to_instr)
         return false;

      pco_foreach_instr_dest (pdest, i) {
         if (pco_ref_is_reg(*pdest) &&
             pco_ref_get_reg_class(*pdest) == PCO_REG_CLASS_PIXOUT)
            return true;
      }
   }

   /* Not found in the same function after it: be conservative. */
   return true;
}


/* XCLIPSE: a read of a shared register (a promoted UBO, push constant or inline block value, translated as an mbyp
 * into an SSA value) goes straight into the ALU source that uses it, as the vendor's code does, instead of
 * through a temp copy. Rules, each from the ISA tables in this tree:
 *  - Shared registers (bank 0b100, pco_isa.py F_REGBANK) need a 3-bit bank field. Of the source slots only A (S0) and
 *    C (S2) of the lower group have one in the 3-source variants (pco_isa.py: A 3b/8, B 2b/8, C 3b/8 and A 3b/11,
 *    B 2b/8, C 3b/11); B (S1) has at most 2 bank bits (sbB_2bit_b2), so a shared register never goes in S1
 *    (ref_src_map_valid(): S0, S2 and S3 only; S3-S5 stay out here, not proven on the device, see
 *    pco_group_instrs.c coissue_ref_ok()).
 *  - fmad maps src0, src1, src2 to S0, S1, S2 (pco_map.py group_map(O_FMAD)); fadd and fmul map src0, src1 to S0, S1;
 *    tstz, scmp and bcmp map src0 to the phase-0 mbyp that reads S0 (group_map(O_TSTZ, O_SCMP, O_BCMP)).
 *    So fmad takes a shared operand in src0 or src2, the others in src0.
 *  - fmad's multiplicands, fadd's and fmul's operands commute, so a shared operand in src1 swaps into src0 if the
 *    other operand can take S1 and both operands' modifiers exist in the slot they move to (pco_ops.py O_FADD,
 *    O_FMUL: src0 {abs, neg, flr}, src1 {abs}; O_FMAD src0/src1 {abs, neg}, src2 {abs, neg, flr}). The same swap
 *    pco_opt_prep_mods() already does for modifier ops.
 *  - The shared register must keep its value from the mbyp to the use: skipped in a function that writes any
 *    shared register. */
static inline bool sharedsrc_mbyp(const pco_instr *p)
{
   if (p->op != PCO_OP_MBYP || !pco_ref_is_ssa(p->dest[0]) || pco_ref_get_chans(p->dest[0]) != 1 ||
       pco_ref_get_bits(p->dest[0]) != 32)
      return false;

   pco_ref src = p->src[0];
   if (!pco_ref_is_reg(src) || pco_ref_get_reg_class(src) != PCO_REG_CLASS_SHARED || pco_ref_get_chans(src) != 1 ||
       pco_ref_get_bits(src) != 32 || pco_ref_has_mods_set(src))
      return false;

   if ((pco_instr_has_olchk(p) && pco_instr_get_olchk(p)) || (pco_instr_has_atom(p) && pco_instr_get_atom(p)) ||
       (pco_instr_has_end(p) && pco_instr_get_end(p)) || (pco_instr_has_rpt(p) && pco_instr_get_rpt(p) != 1) ||
       (pco_instr_has_exec_cnd(p) && pco_instr_get_exec_cnd(p) != PCO_EXEC_CND_E1_ZX))
      return false;

   return true;
}

static inline bool func_writes_shared(pco_func *func)
{
   pco_foreach_instr_in_func (instr, func) {
      pco_foreach_instr_dest (pdest, instr) {
         if ((pco_ref_is_reg(*pdest) || pco_ref_is_idx_reg(*pdest)) &&
             pco_ref_get_reg_class(*pdest) == PCO_REG_CLASS_SHARED)
            return true;
      }
   }

   return false;
}

static inline bool ref_mods_fit(const pco_instr *instr, unsigned idx, pco_ref ref)
{
   return !(ref.abs && !pco_instr_src_has_abs(instr, idx)) && !(ref.neg && !pco_instr_src_has_neg(instr, idx)) &&
          !(ref.flr && !pco_instr_src_has_flr(instr, idx));
}

/** Whether the op reads source idx through a slot that takes a shared register (S0 or S2). */
static inline bool sharedsrc_slot_ok(const pco_instr *instr, unsigned idx)
{
   switch (instr->op) {
   case PCO_OP_FMAD:
      return idx == 0 || idx == 2;
   case PCO_OP_FADD:
   case PCO_OP_FMUL:
   case PCO_OP_TSTZ:
   case PCO_OP_SCMP:
   case PCO_OP_BCMP:
      return idx == 0;
   default:
      return false;
   }
}

/** Puts shared-register source `repl` (modifiers set) at source idx of instr, swapping the two commutative operands
 * if idx is S1. Returns false (and changes nothing) if no legal placement exists. */
static bool sharedsrc_place(pco_instr *instr, unsigned idx, pco_ref repl)
{
   bool commutes = instr->op == PCO_OP_FMAD || instr->op == PCO_OP_FADD || instr->op == PCO_OP_FMUL;

   if (sharedsrc_slot_ok(instr, idx)) {
      if (!ref_mods_fit(instr, idx, repl))
         return false;
      instr->src[idx] = repl;
      return true;
   }

   if (!commutes || idx != 1)
      return false;

   pco_ref other = instr->src[0];
   if (!ref_src_map_valid(other, PCO_IO_S1, NULL) || !ref_mods_fit(instr, 0, repl) || !ref_mods_fit(instr, 1, other))
      return false;

   instr->src[0] = repl;
   instr->src[1] = other;
   return true;
}

/**
 * \brief Tries to forward-propagate an instruction.
 *
 * \param[in] writes Global list of writes.
 * \param[in] instr Instruction to try and forward-propagate.
 * \return True if forward-propagation was successful.
 */
static inline bool try_fwd_prop_instr(pco_instr **writes, pco_instr *instr, bool fwd_shared)
{
   bool progress = false;

   pco_foreach_instr_src_ssa (psrc, instr) {
      pco_instr *parent_instr = writes[psrc->val];

      if (!parent_instr)
         continue;

      bool shared_read = fwd_shared && sharedsrc_mbyp(parent_instr);
      if (parent_instr->op != PCO_OP_MOV && !shared_read)
         continue;

      if (!can_fwd_prop_src(instr, psrc, &parent_instr->src[0]))
         continue;

      if (pco_ref_is_reg(parent_instr->src[0]) &&
          pco_ref_get_reg_class(parent_instr->src[0]) == PCO_REG_CLASS_PIXOUT &&
          pixout_written_between(parent_instr, instr))
         continue;

      /* XCLIPSE: a floor applies first (hardware order flr, abs, neg), so it
       * cannot be put on a source that already has abs or neg: pco_ref_flr()
       * would drop them (floor(-x) became floor(x)). Found by dEQP
       * glsl.builtin.precision.{roundeven,modf,modfstruct}: 4 Pass -> Fail once
       * the movs were propagated to a fixed point. */
      if (psrc->flr &&
          (parent_instr->src[0].abs || parent_instr->src[0].neg))
         continue;

      /* Propagate the source. */
      pco_ref repl = parent_instr->src[0];
      if (psrc->flr)
         repl = pco_ref_flr(repl);
      else if (psrc->abs)
         repl = pco_ref_abs(repl);
      if (psrc->flr && psrc->abs)
         repl.abs = true;

      repl.neg ^= psrc->neg;

      if (shared_read) {
         if (sharedsrc_place(instr, psrc - instr->src, repl))
            progress = true;
         continue;
      }

      /* TODO: types? */
      *psrc = repl;

      if (pco_instr_has_olchk(parent_instr) &&
          pco_instr_get_olchk(parent_instr)) {
         assert(pco_instr_has_olchk(instr));
         pco_instr_set_olchk(instr, true);
      }

      progress = true;
   }

   return progress;
}

/**
 * \brief Instruction forward-propagation pass.
 *
 * \param[in,out] shader PCO shader.
 * \return True if any forward-propagations were performed.
 */
static inline bool pco_opt_fwd_prop(pco_shader *shader)
{
   bool progress = false;
   pco_instr **writes;

   pco_foreach_func_in_shader (func, shader) {
      writes = rzalloc_array_size(NULL, sizeof(*writes), func->next_ssa);

      bool fwd_shared = !PCO_DEBUG(NO_SHAREDSRC) && !func_writes_shared(func);

      pco_foreach_instr_in_func (instr, func) {
         pco_foreach_instr_dest_ssa (pdest, instr) {
            writes[pdest->val] = instr;
         }

         progress |= try_fwd_prop_instr(writes, instr, fwd_shared);
      }

      ralloc_free(writes);
   }

   return progress;
}

/**
 * \brief Tries to propagate a comp instruction referencing hw registers.
 *
 * \param[in] src Source to match for replacement.
 * \param[in] repl Replacement hw register reference.
 * \param[in] from Instruction to try and propagate from.
 * \return True if propagation was successful.
 */
static inline bool try_prop_hw_comp(pco_ref src, pco_ref repl, pco_instr *from)
{
   bool progress = false;

   pco_foreach_instr_in_func_from (instr, from) {
      pco_foreach_instr_src_ssa (psrc, instr) {
         if (psrc->val != src.val)
            continue;

         /* Propagate the source. */
         pco_ref _repl = repl;
         if (psrc->flr)
            _repl = pco_ref_flr(_repl);
         else if (psrc->abs)
            _repl = pco_ref_abs(_repl);

         _repl.neg ^= psrc->neg;

         /* TODO: types? */
         *psrc = _repl;

         progress = true;
      }
   }

   return progress;
}

/**
 * \brief Pass to propagate comp instructions referencing hw registers.
 *
 * \param[in,out] shader PCO shader.
 * \return True if any hw reg propagations were performed.
 */
static inline bool pco_opt_prop_hw_comps(pco_shader *shader)
{
   bool progress = false;
   pco_foreach_func_in_shader (func, shader) {
      pco_foreach_instr_in_func_safe (instr, func) {
         if (instr->op != PCO_OP_COMP)
            continue;

         pco_ref vec_src = instr->src[0];
         if (pco_ref_is_ssa(vec_src))
            continue;

         pco_ref dest = instr->dest[0];
         assert(pco_ref_is_ssa(dest));

         unsigned offset = pco_ref_get_imm(instr->src[1]);

         /* Construct a replacement scalar reference. */
         pco_ref repl = vec_src;
         repl = pco_ref_chans(repl, 1);
         repl = pco_ref_offset(repl, offset);

         progress |= try_prop_hw_comp(dest, repl, instr);

         pco_instr_delete(instr);
      }
   }

   return progress;
}

/**
 * \brief Performs shader optimizations.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_opt(pco_shader *shader)
{
   bool progress = false;
   struct pco_opt_ctx ctx = { .mem_ctx = ralloc_context(NULL) };

   PCO_PASS(progress, shader, pco_opt_prep_mods, &ctx);
   PCO_PASS(progress, shader, pco_opt_back_prop);
   /* XCLIPSE: to a fixed point, so a mov chain such as fract's
    * (mov.flr, then mov.neg into the fadd) ends in one fadd with both source
    * modifiers, as the vendor emits it (bench alu FS 202 -> 138 groups, pco_stats).
    */
   bool fwd_progress;
   do {
      fwd_progress = false;
      PCO_PASS(fwd_progress, shader, pco_opt_fwd_prop);
      progress |= fwd_progress;
   } while (fwd_progress && !PCO_DEBUG(NO_FWDFIX));
   /* TODO: Track whether there are any comp instructions referencing hw
    * registers resulting from the previous passes, and only run
    * pco_opt_prop_hw_comps if this is the case.
    */

   PCO_PASS(progress, shader, pco_opt_prop_hw_comps);

   PCO_PASS(progress, shader, pco_opt_lower_mods, &ctx);
   ralloc_free(ctx.mem_ctx);
   return progress;
}

/**
 * \brief Checks whether an instruction has side-effects.
 *
 * \param[in] instr Instruction to check.
 * \return True if the instruction has side-effects.
 */
static inline bool instr_has_side_effects(pco_instr *instr)
{
   /* Atomic instructions. */
   if (pco_instr_has_atom(instr) && pco_instr_get_atom(instr))
      return true;

   switch (instr->op) {
   case PCO_OP_CALL:
   case PCO_OP_ATOMIC:
   case PCO_OP_FDSX:
   case PCO_OP_FDSY:

   /* TODO: we don't really want to mark this as having side-effects, but
    * idfwdf does smp without using the results.
    */
   case PCO_OP_SMP:

   case PCO_OP_IADD32_ATOMIC:
   case PCO_OP_XCHG_ATOMIC:
   case PCO_OP_CMPXCHG_ATOMIC:
   case PCO_OP_MIN_ATOMIC:
   case PCO_OP_MAX_ATOMIC:
   case PCO_OP_LOGICAL_ATOMIC:

   case PCO_OP_OP_ATOMIC_OFFSET:

   case PCO_OP_FLUSH_DMA:

      return true;

   default:
      break;
   }

   /* TODO:
    * - gradient
    * - conditional
    * - sample writes (+ set the destination pointer to point to the write data)
    * - others
    */
   return false;
}

/**
 * \brief Performs DCE.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_dce(pco_shader *shader)
{
   bool progress = false;
   BITSET_WORD *ssa_used;
   BITSET_WORD *vreg_used;

   pco_foreach_func_in_shader (func, shader) {
      ssa_used = rzalloc_array_size(NULL,
                                    sizeof(*ssa_used),
                                    BITSET_WORDS(func->next_ssa));

      vreg_used = rzalloc_array_size(NULL,
                                     sizeof(*vreg_used),
                                     BITSET_WORDS(func->next_vreg));

      /* Collect used SSA/vreg sources. */
      pco_foreach_instr_in_func (instr, func) {
         pco_foreach_instr_src_vreg_ssa (psrc, instr) {
            if (pco_ref_is_ssa(*psrc))
               BITSET_SET(ssa_used, psrc->val);
            else
               BITSET_SET(vreg_used, psrc->val);
         }
      }

      pco_foreach_vreg_ssa_if_in_func (pif, func) {
         if (pco_ref_is_ssa(pif->cond))
            BITSET_SET(ssa_used, pif->cond.val);
         else
            BITSET_SET(vreg_used, pif->cond.val);
      }

      /* Remove instructions with unused SSA/vreg destinations (if they also
       * have no side-effects).
       */
      pco_foreach_instr_in_func_safe (instr, func) {
         bool has_dce_dests = false;
         bool dests_used = false;

         pco_foreach_instr_dest_vreg_ssa (pdest, instr) {
            has_dce_dests = true;
            if (pco_ref_is_ssa(*pdest))
               dests_used |= BITSET_TEST(ssa_used, pdest->val);
            else
               dests_used |= BITSET_TEST(vreg_used, pdest->val);
         }

         if (has_dce_dests && !dests_used && !instr_has_side_effects(instr)) {
            pco_instr_delete(instr);
            progress = true;
         }
      }

      ralloc_free(vreg_used);
      ralloc_free(ssa_used);
   }

   return progress;
}

/**
 * \brief Shrinks vectors with unused components.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_shrink_vecs(pco_shader *shader)
{
   bool progress = false;

   pco_foreach_func_in_shader (func, shader) {
      pco_foreach_instr_in_func (vec, func) {
         if (vec->op != PCO_OP_VEC)
            continue;

         pco_ref *pdest = &vec->dest[0];
         unsigned chans_used = 0;
         unsigned chans = pco_ref_get_chans(*pdest);
         pco_foreach_instr_in_func_from (instr, vec) {
            if (instr->op == PCO_OP_COMP) {
               pco_ref src = instr->src[0];
               if (!pco_ref_is_ssa(src))
                  continue;

               if (src.val != pdest->val)
                  continue;

               unsigned offset = pco_ref_get_imm(instr->src[1]);
               chans_used = MAX2(chans_used, offset);

               continue;
            }

            pco_foreach_instr_src_ssa (psrc, instr) {
               if (psrc->val == pdest->val) {
                  chans_used = MAX2(chans_used, pco_ref_get_chans(*psrc) - 1);
               }
            }
         }

         ++chans_used;
         assert(chans_used <= chans);

         /* Whole vec used, skip. */
         if (chans_used == chans)
            continue;

         /* XCLIPSE: elements may be collated (multi-channel, e.g. an iterated varying feeding a
          * sampler's 16-channel argument); keep the leading elements that cover the used
          * channels, as long as the cut falls between elements. Without this, each unused
          * channel after a collated element became a register move in the final shader.
          */
         unsigned srcs_used = 0;
         unsigned chans_covered = 0;
         pco_foreach_instr_src (psrc, vec) {
            if (chans_covered >= chans_used)
               break;

            chans_covered += pco_ref_get_chans(*psrc);
            ++srcs_used;
         }

         if (chans_covered != chans_used)
            continue;

         /* Update the vec. */
         vec->num_srcs = srcs_used;
         *pdest = pco_ref_chans(*pdest, chans_used);

         progress = true;
      }
   }

   return progress;
}

bool pco_opt_comp_only_vecs(pco_shader *shader)
{
   bool progress = false;

   pco_foreach_func_in_shader (func, shader) {
      pco_foreach_instr_in_func (vec, func) {
         if (vec->op != PCO_OP_VEC)
            continue;

         bool used_by_noncomps = false;
         pco_ref dest = vec->dest[0];

         struct util_dynarray comps = UTIL_DYNARRAY_INIT;

         pco_foreach_instr_in_func_from (instr, vec) {
            if (instr->op == PCO_OP_COMP) {
               if (instr->src[0].val == dest.val) {
                  util_dynarray_append(&comps, instr);
               }

               continue;
            }

            pco_foreach_instr_src_ssa (psrc, instr) {
               if (psrc->val == dest.val) {
                  used_by_noncomps = true;
                  break;
               }
            }

            if (used_by_noncomps)
               break;
         }

         if (used_by_noncomps) {
            util_dynarray_fini(&comps);
            continue;
         }

         /* Has collated vec, skip. */
         /* TODO: support this. */
         if (vec->num_srcs != util_dynarray_num_elements(&comps, pco_instr *)) {
            util_dynarray_fini(&comps);
            continue;
         }

         util_dynarray_foreach (&comps, pco_instr *, _comp) {
            pco_instr *comp = *_comp;
            pco_ref dest = comp->dest[0];
            assert(pco_ref_is_ssa(dest));

            unsigned offset = pco_ref_get_imm(comp->src[1]);
            assert(offset < vec->num_srcs);

            pco_builder b =
               pco_builder_create(func, pco_cursor_before_instr(comp));
            pco_mov(&b, comp->dest[0], vec->src[offset]);

            pco_instr_delete(comp);
         }

         util_dynarray_fini(&comps);
         progress = true;
      }
   }

   return progress;
}

/**
 * \brief XCLIPSE: writes the producer's result straight into the virtual register a plain copy stores it to.
 *
 * nir_convert_from_ssa turns every phi into virtual registers written by a copy at the end of each predecessor
 * (`mbyp vreg, %ssa`); 91 of 543 groups of the game's lean fragment shader are lone copies. When %ssa is read
 * by that copy only, is made in the same block, and nothing between the two reads or writes the virtual register
 * (nor differs in execution condition), the producer can write the register itself and the copy goes.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_opt_coalesce_vreg_stores(pco_shader *shader)
{
   bool progress = false;

   if (PCO_DEBUG(NO_VREG_COALESCE))
      return false;

   pco_foreach_func_in_shader (func, shader) {
      unsigned *uses = rzalloc_array_size(NULL, sizeof(*uses), func->next_ssa);
      pco_instr **def = rzalloc_array_size(uses, sizeof(*def), func->next_ssa);

      pco_foreach_instr_in_func (instr, func) {
         pco_foreach_instr_src_ssa (psrc, instr)
            uses[psrc->val]++;

         pco_foreach_instr_dest (pdest, instr) {
            if (pco_ref_is_ssa(*pdest))
               def[pdest->val] = instr;
         }
      }

      pco_foreach_block_in_func (block, func) {
         pco_foreach_instr_in_block_safe (mov, block) {
            if (mov->op != PCO_OP_MBYP || mov->num_dests != 1 || !pco_ref_is_vreg(mov->dest[0]) ||
                !pco_ref_is_ssa(mov->src[0]) || pco_ref_has_mods_set(mov->src[0]) ||
                pco_ref_has_mods_set(mov->dest[0]) ||
                (pco_instr_has_olchk(mov) && pco_instr_get_olchk(mov)) ||
                !pco_instr_has_exec_cnd(mov))
               continue;

            /* XCLIPSE: a copy under if(p0)/if(!p0) (the body of an if-converted `if`, pco_cf.c) merges with a
             * producer under the same condition: an instance whose condition fails executes neither, so the
             * register keeps its old value either way (the phi's else value), and `if(c) op vreg` equals
             * `if(c) op tmp; if(c) mbyp vreg, tmp` while p0 is unchanged between them (checked below).
             * Ignorepe (ex_zx) is left alone. PCO_DEBUG=no_predcoal keeps the old unconditional-only rule. */
            enum pco_exec_cnd cnd = pco_instr_get_exec_cnd(mov);
            if (cnd == PCO_EXEC_CND_EX_ZX || (cnd != PCO_EXEC_CND_E1_ZX && PCO_DEBUG(NO_PREDCOAL)))
               continue;

            pco_ref vreg = mov->dest[0];
            pco_ref src = mov->src[0];
            pco_instr *prod = def[src.val];
            if (uses[src.val] != 1 || !prod || prod->parent_block != block || prod->num_dests != 1 ||
                prod->dest[0].val != src.val || pco_ref_get_chans(src) != 1 ||
                pco_ref_get_bits(src) != pco_ref_get_bits(vreg) || pco_ref_has_mods_set(prod->dest[0]))
               continue;

            /* Only real hardware ops with the default execution condition (the destination is then just a
             * temp), not pseudo ops, vec/comp plumbing or atomics. */
            if (pco_op_info[prod->op].type == PCO_OP_TYPE_PSEUDO || !pco_instr_has_exec_cnd(prod) ||
                pco_instr_get_exec_cnd(prod) != cnd)
               continue;

            if (pco_instr_has_atom(prod) && pco_instr_get_atom(prod))
               continue;

            /* Nothing between the producer and the copy may touch the register. */
            bool touched = false;
            for (pco_instr *i = pco_next_instr(prod); i && i != mov; i = pco_next_instr(i)) {
               pco_foreach_instr_src_vreg (ps, i)
                  touched |= ps->val == vreg.val;
               pco_foreach_instr_dest_vreg (pd, i)
                  touched |= pd->val == vreg.val;
               /* The shared exec condition reads p0: nothing in between may write a predicate. */
               if (cnd != PCO_EXEC_CND_E1_ZX) {
                  pco_foreach_instr_dest (pd, i)
                     touched |= pco_ref_is_pred(*pd);
               }
               if (touched)
                  break;
            }
            if (touched)
               continue;

            prod->dest[0] = vreg;
            pco_instr_delete(mov);
            progress = true;
         }
      }

      ralloc_free(uses);
   }

   return progress;
}

/* XCLIPSE: uloop: at most this many literals are moved out of one loop: each is a register held for the whole loop. */
#define PCO_HOIST_IMMS_MAX 4

static inline bool instr_in_loop(const pco_instr *instr, const pco_loop *loop)
{
   for (const pco_cf_node *n = &instr->parent_block->cf_node; n; n = n->parent) {
      if (n == &loop->cf_node)
         return true;
   }

   return false;
}

/**
 * \brief Moves 32-bit literal loads out of loops.
 *
 * XCLIPSE: a literal without a constant register is a whole `imm32` group, and one inside a loop is reloaded every
 * iteration (the compute alu micro: 2 of 10 groups). Loads of the outermost loops go to the end of the block in front of
 * the loop, up to PCO_HOIST_IMMS_MAX per loop; none from a loop with a call (a call clobbers the registers a hoisted
 * value would keep). PCO_DEBUG=no_hoistimm (bit 37) leaves them.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_hoist_imms(pco_shader *shader)
{
   bool progress = false;

   if (PCO_DEBUG(NO_HOISTIMM))
      return false;

   pco_foreach_func_in_shader (func, shader) {
      pco_foreach_loop_in_func (loop, func) {
         bool outermost = true;
         for (const pco_cf_node *n = loop->cf_node.parent; n; n = n->parent)
            outermost &= n->type != PCO_CF_NODE_TYPE_LOOP;
         if (!outermost)
            continue;

         struct list_head *head = pco_parent_cf_node_head(&loop->cf_node);
         if (loop->cf_node.link.prev == head)
            continue;

         pco_cf_node *prev = list_entry(loop->cf_node.link.prev, pco_cf_node, link);
         if (prev->type != PCO_CF_NODE_TYPE_BLOCK)
            continue;

         bool has_call = false;
         pco_foreach_instr_in_func (instr, func) {
            if (instr->op == PCO_OP_CALL && instr_in_loop(instr, loop))
               has_call = true;
         }
         if (has_call)
            continue;

         pco_builder b = pco_builder_create(func, pco_cursor_after_block(pco_cf_node_as_block(prev)));
         unsigned count = 0;
         pco_foreach_instr_in_func_safe (instr, func) {
            if (count == PCO_HOIST_IMMS_MAX)
               break;

            if (instr->op != PCO_OP_MOVI32 || !pco_ref_is_ssa(instr->dest[0]) || !instr_in_loop(instr, loop))
               continue;

            pco_movi32(&b, instr->dest[0], instr->src[0]);
            pco_instr_delete(instr);
            ++count;
            progress = true;
         }
      }
   }

   return progress;
}
