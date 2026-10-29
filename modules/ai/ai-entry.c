/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-entry.c - the exported entry points of ai.so */

#include "ai-module.h"

/* kept apart from the module code so test-ai can link that code too */
LRS_MODULE_DEFINE_ENTRY(LRS_AI_TYPE_MODULE)
