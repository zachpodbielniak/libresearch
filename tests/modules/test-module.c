/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-module.c - a module exercising every hook interface, for the tests */

#include <libresearch.h>
#include <string.h>

/*
 * Behaviour (configured with modules.test-module):
 *   fail_activate: true   activation fails with an error
 * Hooks:
 *   query rewriter   "rewrite me" -> "rewritten"
 *   result filter    tags every result with extra.tested = "yes" and hides
 *                    those titled "Hide..." (asynchronously, from an idle
 *                    callback; the sync variant does the same); for the
 *                    query "filter fails" the async variant fails instead,
 *                    as a relevance model out of credits would
 *   theme provider   contributes "test-theme"
 *   engine provider  contributes the JSON engine "module-engine" and the
 *                    local engine "module-local" (search_local: one
 *                    result for any query, none for "nothing", an error
 *                    for "fail")
 *   infobox          answers "module answer"
 */

#define TEST_TYPE_MODULE (test_module_get_type())
G_DECLARE_FINAL_TYPE(TestModule, test_module, TEST, MODULE, LrsModule)

struct _TestModule
{
	LrsModule  parent_instance;
	gboolean   fail_activate;
	gint       activations;
};

static void rewriter_init(LrsQueryRewriterInterface *iface);
static void filter_init(LrsResultFilterInterface *iface);
static void theme_init(LrsThemeProviderInterface *iface);
static void engines_init(LrsEngineProviderInterface *iface);
static void infobox_init(LrsInfoboxProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestModule, test_module, LRS_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(LRS_TYPE_QUERY_REWRITER, rewriter_init)
	G_IMPLEMENT_INTERFACE(LRS_TYPE_RESULT_FILTER, filter_init)
	G_IMPLEMENT_INTERFACE(LRS_TYPE_THEME_PROVIDER, theme_init)
	G_IMPLEMENT_INTERFACE(LRS_TYPE_ENGINE_PROVIDER, engines_init)
	G_IMPLEMENT_INTERFACE(LRS_TYPE_INFOBOX_PROVIDER, infobox_init))

static gchar *
rewrite(
	LrsQueryRewriter  *self,
	LrsQuery          *query
){
	(void)self;
	return g_strcmp0(query->text, "rewrite me") == 0 ? g_strdup("rewritten") : NULL;
}

static void
rewriter_init(LrsQueryRewriterInterface *iface)
{
	iface->rewrite = rewrite;
}

static void
filter(
	LrsResultFilter  *self,
	LrsQuery         *query,
	GPtrArray        *results
){
	guint i;

	(void)self;
	(void)query;
	for (i = 0; i < results->len; i++) {
		LrsResult *r = g_ptr_array_index(results, i);

		lrs_result_set_extra(r, "tested", "yes");
		if (r->title != NULL && g_str_has_prefix(r->title, "Hide"))
			lrs_result_hide(r, "test-module");
	}
}

/* The async variant: tags the results from an idle callback, so the
 * search service really has to wait for it. */
typedef struct
{
	GTask      *task;
	GPtrArray  *results;
} FilterJob;

static gboolean
filter_later(
	gpointer  data
){
	FilterJob *job = data;

	filter(LRS_RESULT_FILTER(g_task_get_source_object(job->task)), NULL, job->results);
	g_task_return_boolean(job->task, TRUE);
	g_object_unref(job->task);
	g_ptr_array_unref(job->results);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static void
filter_async(
	LrsResultFilter      *self,
	LrsQuery             *query,
	GPtrArray            *results,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	FilterJob *job;

	/* a filter that cannot run: the search must go on and say so */
	if (query != NULL && g_strcmp0(query->text, "filter fails") == 0) {
		g_task_report_new_error(self, callback, user_data, filter_async, LRS_ERROR, LRS_ERROR_NETWORK,
		                        "test filter off: its backend is unavailable; results are not filtered");
		return;
	}
	job = g_new0(FilterJob, 1);
	job->task = g_task_new(self, cancellable, callback, user_data);
	job->results = g_ptr_array_ref(results);
	g_idle_add(filter_later, job);
}

static gboolean
filter_finish(
	LrsResultFilter  *self,
	GAsyncResult     *result,
	GError          **error
){
	(void)self;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
filter_init(LrsResultFilterInterface *iface)
{
	iface->filter = filter;
	iface->filter_async = filter_async;
	iface->filter_finish = filter_finish;
}

static GHashTable *
get_themes(
	LrsThemeProvider  *self
){
	GHashTable *themes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	(void)self;
	g_hash_table_insert(themes, g_strdup("test-theme"),
	                    g_strdup(":root[data-theme=\"test-theme\"]{--base:#000000;}"));
	return themes;
}

static void
theme_init(LrsThemeProviderInterface *iface)
{
	iface->get_themes = get_themes;
}

/* A local engine: answers without HTTP (LrsEngineClass.search_local). */
#define TEST_TYPE_LOCAL_ENGINE (test_local_engine_get_type())
G_DECLARE_FINAL_TYPE(TestLocalEngine, test_local_engine, TEST, LOCAL_ENGINE, LrsEngine)

struct _TestLocalEngine
{
	LrsEngine  parent_instance;
};

G_DEFINE_FINAL_TYPE(TestLocalEngine, test_local_engine, LRS_TYPE_ENGINE)

static GPtrArray *
local_search(
	LrsEngine  *engine,
	LrsQuery   *query,
	GError    **error
){
	GPtrArray *results;

	(void)engine;
	if (g_strcmp0(query->text, "fail") == 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE, "local engine failed on purpose");
		return NULL;
	}
	results = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	if (g_strcmp0(query->text, "nothing") != 0)
		g_ptr_array_add(results, lrs_result_new("https://local.example/", "Local", "from search_local"));
	return results;
}

static void
test_local_engine_class_init(TestLocalEngineClass *klass)
{
	LRS_ENGINE_CLASS(klass)->search_local = local_search;
}

static void
test_local_engine_init(TestLocalEngine *self)
{
	(void)self;
}

static GPtrArray *
get_engines(
	LrsEngineProvider  *self
){
	GPtrArray *engines = g_ptr_array_new_with_free_func(g_object_unref);
	LrsEngine *engine = lrs_declarative_engine_new_from_data(
		"id: module-engine\ncategories: [web]\nformat: json\nurl: \"https://module.example/?q={query}\"\n"
		"results: r\nfields: { url: u, title: t }\n", -1, "test-module", NULL);

	(void)self;
	if (engine != NULL)
		g_ptr_array_add(engines, engine);
	g_ptr_array_add(engines, g_object_new(TEST_TYPE_LOCAL_ENGINE, "id", "module-local", "name", "Local", NULL));
	return engines;
}

static void
engines_init(LrsEngineProviderInterface *iface)
{
	iface->get_engines = get_engines;
}

static const gchar *
infobox_id(
	LrsInfoboxProvider  *self
){
	(void)self;
	return "test-module";
}

static gboolean
infobox_matches(
	LrsInfoboxProvider  *self,
	LrsQuery            *query
){
	(void)self;
	return g_strcmp0(query->text, "module answer") == 0;
}

static LrsInfobox *
infobox_compute(
	LrsInfoboxProvider  *self,
	LrsQuery            *query,
	GError             **error
){
	(void)self;
	(void)query;
	(void)error;
	return lrs_infobox_new("test-module", "42");
}

static void
infobox_init(LrsInfoboxProviderInterface *iface)
{
	iface->get_id = infobox_id;
	iface->matches = infobox_matches;
	iface->compute = infobox_compute;
}

static gboolean
test_module_configure(
	LrsModule    *module,
	YamlMapping  *config,
	GError      **error
){
	TestModule *self = TEST_MODULE(module);
	const gchar *fail;

	(void)error;
	fail = config != NULL ? yaml_mapping_get_string_member(config, "fail_activate") : NULL;
	self->fail_activate = g_strcmp0(fail, "true") == 0;
	return TRUE;
}

static gboolean
test_module_activate(
	LrsModule   *module,
	LrsContext  *context,
	GError     **error
){
	TestModule *self = TEST_MODULE(module);

	(void)context;
	if (self->fail_activate) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_MODULE, "configured to fail");
		return FALSE;
	}
	self->activations++;
	return TRUE;
}

static void
test_module_class_init(TestModuleClass *klass)
{
	LRS_MODULE_CLASS(klass)->configure = test_module_configure;
	LRS_MODULE_CLASS(klass)->activate = test_module_activate;
}

static void
test_module_init(TestModule *self)
{
	lrs_module_set_info(LRS_MODULE(self), "test-module", "hooks for the test suite", "1.0");
}

LRS_MODULE_DEFINE_ENTRY(TEST_TYPE_MODULE)
