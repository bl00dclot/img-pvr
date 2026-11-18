/*
 * Copyright © 2016 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include "nir.h"
#include "nir_builder.h"
#include "nir_deref.h"
#include "util/hash_table.h"

/* XCLIPSE: the tree is over t in [start, end); element = MIN2(base + stride * t,
 * last), compared on `def`. The default is the index itself (base 0, stride 1). */
struct tree_idx {
   nir_def *def;
   uint32_t base, stride, last;
};

static void
emit_load_store_deref(nir_builder *b, nir_intrinsic_instr *orig_instr,
                      nir_deref_instr *parent,
                      nir_deref_instr **deref_arr,
                      nir_def **dest, nir_def *src,
                      struct hash_table *ranges);

static void
emit_indirect_load_store_deref(nir_builder *b, nir_intrinsic_instr *orig_instr,
                               nir_deref_instr *parent,
                               nir_deref_instr **deref_arr,
                               int start, int end,
                               const struct tree_idx *ti,
                               nir_def **dest, nir_def *src,
                               struct hash_table *ranges)
{
   assert(start < end);
   if (start == end - 1) {
      emit_load_store_deref(b, orig_instr,
                            nir_build_deref_array_imm(b, parent,
                               MIN2((uint64_t)ti->base + (uint64_t)ti->stride * start, ti->last)),
                            deref_arr + 1, dest, src, ranges);
   } else {
      int mid = start + (end - start) / 2;

      nir_def *then_dest, *else_dest;

      nir_deref_instr *deref = *deref_arr;
      assert(deref->deref_type == nir_deref_type_array);

      nir_push_if(b, nir_ilt_imm(b, ti->def, mid));
      emit_indirect_load_store_deref(b, orig_instr, parent, deref_arr,
                                     start, mid, ti, &then_dest, src, ranges);
      nir_push_else(b, NULL);
      emit_indirect_load_store_deref(b, orig_instr, parent, deref_arr,
                                     mid, end, ti, &else_dest, src, ranges);
      nir_pop_if(b, NULL);

      if (src == NULL)
         *dest = nir_if_phi(b, then_dest, else_dest);
   }
}

static void
emit_load_store_deref(nir_builder *b, nir_intrinsic_instr *orig_instr,
                      nir_deref_instr *parent,
                      nir_deref_instr **deref_arr,
                      nir_def **dest, nir_def *src,
                      struct hash_table *ranges)
{
   for (; *deref_arr; deref_arr++) {
      nir_deref_instr *deref = *deref_arr;
      if (deref->deref_type == nir_deref_type_array &&
          !nir_src_is_const(deref->arr.index)) {
         int length = glsl_get_length(parent->type);

         /* XCLIPSE: an index with a provable unsigned upper bound only
          * reaches a range of elements, so the tree covers those. The tree
          * sends an out-of-range index to the first or last element; no
          * index outside the proven range exists, so every reachable value
          * takes the same leaf as before (no_selbound turns this off). */
         struct tree_idx ti = {
            .def = deref->arr.index.ssa, .base = 0, .stride = 1,
            .last = length - 1,
         };
         if (ranges && deref->arr.index.ssa->bit_size == 32) {
            /* idx = x * stride + base with constants: the tree is over x. */
            nir_scalar idx = nir_get_scalar(deref->arr.index.ssa, 0);
            uint32_t base = 0, stride = 1;
            if (nir_scalar_is_alu(idx) && nir_scalar_alu_op(idx) == nir_op_iadd) {
               for (unsigned k = 0; k < 2; k++) {
                  nir_scalar c = nir_scalar_chase_alu_src(idx, k);
                  if (nir_scalar_is_const(c)) {
                     base = nir_scalar_as_uint(c);
                     idx = nir_scalar_chase_alu_src(idx, 1 - k);
                     break;
                  }
               }
            }
            if (nir_scalar_is_alu(idx) && nir_scalar_alu_op(idx) == nir_op_imul) {
               for (unsigned k = 0; k < 2; k++) {
                  nir_scalar c = nir_scalar_chase_alu_src(idx, k);
                  if (nir_scalar_is_const(c) && nir_scalar_as_uint(c) >= 1) {
                     stride = nir_scalar_as_uint(c);
                     idx = nir_scalar_chase_alu_src(idx, 1 - k);
                     break;
                  }
               }
            }
            uint64_t ub = nir_unsigned_upper_bound(b->shader, ranges, idx);
            uint64_t hi = (uint64_t)base + (uint64_t)stride * ub;
            /* The largest index stays below 2^31 (no signed wrap): x takes
             * only the values 0..ub, and each maps to its own element. */
            if (hi < (1u << 31) && ub + 1 < (uint64_t)length) {
               ti.def = idx.def;
               ti.base = base;
               ti.stride = stride;
               length = ub + 1;
            }
         }

         emit_indirect_load_store_deref(b, orig_instr, parent, deref_arr,
                                        0, length, &ti, dest, src, ranges);
         return;
      }

      parent = nir_build_deref_follower(b, parent, deref);
   }

   /* We reached the end of the deref chain.  Emit the instruction */
   assert(*deref_arr == NULL);

   if (src == NULL) {
      /* This is a load instruction */
      nir_intrinsic_instr *load =
         nir_intrinsic_instr_create(b->shader, orig_instr->intrinsic);
      load->num_components = orig_instr->num_components;

      load->src[0] = nir_src_for_ssa(&parent->def);

      /* Copy over any other sources.  This is needed for interp_deref_at */
      for (unsigned i = 1;
           i < nir_intrinsic_infos[orig_instr->intrinsic].num_srcs; i++)
         load->src[i] = nir_src_for_ssa(orig_instr->src[i].ssa);

      nir_def_init(&load->instr, &load->def,
                   orig_instr->def.num_components,
                   orig_instr->def.bit_size);
      nir_builder_instr_insert(b, &load->instr);
      *dest = &load->def;
   } else {
      assert(orig_instr->intrinsic == nir_intrinsic_store_deref);
      nir_store_deref(b, parent, src, nir_intrinsic_write_mask(orig_instr));
   }
}

static bool
lower_indirect_derefs_block(nir_block *block, nir_builder *b,
                            nir_variable_mode modes,
                            const struct set *vars,
                            uint32_t max_lower_array_len,
                            struct hash_table *ranges)
{
   bool progress = false;

   nir_foreach_instr_safe(instr, block) {
      if (instr->type != nir_instr_type_intrinsic)
         continue;

      nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
      if (intrin->intrinsic != nir_intrinsic_load_deref &&
          intrin->intrinsic != nir_intrinsic_interp_deref_at_centroid &&
          intrin->intrinsic != nir_intrinsic_interp_deref_at_sample &&
          intrin->intrinsic != nir_intrinsic_interp_deref_at_offset &&
          intrin->intrinsic != nir_intrinsic_interp_deref_at_vertex &&
          intrin->intrinsic != nir_intrinsic_store_deref)
         continue;

      nir_deref_instr *deref = nir_src_as_deref(intrin->src[0]);

      /* Walk the deref chain back to the base and look for indirects */
      uint32_t indirect_array_len = 1;
      bool has_indirect = false;
      nir_deref_instr *base = deref;
      while (base && base->deref_type != nir_deref_type_var) {
         nir_deref_instr *parent = nir_deref_instr_parent(base);
         if (base->deref_type == nir_deref_type_array &&
             !nir_src_is_const(base->arr.index)) {
            indirect_array_len *= glsl_get_length(parent->type);
            has_indirect = true;
         }

         base = parent;
      }

      if (!has_indirect || !base || indirect_array_len > max_lower_array_len)
         continue;

      if (glsl_type_is_cmat(base->type))
         continue;

      if (base->var->data.compact) {
         /* Originally, this pass ignored "modes" if the array was compact,
          * which reduced mesh shader performance for RADV by double digits
          * due to lowering indirect gl_ClipDistance[64][4] into a gigantic
          * if-else ladder with 256 output stores. This adds minimum checking
          * to fix that.
          *
          * Skip lowering compact arrays for inputs and outputs according
          * to NIR options.
          */
         mesa_shader_stage stage_bit = BITFIELD_BIT(b->shader->info.stage);
         nir_variable_mode supported_modes = 0;

         if (b->shader->options->support_indirect_inputs & stage_bit)
            supported_modes |= nir_var_shader_in;
         if (b->shader->options->support_indirect_outputs & stage_bit)
            supported_modes |= nir_var_shader_out;

         if (supported_modes & base->var->data.mode)
            continue;
      } else {
         if (!(modes & base->var->data.mode))
            continue;
      }

      if (vars && !_mesa_set_search(vars, base->var))
         continue;

      b->cursor = nir_instr_remove(&intrin->instr);

      nir_deref_path path;
      nir_deref_path_init(&path, deref, NULL);
      assert(path.path[0] == base);

      if (intrin->intrinsic == nir_intrinsic_store_deref) {
         emit_load_store_deref(b, intrin, base, &path.path[1],
                               NULL, intrin->src[1].ssa, ranges);
      } else {
         nir_def *result;
         emit_load_store_deref(b, intrin, base, &path.path[1],
                               &result, NULL, ranges);
         nir_def_rewrite_uses(&intrin->def, result);
      }

      nir_deref_path_finish(&path);

      progress = true;
   }

   return progress;
}

static bool
lower_indirects_impl(nir_function_impl *impl, nir_variable_mode modes,
                     const struct set *vars, uint32_t max_lower_array_len,
                     bool use_ranges)
{
   struct hash_table *ranges = use_ranges ? _mesa_pointer_hash_table_create(NULL) : NULL;
   nir_builder builder = nir_builder_create(impl);
   bool progress = false;

   nir_foreach_block_safe(block, impl) {
      progress |= lower_indirect_derefs_block(block, &builder, modes, vars,
                                              max_lower_array_len, ranges);
   }

   if (ranges)
      _mesa_hash_table_destroy(ranges, NULL);

   return nir_progress(progress, impl, nir_metadata_none);
}

/** Lowers indirect variable loads/stores to direct loads/stores.
 *
 * The pass works by replacing any indirect load or store with an if-ladder
 * that does a binary search on the array index.
 */
bool
nir_lower_indirect_derefs_to_if_else_trees_ranged(nir_shader *shader,
                                                  nir_variable_mode modes,
                                                  uint32_t max_lower_array_len,
                                                  bool use_ranges)
{
   bool progress = false;

   nir_foreach_function_impl(impl, shader) {
      progress = lower_indirects_impl(impl, modes, NULL, max_lower_array_len,
                                    use_ranges) ||
                 progress;
   }

   return progress;
}

bool
nir_lower_indirect_derefs_to_if_else_trees(nir_shader *shader,
                                           nir_variable_mode modes,
                                           uint32_t max_lower_array_len)
{
   return nir_lower_indirect_derefs_to_if_else_trees_ranged(
      shader, modes, max_lower_array_len, false);
}

/** Lowers indirects on any variables in the given set */
bool
nir_lower_indirect_var_derefs_to_if_else_trees(nir_shader *shader,
                                               const struct set *vars)
{
   bool progress = false;

   nir_foreach_function_impl(impl, shader) {
      progress = lower_indirects_impl(impl, nir_var_all, vars, UINT_MAX, false) ||
                 progress;
   }

   return progress;
}
