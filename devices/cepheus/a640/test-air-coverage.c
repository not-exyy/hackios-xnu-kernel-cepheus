// SPDX-License-Identifier: MIT
// Feed the wrapped bitcode to the same reader as the A640 Metal bundle.
#include "air_module.h"
#include "util/ralloc.h"
#include <string.h>

int main(void)
{
    unsigned char bytes[65536];
    size_t count = fread(bytes, 1, sizeof(bytes), stdin);
    if (!count || !feof(stdin) || ferror(stdin))
        return 2;
    const char *why = NULL;
    void *ctx = ralloc_context(NULL);
    struct air_module *m = air_module_read(ctx, bytes, count, &why);
    int status = 1;
    if (!m) {
        fprintf(stderr, "%s\n", why ? why : "AIR read failed");
        goto done;
    }

    const struct air_function *f = air_module_find_function(m, "coverage_fs");
    if (!m->triple || strcmp(m->triple, "air64-apple-ios16.5.0") ||
        !f || f->is_declaration || f->num_args != 1 || f->num_blocks != 1 ||
        f->blocks[0].num_insts != 2 || m->num_named_md != 3)
        goto mismatch;
    const struct air_inst *add = f->blocks[0].insts[0];
    const struct air_inst *ret = f->blocks[0].insts[1];
    if (add->op != AIR_OP_BINOP || add->sub != AIR_BINOP_ADD ||
        add->num_operands != 2 || add->operands[0] != f->args ||
        ret->op != AIR_OP_RET || ret->num_operands != 1 || ret->operands[0] != &add->base)
        goto mismatch;
    const struct air_constant *c = air_value_as_constant(add->operands[1]);
    if (!c || c->ckind != AIR_CONST_DATA || c->num_elems != 2 ||
        c->data[0] != 0x3e000000 || c->data[1] != 0x3e800000)
        goto mismatch;
    printf("%s %s coverage_fs add(0.125,0.25) ret\n", m->identification, m->triple);
    for (unsigned i = 0; i < m->num_named_md; i++)
        puts(m->named_md[i].name);
    status = 0;
    goto done;
mismatch:
    fprintf(stderr, "unexpected coverage_fs module or instructions\n");
done:
    ralloc_free(ctx);
    return status;
}
