/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-module.h - the AI summary module type */

#ifndef LRS_AI_MODULE_H
#define LRS_AI_MODULE_H

#include <libresearch.h>

G_BEGIN_DECLS

#define LRS_AI_TYPE_MODULE (lrs_ai_module_get_type())
G_DECLARE_FINAL_TYPE(LrsAiModule, lrs_ai_module, LRS_AI, MODULE, LrsModule)

G_END_DECLS

#endif /* LRS_AI_MODULE_H */
