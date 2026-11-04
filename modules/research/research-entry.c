/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* research-entry.c - the exported entry points of research.so */

#include "research-module.h"

/* kept apart from the module code so test-research can link that code too */
LRS_MODULE_DEFINE_ENTRY(LRS_RESEARCH_TYPE_MODULE)
