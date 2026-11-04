/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-module-manager.c - loading, ordering and dispatching modules */

#include "lrs-error.h"
#include "module/lrs-module-manager.h"
#include "module/lrs-script-loader.h"
#include "interfaces/lrs-interfaces.h"
#include "interfaces/lrs-web-extension.h"
#include <lql.h>

#include <gmodule.h>
#include <string.h>

/*
 * Lifecycle:
 *
 *   load    .so files are opened; .c files are compiled with crispy first.
 *           The ABI symbol is checked, the module is made resident (its
 *           code registers static GTypes and can never be unloaded safely)
 *           and the register symbol returns the module's GType, which is
 *           instantiated. Duplicate names are refused.
 *   activate  Modules disabled in the configuration are skipped. The rest
 *           are ordered so dependencies come first (cycles and missing
 *           dependencies are reported by name and those modules skipped),
 *           configured with modules.<name>, then activated. A failure only
 *           removes that module and anything depending on it.
 *   dispatch  For each hook interface the active implementors are kept in a
 *           list sorted by ascending priority, ties in registration order.
 *
 * Errors never abort startup: they are collected and reported by
 * `libresearch modules`, /api/v1/modules and the log.
 */

static const GType *
hook_interfaces(
	guint  *n
){
	static GType types[9];
	static gsize initialized = 0;

	if (g_once_init_enter(&initialized)) {
		types[0] = LRS_TYPE_ENGINE_PROVIDER;
		types[1] = LRS_TYPE_INFOBOX_PROVIDER;
		types[2] = LRS_TYPE_QUERY_REWRITER;
		types[3] = LRS_TYPE_RESULT_FILTER;
		types[4] = LRS_TYPE_THEME_PROVIDER;
		types[5] = LRS_TYPE_WEB_EXTENSION;
		types[6] = LQL_TYPE_FUNCTION_PROVIDER;
		types[7] = LQL_TYPE_SOURCE;
		types[8] = LQL_TYPE_SOURCE_PROVIDER;
		g_once_init_leave(&initialized, 1);
	}
	*n = G_N_ELEMENTS(types);
	return types;
}

struct _LrsModuleManager
{
	GObject      parent_instance;

	GPtrArray   *modules;       /* LrsModule, registration order (owned) */
	GPtrArray   *active;        /* LrsModule, activation order (borrowed) */
	GHashTable  *dispatch;      /* GType -> GPtrArray of LrsModule (borrowed) */
	GPtrArray   *errors;        /* gchar*, NULL terminated */
};

G_DEFINE_FINAL_TYPE(LrsModuleManager, lrs_module_manager, G_TYPE_OBJECT)

static void
lrs_module_manager_dispose(GObject *object)
{
	LrsModuleManager *self = LRS_MODULE_MANAGER(object);

	if (self->active != NULL)
		lrs_module_manager_deactivate_all(self);
	g_clear_pointer(&self->dispatch, g_hash_table_unref);
	g_clear_pointer(&self->active, g_ptr_array_unref);
	g_clear_pointer(&self->modules, g_ptr_array_unref);
	G_OBJECT_CLASS(lrs_module_manager_parent_class)->dispose(object);
}

static void
lrs_module_manager_finalize(GObject *object)
{
	g_ptr_array_unref(LRS_MODULE_MANAGER(object)->errors);
	G_OBJECT_CLASS(lrs_module_manager_parent_class)->finalize(object);
}

static void
lrs_module_manager_class_init(LrsModuleManagerClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lrs_module_manager_dispose;
	object_class->finalize = lrs_module_manager_finalize;
}

static void
lrs_module_manager_init(LrsModuleManager *self)
{
	self->modules = g_ptr_array_new_with_free_func(g_object_unref);
	self->active = g_ptr_array_new();
	self->dispatch = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
	                                       (GDestroyNotify)g_ptr_array_unref);
	self->errors = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(self->errors, NULL);
}

/**
 * lrs_module_manager_new:
 *
 * Returns: (transfer full): an empty manager
 */
LrsModuleManager *
lrs_module_manager_new(void)
{
	return g_object_new(LRS_TYPE_MODULE_MANAGER, NULL);
}

static void
add_error(
	LrsModuleManager  *self,
	const gchar       *message
){
	g_warning("module: %s", message);
	g_ptr_array_remove_index(self->errors, self->errors->len - 1);
	g_ptr_array_add(self->errors, g_strdup(message));
	g_ptr_array_add(self->errors, NULL);
}

/**
 * lrs_module_manager_get_errors:
 * @self: a #LrsModuleManager
 *
 * Returns: (transfer none) (array zero-terminated=1): every load,
 *   dependency and activation error so far
 */
const gchar * const *
lrs_module_manager_get_errors(
	LrsModuleManager  *self
){
	g_return_val_if_fail(LRS_IS_MODULE_MANAGER(self), NULL);
	return (const gchar * const *)self->errors->pdata;
}

static gboolean
name_is_valid(
	const gchar  *name
){
	const gchar *p;

	if (name == NULL || name[0] == '\0' || strlen(name) > 64)
		return FALSE;
	for (p = name; *p != '\0'; p++) {
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
			return FALSE;
	}
	return TRUE;
}

/**
 * lrs_module_manager_find:
 * @self: a #LrsModuleManager
 * @name: a module name
 *
 * Returns: (transfer none) (nullable): the module
 */
LrsModule *
lrs_module_manager_find(
	LrsModuleManager  *self,
	const gchar       *name
){
	guint i;

	g_return_val_if_fail(LRS_IS_MODULE_MANAGER(self), NULL);
	for (i = 0; i < self->modules->len; i++) {
		LrsModule *module = g_ptr_array_index(self->modules, i);

		if (g_strcmp0(lrs_module_get_name(module), name) == 0)
			return module;
	}
	return NULL;
}

/**
 * lrs_module_manager_register_type:
 * @self: a #LrsModuleManager
 * @type: a concrete subclass of #LrsModule
 * @path: (nullable): where it came from
 * @error: return location for a #GError
 *
 * Instantiates and registers a module type (used for loaded files and for
 * modules compiled into a host).
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_module_manager_register_type(
	LrsModuleManager  *self,
	GType              type,
	const gchar       *path,
	GError           **error
){
	g_autoptr(LrsModule) module = NULL;
	const gchar *name;

	g_return_val_if_fail(LRS_IS_MODULE_MANAGER(self), FALSE);

	if (type == G_TYPE_INVALID || !g_type_is_a(type, LRS_TYPE_MODULE) ||
	    G_TYPE_IS_ABSTRACT(type)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "%s: register function did not return a concrete LrsModule subclass",
		            path != NULL ? path : "module");
		return FALSE;
	}
	module = g_object_new(type, NULL);
	name = lrs_module_get_name(module);
	if (!name_is_valid(name)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "%s: invalid module name '%s' (use [A-Za-z0-9_-])",
		            path != NULL ? path : "module", name != NULL ? name : "");
		return FALSE;
	}
	if (lrs_module_manager_find(self, name) != NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "%s: a module named '%s' is already loaded from %s",
		            path != NULL ? path : "module", name,
		            lrs_module_get_path(lrs_module_manager_find(self, name)) != NULL ?
		            lrs_module_get_path(lrs_module_manager_find(self, name)) : "the host");
		return FALSE;
	}
	lrs_module_set_path(module, path);
	g_ptr_array_add(self->modules, g_steal_pointer(&module));
	return TRUE;
}

typedef guint (*AbiFunc)(void);
typedef GType (*RegisterFunc)(void);

/**
 * lrs_module_manager_load_file:
 * @self: a #LrsModuleManager
 * @path: a .so module or a .c script plugin
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the module was loaded and registered
 */
gboolean
lrs_module_manager_load_file(
	LrsModuleManager  *self,
	const gchar       *path,
	GError           **error
){
	g_autofree gchar *compiled = NULL;
	const gchar *so_path;
	GModule *handle;
	gpointer abi_symbol = NULL;
	gpointer register_symbol = NULL;
	guint abi;
	GType type;

	g_return_val_if_fail(LRS_IS_MODULE_MANAGER(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	if (!g_module_supported()) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_MODULE,
		                    "dynamic modules are not supported on this platform");
		return FALSE;
	}

	so_path = path;
	if (g_str_has_suffix(path, ".c")) {
		compiled = lrs_script_loader_compile(path, FALSE, error);
		if (compiled == NULL)
			return FALSE;
		so_path = compiled;
	}

	handle = g_module_open(so_path, G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL);
	if (handle == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE, "%s: %s", path, g_module_error());
		return FALSE;
	}
	if (!g_module_symbol(handle, LRS_MODULE_ABI_SYMBOL, &abi_symbol) || abi_symbol == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "%s: missing %s(); build it with LRS_MODULE_DEFINE_ENTRY()",
		            path, LRS_MODULE_ABI_SYMBOL);
		g_module_close(handle);
		return FALSE;
	}
	if (!g_module_symbol(handle, LRS_MODULE_REGISTER_SYMBOL, &register_symbol) ||
	    register_symbol == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE, "%s: missing %s()",
		            path, LRS_MODULE_REGISTER_SYMBOL);
		g_module_close(handle);
		return FALSE;
	}
	abi = ((AbiFunc)abi_symbol)();
	if (abi != LRS_MODULE_ABI_VERSION) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "%s: built for module ABI %u, this libresearch uses ABI %u; rebuild it",
		            path, abi, (guint)LRS_MODULE_ABI_VERSION);
		g_module_close(handle);
		return FALSE;
	}

	/* the register function defines static GTypes: the code must stay */
	g_module_make_resident(handle);
	type = ((RegisterFunc)register_symbol)();
	return lrs_module_manager_register_type(self, type, path, error);
}

static gint
compare_names(
	gconstpointer  a,
	gconstpointer  b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/**
 * lrs_module_manager_load_directory:
 * @self: a #LrsModuleManager
 * @directory: a directory of .so modules and .c script plugins
 *
 * Loads every module in name order. Failures are collected (see
 * lrs_module_manager_get_errors()) and do not stop the rest. A missing
 * directory is not an error.
 *
 * Returns: the number of modules loaded
 */
guint
lrs_module_manager_load_directory(
	LrsModuleManager  *self,
	const gchar       *directory
){
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GPtrArray) names = NULL;
	const gchar *name;
	guint loaded;
	guint i;

	g_return_val_if_fail(LRS_IS_MODULE_MANAGER(self), 0);
	dir = g_dir_open(directory, 0, NULL);
	if (dir == NULL)
		return 0;

	names = g_ptr_array_new_with_free_func(g_free);
	while ((name = g_dir_read_name(dir)) != NULL) {
		if (g_str_has_suffix(name, ".so") || g_str_has_suffix(name, ".c"))
			g_ptr_array_add(names, g_strdup(name));
	}
	g_ptr_array_sort(names, compare_names);

	loaded = 0;
	for (i = 0; i < names->len; i++) {
		g_autofree gchar *path = g_build_filename(directory, g_ptr_array_index(names, i), NULL);
		g_autoptr(GError) error = NULL;

		if (lrs_module_manager_load_file(self, path, &error))
			loaded++;
		else
			add_error(self, error->message);
	}
	return loaded;
}

/*
 * Whether @module runs under @config. modules.<name>.enabled decides;
 * when it is absent an ordinary module runs and an opt-in module
 * (lrs_module_set_opt_in()) does not.
 */
static gboolean
module_enabled(
	LrsConfig  *config,
	LrsModule  *module
){
	YamlMapping *settings;
	const gchar *enabled;
	gboolean opt_in = lrs_module_get_opt_in(module);

	settings = config != NULL ? lrs_config_get_module_config(config, lrs_module_get_name(module)) : NULL;
	enabled = settings != NULL ? yaml_mapping_get_string_member(settings, "enabled") : NULL;
	if (enabled == NULL)
		return !opt_in;
	if (g_ascii_strcasecmp(enabled, "true") == 0 || g_ascii_strcasecmp(enabled, "yes") == 0 ||
	    g_ascii_strcasecmp(enabled, "on") == 0)
		return TRUE;
	if (g_ascii_strcasecmp(enabled, "false") == 0 || g_ascii_strcasecmp(enabled, "no") == 0 ||
	    g_ascii_strcasecmp(enabled, "off") == 0)
		return FALSE;
	/* anything else: the module's own default */
	return !opt_in;
}

typedef enum
{
	MARK_NONE = 0,
	MARK_VISITING,
	MARK_DONE,
	MARK_FAILED
} Mark;

/*
 * Depth-first topological visit. Appends @module to @order after its
 * dependencies. Returns FALSE (and records why) if the module cannot run.
 */
static gboolean
visit(
	LrsModuleManager  *self,
	LrsModule         *module,
	GHashTable        *marks,
	GHashTable        *enabled,
	GPtrArray         *order
){
	const gchar * const *deps;
	Mark mark;
	guint i;

	mark = (Mark)GPOINTER_TO_INT(g_hash_table_lookup(marks, module));
	if (mark == MARK_DONE)
		return TRUE;
	if (mark == MARK_FAILED)
		return FALSE;
	if (mark == MARK_VISITING) {
		g_autofree gchar *message = g_strdup_printf("dependency cycle involving '%s'",
		                                            lrs_module_get_name(module));

		add_error(self, message);
		return FALSE;
	}
	g_hash_table_insert(marks, module, GINT_TO_POINTER(MARK_VISITING));

	deps = lrs_module_get_dependencies(module);
	for (i = 0; deps != NULL && deps[i] != NULL; i++) {
		LrsModule *dep = lrs_module_manager_find(self, deps[i]);

		if (dep == NULL || !g_hash_table_contains(enabled, dep)) {
			g_autofree gchar *message = g_strdup_printf(
				"'%s' requires module '%s', which is %s", lrs_module_get_name(module), deps[i],
				dep == NULL ? "not installed" : "disabled");

			add_error(self, message);
			g_hash_table_insert(marks, module, GINT_TO_POINTER(MARK_FAILED));
			return FALSE;
		}
		if (!visit(self, dep, marks, enabled, order)) {
			g_hash_table_insert(marks, module, GINT_TO_POINTER(MARK_FAILED));
			return FALSE;
		}
	}
	g_hash_table_insert(marks, module, GINT_TO_POINTER(MARK_DONE));
	g_ptr_array_add(order, module);
	return TRUE;
}

typedef struct
{
	LrsModule  *module;
	guint       order;
} Ranked;

static gint
compare_ranked(
	gconstpointer  a,
	gconstpointer  b
){
	const Ranked *ra = a;
	const Ranked *rb = b;
	gint pa = lrs_module_get_priority(ra->module);
	gint pb = lrs_module_get_priority(rb->module);

	/* relational, never subtraction: priorities may be G_MININT/G_MAXINT */
	if (pa != pb)
		return pa < pb ? -1 : 1;
	return (ra->order > rb->order) - (ra->order < rb->order);
}

static void
build_dispatch(
	LrsModuleManager  *self
){
	const GType *types;
	guint n_types;
	guint t;
	guint i;

	g_hash_table_remove_all(self->dispatch);
	types = hook_interfaces(&n_types);
	for (t = 0; t < n_types; t++) {
		GArray *ranked = g_array_new(FALSE, FALSE, sizeof(Ranked));
		GPtrArray *list = g_ptr_array_new();

		for (i = 0; i < self->modules->len; i++) {
			LrsModule *module = g_ptr_array_index(self->modules, i);
			Ranked r;

			if (!lrs_module_is_active(module) ||
			    !G_TYPE_CHECK_INSTANCE_TYPE(module, types[t]))
				continue;
			r.module = module;
			r.order = i;
			g_array_append_val(ranked, r);
		}
		g_array_sort(ranked, compare_ranked);
		for (i = 0; i < ranked->len; i++)
			g_ptr_array_add(list, g_array_index(ranked, Ranked, i).module);
		g_array_unref(ranked);
		g_hash_table_insert(self->dispatch, GSIZE_TO_POINTER(types[t]), list);
	}
}

/**
 * lrs_module_manager_activate_all:
 * @self: a #LrsModuleManager
 * @config: (nullable): configuration supplying modules.<name>
 * @context: (nullable): the context handed to each module
 *
 * Configures and activates every enabled module in dependency order and
 * builds the dispatch lists. Safe to call again after
 * lrs_module_manager_deactivate_all().
 *
 * Returns: the number of active modules
 */
guint
lrs_module_manager_activate_all(
	LrsModuleManager  *self,
	LrsConfig         *config,
	LrsContext        *context
){
	g_autoptr(GHashTable) marks = NULL;
	g_autoptr(GHashTable) enabled = NULL;
	g_autoptr(GPtrArray) order = NULL;
	guint i;

	g_return_val_if_fail(LRS_IS_MODULE_MANAGER(self), 0);

	marks = g_hash_table_new(g_direct_hash, g_direct_equal);
	enabled = g_hash_table_new(g_direct_hash, g_direct_equal);
	order = g_ptr_array_new();

	for (i = 0; i < self->modules->len; i++) {
		LrsModule *module = g_ptr_array_index(self->modules, i);

		if (module_enabled(config, module))
			g_hash_table_add(enabled, module);
	}
	for (i = 0; i < self->modules->len; i++) {
		LrsModule *module = g_ptr_array_index(self->modules, i);

		if (g_hash_table_contains(enabled, module))
			(void)visit(self, module, marks, enabled, order);
	}

	for (i = 0; i < order->len; i++) {
		LrsModule *module = g_ptr_array_index(order, i);
		const gchar * const *deps = lrs_module_get_dependencies(module);
		g_autoptr(GError) error = NULL;
		gboolean deps_ok = TRUE;
		guint d;

		if (lrs_module_is_active(module))
			continue;
		for (d = 0; deps != NULL && deps[d] != NULL; d++) {
			LrsModule *dep = lrs_module_manager_find(self, deps[d]);

			if (dep == NULL || !lrs_module_is_active(dep)) {
				g_autofree gchar *message = g_strdup_printf(
					"'%s' skipped: dependency '%s' failed to activate",
					lrs_module_get_name(module), deps[d]);

				add_error(self, message);
				deps_ok = FALSE;
				break;
			}
		}
		if (!deps_ok)
			continue;
		if (!lrs_module_configure(module, config != NULL ?
		                          lrs_config_get_module_config(config, lrs_module_get_name(module)) :
		                          NULL, &error) ||
		    !lrs_module_activate(module, context, &error)) {
			g_autofree gchar *message = g_strdup_printf("'%s' failed: %s",
				lrs_module_get_name(module), error != NULL ? error->message : "unknown error");

			add_error(self, message);
			continue;
		}
		g_ptr_array_add(self->active, module);
	}

	build_dispatch(self);
	return self->active->len;
}

/**
 * lrs_module_manager_deactivate_all:
 * @self: a #LrsModuleManager
 *
 * Deactivates in reverse activation order (dependents before their
 * dependencies) and clears the dispatch lists. Code stays resident.
 */
void
lrs_module_manager_deactivate_all(
	LrsModuleManager  *self
){
	guint i;

	g_return_if_fail(LRS_IS_MODULE_MANAGER(self));
	g_hash_table_remove_all(self->dispatch);
	for (i = self->active->len; i > 0; i--)
		lrs_module_deactivate(g_ptr_array_index(self->active, i - 1));
	g_ptr_array_set_size(self->active, 0);
}

/**
 * lrs_module_manager_list:
 * @self: a #LrsModuleManager
 *
 * Returns: (transfer container) (element-type LrsModule): every loaded
 *   module in registration order
 */
GPtrArray *
lrs_module_manager_list(
	LrsModuleManager  *self
){
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(LRS_IS_MODULE_MANAGER(self), NULL);
	out = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < self->modules->len; i++)
		g_ptr_array_add(out, g_object_ref(g_ptr_array_index(self->modules, i)));
	return out;
}

/**
 * lrs_module_manager_get_implementors:
 * @self: a #LrsModuleManager
 * @interface_type: a hook interface GType
 *
 * Returns: (transfer container) (element-type LrsModule): active modules
 *   implementing @interface_type, in dispatch order. The returned array
 *   holds references, so dispatch may safely deactivate modules.
 */
GPtrArray *
lrs_module_manager_get_implementors(
	LrsModuleManager  *self,
	GType              interface_type
){
	GPtrArray *list;
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(LRS_IS_MODULE_MANAGER(self), NULL);
	out = g_ptr_array_new_with_free_func(g_object_unref);
	list = g_hash_table_lookup(self->dispatch, GSIZE_TO_POINTER(interface_type));
	for (i = 0; list != NULL && i < list->len; i++)
		g_ptr_array_add(out, g_object_ref(g_ptr_array_index(list, i)));
	return out;
}
