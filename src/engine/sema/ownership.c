#include "ownership.h"

#include "core_alloc.h"
#include "core_diagnostics.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* State of an owning variable. */
enum {
    OW_OWNED = 0,  /* holds exactly one reference                    */
    OW_MOVED = 1,  /* its reference was moved away                  */
    OW_MAYBE = 2,  /* moved on at least one path                     */
    OW_BORROW = 3  /* non-owning: parameter, self, weak, loop item  */
};

typedef struct {
    const char *name;
    const char *cls;
    int state;
    const char *borrow_of; /* set for a pointer aliasing an owner */
} ow_var;

typedef struct {
    tess_program *program;
    const char *src;
    size_t srclen;
    const char *path;
    const char *current_class;
    ow_var *vars;
    size_t var_count;
    size_t var_cap;
    size_t *scopes;
    size_t scope_count;
    size_t scope_cap;
    int unsafe_depth;
    bool returned; /* this path cannot fall through (a return was seen) */
    bool failed;
} ow_ctx;

typedef struct {
    size_t count;
    int *states;
} ow_snapshot;

static ow_var *ow_lookup(ow_ctx *c, const char *name);
static void ow_loop_merge(ow_ctx *c, ow_snapshot snap);
static tess_expr *ow_root_ident(tess_expr *e);

/* ---------- diagnostics ---------- */

static void ow_error(ow_ctx *c, uint32_t start, uint32_t end,
                     const char *msg) {
    if (c->failed) return;
    c->failed = true;
    const char *name = c->path != NULL ? c->path : "<input>";
    core_located *at = core_locate(c->src, c->srclen,
                                   (core_span){start, end}, msg);
    if (at == NULL) {
        fprintf(stderr, "%s: error: %s\n", name, msg);
        return;
    }
    if (core_diagnostics_json_mode()) {
        core_diagnostics_write_json(stderr, name, msg, at);
    } else {
        char *block = core_format_block(name, msg, at);
        if (block != NULL) {
            fputs(block, stderr);
            size_t n = strlen(block);
            if (n == 0 || block[n - 1] != '\n') fputc('\n', stderr);
            core_free(block);
        }
    }
    core_located_free(at);
}

/* ---------- declarations in the program ---------- */

static bool ow_is_class(ow_ctx *c, const char *name) {
    if (name == NULL || c->program == NULL) return false;
    for (size_t i = 0; i < c->program->count; i++) {
        tess_stmt *st = c->program->items[i];
        if (st != NULL && st->kind == TESS_STMT_CLASS &&
            st->as.class_decl != NULL &&
            strcmp(st->as.class_decl->name, name) == 0)
            return true;
    }
    return false;
}

static tess_class *ow_find_class(ow_ctx *c, const char *name) {
    if (name == NULL || c->program == NULL) return NULL;
    for (size_t i = 0; i < c->program->count; i++) {
        tess_stmt *st = c->program->items[i];
        if (st != NULL && st->kind == TESS_STMT_CLASS &&
            st->as.class_decl != NULL &&
            strcmp(st->as.class_decl->name, name) == 0)
            return st->as.class_decl;
    }
    return NULL;
}

static tess_field *ow_find_class_field(tess_class *cls, const char *name) {
    if (cls == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < cls->field_count; i++)
        if (strcmp(cls->fields[i].name, name) == 0) return &cls->fields[i];
    return NULL;
}

static tess_record *ow_find_record(ow_ctx *c, const char *name) {
    if (name == NULL || c->program == NULL) return NULL;
    for (size_t i = 0; i < c->program->count; i++) {
        tess_stmt *st = c->program->items[i];
        if (st != NULL && st->kind == TESS_STMT_RECORD &&
            st->as.record_decl != NULL &&
            strcmp(st->as.record_decl->name, name) == 0)
            return st->as.record_decl;
    }
    return NULL;
}

static tess_field *ow_find_record_field(tess_record *record, const char *name) {
    if (record == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < record->field_count; i++)
        if (strcmp(record->fields[i].name, name) == 0) return &record->fields[i];
    return NULL;
}

/* A record that (transitively) contains a class reference is an owner
 * aggregate, like a class instance. */
static bool ow_record_has_class(ow_ctx *c, const char *name, int depth) {
    if (name == NULL || depth > 32) return false;
    tess_record *record = ow_find_record(c, name);
    if (record == NULL || record->is_union) return false;
    for (size_t i = 0; i < record->field_count; i++) {
        const char *type = record->fields[i].type;
        if (type == NULL) continue;
        if (ow_is_class(c, type)) return true;
        if (ow_find_record(c, type) != NULL &&
            ow_record_has_class(c, type, depth + 1))
            return true;
    }
    return false;
}

/* Does the named type own references that strict mode must track? */
static bool ow_owner_type(ow_ctx *c, const char *name) {
    if (name == NULL) return false;
    if (ow_is_class(c, name)) return true;
    return ow_find_record(c, name) != NULL && ow_record_has_class(c, name, 0);
}

static const char *ow_fn_ret_type(ow_ctx *c, const char *name) {
    if (name == NULL || c->program == NULL) return NULL;
    for (size_t i = 0; i < c->program->count; i++) {
        tess_stmt *st = c->program->items[i];
        if (st != NULL && st->kind == TESS_STMT_FN &&
            st->as.fn.name != NULL && strcmp(st->as.fn.name, name) == 0)
            return st->as.fn.ret_type;
    }
    return NULL;
}

static const char *ow_method_ret_type(ow_ctx *c, tess_expr *obj,
                                      const char *method) {
    const char *cls_name = NULL;
    if (obj == NULL || method == NULL) return NULL;
    if (obj->kind == TESS_EXPR_IDENT) {
        ow_var *v = ow_lookup(c, obj->as.ident);
        cls_name = v != NULL ? v->cls : NULL;
        if (cls_name == NULL && ow_is_class(c, obj->as.ident))
            cls_name = obj->as.ident;
    }
    tess_class *cls = ow_find_class(c, cls_name);
    if (cls == NULL) return NULL;
    for (size_t i = 0; i < cls->method_count; i++)
        if (strcmp(cls->methods[i].name, method) == 0)
            return cls->methods[i].ret_type;
    return NULL;
}

/* Record type of an expression, when it is one. */
static const char *ow_expr_record(ow_ctx *c, tess_expr *e) {
    if (e == NULL) return NULL;
    if (e->kind == TESS_EXPR_RECORD_INIT) return e->as.record_init.type_name;
    if (e->kind == TESS_EXPR_IDENT) {
        ow_var *v = ow_lookup(c, e->as.ident);
        return v != NULL && ow_find_record(c, v->cls) != NULL ? v->cls : NULL;
    }
    if (e->kind == TESS_EXPR_CALL && e->as.call.callee != NULL &&
        e->as.call.callee->kind == TESS_EXPR_IDENT) {
        const char *ret = ow_fn_ret_type(c, e->as.call.callee->as.ident);
        return ow_find_record(c, ret) != NULL ? ret : NULL;
    }
    if (e->kind == TESS_EXPR_MEMBER) {
        const char *parent = ow_expr_record(c, e->as.member.object);
        tess_record *record = ow_find_record(c, parent);
        tess_field *field = ow_find_record_field(record, e->as.member.name);
        if (field != NULL && ow_find_record(c, field->type) != NULL)
            return field->type;
        const char *owner = NULL;
        if (e->as.member.object->kind == TESS_EXPR_IDENT) {
            ow_var *v = ow_lookup(c, e->as.member.object->as.ident);
            owner = v != NULL ? v->cls : NULL;
        }
        tess_class *cls = ow_find_class(c, owner);
        field = ow_find_class_field(cls, e->as.member.name);
        if (field != NULL && ow_find_record(c, field->type) != NULL)
            return field->type;
    }
    return NULL;
}

/* Class of an expression, when it denotes a class instance. */
static const char *ow_expr_class(ow_ctx *c, tess_expr *e) {
    if (e == NULL) return NULL;
    switch (e->kind) {
        case TESS_EXPR_IDENT: {
            if (strcmp(e->as.ident, "self") == 0) return c->current_class;
            ow_var *v = ow_lookup(c, e->as.ident);
            if (v != NULL) return v->cls;
            if (ow_is_class(c, e->as.ident)) return e->as.ident;
            if (c->current_class != NULL) {
                tess_class *cls = ow_find_class(c, c->current_class);
                tess_field *field = ow_find_class_field(cls, e->as.ident);
                if (field != NULL && ow_is_class(c, field->type))
                    return field->type;
            }
            return NULL;
        }
        case TESS_EXPR_MEMBER: {
            if (e->as.member.object != NULL &&
                e->as.member.object->kind == TESS_EXPR_IDENT &&
                e->as.member.name != NULL &&
                (strcmp(e->as.member.name, "new") == 0 ||
                 strcmp(e->as.member.name, "init") == 0) &&
                ow_is_class(c, e->as.member.object->as.ident))
                return e->as.member.object->as.ident;
            const char *owner = ow_expr_class(c, e->as.member.object);
            tess_class *cls = ow_find_class(c, owner);
            tess_field *field = ow_find_class_field(cls, e->as.member.name);
            if (field != NULL) return ow_is_class(c, field->type) ? field->type : NULL;
            tess_record *record = ow_find_record(c, ow_expr_record(c, e->as.member.object));
            field = ow_find_record_field(record, e->as.member.name);
            if (field != NULL) return ow_is_class(c, field->type) ? field->type : NULL;
            return NULL;
        }
        case TESS_EXPR_CALL: {
            tess_expr *callee = e->as.call.callee;
            if (callee == NULL) return NULL;
            if (callee->kind == TESS_EXPR_IDENT) {
                const char *name = callee->as.ident;
                if ((strcmp(name, "weak") == 0 || strcmp(name, "strong") == 0) &&
                    e->as.call.arg_count == 1)
                    return ow_expr_class(c, e->as.call.args[0]);
                const char *ret = ow_fn_ret_type(c, name);
                return ow_is_class(c, ret) ? ret : NULL;
            }
            if (callee->kind == TESS_EXPR_MEMBER) {
                const char *mname = callee->as.member.name;
                tess_expr *obj = callee->as.member.object;
                if (mname != NULL &&
                    (strcmp(mname, "new") == 0 || strcmp(mname, "init") == 0) &&
                    obj != NULL && obj->kind == TESS_EXPR_IDENT &&
                    ow_is_class(c, obj->as.ident))
                    return obj->as.ident;
                const char *ret = ow_method_ret_type(c, obj, mname);
                return ow_is_class(c, ret) ? ret : NULL;
            }
            return NULL;
        }
        default:
            return NULL;
    }
}

/* Owner type of a value: a class instance or an owning record. */
static const char *ow_value_type(ow_ctx *c, tess_expr *e) {
    const char *record = ow_expr_record(c, e);
    if (record != NULL && ow_record_has_class(c, record, 0)) return record;
    return ow_expr_class(c, e);
}

/* ---------- variable table ---------- */

static ow_var *ow_lookup(ow_ctx *c, const char *name) {
    if (c == NULL || name == NULL) return NULL;
    for (size_t i = c->var_count; i > 0; i--)
        if (strcmp(c->vars[i - 1].name, name) == 0) return &c->vars[i - 1];
    return NULL;
}

static bool ow_declare(ow_ctx *c, const char *name, const char *cls, int state) {
    if (name == NULL) return true;
    if (c->var_count == c->var_cap) {
        size_t cap = c->var_cap == 0 ? 16 : c->var_cap * 2;
        ow_var *grown = realloc(c->vars, cap * sizeof *grown);
        if (grown == NULL) { c->failed = true; return false; }
        c->vars = grown;
        c->var_cap = cap;
    }
    c->vars[c->var_count].name = name;
    c->vars[c->var_count].cls = cls;
    c->vars[c->var_count].state = state;
    c->vars[c->var_count].borrow_of = NULL;
    c->var_count++;
    return true;
}

static void ow_push_scope(ow_ctx *c) {
    if (c->scope_count == c->scope_cap) {
        size_t cap = c->scope_cap == 0 ? 16 : c->scope_cap * 2;
        size_t *grown = realloc(c->scopes, cap * sizeof *grown);
        if (grown == NULL) { c->failed = true; return; }
        c->scopes = grown;
        c->scope_cap = cap;
    }
    c->scopes[c->scope_count++] = c->var_count;
}

static void ow_pop_scope(ow_ctx *c) {
    if (c->scope_count == 0) return;
    c->var_count = c->scopes[--c->scope_count];
}

/* ---------- move and read checking ---------- */

static void ow_check_read(ow_ctx *c, tess_expr *e) {
    if (c->failed || e == NULL || e->kind != TESS_EXPR_IDENT) return;
    ow_var *v = ow_lookup(c, e->as.ident);
    if (v == NULL || v->cls == NULL) return;
    if (v->state == OW_MOVED) {
        char msg[256];
        snprintf(msg, sizeof msg, "use of moved value `%s`", e->as.ident);
        ow_error(c, e->start, e->end, msg);
    } else if (v->state == OW_MAYBE) {
        char msg[256];
        snprintf(msg, sizeof msg,
                 "value `%s` may have been moved here", e->as.ident);
        ow_error(c, e->start, e->end, msg);
    }
}

static void ow_scan(ow_ctx *c, tess_expr *e);

/* Move out of an expression when it is an owning variable; otherwise it is a
 * borrow (field read, call result, weak observation) and only scanned. */
static void ow_take(ow_ctx *c, tess_expr *e) {
    if (c->failed || e == NULL) return;
    if (e->kind == TESS_EXPR_IDENT) {
        ow_check_read(c, e);
        ow_var *v = ow_lookup(c, e->as.ident);
        if (v != NULL && v->cls != NULL && v->state != OW_BORROW &&
            ow_owner_type(c, v->cls)) {
            v->state = OW_MOVED;
            return;
        }
        return;
    }
    if (e->kind == TESS_EXPR_RECORD_INIT) {
        /* The aggregate takes ownership of its class-valued fields. */
        for (size_t i = 0; i < e->as.record_init.count; i++)
            ow_take(c, e->as.record_init.values[i]);
        return;
    }
    ow_scan(c, e);
}

/* Owner whose storage a borrow expression points into: an aliasing pointer
 * variable, `&owner` (also `&owner.field`) or a slice of the owner. */
static const char *ow_borrow_source(ow_ctx *c, tess_expr *e) {
    if (c == NULL || e == NULL) return NULL;
    if (e->kind == TESS_EXPR_IDENT) {
        ow_var *v = ow_lookup(c, e->as.ident);
        return v != NULL ? v->borrow_of : NULL;
    }
    tess_expr *base = NULL;
    if (e->kind == TESS_EXPR_UNARY && e->as.unary.op == TESS_UN_ADDRESS)
        base = ow_root_ident(e->as.unary.operand);
    else if (e->kind == TESS_EXPR_SLICE)
        base = ow_root_ident(e->as.slice.object);
    if (base == NULL) return NULL;
    ow_var *v = ow_lookup(c, base->as.ident);
    if (v != NULL && v->cls != NULL && ow_owner_type(c, v->cls))
        return v->name;
    return NULL;
}

/* A borrow may not outlive the local it points into. Without lifetimes the
 * checker rejects the conservative cases: an aliasing pointer or slice stored
 * in a field, returned, or passed to a call. Inside unsafe the obligations are
 * the programmer's, so the check is skipped there. */
static void ow_check_borrow_escape(ow_ctx *c, tess_expr *e) {
    if (c->failed || e == NULL || c->unsafe_depth > 0) return;
    const char *owner = ow_borrow_source(c, e);
    if (owner != NULL) {
        char msg[256];
        snprintf(msg, sizeof msg, "borrow of `%s` escapes its owner here",
                 owner);
        ow_error(c, e->start, e->end, msg);
        return;
    }
    /* A borrow nested in a value that is itself stored escapes with it. */
    if (e->kind == TESS_EXPR_ARRAY) {
        for (size_t i = 0; i < e->as.array.count; i++)
            ow_check_borrow_escape(c, e->as.array.items[i]);
    } else if (e->kind == TESS_EXPR_RECORD_INIT) {
        for (size_t i = 0; i < e->as.record_init.count; i++)
            ow_check_borrow_escape(c, e->as.record_init.values[i]);
    } else if (e->kind == TESS_EXPR_TERNARY) {
        ow_check_borrow_escape(c, e->as.ternary.then_expr);
        ow_check_borrow_escape(c, e->as.ternary.else_expr);
    }
}

static void ow_scan(ow_ctx *c, tess_expr *e) {
    if (c->failed || e == NULL) return;
    switch (e->kind) {
        case TESS_EXPR_INT:
        case TESS_EXPR_FLOAT:
        case TESS_EXPR_STRING:
        case TESS_EXPR_BOOL:
        case TESS_EXPR_NULL:
        case TESS_EXPR_MODULE:
            return;
        case TESS_EXPR_IDENT:
            ow_check_read(c, e);
            return;
        case TESS_EXPR_MEMBER:
            ow_scan(c, e->as.member.object);
            return;
        case TESS_EXPR_INDEX:
            ow_scan(c, e->as.index.object);
            ow_scan(c, e->as.index.index);
            return;
        case TESS_EXPR_CALL:
            ow_scan(c, e->as.call.callee);
            for (size_t i = 0; i < e->as.call.arg_count; i++) {
                ow_check_borrow_escape(c, e->as.call.args[i]);
                ow_scan(c, e->as.call.args[i]);
            }
            return;
        case TESS_EXPR_ASSIGN:
            ow_scan(c, e->as.assign.target);
            ow_take(c, e->as.assign.value);
            return;
        case TESS_EXPR_BINARY:
            ow_scan(c, e->as.binary.lhs);
            ow_scan(c, e->as.binary.rhs);
            return;
        case TESS_EXPR_UNARY:
            ow_scan(c, e->as.unary.operand);
            return;
        case TESS_EXPR_TERNARY:
            ow_scan(c, e->as.ternary.cond);
            ow_scan(c, e->as.ternary.then_expr);
            ow_scan(c, e->as.ternary.else_expr);
            return;
        case TESS_EXPR_ARRAY:
            for (size_t i = 0; i < e->as.array.count; i++)
                ow_scan(c, e->as.array.items[i]);
            return;
        case TESS_EXPR_SLICE:
            ow_scan(c, e->as.slice.object);
            ow_scan(c, e->as.slice.start);
            ow_scan(c, e->as.slice.end);
            return;
        case TESS_EXPR_RECORD_INIT:
            for (size_t i = 0; i < e->as.record_init.count; i++)
                ow_scan(c, e->as.record_init.values[i]);
            return;
    }
}

/* ---------- branch merging ---------- */

static ow_snapshot ow_save(ow_ctx *c) {
    ow_snapshot snap = {0};
    snap.count = c->var_count;
    if (snap.count == 0) return snap;
    snap.states = malloc(snap.count * sizeof *snap.states);
    if (snap.states == NULL) { c->failed = true; snap.count = 0; return snap; }
    for (size_t i = 0; i < snap.count; i++) snap.states[i] = c->vars[i].state;
    return snap;
}

static void ow_restore(ow_ctx *c, ow_snapshot snap) {
    c->var_count = snap.count;
    for (size_t i = 0; i < snap.count; i++) c->vars[i].state = snap.states[i];
}

static int ow_merge_state(int a, int b) {
    if (a == b) return a;
    if (a == OW_MOVED && b == OW_MOVED) return OW_MOVED;
    return OW_MAYBE;
}

/* Merge the states after a branch into the snapshot (then and else seen). */
static void ow_merge(ow_ctx *c, ow_snapshot snap, const int *other) {
    for (size_t i = 0; i < snap.count; i++)
        c->vars[i].state = ow_merge_state(other[i], c->vars[i].state);
}

static void ow_free_snapshot(ow_snapshot snap) { free(snap.states); }

/* ---------- statements ---------- */

static void ow_stmt(ow_ctx *c, tess_stmt *st);

static bool ow_block(ow_ctx *c, tess_stmt *body) {
    if (body == NULL || c->failed) return c != NULL && c->returned;
    if (body->kind == TESS_STMT_BLOCK) {
        ow_push_scope(c);
        for (size_t i = 0; i < body->as.block.count && !c->failed; i++) {
            if (c->returned) break;
            ow_stmt(c, body->as.block.items[i]);
        }
        ow_pop_scope(c);
    } else {
        ow_stmt(c, body);
    }
    return c->returned;
}

/* Base variable of a member/index chain (`x.a[0]` -> `x`). */
static tess_expr *ow_root_ident(tess_expr *e) {
    while (e != NULL) {
        if (e->kind == TESS_EXPR_IDENT) return e;
        if (e->kind == TESS_EXPR_MEMBER) { e = e->as.member.object; continue; }
        if (e->kind == TESS_EXPR_INDEX) { e = e->as.index.object; continue; }
        return NULL;
    }
    return NULL;
}

static void ow_declare_target(ow_ctx *c, tess_expr *target, tess_expr *value,
                              const char *declared_type) {
    if (target == NULL || target->kind != TESS_EXPR_IDENT) return;
    const char *cls = NULL;
    if (declared_type != NULL &&
        (ow_owner_type(c, declared_type) ||
         ow_is_class(c, declared_type) ||
         ow_find_record(c, declared_type) != NULL))
        cls = declared_type;
    if (cls == NULL) cls = ow_value_type(c, value);
    bool weak_value = value != NULL && value->kind == TESS_EXPR_CALL &&
        value->as.call.callee != NULL &&
        value->as.call.callee->kind == TESS_EXPR_IDENT &&
        value->as.call.callee->as.ident != NULL &&
        strcmp(value->as.call.callee->as.ident, "weak") == 0;
    /* A pointer or slice produced from an owner aliases it; it must not
     * escape while the owner is alive. */
    const char *borrow_of = ow_borrow_source(c, value);
    ow_var *existing = ow_lookup(c, target->as.ident);
    int state = (weak_value || borrow_of != NULL) ? OW_BORROW : OW_OWNED;
    if (existing != NULL) {
        existing->cls = cls;
        existing->state = state;
        existing->borrow_of = borrow_of;
    } else {
        ow_declare(c, target->as.ident, cls, state);
        ow_var *declared = ow_lookup(c, target->as.ident);
        if (declared != NULL) declared->borrow_of = borrow_of;
    }
}

static void ow_stmt(ow_ctx *c, tess_stmt *st) {
    if (c == NULL || st == NULL || c->failed) return;
    switch (st->kind) {
        case TESS_STMT_ASSIGN: {
            tess_expr *target = st->as.assign.target;
            tess_expr *value = st->as.assign.value;
            if (value == NULL) {
                ow_declare_target(c, target, NULL, st->as.assign.declared_type);
                return;
            }
            if (target != NULL && target->kind == TESS_EXPR_IDENT &&
                ow_lookup(c, target->as.ident) == NULL &&
                st->as.assign.declared_type == NULL) {
                /* `let x = value;`: move or borrow the value first. */
                ow_take(c, value);
                ow_declare_target(c, target, value, NULL);
                return;
            }
            if (target != NULL && target->kind == TESS_EXPR_IDENT) {
                ow_take(c, value);
                ow_declare_target(c, target, value, st->as.assign.declared_type);
                return;
            }
            /* Field or element store: the container is read, the value moves. */
            ow_scan(c, target);
            ow_check_borrow_escape(c, value);
            ow_take(c, value);
            return;
        }
        case TESS_STMT_EXPR:
            ow_scan(c, st->as.expr);
            return;
        case TESS_STMT_IF: {
            ow_scan(c, st->as.if_stmt.cond);
            if (c->failed) return;
            ow_snapshot snap = ow_save(c);
            c->returned = false;
            ow_block(c, st->as.if_stmt.then_branch);
            bool then_ret = c->returned;
            int *then_states = NULL;
            if (!c->failed && snap.count != 0) {
                then_states = malloc(snap.count * sizeof *then_states);
                if (then_states == NULL) { c->failed = true; }
                else for (size_t i = 0; i < snap.count; i++)
                    then_states[i] = c->vars[i].state;
            }
            ow_restore(c, snap);
            c->returned = false;
            if (!c->failed) ow_block(c, st->as.if_stmt.else_branch);
            bool else_ret = c->returned;
            if (!c->failed && then_states != NULL) {
                if (then_ret && else_ret) {
                    /* Both branches return: nothing falls through. */
                    c->returned = true;
                } else if (then_ret) {
                    /* Keep the else states already in place. */
                } else if (else_ret) {
                    for (size_t i = 0; i < snap.count; i++)
                        c->vars[i].state = then_states[i];
                } else {
                    ow_merge(c, snap, then_states);
                }
                c->var_count = snap.count;
            }
            free(then_states);
            ow_free_snapshot(snap);
            return;
        }
        case TESS_STMT_WHILE: {
            ow_scan(c, st->as.while_stmt.cond);
            ow_snapshot snap = ow_save(c);
            ow_block(c, st->as.while_stmt.body);
            c->returned = false;
            ow_loop_merge(c, snap);
            ow_free_snapshot(snap);
            return;
        }
        case TESS_STMT_FOR: {
            ow_push_scope(c);
            if (st->as.for_stmt.foreach) {
                ow_scan(c, st->as.for_stmt.iterable);
                if (st->as.for_stmt.foreach_var != NULL)
                    ow_declare(c, st->as.for_stmt.foreach_var, NULL,
                               OW_BORROW);
                ow_snapshot snap = ow_save(c);
                ow_block(c, st->as.for_stmt.body);
                c->returned = false;
                ow_loop_merge(c, snap);
                ow_free_snapshot(snap);
            } else {
                if (st->as.for_stmt.init != NULL)
                    ow_stmt(c, st->as.for_stmt.init);
                ow_scan(c, st->as.for_stmt.condition);
                ow_snapshot snap = ow_save(c);
                ow_scan(c, st->as.for_stmt.step);
                ow_block(c, st->as.for_stmt.body);
                c->returned = false;
                ow_loop_merge(c, snap);
                ow_free_snapshot(snap);
            }
            ow_pop_scope(c);
            return;
        }
        case TESS_STMT_RETURN:
            ow_check_borrow_escape(c, st->as.ret);
            ow_take(c, st->as.ret);
            c->returned = true;
            return;
        case TESS_STMT_BLOCK:
            ow_block(c, st);
            return;
        case TESS_STMT_UNSAFE:
            c->unsafe_depth++;
            ow_stmt(c, st->as.unsafe_body);
            c->unsafe_depth--;
            return;
        default:
            return;
    }
}

/* After a loop, a variable moved inside may or may not be moved. */
static void ow_loop_merge(ow_ctx *c, ow_snapshot snap) {
    for (size_t i = 0; i < snap.count; i++) {
        int before = snap.states[i];
        int after = c->vars[i].state;
        if (before == after) continue;
        if (after == OW_MOVED || after == OW_MAYBE) c->vars[i].state = OW_MAYBE;
        else c->vars[i].state = after;
    }
    c->var_count = snap.count;
}

/* ---------- entry points ---------- */

static void ow_check_params(ow_ctx *c, tess_param *params, size_t count) {
    for (size_t i = 0; i < count; i++) {
        const char *type = params[i].type;
        const char *cls = type != NULL && ow_is_class(c, type) ? type : NULL;
        ow_declare(c, params[i].name, cls, cls != NULL ? OW_BORROW : OW_OWNED);
    }
}

static void ow_check_function(ow_ctx *c, tess_stmt *fn) {
    c->returned = false;
    ow_push_scope(c);
    ow_check_params(c, fn->as.fn.params, fn->as.fn.param_count);
    ow_block(c, fn->as.fn.fn_body);
    ow_pop_scope(c);
}

static void ow_check_method(ow_ctx *c, tess_class *cls, tess_method *m) {
    c->current_class = cls->name;
    c->returned = false;
    ow_push_scope(c);
    ow_declare(c, "self", cls->name, OW_BORROW);
    ow_check_params(c, m->params, m->param_count);
    ow_block(c, m->body);
    ow_pop_scope(c);
    c->current_class = NULL;
}

bool tess_ownership_check(tess_program *program, const char *src, size_t srclen,
                          const char *path) {
    if (program == NULL) return true;
    ow_ctx c;
    memset(&c, 0, sizeof c);
    c.program = program;
    c.src = src;
    c.srclen = srclen;
    c.path = path;

    ow_push_scope(&c);
    for (size_t i = 0; i < program->count && !c.failed; i++) {
        tess_stmt *st = program->items[i];
        if (st == NULL) continue;
        if (st->kind == TESS_STMT_CLASS && st->as.class_decl != NULL) {
            tess_class *cls = st->as.class_decl;
            for (size_t j = 0; j < cls->method_count && !c.failed; j++)
                ow_check_method(&c, cls, &cls->methods[j]);
        } else if (st->kind == TESS_STMT_FN) {
            if (!st->as.fn.external)
                ow_check_function(&c, st);
        } else {
            /* Top-level statements run as the implicit main. */
            ow_stmt(&c, st);
        }
    }
    ow_pop_scope(&c);

    free(c.vars);
    free(c.scopes);
    return !c.failed;
}
