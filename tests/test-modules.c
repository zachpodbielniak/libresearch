/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-modules.c - module loading, ordering, lifecycle and hook dispatch */

#include "support/lrs-test-support.h"

#include <string.h>

/*
 * In-process module types make ordering observable: each implements
 * LrsQueryRewriter by appending its own tag to the query, so the final
 * text records the dispatch order.
 */

static GPtrArray *activation_log = NULL;

#define DEFINE_ORDER_MODULE(TypeName, type_name, NAME, PRIORITY, DEPS)                    \
	typedef struct { LrsModule parent_instance; } TypeName;                                 \
	typedef struct { LrsModuleClass parent_class; } TypeName##Class;                        \
	static GType type_name##_get_type(void);                                                \
	static void type_name##_rewriter_init(LrsQueryRewriterInterface *iface);                \
	G_DEFINE_TYPE_WITH_CODE(TypeName, type_name, LRS_TYPE_MODULE,                           \
		G_IMPLEMENT_INTERFACE(LRS_TYPE_QUERY_REWRITER, type_name##_rewriter_init))          \
	static gchar *                                                                          \
	type_name##_rewrite(LrsQueryRewriter *self, LrsQuery *query)                            \
	{                                                                                       \
		(void)self;                                                                         \
		return g_strconcat(query->text, " ", NAME, NULL);                                   \
	}                                                                                       \
	static void                                                                             \
	type_name##_rewriter_init(LrsQueryRewriterInterface *iface)                             \
	{                                                                                       \
		iface->rewrite = type_name##_rewrite;                                               \
	}                                                                                       \
	static gboolean                                                                         \
	type_name##_activate(LrsModule *self, LrsContext *context, GError **error)              \
	{                                                                                       \
		(void)self; (void)context; (void)error;                                             \
		g_ptr_array_add(activation_log, g_strdup("+" NAME));                                \
		return TRUE;                                                                        \
	}                                                                                       \
	static void                                                                             \
	type_name##_deactivate(LrsModule *self)                                                 \
	{                                                                                       \
		(void)self;                                                                         \
		g_ptr_array_add(activation_log, g_strdup("-" NAME));                                \
	}                                                                                       \
	static void                                                                             \
	type_name##_class_init(TypeName##Class *klass)                                          \
	{                                                                                       \
		LRS_MODULE_CLASS(klass)->activate = type_name##_activate;                           \
		LRS_MODULE_CLASS(klass)->deactivate = type_name##_deactivate;                       \
	}                                                                                       \
	static void                                                                             \
	type_name##_init(TypeName *self)                                                        \
	{                                                                                       \
		static const gchar * const deps[] = DEPS;                                           \
		lrs_module_set_info(LRS_MODULE(self), NAME, NAME " test module", "1");              \
		lrs_module_set_priority(LRS_MODULE(self), PRIORITY);                                \
		lrs_module_set_dependencies(LRS_MODULE(self), deps);                                \
	}

#define COMMA ,
#define NO_DEPS { NULL }

DEFINE_ORDER_MODULE(ModA, mod_a, "a", 10, NO_DEPS)
DEFINE_ORDER_MODULE(ModB, mod_b, "b", 10, { "a" COMMA NULL })
DEFINE_ORDER_MODULE(ModC, mod_c, "c", 5, NO_DEPS)
DEFINE_ORDER_MODULE(ModMissing, mod_missing, "needs-ghost", 1, { "ghost" COMMA NULL })
DEFINE_ORDER_MODULE(ModX, mod_x, "x", 1, { "y" COMMA NULL })
DEFINE_ORDER_MODULE(ModY, mod_y, "y", 1, { "x" COMMA NULL })
DEFINE_ORDER_MODULE(ModLow, mod_low, "min", G_MININT, NO_DEPS)
DEFINE_ORDER_MODULE(ModHigh, mod_high, "max", G_MAXINT, NO_DEPS)

static gchar *
rewrite_all(
	LrsModuleManager  *manager,
	const gchar       *text
){
	g_autoptr(GPtrArray) rewriters = lrs_module_manager_get_implementors(manager, LRS_TYPE_QUERY_REWRITER);
	g_autoptr(LrsQuery) query = lrs_query_new(text);
	guint i;

	for (i = 0; i < rewriters->len; i++) {
		g_autofree gchar *next = lrs_query_rewriter_rewrite(g_ptr_array_index(rewriters, i), query);

		if (next != NULL)
			lrs_query_set_text(query, next);
	}
	return g_strdup(query->text);
}

static gboolean
errors_mention(
	LrsModuleManager  *manager,
	const gchar       *fragment
){
	const gchar * const *errors = lrs_module_manager_get_errors(manager);
	guint i;

	for (i = 0; errors[i] != NULL; i++) {
		if (strstr(errors[i], fragment) != NULL)
			return TRUE;
	}
	return FALSE;
}

static void
test_order_and_dependencies(void)
{
	g_autoptr(LrsModuleManager) manager = lrs_module_manager_new();
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	guint active;

	activation_log = g_ptr_array_new_with_free_func(g_free);
	/* registration order deliberately puts the dependent first */
	g_assert_true(lrs_module_manager_register_type(manager, mod_b_get_type(), NULL, &error));
	g_assert_true(lrs_module_manager_register_type(manager, mod_a_get_type(), NULL, &error));
	g_assert_true(lrs_module_manager_register_type(manager, mod_c_get_type(), NULL, &error));
	g_assert_true(lrs_module_manager_register_type(manager, mod_missing_get_type(), NULL, &error));
	g_assert_true(lrs_module_manager_register_type(manager, mod_x_get_type(), NULL, &error));
	g_assert_true(lrs_module_manager_register_type(manager, mod_y_get_type(), NULL, &error));
	g_assert_true(lrs_module_manager_register_type(manager, mod_high_get_type(), NULL, &error));
	g_assert_true(lrs_module_manager_register_type(manager, mod_low_get_type(), NULL, &error));
	g_assert_no_error(error);

	/* duplicate names are refused */
	g_assert_false(lrs_module_manager_register_type(manager, mod_a_get_type(), NULL, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_MODULE);
	g_clear_error(&error);
	g_assert_false(lrs_module_manager_register_type(manager, LRS_TYPE_MODULE, "x", &error));
	g_clear_error(&error);
	g_assert_false(lrs_module_manager_register_type(manager, G_TYPE_OBJECT, "x", &error));
	g_clear_error(&error);

	active = lrs_module_manager_activate_all(manager, NULL, NULL);
	g_assert_cmpuint(active, ==, 5);
	/* dependencies activate first */
	g_assert_cmpstr(g_ptr_array_index(activation_log, 0), ==, "+a");
	g_assert_cmpstr(g_ptr_array_index(activation_log, 1), ==, "+b");
	g_assert_true(errors_mention(manager, "'needs-ghost' requires module 'ghost', which is not installed"));
	g_assert_true(errors_mention(manager, "dependency cycle"));
	g_assert_false(lrs_module_is_active(lrs_module_manager_find(manager, "x")));

	/* dispatch: ascending priority, ties in registration order, extremes safe */
	text = rewrite_all(manager, "q");
	g_assert_cmpstr(text, ==, "q min c b a max");

	/* deactivation runs in reverse activation order */
	g_ptr_array_set_size(activation_log, 0);
	lrs_module_manager_deactivate_all(manager);
	g_assert_cmpstr(g_ptr_array_index(activation_log, activation_log->len - 1), ==, "-a");
	g_assert_cmpstr(g_ptr_array_index(activation_log, activation_log->len - 2), ==, "-b");
	g_clear_pointer(&text, g_free);
	text = rewrite_all(manager, "q");
	g_assert_cmpstr(text, ==, "q");
	g_clear_pointer(&activation_log, g_ptr_array_unref);
}

static void
test_disabled_dependency(void)
{
	g_autoptr(LrsModuleManager) manager = lrs_module_manager_new();
	g_autoptr(LrsConfig) config = lrs_test_config("modules:\n  a:\n    enabled: false\n");

	activation_log = g_ptr_array_new_with_free_func(g_free);
	lrs_module_manager_register_type(manager, mod_a_get_type(), NULL, NULL);
	lrs_module_manager_register_type(manager, mod_b_get_type(), NULL, NULL);
	g_assert_cmpuint(lrs_module_manager_activate_all(manager, config, NULL), ==, 0);
	g_assert_true(errors_mention(manager, "which is disabled"));
	lrs_module_manager_deactivate_all(manager);
	g_clear_pointer(&activation_log, g_ptr_array_unref);
}

static gchar *
module_path(
	const gchar  *name
){
	return g_build_filename(LRS_TEST_BUILDDIR, "tests", "modules", name, NULL);
}

static void
test_shared_objects(void)
{
	g_autoptr(LrsModuleManager) manager = lrs_module_manager_new();
	g_autofree gchar *good = module_path("test-module.so");
	g_autofree gchar *bad_abi = module_path("bad-abi.so");
	g_autofree gchar *no_entry = module_path("no-entry.so");
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) themes = NULL;

	/* the test build must have produced the objects: never skip silently */
	g_assert_true(g_file_test(good, G_FILE_TEST_IS_REGULAR));

	g_assert_true(lrs_module_manager_load_file(manager, good, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lrs_module_get_path(lrs_module_manager_find(manager, "test-module")), ==, good);

	g_assert_false(lrs_module_manager_load_file(manager, good, &error));
	g_assert_nonnull(strstr(error->message, "already loaded"));
	g_clear_error(&error);

	g_assert_false(lrs_module_manager_load_file(manager, bad_abi, &error));
	g_assert_nonnull(strstr(error->message, "rebuild it"));
	g_clear_error(&error);

	g_assert_false(lrs_module_manager_load_file(manager, no_entry, &error));
	g_assert_nonnull(strstr(error->message, "missing libresearch_module_abi"));
	g_clear_error(&error);

	g_assert_false(lrs_module_manager_load_file(manager, "/nonexistent/x.so", &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_MODULE);

	g_assert_cmpuint(lrs_module_manager_activate_all(manager, NULL, NULL), ==, 1);
	themes = lrs_module_manager_get_implementors(manager, LRS_TYPE_THEME_PROVIDER);
	g_assert_cmpuint(themes->len, ==, 1);
}

static void
test_activation_failure(void)
{
	g_autoptr(LrsModuleManager) manager = lrs_module_manager_new();
	g_autofree gchar *good = module_path("test-module.so");
	g_autoptr(LrsConfig) config = lrs_test_config("modules:\n  test-module:\n    fail_activate: true\n");
	g_autoptr(GPtrArray) filters = NULL;

	g_assert_true(lrs_module_manager_load_file(manager, good, NULL));
	g_assert_cmpuint(lrs_module_manager_activate_all(manager, config, NULL), ==, 0);
	g_assert_true(errors_mention(manager, "configured to fail"));
	g_assert_false(lrs_module_is_active(lrs_module_manager_find(manager, "test-module")));
	/* a failed module contributes no hooks */
	filters = lrs_module_manager_get_implementors(manager, LRS_TYPE_RESULT_FILTER);
	g_assert_cmpuint(filters->len, ==, 0);
}

/* An opt-in module runs only when modules.<name>.enabled says true. */
static void
test_opt_in(void)
{
	static const struct { const gchar *yaml; gboolean active; } cases[] = {
		{ NULL, FALSE },
		{ "modules:\n  web-ext:\n    other: 1\n", FALSE },
		{ "modules:\n  web-ext:\n    enabled: maybe\n", FALSE },
		{ "modules:\n  web-ext:\n    enabled: false\n", FALSE },
		{ "modules:\n  web-ext:\n    enabled: true\n", TRUE },
		{ "modules:\n  web-ext:\n    enabled: yes\n", TRUE },
	};
	g_autofree gchar *path = module_path("web-ext.so");
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LrsModuleManager) manager = lrs_module_manager_new();
		g_autoptr(LrsConfig) config = cases[i].yaml != NULL ? lrs_test_config(cases[i].yaml) : NULL;
		g_autoptr(GPtrArray) extensions = NULL;
		LrsModule *module;

		g_assert_true(lrs_module_manager_load_file(manager, path, NULL));
		module = lrs_module_manager_find(manager, "web-ext");
		g_assert_true(lrs_module_get_opt_in(module));
		lrs_module_manager_activate_all(manager, config, NULL);
		g_assert_cmpint(lrs_module_is_active(module), ==, cases[i].active);
		extensions = lrs_module_manager_get_implementors(manager, LRS_TYPE_WEB_EXTENSION);
		g_assert_cmpuint(extensions->len, ==, cases[i].active ? 1 : 0);
	}
}

/* Directory loading skips other files and collects errors per module. */
static void
test_directory(void)
{
	g_autoptr(LrsModuleManager) manager = lrs_module_manager_new();
	g_autofree gchar *dir = module_path("");

	/* test-module.so and web-ext.so load; bad-abi.so and no-entry.so are errors */
	g_assert_cmpuint(lrs_module_manager_load_directory(manager, dir), ==, 2);
	g_assert_true(errors_mention(manager, "bad-abi.so"));
	g_assert_true(errors_mention(manager, "no-entry.so"));
	g_assert_cmpuint(lrs_module_manager_load_directory(manager, "/nonexistent"), ==, 0);
}

/* A crispy C script plugin: compiled at load time, same contract. */
static void
test_script_plugin(void)
{
	g_autoptr(LrsModuleManager) manager = lrs_module_manager_new();
	g_autofree gchar *dir = g_build_filename(g_get_user_config_dir(), "libresearch", "plugins", NULL);
	g_autofree gchar *script = g_build_filename(dir, "shout.c", NULL);
	g_autofree gchar *broken = g_build_filename(dir, "broken.c", NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	const gchar *source =
		"#include <libresearch.h>\n"
		"#define SHOUT_TYPE (shout_get_type())\n"
		"G_DECLARE_FINAL_TYPE(Shout, shout, SHOUT, MODULE, LrsModule)\n"
		"struct _Shout { LrsModule parent_instance; };\n"
		"static void shout_rewriter_init(LrsQueryRewriterInterface *iface);\n"
		"G_DEFINE_FINAL_TYPE_WITH_CODE(Shout, shout, LRS_TYPE_MODULE,\n"
		"  G_IMPLEMENT_INTERFACE(LRS_TYPE_QUERY_REWRITER, shout_rewriter_init))\n"
		"static gchar *shout_rewrite(LrsQueryRewriter *self, LrsQuery *query) {\n"
		"  (void)self; return g_ascii_strup(query->text, -1); }\n"
		"static void shout_rewriter_init(LrsQueryRewriterInterface *iface) { iface->rewrite = shout_rewrite; }\n"
		"static void shout_class_init(ShoutClass *klass) { (void)klass; }\n"
		"static void shout_init(Shout *self) { lrs_module_set_info(LRS_MODULE(self), \"shout\", \"uppercase\", \"1\"); }\n"
		"LRS_MODULE_DEFINE_ENTRY(SHOUT_TYPE)\n";

	g_autofree gchar *gcc = g_find_program_in_path("gcc");

	if (gcc == NULL) {
		g_test_skip("gcc is required for crispy script plugins");
		return;
	}
	g_mkdir_with_parents(dir, 0700);
	g_assert_true(g_file_set_contents(script, source, -1, NULL));
	g_assert_true(g_file_set_contents(broken, "this is not C\n", -1, NULL));

	g_assert_true(lrs_module_manager_load_file(manager, script, &error));
	g_assert_no_error(error);
	g_assert_false(lrs_module_manager_load_file(manager, broken, &error));
	g_assert_nonnull(strstr(error->message, "compilation failed"));

	g_assert_cmpuint(lrs_module_manager_activate_all(manager, NULL, NULL), ==, 1);
	text = rewrite_all(manager, "quiet please");
	g_assert_cmpstr(text, ==, "QUIET PLEASE");
}

/* Modules wired into a context: engines, infoboxes, filters, rewriters. */
static void
test_context_integration(void)
{
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsSearchService) service = NULL;
	g_autoptr(LrsQuery) query = lrs_query_new("rewrite me");
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *dir = module_path("");
	const gchar *ids[] = { "fake", NULL };
	GAsyncResult *result = NULL;
	LrsResult *first;

	lrs_test_server_add(server, "/s", 200, "application/json",
	                    "{\"results\":[{\"url\":\"https://r.example/\",\"title\":\"R\"},"
	                    "{\"url\":\"https://h.example/\",\"title\":\"Hide me\"},"
	                    "{\"url\":\"https://s.example/\",\"title\":\"S\"}]}");
	yaml = g_strdup_printf("plugins:\n  dirs: [\"%s\"]\nengines:\n  fake:\n    categories: [web]\n"
	                       "    format: json\n    url: \"%s/s?q={query}\"\n    results: results\n"
	                       "    fields: { url: url, title: title }\n",
	                       dir, lrs_test_server_base(server));
	config = lrs_test_config(yaml);
	context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_USER_ENGINES, &error);
	g_assert_no_error(error);
	g_assert_nonnull(lrs_context_get_engine(context, "module-engine"));
	g_assert_cmpstr(lrs_engine_get_source(lrs_context_get_engine(context, "module-engine")), ==, "test-module");

	service = lrs_search_service_new(context);
	lrs_query_set_engines(query, ids);
	query->limit = 2;
	lrs_search_service_search_async(service, query, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(service, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	/* the rewriter changed the query before it reached the engine */
	g_assert_cmpstr(response->query->text, ==, "rewritten");
	/* the filter tagged results */
	first = g_ptr_array_index(response->results, 0);
	g_assert_cmpstr(lrs_result_get_extra(first, "tested"), ==, "yes");
	/* the hidden result is kept apart and does not use up the page size */
	g_assert_cmpuint(response->results->len, ==, 2);
	g_assert_cmpuint(response->hidden->len, ==, 1);
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(response->hidden, 0))->url, ==, "https://h.example/");
	g_assert_cmpstr(((LrsResult *)g_ptr_array_index(response->hidden, 0))->hidden_by, ==, "test-module");
}

/*
 * A result filter that fails does not fail the search: the results go out
 * unfiltered and its message is a response warning, shown once.
 */
static void
test_filter_failure_warns(void)
{
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsSearchService) service = NULL;
	g_autoptr(LrsQuery) query = lrs_query_new("filter fails");
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *dir = module_path("");
	const gchar *ids[] = { "fake", NULL };
	GAsyncResult *result = NULL;

	lrs_test_server_add(server, "/s", 200, "application/json",
	                    "{\"results\":[{\"url\":\"https://r.example/\",\"title\":\"R\"},"
	                    "{\"url\":\"https://h.example/\",\"title\":\"Hide me\"}]}");
	yaml = g_strdup_printf("plugins:\n  dirs: [\"%s\"]\nengines:\n  fake:\n    categories: [web]\n"
	                       "    format: json\n    url: \"%s/s?q={query}\"\n    results: results\n"
	                       "    fields: { url: url, title: title }\n",
	                       dir, lrs_test_server_base(server));
	config = lrs_test_config(yaml);
	context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_USER_ENGINES, &error);
	g_assert_no_error(error);
	service = lrs_search_service_new(context);
	lrs_query_set_engines(query, ids);
	lrs_search_service_search_async(service, query, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(service, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);

	/* unfiltered: nothing hidden, nothing tagged */
	g_assert_cmpuint(response->results->len, ==, 2);
	g_assert_cmpuint(response->hidden->len, ==, 0);
	g_assert_null(lrs_result_get_extra(g_ptr_array_index(response->results, 0), "tested"));
	/* and said so */
	g_assert_cmpuint(response->warnings->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(response->warnings, 0), ==,
	                "test filter off: its backend is unavailable; results are not filtered");
	/* the same line twice is shown once; empty text is ignored */
	lrs_search_response_add_warning(response, "test filter off: its backend is unavailable; results are not filtered");
	lrs_search_response_add_warning(response, "");
	lrs_search_response_add_warning(response, NULL);
	g_assert_cmpuint(response->warnings->len, ==, 1);
}

/* A local engine (search_local) answers through the search service. */
static void
test_local_engine(void)
{
	g_autoptr(LrsConfig) config = NULL;
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(LrsSearchService) service = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *dir = module_path("");
	const gchar *ids[] = { "module-local", NULL };
	static const struct { const gchar *q; LrsEngineState state; guint n; } cases[] = {
		{ "anything", LRS_ENGINE_STATE_OK, 1 },
		{ "nothing", LRS_ENGINE_STATE_EMPTY, 0 },
		{ "fail", LRS_ENGINE_STATE_FETCH_ERROR, 0 },
	};
	guint i;

	yaml = g_strdup_printf("plugins:\n  dirs: [\"%s\"]\n", dir);
	config = lrs_test_config(yaml);
	context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_USER_ENGINES, &error);
	g_assert_no_error(error);
	g_assert_true(lrs_engine_is_local(lrs_context_get_engine(context, "module-local")));
	g_assert_false(lrs_engine_is_local(lrs_context_get_engine(context, "module-engine")));
	service = lrs_search_service_new(context);
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LrsQuery) query = lrs_query_new(cases[i].q);
		g_autoptr(LrsSearchResponse) response = NULL;
		GAsyncResult *result = NULL;
		LrsEngineStatus *status;

		lrs_query_set_engines(query, ids);
		lrs_search_service_search_async(service, query, NULL, NULL, lrs_test_store_result, &result);
		lrs_test_wait(&result);
		response = lrs_search_service_search_finish(service, result, NULL);
		g_object_unref(result);
		g_assert_nonnull(response);
		status = g_ptr_array_index(response->statuses, 0);
		g_assert_cmpint(status->state, ==, cases[i].state);
		g_assert_cmpuint(response->results->len, ==, cases[i].n);
		if (cases[i].n > 0) {
			LrsResult *r = g_ptr_array_index(response->results, 0);

			/* tagged with the engine and ranked like any other */
			g_assert_true(lrs_result_has_engine(r, "module-local"));
			g_assert_cmpuint(r->position, ==, 1);
			g_assert_cmpfloat(r->score, >, 0.0);
		}
		if (cases[i].state == LRS_ENGINE_STATE_FETCH_ERROR)
			g_assert_cmpstr(status->message, ==, "local engine failed on purpose");
	}
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	lrs_test_allow_warnings();
	g_test_add_func("/modules/order-dependencies", test_order_and_dependencies);
	g_test_add_func("/modules/local-engine", test_local_engine);
	g_test_add_func("/modules/disabled-dependency", test_disabled_dependency);
	g_test_add_func("/modules/shared-objects", test_shared_objects);
	g_test_add_func("/modules/activation-failure", test_activation_failure);
	g_test_add_func("/modules/directory", test_directory);
	g_test_add_func("/modules/opt-in", test_opt_in);
	g_test_add_func("/modules/script-plugin", test_script_plugin);
	g_test_add_func("/modules/context-integration", test_context_integration);
	g_test_add_func("/modules/filter-failure-warns", test_filter_failure_warns);
	return g_test_run();
}
