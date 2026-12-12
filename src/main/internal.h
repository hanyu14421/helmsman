/*
 * The one function main.c and late.c share: the sequence at the end of a
 * bare-metal boot. Declared here rather than in include/helmsman because it is
 * the program's own shape, not a module other code may call.
 */
#ifndef HELMSMAN_MAIN_INTERNAL_H
#define HELMSMAN_MAIN_INTERNAL_H

#include <stdbool.h>
#include <stdio.h>

void hs_main_late_shutdown(void);

/* The --help text. */
void hs_main_usage(FILE *out);

/* --test-clock=: install the file-backed wall clock. False when the file is
 * not there yet, which is not fatal -- the option is for tests. */
bool hs_main_test_clock(const char *path);

#endif /* HELMSMAN_MAIN_INTERNAL_H */
