/*
 * Copyright © 2025 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pco_nir_vk.c
 *
 * \brief PCO NIR Vulkan lowering pass.
 */

#include "nir.h"
#include "nir_builder.h"
#include "pco.h"
#include "pco_builder.h"
#include "pco_internal.h"
#include "util/macros.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

static void
set_resource_used(pco_common_data *common, unsigned desc_set, unsigned binding)
{
   assert(desc_set < ARRAY_SIZE(common->desc_sets));
   pco_descriptor_set_data *desc_set_data = &common->desc_sets[desc_set];
   desc_set_data->used = true;

   assert(desc_set_data->bindings && binding < desc_set_data->binding_count);
   pco_binding_data *binding_data = &desc_set_data->bindings[binding];
   binding_data->used = true;
}

/* XCLIPSE: descriptor references are built where the resource index is made, not where it is loaded, so that a
 * pointer chosen at run time (VK_KHR_variable_pointers: phi or bcsel of SSBO pointers, OpPtrAccessChain on a block
 * array) carries a plain vec3 (packed set/binding, element, offset 0) through its phis and selects.
 * lower_variable_descriptor() then gives every access a constant set/binding.
 */
static bool lower_vulkan_resource_index(nir_builder *b,
                                        nir_intrinsic_instr *intr,
                                        pco_common_data *common)
{
   unsigned desc_set = nir_intrinsic_desc_set(intr);
   unsigned binding = nir_intrinsic_binding(intr);

   assert(intr->def.num_components == 3 && intr->def.bit_size == 32);
   set_resource_used(common, desc_set, binding);

   nir_def *desc_ref = nir_vec3(b,
                                nir_imm_int(b, pco_pack_desc(desc_set, binding)),
                                intr->src[0].ssa,
                                nir_imm_int(b, 0));
   nir_def_replace(&intr->def, desc_ref);
   return true;
}

static bool lower_vulkan_resource_reindex(nir_builder *b,
                                          nir_intrinsic_instr *intr)
{
   nir_def *base = intr->src[0].ssa;
   nir_def *desc_ref = nir_vec3(b,
                                nir_channel(b, base, 0),
                                nir_iadd(b, nir_channel(b, base, 1), intr->src[1].ssa),
                                nir_channel(b, base, 2));
   nir_def_replace(&intr->def, desc_ref);
   return true;
}

/* The reference made by lower_vulkan_resource_index() is the descriptor. */
static bool lower_load_vulkan_descriptor(nir_intrinsic_instr *intr)
{
   nir_def_replace(&intr->def, intr->src[0].ssa);
   return true;
}

/* A stage reaches at most maxPerStageDescriptorStorageBuffers (16) SSBO bindings. */
#define PCO_MAX_DESC_CANDIDATES 16
/* Bound on the phi/bcsel nodes visited per access. */
#define PCO_MAX_DESC_NODES 1024

struct desc_candidates {
   unsigned count;
   unsigned nodes;
   uint32_t packed[PCO_MAX_DESC_CANDIDATES];
};


static bool desc_exists(const pco_common_data *common, uint32_t packed)
{
   unsigned desc_set, binding;
   pco_unpack_desc(packed, &desc_set, &binding);
   if (desc_set >= ARRAY_SIZE(common->desc_sets))
      return false;

   const pco_descriptor_set_data *set = &common->desc_sets[desc_set];
   return set->bindings && binding < set->binding_count;
}

/* Collects the constant set/binding values a descriptor reference can take, through phis and selects. Values that
 * name no binding (a null pointer) and undefined values are dropped: such a pointer cannot be dereferenced. Every
 * node is visited once. Returns false if a value is not traceable to constants or a bound is exceeded.
 */
static bool collect_desc_candidates(const pco_common_data *common,
                                    nir_scalar s,
                                    struct desc_candidates *cands,
                                    struct hash_table *visited)
{
   s = nir_scalar_chase_movs(s);

   if (nir_scalar_is_const(s)) {
      uint32_t packed = nir_scalar_as_uint(s);
      if (!desc_exists(common, packed))
         return true;

      for (unsigned i = 0; i < cands->count; i++) {
         if (cands->packed[i] == packed)
            return true;
      }

      if (cands->count == PCO_MAX_DESC_CANDIDATES)
         return false;

      cands->packed[cands->count++] = packed;
      return true;
   }

   if (nir_def_instr(s.def)->type == nir_instr_type_undef)
      return true;

   /* Visited components per def, as a bit mask. */
   struct hash_entry *entry = _mesa_hash_table_search(visited, s.def);
   uintptr_t mask = entry ? (uintptr_t)entry->data : 0;
   if (mask & BITFIELD_BIT(s.comp))
      return true;

   if (++cands->nodes > PCO_MAX_DESC_NODES)
      return false;

   mask |= BITFIELD_BIT(s.comp);
   if (entry)
      entry->data = (void *)mask;
   else
      _mesa_hash_table_insert(visited, s.def, (void *)mask);

   if (nir_def_is_phi(s.def)) {
      nir_foreach_phi_src (src, nir_def_as_phi(s.def)) {
         if (!collect_desc_candidates(common,
                                      nir_get_scalar(src->src.ssa, s.comp),
                                      cands,
                                      visited)) {
            return false;
         }
      }
      return true;
   }

   if (nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_bcsel) {
      return collect_desc_candidates(common,
                                     nir_scalar_chase_alu_src(s, 1),
                                     cands,
                                     visited) &&
             collect_desc_candidates(common,
                                     nir_scalar_chase_alu_src(s, 2),
                                     cands,
                                     visited);
   }

   return false;
}

/* Emits a copy of the access per candidate, each with a constant set/binding, chained by ifs on the run-time
 * value. Returns the merged result (NULL if the access has none).
 */
static nir_def *emit_desc_ladder(nir_builder *b,
                                 nir_intrinsic_instr *intr,
                                 unsigned index_src,
                                 nir_def *packed,
                                 const struct desc_candidates *cands,
                                 unsigned i)
{
   bool last = i + 1 == cands->count;
   nir_if *nif = NULL;
   if (!last)
      nif = nir_push_if(b, nir_ieq_imm(b, packed, cands->packed[i]));

   nir_def *index = nir_vector_insert_imm(b,
                                          intr->src[index_src].ssa,
                                          nir_imm_int(b, cands->packed[i]),
                                          0);
   nir_intrinsic_instr *copy =
      nir_instr_as_intrinsic(nir_instr_clone(b->shader, &intr->instr));
   /* Not inserted yet, so not on any use list: set the source, do not rewrite it. */
   copy->src[index_src] = nir_src_for_ssa(index);
   nir_builder_instr_insert(b, &copy->instr);

   bool has_dest = nir_intrinsic_infos[intr->intrinsic].has_dest;
   nir_def *res = has_dest ? &copy->def : NULL;
   if (last)
      return res;

   nir_push_else(b, nif);
   nir_def *other = emit_desc_ladder(b, intr, index_src, packed, cands, i + 1);
   nir_pop_if(b, nif);

   return has_dest ? nir_if_phi(b, res, other) : NULL;
}

static bool lower_variable_descriptor(nir_builder *b,
                                      nir_intrinsic_instr *intr,
                                      void *cb_data)
{
   const pco_common_data *common = cb_data;
   unsigned index_src;

   switch (intr->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
   case nir_intrinsic_get_ssbo_size:
      index_src = nir_get_io_index_src_number(intr);
      break;

   case nir_intrinsic_is_null_descriptor:
      index_src = 0;
      break;

   default:
      return false;
   }

   nir_def *index = intr->src[index_src].ssa;
   if (nir_scalar_is_const(nir_scalar_resolved(index, 0)))
      return false;

   struct desc_candidates cands = { 0 };
   struct hash_table *visited = _mesa_pointer_hash_table_create(NULL);
   bool traced = collect_desc_candidates(common,
                                         nir_get_scalar(index, 0),
                                         &cands,
                                         visited);
   _mesa_hash_table_destroy(visited, NULL);

   b->cursor = nir_before_instr(&intr->instr);

   /* Fail closed: the backend must never see a set/binding that is not constant. A pointer that is undefined,
    * null or not traceable is treated as a null descriptor: loads, atomics and sizes give 0, stores are dropped.
    */
   if (!traced || !cands.count) {
      bool has_dest = nir_intrinsic_infos[intr->intrinsic].has_dest;
      if (has_dest) {
         nir_def *v = intr->intrinsic == nir_intrinsic_is_null_descriptor
                         ? nir_imm_true(b)
                         : nir_imm_zero(b, intr->def.num_components, intr->def.bit_size);
         nir_def_rewrite_uses(&intr->def, v);
      }
      nir_instr_remove(&intr->instr);
      return true;
   }
   nir_def *res = emit_desc_ladder(b,
                                   intr,
                                   index_src,
                                   nir_channel(b, index, 0),
                                   &cands,
                                   0);
   if (res)
      nir_def_rewrite_uses(&intr->def, res);

   nir_instr_remove(&intr->instr);
   return true;
}

static nir_def *array_elem_from_deref(nir_builder *b, nir_deref_instr *deref)
{
   nir_def *array_elem = nir_imm_int(b, 0);
   if (deref->deref_type != nir_deref_type_var) {
      assert(deref->deref_type == nir_deref_type_array);

      array_elem = deref->arr.index.ssa;

      deref = nir_deref_instr_parent(deref);
   }

   assert(deref->deref_type == nir_deref_type_var);
   return array_elem;
}

static inline bool is_comb_img_smp(unsigned desc_set,
                                   unsigned binding,
                                   const pco_common_data *common)
{
   const pco_descriptor_set_data *desc_set_data = &common->desc_sets[desc_set];
   assert(desc_set_data->bindings && binding < desc_set_data->binding_count);

   const pco_binding_data *binding_data = &desc_set_data->bindings[binding];
   return binding_data->is_img_smp;
}

static bool lower_tex_deref_to_binding(nir_builder *b,
                                       nir_tex_instr *tex,
                                       unsigned deref_index,
                                       pco_common_data *common)
{
   nir_tex_src *deref_src = &tex->src[deref_index];
   nir_deref_instr *deref = nir_def_as_deref(deref_src->src.ssa);

   b->cursor = nir_before_instr(&tex->instr);

   nir_variable *var = nir_deref_instr_get_variable(deref);
   assert(var);
   unsigned desc_set = var->data.descriptor_set;
   unsigned binding = var->data.binding;
   nir_def *elem = array_elem_from_deref(b, deref);

   set_resource_used(common, desc_set, binding);

   uint32_t desc_set_binding = pco_pack_desc(desc_set, binding);
   if (deref_src->src_type == nir_tex_src_texture_deref) {
      tex->texture_index = desc_set_binding;
      deref_src->src_type = nir_tex_src_backend1;
   } else {
      tex->sampler_index = desc_set_binding;
      deref_src->src_type = nir_tex_src_backend2;
   }

   /* Pass along the access flags via the backend flags */
   tex->backend_flags = var->data.access;

   nir_src_rewrite(&deref_src->src, elem);
   return true;
}

static bool
add_txf_sampler(nir_builder *b, nir_tex_instr *tex, pco_common_data *common)
{
   int deref_index = nir_tex_instr_src_index(tex, nir_tex_src_backend1);
   assert(deref_index >= 0);
   nir_tex_src *deref_src = &tex->src[deref_index];

   unsigned desc_set;
   unsigned binding;
   pco_unpack_desc(tex->texture_index, &desc_set, &binding);
   nir_def *elem = deref_src->src.ssa;

   /* XCLIPSE: always use the point sampler. Without integer lookups txf
    * samples at non-normalized float coords x.0, and a combined sampler with
    * linear filtering then blends texels x-1 and x (seen on the GE8320).
    */
   {
      desc_set = PCO_POINT_SAMPLER;
      binding = PCO_POINT_SAMPLER;
      elem = nir_imm_int(b, 0);

      common->uses.point_sampler = true;
   }

   tex->sampler_index = pco_pack_desc(desc_set, binding);
   nir_tex_instr_add_src(tex, nir_tex_src_backend2, elem);
   return true;
}

static inline bool
lower_tex_derefs(nir_builder *b, nir_tex_instr *tex, pco_common_data *common)
{
   int deref_index;
   bool progress = false;

   deref_index = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   if (deref_index >= 0)
      progress |= lower_tex_deref_to_binding(b, tex, deref_index, common);

   deref_index = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
   if (deref_index >= 0)
      progress |= lower_tex_deref_to_binding(b, tex, deref_index, common);
   else if (tex->op == nir_texop_txf || tex->op == nir_texop_txf_ms)
      progress |= add_txf_sampler(b, tex, common);

   return progress;
}

static bool
lower_image_derefs(nir_builder *b, nir_intrinsic_instr *intr, pco_data *data)
{
   nir_src *deref_src = &intr->src[0];
   nir_deref_instr *deref = nir_src_as_deref(*deref_src);
   b->cursor = nir_before_instr(&intr->instr);

   nir_variable *var = nir_deref_instr_get_variable(deref);
   assert(var);

   unsigned desc_set = var->data.descriptor_set;
   unsigned binding = var->data.binding;
   set_resource_used(&data->common, desc_set, binding);

   if (nir_intrinsic_format(intr) == PIPE_FORMAT_NONE)
      nir_intrinsic_set_format(intr, var->data.image.format);

   enum glsl_sampler_dim image_dim = nir_intrinsic_image_dim(intr);
   bool ia = image_dim == GLSL_SAMPLER_DIM_SUBPASS ||
             image_dim == GLSL_SAMPLER_DIM_SUBPASS_MS;

   if (ia) {
      unsigned ia_idx = var->data.index;
      bool onchip = data->fs.ia_formats[ia_idx] != PIPE_FORMAT_NONE;

      bool is_stencil = data->fs.ia_has_stencil & BITFIELD_BIT(ia_idx);
      is_stencil &= glsl_get_sampler_result_type(glsl_without_array_or_matrix(
                       var->type)) != GLSL_TYPE_FLOAT;
      onchip &= !is_stencil;

      if (onchip) {
         nir_def *elem = array_elem_from_deref(b, deref);
         nir_def *index = nir_vec4(b,
                                   nir_imm_int(b, desc_set),
                                   nir_imm_int(b, binding),
                                   elem,
                                   nir_imm_int(b, ia_idx));

         nir_intrinsic_set_access(intr, nir_intrinsic_access(intr) | var->data.access);

         nir_src_rewrite(deref_src, index);

         return true;
      }

      /* Sampler not needed for on-chip input attachments. */
      data->common.uses.ia_sampler = true;
   } else if (intr->intrinsic == nir_intrinsic_image_deref_load ||
              intr->intrinsic == nir_intrinsic_image_deref_store) {
      /* Sampler not needed for other types of image accesses. */
      data->common.uses.point_sampler = true;
   }

   nir_def *elem = array_elem_from_deref(b, deref);
   nir_def *index =
      nir_vec3(b, nir_imm_int(b, desc_set), nir_imm_int(b, binding), elem);

   nir_intrinsic_set_access(intr, nir_intrinsic_access(intr) | var->data.access);

   nir_src_rewrite(deref_src, index);

   return true;
}

static bool lower_is_null_descriptor(nir_builder *b, nir_intrinsic_instr *intr)
{
   nir_src *deref_src = &intr->src[0];
   nir_deref_instr *deref = nir_src_as_deref(*deref_src);

   /* Will be taken care of by lower_load_vulkan_descriptor. */
   if (!deref)
      return false;

   b->cursor = nir_before_instr(&intr->instr);

   nir_variable *var = nir_deref_instr_get_variable(deref);
   assert(var);
   unsigned desc_set = var->data.descriptor_set;
   unsigned binding = var->data.binding;
   nir_def *elem = array_elem_from_deref(b, deref);

   uint32_t desc_set_binding = pco_pack_desc(desc_set, binding);
   nir_def *index = nir_vec2(b, nir_imm_int(b, desc_set_binding), elem);

   nir_src_rewrite(deref_src, index);
   return true;
}

/**
 * \brief Lowers a Vulkan-related texture instruction.
 *
 * \param[in] b NIR builder.
 * \param[in] tex NIR texture instruction.
 * \param[in] cb_data User callback data.
 * \return True if progress was made.
 */
static bool lower_vk_tex(nir_builder *b, nir_tex_instr *tex, void *cb_data)
{
   pco_data *data = cb_data;
   pco_common_data *common = &data->common;
   if (nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref) >= 0) {
      return lower_tex_derefs(b, tex, common);
   }
   return false;
}

/**
 * \brief Lowers a Vulkan-related intrinsic instruction.
 *
 * \param[in] b NIR builder.
 * \param[in] intr NIR intrinsic instruction.
 * \param[in] cb_data User callback data.
 * \return True if progress was made.
 */
static bool
lower_vk_intr(nir_builder *b, nir_intrinsic_instr *intr, void *cb_data)
{
   pco_data *data = cb_data;
   pco_common_data *common = &data->common;

   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_vulkan_resource_index:
      return lower_vulkan_resource_index(b, intr, common);

   case nir_intrinsic_vulkan_resource_reindex:
      return lower_vulkan_resource_reindex(b, intr);

   case nir_intrinsic_load_vulkan_descriptor:
      return lower_load_vulkan_descriptor(intr);

   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_input_attachment_load:
   case nir_intrinsic_image_deref_depth_input_attachment_load:
   case nir_intrinsic_image_deref_stencil_input_attachment_load:
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
   case nir_intrinsic_image_deref_size:
      return lower_image_derefs(b, intr, data);

   case nir_intrinsic_is_null_descriptor:
      return lower_is_null_descriptor(b, intr);

   default:
      break;
   }
   return false;
}

/**
 * \brief Vulkan lowering pass.
 *
 * \param[in,out] shader NIR shader.
 * \param[in,out] data Shader data.
 * \return True if the pass made progress.
 */
bool pco_nir_lower_vk(nir_shader *shader, pco_data *data)
{
   bool progress = false;

   progress |= nir_shader_intrinsics_pass(shader,
                                          lower_vk_intr,
                                          nir_metadata_control_flow,
                                          data);
   progress |= nir_shader_tex_pass(shader,
                                   lower_vk_tex,
                                   nir_metadata_control_flow,
                                   data);
   progress |= nir_shader_intrinsics_pass(shader,
                                          lower_variable_descriptor,
                                          nir_metadata_none,
                                          &data->common);

   return progress;
}
