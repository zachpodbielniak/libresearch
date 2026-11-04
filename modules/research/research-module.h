/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* research-module.h - the research module type */

#ifndef LRS_RESEARCH_MODULE_H
#define LRS_RESEARCH_MODULE_H

#include <libresearch.h>

G_BEGIN_DECLS

#define LRS_RESEARCH_TYPE_MODULE (lrs_research_module_get_type())
G_DECLARE_FINAL_TYPE(LrsResearchModule, lrs_research_module, LRS_RESEARCH, MODULE, LrsModule)

G_END_DECLS

#endif /* LRS_RESEARCH_MODULE_H */
