/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-context.c - the composition root shared by every surface */

#include "lrs-error.h"
#include "core/lrs-context.h"
#include "lql/lrs-lql.h"
#include "core/lrs-url.h"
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
	LqlEnvironment    *lql;              /* built on first use */
	GPtrArray         *warnings;         /* gchar*, NULL terminated */
};

G_DEFINE_FINAL_TYPE(LrsContext, lrs_context, G_TYPE_OBJECT)

enum
{
	SIGNAL_PAGE_READ,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
lrs_context_dispose(GObject *object)
{
	LrsContext *self = LRS_CONTEXT(object);

	/* modules may hold references into the context: stop them first */
	g_clear_object(&self->lql);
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

	/**
	 * LrsContext::page-read:
	 * @self: the context
	 * @page: the extracted page (its @url is the requested page, also
	 *   when a Wayback Machine snapshot was read)
	 *
	 * Emitted whenever lrs_context_fetch_async() (or the archive
	 * variant) read a page successfully, whoever asked: `libresearch
	 * fetch`, /api/v1/fetch, the ai module's summaries and deep
	 * research, and the reader (lrs_reader_read_async(), the text of
	 * the record). The index module saves pages from it.
	 */
	signals[SIGNAL_PAGE_READ] = g_signal_new("page-read", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                         0, NULL, NULL, NULL, G_TYPE_NONE, 1,
	                                         LRS_TYPE_EXTRACT_RESULT | G_SIGNAL_TYPE_STATIC_SCOPE);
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
		if (yaml_mapping_has_member(map, "base")) {
			/* another instance of an existing engine (a second Forgejo) */
			const gchar *base_id = yaml_mapping_get_string_member(map, "base");
			LrsEngine *base = base_id != NULL ? g_hash_table_lookup(self->engines, base_id) : NULL;
			g_autoptr(LrsEngine) derived = NULL;

			if (base == NULL || !LRS_IS_DECLARATIVE_ENGINE(base)) {
				g_autofree gchar *message = g_strdup_printf(
					"engines.%s.base: '%s' is not a YAML-defined engine", id,
					base_id != NULL ? base_id : "");

				warn(self, message);
				continue;
			}
			if (g_hash_table_contains(self->engines, id)) {
				g_autofree gchar *message = g_strdup_printf(
					"engines.%s: an engine with this id already exists; pick another id", id);

				warn(self, message);
				continue;
			}
			derived = lrs_declarative_engine_new_derived(LRS_DECLARATIVE_ENGINE(base), id, map, &error);
			if (derived == NULL) {
				warn(self, error->message);
				continue;
			}
			(void)lrs_context_add_engine(self, derived, NULL);
			continue;
		}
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

/*
 * After configuration: reports tokens that could not be read, and keeps a
 * token off a public instance unless engines.<id>.allow_public says so
 * (every visitor would search with the owner's credentials and see their
 * private repositories).
 */
static void
check_engine_tokens(
	LrsContext  *self
){
	gboolean public_instance = lrs_config_get_bool(self->config, "server.public");
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, self->engines);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		LrsDeclarativeEngine *engine;
		const gchar *problem;

		if (!LRS_IS_DECLARATIVE_ENGINE(value))
			continue;
		engine = LRS_DECLARATIVE_ENGINE(value);
		problem = lrs_declarative_engine_get_token_error(engine);
		if (problem != NULL) {
			g_autofree gchar *message = g_strdup_printf("%s (engine disabled)", problem);

			warn(self, message);
		} else if (public_instance && lrs_declarative_engine_has_token(engine) &&
		           !lrs_declarative_engine_get_allow_public(engine)) {
			g_autofree gchar *reason = g_strdup_printf(
				"has a token on a server.public instance; set engines.%s.allow_public: true "
				"to share its access with every visitor", lrs_engine_get_id(LRS_ENGINE(engine)));

			g_autofree gchar *message = g_strdup_printf("engine '%s' %s",
				lrs_engine_get_id(LRS_ENGINE(engine)), reason);

			lrs_engine_set_disabled_reason(LRS_ENGINE(engine), reason);
			warn(self, message);
		}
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
	check_engine_tokens(self);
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
 * lrs_context_get_lql_environment:
 * @self: a #LrsContext
 *
 * The LQL environment queries run in, built on first use: see
 * lrs_lql_environment_new(). Modules are active by then, so their
 * functions and sources are part of it.
 *
 * Returns: (transfer none): the environment
 */
LqlEnvironment *
lrs_context_get_lql_environment(
	LrsContext  *self
){
	g_return_val_if_fail(LRS_IS_CONTEXT(self), NULL);
	if (self->lql == NULL)
		self->lql = lrs_lql_environment_new(self);
	return self->lql;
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

/*
 * TRUE when @text carries a bang that selects a confidential engine
 * (!venture, a Forgejo with a token): its words are private and are not
 * sent to a suggestion service.
 */
static gboolean
names_confidential_bang(
	LrsContext   *self,
	const gchar  *text
){
	g_autofree gchar *remaining = NULL;
	const LrsBang *bang;
	GHashTableIter iter;
	gpointer value;
	guint i;

	bang = lrs_bang_table_extract(self->bangs, text, &remaining, NULL);
	if (bang == NULL || bang->engines == NULL)
		return FALSE;
	for (i = 0; bang->engines[i] != NULL; i++) {
		g_hash_table_iter_init(&iter, self->engines);
		while (g_hash_table_iter_next(&iter, NULL, &value)) {
			LrsEngine *engine = value;

			if (lrs_engine_get_confidential(engine) &&
			    (g_strcmp0(lrs_engine_get_id(engine), bang->engines[i]) == 0 ||
			     g_strcmp0(lrs_engine_get_family(engine), bang->engines[i]) == 0))
				return TRUE;
		}
	}
	return FALSE;
}

/**
 * lrs_context_autocomplete_async:
 * @self: a #LrsContext
 * @text: the partial query
 * @cancellable: (nullable): a #GCancellable
 * @callback: completion callback
 * @user_data: data for @callback
 *
 * Asks the configured suggestion backend (search.autocomplete). A query
 * with a bang that selects a confidential engine (!venture, a Forgejo
 * with a token) gets no suggestions: its words are not sent out.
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
	if (text == NULL || text[0] == '\0' || strlen(text) > 200 || g_strcmp0(backend, "none") == 0 ||
	    names_confidential_bang(self, text)) {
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

/*
 * fetch reads the live page through the SSRF guard. With an archive mode
 * it can instead read the Wayback Machine's newest snapshot: the
 * availability API names the snapshot's timestamp, and the raw capture
 * ("id_", without the Wayback toolbar) is read from archive.wayback_url,
 * through the same guard. The snapshot is always requested for the URL the
 * caller gave, so the API cannot point us at another page.
 */

typedef struct
{
	gchar                *url;
	LrsFetchArchive       mode;
	LrsSafeFetchOptions   options;
	GError               *live_error;   /* why the live page was not used */
	gchar                *archive_url;
	gchar                *archived_at;
} FetchJob;

static void
fetch_job_free(
	FetchJob  *job
){
	g_free(job->url);
	g_clear_error(&job->live_error);
	g_free(job->archive_url);
	g_free(job->archived_at);
	g_free(job);
}

/* Failures an archived copy can stand in for: the page is gone or unreachable. */
static gboolean
archive_can_help(
	const GError  *error
){
	return error->domain == LRS_ERROR &&
	       (error->code == LRS_ERROR_HTTP || error->code == LRS_ERROR_NETWORK ||
	        error->code == LRS_ERROR_TIMEOUT || error->code == LRS_ERROR_BLOCKED);
}

/* Fails @task: in fallback mode with the live error, @why appended. */
static void
fail_archive(
	GTask        *task,
	gint          code,
	const gchar  *why
){
	FetchJob *job = g_task_get_task_data(task);

	if (job->live_error != NULL)
		g_task_return_new_error(task, job->live_error->domain, job->live_error->code,
		                        "%s; %s", job->live_error->message, why);
	else
		g_task_return_new_error(task, LRS_ERROR, code, "%s", why);
}

/* "20230102030405" -> "2023-01-02T03:04:05Z"; NULL unless 14 digits. */
static gchar *
wayback_timestamp_to_iso(
	const gchar  *ts
){
	guint i;

	for (i = 0; ts[i] != '\0'; i++)
		if (!g_ascii_isdigit(ts[i]))
			return NULL;
	if (i != 14)
		return NULL;
	return g_strdup_printf("%.4s-%.2s-%.2sT%.2s:%.2s:%.2sZ", ts, ts + 4, ts + 6, ts + 8, ts + 10, ts + 12);
}

static void
on_page_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
);

static void
on_snapshot_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	LrsContext *self = g_task_get_source_object(task);
	FetchJob *job = g_task_get_task_data(task);
	g_autoptr(GBytes) body = NULL;
	g_autofree gchar *content_type = NULL;
	g_autoptr(GError) error = NULL;
	LrsExtractResult *extracted;

	(void)source;
	body = lrs_safe_fetch_finish(result, &content_type, NULL, &error);
	if (body == NULL) {
		g_autofree gchar *why = g_strdup_printf("the archived copy failed too: %s", error->message);

		fail_archive(task, error->code, why);
		return;
	}
	extracted = lrs_extractor_extract(job->url, body, content_type,
	                                  (glong)lrs_config_get_int(self->config, "extract.max_chars"),
	                                  &error);
	if (extracted == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	extracted->archive_url = g_steal_pointer(&job->archive_url);
	extracted->archived_at = g_steal_pointer(&job->archived_at);
	g_signal_emit(self, signals[SIGNAL_PAGE_READ], 0, extracted);
	g_task_return_pointer(task, extracted, (GDestroyNotify)lrs_extract_result_unref);
}

static void
on_availability(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	LrsContext *self = g_task_get_source_object(task);
	FetchJob *job = g_task_get_task_data(task);
	const gchar *base = lrs_config_get_string(self->config, "archive.wayback_url");
	g_autoptr(GBytes) body = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *raw_ts = NULL;
	g_autofree gchar *raw_url = NULL;
	JsonNode *root;
	JsonObject *closest = NULL;
	const gchar *ts = NULL;
	gsize length;
	const gchar *data;

	(void)source;
	body = lrs_safe_fetch_finish(result, NULL, NULL, &error);
	if (body == NULL) {
		g_autofree gchar *why = g_strdup_printf("the Wayback Machine could not be asked: %s", error->message);

		fail_archive(task, error->code, why);
		return;
	}

	/* {"archived_snapshots": {"closest": {"available": true, "timestamp": "..."}}} */
	data = g_bytes_get_data(body, &length);
	if (json_parser_load_from_data(parser, data, (gssize)length, NULL) &&
	    (root = json_parser_get_root(parser)) != NULL && JSON_NODE_HOLDS_OBJECT(root)) {
		JsonObject *o = json_node_get_object(root);
		JsonObject *snapshots = json_object_has_member(o, "archived_snapshots") &&
			JSON_NODE_HOLDS_OBJECT(json_object_get_member(o, "archived_snapshots")) ?
			json_object_get_object_member(o, "archived_snapshots") : NULL;

		if (snapshots != NULL && json_object_has_member(snapshots, "closest") &&
		    JSON_NODE_HOLDS_OBJECT(json_object_get_member(snapshots, "closest")))
			closest = json_object_get_object_member(snapshots, "closest");
	}
	if (closest != NULL && json_object_get_boolean_member_with_default(closest, "available", TRUE))
		ts = json_object_get_string_member_with_default(closest, "timestamp", NULL);
	if (ts == NULL || (job->archived_at = wayback_timestamp_to_iso(ts)) == NULL) {
		fail_archive(task, LRS_ERROR_NOT_FOUND, "no archived copy in the Wayback Machine");
		return;
	}

	/* the citable snapshot, and its raw capture without the toolbar */
	job->archive_url = lrs_url_wayback(base, job->url, ts);
	raw_ts = g_strconcat(ts, "id_", NULL);
	raw_url = lrs_url_wayback(base, job->url, raw_ts);
	if (job->archive_url == NULL || raw_url == NULL) {
		fail_archive(task, LRS_ERROR_CONFIG, "archive.wayback_url is not set");
		return;
	}
	lrs_safe_fetch_async(self->http, raw_url, &job->options, g_task_get_cancellable(task),
	                     on_snapshot_fetched, g_object_ref(task));
}

/* Asks the availability API for the newest snapshot of the job's URL. */
static void
look_up_archive(
	GTask  *task
){
	LrsContext *self = g_task_get_source_object(task);
	FetchJob *job = g_task_get_task_data(task);
	const gchar *api = lrs_config_get_string(self->config, "archive.availability_url");
	g_autofree gchar *encoded = NULL;
	g_autofree gchar *request = NULL;

	if (api == NULL || api[0] == '\0' ||
	    lrs_config_get_string(self->config, "archive.wayback_url")[0] == '\0') {
		fail_archive(task, LRS_ERROR_CONFIG, "the Wayback Machine is disabled (archive.*)");
		return;
	}
	encoded = g_uri_escape_string(job->url, NULL, FALSE);
	request = g_strdup_printf("%s%surl=%s", api, strchr(api, '?') != NULL ? "&" : "?", encoded);
	lrs_safe_fetch_async(self->http, request, &job->options, g_task_get_cancellable(task),
	                     on_availability, g_object_ref(task));
}

static void
on_page_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	LrsContext *self = g_task_get_source_object(task);
	FetchJob *job = g_task_get_task_data(task);
	g_autoptr(GBytes) body = NULL;
	g_autofree gchar *content_type = NULL;
	g_autofree gchar *final_url = NULL;
	LrsExtractResult *extracted;
	GError *error = NULL;

	(void)source;
	body = lrs_safe_fetch_finish(result, &content_type, &final_url, &error);
	if (body == NULL) {
		/* a dead or unreachable page: try its archived copy */
		if (job->mode == LRS_FETCH_ARCHIVE_FALLBACK && archive_can_help(error)) {
			job->live_error = error;
			look_up_archive(task);
			return;
		}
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
	g_signal_emit(self, signals[SIGNAL_PAGE_READ], 0, extracted);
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
 * readable text (extract.max_chars). Same as
 * lrs_context_fetch_archive_async() with %LRS_FETCH_ARCHIVE_NEVER.
 */
void
lrs_context_fetch_async(
	LrsContext           *self,
	const gchar          *url,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	lrs_context_fetch_archive_async(self, url, LRS_FETCH_ARCHIVE_NEVER, cancellable, callback, user_data);
}

/**
 * lrs_context_fetch_archive_async:
 * @self: a #LrsContext
 * @url: an http(s) URL
 * @mode: whether the Wayback Machine's copy may be used
 * @cancellable: (nullable): a #GCancellable
 * @callback: completion callback
 * @user_data: data for @callback
 *
 * Like lrs_context_fetch_async(), but with %LRS_FETCH_ARCHIVE_FALLBACK a
 * page that is gone (HTTP error), unreachable, too slow or refusing us is
 * read from its newest Wayback Machine snapshot instead, and with
 * %LRS_FETCH_ARCHIVE_ONLY the snapshot is read directly. The result's
 * @archive_url and @archived_at say when a snapshot was used; its @url
 * stays the requested page. Finish with lrs_context_fetch_archive_finish()
 * (or lrs_context_fetch_finish(), which is the same).
 */
void
lrs_context_fetch_archive_async(
	LrsContext           *self,
	const gchar          *url,
	LrsFetchArchive       mode,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	FetchJob *job;
	GTask *task;
	GError *error = NULL;

	g_return_if_fail(LRS_IS_CONTEXT(self));
	g_return_if_fail(url != NULL);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_context_fetch_async);
	job = g_new0(FetchJob, 1);
	job->url = g_strdup(url);
	job->mode = mode;
	job->options.max_bytes = (gsize)lrs_config_get_int(self->config, "safe_fetch.max_bytes");
	job->options.timeout_ms = (guint)lrs_config_get_int(self->config, "safe_fetch.timeout_ms");
	job->options.max_redirects = (guint)lrs_config_get_int(self->config, "safe_fetch.max_redirects");
	/* never on a public instance: visitors would reach the local network */
	job->options.allow_private = lrs_config_get_bool(self->config, "safe_fetch.allow_private") &&
	                             !lrs_config_get_bool(self->config, "server.public");
	g_task_set_task_data(task, job, (GDestroyNotify)fetch_job_free);

	if (mode == LRS_FETCH_ARCHIVE_ONLY) {
		/* the requested URL is validated even though only the archive is asked */
		if (!lrs_safe_fetch_check_url(url, &error)) {
			g_task_return_error(task, error);
			g_object_unref(task);
			return;
		}
		look_up_archive(task);
		g_object_unref(task);
		return;
	}
	lrs_safe_fetch_async(self->http, url, &job->options, cancellable, on_page_fetched, task);
}

/**
 * lrs_context_fetch_archive_finish:
 * @self: a #LrsContext
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the extracted page; its
 *   @archive_url is set when a Wayback Machine snapshot was used
 */
LrsExtractResult *
lrs_context_fetch_archive_finish(
	LrsContext    *self,
	GAsyncResult  *result,
	GError       **error
){
	return lrs_context_fetch_finish(self, result, error);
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

/**
 * lrs_context_emit_page_read:
 * @self: a #LrsContext
 * @page: a page read some other way than lrs_context_fetch_async()
 *
 * Emits #LrsContext::page-read for @page, so the personal index (and any
 * other listener) sees pages the reader read too.
 */
void
lrs_context_emit_page_read(
	LrsContext        *self,
	LrsExtractResult  *page
){
	g_return_if_fail(LRS_IS_CONTEXT(self));
	g_return_if_fail(page != NULL);
	g_signal_emit(self, signals[SIGNAL_PAGE_READ], 0, page);
}
