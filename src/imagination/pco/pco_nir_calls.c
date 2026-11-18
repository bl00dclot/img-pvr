/*
 * Copyright © 2026 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pco_nir_calls.c
 *
 * \brief XCLIPSE: keep large, multiply-called SPIR-V functions as subroutines.
 *
 * vk_spirv_to_nir() inlines every call. The port's std fragment shader calls a
 * texel helper from 6 places, which calls another from 5, which calls a third
 * from 2: 17.5k instruction groups where the vendor compiler emits 775 with
 * subroutines (lanes/calls.md). This runs in place of nir_inline_functions():
 * it picks the functions worth keeping, rewrites them to take their inputs and
 * give their outputs by value (pointer parameters become locals, shader-global
 * variables they touch are copied in and out), replaces each call by
 * call_pco(packed args) -> packed results, and inlines the rest.
 *
 * Callee: one parameter (the packed inputs, load_param 0), one bindgen_return
 * (the packed outputs). The function id is parameter 0's driver_attributes.
 */

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "pco.h"
#include "pco_internal.h"
#include "util/hash_table.h"
#include "util/u_dynarray.h"

#include <stdlib.h>

#define MAX_ITEMS 8
#define MAX_COMPS 16
/* The call itself costs about this many instruction groups (arg movs, br, lapc, result movs). */
#define CALL_COST 6

enum { ACC_R = 1, ACC_W = 2 };

struct item {
   nir_variable *var; /* shader_temp variable, or NULL for a pointer parameter */
   unsigned param;    /* parameter index when var is NULL */
   unsigned comps;
   unsigned acc;      /* ACC_R: copied in, ACC_W: copied out */
   unsigned type_idx; /* index into the callee's local variable list */
   const struct glsl_type *type;
};

struct fn {
   nir_function *f;
   unsigned sites;
   unsigned own;
   unsigned size;
   bool bad;
   bool keep;
   bool done;
   bool converted;
   unsigned id;
   unsigned n_items;
   struct item items[MAX_ITEMS];
   unsigned in_comps, out_comps;
   struct util_dynarray callees; /* struct fn * (with repetition) */
};

struct ctx {
   struct hash_table *fns;
   unsigned min_size;
};

/* An intrinsic with n result components, an optional source and index 0 (param_idx or base). */
static nir_def *mk_intr(nir_builder *b, nir_intrinsic_op op, unsigned n, nir_def *src, int idx)
{
   nir_intrinsic_instr *i = nir_intrinsic_instr_create(b->shader, op);
   i->num_components = n;
   if (src)
      i->src[0] = nir_src_for_ssa(src);
   if (op == nir_intrinsic_load_param) {
      nir_intrinsic_set_param_idx(i, idx);
      nir_intrinsic_set_arg_num_lsb_zero(i, 0);
   } else {
      nir_intrinsic_set_base(i, idx);
   }
   nir_def_init(&i->instr, &i->def, n, 32);
   nir_builder_instr_insert(b, &i->instr);
   return &i->def;
}

/* nir_vec only builds these sizes. */
static unsigned vec_size(unsigned n)
{
   return n <= 5 ? MAX2(n, 1) : n <= 8 ? 8 : 16;
}

static struct fn *fn_of(struct ctx *c, nir_function *f)
{
   struct hash_entry *e = _mesa_hash_table_search(c->fns, f);
   return e ? e->data : NULL;
}

static bool type_ok(const struct glsl_type *t)
{
   return glsl_type_is_vector_or_scalar(t) && glsl_get_bit_size(t) == 32 &&
          glsl_get_base_type(t) != GLSL_TYPE_BOOL;
}

static struct item *item_for_var(struct fn *fn, nir_variable *var)
{
   for (unsigned i = 0; i < fn->n_items; i++)
      if (fn->items[i].var == var)
         return &fn->items[i];
   if (fn->n_items == MAX_ITEMS || !type_ok(var->type)) {
      fn->bad = true;
      return NULL;
   }
   struct item *it = &fn->items[fn->n_items++];
   *it = (struct item){ .var = var, .comps = glsl_get_vector_elements(var->type), .type = var->type };
   return it;
}

static struct item *item_for_param(struct fn *fn, unsigned param, const struct glsl_type *t)
{
   for (unsigned i = 0; i < fn->n_items; i++)
      if (!fn->items[i].var && fn->items[i].param == param)
         return &fn->items[i];
   if (fn->n_items == MAX_ITEMS || !type_ok(t)) {
      fn->bad = true;
      return NULL;
   }
   struct item *it = &fn->items[fn->n_items++];
   *it = (struct item){ .param = param, .comps = glsl_get_vector_elements(t), .type = t };
   return it;
}

/* Direct load/store users only: returns the access bits, or 0 when something else uses the deref. */
static unsigned deref_accesses(nir_deref_instr *d)
{
   unsigned acc = 0;
   nir_foreach_use (use, &d->def) {
      nir_instr *p = nir_src_use_instr(use);
      if (p->type != nir_instr_type_intrinsic)
         return 0;
      switch (nir_instr_as_intrinsic(p)->intrinsic) {
      case nir_intrinsic_load_deref:
         acc |= ACC_R;
         break;
      case nir_intrinsic_store_deref:
         if (nir_src_use_instr(use) == p && use != &nir_instr_as_intrinsic(p)->src[0])
            return 0; /* the deref is the stored value */
         acc |= ACC_W;
         break;
      default:
         return 0;
      }
   }
   return acc;
}

static void analyse(struct ctx *c, struct fn *fn)
{
   nir_function_impl *impl = fn->f->impl;
   util_dynarray_init(&fn->callees, NULL);

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         switch (instr->type) {
         case nir_instr_type_call: {
            struct fn *callee = fn_of(c, nir_instr_as_call(instr)->callee);
            if (!callee) {
               fn->bad = true;
               break;
            }
            callee->sites++;
            util_dynarray_append(&fn->callees, callee);
            fn->own += CALL_COST;
            break;
         }
         case nir_instr_type_deref: {
            nir_deref_instr *d = nir_instr_as_deref(instr);
            if (d->deref_type == nir_deref_type_var) {
               if (d->modes & (nir_var_shader_in | nir_var_shader_out | nir_var_system_value |
                               nir_var_shader_call_data | nir_var_ray_hit_attrib))
                  fn->bad = true;
               if (d->modes == nir_var_shader_temp) {
                  struct item *it = item_for_var(fn, d->var);
                  unsigned acc = deref_accesses(d);
                  if (!it || !acc)
                     fn->bad = true;
                  else
                     it->acc |= acc;
               }
            }
            break;
         }
         case nir_instr_type_intrinsic: {
            nir_intrinsic_instr *i = nir_instr_as_intrinsic(instr);
            switch (i->intrinsic) {
            case nir_intrinsic_terminate:
            case nir_intrinsic_terminate_if:
            case nir_intrinsic_demote:
            case nir_intrinsic_demote_if:
            case nir_intrinsic_is_helper_invocation:
            case nir_intrinsic_barrier:
            case nir_intrinsic_load_input:
            case nir_intrinsic_load_interpolated_input:
            case nir_intrinsic_load_per_vertex_input:
               fn->bad = true;
               break;
            case nir_intrinsic_load_param:
            case nir_intrinsic_load_deref:
            case nir_intrinsic_store_deref:
            case nir_intrinsic_load_const_ir3:
               break;
            default:
               break;
            }
            if (i->intrinsic != nir_intrinsic_load_deref && i->intrinsic != nir_intrinsic_store_deref &&
                i->intrinsic != nir_intrinsic_load_param)
               fn->own++;
            break;
         }
         case nir_instr_type_alu:
         case nir_instr_type_tex:
            fn->own++;
            break;
         default:
            break;
         }
      }
   }

   /* Pointer parameters: each load_param is only cast to a plain pointee and loaded/stored. */
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic ||
             nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_param)
            continue;
         nir_intrinsic_instr *lp = nir_instr_as_intrinsic(instr);
         unsigned pidx = nir_intrinsic_param_idx(lp);
         nir_foreach_use (use, &lp->def) {
            nir_instr *p = nir_src_use_instr(use);
            if (p->type != nir_instr_type_deref ||
                nir_instr_as_deref(p)->deref_type != nir_deref_type_cast) {
               fn->bad = true;
               continue;
            }
            nir_deref_instr *cast = nir_instr_as_deref(p);
            struct item *it = item_for_param(fn, pidx, cast->type);
            unsigned acc = deref_accesses(cast);
            if (!it || !acc || glsl_get_vector_elements(cast->type) != it->comps)
               fn->bad = true;
            else
               /* SPIR-V does not say inout from out: a written parameter that is not the return slot may
                * be partly written (a component, or only on some paths), so it is copied in as well. */
               it->acc |= acc | ((acc & ACC_W) && !fn->f->params[pidx].is_return ? ACC_R : 0);
         }
      }
   }

   if (fn->f->num_params == 0 || fn->f->is_entrypoint || fn->f->cmat_call || fn->f->is_preamble)
      fn->bad = true;
}

/* Callee-first. */
static void decide(struct ctx *c, struct fn *fn)
{
   if (fn->done)
      return;
   fn->done = true;
   if (fn->callees.size) util_dynarray_foreach (&fn->callees, struct fn *, pc) {
      struct fn *callee = *pc;
      decide(c, callee);
      fn->bad |= callee->bad && !callee->keep;
      /* The globals the callee touches are touched by the caller's tree too. */
      for (unsigned i = 0; i < callee->n_items; i++) {
         if (!callee->items[i].var)
            continue;
         struct item *it = item_for_var(fn, callee->items[i].var);
         if (it)
            it->acc |= callee->items[i].acc;
      }
   }
   /* A global that is written may be written only on some paths or in part: copy it in too (trim_copy_in
    * drops that when the body provably overwrites it first). */
   for (unsigned i = 0; i < fn->n_items; i++)
      if (fn->items[i].var && (fn->items[i].acc & ACC_W))
         fn->items[i].acc |= ACC_R;
   fn->size = fn->own;
   if (fn->callees.size) util_dynarray_foreach (&fn->callees, struct fn *, pc) {
      struct fn *callee = *pc;
      fn->size += callee->keep ? CALL_COST : callee->size - 0;
   }
   fn->in_comps = fn->out_comps = 0;
   for (unsigned i = 0; i < fn->n_items; i++) {
      if (fn->items[i].acc & ACC_R)
         fn->in_comps += fn->items[i].comps;
      if (fn->items[i].acc & ACC_W)
         fn->out_comps += fn->items[i].comps;
   }
   fn->keep = !fn->bad && fn->sites >= 2 && fn->size >= c->min_size && fn->in_comps <= MAX_COMPS &&
              fn->out_comps <= MAX_COMPS;
}

/* A global is copied in unless the function writes it unconditionally before anything can read it:
 * the straight-line start of the body stores it fully with no call or read before. */
static void trim_copy_in(struct fn *fn)
{
   nir_function_impl *impl = fn->f->impl;
   for (unsigned i = 0; i < fn->n_items; i++) {
      struct item *it = &fn->items[i];
      if (!it->var || (it->acc & (ACC_R | ACC_W)) != (ACC_R | ACC_W))
         continue;
      nir_block *b0 = nir_start_block(impl);
      bool first_is_store = false, stop = false;
      nir_foreach_instr (instr, b0) {
         if (instr->type == nir_instr_type_call ||
             (instr->type == nir_instr_type_intrinsic &&
              nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_call_pco)) {
            stop = true;
            break;
         }
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *i2 = nir_instr_as_intrinsic(instr);
         if (i2->intrinsic != nir_intrinsic_load_deref && i2->intrinsic != nir_intrinsic_store_deref)
            continue;
         nir_deref_instr *d = nir_src_as_deref(i2->src[0]);
         if (d->deref_type != nir_deref_type_var || d->var != it->var)
            continue;
         first_is_store = i2->intrinsic == nir_intrinsic_store_deref &&
                          nir_intrinsic_write_mask(i2) == BITFIELD_MASK(it->comps);
         stop = true;
         break;
      }
      /* The block must also hold no control flow before it ends: b0 is straight-line by construction. */
      if (stop && first_is_store)
         it->acc &= ~ACC_R;
   }
}

static void count_comps(struct fn *fn)
{
   fn->in_comps = fn->out_comps = 0;
   for (unsigned i = 0; i < fn->n_items; i++) {
      if (fn->items[i].acc & ACC_R)
         fn->in_comps += fn->items[i].comps;
      if (fn->items[i].acc & ACC_W)
         fn->out_comps += fn->items[i].comps;
   }
}

/* Rewrite the callee's body: locals for the pointer parameters and the globals, copy-in at the start,
 * one packed return at the end. */
static void prep_callee(struct fn *fn)
{
   nir_function_impl *impl = fn->f->impl;
   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_variable *locals[MAX_ITEMS];
   for (unsigned i = 0; i < fn->n_items; i++)
      locals[i] = nir_local_variable_create(impl, fn->items[i].type, "pco_call_local");

   /* Redirect uses. */
   nir_foreach_block_safe (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type == nir_instr_type_deref) {
            nir_deref_instr *d = nir_instr_as_deref(instr);
            if (d->deref_type == nir_deref_type_var && d->modes == nir_var_shader_temp) {
               for (unsigned i = 0; i < fn->n_items; i++) {
                  if (fn->items[i].var == d->var) {
                     d->var = locals[i];
                     d->modes = nir_var_function_temp;
                  }
               }
            } else if (d->deref_type == nir_deref_type_cast &&
                       nir_def_instr(d->parent.ssa)->type == nir_instr_type_intrinsic &&
                       nir_instr_as_intrinsic(nir_def_instr(d->parent.ssa))->intrinsic ==
                          nir_intrinsic_load_param) {
               nir_intrinsic_instr *lp =
                  nir_instr_as_intrinsic(nir_def_instr(d->parent.ssa));
               unsigned pidx = nir_intrinsic_param_idx(lp);
               for (unsigned i = 0; i < fn->n_items; i++) {
                  if (!fn->items[i].var && fn->items[i].param == pidx) {
                     b.cursor = nir_before_instr(instr);
                     nir_deref_instr *nd = nir_build_deref_var(&b, locals[i]);
                     nir_def_replace(&d->def, &nd->def);
                     break;
                  }
               }
            }
         }
      }
   }
   /* Drop the old load_params (now unused). */
   nir_foreach_block_safe (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_param)
            nir_instr_remove(instr);
      }
   }

   /* Packed parameter. */
   unsigned n_in = vec_size(fn->in_comps);
   nir_parameter *np = rzalloc_array(fn->f->shader, nir_parameter, 1);
   np[0] = (nir_parameter){ .num_components = n_in, .bit_size = 32, .driver_attributes = fn->id };
   fn->f->params = np;
   fn->f->num_params = 1;

   b.cursor = nir_before_impl(impl);
   nir_def *packed = mk_intr(&b, nir_intrinsic_load_param, n_in, NULL, 0);
   unsigned at = 0;
   for (unsigned i = 0; i < fn->n_items; i++) {
      if (!(fn->items[i].acc & ACC_R))
         continue;
      nir_def *v = nir_channels(&b, packed, BITFIELD_RANGE(at, fn->items[i].comps));
      at += fn->items[i].comps;
      nir_store_var(&b, locals[i], v, BITFIELD_MASK(fn->items[i].comps));
   }

   b.cursor = nir_after_impl(impl);
   nir_def *outs[MAX_COMPS];
   unsigned o = 0;
   for (unsigned i = 0; i < fn->n_items; i++) {
      if (!(fn->items[i].acc & ACC_W))
         continue;
      nir_def *v = nir_load_var(&b, locals[i]);
      for (unsigned ch = 0; ch < fn->items[i].comps; ch++)
         outs[o++] = nir_channel(&b, v, ch);
   }
   while (o < vec_size(fn->out_comps))
      outs[o++] = nir_imm_int(&b, 0);
   nir_bindgen_return(&b, nir_vec(&b, outs, o));
}

static void convert_call(struct ctx *c, struct fn *callee, nir_call_instr *call)
{
   nir_builder b = nir_builder_at(nir_before_instr(&call->instr));
   nir_def *args[MAX_COMPS];
   unsigned n = 0;
   for (unsigned i = 0; i < callee->n_items; i++) {
      struct item *it = &callee->items[i];
      if (!(it->acc & ACC_R))
         continue;
      nir_deref_instr *d = it->var ? nir_build_deref_var(&b, it->var)
                                   : nir_src_as_deref(call->params[it->param]);
      nir_def *v = nir_load_deref(&b, d);
      for (unsigned ch = 0; ch < it->comps; ch++)
         args[n++] = nir_channel(&b, v, ch);
   }
   while (n < vec_size(callee->in_comps))
      args[n++] = nir_imm_int(&b, 0);

   nir_def *res = mk_intr(&b, nir_intrinsic_call_pco, vec_size(callee->out_comps), nir_vec(&b, args, n), callee->id);

   unsigned at = 0;
   for (unsigned i = 0; i < callee->n_items; i++) {
      struct item *it = &callee->items[i];
      if (!(it->acc & ACC_W))
         continue;
      nir_def *v = nir_channels(&b, res, BITFIELD_RANGE(at, it->comps));
      at += it->comps;
      nir_deref_instr *d = it->var ? nir_build_deref_var(&b, it->var)
                                   : nir_src_as_deref(call->params[it->param]);
      nir_store_deref(&b, d, v, BITFIELD_MASK(it->comps));
   }
   nir_instr_remove(&call->instr);
}

void pco_nir_inline_functions(nir_shader *nir)
{
   struct ctx c = { .min_size = 100 };
   const char *env = getenv("PCO_CALLS_MIN");
   if (env && *env)
      c.min_size = atoi(env);

   if (PCO_DEBUG(NO_CALLS)) {
      NIR_PASS(_, nir, nir_inline_functions);
      nir_remove_non_cmat_call_entrypoints(nir);
      return;
   }

   void *mem = ralloc_context(NULL);
   c.fns = _mesa_pointer_hash_table_create(mem);
   unsigned n = 0;
   nir_foreach_function_impl (impl, nir) {
      struct fn *fn = rzalloc(mem, struct fn);
      fn->f = impl->function;
      fn->id = 1 + n++;
      _mesa_hash_table_insert(c.fns, impl->function, fn);
   }
   hash_table_foreach (c.fns, e)
      analyse(&c, e->data);
   hash_table_foreach (c.fns, e)
      decide(&c, e->data);

   /* Callee-first: prep, then convert every call to it. */
   bool any = false;
   hash_table_foreach (c.fns, e) {
      struct fn *fn = e->data;
      if (fn->keep)
         any = true;
   }

   /* Inline everything else first: the bodies the kept functions are rewritten from are then final. */
   hash_table_foreach (c.fns, e) {
      struct fn *fn = e->data;
      fn->f->keep_call = fn->keep;
   }
   NIR_PASS(_, nir, nir_inline_functions);

   if (any) {
      for (unsigned pass = 0; pass < n; pass++) {
         bool progress = false;
         hash_table_foreach (c.fns, e) {
            struct fn *fn = e->data;
            if (!fn->keep || fn->converted)
               continue;
            /* Ready when no call to a kept function is left in its body (the callees go first). */
            bool ready = true;
            nir_foreach_block (block, fn->f->impl)
               nir_foreach_instr (instr, block)
                  if (instr->type == nir_instr_type_call && nir_instr_as_call(instr)->callee->keep_call)
                     ready = false;
            if (!ready)
               continue;
            trim_copy_in(fn);
            count_comps(fn);
            prep_callee(fn);
            /* Convert every call to it, in every function. */
            hash_table_foreach (c.fns, e2) {
               struct fn *g = e2->data;
               nir_foreach_block_safe (block, g->f->impl)
                  nir_foreach_instr_safe (instr, block)
                     if (instr->type == nir_instr_type_call &&
                         nir_instr_as_call(instr)->callee == fn->f)
                        convert_call(&c, fn, nir_instr_as_call(instr));
            }
            fn->f->keep_call = false;
            fn->f->dont_inline = true;
            fn->converted = true;
            progress = true;
         }
         if (!progress)
            break;
      }
   }

   nir_foreach_function_safe (f, nir) {
      struct fn *fn = fn_of(&c, f);
      if (!f->is_entrypoint && !(fn && fn->keep))
         exec_node_remove(&f->node);
   }
   ralloc_free(mem);
}

/**
 * Inline every call_pco back (the callee bodies are already lowered like their callers) and drop the
 * callees. Used when register allocation of the shader with calls fails.
 */
void pco_nir_uncall(pco_ctx *ctx, nir_shader *nir, pco_data *data)
{
   bool again = true;
   while (again) {
      again = false;
      nir_foreach_function_impl (impl, nir) {
         nir_foreach_block_safe (block, impl) {
            nir_foreach_instr_safe (instr, block) {
               if (instr->type != nir_instr_type_intrinsic ||
                   nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_call_pco)
                  continue;

               nir_intrinsic_instr *call = nir_instr_as_intrinsic(instr);
               unsigned id = nir_intrinsic_base(call);
               nir_function *callee = NULL;
               nir_foreach_function (f, nir)
                  if (f->num_params == 1 && f->params[0].driver_attributes == id)
                     callee = f;
               assert(callee && callee->impl);

               nir_builder b = nir_builder_at(nir_before_instr(instr));
               nir_def *arg = call->src[0].ssa;
               nir_def *ret = nir_inline_function_impl(&b, callee->impl, &arg, NULL);
               nir_def_replace(&call->def, ret);
               again = true;
               goto next_impl;
            }
         }
next_impl:;
      }
   }

   /* The NIR is already out of SSA: register declarations belong to the start block. */
   nir_foreach_function_impl (impl, nir) {
      /* All declarations to the top of the start block, in program order (pco_trans_nir numbers them as
       * it meets them, from 0). */
      struct util_dynarray decls;
      util_dynarray_init(&decls, NULL);
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_decl_reg)
               util_dynarray_append(&decls, instr);
         }
      }
      nir_cursor cur = nir_before_block(nir_start_block(impl));
      if (decls.size) {
         util_dynarray_foreach (&decls, nir_instr *, pi) {
            nir_instr_remove(*pi);
            nir_instr_insert(cur, *pi);
            cur = nir_after_instr(*pi);
         }
      }
      util_dynarray_fini(&decls);
   }
   nir_foreach_function_safe (f, nir)
      if (!f->is_entrypoint)
         exec_node_remove(&f->node);

   nir_foreach_function_impl (impl, nir) {
      nir_index_ssa_defs(impl);
      nir_progress(true, impl, nir_metadata_none);
      nir_metadata_require(impl, nir_metadata_control_flow);
   }
   /* ponytail: no re-optimisation (the NIR is out of SSA, pco_nir_opt would not do); the fallback shader is a
    * little looser than PCO_DEBUG=no_calls output. */
}
