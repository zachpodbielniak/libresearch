/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* index-entry.c - the exported entry points of index.so */

#include "index-module.h"

/* kept apart from the module code so test-index can link that code too */
LRS_MODULE_DEFINE_ENTRY(LRS_INDEX_TYPE_MODULE)
