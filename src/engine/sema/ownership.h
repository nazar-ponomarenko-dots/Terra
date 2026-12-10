#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "engine/frontend/ast.h"

/*
 * Strict ownership checking (--strict-ownership).
 *
 * Implements the affine rules described in MEMORY_MODEL.md (M5): a class
 * value has at most one owner, assigning it to a new owner moves it, and
 * using a moved value is an error. Method receivers, ordinary parameters,
 * weak references and field reads are borrows.
 *
 * The check is a static lint on the same program semantics; it never changes
 * generated code. Returns true when the program satisfies the rules.
 */
bool tess_ownership_check(tess_program *program, const char *src, size_t srclen,
                          const char *path);
