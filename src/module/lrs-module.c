/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-module.c - the base class of loadable modules and script plugins */

#include "lrs-error.h"
#include "module/lrs-module.h"

typedef struct
{
	gchar     *name;
	gchar     *description;
	gchar     *version;
	gchar     *path;
	GStrv      dependencies;
	gint       priority;
	gboolean   active;
	gboolean   opt_in;
} LrsModulePrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE(LrsModule, lrs_module, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_NAME,
	PROP_PRIORITY,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
lrs_module_dispose(GObject *object)
{
	LrsModule *self = LRS_MODULE(object);

	/* never leave hooks behind: a module dropped while active deactivates */
	if (lrs_module_is_active(self))
		lrs_module_deactivate(self);
	G_OBJECT_CLASS(lrs_module_parent_class)->dispose(object);
}

static void
lrs_module_finalize(GObject *object)
{
	LrsModulePrivate *priv = lrs_module_get_instance_private(LRS_MODULE(object));

	g_free(priv->name);
	g_free(priv->description);
	g_free(priv->version);
	g_free(priv->path);
	g_strfreev(priv->dependencies);
	G_OBJECT_CLASS(lrs_module_parent_class)->finalize(object);
}

static void
lrs_module_get_property(
	GObject     *object,
	guint        prop_id,
	GValue      *value,
	GParamSpec  *pspec
){
	LrsModulePrivate *priv = lrs_module_get_instance_private(LRS_MODULE(object));

	switch (prop_id) {
	case PROP_NAME:     g_value_set_string(value, priv->name); break;
	case PROP_PRIORITY: g_value_set_int(value, priv->priority); break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lrs_module_set_property(
	GObject       *object,
	guint          prop_id,
	const GValue  *value,
	GParamSpec    *pspec
){
	LrsModulePrivate *priv = lrs_module_get_instance_private(LRS_MODULE(object));

	switch (prop_id) {
	case PROP_NAME:
		g_free(priv->name);
		priv->name = g_value_dup_string(value);
		break;
	case PROP_PRIORITY:
		priv->priority = g_value_get_int(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static gboolean
lrs_module_real_configure(
	LrsModule    *self,
	YamlMapping  *config,
	GError      **error
){
	(void)self;
	(void)config;
	(void)error;
	return TRUE;
}

static gboolean
lrs_module_real_activate(
	LrsModule   *self,
	LrsContext  *context,
	GError     **error
){
	(void)self;
	(void)context;
	(void)error;
	return TRUE;
}

static void
lrs_module_real_deactivate(
	LrsModule  *self
){
	(void)self;
}

static void
lrs_module_class_init(LrsModuleClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lrs_module_dispose;
	object_class->finalize = lrs_module_finalize;
	object_class->get_property = lrs_module_get_property;
	object_class->set_property = lrs_module_set_property;
	klass->configure = lrs_module_real_configure;
	klass->activate = lrs_module_real_activate;
	klass->deactivate = lrs_module_real_deactivate;

	/**
	 * LrsModule:name:
	 *
	 * Unique module name; the key under `modules:` in the configuration.
	 */
	properties[PROP_NAME] = g_param_spec_string("name", NULL, NULL, NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsModule:priority:
	 *
	 * Dispatch order: lower runs first. Ties keep registration order.
	 */
	properties[PROP_PRIORITY] = g_param_spec_int("priority", NULL, NULL,
		G_MININT, G_MAXINT, 100, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
lrs_module_init(LrsModule *self)
{
	LrsModulePrivate *priv = lrs_module_get_instance_private(self);

	priv->priority = 100;
}

/**
 * lrs_module_set_info:
 * @self: a #LrsModule
 * @name: unique module name ([a-z0-9-])
 * @description: (nullable): one-line description
 * @version: (nullable): version string
 *
 * Sets the identity; call it from the subclass's init function.
 */
void
lrs_module_set_info(
	LrsModule    *self,
	const gchar  *name,
	const gchar  *description,
	const gchar  *version
){
	LrsModulePrivate *priv;

	g_return_if_fail(LRS_IS_MODULE(self));
	priv = lrs_module_get_instance_private(self);
	g_free(priv->name);
	g_free(priv->description);
	g_free(priv->version);
	priv->name = g_strdup(name);
	priv->description = g_strdup(description);
	priv->version = g_strdup(version);
}

/**
 * lrs_module_get_name:
 * @self: a #LrsModule
 *
 * Returns: (transfer none): the name; the type name when unset
 */
const gchar *
lrs_module_get_name(
	LrsModule  *self
){
	LrsModulePrivate *priv;

	g_return_val_if_fail(LRS_IS_MODULE(self), NULL);
	priv = lrs_module_get_instance_private(self);
	return priv->name != NULL ? priv->name : G_OBJECT_TYPE_NAME(self);
}

/**
 * lrs_module_get_description:
 * @self: a #LrsModule
 *
 * Returns: (transfer none) (nullable): the description
 */
const gchar *
lrs_module_get_description(
	LrsModule  *self
){
	LrsModulePrivate *priv;

	g_return_val_if_fail(LRS_IS_MODULE(self), NULL);
	priv = lrs_module_get_instance_private(self);
	return priv->description;
}

/**
 * lrs_module_get_version:
 * @self: a #LrsModule
 *
 * Returns: (transfer none) (nullable): the version
 */
const gchar *
lrs_module_get_version(
	LrsModule  *self
){
	LrsModulePrivate *priv;

	g_return_val_if_fail(LRS_IS_MODULE(self), NULL);
	priv = lrs_module_get_instance_private(self);
	return priv->version;
}

/**
 * lrs_module_get_priority:
 * @self: a #LrsModule
 *
 * Returns: the dispatch priority
 */
gint
lrs_module_get_priority(
	LrsModule  *self
){
	LrsModulePrivate *priv;

	g_return_val_if_fail(LRS_IS_MODULE(self), 100);
	priv = lrs_module_get_instance_private(self);
	return priv->priority;
}

/**
 * lrs_module_set_priority:
 * @self: a #LrsModule
 * @priority: lower runs first
 *
 * Changing the priority of an active module takes effect at the next
 * activation (dispatch lists are built once).
 */
void
lrs_module_set_priority(
	LrsModule  *self,
	gint        priority
){
	g_return_if_fail(LRS_IS_MODULE(self));
	g_object_set(self, "priority", priority, NULL);
}

/**
 * lrs_module_get_dependencies:
 * @self: a #LrsModule
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): names of
 *   modules that must be active first
 */
const gchar * const *
lrs_module_get_dependencies(
	LrsModule  *self
){
	LrsModulePrivate *priv;

	g_return_val_if_fail(LRS_IS_MODULE(self), NULL);
	priv = lrs_module_get_instance_private(self);
	return (const gchar * const *)priv->dependencies;
}

/**
 * lrs_module_set_dependencies:
 * @self: a #LrsModule
 * @dependencies: (nullable) (array zero-terminated=1): module names
 *
 * Declares required modules; call it from the subclass's init function.
 */
void
lrs_module_set_dependencies(
	LrsModule            *self,
	const gchar * const  *dependencies
){
	LrsModulePrivate *priv;

	g_return_if_fail(LRS_IS_MODULE(self));
	priv = lrs_module_get_instance_private(self);
	g_strfreev(priv->dependencies);
	priv->dependencies = g_strdupv((gchar **)dependencies);
}

/**
 * lrs_module_get_path:
 * @self: a #LrsModule
 *
 * Returns: (transfer none) (nullable): the file the module was loaded from
 */
const gchar *
lrs_module_get_path(
	LrsModule  *self
){
	LrsModulePrivate *priv;

	g_return_val_if_fail(LRS_IS_MODULE(self), NULL);
	priv = lrs_module_get_instance_private(self);
	return priv->path;
}

/**
 * lrs_module_set_path:
 * @self: a #LrsModule
 * @path: (nullable): where it was loaded from
 *
 * Records provenance; set by the manager.
 */
void
lrs_module_set_path(
	LrsModule    *self,
	const gchar  *path
){
	LrsModulePrivate *priv;

	g_return_if_fail(LRS_IS_MODULE(self));
	priv = lrs_module_get_instance_private(self);
	g_free(priv->path);
	priv->path = g_strdup(path);
}

/**
 * lrs_module_is_active:
 * @self: a #LrsModule
 *
 * Returns: %TRUE between a successful activation and deactivation
 */
gboolean
lrs_module_is_active(
	LrsModule  *self
){
	LrsModulePrivate *priv;

	g_return_val_if_fail(LRS_IS_MODULE(self), FALSE);
	priv = lrs_module_get_instance_private(self);
	return priv->active;
}

/**
 * lrs_module_configure: (skip)
 * @self: a #LrsModule
 * @config: (nullable): the modules.<name> mapping
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the configuration was accepted
 */
gboolean
lrs_module_configure(
	LrsModule    *self,
	YamlMapping  *config,
	GError      **error
){
	g_return_val_if_fail(LRS_IS_MODULE(self), FALSE);
	return LRS_MODULE_GET_CLASS(self)->configure(self, config, error);
}

/**
 * lrs_module_activate:
 * @self: a #LrsModule
 * @context: the running context
 * @error: return location for a #GError
 *
 * Active state is only published after the subclass succeeds. Activating
 * an active module is a no-op.
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_module_activate(
	LrsModule   *self,
	LrsContext  *context,
	GError     **error
){
	LrsModulePrivate *priv;

	g_return_val_if_fail(LRS_IS_MODULE(self), FALSE);
	priv = lrs_module_get_instance_private(self);
	if (priv->active)
		return TRUE;
	if (!LRS_MODULE_GET_CLASS(self)->activate(self, context, error))
		return FALSE;
	priv->active = TRUE;
	return TRUE;
}

/**
 * lrs_module_deactivate:
 * @self: a #LrsModule
 *
 * Deactivates; idempotent.
 */
void
lrs_module_deactivate(
	LrsModule  *self
){
	LrsModulePrivate *priv;

	g_return_if_fail(LRS_IS_MODULE(self));
	priv = lrs_module_get_instance_private(self);
	if (!priv->active)
		return;
	priv->active = FALSE;
	LRS_MODULE_GET_CLASS(self)->deactivate(self);
}

/**
 * lrs_module_set_opt_in:
 * @self: a module
 * @opt_in: %TRUE to stay inactive unless enabled explicitly
 *
 * An opt-in module is loaded but neither configured nor activated unless
 * the configuration says `modules.<name>.enabled: true`. Set it in the
 * module's instance init; meant for modules with a cost or a privacy
 * impact (the AI assistant), so installing one never turns it on.
 */
void
lrs_module_set_opt_in(
	LrsModule  *self,
	gboolean    opt_in
){
	LrsModulePrivate *priv;

	g_return_if_fail(LRS_IS_MODULE(self));
	priv = lrs_module_get_instance_private(self);
	priv->opt_in = opt_in;
}

/**
 * lrs_module_get_opt_in:
 * @self: a module
 *
 * Returns: whether @self needs `enabled: true` to run
 */
gboolean
lrs_module_get_opt_in(
	LrsModule  *self
){
	LrsModulePrivate *priv;

	g_return_val_if_fail(LRS_IS_MODULE(self), FALSE);
	priv = lrs_module_get_instance_private(self);
	return priv->opt_in;
}
