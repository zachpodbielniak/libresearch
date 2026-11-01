/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* index-module.h - the personal index module type */

#ifndef LRS_INDEX_MODULE_H
#define LRS_INDEX_MODULE_H

#include <libresearch.h>

G_BEGIN_DECLS

#define LRS_INDEX_TYPE_MODULE (lrs_index_module_get_type())
G_DECLARE_FINAL_TYPE(LrsIndexModule, lrs_index_module, LRS_INDEX, MODULE, LrsModule)

G_END_DECLS

#endif /* LRS_INDEX_MODULE_H */
