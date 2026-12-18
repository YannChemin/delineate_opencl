/*
 * MODULE:     delineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    The selftest and its data folder.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#ifndef DELINEATECL_SELFTEST_H
#define DELINEATECL_SELFTEST_H

/* $DELINEATECL_SELFTEST_DIR, else the installed folder. */
const char *selftest_default_dir(void);
/* delineatecl selftest [...]: 0 passed, 1 failed, 77 skipped (no model). */
int cmd_selftest(int argc, char **argv);

#endif
