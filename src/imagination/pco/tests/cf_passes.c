/* SPDX-License-Identifier: MIT */

#include "pco_test_helpers.h"

static nir_shader nir = { .info.stage = MESA_SHADER_COMPUTE };

static pco_if *
append_if(pco_func *func, pco_ref cond)
{
   pco_if *pif = pco_if_create(func);
   pif->cf_node.parent = &func->cf_node;
   pif->cond = cond;
   list_addtail(&pif->cf_node.link, &func->body);
   return pif;
}

static void
add_if(pco_func *func, pco_ref cond, pco_ref dest)
{
   pco_if *pif = append_if(func, cond);
   add_block(func);

   pco_block *then = test_block(func, &pif->cf_node, &pif->then_body);
   then->cf_node.flag = PCO_CF_NODE_FLAG_IF_THEN;
   pco_builder b = pco_builder_create(func, pco_cursor_after_block(then));
   pco_mov(&b, dest, pco_one);
}

static bool
ssa_defined(pco_func *func, pco_ref ref)
{
   pco_foreach_instr_in_func (instr, func) {
      pco_foreach_instr_dest_ssa (dest, instr) {
         if (dest->val == ref.val)
            return true;
      }
   }
   return false;
}

static pco_ref
compare(pco_builder *b)
{
   pco_ref cond = pco_ref_new_ssa(b->func, 1, 1);
   pco_bcmp(b, cond, pco_ref_hwreg(0, PCO_REG_CLASS_TEMP), pco_zero,
            .tst_op_main = PCO_TST_OP_MAIN_EQUAL,
            .tst_type_main = PCO_TST_TYPE_MAIN_U32);
   return cond;
}

static void
test_if_uses(void)
{
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   pco_ref cond = compare(&b);
   pco_ref copy = pco_ref_new_ssa(func, 1, 1);
   pco_mov(&b, copy, cond);

   pco_ref standalone = compare(&b);
   pco_ref standalone_copy = pco_ref_new_ssa(func, 1, 1);
   pco_mov(&b, standalone_copy, standalone);

   add_if(func, cond, pco_ref_new_vreg(func));
   add_if(func, copy, pco_ref_new_vreg(func));

   CHECK(pco_opt(shader));
   /* An if condition is a use distinct from the MOV. */
   CHECK(ssa_defined(func, cond) && ssa_defined(func, copy));
   /* Back-propagation is still allowed for an actual single use. */
   CHECK(!ssa_defined(func, standalone) && ssa_defined(func, standalone_copy));

   ralloc_free(shader);
}

static void
test_else_only(bool predicated)
{
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;
   pco_if *pif = append_if(func, pco_zero);

   pco_block *first = test_block(func, &pif->cf_node, &pif->else_body);
   first->cf_node.flag = PCO_CF_NODE_FLAG_IF_ELSE;
   b.cursor = pco_cursor_after_block(first);
   pco_instr *mbyp = pco_mbyp(&b, pco_ref_new_vreg(func), pco_one);
   pco_block *last = first;
   if (!predicated) {
      last = test_block(func, &pif->cf_node, &pif->else_body);
      last->cf_node.flag = PCO_CF_NODE_FLAG_IF_ELSE;
      b.cursor = pco_cursor_after_block(last);
      pco_mbyp(&b, pco_ref_new_vreg(func), pco_zero);
   }
   add_block(func);

   CHECK(pco_cf(shader));
   CHECK(pco_ref_is_null(pif->cond) && pif->pred_exec == predicated);
   CHECK(list_is_empty(&pif->else_body));
   CHECK(pco_cf_node_head(&pif->then_body) == &first->cf_node);
   CHECK(pco_cf_node_tail(&pif->then_body) == &last->cf_node);
   CHECK(first->cf_node.flag == PCO_CF_NODE_FLAG_IF_THEN);
   CHECK(last->cf_node.flag == PCO_CF_NODE_FLAG_IF_THEN);

   if (predicated) {
      CHECK(pco_instr_get_exec_cnd(mbyp) == PCO_EXEC_CND_E1_Z1);
   } else {
      bool inverted_guard = false;
      pco_block *prologue = pco_cf_node_as_block(pco_cf_node_head(&pif->prologue));
      pco_foreach_instr_in_block (instr, prologue) {
         inverted_guard |= instr->op == PCO_OP_CNDST &&
                           pco_instr_get_cnd(instr) == PCO_CND_P0_TRUE;
      }
      CHECK(inverted_guard);
   }

   ralloc_free(shader);
}

static void
test_hw_comp_if_use(void)
{
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   pco_ref input = pco_ref_hwreg_vec(8, PCO_REG_CLASS_TEMP, 2);
   pco_ref cond = pco_ref_new_ssa32(func);
   pco_ref part = pco_ref_new_ssa32(func);
   pco_comp(&b, cond, input, pco_ref_val16(1));
   pco_comp(&b, part, cond, pco_ref_val16(0));
   pco_instr *read = pco_mbyp(&b, pco_ref_new_vreg(func), pco_ref_neg(part));

   add_if(func, cond, pco_ref_new_vreg(func));

   CHECK(pco_opt(shader));
   CHECK(ssa_defined(func, cond) && !ssa_defined(func, part));
   CHECK(pco_refs_are_equal(
      read->src[0], pco_ref_neg(pco_ref_hwreg(9, PCO_REG_CLASS_TEMP)), false));

   ralloc_free(shader);
}

static void
test_modifier_use_order(void)
{
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   pco_ref base_a = pco_ref_hwreg(2, PCO_REG_CLASS_TEMP);
   pco_ref base_b = pco_ref_hwreg(3, PCO_REG_CLASS_TEMP);
   pco_ref neg = pco_ref_new_ssa32(func);
   pco_ref floor = pco_ref_new_ssa32(func);
   pco_fneg(&b, neg, base_a);
   pco_fflr(&b, floor, base_b);
   pco_instr *use = pco_fadd(&b, pco_ref_new_ssa32(func), neg, floor);

   CHECK(pco_opt(shader));
   /* Both modifiers compete for src0. The later definition wins. */
   CHECK(pco_refs_are_equal(use->src[0], pco_ref_flr(base_b), false));
   CHECK(use->src[1].val == neg.val && pco_ref_is_ssa(use->src[1]));

   ralloc_free(shader);
}

enum cond_case {
   COND_SOLE,
   COND_SIBLING,
   COND_OPERAND,
   COND_P0,
   COND_XNOR,
   COND_XNOR_SHARED,
   COND_ELSE,
   COND_NESTED,
};

static pco_instr *
add_cond_body(pco_func *func, pco_if *pif, bool else_only)
{
   struct list_head *body = else_only ? &pif->else_body : &pif->then_body;
   pco_block *block = test_block(func, &pif->cf_node, body);
   block->cf_node.flag = else_only ? PCO_CF_NODE_FLAG_IF_ELSE : PCO_CF_NODE_FLAG_IF_THEN;
   pco_builder b = pco_builder_create(func, pco_cursor_after_block(block));
   return pco_mbyp(&b, pco_ref_new_vreg(func), pco_one);
}

static void
check_cond_test(pco_if *pif, bool folded, pco_ref input)
{
   CHECK(pco_ref_is_null(pif->cond));
   pco_block *prologue = pco_cf_node_as_block(pco_cf_node_head(&pif->prologue));
   unsigned pcmp = 0, tstz = 0, guards = 0;
   pco_foreach_instr_in_block (instr, prologue) {
      if (instr->op == PCO_OP_PCMP) {
         ++pcmp;
         CHECK(pco_refs_are_equal(instr->dest[0], pco_ref_pred(PCO_PRED_P0), true));
         CHECK(pco_refs_are_equal(instr->src[0], input, true));
         CHECK(pco_refs_are_equal(instr->src[1], pco_zero, true));
         CHECK(pco_instr_get_tst_op_main(instr) == PCO_TST_OP_MAIN_EQUAL);
      } else if (instr->op == PCO_OP_TSTZ) {
         ++tstz;
         CHECK(pco_refs_are_equal(instr->dest[1], pco_ref_pred(PCO_PRED_P0), true));
         CHECK(pco_refs_are_equal(instr->src[0], input, true));
      } else if (instr->op == PCO_OP_CNDST &&
                 pco_instr_get_cnd(instr) != PCO_CND_ALWAYS) {
         ++guards;
         CHECK(pco_instr_get_cnd(instr) == PCO_CND_P0_FALSE);
      }
   }
   CHECK(pcmp == folded && tstz == !folded);
   CHECK(guards == !pif->pred_exec);
}

static void
test_lower_if_uses(enum cond_case kind)
{
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   /* Unlike compare(), this BCMP can be hoisted to an if prologue. */
   pco_ref input = pco_ref_new_ssa32(func);
   pco_mbyp(&b, input, pco_one);
   pco_ref cmp = pco_ref_new_ssa(func, 1, 1);
   pco_bcmp(&b, cmp, input, pco_zero, .tst_op_main = PCO_TST_OP_MAIN_EQUAL,
            .tst_type_main = PCO_TST_TYPE_MAIN_U32);
   pco_instr *extra = NULL;
   if (kind == COND_OPERAND || kind == COND_XNOR_SHARED)
      extra = pco_mov(&b, pco_ref_new_ssa(func, 1, 1), cmp);
   if (kind == COND_P0) {
      pco_ref emc = pco_ref_new_vreg(func);
      pco_cndlt(&b, pco_ref_pred(PCO_PRED_PE), emc, pco_ref_pred(PCO_PRED_P0),
                emc, pco_ref_imm8(1), .exec_cnd = PCO_EXEC_CND_EX_ZX,
                .cnd = PCO_CND_ALWAYS);
   }

   bool wrapped = kind == COND_XNOR || kind == COND_XNOR_SHARED;
   pco_ref cond = cmp;
   if (wrapped) {
      cond = pco_ref_new_ssa(func, 1, 1);
      pco_logical(&b, cond, pco_ref_null(), cmp, pco_ref_null(), pco_zero,
                  .logiop = PCO_LOGIOP_XNOR);
   }

   pco_if *pif = append_if(func, cond);
   pco_instr *body = add_cond_body(func, pif, kind == COND_ELSE);
   pco_if *other = NULL;
   pco_instr *other_body = NULL;
   if (kind == COND_SIBLING) {
      add_block(func);
      other = append_if(func, cmp);
   } else if (kind == COND_NESTED) {
      other = pco_if_create(func);
      other->cond = cmp;
      other->cf_node.parent = &pif->cf_node;
      other->cf_node.flag = PCO_CF_NODE_FLAG_IF_THEN;
      list_addtail(&other->cf_node.link, &pif->then_body);
      pco_block *tail = test_block(func, &pif->cf_node, &pif->then_body);
      tail->cf_node.flag = PCO_CF_NODE_FLAG_IF_THEN;
   }
   if (other)
      other_body = add_cond_body(func, other, false);
   add_block(func);

   CHECK(pco_cf(shader));
   bool folded = kind == COND_SOLE || kind == COND_XNOR || kind == COND_ELSE;
   CHECK(ssa_defined(func, input) && ssa_defined(func, cmp) == !folded);
   if (wrapped)
      CHECK(!ssa_defined(func, cond));
   if (extra)
      CHECK(pco_refs_are_equal(extra->src[0], cmp, true));

   CHECK(pif->pred_exec == (kind != COND_NESTED));
   check_cond_test(pif, folded, folded ? input : cmp);
   CHECK(pco_instr_get_exec_cnd(body) ==
         (kind == COND_SOLE || kind == COND_XNOR_SHARED ? PCO_EXEC_CND_E1_Z1 :
          kind == COND_NESTED ? PCO_EXEC_CND_E1_ZX : PCO_EXEC_CND_E1_Z0));
   if (other) {
      CHECK(other->pred_exec);
      check_cond_test(other, false, cmp);
      CHECK(pco_instr_get_exec_cnd(other_body) == PCO_EXEC_CND_E1_Z0);
   }

   ralloc_free(shader);
}

int
main(void)
{
   test_if_uses();
   for (enum cond_case kind = COND_SOLE; kind <= COND_NESTED; ++kind)
      test_lower_if_uses(kind);
   test_else_only(true);
   test_else_only(false);
   test_modifier_use_order();
   test_hw_comp_if_use();
   return EXIT_SUCCESS;
}
