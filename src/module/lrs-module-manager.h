/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-module-manager.h - loading, ordering and dispatching modules */

#ifndef LRS_MODULE_MANAGER_H
#define LRS_MODULE_MANAGER_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include "lrs-types.h"
#include "module/lrs-module.h"
#include "config/lrs-config.h"

G_BEGIN_DECLS

#define LRS_TYPE_MODULE_MANAGER (lrs_module_manager_get_type())
G_DECLARE_FINAL_TYPE(LrsModuleManager, lrs_module_manager, LRS, MODULE_MANAGER, GObject)

LrsModuleManager *
lrs_module_manager_new(void);

gboolean
lrs_module_manager_register_type(
	LrsModuleManager  *self,
	GType              type,
	const gchar       *path,
	GError           **error
);

gboolean
lrs_module_manager_load_file(
	LrsModuleManager  *self,
	const gchar       *path,
	GError           **error
);

guint
lrs_module_manager_load_directory(
	LrsModuleManager  *self,
	const gchar       *directory
);

guint
lrs_module_manager_activate_all(
	LrsModuleManager  *self,
	LrsConfig         *config,
	LrsContext        *context
);

void
lrs_module_manager_deactivate_all(
	LrsModuleManager  *self
);

GPtrArray *
lrs_module_manager_list(
	LrsModuleManager  *self
);

LrsModule *
lrs_module_manager_find(
	LrsModuleManager  *self,
	const gchar       *name
);

const gchar * const *
lrs_module_manager_get_errors(
	LrsModuleManager  *self
);

GPtrArray *
lrs_module_manager_get_implementors(
	LrsModuleManager  *self,
	GType              interface_type
);

G_END_DECLS

#endif /* LRS_MODULE_MANAGER_H */
