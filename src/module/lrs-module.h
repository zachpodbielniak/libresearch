/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-module.h - the base class of loadable modules and script plugins */

#ifndef LRS_MODULE_H
#define LRS_MODULE_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include <gmodule.h>
#include <yaml-glib.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/**
 * LRS_MODULE_ABI_VERSION:
 *
 * Bumped whenever the module contract changes incompatibly. A module built
 * against another ABI is refused at load time with a clear error rather
 * than crashing.
 */
#define LRS_MODULE_ABI_VERSION (1)

/**
 * LRS_MODULE_REGISTER_SYMBOL:
 *
 * Name of the entry point every module and script plugin exports:
 * `GType libresearch_module_register(void)`.
 */
#define LRS_MODULE_REGISTER_SYMBOL "libresearch_module_register"

/**
 * LRS_MODULE_ABI_SYMBOL:
 *
 * Name of the ABI check every module exports:
 * `guint libresearch_module_abi(void)`.
 */
#define LRS_MODULE_ABI_SYMBOL "libresearch_module_abi"

/**
 * LRS_MODULE_DEFINE_ENTRY:
 * @TYPE: the module's GType expression, e.g. MY_TYPE_MODULE
 *
 * Defines the two exported entry points of a module. Use it once per
 * shared object or script.
 */
#define LRS_MODULE_DEFINE_ENTRY(TYPE) \
	G_MODULE_EXPORT guint libresearch_module_abi(void); \
	G_MODULE_EXPORT GType libresearch_module_register(void); \
	G_MODULE_EXPORT guint libresearch_module_abi(void) { return LRS_MODULE_ABI_VERSION; } \
	G_MODULE_EXPORT GType libresearch_module_register(void) { return (TYPE); }

#define LRS_TYPE_MODULE (lrs_module_get_type())
G_DECLARE_DERIVABLE_TYPE(LrsModule, lrs_module, LRS, MODULE, GObject)

/**
 * LrsModuleClass:
 * @parent_class: the parent class
 * @configure: receives the modules.<name> mapping (or %NULL) before
 *   activation; return %FALSE with an error to refuse the configuration
 * @activate: start the module; it may keep a reference to @context's
 *   services. A module that fails here is not active and its dependents
 *   are skipped
 * @deactivate: release what @activate acquired; called in reverse
 *   dependency order at shutdown
 *
 * A module contributes behaviour by also implementing hook interfaces
 * (#LrsEngineProvider, #LrsInfoboxProvider, #LrsQueryRewriter,
 * #LrsResultFilter, #LrsThemeProvider). The manager dispatches each hook
 * to active modules in ascending #LrsModule:priority order.
 */
struct _LrsModuleClass
{
	GObjectClass parent_class;

	gboolean  (*configure)   (LrsModule    *self,
	                          YamlMapping  *config,
	                          GError      **error);
	gboolean  (*activate)    (LrsModule    *self,
	                          LrsContext   *context,
	                          GError      **error);
	void      (*deactivate)  (LrsModule    *self);

	/*< private >*/
	gpointer padding[8];
};

void
lrs_module_set_info(
	LrsModule    *self,
	const gchar  *name,
	const gchar  *description,
	const gchar  *version
);

const gchar *
lrs_module_get_name(
	LrsModule  *self
);

const gchar *
lrs_module_get_description(
	LrsModule  *self
);

const gchar *
lrs_module_get_version(
	LrsModule  *self
);

gint
lrs_module_get_priority(
	LrsModule  *self
);

void
lrs_module_set_priority(
	LrsModule  *self,
	gint        priority
);

const gchar * const *
lrs_module_get_dependencies(
	LrsModule  *self
);

void
lrs_module_set_dependencies(
	LrsModule            *self,
	const gchar * const  *dependencies
);

void
lrs_module_set_opt_in(
	LrsModule  *self,
	gboolean    opt_in
);

gboolean
lrs_module_get_opt_in(
	LrsModule  *self
);

const gchar *
lrs_module_get_path(
	LrsModule  *self
);

void
lrs_module_set_path(
	LrsModule    *self,
	const gchar  *path
);

gboolean
lrs_module_is_active(
	LrsModule  *self
);

gboolean
lrs_module_configure(
	LrsModule    *self,
	YamlMapping  *config,
	GError      **error
);

gboolean
lrs_module_activate(
	LrsModule   *self,
	LrsContext  *context,
	GError     **error
);

void
lrs_module_deactivate(
	LrsModule  *self
);

G_END_DECLS

#endif /* LRS_MODULE_H */
