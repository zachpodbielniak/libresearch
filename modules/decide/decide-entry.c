/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* decide-entry.c - the exported entry points of decide.so */

#include "decide-module.h"

/* kept apart from the module code so test-ai can link that code too */
LRS_MODULE_DEFINE_ENTRY(LRS_DECIDE_TYPE_MODULE)
