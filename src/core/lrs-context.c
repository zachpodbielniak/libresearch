/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-context.c - the composition root shared by every surface */

#include "lrs-error.h"
#include "core/lrs-context.h"
#include "engine/lrs-declarative-engine.h"
#include "infobox/lrs-infobox-builtin.h"
#include "interfaces/lrs-interfaces.h"
#include "module/lrs-script-loader.h"
#include "net/lrs-safe-fetch.h"

#include <string.h>

/*
 * The context owns every long-lived service: configuration, cache, HTTP
 * client and proxies, engine health, engines, bangs, lenses, infobox
 * providers and modules. The CLI, the web server and the tests all build
 * one and hand it to the search service, so there is exactly one
 * definition of how libresearch is assembled.
 *
 * Reload is "build a new context from the new configuration, then swap":
 * in-flight searches keep their references to the old one. Engine health
 * and the cache carry over from @previous so a reload does not forget
 * suspensions or drop cached responses.
 */

#define ENGINE_RESOURCE_DIR "/org/libresearch/engines"
#define BANGS_RESOURCE "/org/libresearch/bangs.yaml"

struct _LrsContext
{
	GObject            parent_instance;

	LrsConfig         *config;
	LrsCache          *cache;            /* NULL when cache.enabled is false */
	LrsProxyPool      *proxies;
	LrsHttpClient     *http;
	LrsEngineHealth   *health;
	GHashTable        *engines;          /* id -> LrsEngine */
	GPtrArray         *infobox;          /* LrsInfoboxProvider */
	LrsBangTable      *bangs;
	LrsLens           *lens;
	LrsModuleManager  *modules;
	GPtrArray         *warnings;         /* gchar*, NULL terminated */
};

G_DEFINE_FINAL_TYPE(LrsContext, lrs_context, G_TYPE_OBJECT)

static void
lrs_context_dispose(GObject *object)
{
	LrsContext *self = LRS_CONTEXT(object);

	/* modules may hold references into the context: stop them first */
	if (self->modules != NULL)
		lrs_module_manager_deactivate_all(self->modules);
	g_clear_object(&self->modules);
	g_clear_pointer(&self->engines, g_hash_table_unref);
	g_clear_pointer(&self->infobox, g_ptr_array_unref);
	g_clear_object(&self->bangs);
	g_clear_object(&self->lens);
	g_clear_object(&self->http);
	g_clear_object(&self->proxies);
	g_clear_object(&self->cache);
	g_clear_object(&self->health);
	g_clear_object(&self->config);
	G_OBJECT_CLASS(lrs_context_parent_class)->dispose(object);
}

static void
lrs_context_finalize(GObject *object)
{
	g_ptr_array_unref(LRS_CONTEXT(object)->warnings);
	G_OBJECT_CLASS(lrs_context_parent_class)->finalize(object);
}

static void
lrs_context_class_init(LrsContextClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lrs_context_dispose;
	object_class->finalize = lrs_context_finalize;
}

static void
lrs_context_init(LrsContext *self)
{
	self->engines = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->infobox = g_ptr_array_new_with_free_func(g_object_unref);
	self->warnings = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(self->warnings, NULL);
}

static void
warn(
	LrsContext   *self,
	const gchar  *message
){
	g_warning("%s", message);
	g_ptr_array_remove_index(self->warnings, self->warnings->len - 1);
	g_ptr_array_add(self->warnings, g_strdup(message));
	g_ptr_array_add(self->warnings, NULL);
}

/**
 * lrs_context_load_config:
 * @explicit_path: (nullable): a file given with --config
 * @overrides: (nullable) (array zero-terminated=1): --set key=value pairs
 * @error: return location for a #GError
 *
 * Builds the effective configuration in precedence order: built-in
 * defaults, system file, user file (or only @explicit_path), the crispy
 * config.c script, then @overrides.
 *
 * Returns: (transfer full) (nullable): the configuration
 */
LrsConfig *
lrs_context_load_config(
	const gchar          *explicit_path,
	const gchar * const  *overrides,
	GError              **error
){
	g_autoptr(LrsConfig) config = lrs_config_new();
	g_autofree gchar *script = NULL;
	const gchar *configured;

	if (!lrs_config_load_layers(config, explicit_path, error))
		return NULL;
	/* overrides first, so --set plugins.enabled=false also skips config.c */
	if (!lrs_config_apply_overrides(config, overrides, error))
		return NULL;

	configured = lrs_config_get_string(config, "plugins.config_script");
	if (configured[0] != '\0') {
		script = g_strdup(configured);
	} else {
		g_autofree gchar *dir = lrs_config_get_user_dir();

		script = g_build_filename(dir, "config.c", NULL);
		if (!g_file_test(script, G_FILE_TEST_IS_REGULAR) || explicit_path != NULL)
			g_clear_pointer(&script, g_free);
	}
	if (script != NULL && lrs_config_get_bool(config, "plugins.enabled")) {
		if (!lrs_script_loader_run_config(config, script, error))
			return NULL;
		/* the command line still wins over code */
		if (!lrs_config_apply_overrides(config, overrides, error))
			return NULL;
	}
	return g_steal_pointer(&config);
}

/* ------------------------------------------------------------------------ */
/* Engines                                                                  */
/* ------------------------------------------------------------------------ */

/**
 * lrs_context_add_engine:
 * @self: a #LrsContext
 * @engine: an engine; a reference is taken
 * @error: return location for a #GError
 *
 * Adds or replaces (same id) an engine.
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_context_add_engine(
	LrsContext  *self,
	LrsEngine   *engine,
	GError     **error
){
	const gchar *id;

	g_return_val_if_fail(LRS_IS_CONTEXT(self), FALSE);
	g_return_val_if_fail(LRS_IS_ENGINE(engine), FALSE);

	id = lrs_engine_get_id(engine);
	if (id[0] == '\0') {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine without an id");
		return FALSE;
	}
	g_hash_table_replace(self->engines, g_strdup(id), g_object_ref(engine));
	return TRUE;
}

static void
load_engine_resources(
	LrsContext  *self
){
	g_auto(GStrv) names = NULL;
	guint i;

	names = g_resources_enumerate_children(ENGINE_RESOURCE_DIR, 0, NULL);
	for (i = 0; names != NULL && names[i] != NULL; i++) {
		g_autofree gchar *path = g_strconcat(ENGINE_RESOURCE_DIR "/", names[i], NULL);
		g_autoptr(GBytes) data = g_resources_lookup_data(path, 0, NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(LrsEngine) engine = NULL;
		g_autofree gchar *source = g_strconcat("builtin:", names[i], NULL);

		if (data == NULL || !g_str_has_suffix(names[i], ".yaml"))
			continue;
		engine = lrs_declarative_engine_new_from_data(g_bytes_get_data(data, NULL),
		                                              (gssize)g_bytes_get_size(data), source, &error);
		if (engine == NULL) {
			warn(self, error->message);
			continue;
		}
		(void)lrs_context_add_engine(self, engine, NULL);
	}
}

static void
load_engine_directory(
	LrsContext   *self,
	const gchar  *directory
){
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	const gchar *name;

	if (dir == NULL)
		return;
	while ((name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *contents = NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(LrsEngine) engine = NULL;
		gsize length;

		if (!g_str_has_suffix(name, ".yaml") && !g_str_has_suffix(name, ".yml"))
			continue;
		path = g_build_filename(directory, name, NULL);
		if (!g_file_get_contents(path, &contents, &length, &error)) {
			warn(self, error->message);
			continue;
		}
		engine = lrs_declarative_engine_new_from_data(contents, (gssize)length, path, &error);
		if (engine == NULL) {
			warn(self, error->message);
			continue;
		}
		(void)lrs_context_add_engine(self, engine, NULL);
	}
}

/* engines.<id>: inline definitions create engines, the rest override. */
static void
apply_engine_config(
	LrsContext  *self
){
	YamlMapping *section = lrs_config_get_section(self->config, "engines");
	guint i;

	for (i = 0; section != NULL && i < yaml_mapping_get_size(section); i++) {
		const gchar *id = yaml_mapping_get_key(section, i);
		YamlNode *node = yaml_mapping_get_value(section, i);
		YamlMapping *map;
		LrsEngine *engine;
		g_autoptr(GError) error = NULL;

		if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
			g_autofree gchar *message = g_strdup_printf("engines.%s must be a mapping", id);

			warn(self, message);
			continue;
		}
		map = yaml_node_get_mapping(node);
		if (lrs_engine_definition_is_complete(map)) {
			g_autoptr(YamlMapping) def = NULL;
			g_autoptr(LrsEngine) created = NULL;
			g_autoptr(YamlNode) copy = NULL;
			g_autoptr(YamlNode) wrapped = yaml_node_new_mapping(map);

			/* the id comes from the key unless the definition names one */
			copy = yaml_node_copy(wrapped);
			def = yaml_mapping_ref(yaml_node_get_mapping(copy));
			if (!yaml_mapping_has_member(def, "id"))
				yaml_mapping_set_string_member(def, "id", id);
			created = lrs_declarative_engine_new(def, "config", &error);
			if (created == NULL) {
				warn(self, error->message);
				continue;
			}
			(void)lrs_context_add_engine(self, created, NULL);
			continue;
		}
		engine = g_hash_table_lookup(self->engines, id);
		if (engine == NULL) {
			g_autofree gchar *message = g_strdup_printf(
				"engines.%s: no such engine (run `libresearch engines` for the list)", id);

			warn(self, message);
			continue;
		}
		if (!lrs_engine_configure(engine, map, &error))
			warn(self, error->message);
	}
}

/* ------------------------------------------------------------------------ */
/* Construction                                                             */
/* ------------------------------------------------------------------------ */

static gboolean
build_network(
	LrsContext  *self,
	GError     **error
){
	const gchar *proxy = lrs_config_get_string(self->config, "proxy.url");
	const gchar *list = lrs_config_get_string(self->config, "proxy.list_file");

	self->proxies = lrs_proxy_pool_new((guint)lrs_config_get_int(self->config, "proxy.max_failures"),
	                                   lrs_config_get_bool(self->config, "proxy.randomize_credentials"));
	if (proxy[0] != '\0') {
		if (!lrs_proxy_pool_add(self->proxies, proxy, error))
			return FALSE;
	} else if (list[0] != '\0') {
		if (!lrs_proxy_pool_load_file(self->proxies, list, error))
			return FALSE;
	}
	self->http = lrs_http_client_new(self->proxies, lrs_config_get_strv(self->config, "http.user_agents"));
	return TRUE;
}

static gboolean
build_bangs_and_lens(
	LrsContext  *self,
	GError     **error
){
	g_autoptr(GBytes) builtin = NULL;
	YamlMapping *lenses;

	self->bangs = lrs_bang_table_new();
	builtin = g_resources_lookup_data(BANGS_RESOURCE, 0, NULL);
	if (builtin != NULL &&
	    !lrs_bang_table_load_data(self->bangs, g_bytes_get_data(builtin, NULL),
	                              (gssize)g_bytes_get_size(builtin), "builtin:bangs.yaml", error))
		return FALSE;
	{
		/* user bangs from the config's "bangs" list override built-ins */
		YamlNode *node = lrs_config_get_section_node(self->config, "bangs");

		if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE &&
		    !lrs_bang_table_load_sequence(self->bangs, yaml_node_get_sequence(node),
		                                  "config", error))
			return FALSE;
	}
	lenses = lrs_config_get_section(self->config, "lenses");
	self->lens = lrs_lens_new();
	return lrs_lens_load_mapping(self->lens, lenses, error);
}

/**
 * lrs_context_new:
 * @config: the effective configuration; a reference is taken
 * @previous: (nullable): a context being replaced (reload); its health
 *   tracker and cache are carried over
 * @flags: #LrsContextFlags
 * @error: return location for a #GError
 *
 * Builds every service. Invalid proxies, lenses or bangs are errors;
 * broken user engines and modules become warnings (see
 * lrs_context_get_warnings()) so one bad plugin cannot take the instance
 * down.
 *
 * Returns: (transfer full) (nullable): the context
 */
LrsContext *
lrs_context_new(
	LrsConfig        *config,
	LrsContext       *previous,
	LrsContextFlags   flags,
	GError          **error
){
	g_autoptr(LrsContext) self = NULL;
	g_autofree gchar *cache_dir = NULL;
	g_autofree gchar *user_dir = NULL;
	guint i;

	g_return_val_if_fail(LRS_IS_CONFIG(config), NULL);

	self = g_object_new(LRS_TYPE_CONTEXT, NULL);
	self->config = g_object_ref(config);
	user_dir = lrs_config_get_user_dir();

	/* health and cache survive a reload */
	if (previous != NULL) {
		self->health = g_object_ref(previous->health);
		self->cache = previous->cache != NULL && lrs_config_get_bool(config, "cache.enabled") ?
			g_object_ref(previous->cache) : NULL;
	} else {
		self->health = lrs_engine_health_new(
			(guint)lrs_config_get_int(config, "health.suspend_base_s"),
			(guint)lrs_config_get_int(config, "health.suspend_max_s"),
			(guint)lrs_config_get_int(config, "health.failures_before_suspend"));
		if (lrs_config_get_bool(config, "cache.enabled")) {
			cache_dir = lrs_config_get_cache_dir(config);
			self->cache = lrs_cache_new(cache_dir,
			                            (guint)lrs_config_get_int(config, "cache.memory_entries"),
			                            (guint64)lrs_config_get_int(config, "cache.max_disk_mb") * 1024 * 1024);
		}
	}

	if (!build_network(self, error) || !build_bangs_and_lens(self, error))
		return NULL;
	/* engines: built-in, then user directories (later wins) */
	load_engine_resources(self);
	if (!(flags & LRS_CONTEXT_NO_USER_ENGINES)) {
		g_autofree gchar *engine_dir = g_build_filename(user_dir, "engines", NULL);
		const gchar * const *extra = lrs_config_get_strv(config, "plugins.engine_dirs");

		load_engine_directory(self, engine_dir);
		for (i = 0; extra[i] != NULL; i++)
			load_engine_directory(self, extra[i]);
	}

	/* infobox providers: built-in first, modules append */
	{
		g_autoptr(GPtrArray) builtin = lrs_infobox_builtin_new_all();

		for (i = 0; i < builtin->len; i++)
			g_ptr_array_add(self->infobox, g_object_ref(g_ptr_array_index(builtin, i)));
	}

	/* modules and script plugins */
	self->modules = lrs_module_manager_new();
	if (!(flags & LRS_CONTEXT_NO_MODULES) && lrs_config_get_bool(config, "plugins.enabled")) {
		g_autofree gchar *plugin_dir = g_build_filename(user_dir, "plugins", NULL);
		const gchar * const *dirs = lrs_config_get_strv(config, "plugins.dirs");
		g_autoptr(GPtrArray) providers = NULL;
		const gchar * const *errors;

		/* a development build prefers its own freshly built modules */
		if (g_file_test(LRS_DEV_MODULE_DIR, G_FILE_TEST_IS_DIR))
			lrs_module_manager_load_directory(self->modules, LRS_DEV_MODULE_DIR);
		else
			lrs_module_manager_load_directory(self->modules, LRS_MODULEDIR);
		lrs_module_manager_load_directory(self->modules, plugin_dir);
		for (i = 0; dirs[i] != NULL; i++)
			lrs_module_manager_load_directory(self->modules, dirs[i]);
		lrs_module_manager_activate_all(self->modules, config, self);

		providers = lrs_module_manager_get_implementors(self->modules, LRS_TYPE_ENGINE_PROVIDER);
		for (i = 0; i < providers->len; i++) {
			g_autoptr(GPtrArray) engines = lrs_engine_provider_get_engines(g_ptr_array_index(providers, i));
			guint j;

			for (j = 0; engines != NULL && j < engines->len; j++) {
				LrsEngine *engine = g_ptr_array_index(engines, j);

				if (lrs_engine_get_source(engine) == NULL)
					lrs_engine_set_source(engine, lrs_module_get_name(g_ptr_array_index(providers, i)));
				(void)lrs_context_add_engine(self, engine, NULL);
			}
		}
		g_clear_pointer(&providers, g_ptr_array_unref);
		providers = lrs_module_manager_get_implementors(self->modules, LRS_TYPE_INFOBOX_PROVIDER);
		for (i = 0; i < providers->len; i++)
			g_ptr_array_add(self->infobox, g_object_ref(g_ptr_array_index(providers, i)));

		errors = lrs_module_manager_get_errors(self->modules);
		for (i = 0; errors[i] != NULL; i++) {
			g_ptr_array_remove_index(self->warnings, self->warnings->len - 1);
			g_ptr_array_add(self->warnings, g_strdup_printf("module: %s", errors[i]));
			g_ptr_array_add(self->warnings, NULL);
		}
	}

	apply_engine_config(self);
	return g_steal_pointer(&self);
}

/* ------------------------------------------------------------------------ */
/* Accessors                                                                */
/* ------------------------------------------------------------------------ */

/**
 * lrs_context_get_config:
 * @self: a #LrsContext
 *
 * Returns: (transfer none): the configuration
 */
LrsConfig *
lrs_context_get_config(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return self->config;
}

/**
 * lrs_context_get_http_client:
 * @self: a #LrsContext
 *
 * Returns: (transfer none): the shared HTTP client
 */
LrsHttpClient *
lrs_context_get_http_client(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return self->http;
}

/**
 * lrs_context_get_cache:
 * @self: a #LrsContext
 *
 * Returns: (transfer none) (nullable): the cache, %NULL when disabled
 */
LrsCache *
lrs_context_get_cache(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return self->cache;
}

/**
 * lrs_context_get_health:
 * @self: a #LrsContext
 *
 * Returns: (transfer none): the engine health tracker
 */
LrsEngineHealth *
lrs_context_get_health(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return self->health;
}

/**
 * lrs_context_get_bangs:
 * @self: a #LrsContext
 *
 * Returns: (transfer none): the bang table
 */
LrsBangTable *
lrs_context_get_bangs(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return self->bangs;
}

/**
 * lrs_context_get_lens:
 * @self: a #LrsContext
 *
 * Returns: (transfer none): the configured lens
 */
LrsLens *
lrs_context_get_lens(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return self->lens;
}

/**
 * lrs_context_get_modules:
 * @self: a #LrsContext
 *
 * Returns: (transfer none): the module manager
 */
LrsModuleManager *
lrs_context_get_modules(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return self->modules;
}

static gint
compare_engine_ids(
	gconstpointer  a,
	gconstpointer  b
){
	return g_strcmp0(lrs_engine_get_id(*(LrsEngine * const *)a),
	                 lrs_engine_get_id(*(LrsEngine * const *)b));
}

/**
 * lrs_context_list_engines:
 * @self: a #LrsContext
 *
 * Returns: (transfer container) (element-type LrsEngine): every engine,
 *   enabled or not, sorted by id
 */
GPtrArray *
lrs_context_list_engines(
	LrsContext  *self
){
	GPtrArray *out;
	GHashTableIter iter;
	gpointer value;

	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	out = g_ptr_array_new_with_free_func(g_object_unref);
	g_hash_table_iter_init(&iter, self->engines);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_ptr_array_add(out, g_object_ref(value));
	g_ptr_array_sort(out, compare_engine_ids);
	return out;
}

/**
 * lrs_context_get_engine:
 * @self: a #LrsContext
 * @engine_id: an id
 *
 * Returns: (transfer none) (nullable): the engine
 */
LrsEngine *
lrs_context_get_engine(
	LrsContext   *self,
	const gchar  *engine_id
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return g_hash_table_lookup(self->engines, engine_id);
}

/**
 * lrs_context_get_infobox_providers:
 * @self: a #LrsContext
 *
 * Returns: (transfer none) (element-type GObject): the providers
 */
GPtrArray *
lrs_context_get_infobox_providers(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return self->infobox;
}

/**
 * lrs_context_add_infobox_provider:
 * @self: a #LrsContext
 * @provider: an object implementing #LrsInfoboxProvider
 *
 * Adds a provider (used by tests and embedders).
 */
void
lrs_context_add_infobox_provider(
	LrsContext  *self,
	GObject     *provider
){
	g_return_if_fail(LRS_IS_CONTEXT(self));
	g_return_if_fail(LRS_IS_INFOBOX_PROVIDER(provider));
	g_ptr_array_add(self->infobox, g_object_ref(provider));
}

/**
 * lrs_context_get_warnings:
 * @self: a #LrsContext
 *
 * Returns: (transfer none) (array zero-terminated=1): problems found while
 *   building (broken user engines, failed modules, unknown engine keys)
 */
const gchar * const *
lrs_context_get_warnings(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	return (const gchar * const *)self->warnings->pdata;
}

/* ------------------------------------------------------------------------ */
/* Autocomplete                                                             */
/* ------------------------------------------------------------------------ */

static void
on_suggestions(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(JsonParser) parser = NULL;
	GPtrArray *out;
	JsonNode *root;
	GError *error = NULL;

	body = lrs_http_client_send_finish(LRS_HTTP_CLIENT(source), result, &error);
	if (body == NULL) {
		g_task_return_error(task, error);
		return;
	}
	out = g_ptr_array_new_with_free_func(g_free);
	parser = json_parser_new();
	if (json_parser_load_from_data(parser, g_bytes_get_data(body, NULL),
	                               (gssize)g_bytes_get_size(body), NULL)) {
		/* both backends answer ["query", ["suggestion", ...]] */
		root = json_parser_get_root(parser);
		if (JSON_NODE_HOLDS_ARRAY(root) && json_array_get_length(json_node_get_array(root)) >= 2) {
			JsonNode *list = json_array_get_element(json_node_get_array(root), 1);

			if (JSON_NODE_HOLDS_ARRAY(list)) {
				JsonArray *array = json_node_get_array(list);
				guint i;

				for (i = 0; i < json_array_get_length(array) && out->len < 10; i++) {
					JsonNode *item = json_array_get_element(array, i);

					if (JSON_NODE_HOLDS_VALUE(item) && json_node_get_value_type(item) == G_TYPE_STRING)
						g_ptr_array_add(out, g_strdup(json_node_get_string(item)));
				}
			}
		}
	}
	g_task_return_pointer(task, out, (GDestroyNotify)g_ptr_array_unref);
}

/**
 * lrs_context_autocomplete_async:
 * @self: a #LrsContext
 * @text: the partial query
 * @cancellable: (nullable): a #GCancellable
 * @callback: completion callback
 * @user_data: data for @callback
 *
 * Asks the configured suggestion backend (search.autocomplete).
 */
void
lrs_context_autocomplete_async(
	LrsContext           *self,
	const gchar          *text,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(GTask) task = NULL;
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *url = NULL;
	const gchar *backend;
	SoupMessage *message;
	LrsHttpOptions options;

	g_return_if_fail(LRS_IS_CONTEXT(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_context_autocomplete_async);

	backend = lrs_config_get_string(self->config, "search.autocomplete");
	if (text == NULL || text[0] == '\0' || strlen(text) > 200 || g_strcmp0(backend, "none") == 0) {
		g_task_return_pointer(task, g_ptr_array_new_with_free_func(g_free),
		                      (GDestroyNotify)g_ptr_array_unref);
		return;
	}
	escaped = g_uri_escape_string(text, NULL, FALSE);
	if (g_strcmp0(backend, "brave") == 0)
		url = g_strdup_printf("https://search.brave.com/api/suggest?q=%s", escaped);
	else
		url = g_strdup_printf("https://duckduckgo.com/ac/?q=%s&type=list", escaped);
	message = soup_message_new("GET", url);
	g_task_set_task_data(task, message, g_object_unref);
	lrs_http_client_options_init(&options);
	options.timeout_ms = 2000;
	options.max_bytes = 64 * 1024;
	lrs_http_client_send_async(self->http, message, &options, cancellable, on_suggestions,
	                           g_steal_pointer(&task));
}

/**
 * lrs_context_autocomplete_finish:
 * @self: a #LrsContext
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type utf8): up to ten suggestions
 */
GPtrArray *
lrs_context_autocomplete_finish(
	LrsContext    *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ------------------------------------------------------------------------ */
/* Fetch and extract                                                        */
/* ------------------------------------------------------------------------ */

static void
on_page_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	LrsContext *self = g_task_get_source_object(task);
	g_autoptr(GBytes) body = NULL;
	g_autofree gchar *content_type = NULL;
	g_autofree gchar *final_url = NULL;
	LrsExtractResult *extracted;
	GError *error = NULL;

	(void)source;
	body = lrs_safe_fetch_finish(result, &content_type, &final_url, &error);
	if (body == NULL) {
		g_task_return_error(task, error);
		return;
	}
	extracted = lrs_extractor_extract(final_url, body, content_type,
	                                  (glong)lrs_config_get_int(self->config, "extract.max_chars"),
	                                  &error);
	if (extracted == NULL) {
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, extracted, (GDestroyNotify)lrs_extract_result_unref);
}

/**
 * lrs_context_fetch_async:
 * @self: a #LrsContext
 * @url: an http(s) URL
 * @cancellable: (nullable): a #GCancellable
 * @callback: completion callback
 * @user_data: data for @callback
 *
 * Fetches a page through the SSRF guard (safe_fetch.*) and extracts its
 * readable text (extract.max_chars).
 */
void
lrs_context_fetch_async(
	LrsContext           *self,
	const gchar          *url,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsSafeFetchOptions options;
	GTask *task;

	g_return_if_fail(LRS_IS_CONTEXT(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_context_fetch_async);
	memset(&options, 0, sizeof options);
	options.max_bytes = (gsize)lrs_config_get_int(self->config, "safe_fetch.max_bytes");
	options.timeout_ms = (guint)lrs_config_get_int(self->config, "safe_fetch.timeout_ms");
	options.max_redirects = (guint)lrs_config_get_int(self->config, "safe_fetch.max_redirects");
	options.allow_private = lrs_config_get_bool(self->config, "safe_fetch.allow_private");
	lrs_safe_fetch_async(self->http, url, &options, cancellable, on_page_fetched, task);
}

/**
 * lrs_context_fetch_finish:
 * @self: a #LrsContext
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the extracted page
 */
LrsExtractResult *
lrs_context_fetch_finish(
	LrsContext    *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
