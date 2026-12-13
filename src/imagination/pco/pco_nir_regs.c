/*
 * Copyright © 2025 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pco_nir_regs.c
 *
 * \brief NIR passes over PCO registers (decl_reg/load_reg/store_reg).
 */

#include "nir.h"
#include "pco.h"
#include "pco_internal.h"
#include "util/hash_table.h"

/**
 * \brief Returns whether a stored value may be propagated into register reads.
 *
 * \param[in] def Value written by a store_reg.
 * \return True if the value may replace a load of the register.
 */
static bool value_is_propagatable(nir_def *def)
{
   nir_instr *instr = nir_def_instr(def);

   /* nir_trivialize_registers() copies a store whose value is a constant or
    * undef, because a backend cannot put those in a register. Propagating such
    * a value into a load's uses would leave that extra copy behind as the only
    * move this pass saved, so those registers keep the shape they have today.
    */
   return instr->type != nir_instr_type_load_const &&
          instr->type != nir_instr_type_undef;
}

/**
 * \brief Returns whether every use of a def is in one block.
 *
 * \param[in] def Definition.
 * \param[in] block Block the uses must be in.
 * \return True if the def has at least one use and all of them are in \p block.
 */
static bool all_uses_in_block(nir_def *def, nir_block *block)
{
   bool any = false;

   nir_foreach_use_including_if (use, def) {
      /* A condition use belongs to the block the if follows, and a register
       * read that ends in a branch is a uniform control-flow condition this
       * pass has no business rewriting. */
      if (nir_src_is_if(use))
         return false;

      if (nir_src_use_instr(use)->block != block)
         return false;

      any = true;
   }

   return any;
}

/**
 * \brief Maps every register of a function to its only writer, when it has one.
 *
 * \param[in] impl Function implementation.
 * \param[in] store_of Per-SSA-def array: the register's single store_reg, or
 *                     NULL.
 * \param[in] readable Per-SSA-def array: whether the single store's value can
 *                   be propagated (see value_is_propagatable()).
 *
 * A register with no store, with more than one, or with an indirect or partial
 * one is left NULL: its value at a read cannot be named by one SSA def.
 *
 * The declarations are collected from every block, not with
 * nir_foreach_reg_decl(): that helper walks the start block only, because
 * nir_trivialize_registers() (which runs after this pass) has not moved them
 * there yet.
 */
static void find_single_reg_stores(nir_function_impl *impl,
                                   nir_intrinsic_instr **store_of,
                                   bool *readable)
{
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;

         nir_intrinsic_instr *decl = nir_instr_as_intrinsic(instr);
         if (decl->intrinsic != nir_intrinsic_decl_reg)
            continue;

         nir_intrinsic_instr *only = NULL;
         bool usable = true;

         nir_foreach_reg_store (store, decl) {
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(nir_src_use_instr(store));

            if (only != NULL || intr->intrinsic != nir_intrinsic_store_reg ||
                nir_intrinsic_base(intr) ||
                nir_intrinsic_write_mask(intr) !=
                   nir_component_mask(nir_intrinsic_num_components(decl))) {
               usable = false;
               break;
            }

            only = intr;
         }

         if (!usable || only == NULL)
            continue;

         store_of[decl->def.index] = only;
         readable[decl->def.index] = value_is_propagatable(only->src[0].ssa);
      }
   }
}

/**
 * \brief Collapses the redundant register reads of one block.
 *
 * \param[in,out] block Block.
 * \param[in,out] known Map from register (decl_reg def) to the SSA def whose
 *                      value is in it. Empty at block entry and at block exit.
 * \param[in,out] wrote Map from the same registers to the store_reg that put
 *                      that value there, or an empty entry when it came from an
 *                      earlier load in the block.
 * \param[in] store_of Single writer of each register (find_single_reg_stores()).
 * \param[in] readable Whether that writer's value can be propagated.
 * \param[in] has_indirect Whether the function has any indirect register
 *                         access: one can write any register at run time, so
 *                         no cross-block proof holds past it.
 * \return True if the block was modified.
 */
static bool coalesce_block(nir_block *block,
                           struct hash_table *known,
                           struct hash_table *wrote,
                           nir_intrinsic_instr **store_of,
                           bool *readable,
                           bool has_indirect)
{
   bool progress = false;

   _mesa_hash_table_clear(known, NULL);
   _mesa_hash_table_clear(wrote, NULL);

   nir_foreach_instr_safe (instr, block) {
      if (instr->type != nir_instr_type_intrinsic)
         continue;

      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

      /* A barrier cannot change a register (registers are not memory), but the
       * pass treats one as opaque so that it never has to rely on that: the
       * shared-register and literal analyses in this tree do not, and a
       * register read folded across a barrier would couple the two. */
      if (intr->intrinsic == nir_intrinsic_barrier) {
         _mesa_hash_table_clear(known, NULL);
         _mesa_hash_table_clear(wrote, NULL);
         continue;
      }

      /* An indirect access picks the register at run time: nothing is known
       * about any register afterwards. */
      if (intr->intrinsic == nir_intrinsic_load_reg_indirect ||
          intr->intrinsic == nir_intrinsic_store_reg_indirect) {
         _mesa_hash_table_clear(known, NULL);
         _mesa_hash_table_clear(wrote, NULL);
         continue;
      }

      if (intr->intrinsic == nir_intrinsic_store_reg) {
         nir_def *reg = intr->src[1].ssa;
         nir_intrinsic_instr *decl = nir_reg_get_decl(reg);
         unsigned num_components = nir_intrinsic_num_components(decl);
         bool whole = nir_intrinsic_write_mask(intr) ==
                      nir_component_mask(num_components);

         if (whole && !nir_intrinsic_base(intr) &&
             value_is_propagatable(intr->src[0].ssa)) {
            _mesa_hash_table_insert(known, reg, intr->src[0].ssa);
            _mesa_hash_table_insert(wrote, reg, intr);
         } else {
            _mesa_hash_table_remove_key(known, reg);
            _mesa_hash_table_remove_key(wrote, reg);
         }

         continue;
      }

      if (intr->intrinsic != nir_intrinsic_load_reg)
         continue;

      nir_def *reg = intr->src[0].ssa;

      /* Only a plain read of the register itself: pco_trans_nir() asserts
       * base == 0 and no legacy source modifiers on load_reg. */
      if (nir_intrinsic_base(intr) || nir_intrinsic_legacy_fabs(intr) ||
          nir_intrinsic_legacy_fneg(intr))
         continue;

      /* A read that ends in a branch is a control-flow condition, and the
       * lowering pco picks for an if depends on the condition's divergence:
       * leave those loads, and everything that would be folded into them,
       * exactly as they are. */
      bool is_cond = false;
      nir_foreach_use_including_if (use, &intr->def)
         is_cond |= nir_src_is_if(use);
      if (is_cond)
         continue;

      struct hash_entry *entry = _mesa_hash_table_search(known, reg);
      nir_def *value = entry ? entry->data : NULL;
      bool known_here = value != NULL;
      bool stable = false;

      if (!known_here) {
         /* Nothing was written in this block before the load, but the whole
          * function may have a single writer of the register, in another block
          * that dominates this one: the value in it is then the same at every
          * read. A writer in this same block is not enough, because the load
          * may be in front of it (a loop reading its counter at the top and
          * writing it at the bottom). */
         nir_intrinsic_instr *store = store_of[reg->index];
         if (store != NULL && readable[reg->index] && !has_indirect &&
             store->instr.block != block &&
             nir_block_dominates(store->instr.block, block)) {
            value = store->src[0].ssa;
            stable = true;
         }
      } else {
         /* The value was written in this block by the register's own (single)
          * writer, so no path from here to any use can change it: the uses may
          * be in other blocks too. A value that only came from an earlier load
          * is not enough for that — a loop reads a register at the top and
          * writes it at the bottom, and the next iteration's write is on the
          * path to a use the first load dominates. */
         struct hash_entry *wrote_entry =
            _mesa_hash_table_search(wrote, reg);
         nir_intrinsic_instr *from = NULL;
         if (wrote_entry != NULL)
            from = wrote_entry->data;

         stable = from != NULL && store_of[reg->index] == from &&
                  readable[reg->index];
      }

      if (value == NULL)
         continue;

      /* Rewriting a use in another block is only safe when the register's
       * value cannot change on the way there; within the block the map is
       * enough. */
      if (stable || all_uses_in_block(&intr->def, block)) {
         nir_foreach_use_including_if_safe (use, &intr->def)
            nir_src_rewrite(use, value);

         nir_instr_remove(&intr->instr);
         progress = true;
         continue;
      }

      /* Otherwise this load is the value in the register from here on: later
       * loads of the same register in this block collapse onto it. Its origin
       * is a load, not the register's writer, so a later load may only fold
       * into it within this block. */
      _mesa_hash_table_insert(known, reg, &intr->def);
      _mesa_hash_table_insert(wrote, reg, NULL);
   }

   return progress;
}

/**
 * XCLIPSE: collapses register loads, so that a register a block reads N times
 * becomes one copy (or none) instead of N.
 *
 * nir_convert_from_ssa() turns every phi web into a decl_reg, a store_reg at
 * the end of each predecessor and a load_reg in front of every use, and every
 * one of those is an instruction group in the final shader: pco_trans_nir()
 * translates store_reg and load_reg into `mbyp` (trans_reg_intr()) and nothing
 * after that merges two loads of the same register. This pass keeps, per
 * block, the SSA def whose value is known to be in each register and rewrites
 * a load that is already known to read it, so the block ends up with one read
 * of the register instead of several, or with none at all.
 *
 * Two cases are distinguished, because only one of them needs a global proof:
 *
 *  - The value was seen in this block (a store, or an earlier load that was
 *    itself kept): every use in the block reads the same value, because a
 *    block has no branch in it. Uses in other blocks are rewritten only when
 *    the store that put the value there is the register's only writer: the
 *    register cannot change on the way, so every later read sees it too. An
 *    earlier load is not that proof — a loop reads a register at the top and
 *    writes it at the bottom, and the next iteration's write is on the path to
 *    a use that the top load dominates.
 *  - The value comes from a *different* block that dominates this one and that
 *    stores the register once in the whole function: no path from it to any
 *    use of the load can write the register, so its uses may be elsewhere.
 *
 * The counterpart direction of the same idea (uses of the stored value after
 * the store rewritten into a load, shrinking the value's live range to the
 * store) has nothing to do in this tree: nir_convert_from_ssa() is called with
 * phi_webs_only set (pco_nir.c) and rewrites every use of a merge-set def into
 * a load_reg, so a stored value has exactly one use, the store itself. The copy
 * is then removed from the other end: when the last load of a register goes,
 * the register has no readers and pco_dce removes the store's `mbyp` (a vreg
 * destination with no readers). The decl_reg is never removed: pco numbers
 * virtual registers by the order of the declarations (trans_reg_intr(),
 * `assert(func->next_vreg == dest.val)`), so a declaration that disappears
 * breaks the numbering of every later one.
 *
 * Safety, by construction. A load copies the register, so the load's value and
 * the register's value are equal at the load; the only thing to prove is that
 * no store to the register lies between the load and a use.
 *
 *  - the map starts empty in every block, so no rewrite ever uses a value from
 *    a block that does not dominate the load;
 *  - a store clears the entry it writes, so the value is unchanged between the
 *    store and the use in that block;
 *  - an indirect access or a barrier clears the whole map;
 *  - a use outside the load's block is only rewritten when the register has a
 *    single writer, and that writer is either in the load's block in front of
 *    it or in a block that dominates the load: no path from the writer to the
 *    use can write the register;
 *  - a loop back edge cannot break that: with one writer, every iteration
 *    writes it in that block, and the load is only folded when the writer is
 *    in front of it in its own block or dominates it.
 * Divergence is not affected (the rewritten uses read the def that was stored)
 * and pco_trans_nir() re-runs nir_divergence_analysis() over the result.
 *
 * PCO_DEBUG=no_regcoal (bit 38) leaves the loads alone.
 *
 * \param[in,out] shader NIR shader.
 * \return True if the shader was modified.
 */
bool pco_nir_coalesce_regs(nir_shader *shader)
{
   bool progress = false;

   if (PCO_DEBUG(NO_REGCOAL))
      return false;

   nir_foreach_function_impl (impl, shader) {
      nir_metadata_require(impl, nir_metadata_block_index |
                                     nir_metadata_dominance);

      nir_intrinsic_instr **store_of =
         rzalloc_array(impl, nir_intrinsic_instr *, impl->ssa_alloc);
      bool *readable = rzalloc_array(impl, bool, impl->ssa_alloc);
      struct hash_table *known = _mesa_pointer_hash_table_create(NULL);
      struct hash_table *wrote = _mesa_pointer_hash_table_create(NULL);
      bool impl_progress = false;

      find_single_reg_stores(impl, store_of, readable);

      /* An indirect store names its register at run time, so a register's
       * single static writer is not its only writer: the cross-block
       * propagation is disabled for the whole function when one exists. The
       * in-block map is still cleared at each one by coalesce_block(). */
      bool has_indirect = false;
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
            has_indirect |= op == nir_intrinsic_load_reg_indirect ||
                            op == nir_intrinsic_store_reg_indirect;
         }
      }

      nir_foreach_block (block, impl)
         impl_progress |= coalesce_block(block, known, wrote,
                                         store_of, readable, has_indirect);

      _mesa_hash_table_destroy(wrote, NULL);
      _mesa_hash_table_destroy(known, NULL);

      progress |= nir_progress(impl_progress, impl, nir_metadata_control_flow);
   }

   return progress;
}
