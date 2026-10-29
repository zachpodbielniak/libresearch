/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* decide-module.h - the decision module type */

#ifndef LRS_DECIDE_MODULE_H
#define LRS_DECIDE_MODULE_H

#include <libresearch.h>

G_BEGIN_DECLS

#define LRS_DECIDE_TYPE_MODULE (lrs_decide_module_get_type())
G_DECLARE_FINAL_TYPE(LrsDecideModule, lrs_decide_module, LRS_DECIDE, MODULE, LrsModule)

G_END_DECLS

#endif /* LRS_DECIDE_MODULE_H */
